#pragma once

/* ════════════════════════════════════════════════════════════════════════
 * user/process_create.h — 用户进程「一条龙创建 + 目标核入队」（draft，非契约）
 *
 * 定位：用户态的 creat_kthread。
 *   creat_kthread：填 kthread 包 → 建 task → 发布到 target CPU 的 ready_queue。
 *   creat_user_process_exec：view 内 VFS 打开 ELF → 元数据严格校验 → 建
 *                       PCB/AS/VMA/用户栈/初始栈 argv+envp+auxv/uctx →
 *                       发布到 launch_pid 的 ready_queue。
 *                       （D2，2026-12-18：完全替代旧创建接口；
 *                       旧接口已于跳 4 删除。）
 *
 * 与 creat_kthread 的对称性：
 *   · 返回值    ：成功 = tid；失败 = INVALID_TID（没有任何东西被创建）。
 *   · 出参 rc   ：成功 0，失败为负 errno（调用方传 nullptr 表示不关心）。
 *   · target CPU：包里的 launch_pid，语义同 creat_kthread；affinity 同样在创建期
 *                 写入，0 = 不限制。
 *
 * 「原子」的准确含义（v0.0.0）：
 *   · 返回 INVALID_TID ⇒ inode 引用 / PCB / AS / VMA / 栈 / task 全部回滚，调用方无需
 *     做任何清理；进程从未进入过任何 ready_queue。
 *   · 构建期 task 已存在于 task_pool（`task::basic_constructor` 的既有行为），
 *     `ps` 可能瞬间看到一个 state=init 的 task；失败路径会立刻摘除。把 pid 分配
 *     推迟到 commit 需要 task_pool 提供「不插入池的构造」，属后续一笔，本文不做。
 *
 * 本层**不依赖 kshell**：
 *   · 不接收 exec_log_slice，不等待、不轮询、不回收；
 *   · 构建期日志走内核 pr_*（INFO 进环、ERROR/WARNING 上串口）；
 *   · 进程的「观察 / 收尸」是调用方职责（kshell `wait` 负责观察/收尸/dump，
 *     未来父进程由 wait4 / reaper 负责）。
 *
 * 纪律：
 *   · 零 STL / 零全局构造；非平凡对象 new T{}，POD 值初始化。
 *   · 锁序：process_vm_table.lock > pure_mem_t.lock；proxy.pages 的
 *     insert/clear 一律在 spinlock_interrupt_about_guard 内。
 *   · 失败路径只在「任务尚未成功 launch」时使用 rollback_user_process；
 *     launch 成功后所有权归 PCB，由 release_user_process 单点释放。
 * ════════════════════════════════════════════════════════════════════════ */

#include <stdint.h>

struct vfs_view_t;
struct path_t;

struct user_process_creating_package {
    /* 必填：进程 view 内绝对路径（'/' 开头）；经 VFS 打开（O_RDONLY）。 */
    const char* path;

    /* 目标核：首线程（= leader）发布到该核的 ready_queue。
     * 语义与 creat_kthread 的 launch_pid 完全一致。 */
    uint32_t launch_pid;

    /* 创建期 CPU 亲和掩码：位 i = 允许 CPU i，0 = 不限制。
     * 置位必须落在 [0, logical_processor_count) 内，且 launch_pid 必须在掩码内；
     * 违反时创建失败、不留任何资源（同 creat_kthread 口径）。 */
    uint64_t affinity;

    /* 任务名（可读前缀）。nullptr → 默认 "uproc:<path>"。
     * 仅借用指针：本函数在 task 构造时深拷贝。 */
    const char* name;

    /* [launch] 启动策略位（Scheduler::LAUNCH_PREEMPT）。0 = 只入队，等目标核
     * 下一个调度点认领。与 launch_pid 正交：只影响"入队后是否立刻踢目标核"，
     * 不改变落点。 */
    uint32_t launch_flags = 0;

    /* 进程的 namespace（借入）。nullptr = 无 view（装载直接失败 -ENOENT，
     * 不做无 VFS 的进程）。本函数成功时对 view 取 1 个引用；失败不消费。 */
    struct vfs_view_t* view = nullptr;

    /* [launch] 子进程初始 cwd（借用；调用期间有效）。nullptr = 进程 view 根 `/`。
     * 非空时必须属于 pkg->view（mnt && dentry && mnt->mnt_view == view）；
     * 否则创建失败（-ENOENT 语义，零残留）。
     * 成功时创建路径对该 path 取引用拷入 p->cwd；调用方保留自己的引用。 */
    const path_t* cwd = nullptr;

    /* 进程标记位（D6，2026-12-18）：写入 PCB::proc_flags；kshell 创生时置
     * PROC_FLAG_KSH_SPAWNED（定义在 Scheduler/process.h）。 */
    uint32_t proc_flags = 0;

    /* 初始栈 argv/envp（D2，2026-12-18；借用，仅创建调用期间有效）：
     *   · argv == nullptr 或 argc == 0 → 默认 argc=1、argv[0]=path；
     *   · envp == nullptr 或 envc == 0 → 空环境（用户栈仍写 envp NULL）；
     *   · 上限：argc ≤ 16、envc ≤ 32、单串（含 NUL）≤ 256 B、
     *     argv+envp 共享总字节预算 ≤ 16 KiB；超限在写用户栈页前拒绝。 */
    const char* const* argv = nullptr;
    uint32_t argc = 0;
    const char* const* envp = nullptr;
    uint32_t envc = 0;
};

/* D1（2026-12-18）：stdin/stdout/stderr 的 view 内规范路径。
 * fd 0 → `/stdin.txt`（全进程共享空桩）；fd 1 → `/stdout.<tid>.txt`；
 * fd 2 → `/stderr.<tid>.txt`。out 保证 NUL 结尾（cap 不足时截断）。
 * 创建期 install_stdio_fds 与 kshell 侧 dump（wait / logs）共用。 */
void user_stdio_file_path(char* out, uint32_t cap, uint32_t fd, uint64_t tid);

/* 创建用户进程并发布到 launch_pid 的 ready_queue。
 * 返回：成功返回有效 tid（> 0）且 *rc = 0；失败返回 INVALID_TID 且 *rc 为负
 * errno。rc 可为 nullptr（调用方不关心失败原因，日志仍在源点打印）。
 * 错误集合（*rc）：
 *   -EINVAL   参数非法：pkg/path 空或 path 非绝对、cwd 不属于 view 之外的
 *             字段非法、affinity 掩码含非法 CPU 位、launch_flags 含未定义位
 *   -ENOENT   pkg->view/path 无法解析到装载文件（含 cwd 不属于本 view）
 *   -ENOEXEC  ELF 校验失败或 VMA 插入冲突
 *   -ENOMEM   内存/配额不足（PCB/AS/VMA/宿主/task 分配失败）
 *   -EFAULT   初始栈写用户栈或回读自检失败
 *   -EIO      ummu 初始化失败或底层页表/宿主操作失败
 * 失败副作用：返回 INVALID_TID 时 inode 引用 / PCB / AS / VMA / 栈 / task 全部
 * 回滚，调用方无需清理；进程从未进入任何 ready_queue。
 * 成功返回时进程已在 launch_pid 的 ready_queue 上，随时可能在另一核开始执行；
 * 调用方此后不得再触碰构建期对象（PCB 归 scheduler / reaper 所有）。 */
uint64_t creat_user_process_exec(const user_process_creating_package* pkg, int* rc);
