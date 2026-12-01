#pragma once
/**
 * r8169_kshell_internal.hpp — kshell `r8169` 命令面的**私有**跨 TU 声明
 *
 * 只给本目录的 `r8169_kshell_*.cpp` 用，不进 `src/include/`：
 *   · `r8169_kshell_commands.cpp` 持有设备对象 `g_dev` 与生命周期命令；
 *   · `r8169_kshell_job.cpp` 持有后台 TX 作业状态机与作业体。
 *
 * 为什么拆作业：命令处理函数**不允许任何无界等待**
 * （`Docs/kshell_v2/SCRIPT_FRONTEND_DRAFT.md` §2.5）。`tx_wait_on` 是无超时
 * 阻塞原语；3000 帧的阻塞压测若放在 handler 里，一挂就把 kshell 线程一起
 * 带走，脚本再也无法继续取证。作业体的纪律是：
 *   · 阻塞动作只跑在独立 kthread；
 *   · shell 只做「启动 / 查询 / 收尸」，永不 join；
 *   · 作业有预算，超预算由 shell 侧宣告失败，而不是假装还在跑。
 */

#include <stdint.h>

#include "arch/x86_64/core_hardwares/r8169/r8169_device_v1.hpp"
#include "log/exec_log_slice.h"
#include "shell/kshell_commands.h"

namespace r8169_shell {

using r8169_v1 = r8169_device_v1_t;

/// 命令面持有的设备对象（未 online 时为 nullptr）。定义在 commands.cpp。
r8169_v1* device();

/// 作业状态机（定义在 job.cpp）。
bool job_busy();

/// `r8169 tx burst <len> <n> [budget_ms]` —— 启动后台阻塞压测。
KURD_t do_tx_burst(const line_t& line, exec_log_slice& out);

/// `r8169 tx job` —— 只读快照 + 收割作业日志；未完成/超预算 = 本条命令失败。
KURD_t do_tx_job(exec_log_slice& out);

/// 把「还有作业在跑吗」登记到脚本前端（模块无关接口）。
void register_job_frontend();

}  // namespace r8169_shell
