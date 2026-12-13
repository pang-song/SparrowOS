/* ════════════════════════════════════════════════════════════════════════
 * user/process_create.cpp — 用户进程一条龙创建 + 目标核入队（编排层）
 *
 * 2026-12-08 拆分后本文件只剩编排：
 *   elf_image_load      （user/elf_image.cpp）   查表 + 解包 + 严格校验
 *   create_process_objects（本文件）              PCB / task / AS / vm
 *   process_map_segments（user/process_map.cpp） 逐 PT_LOAD
 *   process_map_stack   （user/process_map.cpp） 16 KiB 用户栈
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
#include "Scheduler/out_ring.h"
#include "Scheduler/kthread_abi.h"
#include "Scheduler/per_processor_scheduler.h"
#include "Scheduler/process_teardown.h"

#include "ummu/ummu.h"                     // ummu_init

#include "memory/AddresSpace.h"
#include "memory/main_phyaddr_access_window.h"

#include "log/printk.h"

#include "user/elf_image.h"
#include "user/process_map.h"
#include "user/uproc.h"

#include "vfs/view.h"                      // vfs_view_get（pkg->view 取引用）
#include "vfs/open.h"                      // vfs_open（fd 0/1/2 标准文件）
#include "vfs/file.h"                      // file_t / vfs_file_put
#include "vfs/fd_table.h"                  // vfs_fd_alloc
#include "abi/usercall_abi.h"              // O_RDONLY / O_WRONLY / O_TRUNC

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

/* ── fd 0/1/2：标准文件安装（0.2.0.x D-3 / D15）──
 * 依次打开 `/stdin.txt`（只读）、`/stdout.txt`（写 + truncate）、
 * `/stderr.txt`（写 + truncate），并装成 fd 0/1/2。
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
        const char* path;
        uint32_t    flags;
    };
    /* 数组顺序即 fd 号。O_TRUNC 让每次 spawn 清空上一次的输出；uexec 在
     * 下一次 spawn 之前就同步收尸 + dump，所以本次输出不会被下一次清掉。 */
    static const std_file kFiles[3] = {
        {"/stdin.txt",  O_RDONLY},
        {"/stdout.txt", O_WRONLY | O_TRUNC},
        {"/stderr.txt", O_WRONLY | O_TRUNC},
    };

    for (uint32_t want = 0; want < 3; ++want) {
        file_t* f = nullptr;
        const int oret = vfs_open(view, nullptr, kFiles[want].path,
                                  kFiles[want].flags, 0644, &f);
        if (oret < 0) {
            pr_err("[uproc] stdio open %s (fd %u) failed rc=%d\n",
                   kFiles[want].path, (unsigned)want, oret);
            return oret;
        }

        int fd = -1;
        const int aret = vfs_fd_alloc(p, f, &fd);
        if (aret < 0) {
            pr_err("[uproc] stdio fd alloc %s failed rc=%d\n",
                   kFiles[want].path, aret);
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
                                vfs_view_t* view)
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

    /* cwd 初始 = 进程 view 的根 `/`（D14）：持 mnt + dentry 各一个引用。
     * view 没有根（自动挂载失败）时 cwd 保持空，VFS 调用按 -ENOENT 处理。 */
    if (view != nullptr && view->root != nullptr) {
        p->cwd.mnt    = view->root;
        p->cwd.dentry = view->root->mnt_root;
        path_get(p->cwd);
    }

    /* ── fd 0/1/2：标准文件（D-3 / D15）──
     * 有 view + 根才装；view == nullptr 时跳过（进程无 VFS，uexec 本来就会
     * 先失败）。标准文件缺一个就整体失败：宁可 spawn 报 -ENOMEM/-ENOENT，
     * 也不给进程一个「以为 stdout 是文件、其实是 EBADF」的半吊子起点。 */
    if (view != nullptr && view->root != nullptr) {
        const int sret = install_stdio_fds(p, view);
        if (sret < 0) {
            pr_err("[uproc] install stdio fds failed rc=%d -> rollback\n", sret);
            process_release_resources(p, nullptr);   /* 排空 fd 表 + 放 view */
            elf_image_release(&img);                 /* 镜像尚未转移 */
            return nullptr;
        }
    }
    /* 镜像所有权：PCB 从此刻起负责归还。 */
    p->image_pbase = img.pbase;
    p->image_size  = img.size;
    p->image_pages = img.pages;
    img.pbase = 0;

    p->leader = task::basic_constructor(task_name);
    if (p->leader == nullptr) {
        pr_err("[uproc] task alloc failed\n");
        process_release_resources(p, nullptr);
        return nullptr;
    }
    p->pid = p->leader->get_tid();
    p->tgid = p->pid;
    /* 0.1 线程集合：创建时链上 leader，计数 1。后续 thread_spawn 在
     * threads_lock 内追加。 */
    p->threads = p->leader;
    p->thread_count = 1;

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

    pr_info("[uproc] pid=%llu as=%p vm=%p\n",
            static_cast<unsigned long long>(p->pid),
            static_cast<void*>(p->as), static_cast<void*>(p->vm));
    return p;
}

/* user_task_init + user_task_launch（= 发布到 launch_pid 的 ready_queue）。 */
KURD_t launch_process(process* p, uint64_t entry, uint64_t stack_top,
                      uint32_t launch_pid, bool kick_immediate, uint64_t* tid)
{
    KURD_t uk = user_task_init(p->leader, p, entry, stack_top);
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
 * creat_user_process — 用户进程唯一创建入口（对标 creat_kthread）
 * ════════════════════════════════════════════════════════════════════════ */
uint64_t creat_user_process(const user_process_creating_package* pkg, KURD_t* kurd)
{
    auto fail = [kurd](KURD_t k) -> uint64_t {
        if (kurd != nullptr) *kurd = k;
        return INVALID_TID;
    };

    if (pkg == nullptr || pkg->path == nullptr || pkg->path[0] != '/') {
        pr_err("[uproc] path must be absolute (/...)\n");
        return fail(uproc::fail(uproc::EINVAL, uproc::ev::LOOKUP));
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

    /* ── 镜像：查表 + FPA exact 解包 + 严格校验 ── */
    elf_image img;
    KURD_t ik = elf_image_load(pkg->path, &img);
    if (error_kurd(ik)) return fail(ik);

    /* ── PCB / task / AS / vm ── */
    char default_name[64];
    const char* task_name = pkg->name;
    if (task_name == nullptr) {
        build_task_name(pkg->path, default_name, sizeof(default_name));
        task_name = default_name;
    }

    process* p = create_process_objects(img, task_name, pkg->view);
    if (p == nullptr) {
        /* create_process_objects 已把镜像释放（或转移后由 teardown 释放）。 */
        return fail(uproc::fail(uproc::ENOMEM, uproc::ev::PROCESS));
    }
    p->leader->affinity = pkg->affinity;   // 必须早于 user_task_launch

    /* ── 用户输出环：两条环建好才发布；失败走统一回滚（teardown 幂等释放）── */
    KURD_t ok = out_ring_init_all(p);
    if (error_kurd(ok)) {
        pr_err("[uproc] out_ring_init_all failed -> rollback\n");
        process_release_resources(p, nullptr);
        return fail(ok);
    }

    /* ── 地址空间铺设：PT_LOAD + 用户栈 ── */
    KURD_t mk = process_map_segments(p, img.segs, img.nload, p->image_pbase);
    if (error_kurd(mk)) {
        process_release_resources(p, nullptr);
        return fail(mk);
    }

    uint64_t stack_top = 0;
    KURD_t sk = process_map_stack(p, &stack_top);
    if (error_kurd(sk)) {
        pr_err("[uproc] user stack setup failed -> rollback\n");
        process_release_resources(p, nullptr);
        return fail(sk);
    }

    /* ── 发布到目标核 ── */
    uint64_t tid = INVALID_TID;
    KURD_t lk = launch_process(p, img.entry, stack_top, pkg->launch_pid,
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
              static_cast<unsigned long long>(stack_top));

    if (kurd != nullptr) *kurd = uproc::ok(uproc::ev::LAUNCH);
    return tid;
}
