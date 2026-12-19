/**
 * e1000e_kshell_commands.cpp — kshell `e1000e` 命令面：模块总述 + 顶层分发
 *
 * 本文件只留「总述 + 分发 + 命令表 + 注册」。子命令实现按职责拆到同目录的
 * e1000e_kshell_{job,support,online,hello,diag}.cpp，共享声明在
 * e1000e_kshell_internal.hpp（拆分是纯移动，正文与格式串逐字未改）。
 *
 * 本文件只做编排与输出，不含任何寄存器时序（时序归 device_v1_*.cpp）。
 * 子命令：
 *   e1000e online [BDF]   定位 → 静默 → TX 环就绪（对象只构造一次，之后复用）
 *                         省略 BDF 时按 class 02/00 + vendor Intel 自动定位，
 *                         让 CI（QEMU 82574L）与实体机（I219）共用同一份脚本；
 *                         自动定位只负责找 BDF，家族门禁由 probe() 的写段入口判定。
 *   e1000e offline        停 TX → 零环回读 → 释放环内存 → quiesced
 *   e1000e phy [BDF]      只读取证（H0）：PHY ID + FWSM/EXTCNF/CTRL/STATUS/
 *                         RAR0/PBA；没有已映射对象时用只读临时挂载
 *   e1000e phyrd <page> <reg>   H1：经 family profile 读一条 PHY 寄存器
 *   e1000e phywr <page> <reg> <value>
 *                         H1：经 family profile 写一条 PHY 寄存器（DANGEROUS），
 *                         写完回读校验；没有 profile（I219）时明确报错
 *   e1000e hello [cycles] H3：发 cycles 轮 25 B hello 帧（0x88b5 / "Hello,World"），
 *                         每轮等 DD 并打一条 `tx_hello` 契约行（默认 3，上限 8）
 *   e1000e status         phase / 设备 ID / link 观测 / TX 统计 / 关键寄存器
 *   e1000e regs           寄存器快照（诊断用，不做写操作）
 *
 * H1.5（2026-11-26）：**命令不再阻塞**。
 * ------------------------------------
 * 计划 §3 H1.5 的规则：命令处理函数里不允许任何无界等待。`online` 是作业
 * 启动器：命令只做参数校验 + 起一个 per-job
 * kthread 就返回（打印 `job: start id=<n> kind=<x>`），执行体在 kthread 里跑
 * （`probe()` / `tx_wait_on()` 都是可能永久阻塞的）。`status` 收割作业日志并
 * 打印作业状态，`offline` / `phy*` 在作业 pending 时直接 BUSY。
 * 单设备单作业：不做队列、不做 join —— 这正是「shell 始终可用」的代价与前提。
 *
 * 作业日志为什么另起一个静态环：作业体不能持有命令的 `exec_log_slice`
 * （命令返回即失效）。作业体写两份 —— `klog::printk`（真机 log flush 落盘）
 * 与 8 KiB 静态文本环（shell 线程的 `status` 逐行收割到命令切片）。
 *
 * 第一跳刻意不提供 irq：`IMC=~0` 恒关，纯粹用轮询验证
 * 「提交 → 硬件写回 DD → 回收 → handle 完成」这条闭环。
 * （R0.5 补了只读的 `e1000e nvm <word> [count]`：PHY 平台配置的取证需要
 *  逐字节对账 NVM，它不写任何持久状态，风险与 `phyrd` 同级。）
 *
 * 正式 RX（2026-12-01）：`online` 内建环并常开，ISR 分类后交给
 * `src/net/spdb/` 等协议前端注册的 sink；kshell 的 rx/rx_d1/rx_d2/rxbad
 * 脚手架已删除。
 * H1 起 `status` 会打印 link 观测（BMSR + STATUS），但 link **不参与**
 * online 的成败判断。
 *
 * 对象存放：`e1000e_device_v1_t` 内含自指针位图，禁止拷贝/移动，也不能靠
 * 全局 C++ 构造函数。这里用静态存储 + placement new，且**只在 online 时
 * 构造一次**：offline/probe 循环复用同一个对象，generation 不被清零。
 */

#include "e1000e_kshell_internal.hpp"

#include "log/printk.h"
#include "shell/kshell_v2.h"

// 写 PHY 的调试命令（phywr / phymod）默认**不进命令表**。
// 需要时取消下一行注释、重新构建；只在这一个文件里开关。
// #define E1000E_ENABLE_PHY_WRITE_CMDS

namespace e1000e_shell {

namespace {


int cmd_e1000e(const line_t* line, exec_log_slice& out)
{
    if (line == nullptr || line->token_count < 2) {
        out.print(klog::level::ERROR,
#if defined(E1000E_ENABLE_PHY_WRITE_CMDS)
                  "[e1000e] usage: e1000e online [BDF] | offline | phy [BDF] | "
                  "phyrd <page> <reg> | phywr <page> <reg> <value> | "
                  "phymod <page> <reg> <or> <and> | hello [cycles] | "
                  "status | jobs | regs\n");
#else
                  "[e1000e] usage: e1000e online [BDF] | offline | phy [BDF] | "
                  "phyrd <page> <reg> | hello [cycles] | "
                  "status | jobs | regs\n");
#endif
        return fail();
    }

    if (tok_is(line->tokens[1], "online"))
        return do_online(line, out);
    if (tok_is(line->tokens[1], "offline"))
        return do_offline(out);
    if (tok_is(line->tokens[1], "phy"))
        return do_phy(line, out);
    if (tok_is(line->tokens[1], "phyrd"))
        return do_phyrd(line, out);
#if defined(E1000E_ENABLE_PHY_WRITE_CMDS)
    if (tok_is(line->tokens[1], "phywr"))
        return do_phywr(line, out);
    if (tok_is(line->tokens[1], "phymod"))
        return do_phymod(line, out);
#endif
    if (tok_is(line->tokens[1], "hello"))
        return do_hello(line, out);
    if (tok_is(line->tokens[1], "status"))
        return do_status(out);
    if (tok_is(line->tokens[1], "jobs"))
        return do_jobs(out);
    if (tok_is(line->tokens[1], "nvm"))
        return do_nvm(line, out);
    if (tok_is(line->tokens[1], "emird"))
        return do_emird(line, out);
    if (tok_is(line->tokens[1], "regs")) {
        if (g_dev == nullptr || g_dev->phase() < e1000e_device_v1_t::phase_t::located) {
            out.print(klog::level::ERROR, "[e1000e] regs: not located\n");
            return fail();
        }
        do_regs(out, *g_dev, job_is_pending());
        return 0;
    }

    out.print(klog::level::ERROR,
              "[ERROR] e1000e: unknown subcommand "
#if defined(E1000E_ENABLE_PHY_WRITE_CMDS)
              "(online / offline / phy / phyrd / phywr / phymod / hello / "
              "status / jobs / regs / nvm / emird)\n");
#else
              "(online / offline / phy / phyrd / hello / "
              "status / jobs / regs / nvm / emird)\n");
#endif
    return 0;
}

KSH_V2_INT_HANDLER(cmd_e1000e_legacy, cmd_e1000e)

const kshell_v2_cmd_t g_e1000e_v2_command_table[] = {
    {"e1000e",
#if defined(E1000E_ENABLE_PHY_WRITE_CMDS)
     "Intel e1000e (82574): online [BDF] | offline | phy [BDF] | "
     "phyrd <page> <reg> | phywr <page> <reg> <value> (DANGEROUS) | "
     "phymod <page> <reg> <or> <and> (DANGEROUS) | "
     "hello [cycles] | status | jobs | regs | "
     "nvm <word> [count] | emird <emi_addr>",
#else
     "Intel e1000e (82574): online [BDF] | offline | phy [BDF] | "
     "phyrd <page> <reg> | hello [cycles] | status | jobs | regs | "
     "nvm <word> [count] | emird <emi_addr>",
#endif
     cmd_e1000e_legacy, command_risk_level_t::SAFE, false},
};

}  // namespace


}  // namespace e1000e_shell

/// 命令面注册入口（kshell_v2 在 `kshell_v2::register_builtin_commands()` 里
/// `extern` 声明后调用，因此必须是全局命名空间的符号）。
void register_e1000e_kshell_v2_commands()
{
    using namespace e1000e_shell;   // 命令表与作业回调都在这个内部命名空间里

    kshell_v2::command_register_table(
        g_e1000e_v2_command_table,
        sizeof(g_e1000e_v2_command_table) / sizeof(g_e1000e_v2_command_table[0]));

    // H1.5：把「还有作业在跑吗」登记到脚本前端（模块无关接口）。
    // 于是每行命令前前端会做一次有界等待，等待前先 `log flush`：即使作业被
    // 永久挂住，shell 也能继续执行、日志也已经在盘上。
    const kshell_v2_job_ops job_ops{
        kJobFrontendName, job_frontend_pending, job_frontend_result, nullptr };
    (void)kshell_v2_job_register(job_ops);
}

