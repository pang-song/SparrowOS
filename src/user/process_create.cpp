/* ════════════════════════════════════════════════════════════════════════
 * user/process_create.cpp — 用户进程一条龙创建 + 目标核入队（编排层）
 *
 * 2026-12-08 拆分后本文件只剩编排（H-5 起经 VFS 装载）：
 *   elf_image_load      （user/elf_image.cpp）   VFS 打开 + 元数据读取 + 严格校验
 *   create_process_objects（本文件）              PCB / task / AS / vm + inode 引用转移
 *   process_map_segments（user/process_map.cpp） 逐 PT_LOAD 三宿主 window binding
 *   process_map_stack   （user/process_map.cpp） 8 MiB 用户栈 VMA/宿主（只建不写）
 *   process_build_initial_stack（user/process_map.cpp）初始栈 argv/envp/auxv
 *   launch_process      （本文件）                user_task_init + launch
 *   process_release_resources（Scheduler/process_teardown.cpp）失败回滚
 *
 * 对标 creat_kthread：调用方给包，成功返回 tid、失败 INVALID_TID 且零残留。
 * 本层不依赖 kshell（不接收 exec_log_slice，不观察、不收尸）。
 *
 * 已知债：构建期 task 已由 task::basic_constructor 插入 task_pool，ps 可能瞬时
 * 看到 state=init 的条目；失败会立刻摘除。把 pid 分配推迟到 commit 需要
 * task_pool 提供「不插入池的构造」，属后续一笔。
 * ════════════════════════════════════════════════════════════════════════ */

#include "user/process_create.h"

#include <stdint.h>

#include "Scheduler/task.h"
#include "Scheduler/process.h"
#include "Scheduler/process_registry.h"    // D5：进程登记树 insert / erase
#include "Scheduler/kthread_abi.h"
#include "Scheduler/per_processor_scheduler.h"
#include "Scheduler/process_teardown.h"

#include "ummu/ummu.h"                     // ummu_init

#include "memory/AddresSpace.h"
#include "memory/main_phyaddr_access_window.h"

#include "ktime.h"                         // launch_us 创建时刻
#include "log/printk.h"

#include "user/elf_image.h"
#include "user/process_map.h"
#include "user/uproc.h"

#include "vfs/view.h"                      // vfs_view_get（pkg->view 取引用）
#include "vfs/path.h"                      // path_t / path_get（pkg->cwd 初始 cwd）
#include "vfs/open.h"                      // vfs_open（fd 0/1/2 标准文件）
#include "vfs/file.h"                      // file_t / vfs_file_put
#include "vfs/fd_table.h"                  // vfs_fd_alloc
#include "abi/usercall_abi.h"              // O_RDONLY / O_WRONLY / O_CREAT / O_TRUNC

/* D1：stdin/stdout/stderr 的 view 内规范路径（共享 helper，见 process_create.h）。
 * 手工拼十进制 tid，避免引入格式化重依赖；cap 足够（/stdout.<u64>.txt ≤ 32B）。 */
void user_stdio_file_path(char* out, uint32_t cap, uint32_t fd, uint64_t tid)
{
    if (out == nullptr || cap == 0) return;
    uint32_t n = 0;
    auto putc = [&](char c) {
        if (n + 1 < cap) out[n++] = c;
    };
    auto puts = [&](const char* s) {
        while (s != nullptr && *s != '\0') putc(*s++);
    };

    if (fd == 0) {
        puts("/stdin.txt");
    } else {
        puts(fd == 1 ? "/stdout." : "/stderr.");
        char digits[20];
        uint32_t nd = 0;
        uint64_t v = tid;
        do {
            digits[nd++] = static_cast<char>('0' + (v % 10u));
            v /= 10u;
        } while (v != 0 && nd < sizeof(digits));
        while (nd > 0) putc(digits[--nd]);
        puts(".txt");
    }
    out[n] = '\0';
}

namespace {

/* 默认 task 名 "uproc:<path 截断>"（最多 63 字符 + NUL）。 */
void build_task_name(const char* path, char* out, uint32_t cap)
{
    const char prefix[] = "uproc:";
    uint32_t n = 0;
    for (uint32_t i = 0; prefix[i] != '\0' && n + 1 < cap; ++i) out[n++] = prefix[i];
    if (path != nullptr) {
        for (uint32_t i = 0; path[i] != '\0' && n + 1 < cap; ++i) out[n++] = path[i];
    }
    out[n] = '\0';
}

/* 深拷贝 view 内绝对路径（归 PCB；process_release_resources 释放）。 */
char* dup_process_path(const char* path)
{
    if (path == nullptr) return nullptr;
    uint64_t len = 0;
    while (path[len] != '\0') ++len;
    char* copy = new char[len + 1];
    if (copy == nullptr) return nullptr;
    for (uint64_t i = 0; i <= len; ++i) copy[i] = path[i];
    return copy;
}

/* ── fd 0/1/2：标准文件安装（D1，2026-12-18；替代 D-3 / D15 全局三文件）──
 * 依次打开 `/stdin.txt`（只读，共享空桩）、`/stdout.<tid>.txt`、
 * `/stderr.<tid>.txt`（写 + O_CREAT|O_TRUNC），并装成 fd 0/1/2。
 * tid 由提前构造的 leader 给出（task::basic_constructor 先于本函数）。
 *
 * 为什么断言 fd 顺序：PCB 刚 new，fd 表必然为空，第一个 alloc 只能是 0。
 * 不是 0/1/2 = 表被别处污染（内部错误），宁可回滚也不让进程带着错位的
 * 标准 fd 跑起来。注意 alloc 成功时表项**已接管** file 引用，所以这里不能
 * 再 put（否则 close_all 会二次释放）；回滚交给 process_release_resources。
 *
 * 成功 0；失败 -errno。调用方必须走 process_release_resources（排空 fd 表）。 */
int install_stdio_fds(process* p, vfs_view_t* view)
{
    struct std_file {
        char        path[64];
        uint32_t    flags;
    };
    /* 数组顺序即 fd 号。tid 单调不复用，因此输出文件不会被下一任覆盖；
     * O_CREAT|O_TRUNC 保证首次建立为空、历史文件保持不动（名称按 tid 唯一）。 */
    std_file files[3];
    user_stdio_file_path(files[0].path, sizeof(files[0].path), 0, p->pid);
    user_stdio_file_path(files[1].path, sizeof(files[1].path), 1, p->pid);
    user_stdio_file_path(files[2].path, sizeof(files[2].path), 2, p->pid);
    files[0].flags = O_RDONLY;
    files[1].flags = O_WRONLY | O_CREAT | O_TRUNC;
    files[2].flags = O_WRONLY | O_CREAT | O_TRUNC;

    for (uint32_t want = 0; want < 3; ++want) {
        file_t* f = nullptr;
        const int oret = vfs_open(view, nullptr, files[want].path,
                                  files[want].flags, 0644, &f);
        if (oret < 0) {
            pr_err("[uproc] stdio open %s (fd %u) failed rc=%d\n",
                   files[want].path, (unsigned)want, oret);
            return oret;
        }

        int fd = -1;
        const int aret = vfs_fd_alloc(p, f, &fd);
        if (aret < 0) {
            pr_err("[uproc] stdio fd alloc %s failed rc=%d\n",
                   files[want].path, aret);
            vfs_file_put(f);          /* alloc 失败不消费引用 */
            return aret;
        }
        if (fd != static_cast<int>(want)) {
            pr_err("[uproc] stdio fd out of order: want=%u got=%d\n",
                   (unsigned)want, fd);
            return -static_cast<int>(EINVAL_V);   /* 表项已接管引用，回滚统一 close */
        }
    }
    return 0;
}

/* ── PCB / task / AddressSpace / vm：镜像所有权在这里转移给 PCB ──
 * 成功返回 PCB；失败返回 nullptr，且镜像与部分对象已释放（零残留）。
 * view 借用：成功时进程取 1 个引用（收尸时 process_release_resources put）。 */
process* create_process_objects(elf_image& img, const char* task_name,
                                const char* path, uint32_t proc_flags,
                                vfs_view_t* view, const path_t* cwd)
{
    process* p = new process{};
    if (p == nullptr) {
        pr_err("[uproc] process alloc failed\n");
        elf_image_release(&img);          // 尚未转移，自己还
        return nullptr;
    }

    /* 进程 namespace：借入 pkg->view，进程持自己的引用。
     * 失败路径统一走 process_release_resources（由它 put），不写第二份回滚。 */
    p->view = view;
    if (view != nullptr) vfs_view_get(view);

    /* cwd 初始：调用方给了快照（cwd != nullptr，调用入口已校验属于本 view）
     * 则拷贝并取引用；否则保持旧行为 = 进程 view 根 `/`（D14）。
     * view 没有根（自动挂载失败）且未给 cwd 时 cwd 保持空，VFS 按 -ENOENT 处理。 */
    if (cwd != nullptr) {
        p->cwd = *cwd;
        path_get(p->cwd);
    } else if (view != nullptr && view->root != nullptr) {
        p->cwd.mnt    = view->root;
        p->cwd.dentry = view->root->mnt_root;
        path_get(p->cwd);
    }

    /* ── leader / tid 先行（D1，2026-12-18）──
     * tid 是 stdio 文件名的一部分，所以 task::basic_constructor 必须在
     * install_stdio_fds 之前；先挂上 p->threads，失败回滚由统一 teardown
     * 摘除/释放（leader 已构造则一定在链上）。 */
    p->leader = task::basic_constructor(task_name);
    if (p->leader == nullptr) {
        pr_err("[uproc] task alloc failed\n");
        process_release_resources(p, nullptr);
        elf_image_release(&img);                 /* 镜像尚未转移 */
        return nullptr;
    }
    p->pid = p->leader->get_tid();
    p->tgid = p->pid;
    /* 0.1 线程集合：创建时链上 leader，计数 1。后续 thread_spawn 在
     * threads_lock 内追加。 */
    p->threads = p->leader;
    p->thread_count = 1;

    /* 登记树字段（D5/D6）：pid 已分配即填齐，插入后只读。 */
    p->proc_flags = proc_flags;
    p->path = dup_process_path(path);
    if (p->path == nullptr) {
        pr_err("[uproc] path deep copy failed\n");
        process_release_resources(p, nullptr);
        elf_image_release(&img);
        return nullptr;
    }
    p->launch_us = ktime::get_microsecond_stamp();

    /* ── fd 0/1/2：标准文件（D1：/stdin.txt 共享 + per-tid stdout/stderr）──
     * 有 view + 根才装；view == nullptr 时跳过（进程无 VFS，创建命令本来就会
     * 先失败）。标准文件缺一个就整体失败：宁可 spawn 报 -ENOMEM/-ENOENT，
     * 也不给进程一个「以为 stdout 是文件、其实是 EBADF」的半吊子起点。 */
    if (view != nullptr && view->root != nullptr) {
        const int sret = install_stdio_fds(p, view);
        if (sret < 0) {
            pr_err("[uproc] install stdio fds failed rc=%d -> rollback\n", sret);
            process_release_resources(p, nullptr);   /* 排空 fd 表 + 放 view + 放 task */
            elf_image_release(&img);                 /* 镜像尚未转移 */
            return nullptr;
        }
    }
    /* 装载文件 inode 所有权：PCB 从此刻起负责归还（teardown 中 interval
     * 全部 teardown 之后再 vfs_inode_put）；转移后 img 不再持有它。 */
    p->image_inode = img.inode;
    img.inode = nullptr;

    p->as = new AddressSpace{};
    if (p->as == nullptr) {
        pr_err("[uproc] AddressSpace alloc failed\n");
        process_release_resources(p, nullptr);
        return nullptr;
    }
    KURD_t sk = p->as->second_stage_init();
    if (error_kurd(sk)) {
        pr_err("[uproc] AddressSpace second_stage_init failed\n");
        process_release_resources(p, nullptr);
        return nullptr;
    }

    p->vm = new process_vm_table{};
    if (p->vm == nullptr) {
        pr_err("[uproc] process_vm_table alloc failed\n");
        process_release_resources(p, nullptr);
        return nullptr;
    }
    p->vm->address_space = p->as;

    /* ── 进程登记树（D5）：对象构造完成、pid 已分配，先于 launch_process 插入。
     * 插入失败/后续建页/launch 失败都由 process_release_resources 幂等摘除。 */
    if (!process_registry_insert(p)) {
        pr_err("[uproc] process registry insert failed pid=%llu\n",
               static_cast<unsigned long long>(p->pid));
        process_release_resources(p, nullptr);
        return nullptr;
    }

    pr_info("[uproc] pid=%llu as=%p vm=%p\n",
            static_cast<unsigned long long>(p->pid),
            static_cast<void*>(p->as), static_cast<void*>(p->vm));
    return p;
}

/* user_task_init + user_task_launch（= 发布到 launch_pid 的 ready_queue）。
 * rsp 指向初始栈上的 argc 字（16 字节对齐），不再是旧 stack_top。 */
KURD_t launch_process(process* p, uint64_t entry, uint64_t rsp,
                      uint32_t launch_pid, bool kick_immediate, uint64_t* tid)
{
    KURD_t uk = user_task_init(p->leader, p, entry, rsp);
    if (error_kurd(uk)) {
        pr_err("[uproc] user_task_init failed raw=0x%llx\n",
               static_cast<unsigned long long>(kurd_get_raw(uk)));
        return uproc::fail(uproc::ENOMEM, uproc::ev::LAUNCH);
    }

    *tid = p->leader->get_tid();
    KURD_t lk = user_task_launch(p->leader, launch_pid, kick_immediate);
    if (error_kurd(lk)) {
        pr_err("[uproc] user_task_launch failed launch_pid=%u raw=0x%llx\n",
               static_cast<unsigned>(launch_pid),
               static_cast<unsigned long long>(kurd_get_raw(lk)));
        return uproc::fail(uproc::ENOMEM, uproc::ev::LAUNCH);
    }
    return uproc::ok(uproc::ev::LAUNCH);
}

}  // namespace

/* ════════════════════════════════════════════════════════════════════════
 * creat_user_process_exec — 用户进程唯一创建入口（对标 creat_kthread）
 * D2（2026-12-18）：接入 Linux 初始栈契约 argv/envp/auxv；完全替代已删除
 * 的旧创建接口（用户态不读栈的旧程序行为等价：无显式 args/env 时
 * argc=1、argv[0]=path、envc=0，auxv 按新契约补齐）。
 * ════════════════════════════════════════════════════════════════════════ */
uint64_t creat_user_process_exec(const user_process_creating_package* pkg, KURD_t* kurd)
{
    auto fail = [kurd](KURD_t k) -> uint64_t {
        if (kurd != nullptr) *kurd = k;
        return INVALID_TID;
    };

    if (pkg == nullptr || pkg->path == nullptr || pkg->path[0] != '/') {
        pr_err("[uproc] path must be absolute (/...)\n");
        return fail(uproc::fail(uproc::EINVAL, uproc::ev::LOOKUP));
    }

    /* [launch] cwd 快照校验（K3）：非空必须属于 pkg->view，否则 -ENOENT 失败，
     * 早于任何分配/装载以保证零残留。nullptr = 旧行为（view 根）。 */
    if (pkg->cwd != nullptr) {
        const path_t* cwd = pkg->cwd;
        if (cwd->mnt == nullptr || cwd->dentry == nullptr ||
            pkg->view == nullptr || cwd->mnt->mnt_view != pkg->view) {
            pr_err("[uproc] cwd does not belong to process view\n");
            return fail(uproc::fail(uproc::ENOENT, uproc::ev::PROCESS));
        }
    }

    /* affinity 掩码校验：与 creat_kthread 同口径，先于任何分配。 */
    if (pkg->affinity & ~scheduler_valid_cpu_mask()) {
        pr_err("[uproc] affinity mask 0x%llx out of range\n",
               static_cast<unsigned long long>(pkg->affinity));
        return fail(uproc::fail(uproc::EINVAL, uproc::ev::LAUNCH));
    }

    /* [launch] 策略位校验：与 creat_kthread 同口径（未定义位拒绝）。 */
    if (pkg->launch_flags & ~Scheduler::LAUNCH_PREEMPT) {
        pr_err("[uproc] launch_flags 0x%x unknown bits\n",
               static_cast<unsigned>(pkg->launch_flags));
        return fail(uproc::fail(uproc::EINVAL, uproc::ev::LAUNCH));
    }

    /* ummu 池是全局一次性资源（首次 ummu_init 会 FPA exact 一大块）。 */
    {
        KURD_t irc{};
        (void)ummu_init(irc);
        if (error_kurd(irc)) {
            pr_err("[uproc] ummu_init failed\n");
            return fail(uproc::fail(uproc::ENOMEM, uproc::ev::PROCESS));
        }
    }

    /* ── 装载：view 内 VFS 打开 + 元数据读取 + 严格校验 ──
     * pkg->view 为空时 elf_image_load 返回 ENOENT（LOOKUP），不 panic。 */
    elf_image img;
    KURD_t ik = elf_image_load(pkg->view, pkg->path, &img);
    if (error_kurd(ik)) return fail(ik);

    /* ── PCB / task / AS / vm ── */
    char default_name[64];
    const char* task_name = pkg->name;
    if (task_name == nullptr) {
        build_task_name(pkg->path, default_name, sizeof(default_name));
        task_name = default_name;
    }

    process* p = create_process_objects(img, task_name, pkg->path,
                                        pkg->proc_flags, pkg->view, pkg->cwd);
    if (p == nullptr) {
        /* create_process_objects 已把镜像释放（或转移后由 teardown 释放）。 */
        return fail(uproc::fail(uproc::ENOMEM, uproc::ev::PROCESS));
    }
    p->leader->affinity = pkg->affinity;   // 必须早于 user_task_launch

    /* ── 地址空间铺设：PT_LOAD（inode/private_file/zero 三宿主）+ 用户栈 ──
     * inode 所有权已转移给 p：这里传 p->image_inode（img.inode 已置空）。 */
    KURD_t mk = process_map_segments(p, img.segs, img.nload, p->image_inode);
    if (error_kurd(mk)) {
        process_release_resources(p, nullptr);
        return fail(mk);
    }

    uint64_t vma_top = 0;
    KURD_t sk = process_map_stack(p, &vma_top);
    if (error_kurd(sk)) {
        pr_err("[uproc] user stack setup failed -> rollback\n");
        process_release_resources(p, nullptr);
        return fail(sk);
    }

    /* ── 初始栈：Linux x86_64 契约（argv + envp + auxv）──
     * 只预置 [rsp, vma_top) 覆盖的栈顶页；参数超限在写栈前已拒绝。失败由
     * process_release_resources 统一回滚预置页/PCB/task（不进入 ready_queue）。 */
    initial_stack_spec stack_spec{};
    stack_spec.path = pkg->path;
    stack_spec.argv = pkg->argv;
    stack_spec.argc = pkg->argc;
    stack_spec.envp = pkg->envp;
    stack_spec.envc = pkg->envc;

    uint64_t rsp = 0;
    KURD_t bk = process_build_initial_stack(p, &img, stack_spec, &rsp);
    if (error_kurd(bk)) {
        pr_err("[uproc] initial stack build failed reason=%u raw=0x%llx -> rollback\n",
               static_cast<unsigned>(bk.reason),
               static_cast<unsigned long long>(kurd_get_raw(bk)));
        process_release_resources(p, nullptr);
        return fail(bk);
    }

    /* ── 发布到目标核 ── */
    uint64_t tid = INVALID_TID;
    KURD_t lk = launch_process(p, img.entry, rsp, pkg->launch_pid,
                               (pkg->launch_flags & Scheduler::LAUNCH_PREEMPT) != 0,
                               &tid);
    if (error_kurd(lk)) {
        process_release_resources(p, nullptr);
        return fail(lk);
    }

    /* 从这里起进程可能已在另一核开始执行：只能引用 tid，不得再碰 p / task。 */
    pr_notice("[uproc] created tid=%llu launch_pid=%u entry=0x%llx rsp=0x%llx\n",
              static_cast<unsigned long long>(tid),
              static_cast<unsigned>(pkg->launch_pid),
              static_cast<unsigned long long>(img.entry),
              static_cast<unsigned long long>(rsp));

    if (kurd != nullptr) *kurd = uproc::ok(uproc::ev::LAUNCH);
    return tid;
}
