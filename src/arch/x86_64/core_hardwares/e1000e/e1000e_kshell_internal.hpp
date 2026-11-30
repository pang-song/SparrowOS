#pragma once
/**
 * e1000e_kshell_internal.hpp — kshell `e1000e` 命令面的**内部**契约（私有头）
 *
 * 为什么有它：`e1000e_kshell_commands.cpp` 曾经是一个 2142 行的单文件，
 * 里面混了四层东西——作业基础设施、共享解析/命名工具、六条重命令、诊断
 * 与分发。按「每条重命令一个文件」拆开后，作业状态机、设备句柄、共享帧
 * 缓冲必须只有一份定义，所以把跨 TU 的声明收进这个头。
 *
 * 它不是对外契约，也不进 `src/include/`：只有本目录的
 * `e1000e_kshell_*.cpp` 包含它。命令面的用户（脚本 / 前端）只认
 * `register_e1000e_kshell_v2_commands()` 与命令表。
 *
 * 拆分地图
 * --------
 *   e1000e_kshell_commands.cpp  模块总述 + 顶层分发 + 命令表 + 注册
 *   e1000e_kshell_job.cpp       单设备单作业状态机 + 8 KiB 静态文本环
 *   e1000e_kshell_support.cpp   设备句柄 / 解析 / 命名 / 自动定位 / 共享帧缓冲
 *   e1000e_kshell_online.cpp    online / offline（生命周期命令）
 *   e1000e_kshell_tx.cpp        tx / txhold（提交 → 等 DD，含 txhold 放行脚手架）
 *   e1000e_kshell_hello.cpp     hello（25 B 契约帧）
 *   e1000e_kshell_burst.cpp     burst（环回收压测，独立 DMA 区）
 *   e1000e_kshell_rx.cpp        rx（R0 / D0 裸轮询验证）
 *   e1000e_kshell_diag.cpp      status / jobs / regs / phy / phyrd / phywr
 *
 * 命名空间：所有定义都在 `e1000e_shell` 里（原来是匿名命名空间）。文件私有
 * 的辅助项仍放在各 .cpp 的内层匿名命名空间，不进这个头。
 */
#include <stdint.h>

#include "abi/os_error_definitions.h"                        // set_result_fail_and_error_level
#include "arch/x86_64/PCIe/pcie_config.h"                     // pcie_cfg::bdf_t
#include "arch/x86_64/core_hardwares/e1000e/device_v1.hpp"    // e1000e_device_v1_t / e1000e_log_sink
#include "log/exec_log_slice.h"                               // exec_log_slice&
#include "shell/kshell_commands.h"                            // line_t / token_t
#include "memory/memory_base.h"                               // phyaddr_t

namespace e1000e_shell {

// ── 公共失败返回 ─────────────────────────────────────────────────
/// kshell handler 的失败返回：result 字段非 0，脚本前端据此计入 failed。
inline KURD_t fail() { return set_result_fail_and_error_level(KURD_t{}); }

// ── 静态设备实例（定义在 support.cpp）─────────────────────────────
// 对象内含自指针位图 → 禁止拷贝/移动；静态存储 + placement new（只在首次
// online / phy 时构造一次，之后 offline/probe 循环复用，generation 不清）。
alignas(64) extern uint8_t g_dev_storage[sizeof(e1000e_device_v1_t)];
extern e1000e_device_v1_t* g_dev;
extern pcie_cfg::bdf_t     g_bdf;

// ── 作业模型（定义在 job.cpp；状态机是单例，不许按命令拆）──────────
enum class job_kind_t : uint8_t { none = 0, online, tx, txhold, hello, burst, rx, rx_d1, rx_d2 };
enum class job_state_t : uint8_t { idle = 0, pending, done, failed };

struct job_snapshot_t
{
    job_state_t state;
    job_kind_t  kind;
    uint32_t    id;
    uint64_t    rc;
    uint32_t    len;
    uint32_t    n;
};

const char* job_kind_name(job_kind_t k);
const char* job_state_name(job_state_t s);

job_snapshot_t job_snapshot();
bool           job_is_pending();
void           job_finish(job_kind_t kind, uint32_t id, uint64_t rc);
bool           refuse_if_job_busy(exec_log_slice& out, const char* what);

/// 作业体日志出口（klog 持久环 + 8 KiB 静态环）；正文格式与命令路径一致。
void job_note(uint8_t level, const char* fmt, ...) __attribute__((format(printf, 2, 3)));

/// device 侧的 `e1000e_log_sink` 作业实现（PHY 段等逐行日志）。
extern const e1000e_log_sink g_job_log_sink;

/// `status` 收割静态环：取一行（整行消费，含 '\n'）；0 = 环空。
uint32_t job_log_pop_line(char* dst, uint32_t cap);

typedef KURD_t (*job_body_fn)(void*);

/// 起一个 per-job kthread。成功返回 true 并写 out_id；失败回滚为 idle。
bool job_launch(job_kind_t kind, job_body_fn body, uint32_t len, uint32_t n,
                uint32_t* out_id, exec_log_slice& out);

/// 前端作业表名（`kshell_v2_job_register` 用）。
extern const char* const kJobFrontendName;
bool job_frontend_pending(void* ud);
int  job_frontend_result(void* ud);

// ── 解析 / 命名 / 自动定位（定义在 support.cpp）───────────────────
bool tok_is(const token_t& t, const char* s);
bool token_u32(const token_t& t, uint32_t limit, uint32_t* out);
bool parse_bdf(const token_t& t, pcie_cfg::bdf_t* out);
bool same_bdf(const pcie_cfg::bdf_t& a, const pcie_cfg::bdf_t& b);

const char* phase_name(e1000e_device_v1_t::phase_t p);
const char* link_name(e1000e_device_v1_t::link_state_t s);

/// 无 BDF 自动定位（Intel vendor + class 02/00，唯一命中）。
struct auto_locate_ctx
{
    pcie_cfg::bdf_t first{};
    uint32_t        count = 0;
};
void auto_locate_cb(const pcie_cfg::bdf_t& bdf, void* ud);
bool auto_locate_one(exec_log_slice& out, pcie_cfg::bdf_t* out_bdf);

// ── 共享帧缓冲与参数上界 ─────────────────────────────────────────
/// H4：单帧最大 L2 长度（含 14 B 头、不含 FCS）。
/// 直接取驱动 public 常量，命令面与准入判据不会漂移。
constexpr uint32_t kMaxFrameLen =
    e1000e_device_v1_t::default_max_frame_bytes;   // 9014

/// tx / hello 共用的那块 DMA 缓冲（多个描述符共享同一块内容）。
extern phyaddr_t g_frame_pa;
extern uint8_t*  g_frame_va;
bool ensure_frame_buffer(uint16_t len);

// ── 作业体（各自定义在本命令的文件里）─────────────────────────────
//
// 作业体只碰 g_dev 与硬件，**不碰任何命令的 exec_log_slice**（命令启动作业后
// 立即返回，切片随之失效）。日志统一走 g_job_log_sink：klog 持久环一份 +
// 8 KiB 静态环一份，由 `e1000e status` 收割上串口。
//
// 与 H1 同步路径的正文一致性：作业体用的**还是 H1 那些格式串**（probe 的 PHY
// 段日志、submit_and_wait 的 tx 行），一行都没改写；变的只是出口。
//
/// online / hello 共用的 probe 入口（正文与 H1 一致，只换日志落点）。
loc_code_t probe_in_job();
KURD_t online_body(void*);
KURD_t tx_body(void*);
KURD_t hello_body(void*);
KURD_t burst_body(void*);
KURD_t rx_body(void*);
KURD_t rx_d1_body(void*);
KURD_t rx_d2_body(void*);

// ── 子命令处理器（顶层分发表在 commands.cpp）───────────────────────
KURD_t do_online(const line_t* line, exec_log_slice& out);
KURD_t do_offline(exec_log_slice& out);
KURD_t do_phy(const line_t* line, exec_log_slice& out);
KURD_t do_phyrd(const line_t* line, exec_log_slice& out);
KURD_t do_phywr(const line_t* line, exec_log_slice& out);
KURD_t do_phymod(const line_t* line, exec_log_slice& out);
KURD_t do_tx(const line_t* line, exec_log_slice& out, bool hold_delivery);
KURD_t do_hello(const line_t* line, exec_log_slice& out);
KURD_t do_burst(const line_t* line, exec_log_slice& out);
KURD_t do_rx(const line_t* line, exec_log_slice& out);
KURD_t do_rxbad(const line_t* line, exec_log_slice& out);
KURD_t do_rx_d1(const line_t* line, exec_log_slice& out);
KURD_t do_rx_d2(const line_t* line, exec_log_slice& out);
KURD_t do_status(exec_log_slice& out);
KURD_t do_jobs(exec_log_slice& out);
KURD_t do_nvm(const line_t* line, exec_log_slice& out);
KURD_t do_emird(const line_t* line, exec_log_slice& out);
void   do_regs(exec_log_slice& out, const e1000e_device_v1_t& d, bool job_pending);

}  // namespace e1000e_shell
