/**
 * e1000e_kshell_commands.cpp — kshell `e1000e` 命令面（第一跳：TX 闭环）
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
 *   e1000e tx <len> <n>   提交一批 n 帧（同一块 DMA 缓冲），tx_wait_on 轮询完成
 *   e1000e hello [cycles] H3：发 cycles 轮 25 B hello 帧（0x88b5 / "Hello,World"），
 *                         每轮等 DD 并打一条 `tx_hello` 契约行（默认 3，上限 8）
 *   e1000e burst <len> <n>  H3.1：TX 压测（默认 64B / 1000 帧，n 上限 4096），
 *                         块大小由现场 `tx_free_slots()` 决定，逐块等 DD
 *   e1000e rx [ms]        R0 / D0：建 16 K 单描述符 RX 环并轮询 ms 毫秒，
 *                         打印 RCTL 回读、每帧 length/status、前 16 B 取样
 *                         （默认 3000 ms，上限 60000；不开中断、不建槽环）
 *   e1000e status         phase / 设备 ID / link 观测 / TX 统计 / 关键寄存器
 *   e1000e regs           寄存器快照（诊断用，不做写操作）
 *
 * H1.5（2026-11-26）：**命令不再阻塞**。
 * ------------------------------------
 * 计划 §3 H1.5 的规则：命令处理函数里不允许任何无界等待。于是 `online` /
 * `tx` / `txhold` 改成**作业启动器**：命令只做参数校验 + 起一个 per-job
 * kthread 就返回（打印 `job: start id=<n> kind=<x>`），执行体在 kthread 里跑
 * （`probe()` / `tx_wait_on()` 都是可能永久阻塞的）。`status` 收割作业日志并
 * 打印作业状态，`offline` / `phy*` 在作业 pending 时直接 BUSY。
 * 单设备单作业：不做队列、不做 join —— 这正是「shell 始终可用」的代价与前提。
 *
 * 作业日志为什么另起一个静态环：作业体不能持有命令的 `exec_log_slice`
 * （命令返回即失效）。作业体写两份 —— `klog::printk`（真机 log flush 落盘）
 * 与 8 KiB 静态文本环（shell 线程的 `status` 逐行收割到命令切片）。
 *
 * 第一跳刻意不提供 irq / nvm：`IMC=~0` 恒关，纯粹用轮询验证
 * 「提交 → 硬件写回 DD → 回收 → handle 完成」这条闭环。
 *
 * R0（2026-11-29）起补上**轮询式** RX：`e1000e rx <ms>` 只建环、排空、
 * 拆环，不接中断、不建 SpDB 槽环。它的唯一目的是 D0 —— 证明
 * `RCTL.BSEX=1 + SZ_16384` 在目标硬件上真能收整帧（草案 §9.1）。
 * 中断面与槽环从 R2 起接入，届时 `rx_service()` 改由 ISR 调用。
 * H1 起 `status` 会打印 link 观测（BMSR + STATUS），但 link **不参与**
 * online 的成败判断。
 *
 * 对象存放：`e1000e_device_v1_t` 内含自指针位图，禁止拷贝/移动，也不能靠
 * 全局 C++ 构造函数。这里用静态存储 + placement new，且**只在 online 时
 * 构造一次**：offline/probe 循环复用同一个对象，generation 不被清零。
 */
#include "arch/x86_64/core_hardwares/e1000e/device_v1.hpp"

#include "arch/x86_64/PCIe/pcie_config.h"
#include "Scheduler/kthread_abi.h"               // creat_kthread / kthread_sleep
#include "arch/x86_64/core_hardwares/e1000e/csr.hpp"
#include "arch/x86_64/core_hardwares/e1000e/csr_bits.hpp"  // ICR/IMS 位
#include "arch/x86_64/cpuid_intel.h"             // fast_get_processor_id
#include "log/exec_log_slice.h"
#include "log/printk.h"
#include "ktime.h"                               // get_microsecond_stamp（burst 计时）
#include "memory/FreePagesAllocator.h"
#include "memory/kpoolmemmgr.h"                  // placement new
#include "memory/main_phyaddr_access_window.h"   // PHYACC_VA
#include "memory/memory_base.h"
#include "shell/kshell_commands.h"
#include "shell/kshell_v2.h"
#include "util/lock.h"                       // spinlock_cpp_t / spinlock_interrupt_about_guard
#include "abi/os_error_definitions.h"        // set_result_fail_and_error_level

namespace {

namespace regs = e1000e_abi::regs;
namespace cbits = e1000e_abi::bits;

// IEEE 802.3 clause 22 位（Linux e1000e phy.h：BMCR_PDOWN / BMSR_LSTATUS）。
// 只用于 `e1000e phy` 的行内解码；寄存器访问在 device_v1_mmio.cpp / device_v1_phy.cpp。
constexpr uint16_t kBmcrPdown   = 0x0800;
constexpr uint16_t kBmsrLstatus = 0x0004;

/// kshell handler 的失败返回：result 字段非 0，脚本前端据此计入 failed。
KURD_t fail() { return set_result_fail_and_error_level(KURD_t{}); }

// ── 静态设备实例 ──────────────────────────────────────────────────
alignas(64) uint8_t g_dev_storage[sizeof(e1000e_device_v1_t)];
e1000e_device_v1_t* g_dev = nullptr;
pcie_cfg::bdf_t     g_bdf{};

// ════════════════════════════════════════════════════════════════════
// H1.5 作业模型：单设备单作业 + 静态文本环
//
// 为什么：计划 §3 H1.5 定死「kshell 命令处理函数里不允许任何无界等待」。
// `tx_wait_on()` 是**无超时阻塞**、PHY 段（H2）是秒级等待；一旦丢中断/丢唤醒，
// 跑在 shell 线程上就意味着 shell 再也发不出 `kglog` / `log flush`，外部拿不到
// 任何证据。所以阻塞体一律进独立 kthread，命令只启动/查询/放弃。
//
// 形态（设计方口径）：单设备单作业，idle/pending/done/failed 四态，同时只允许
// 一个；新命令遇 pending 直接 BUSY（**不排队、不等待**）。执行体 = per-job
// `creat_kthread`（沿用 txhold 的既有模式）：本跳只有一个生产者，常驻 worker
// 要额外引入作业队列与退出竞态，不划算。
//
// 日志：作业体不能持有命令的 exec_log_slice（命令返回即失效）。
//   · 写：`klog::printk` 一份（真机 log flush 落盘）+ 追加进 8 KiB 静态环；
//   · 读：`e1000e status` 把「未读」行逐行倒进命令切片（串口可见）。
// 环是单写（作业线程）单读（shell 线程），一把 spinlock 保护；**锁内只 memcpy**，
// 格式化与 printk 都在锁外（环锁是叶锁，见 Docs/LockDiscipline.md §四.2）。
// ════════════════════════════════════════════════════════════════════
enum class job_kind_t : uint8_t { none = 0, online, tx, txhold, hello, burst, rx };
enum class job_state_t : uint8_t { idle = 0, pending, done, failed };

const char* job_kind_name(job_kind_t k)
{
    switch (k)
    {
    case job_kind_t::online: return "online";
    case job_kind_t::tx:     return "tx";
    case job_kind_t::txhold: return "txhold";
    case job_kind_t::hello:  return "hello";
    case job_kind_t::burst:  return "burst";
    case job_kind_t::rx:     return "rx";
    default:                 return "none";
    }
}

const char* job_state_name(job_state_t s)
{
    switch (s)
    {
    case job_state_t::pending: return "pending";
    case job_state_t::done:    return "done";
    case job_state_t::failed:  return "failed";
    default:                   return "idle";
    }
}

constexpr uint32_t kJobLogBytes = 8192;      // 静态文本环容量（整行入、整行出）
const char* const  kJobFrontendName = "e1000e";  // 前端作业表里的名字

/// 静态文本环：单写单读，字节环 + 整行语义。
struct job_log_t
{
    spinlock_cpp_t lock;
    uint32_t       rd   = 0;   // 最老未读字节的环内下标
    uint32_t       wr   = 0;   // 下一个写入位置（环内下标）
    uint32_t       used = 0;   // 未读字节数
    char           buf[kJobLogBytes];
};

job_log_t g_job_log;        // 成员都有初值 → 常量初始化，无 .init_array
uint32_t  g_job_next_id = 0;

/// 单设备单作业的状态槽（写者 = shell 线程与作业线程，读者也包括 status）。
struct job_slot_t
{
    job_state_t state = job_state_t::idle;
    job_kind_t  kind  = job_kind_t::none;
    uint32_t    id    = 0;
    uint64_t    rc    = 0;     // 0 = 成功；非 0 = 失败（loc_code_t）
    uint32_t    len   = 0;     // tx / txhold 的参数
    uint32_t    n     = 0;
};

spinlock_cpp_t g_job_lock;
job_slot_t     g_job;

// ── 文本环：写侧整行入、读侧整行出 ──────────────────────────────────

/// 追加一整行（含 '\n'）。满时**整行**丢最老的（半行丢弃会让读侧看到半截正文）。
void job_log_append(const char* body, uint32_t len)
{
    if (body == nullptr || len == 0)
        return;
    if (len > kJobLogBytes)
        len = kJobLogBytes;                 // 单条比整个环还大：截断（不该发生）

    spinlock_interrupt_about_guard g(g_job_log.lock);

    while (g_job_log.used + len > kJobLogBytes && g_job_log.used > 0)
    {
        uint32_t skip = 0;
        while (skip < g_job_log.used &&
               g_job_log.buf[(g_job_log.rd + skip) % kJobLogBytes] != '\n')
            ++skip;
        if (skip < g_job_log.used) ++skip;  // 连换行一起丢
        else skip = g_job_log.used;         // 没有换行（不该发生）：全丢
        g_job_log.rd = (g_job_log.rd + skip) % kJobLogBytes;
        g_job_log.used -= skip;
    }

    uint32_t pos = g_job_log.wr;
    uint32_t src = 0;
    uint32_t left = len;
    while (left > 0)
    {
        const uint32_t chunk = (kJobLogBytes - pos < left) ? (kJobLogBytes - pos) : left;
        for (uint32_t i = 0; i < chunk; ++i)
            g_job_log.buf[pos + i] = body[src + i];
        pos = (pos + chunk) % kJobLogBytes;
        src  += chunk;
        left -= chunk;
    }
    g_job_log.wr   = pos;
    g_job_log.used += len;
}

/// 取一行（整行消费，含 '\n'）。返回拷贝到 dst 的字节数；0 = 环空。
/// 行比 cap 长时截断，但仍然消费整行，并保证最后一个是 '\n'（不粘行）。
uint32_t job_log_pop_line(char* dst, uint32_t cap)
{
    if (dst == nullptr || cap < 2)
        return 0;

    spinlock_interrupt_about_guard g(g_job_log.lock);
    if (g_job_log.used == 0)
        return 0;

    uint32_t span = 0;
    while (span < g_job_log.used &&
           g_job_log.buf[(g_job_log.rd + span) % kJobLogBytes] != '\n')
        ++span;
    const uint32_t take = (span < g_job_log.used) ? span + 1u : span;   // 含 '\n'

    uint32_t n = (take < cap - 1u) ? take : cap - 1u;
    for (uint32_t i = 0; i < n; ++i)
        dst[i] = g_job_log.buf[(g_job_log.rd + i) % kJobLogBytes];
    if (n > 0 && dst[n - 1] != '\n')
        dst[n - 1] = '\n';                  // 截断时补换行：一行一条记录，不粘行
    dst[n] = '\0';

    g_job_log.rd = (g_job_log.rd + take) % kJobLogBytes;
    g_job_log.used -= take;
    return n;
}

// ── 作业日志出口：持久环一份 + 静态环一份 ────────────────────────────
void job_emit(uint8_t level, const char* fmt, va_list ap)
{
    if (fmt == nullptr)
        return;

    char body[klog::LOG_LINE_MAX];
    const uint64_t packed = klog::vprintkv2(fmt, ap, body, (uint32_t)sizeof(body));
    uint32_t n = static_cast<uint32_t>(packed & 0xFFFFFFFFull);
    if (n >= static_cast<uint32_t>(sizeof(body)))
        n = static_cast<uint32_t>(sizeof(body)) - 1u;
    body[n] = '\0';

    // 顺序：先持久环（真机只认落盘日志），再静态环（shell 线程收割上串口）。
    klog::printk(static_cast<klog::level_t>(level), "%s", body);
    job_log_append(body, n);
}

/// 作业体自己的行（与设备日志同一个出口，正文格式与命令路径一致）。
void job_note(uint8_t level, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
void job_note(uint8_t level, const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    job_emit(level, fmt, ap);
    va_end(ap);
}

/// device 侧 `e1000e_log_sink` 的作业实现（PHY 段等逐行日志）。
void job_log_sink_print(void* ud, uint8_t level, const char* fmt, ...)
{
    (void)ud;
    va_list ap;
    va_start(ap, fmt);
    job_emit(level, fmt, ap);
    va_end(ap);
}

const e1000e_log_sink g_job_log_sink{ job_log_sink_print, nullptr };

// ── 作业状态：启动 / 完成 / 查询 ────────────────────────────────────

struct job_snapshot_t
{
    job_state_t state;
    job_kind_t  kind;
    uint32_t    id;
    uint64_t    rc;
    uint32_t    len;
    uint32_t    n;
};

job_snapshot_t job_snapshot()
{
    spinlock_interrupt_about_guard g(g_job_lock);
    return job_snapshot_t{ g_job.state, g_job.kind, g_job.id, g_job.rc,
                           g_job.len, g_job.n };
}

bool job_is_pending()
{
    spinlock_interrupt_about_guard g(g_job_lock);
    return g_job.state == job_state_t::pending;
}

/// 占坑（pending）+ 记参数，返回本次作业 id。调用方必须先确认空闲。
///
/// 环内容**不擦**（保留旧行，只由 `status` 按读游标消费）：新作业沿用同一个环
/// 与同一个 `rd`，于是「上一次没来得及收割的日志」不会丢，也不会盖掉新的。
uint32_t job_start(job_kind_t kind, uint32_t len, uint32_t n)
{
    spinlock_interrupt_about_guard g(g_job_lock);
    ++g_job_next_id;
    g_job.state = job_state_t::pending;
    g_job.kind  = kind;
    g_job.id    = g_job_next_id;
    g_job.rc    = 0;
    g_job.len   = len;
    g_job.n     = n;
    return g_job.id;
}

/// creat_kthread 失败：把坑退回 idle（不能留一个永远 pending 的假作业）。
void job_rollback_start()
{
    spinlock_interrupt_about_guard g(g_job_lock);
    g_job.state = job_state_t::idle;
    g_job.kind  = job_kind_t::none;
    g_job.rc    = 0;
}

/// 作业体收尾：先写日志（含 id/kind/rc），再翻状态 —— 于是「state 已翻」时
/// 那一行一定已经在环里，`status` 不会先看到 done 再补日志。
void job_finish(job_kind_t kind, uint32_t id, uint64_t rc)
{
    job_note(rc == 0 ? klog::level::INFO : klog::level::ERROR,
             "[e1000e] job: %s id=%u kind=%s rc=%lu\n",
             rc == 0 ? "done" : "failed",
             (unsigned)id, job_kind_name(kind), (unsigned long)rc);

    spinlock_interrupt_about_guard g(g_job_lock);
    g_job.state = (rc == 0) ? job_state_t::done : job_state_t::failed;
    g_job.rc    = rc;
}

// ── 前端注册用的两个回调（非阻塞，会话线程上下文）────────────────────
bool job_frontend_pending(void* ud)
{
    (void)ud;
    return job_is_pending();
}

int job_frontend_result(void* ud)
{
    (void)ud;
    spinlock_interrupt_about_guard g(g_job_lock);
    if (g_job.state == job_state_t::pending) return 0;   // 还没有结论
    return (g_job.state == job_state_t::failed) ? -1 : 0;
}

typedef KURD_t (*job_body_fn)(void*);

/// 起一个 per-job kthread。成功返回 true 并写 out_id；失败回滚为 idle。
bool job_launch(job_kind_t kind, job_body_fn body, uint32_t len, uint32_t n,
                uint32_t* out_id, exec_log_slice& out)
{
    const uint32_t id = job_start(kind, len, n);

    kthread_creating_package pkg{};
    pkg.func_raw   = (uint64_t)(uintptr_t)body;
    pkg.launch_pid = fast_get_processor_id();

    KURD_t kurd{};
    const uint64_t tid = creat_kthread(&pkg, &kurd);
    if (tid == INVALID_TID || error_kurd(kurd))
    {
        job_rollback_start();
        out.print(klog::level::ERROR,
                  "[e1000e] job: creat_kthread failed kind=%s\n", job_kind_name(kind));
        return false;
    }

    // 上一轮可能等超时过（前端本轮不再等它）；这是新作业，清掉标记，
    // 于是下一行命令前前端会重新做一次有界等待。
    (void)kshell_v2_job_reset_wait(kJobFrontendName);

    if (out_id != nullptr) *out_id = id;
    return true;
}

/// 作业 pending 时，会并行写硬件的命令一律 BUSY（不排队、不等待）。
bool refuse_if_job_busy(exec_log_slice& out, const char* what)
{
    const job_snapshot_t job = job_snapshot();
    if (job.state != job_state_t::pending)
        return false;
    out.print(klog::level::WARNING,
              "[e1000e] %s: BUSY — job id=%u kind=%s still pending "
              "(single device, single job; no queue, no wait)\n",
              what, (unsigned)job.id, job_kind_name(job.kind));
    return true;
}

// ── TX 用例的帧缓冲（DMA，多个描述符共享同一块内容）────────────────
phyaddr_t g_frame_pa = 0;
uint8_t*  g_frame_va = nullptr;
uint64_t  g_frame_bytes = 0;

/// H4：单帧最大 L2 长度（含 14 B 头、不含 FCS）。
/// 直接取驱动 public 常量，命令面与准入判据不会漂移。
constexpr uint32_t kMaxFrameLen =
    e1000e_device_v1_t::default_max_frame_bytes;   // 9014

/// 单帧缓冲：16 KiB（4 页）覆盖 9014 B 巨帧，还剩头部/对齐余量。
constexpr uint64_t kFrameBufferBytes = 16384;
constexpr uint16_t kTxCaseMaxFrames = 200;
/// H3 `e1000e hello [cycles]`：默认 3 轮（计划 D6），上限 8（命令参数错误而非截断）。
constexpr uint32_t kHelloDefaultCycles = 3;
constexpr uint32_t kHelloMaxCycles     = 8;

// ── H3.1 压测参数（计划 §3 H3.1 §4.2）──────────────────────────────
// 这些是**命令参数边界与日志节流**，不是硬件契约：
//   · 硬件契约（`tx_free_slots >= descs_count`）由 device_v1_tx.cpp 执行；
//   · 块大小一律现场由 `tx_free_slots()` 决定，**不在这里写死**。
constexpr uint32_t kBurstDefaultLen     = 64;
constexpr uint32_t kBurstDefaultN       = 1000;
constexpr uint32_t kBurstMaxN           = 4096;
constexpr uint32_t kBurstProgressStride = 256;   // 每累计这么多帧打一条进度
/// 单块的描述符数组容量。正常 take <= tx_desc_count-1（255，free_slots 上界）；
/// 取 256 = tx_desc_count 只是数组兜底，`take` 仍会被 clamp（不改变提交语义）。
constexpr uint32_t kBurstMaxBlock = 256;
/// 单帧最大长度（不含 FCS），与 `e1000e burst` 的命令参数上界一致。
/// H4 起跟随默认 MTU 9000 → 9014（原来 1514）。
constexpr uint32_t kBurstMaxLen   = kMaxFrameLen;
static_assert(kFrameBufferBytes >= kMaxFrameLen,
              "单帧 DMA 缓冲必须装得下最大帧");
/// burst 专用 DMA 区：每帧独立地址，stride = len，总字节 = 256 × 9014 ≈ 2.2 MiB。
constexpr uint64_t kBurstBufferBytes =
    (uint64_t)kBurstMaxBlock * (uint64_t)kBurstMaxLen;

// ── H3.1.1 burst 专用帧缓冲（每帧独立物理地址）────────────────────────
//
// 为什么不再复用 `g_frame_pa`：H3.1 实机里一批 255 个描述符全指向同一块缓冲，
// 批内帧逐字节相同，对端 pcap 少 1 帧时无法归因到具体帧（报告
// `../real_mechain_test/logs/20261126-2128_pslaptop_h31_burst.md` §3）。
// 这里按 `burst_pa + i * len` 给每帧独立地址，并在 payload 前 4 B 写大端 seq。
// tx / hello 的 `g_frame_pa` 不动，两套缓冲互不影响。
phyaddr_t g_burst_pa = 0;
uint8_t*  g_burst_va = nullptr;
uint64_t  g_burst_bytes = 0;

bool ensure_burst_buffer()
{
    if (g_burst_pa != 0)
        return true;

    buddy_alloc_params params = BUDDY_ALLOC_DEFAULT_FLAG;
    params.align_log2 = 12;
    KURD_t kurd{};
    g_burst_pa = FreePagesAllocator::alloc(
        kBurstBufferBytes, params, page_state_t::kernel_pinned, kurd);
    if (g_burst_pa == 0 || g_burst_pa == FreePagesAllocator::INVALID_ALLOC_BASE ||
        error_kurd(kurd)) {
        g_burst_pa = 0;
        return false;
    }
    g_burst_va = reinterpret_cast<uint8_t*>(
        static_cast<uintptr_t>(PHYACC_VA(g_burst_pa)));
    g_burst_bytes = kBurstBufferBytes;
    __builtin_memset(g_burst_va, 0, g_burst_bytes);
    return true;
}

/// 写第 `slot` 帧的固定部分：14 B 头 + 偏移 18..len-1 的图案。
/// seq 由调用方按块覆盖（`write_burst_seq`），这样每块只改 4 B。
void init_burst_frame(uint32_t slot, uint32_t len)
{
    uint8_t* f = g_burst_va + (uint64_t)slot * (uint64_t)len;
    for (uint32_t i = 0; i < 6; ++i)
        f[i] = 0xFF;                         // dst：广播
    f[6] = 0x02; f[7] = 0x00; f[8] = 0x5E;
    f[9] = 0x00; f[10] = 0x53; f[11] = 0x01; // src：本地管理地址
    f[12] = 0x88; f[13] = 0xB5;              // ethertype：与 tx 测试帧一致
    for (uint32_t i = 14; i < len; ++i)
        f[i] = (uint8_t)(0x40 + (i & 0x3F));
}

/// 偏移 14..17 = 大端 32 位 seq（需 len >= 18）。
void write_burst_seq(uint32_t slot, uint32_t len, uint32_t seq)
{
    uint8_t* f = g_burst_va + (uint64_t)slot * (uint64_t)len;
    f[14] = (uint8_t)(seq >> 24);
    f[15] = (uint8_t)(seq >> 16);
    f[16] = (uint8_t)(seq >> 8);
    f[17] = (uint8_t)seq;
}

bool same_bdf(const pcie_cfg::bdf_t& a, const pcie_cfg::bdf_t& b)
{
    return a.seg == b.seg && a.bus == b.bus && a.dev == b.dev && a.func == b.func;
}

const char* phase_name(e1000e_device_v1_t::phase_t p)
{
    switch (p) {
    case e1000e_device_v1_t::phase_t::absent:    return "absent";
    case e1000e_device_v1_t::phase_t::located:   return "located";
    case e1000e_device_v1_t::phase_t::quiesced:  return "quiesced";
    case e1000e_device_v1_t::phase_t::phy_ready: return "phy_ready";
    case e1000e_device_v1_t::phase_t::tx_ready:  return "tx_ready";
    case e1000e_device_v1_t::phase_t::failed:    return "failed";
    default:                                     return "?";
    }
}

const char* link_name(e1000e_device_v1_t::link_state_t s)
{
    switch (s) {
    case e1000e_device_v1_t::link_state_t::unknown: return "unknown";
    case e1000e_device_v1_t::link_state_t::down:    return "down";
    case e1000e_device_v1_t::link_state_t::up:      return "up";
    default:                                        return "?";
    }
}

bool tok_is(const token_t& t, const char* s)
{
    if (t.str == nullptr || s == nullptr)
        return false;
    size_t n = 0;
    while (s[n] != '\0')
        ++n;
    if (t.len != n)
        return false;
    for (size_t i = 0; i < n; ++i) {
        if (t.str[i] != s[i])
            return false;
    }
    return true;
}

bool parse_hex_span(const char* s, size_t n, uint32_t* out)
{
    if (s == nullptr || out == nullptr || n == 0 || n > 8)
        return false;
    uint32_t v = 0;
    for (size_t i = 0; i < n; ++i) {
        const char c = s[i];
        uint32_t d = 0;
        if (c >= '0' && c <= '9')       d = (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f')  d = (uint32_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F')  d = (uint32_t)(c - 'A' + 10);
        else                            return false;
        v = (v << 4) | d;
    }
    *out = v;
    return true;
}

/// 取一个非负整数 token（十进制 / 0x 十六进制 / 0b 二进制都接受；上限由调用方给）。
bool token_u32(const token_t& t, uint32_t limit, uint32_t* out)
{
    if (out == nullptr)
        return false;
    if (t.type != TOKEN_TYPE_NUM_DEC && t.type != TOKEN_TYPE_NUM_HEX &&
        t.type != TOKEN_TYPE_NUM_BIN)
        return false;
    if (t.num_value < 0 || t.num_value > static_cast<int64_t>(limit))
        return false;
    *out = static_cast<uint32_t>(t.num_value);
    return true;
}

bool parse_bdf(const token_t& t, pcie_cfg::bdf_t* out)
{
    if (out == nullptr || t.len == 0)
        return false;

    const char* parts[3] = { nullptr, nullptr, nullptr };
    size_t lens[3] = { 0, 0, 0 };
    int np = 0;
    size_t start = 0;
    for (size_t i = 0; i < t.len; ++i) {
        if (t.str[i] != ':')
            continue;
        if (np >= 2)
            return false;
        parts[np] = t.str + start;
        lens[np] = i - start;
        ++np;
        start = i + 1;
    }
    if (np == 0)
        return false;
    parts[np] = t.str + start;
    lens[np] = t.len - start;
    ++np;

    const char* bus_s = parts[0];
    size_t bus_n = lens[0];
    uint16_t seg = 0;
    if (np == 3) {
        uint32_t v = 0;
        if (!parse_hex_span(parts[0], lens[0], &v) || v > 0xFFFFu)
            return false;
        seg = (uint16_t)v;
        bus_s = parts[1];
        bus_n = lens[1];
    }

    const char* dev_s = parts[np - 1];
    size_t dev_n = lens[np - 1];
    const char* func_s = nullptr;
    size_t func_n = 0;
    for (size_t i = 0; i < dev_n; ++i) {
        if (dev_s[i] == '.') {
            func_s = dev_s + i + 1;
            func_n = dev_n - i - 1;
            dev_n = i;
            break;
        }
    }

    uint32_t bus = 0, dev = 0, func = 0;
    if (!parse_hex_span(bus_s, bus_n, &bus) || bus > 0xFFu)
        return false;
    if (!parse_hex_span(dev_s, dev_n, &dev) || dev > 31u)
        return false;
    if (func_s != nullptr &&
        (!parse_hex_span(func_s, func_n, &func) || func > 7u))
        return false;

    out->seg = seg;
    out->bus = (uint8_t)bus;
    out->dev = (uint8_t)dev;
    out->func = (uint8_t)func;
    return true;
}

// ── 无 BDF 自动定位（CI / 实体机共用脚本）────────────────────────
//
// 脚本前端不支持变量/分支，所以 BDF 不能写死在脚本里：QEMU 的 82574L
// 与 PSLaptop 的 I219 不在同一个位置。这里只按「Intel 以太网控制器」
// （vendor 0x8086 + PCI class base 0x02）找唯一个功能；找到后仍交给
// e1000e_device_v1_t::locate() 做家族门禁，**不放宽设备白名单**。
// 真机上若未来出现多颗 Intel 以太网，明确报多目标而不是猜一颗。
struct auto_locate_ctx
{
    pcie_cfg::bdf_t first{};
    uint32_t        count = 0;
};

void auto_locate_cb(const pcie_cfg::bdf_t& bdf, void* ud)
{
    auto* c = static_cast<auto_locate_ctx*>(ud);
    if (pcie_cfg::read16(bdf, 0x00) != 0x8086u)   // Vendor ID
        return;
    if (pcie_cfg::read8(bdf, 0x0B) != 0x02u)      // Class code（base class = network）
        return;
    if (pcie_cfg::read8(bdf, 0x0A) != 0x00u)      // Subclass 00 = Ethernet（排除 0280 Wi-Fi）
        return;
    ++c->count;
    if (c->count == 1)
        c->first = bdf;
}

/**
 * 一页 DMA 的测试帧：广播目的 + 固定源 MAC + 0x88B5 实验以太类型。
 * 内容写进 PHYACC 映射的物理页。
 *
 * cache 纪律（计划 §3 H3.4，x86 事实）：x86-64 上 PCIe DMA 对 WB 内存是
 * cache-coherent（设备读会 snoop CPU cache），所以默认**不需要** clflush、
 * 也不需要 invalidate；只有页面属性为 WC/UC 时才需要 sfence。真机若出现
 * 「描述符/帧内容不是我们写的那份」，先查页属性，不要先加无条件 clflush
 * （那会掩盖真正的问题）。
 */
bool ensure_frame_buffer(uint16_t len)
{
    if (len > kFrameBufferBytes)
        return false;

    if (g_frame_pa == 0) {
        buddy_alloc_params params = BUDDY_ALLOC_DEFAULT_FLAG;
        params.align_log2 = 12;
        KURD_t kurd{};
        g_frame_pa = FreePagesAllocator::alloc(
            kFrameBufferBytes, params, page_state_t::kernel_pinned, kurd);
        if (g_frame_pa == 0 || g_frame_pa == FreePagesAllocator::INVALID_ALLOC_BASE ||
            error_kurd(kurd)) {
            g_frame_pa = 0;
            return false;
        }
        g_frame_va = reinterpret_cast<uint8_t*>(
            static_cast<uintptr_t>(PHYACC_VA(g_frame_pa)));
        g_frame_bytes = kFrameBufferBytes;
        __builtin_memset(g_frame_va, 0, g_frame_bytes);
    }

    uint8_t* f = g_frame_va;
    for (uint32_t i = 0; i < 6; ++i)
        f[i] = 0xFF;                         // dst：广播
    f[6] = 0x02; f[7] = 0x00; f[8] = 0x5E;
    f[9] = 0x00; f[10] = 0x53; f[11] = 0x01; // src：本地管理地址
    f[12] = 0x88; f[13] = 0xB5;              // ethertype：实验用
    for (uint16_t i = 14; i < len; ++i)
        f[i] = (uint8_t)(0x40 + (i & 0x3F));
    return true;
}

// ── H3：hello 帧（25 B 逻辑帧，不含 FCS）────────────────────────────
//
// 契约（计划 §3.3 / §3.5；对端 LpVice `spdb-hello-recv` 逐字符对账）：
//   0..5   ff:ff:ff:ff:ff:ff
//   6..11  RAR0 MAC
//   12..13 0x88 0xB5（大端：先 88 后 B5）
//   14..24 "Hello,World"（11 B，无 NUL）
// H4 不影响 hello：帧长仍固定 25 B，只是共享缓冲从 4 KiB 抬到 16 KiB。
// `TCTL.PSP` 已置位 → 硬件补到 60 B；描述符 `IFCS` → 硬件加 FCS。
// 缓冲区**复用** `ensure_frame_buffer()` 那一块（g_frame_pa），不另开缓存。
constexpr uint16_t kHelloFrameBytes   = 25;
constexpr uint32_t kHelloPayloadBytes = 11;
/// 11 B 正文 + NUL：帧里只拷前 11 字节（契约要求无 NUL），日志用 `%s`。
constexpr char kHelloPayloadText[] = "Hello,World";
static_assert(sizeof(kHelloPayloadText) - 1 == kHelloPayloadBytes,
              "hello payload must be exactly \"Hello,World\" (11 B)");
static_assert(14 + kHelloPayloadBytes == kHelloFrameBytes,
              "hello frame = 14 B header + payload (no FCS)");

bool build_hello_frame(const uint8_t mac[6], uint16_t* len_out)
{
    if (mac == nullptr || len_out == nullptr)
        return false;
    if (!ensure_frame_buffer(kHelloFrameBytes) || g_frame_va == nullptr)
        return false;

    uint8_t* f = g_frame_va;
    for (uint32_t i = 0; i < 6; ++i)
        f[i] = 0xFF;                          // dst：广播
    for (uint32_t i = 0; i < 6; ++i)
        f[6 + i] = mac[i];                    // src：RAR0
    f[12] = 0x88;                             // ethertype 高字节先写
    f[13] = 0xB5;
    for (uint32_t i = 0; i < kHelloPayloadBytes; ++i)
        f[14 + i] = static_cast<uint8_t>(kHelloPayloadText[i]);

    *len_out = kHelloFrameBytes;
    return true;
}

// ── 测试脚手架：延迟放行线程（只为证明「等待者真的被 ISR 唤醒」）────
//
// 为什么需要它：TX 完成通常在 send 返回后极短时间内就到达（QEMU 用 0-delay
// 定时器投递延迟原因），kshell 往往还没来得及进 tx_wait_on 就看到谓词已翻，
// 于是走「没睡、直接返回」的快路径——那证明不了唤醒。
//
// 做法：先 `IMC=TXDW` 把投递关掉（原因仍会锁存在 ICR），再 send + wait，
// 主线程必然真的睡下去；辅助线程睡 100 ms 后写 `IMS=TXDW`，硬件立刻把已
// 锁存的 TXDW 补发成一条 MSI，ISR 回收并唤醒。这条路径与生产路径用的是
// 同一套 ISR / 谓词 / 唤醒代码，只是人为把「中断晚于 wait」放大。
constexpr uint64_t kHoldReleaseMs   = 100;
constexpr uint64_t kHoldReleaseUs   = kHoldReleaseMs * 1000;
uint64_t g_hold_released = 0;

KURD_t hold_release_entry(void*)
{
    kthread_sleep(kHoldReleaseUs);
    if (g_dev != nullptr && g_dev->msi_active()) {
        // IMS 只置位；ICR 里已锁存的 TXDW 会在这次置位时立刻投递。
        // 先记账再放行：等待者可能在 write_reg 返回前就被 ISR 唤醒。
        __atomic_add_fetch(&g_hold_released, 1ull, __ATOMIC_RELAXED);
        g_dev->write_reg(regs::IMS, e1000e_abi::bits::icr::TXDW);
    }
    return KURD_t{};
}

/// 提交 → 等 DD → 打证据。
///
/// H1.5：日志出口从「命令切片」换成 `e1000e_log_sink`。作业体不能持有命令的
/// `exec_log_slice`（命令启动作业后立即返回，切片随即失效），所以正文一律走
/// sink：作业路径是 `g_job_log_sink`（持久环 + 静态环），与设备 PHY 段日志
/// 同一个出口。**格式串与 H1 逐字一致** —— 只是落点变了，正文不变。
///
/// 返回值从 `KURD_t` 收窄成 `loc_code_t`：作业槽里记的就是这个 rc，
/// 命令面的失败语义由 `e1000e status` 传播（见 do_status）。
loc_code_t submit_and_wait(const e1000e_log_sink& sink, uint32_t len, uint32_t n,
                           bool hold_delivery)
{
    if (!ensure_frame_buffer((uint16_t)len)) {
        sink.print(sink.ud, klog::level::ERROR,
                   "[e1000e] tx: frame DMA buffer alloc failed\n");
        return SRC_LOC();
    }

    // 一批 n 帧共享同一块内容；这是驱动层「零拷贝」的直接体现：驱动不复制，
    // 只把物理地址写进描述符。调用方要保证帧在完成前不被复用。
    // 数组必须真有 n 项：send_frame_async 会逐项读 desc_arr[i]。
    static mac_frame_descriptors_t frames[kTxCaseMaxFrames];
    for (uint32_t i = 0; i < n; ++i) {
        frames[i].frame_base = g_frame_pa;
        frames[i].len = (uint16_t)len;
    }

    if (hold_delivery) {
        if (!g_dev->msi_active()) {
            sink.print(sink.ud, klog::level::ERROR,
                       "[e1000e] txhold: MSI 未 armed，无法做唤醒验证\n");
            return SRC_LOC();
        }
        g_dev->write_reg(regs::IMC, e1000e_abi::bits::icr::TXDW);

        kthread_creating_package pkg{};
        pkg.func_raw  = (uint64_t)(uintptr_t)&hold_release_entry;
        pkg.launch_pid = fast_get_processor_id();
        KURD_t kurd{};
        const uint64_t tid = creat_kthread(&pkg, &kurd);
        if (tid == INVALID_TID || error_kurd(kurd)) {
            g_dev->write_reg(regs::IMS, e1000e_abi::bits::icr::TXDW);
            sink.print(sink.ud, klog::level::ERROR,
                       "[e1000e] txhold: creat_kthread failed\n");
            return SRC_LOC();
        }
        sink.print(sink.ud, klog::level::INFO,
                   "[e1000e] txhold: TXDW 投递已关，release 线程 tid=%lu 将在 %lu ms 后放行\n",
                   (unsigned long)tid, (unsigned long)kHoldReleaseMs);
    }

    uint64_t handle = 0;
    const loc_code_t rc = g_dev->send_frame_async(frames, (uint16_t)n, &handle);
    if (rc != 0) {
        if (hold_delivery)
            g_dev->write_reg(regs::IMS, e1000e_abi::bits::icr::TXDW);
        sink.print(sink.ud, klog::level::ERROR,
                   "[e1000e] tx: send rejected (phase=%s free=%u)\n",
                   phase_name(g_dev->phase()), (unsigned)g_dev->tx_free_slots());
        return SRC_LOC();
    }

    sink.print(sink.ud, klog::level::INFO,
               "[e1000e] tx: submitted n=%u len=%u handle=0x%lx slot=%u gen=%lu\n",
               (unsigned)n, (unsigned)len, (unsigned long)handle,
               (unsigned)e1000e_device_v1_t::handle_slot(handle),
               (unsigned long)e1000e_device_v1_t::handle_gen(handle));

    // 本跳的等待是**真阻塞**：ISR 命中 TXDW → tx_reclaim → 翻谓词 → 唤醒。
    // 打印前后的 blocks/wakeups/irqs，闭环判据是「wait 返回 0 且 wakeups 前进」。
    const uint64_t blocks0 = g_dev->stats().wait_blocks;
    const uint64_t wakes0  = g_dev->stats().wait_wakeups;
    const uint64_t irqs0   = g_dev->stats().tx_irqs;

    const loc_code_t wrc = g_dev->tx_wait_on(handle);

    sink.print(sink.ud, wrc == 0 ? klog::level::INFO : klog::level::ERROR,
               "[e1000e] tx: wait %s handle=0x%lx done=%lu completed=%lu "
               "blocked=%lu woke=%lu tx_irqs=%lu hold_released=%lu\n",
               wrc == 0 ? "OK" : "ABORT/INVALID",
               (unsigned long)handle,
               (unsigned long)g_dev->stats().batches_completed,
               (unsigned long)g_dev->stats().frames_completed,
               (unsigned long)(g_dev->stats().wait_blocks - blocks0),
               (unsigned long)(g_dev->stats().wait_wakeups - wakes0),
               (unsigned long)(g_dev->stats().tx_irqs - irqs0),
               (unsigned long)__atomic_load_n(&g_hold_released, __ATOMIC_RELAXED));
    return wrc == 0 ? 0 : SRC_LOC();
}

/// 状态快照。`job_pending` = 有作业在跑时**不读 ICR**（读清是单消费者语义，
/// 会偷走 ISR 的 TXDW 原因，让等待者永远等不到唤醒）。
void print_status(exec_log_slice& out, e1000e_device_v1_t& d, bool job_pending)
{
    const auto& s = d.stats();
    out.print(klog::level::INFO,
              "[e1000e] phase=%s dev=%04x:%04x mac=%u bdf=%04x:%02x:%02x.%x\n",
              phase_name(d.phase()),
              (unsigned)d.vendor_id(), (unsigned)d.device_id(),
              (unsigned)d.mac_type(),
              (unsigned)g_bdf.seg, (unsigned)g_bdf.bus,
              (unsigned)g_bdf.dev, (unsigned)g_bdf.func);
    // H1：PHY / 链路只观测（不是 online 的成败条件）。speed=0 打印 unknown，
    // 不拿编码 0 冒充 10M。
    if (d.link_speed() == 0) {
        out.print(klog::level::INFO,
                  "[e1000e] link: state=%s speed=unknown fd=%u phy_id=0x%08x\n",
                  link_name(d.link_state()), d.link_full_duplex() ? 1u : 0u,
                  (unsigned)d.phy_id());
    } else {
        out.print(klog::level::INFO,
                  "[e1000e] link: state=%s speed=%u fd=%u phy_id=0x%08x\n",
                  link_name(d.link_state()), (unsigned)d.link_speed(),
                  d.link_full_duplex() ? 1u : 0u, (unsigned)d.phy_id());
    }
    out.print(klog::level::INFO,
              "[e1000e] tx free_slots=%u batches=%lu/%lu frames=%lu/%lu "
              "doorbells=%lu reclaimed=%lu\n",
              (unsigned)d.tx_free_slots(),
              (unsigned long)s.batches_submitted,
              (unsigned long)s.batches_completed,
              (unsigned long)s.frames_submitted,
              (unsigned long)s.frames_completed,
              (unsigned long)s.doorbells,
              (unsigned long)s.reclaimed_slots);
    out.print(klog::level::INFO,
              "[e1000e] reject: not_ready=%lu no_room=%lu bad_len=%lu bad_arg=%lu "
              "bad_status=%lu stuck=%lu last_handle=0x%lx\n",
              (unsigned long)s.rejected_not_ready,
              (unsigned long)s.rejected_no_room,
              (unsigned long)s.rejected_bad_len,
              (unsigned long)s.rejected_bad_arg,
              (unsigned long)s.bad_status_slots,
              (unsigned long)s.tx_stuck_polls,
              (unsigned long)s.last_completed_handle);
    out.print(klog::level::INFO,
              "[e1000e] irq: msi=%u vec=%u cap=0x%02x ims_armed=0x%08x "
              "irqs=%lu entries=%lu spurious=%lu unhandled=%lu\n",
              d.msi_active() ? 1u : 0u, (unsigned)d.msi_vector(),
              (unsigned)d.msi_cap_offset(), (unsigned)d.msi_ims_armed(),
              (unsigned long)s.tx_irqs,
              (unsigned long)s.isr_entries,
              (unsigned long)s.isr_spurious,
              (unsigned long)s.isr_unhandled);
    out.print(klog::level::INFO,
              "[e1000e] wait: calls=%lu blocks=%lu wakeups=%lu races=%lu "
              "spurious=%lu aborted=%lu teardown_busy=%lu\n",
              (unsigned long)s.wait_calls,
              (unsigned long)s.wait_blocks,
              (unsigned long)s.wait_wakeups,
              (unsigned long)s.wait_races,
              (unsigned long)s.wait_spurious,
              (unsigned long)s.wait_aborted,
              (unsigned long)s.teardown_isr_busy);
    out.print(klog::level::INFO,
              "[e1000e] regs: TCTL=0x%08x TDLEN=0x%08x TDH=%u TDT=%u "
              "IMS=0x%08x icr_read=%s\n",
              (unsigned)d.read_reg(regs::TCTL),
              (unsigned)d.read_reg(regs::TDLEN(0)),
              (unsigned)d.read_reg(regs::TDH(0)),
              (unsigned)d.read_reg(regs::TDT(0)),
              (unsigned)d.read_reg(regs::IMS),
              d.msi_active() ? "suppressed(armed)"
                             : (job_pending ? "suppressed(job pending)" : "below"));
    // ICR 是**读清**且必须单消费者（§4.9.7）：ISR armed 时绝不能在 kshell 里
    // 顺手读一下，否则会把 TXDW 原因偷走，等待者永远等不到唤醒。
    // H1.5：作业 pending 时同理（作业体可能正要被这条原因唤醒）。
    if (!d.msi_active() && !job_pending) {
        out.print(klog::level::INFO,
                  "[e1000e] icr (disarmed, diagnostic read-clear): 0x%08x\n",
                  (unsigned)d.read_reg(regs::ICR));
    }
}

/// 寄存器快照（`e1000e regs`）。`job_pending` 与 print_status 同义：不读 ICR。
void do_regs(exec_log_slice& out, const e1000e_device_v1_t& d, bool job_pending)
{
    out.print(klog::level::INFO,
              "[e1000e] CTRL=0x%08x STATUS=0x%08x CTRL_EXT=0x%08x\n",
              (unsigned)d.read_reg(regs::CTRL),
              (unsigned)d.read_reg(regs::STATUS),
              (unsigned)d.read_reg(regs::CTRL_EXT));
    out.print(klog::level::INFO,
              "[e1000e] TCTL=0x%08x TIPG=0x%08x TIDV=0x%08x TADV=0x%08x "
              "TXDCTL0=0x%08x\n",
              (unsigned)d.read_reg(regs::TCTL),
              (unsigned)d.read_reg(regs::TIPG),
              (unsigned)d.read_reg(regs::TIDV),
              (unsigned)d.read_reg(regs::TADV),
              (unsigned)d.read_reg(regs::TXDCTL(0)));
    out.print(klog::level::INFO,
              "[e1000e] TDBAL0=0x%08x TDBAH0=0x%08x TDLEN0=0x%08x TDH0=%u TDT0=%u\n",
              (unsigned)d.read_reg(regs::TDBAL(0)),
              (unsigned)d.read_reg(regs::TDBAH(0)),
              (unsigned)d.read_reg(regs::TDLEN(0)),
              (unsigned)d.read_reg(regs::TDH(0)),
              (unsigned)d.read_reg(regs::TDT(0)));
    out.print(klog::level::INFO,
              "[e1000e] RCTL=0x%08x RDBAL0=0x%08x RDLEN0=0x%08x "
              "IMS=0x%08x IAM=0x%08x ITR=0x%08x EITR0=0x%08x\n",
              (unsigned)d.read_reg(regs::RCTL),
              (unsigned)d.read_reg(regs::RDBAL(0)),
              (unsigned)d.read_reg(regs::RDLEN(0)),
              (unsigned)d.read_reg(regs::IMS),
              (unsigned)d.read_reg(regs::IAM),
              (unsigned)d.read_reg(regs::ITR),
              (unsigned)d.read_reg(e1000e_abi::regs::e82574::EITR(0)));

    // MSI 能力字段直读（配置空间只读；写路径在 isr_setup 里）。
    const uint8_t cap = d.msi_cap_offset();
    if (cap != 0) {
        const uint16_t ctrl = pcie_cfg::read16(g_bdf, (uint16_t)(cap + 2));
        const bool is64 = (ctrl & 0x0080u) != 0;
        out.print(klog::level::INFO,
                  "[e1000e] msi cap=0x%02x msix_cap_ctrl=0x%04x ctrl=0x%04x "
                  "addr=0x%08x:%08x data=0x%04x vector=%u\n",
                  (unsigned)cap, (unsigned)d.msix_ctrl_at_probe(),
                  (unsigned)ctrl,
                  (unsigned)pcie_cfg::read32(g_bdf, (uint16_t)(cap + 4)),
                  (unsigned)(is64 ? pcie_cfg::read32(g_bdf, (uint16_t)(cap + 8)) : 0u),
                  (unsigned)pcie_cfg::read16(g_bdf, (uint16_t)(cap + (is64 ? 12 : 8))),
                  (unsigned)d.msi_vector());
    }

    // ICR 读清且必须单消费者：armed 时不在诊断命令里读，避免偷走 TXDW。
    if (!d.msi_active() && !job_pending) {
        out.print(klog::level::INFO,
                  "[e1000e] ICR=0x%08x IMC_read=0x%08x (disarmed diagnostic)\n",
                  (unsigned)d.read_reg(regs::ICR),
                  (unsigned)d.read_reg(regs::IMC));
    }
}

// ── 子命令 ────────────────────────────────────────────────────────

/// 省略 BDF 时的自动定位（class 02/00 + vendor Intel，唯一命中）。
/// 与 do_online 内联的那段同义；do_phy 先单独抽出，online 暂不挪动。
bool auto_locate_one(exec_log_slice& out, pcie_cfg::bdf_t* out_bdf)
{
    auto_locate_ctx ctx{};
    pcie_cfg::enumerate(auto_locate_cb, &ctx);
    if (ctx.count == 0) {
        out.print(klog::level::ERROR,
                  "[e1000e] auto-locate: no Intel Ethernet controller (class 02/00)\n");
        return false;
    }
    if (ctx.count > 1) {
        out.print(klog::level::ERROR,
                  "[e1000e] auto-locate: %u Intel Ethernet controllers; "
                  "pass BDF explicitly\n", (unsigned)ctx.count);
        return false;
    }
    *out_bdf = ctx.first;
    out.print(klog::level::INFO,
              "[e1000e] auto-locate: bdf=%04x:%02x:%02x.%x\n",
              (unsigned)out_bdf->seg, (unsigned)out_bdf->bus,
              (unsigned)out_bdf->dev, (unsigned)out_bdf->func);
    return true;
}

/// H0 只读取证输出。格式是计划文档 §3 H0 的行序；CV_SMB_CTRL 因 HV 分页
/// 在 H2 才实现，这里降级为 n/a（不猜 addr/reg 编码）。
void print_phy_report(exec_log_slice& out, const e1000e_device_v1_t::phy_report_t& r)
{
    if (r.id_ok) {
        out.print(klog::level::INFO,
                  "[e1000e] phy id=0x%08x rev=0x%x (expect 0x%08x) "
                  "mdic ready=%u err=%u echo=%s\n",
                  (unsigned)r.phy_id, (unsigned)(r.phy_id & 0xFu),
                  (unsigned)r.expect_id,
                  r.mdic_ready ? 1u : 0u, r.mdic_error ? 1u : 0u,
                  r.mdic_echo_ok ? "ok" : "bad");
    } else {
        out.print(klog::level::ERROR,
                  "[e1000e] phy id=read-failed mdic ready=%u err=%u echo=%s\n",
                  r.mdic_ready ? 1u : 0u, r.mdic_error ? 1u : 0u,
                  r.mdic_echo_ok ? "ok" : "bad");
    }

    out.print(klog::level::INFO,
              "[e1000e] phy FWSM=0x%08x FW_VALID=%u RSPCIPHY=%u ULP_CFG_DONE=%u\n",
              (unsigned)r.fwsm,
              (unsigned)((r.fwsm & cbits::fwsm::FW_VALID) != 0),
              (unsigned)((r.fwsm & cbits::fwsm::RSPCIPHY) != 0),
              (unsigned)((r.fwsm & cbits::fwsm::ULP_CFG_DONE) != 0));

    out.print(klog::level::INFO,
              "[e1000e] phy EXTCNF_CTRL=0x%08x SWFLAG=%u GATE_PHY_CFG=%u\n",
              (unsigned)r.extcnf_ctrl,
              (unsigned)((r.extcnf_ctrl & cbits::extcnf_ctrl::SWFLAG) != 0),
              (unsigned)((r.extcnf_ctrl & cbits::extcnf_ctrl::GATE_PHY_CFG) != 0));

    // H2e：link 速率的 MAC 侧判据。三条一起看：
    //   · FEXTNVM.SW_CONFIG_ICH8M=1 → LCD/OEM 必须由软件补（sw_lcd/oem_bits 非空操作）；
    //   · EXTCNF_SIZE 的 ext-length=0 → NVM 里没有扩展配置区，sw_lcd 即使跑也无内容；
    //   · PHY_CTRL 的 GBE_DISABLE/LPLU 决定 oem_bits_config 写进 PHY 的两位。
    const uint32_t ext_len =
        (r.extcnf_size & cbits::extcnf_size::EXT_PCIE_LENGTH_MASK) >>
        cbits::extcnf_size::EXT_PCIE_LENGTH_SHIFT;
    out.print(klog::level::INFO,
              "[e1000e] phy FEXTNVM=0x%08x SW_CONFIG=0x%08x EXTCNF_SIZE=0x%08x "
              "ext_len=%u PHY_CTRL=0x%08x GBE_DIS=%u LPLU(D0a)=%u\n",
              (unsigned)r.fextnvm,
              (unsigned)(r.fextnvm & cbits::fextnvm::SW_CONFIG_ICH8M),
              (unsigned)r.extcnf_size, (unsigned)ext_len,
              (unsigned)r.phy_ctrl,
              (unsigned)((r.phy_ctrl & cbits::phy_ctrl::GBE_DISABLE) != 0),
              (unsigned)((r.phy_ctrl & cbits::phy_ctrl::D0A_LPLU) != 0));

    out.print(klog::level::INFO,
              "[e1000e] phy CV_SMB_CTRL(769.23)=n/a FORCE_SMBUS(phy)=n/a "
              "CTRL_EXT=0x%08x FORCE_SMBUS(mac)=%u\n",
              (unsigned)r.ctrl_ext,
              (unsigned)((r.ctrl_ext & cbits::ctrl_ext::FORCE_SMBUS) != 0));

    // STATUS.SPEED 只在 LU=1 时有意义；LU=0 时按计划示例打 `--`，
    // 不要用编码 0（=10M）冒充一个假速率。
    const bool lu = (r.status & cbits::status::LU) != 0;
    const uint32_t speed_code = r.status & cbits::status::SPEED_MASK;
    const char* speed = "--";
    if (lu) {
        switch (speed_code) {
        case cbits::status::SPEED_1000: speed = "1000"; break;
        case cbits::status::SPEED_100:  speed = "100";  break;
        case cbits::status::SPEED_10:   speed = "10";   break;
        default:                        speed = "?";    break;  // 保留编码
        }
    }
    const char* fd = lu ? (((r.status & cbits::status::FD) != 0) ? "1" : "0") : "--";

    out.print(klog::level::INFO,
              "[e1000e] phy BMCR=0x%04x PDOWN=%u BMSR=0x%04x LSTATUS=%u "
              "STATUS=0x%08x LU=%u speed=%s fd=%s\n",
              (unsigned)r.bmcr,
              (unsigned)((r.bmcr & kBmcrPdown) != 0),
              (unsigned)r.bmsr,
              (unsigned)((r.bmsr & kBmsrLstatus) != 0),
              (unsigned)r.status,
              (unsigned)(lu ? 1u : 0u),
              speed,
              fd);

    out.print(klog::level::INFO,
              "[e1000e] phy KMRNCTRLSTA=0x%08x RAR0=%02x:%02x:%02x:%02x:%02x:%02x "
              "PBA=0x%08x\n",
              (unsigned)r.kmrnctrlsta,
              (unsigned)r.rar[0], (unsigned)r.rar[1], (unsigned)r.rar[2],
              (unsigned)r.rar[3], (unsigned)r.rar[4], (unsigned)r.rar[5],
              (unsigned)r.pba);
}

KURD_t do_phy(const line_t* line, exec_log_slice& out)
{
    // 作业 pending 时 phy 会与作业并行写硬件 → BUSY（只读诊断走 `status`）。
    if (refuse_if_job_busy(out, "phy"))
        return fail();

    pcie_cfg::bdf_t bdf{};
    if (line->token_count < 3) {
        if (!auto_locate_one(out, &bdf))
            return fail();
    } else if (!parse_bdf(line->tokens[2], &bdf)) {
        out.print(klog::level::ERROR, "[e1000e] bad BDF (expect bb:dd.f)\n");
        return fail();
    }

    // 与 online 相同的对象复用规则：换 BDF 才重建，同 BDF 保留既有映射
    // （有映射时 read_phy_report 直接读，不再改 Command）。
    if (g_dev != nullptr && !same_bdf(g_bdf, bdf)) {
        (void)g_dev->offline();
        g_dev->~e1000e_device_v1_t();
        g_dev = nullptr;
    }
    if (g_dev == nullptr) {
        g_dev = ::new (static_cast<void*>(g_dev_storage)) e1000e_device_v1_t(bdf);
        g_bdf = bdf;
    }

    e1000e_device_v1_t::phy_report_t report{};
    const loc_code_t rc = g_dev->read_phy_report(&report);
    print_phy_report(out, report);
    return rc == 0 ? KURD_t{} : fail();
}

/// H1：单条 PHY 分页读。对象没有已映射窗口时，`phy_read` 内部走与
/// `read_phy_report` 相同的临时只读挂载（只碰 Command.MEM 并还原）。
KURD_t do_phyrd(const line_t* line, exec_log_slice& out)
{
    if (refuse_if_job_busy(out, "phyrd"))
        return fail();

    uint32_t page = 0;
    uint32_t reg = 0;
    if (line->token_count < 4 ||
        !token_u32(line->tokens[2], 0xFFFFu, &page) ||
        !token_u32(line->tokens[3], 0x1Fu, &reg)) {
        out.print(klog::level::ERROR,
                  "[e1000e] phyrd: usage: e1000e phyrd <page 0..0xffff> <reg 0..31>\n");
        return fail();
    }
    if (g_dev == nullptr) {
        out.print(klog::level::ERROR,
                  "[e1000e] phyrd: no device object (run `e1000e phy` first)\n");
        return fail();
    }
    if (!g_dev->has_family_profile()) {
        out.print(klog::level::ERROR,
                  "[e1000e] phyrd: no family profile (PCH lands in H2)\n");
        return fail();
    }

    uint16_t value = 0;
    const loc_code_t rc = g_dev->phy_read(page, reg, &value);
    if (rc != 0) {
        out.print(klog::level::ERROR,
                  "[e1000e] phyrd: page=%u reg=%u read failed phase=%s\n",
                  (unsigned)page, (unsigned)reg, phase_name(g_dev->phase()));
        return fail();
    }
    out.print(klog::level::INFO, "[e1000e] phyrd: page=%u reg=%u => 0x%04x\n",
              (unsigned)page, (unsigned)reg, (unsigned)value);
    return KURD_t{};
}

/// H1：单条 PHY 分页写（DANGEROUS，仅排障）。写完回读校验。
KURD_t do_phywr(const line_t* line, exec_log_slice& out)
{
    if (refuse_if_job_busy(out, "phywr"))
        return fail();

    uint32_t page = 0;
    uint32_t reg = 0;
    uint32_t value = 0;
    if (line->token_count < 5 ||
        !token_u32(line->tokens[2], 0xFFFFu, &page) ||
        !token_u32(line->tokens[3], 0x1Fu, &reg) ||
        !token_u32(line->tokens[4], 0xFFFFu, &value)) {
        out.print(klog::level::ERROR,
                  "[e1000e] phywr: usage: e1000e phywr <page> <reg 0..31> <value 0..0xffff>\n");
        return fail();
    }
    if (g_dev == nullptr) {
        out.print(klog::level::ERROR,
                  "[e1000e] phywr: no device object (run `e1000e phy` first)\n");
        return fail();
    }
    if (!g_dev->has_family_profile()) {
        out.print(klog::level::ERROR,
                  "[e1000e] phywr: no family profile (PCH lands in H2)\n");
        return fail();
    }

    const loc_code_t wrc = g_dev->phy_write(page, reg, (uint16_t)value);
    uint16_t back = 0;
    const loc_code_t rrc = (wrc == 0) ? g_dev->phy_read(page, reg, &back) : SRC_LOC();
    if (wrc != 0 || rrc != 0) {
        out.print(klog::level::ERROR,
                  "[e1000e] phywr: page=%u reg=%u write/readback failed phase=%s\n",
                  (unsigned)page, (unsigned)reg, phase_name(g_dev->phase()));
        return fail();
    }
    out.print(back == (uint16_t)value ? klog::level::INFO : klog::level::ERROR,
              "[e1000e] phywr: page=%u reg=%u write=0x%04x readback=0x%04x %s\n",
              (unsigned)page, (unsigned)reg, (unsigned)value, (unsigned)back,
              back == (uint16_t)value ? "ok" : "MISMATCH");
    return back == (uint16_t)value ? KURD_t{} : fail();
}

// ── 作业体 ──────────────────────────────────────────────────────────
//
// 作业体只碰 g_dev 与硬件，**不碰任何命令的 exec_log_slice**（命令启动作业后
// 立即返回，切片随之失效）。日志统一走 g_job_log_sink：klog 持久环一份 +
// 8 KiB 静态环一份，由 `e1000e status` 收割上串口。
//
// 与 H1 同步路径的正文一致性：作业体用的**还是 H1 那些格式串**（probe 的 PHY 段
// 日志、submit_and_wait 的 tx 行），一行都没改写；变的只是出口。
// 原来那个把正文塞进 `exec_log_slice` 的 sink 已随本跳删除 —— 现在没有任何
// 命令在自己的切片里等作业（那正是 H1.5 要消灭的形态）。

/// online / hello 共用的 probe 入口：正文与 H1 一致，只换落点（作业 sink）。
/// 返回值就是 `probe()` 的 loc_code；失败时 phase 已由 probe 置 failed。
loc_code_t probe_in_job()
{
    g_dev->set_log_sink(g_job_log_sink);
    job_note(klog::level::INFO, "[e1000e] probe: begin\n");
    const loc_code_t rc = g_dev->probe();
    job_note(rc == 0 ? klog::level::INFO : klog::level::ERROR,
             "[e1000e] probe: rc=%lu phase=%s\n",
             (unsigned long)rc, phase_name(g_dev->phase()));
    g_dev->set_log_sink(e1000e_log_sink{nullptr, nullptr});
    return rc;
}

KURD_t online_body(void*)
{
    const job_snapshot_t snap = job_snapshot();

    job_note(klog::level::INFO, "[e1000e] online_body: enter\n");
    const loc_code_t rc = probe_in_job();

    if (rc != 0) {
        job_note(klog::level::ERROR,
                 "[e1000e] probe failed: phase=%s dev=%04x:%04x bdf=%02x:%02x.%x\n",
                 phase_name(g_dev->phase()),
                 (unsigned)g_dev->vendor_id(), (unsigned)g_dev->device_id(),
                 (unsigned)g_bdf.bus, (unsigned)g_bdf.dev, (unsigned)g_bdf.func);
        job_finish(job_kind_t::online, snap.id, rc);
        return KURD_t{};
    }

    job_note(klog::level::INFO,
             "[e1000e] online: phase=%s dev=%04x:%04x tx_ready free_slots=%u\n",
             phase_name(g_dev->phase()),
             (unsigned)g_dev->vendor_id(), (unsigned)g_dev->device_id(),
             (unsigned)g_dev->tx_free_slots());
    job_finish(job_kind_t::online, snap.id, 0);
    return KURD_t{};
}

KURD_t tx_body(void*)
{
    const job_snapshot_t snap = job_snapshot();
    const loc_code_t rc = submit_and_wait(g_job_log_sink, snap.len, snap.n,
                                          snap.kind == job_kind_t::txhold);
    job_finish(snap.kind, snap.id, rc == 0 ? 0 : (uint64_t)rc);
    return KURD_t{};
}

/**
 * H3：`e1000e hello` 的作业体（计划 §3.3 / §3.5）。
 *
 * 每轮 = 组 25 B 帧 → `send_frame_async`（1 个描述符）→ `tx_wait_on`（等 DD）
 * → 一条 `tx_hello` 契约行。任一环失败即 failed 收尾：**不重试、不无界等待**
 * （tx_wait_on 本身无超时，重试只会把失败拖得更长）。
 *
 * 日志契约（对端 LpVice `spdb-hello-recv` RE_SENT/RE_READY/RE_CYCLE 逐字符
 * 对账）：字段顺序与拼写不能改；`len` 必须是 25（= 14 + payload），
 * `frames_sent` 每轮恒 1。
 */
KURD_t hello_body(void*)
{
    const job_snapshot_t snap = job_snapshot();
    const uint32_t cycles = snap.n;

    job_note(klog::level::INFO, "[e1000e] hello_body: enter cycles=%u\n",
             (unsigned)cycles);

    // ① 还没 online 就先走同一条 probe 路径（不另开一套初始化）。
    if (g_dev->phase() != e1000e_device_v1_t::phase_t::tx_ready) {
        const loc_code_t prc = probe_in_job();
        if (prc != 0) {
            job_note(klog::level::ERROR,
                     "[e1000e] hello: probe failed phase=%s dev=%04x:%04x\n",
                     phase_name(g_dev->phase()),
                     (unsigned)g_dev->vendor_id(), (unsigned)g_dev->device_id());
            job_finish(job_kind_t::hello, snap.id, (uint64_t)prc);
            return KURD_t{};
        }
    }

    // ② src MAC：tx_setup 成功时缓存的 RAR0（与 `e1000e phy` 同一解包口径）。
    uint8_t mac[6];
    if (!g_dev->station_mac(mac)) {
        job_note(klog::level::ERROR,
                 "[e1000e] hello: station MAC unavailable (RAR0 not cached, "
                 "phase=%s)\n", phase_name(g_dev->phase()));
        job_finish(job_kind_t::hello, snap.id, (uint64_t)SRC_LOC());
        return KURD_t{};
    }
    job_note(klog::level::INFO,
             "[e1000e] controller ready, src MAC %02x:%02x:%02x:%02x:%02x:%02x\n",
             (unsigned)mac[0], (unsigned)mac[1], (unsigned)mac[2],
             (unsigned)mac[3], (unsigned)mac[4], (unsigned)mac[5]);
    // link 只写进日志，**不是** hello 的成败条件（计划 §3.3：没插线不该被
    // 当成驱动 bug；DD 成功而帧不上线由对端抓包判）。
    if (g_dev->link_speed() == 0) {
        job_note(klog::level::INFO,
                 "[e1000e] hello: link state=%s speed=unknown fd=%u\n",
                 link_name(g_dev->link_state()),
                 g_dev->link_full_duplex() ? 1u : 0u);
    } else {
        job_note(klog::level::INFO,
                 "[e1000e] hello: link state=%s speed=%u fd=%u\n",
                 link_name(g_dev->link_state()),
                 (unsigned)g_dev->link_speed(),
                 g_dev->link_full_duplex() ? 1u : 0u);
    }

    // ③ cycles 轮：每轮一帧、一条 sent 行。
    for (uint32_t c = 1; c <= cycles; ++c) {
        uint16_t len = 0;
        if (!build_hello_frame(mac, &len)) {
            job_note(klog::level::ERROR,
                     "[e1000e] hello: frame DMA buffer unavailable (cycle %u/%u)\n",
                     (unsigned)c, (unsigned)cycles);
            job_finish(job_kind_t::hello, snap.id, (uint64_t)SRC_LOC());
            return KURD_t{};
        }

        mac_frame_descriptors_t desc{};
        desc.frame_base = g_frame_pa;
        desc.len        = len;

        uint64_t handle = 0;
        const loc_code_t src = g_dev->send_frame_async(&desc, 1, &handle);
        if (src != 0) {
            job_note(klog::level::ERROR,
                     "[e1000e] hello: send rejected cycle %u/%u "
                     "(phase=%s free=%u)\n",
                     (unsigned)c, (unsigned)cycles,
                     phase_name(g_dev->phase()),
                     (unsigned)g_dev->tx_free_slots());
            job_finish(job_kind_t::hello, snap.id, (uint64_t)src);
            return KURD_t{};
        }

        const loc_code_t wrc = g_dev->tx_wait_on(handle);
        if (wrc != 0) {
            job_note(klog::level::ERROR,
                     "[e1000e] hello: wait failed cycle %u/%u handle=0x%lx "
                     "phase=%s\n",
                     (unsigned)c, (unsigned)cycles, (unsigned long)handle,
                     phase_name(g_dev->phase()));
            job_finish(job_kind_t::hello, snap.id, (uint64_t)wrc);
            return KURD_t{};
        }

        // 契约行：`wait` 返回 0 = 批尾槽 DD 已写回（tx_wait_on 的成功语义）。
        job_note(klog::level::INFO,
                 "[e1000e] tx_hello: sent %uB "
                 "dst=%02x:%02x:%02x:%02x:%02x:%02x "
                 "src=%02x:%02x:%02x:%02x:%02x:%02x ethertype=0x%04x "
                 "payload=\"%s\" (DD observed, frames_sent=1, cycle %u/%u)\n",
                 (unsigned)len,
                 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu,
                 (unsigned)mac[0], (unsigned)mac[1], (unsigned)mac[2],
                 (unsigned)mac[3], (unsigned)mac[4], (unsigned)mac[5],
                 0x88B5u, kHelloPayloadText,
                 (unsigned)c, (unsigned)cycles);
    }

    job_finish(job_kind_t::hello, snap.id, 0);
    return KURD_t{};
}

/**
 * H3.1：TX 压测作业体（计划 §3 H3.1 §4.1/§4.2）。
 *
 * 压的是**环回收**而不是 PHY：槽位泄漏、handle generation 的 ABA、批尾 DD
 * 在高批量下是否漏唤醒。
 *
 * 分块契约（设计方口径，与 device_v1_tx.cpp 的准入判据同口径）：
 * ```
 * 剩余 = n
 * while 剩余 > 0:
 *     cap  = tx_free_slots()          # 现场值，已扣掉留空槽，不再减 1
 *     if cap == 0: 失败收尾（打印已发数），不忙等、不重试
 *     take = min(剩余, cap)
 *     填 take 个描述符（burst_pa + i*len，每帧独立）→ send_frame_async → tx_wait_on(块尾)
 *     剩余 -= take
 * ```
 * **块大小不写死**：写成常量就等于把 `tx_desc_count` 的推论当契约用。
 * 一次 `send_frame_async` 最多 `tx_desc_count - 1` 是 free_slots 的上界推论，
 * 由驱动检查；这里只按现场可用槽数切块，于是 1000 帧 = 255+255+255+235
 * 四块（256 环）。
 *
 * 帧内容（H3.1.1）：14 B 头与 `e1000e tx` 一致；偏移 14..17 = 大端 32 位 seq，
 * 每轮从 1 开始（块内接续全局帧号）；偏移 18..len-1 保持 `0x40 + (i & 0x3F)`
 * 图案。len < 18 时 seq 放不下，该组降级为不带 seq（日志 `seq=off`）。
 * 每帧物理地址 = `burst_pa + i * len`，**不再让一批描述符指向同一地址**，
 * 便于对端 pcap 逐帧归因（H3.1 实机 1500B 组丢 1 帧无法定位）。
 * 缓冲一次性分配 `kBurstMaxBlock × kBurstMaxLen`（H4 起 ≈2.2 MiB，覆盖 9K
 * 巨帧），与 tx / hello 的 `g_frame_pa` 互不影响。
 *
 * 日志有界（8 KiB 静态环）：每 256 帧一行进度，收尾一行汇总（CI grep 用），
 * 失败一行带 free/剩余；绝不逐帧打印。计时用现成的 ktime 微秒时钟，
 * 不新造全局时间服务。
 */
KURD_t burst_body(void*)
{
    const job_snapshot_t snap = job_snapshot();
    const uint32_t len = snap.len;
    const uint32_t n   = snap.n;
    // seq 放在 payload 前 4 B（偏移 14..17），len < 18 放不下 → 该组不带 seq。
    const bool seq_on  = (len >= 18);

    job_note(klog::level::INFO, "[e1000e] burst_body: enter len=%u n=%u seq=%s\n",
             (unsigned)len, (unsigned)n, seq_on ? "on" : "off");

    // 与 `e1000e tx` 一致：**不**自己 probe，phase 不对就显式失败收尾。
    if (g_dev->phase() != e1000e_device_v1_t::phase_t::tx_ready) {
        job_note(klog::level::ERROR,
                 "[e1000e] burst: not ready phase=%s dev=%04x:%04x "
                 "(run `e1000e online` first)\n",
                 phase_name(g_dev->phase()),
                 (unsigned)g_dev->vendor_id(), (unsigned)g_dev->device_id());
        job_finish(job_kind_t::burst, snap.id, (uint64_t)SRC_LOC());
        return KURD_t{};
    }

    if (!ensure_burst_buffer()) {
        job_note(klog::level::ERROR,
                 "[e1000e] burst: frame DMA buffer alloc failed len=%u\n",
                 (unsigned)len);
        job_finish(job_kind_t::burst, snap.id, (uint64_t)SRC_LOC());
        return KURD_t{};
    }
    for (uint32_t i = 0; i < kBurstMaxBlock; ++i)
        init_burst_frame(i, len);

    static mac_frame_descriptors_t frames[kBurstMaxBlock];

    const uint64_t frames0  = g_dev->stats().frames_completed;
    const uint64_t batches0 = g_dev->stats().batches_completed;
    const uint64_t irqs0    = g_dev->stats().tx_irqs;

    const uint64_t t0_us = ktime::get_microsecond_stamp();
    uint32_t remaining = n;
    uint32_t done      = 0;
    uint32_t blocks    = 0;
    uint32_t next_progress = kBurstProgressStride;

    while (remaining > 0) {
        const uint32_t cap = g_dev->tx_free_slots();   // 已扣留空槽
        if (cap == 0) {
            job_note(klog::level::ERROR,
                     "[e1000e] burst: free_slots=0 (stuck) len=%u done=%u/%u "
                     "blocks=%u phase=%s\n",
                     (unsigned)len, (unsigned)done, (unsigned)n,
                     (unsigned)blocks, phase_name(g_dev->phase()));
            job_finish(job_kind_t::burst, snap.id, (uint64_t)SRC_LOC());
            return KURD_t{};
        }

        uint32_t take = (remaining < cap) ? remaining : cap;
        if (take > kBurstMaxBlock)                     // 数组兜底；正常不会触发
            take = kBurstMaxBlock;

        // 每帧独立物理地址（burst_pa + i*len）；块内 seq 接续全局计数。
        for (uint32_t i = 0; i < take; ++i) {
            frames[i].frame_base = g_burst_pa + (phyaddr_t)((uint64_t)i * (uint64_t)len);
            frames[i].len        = (uint16_t)len;
            if (seq_on)
                write_burst_seq(i, len, done + i + 1);
        }

        uint64_t handle = 0;
        const loc_code_t src = g_dev->send_frame_async(frames, (uint16_t)take, &handle);
        if (src != 0) {
            job_note(klog::level::ERROR,
                     "[e1000e] burst: send rejected block=%u take=%u phase=%s "
                     "free=%u remaining=%u done=%u/%u\n",
                     (unsigned)(blocks + 1), (unsigned)take,
                     phase_name(g_dev->phase()),
                     (unsigned)g_dev->tx_free_slots(),
                     (unsigned)remaining, (unsigned)done, (unsigned)n);
            job_finish(job_kind_t::burst, snap.id, (uint64_t)src);
            return KURD_t{};
        }

        const loc_code_t wrc = g_dev->tx_wait_on(handle);
        if (wrc != 0) {
            job_note(klog::level::ERROR,
                     "[e1000e] burst: wait failed handle=0x%lx block=%u take=%u "
                     "done=%u/%u phase=%s\n",
                     (unsigned long)handle, (unsigned)(blocks + 1),
                     (unsigned)take, (unsigned)done, (unsigned)n,
                     phase_name(g_dev->phase()));
            job_finish(job_kind_t::burst, snap.id, (uint64_t)wrc);
            return KURD_t{};
        }

        done      += take;
        remaining -= take;
        ++blocks;

        // 有界进度：跨过分段点才打一条（0/<n> 时不打，收尾行会覆盖）。
        while (done >= next_progress && next_progress < n) {
            job_note(klog::level::INFO,
                     "[e1000e] burst: progress n=%u/%u blocks=%u\n",
                     (unsigned)done, (unsigned)n, (unsigned)blocks);
            next_progress += kBurstProgressStride;
        }
    }

    const uint64_t dt_us = ktime::get_microsecond_stamp() - t0_us;
    const uint64_t frames_done   = g_dev->stats().frames_completed - frames0;
    const uint64_t batches_done  = g_dev->stats().batches_completed - batches0;
    const uint64_t irqs         = g_dev->stats().tx_irqs - irqs0;
    const uint64_t elapsed_ms   = dt_us / 1000ull;
    const uint64_t fps = (dt_us != 0) ? (frames_done * 1000000ull / dt_us) : 0ull;

    // CI 契约行：字段顺序/拼写固定，`batches` 用来对账 blocks（应相等）。
    job_note(klog::level::INFO,
             "[e1000e] burst: done len=%u n=%u blocks=%u frames=%lu/%lu "
             "irqs=%lu elapsed_ms=%lu fps=%lu\n",
             (unsigned)len, (unsigned)n, (unsigned)blocks,
             (unsigned long)frames_done, (unsigned long)n,
             (unsigned long)irqs, (unsigned long)elapsed_ms,
             (unsigned long)fps);
    job_note(klog::level::INFO,
             "[e1000e] burst: batches=%lu/%lu reclaimed=%lu free_slots=%u\n",
             (unsigned long)batches_done, (unsigned long)blocks,
             (unsigned long)g_dev->stats().reclaimed_slots,
             (unsigned)g_dev->tx_free_slots());
    if (seq_on)
        job_note(klog::level::INFO,
                 "[e1000e] burst: seq=1..%u stride=%u\n",
                 (unsigned)n, (unsigned)len);
    else
        job_note(klog::level::INFO,
                 "[e1000e] burst: seq=off stride=%u\n",
                 (unsigned)len);

    job_finish(job_kind_t::burst, snap.id, 0);
    return KURD_t{};
}

/// `RCTL` 尺寸编码的人读形式（只用于 R0 的 D0 判读行，不参与任何判定逻辑）。
const char* rctl_bsize_name(uint32_t rctl)
{
    if ((rctl & cbits::rctl::BSEX) == 0)
        return "<=2048(BSEX=0)";
    switch (rctl & 0x00030000u) {
    case cbits::rctl::SZ_16384: return "16384";
    case cbits::rctl::SZ_8192:  return "8192";
    case cbits::rctl::SZ_4096:  return "4096";
    default:                    return "reserved";
    }
}

/**
 * R0 / D0：裸 RX 验证作业体（草案 §9.1）。
 *
 * 只回答一个问题：**`BSEX=1 + SZ_16384` 在这块硬件上能不能把整帧收进
 * 单个描述符**。所以这里不建槽环、不解析 EtherType、不开中断：
 *
 *   建环（`rx_setup`，含 RCTL/RDLEN 回读自证）
 *   → 打印 D0 判读行（rctl / rdlen / rdh / rdt / pba）
 *   → 窗口内紧轮询 `rx_service()`（`ms` 由命令参数给；空转用 `pause`，
 *     每 4096 次空轮让一次 CPU —— R0 是取证，不是线速压测）
 *   → 打印计数 + 前 8 条取样（length/status/前 16 B）
 *   → 拆环（`rx_teardown`，停 EN → 10 ms → 零环回读 → 释放）
 *
 * 判据（作业成败）：
 *   · setup / teardown 失败 → failed（带 phase 与回读值）；
 *   · `frames == 0` → failed：窗口内一帧没收到，说明对端没发或 RX 不通，
 *     两种情况都必须先解决才能谈 D0 通过；
 *   · `non_eop / bad_frame / len_saturated` 非 0 → 只在日志里告警，**不**
 *     自动判失败：它们是「16 K 编码没生效」或「线上坏帧」的证据，
 *     要与对端 pcap 一起判读（草案 §9.1 的三项关键判读）。
 */
KURD_t rx_body(void*)
{
    const job_snapshot_t snap = job_snapshot();
    const uint32_t ms = snap.n;

    job_note(klog::level::INFO, "[e1000e] rx_body: enter ms=%u\n", (unsigned)ms);

    if (g_dev->phase() != e1000e_device_v1_t::phase_t::tx_ready) {
        job_note(klog::level::ERROR,
                 "[e1000e] rx: not ready phase=%s dev=%04x:%04x "
                 "(run `e1000e online` first)\n",
                 phase_name(g_dev->phase()),
                 (unsigned)g_dev->vendor_id(), (unsigned)g_dev->device_id());
        job_finish(job_kind_t::rx, snap.id, (uint64_t)SRC_LOC());
        return KURD_t{};
    }

    const loc_code_t src = g_dev->rx_setup();
    if (src != 0) {
        const e1000e_device_v1_t::rx_report_t& r = g_dev->rx_report();
        job_note(klog::level::ERROR,
                 "[e1000e] rx: setup failed rctl_before=0x%08x cfg=0x%08x "
                 "after=0x%08x rdlen=0x%08x phase=%s\n",
                 (unsigned)r.rctl_before, (unsigned)r.rctl_configured,
                 (unsigned)r.rctl_after, (unsigned)r.rdlen_readback,
                 phase_name(g_dev->phase()));
        job_finish(job_kind_t::rx, snap.id, (uint64_t)src);
        return KURD_t{};
    }

    {
        const e1000e_device_v1_t::rx_report_t& r = g_dev->rx_report();
        // D0 判读行：字段固定，脚本/人工都能一眼对上。
        job_note(klog::level::INFO,
                 "[e1000e] rx_d0: rctl_before=0x%08x rctl=0x%08x "
                 "bsex=%u bsize=%s secrc=%u en=%u lpe=%u bam=%u\n",
                 (unsigned)r.rctl_before, (unsigned)r.rctl_after,
                 (r.rctl_after & cbits::rctl::BSEX) ? 1u : 0u,
                 rctl_bsize_name(r.rctl_after),
                 (r.rctl_after & cbits::rctl::SECRC) ? 1u : 0u,
                 (r.rctl_after & cbits::rctl::EN) ? 1u : 0u,
                 (r.rctl_after & cbits::rctl::LPE) ? 1u : 0u,
                 (r.rctl_after & cbits::rctl::BAM) ? 1u : 0u);
        job_note(klog::level::INFO,
                 "[e1000e] rx_d0: rdlen=0x%08x rdh=%u rdt=%u "
                 "rfctl=0x%08x exten=%u pba=0x%06x depth=%u buf=%u\n",
                 (unsigned)r.rdlen_readback, (unsigned)r.rdh_at_setup,
                 (unsigned)r.rdt_at_setup, (unsigned)r.rfctl_after,
                 (r.rfctl_after & cbits::rfctl::EXTEN) ? 1u : 0u,
                 (unsigned)r.pba,
                 (unsigned)e1000e_device_v1_t::rx_desc_count,
                 (unsigned)e1000e_device_v1_t::rx_buffer_bytes);
        job_note(klog::level::INFO,
                 "[e1000e] rx_d0: hw_at_setup gprc=%u mpc=%u rnbc=%u "
                 "crcerrs=%u ruc=%u roc=%u\n",
                 (unsigned)r.at_setup.gprc, (unsigned)r.at_setup.mpc,
                 (unsigned)r.at_setup.rnbc, (unsigned)r.at_setup.crcerrs,
                 (unsigned)r.at_setup.ruc, (unsigned)r.at_setup.roc);
    }

    // ── 观测窗口：紧轮询（R0 不去睡：20 ms 的唤醒粒度会漏掉整段证据）──
    const uint64_t t0_us  = ktime::get_microsecond_stamp();
    const uint64_t until  = t0_us + uint64_t(ms) * 1000ull;
    uint64_t drained_total = 0;
    uint32_t rounds = 0;
    uint32_t empty_rounds = 0;

    while (ktime::get_microsecond_stamp() < until) {
        const uint32_t got = g_dev->rx_service(0);
        ++rounds;
        drained_total += got;
        if (got == 0) {
            ++empty_rounds;
            asm volatile("pause" ::: "memory");
            // 每 4096 次空轮让一次 CPU：R0 是取证窗口，不能让同核的 shell
            // 线程完全饿死（H2b 实机教训）。这**不是**丢帧风险来源：
            // 环里 256 个槽兜着，且 kthread_yield 只是一次调度点。
            if ((empty_rounds & 0xFFFu) == 0)
                kthread_yield();
        }
    }

    const uint64_t dt_us = ktime::get_microsecond_stamp() - t0_us;
    const e1000e_device_v1_t::rx_stats_t st = g_dev->rx_stats();
    const uint32_t nsamp = g_dev->rx_sample_count();
    e1000e_device_v1_t::rx_sample_t samples[e1000e_device_v1_t::rx_sample_capacity];
    for (uint32_t i = 0; i < nsamp; ++i)
        samples[i] = g_dev->rx_samples()[i];

    const loc_code_t trc = g_dev->rx_teardown();
    const e1000e_device_v1_t::rx_report_t& r = g_dev->rx_report();

    job_note(klog::level::INFO,
             "[e1000e] rx: done frames=%lu bytes=%lu min=%u max=%u "
             "polls=%lu drained=%lu empty_rounds=%u elapsed_ms=%lu\n",
             (unsigned long)st.frames, (unsigned long)st.bytes,
             st.frames ? (unsigned)st.min_len : 0u, (unsigned)st.max_len,
             (unsigned long)st.polls, (unsigned long)drained_total,
             (unsigned)empty_rounds, (unsigned long)(dt_us / 1000ull));
    job_note(klog::level::INFO,
             "[e1000e] rx: drop non_eop=%lu bad_frame=%lu runt=%lu "
             "len_saturated=%lu (saturated => length hit %u, 可能被截断)\n",
             (unsigned long)st.non_eop, (unsigned long)st.bad_frame,
             (unsigned long)st.runt, (unsigned long)st.len_saturated,
             (unsigned)e1000e_device_v1_t::rx_buffer_bytes);

    // 硬件 delta：`R/clr` 只能做差。判读规则见草案 §5.4。
    const long dgprc = (long)r.at_teardown.gprc - (long)r.at_setup.gprc;
    const long dmpc  = (long)r.at_teardown.mpc  - (long)r.at_setup.mpc;
    const long drnbc = (long)r.at_teardown.rnbc - (long)r.at_setup.rnbc;
    const long dcrc  = (long)r.at_teardown.crcerrs - (long)r.at_setup.crcerrs;
    job_note(klog::level::INFO,
             "[e1000e] rx: hw_delta gprc=%ld mpc=%ld rnbc=%ld crcerrs=%ld "
             "(gprc 是 MAC 到底收了多少；mpc/rnbc > 0 表示 FIFO/环耗尽)\n",
             dgprc, dmpc, drnbc, dcrc);

    for (uint32_t i = 0; i < nsamp; ++i) {
        const e1000e_device_v1_t::rx_sample_t& s = samples[i];
        job_note(klog::level::INFO,
                 "[e1000e] rx_sample[%u]: idx=%u len=%u status=0x%08x "
                 "hdr=%02x %02x %02x %02x %02x %02x | %02x %02x %02x %02x "
                 "%02x %02x %02x %02x %02x %02x\n",
                 (unsigned)i, (unsigned)s.desc_idx, (unsigned)s.length,
                 (unsigned)s.status_error,
                 s.hdr[0], s.hdr[1], s.hdr[2], s.hdr[3], s.hdr[4], s.hdr[5],
                 s.hdr[6], s.hdr[7], s.hdr[8], s.hdr[9], s.hdr[10], s.hdr[11],
                 s.hdr[12], s.hdr[13], s.hdr[14], s.hdr[15]);
    }

    if (trc != 0) {
        job_note(klog::level::ERROR,
                 "[e1000e] rx: teardown failed (ring regs not clearable) "
                 "rdlen=0x%08x rdh=%u rdt=%u\n",
                 (unsigned)g_dev->read_reg(regs::RDLEN(0)),
                 (unsigned)g_dev->read_reg(regs::RDH(0)),
                 (unsigned)g_dev->read_reg(regs::RDT(0)));
        job_finish(job_kind_t::rx, snap.id, (uint64_t)trc);
        return KURD_t{};
    }

    if (st.frames == 0) {
        job_note(klog::level::ERROR,
                 "[e1000e] rx: no frames in %u ms window "
                 "(tester silent, or RX path broken)\n", (unsigned)ms);
        job_finish(job_kind_t::rx, snap.id, (uint64_t)SRC_LOC());
        return KURD_t{};
    }

    job_finish(job_kind_t::rx, snap.id, 0);
    return KURD_t{};
}

/// R0 观测窗口的默认/上限（毫秒）。上限只防误输入，不是硬件约束。
constexpr uint32_t kRxDefaultMs = 3000;
constexpr uint32_t kRxMaxMs     = 60000;

/// `e1000e rx <ms>` —— R0 / D0 的裸 RX 验证启动器。
/// 命令只校验参数并起 worker，立即返回；观测窗口在 worker 里跑。
KURD_t do_rx(const line_t* line, exec_log_slice& out)
{
    if (g_dev == nullptr) {
        out.print(klog::level::ERROR, "[e1000e] rx: online first\n");
        return fail();
    }

    uint32_t ms = kRxDefaultMs;
    if (line->token_count >= 3 &&
        (!token_u32(line->tokens[2], kRxMaxMs, &ms) || ms == 0)) {
        out.print(klog::level::ERROR,
                  "[e1000e] rx: bad ms (1..%u)\n", (unsigned)kRxMaxMs);
        return fail();
    }

    if (refuse_if_job_busy(out, "rx"))
        return fail();

    uint32_t id = 0;
    if (!job_launch(job_kind_t::rx, rx_body, 0, ms, &id, out))
        return fail();

    out.print(klog::level::INFO,
              "[e1000e] job: start id=%u kind=rx ms=%u\n",
              (unsigned)id, (unsigned)ms);
    return KURD_t{};
}

/// `e1000e online` —— 作业启动器：参数校验 / 自动定位 + 起 kthread，立即返回。
/// 对象生命周期留在 shell 线程（`status` / `regs` 在 pending 时可以只读地看它）；
/// 作业体只调 `probe()`，不新建、不销毁对象 —— 否则 status 会踩到已析构的对象。
KURD_t do_online(const line_t* line, exec_log_slice& out)
{
    if (refuse_if_job_busy(out, "online"))
        return fail();

    pcie_cfg::bdf_t bdf{};
    if (line->token_count < 3) {
        // 省略 BDF = 自动定位（CI 82574L / 实体机 I219 共用脚本）。
        auto_locate_ctx ctx{};
        pcie_cfg::enumerate(auto_locate_cb, &ctx);
        if (ctx.count == 0) {
            out.print(klog::level::ERROR,
                      "[e1000e] auto-locate: no Intel Ethernet controller (class 02/00)\n");
            return fail();
        }
        if (ctx.count > 1) {
            out.print(klog::level::ERROR,
                      "[e1000e] auto-locate: %u Intel Ethernet controllers; "
                      "pass BDF explicitly\n", (unsigned)ctx.count);
            return fail();
        }
        bdf = ctx.first;
        out.print(klog::level::INFO,
                  "[e1000e] auto-locate: bdf=%04x:%02x:%02x.%x\n",
                  (unsigned)bdf.seg, (unsigned)bdf.bus,
                  (unsigned)bdf.dev, (unsigned)bdf.func);
    } else if (!parse_bdf(line->tokens[2], &bdf)) {
        out.print(klog::level::ERROR, "[e1000e] bad BDF (expect bb:dd.f)\n");
        return fail();
    }

    // 同一 BDF 复用对象（generation 不清）；换 BDF 才重建。
    if (g_dev != nullptr && !same_bdf(g_bdf, bdf)) {
        (void)g_dev->offline();
        g_dev->~e1000e_device_v1_t();
        g_dev = nullptr;
    }
    if (g_dev == nullptr) {
        g_dev = ::new (static_cast<void*>(g_dev_storage)) e1000e_device_v1_t(bdf);
        g_bdf = bdf;
    }

    uint32_t id = 0;
    if (!job_launch(job_kind_t::online, online_body, 0, 0, &id, out))
        return fail();

    out.print(klog::level::INFO,
              "[e1000e] job: start id=%u kind=online bdf=%04x:%02x:%02x.%x\n",
              (unsigned)id, (unsigned)bdf.seg, (unsigned)bdf.bus,
              (unsigned)bdf.dev, (unsigned)bdf.func);
    out.print(klog::level::INFO,
              "[e1000e] online: started (probe runs in the job thread; "
              "`e1000e status` collects its log)\n");
    return KURD_t{};
}

KURD_t do_offline(exec_log_slice& out)
{
    // offline 保持**同步**：它只含 ≤20 ms 的有界等待（offline 内部的 drain），
    // 而且它是恢复路径 —— 作业 pending 时不能抢硬件，只能 BUSY。
    if (refuse_if_job_busy(out, "offline"))
        return fail();

    if (g_dev == nullptr) {
        out.print(klog::level::WARNING, "[e1000e] offline: no device object\n");
        return KURD_t{};
    }
    const loc_code_t rc = g_dev->offline();
    out.print(rc == 0 ? klog::level::INFO : klog::level::ERROR,
              "[e1000e] offline: phase=%s rc=%lu\n",
              phase_name(g_dev->phase()), (unsigned long)rc);
    return rc == 0 ? KURD_t{} : fail();
}

bool parse_len_n(const line_t* line, uint32_t* len_out, uint32_t* n_out)
{
    uint32_t len = 60;
    uint32_t n = 1;
    if (line->token_count >= 3) {
        if (line->tokens[2].num_value <= 0)
            return false;
        len = (uint32_t)line->tokens[2].num_value;
    }
    if (line->token_count >= 4) {
        if (line->tokens[3].num_value <= 0)
            return false;
        n = (uint32_t)line->tokens[3].num_value;
    }
    if (len < 14 || len > kMaxFrameLen || n == 0 || n > kTxCaseMaxFrames)
        return false;
    *len_out = len;
    *n_out = n;
    return true;
}

/// `e1000e tx / txhold` —— 作业启动器。真正的 `tx_wait_on` 在作业线程里跑，
/// 于是即使唤醒永久丢失，shell 照样能 `status` / `kglog` / `log flush`。
KURD_t do_tx(const line_t* line, exec_log_slice& out, bool hold_delivery)
{
    if (g_dev == nullptr) {
        out.print(klog::level::ERROR, "[e1000e] tx: online first\n");
        return fail();
    }

    uint32_t len = 60;
    uint32_t n = 1;
    if (!parse_len_n(line, &len, &n)) {
        out.print(klog::level::ERROR,
                  "[e1000e] tx: bad args (len 14..%u, n 1..%u)\n",
                  (unsigned)kMaxFrameLen, (unsigned)kTxCaseMaxFrames);
        return fail();
    }

    const job_kind_t kind = hold_delivery ? job_kind_t::txhold : job_kind_t::tx;
    if (refuse_if_job_busy(out, job_kind_name(kind)))
        return fail();

    uint32_t id = 0;
    if (!job_launch(kind, tx_body, len, n, &id, out))
        return fail();

    out.print(klog::level::INFO,
              "[e1000e] job: start id=%u kind=%s len=%u n=%u\n",
              (unsigned)id, job_kind_name(kind), (unsigned)len, (unsigned)n);
    return KURD_t{};
}

/// `e1000e hello [cycles]` —— H3 作业启动器（默认 3，上限 8；超出是参数错误）。
/// 25 B 帧的组帧与发送全部在 worker 里（`hello_body`），命令立即返回。
KURD_t do_hello(const line_t* line, exec_log_slice& out)
{
    if (g_dev == nullptr) {
        out.print(klog::level::ERROR, "[e1000e] hello: online first\n");
        return fail();
    }

    uint32_t cycles = kHelloDefaultCycles;
    if (line->token_count >= 3) {
        if (!token_u32(line->tokens[2], kHelloMaxCycles, &cycles) || cycles == 0) {
            out.print(klog::level::ERROR,
                      "[e1000e] hello: bad cycles (1..%u)\n",
                      (unsigned)kHelloMaxCycles);
            return fail();
        }
    }

    if (refuse_if_job_busy(out, "hello"))
        return fail();

    uint32_t id = 0;
    if (!job_launch(job_kind_t::hello, hello_body, 0, cycles, &id, out))
        return fail();

    out.print(klog::level::INFO,
              "[e1000e] job: start id=%u kind=hello cycles=%u\n",
              (unsigned)id, (unsigned)cycles);
    return KURD_t{};
}

/// `e1000e burst <len> <n>` —— H3.1 压测作业启动器。
/// 默认 len=64 / n=1000；len 14..9014（H4 巨帧），n 1..4096
/// （kTxCaseMaxFrames 只给 tx/txhold，压测有独立上限）。
/// 命令只校验参数并起 worker，立即返回。
KURD_t do_burst(const line_t* line, exec_log_slice& out)
{
    if (g_dev == nullptr) {
        out.print(klog::level::ERROR, "[e1000e] burst: online first\n");
        return fail();
    }

    uint32_t len = kBurstDefaultLen;
    uint32_t n   = kBurstDefaultN;
    if (line->token_count >= 3 &&
        (!token_u32(line->tokens[2], kMaxFrameLen, &len) || len < 14)) {
        len = 0;
    }
    if (line->token_count >= 4 &&
        (!token_u32(line->tokens[3], kBurstMaxN, &n) || n == 0)) {
        n = 0;
    }
    if (len < 14 || len > kMaxFrameLen || n == 0) {
        out.print(klog::level::ERROR,
                  "[e1000e] burst: bad args (len 14..%u, n 1..%u)\n",
                  (unsigned)kMaxFrameLen, (unsigned)kBurstMaxN);
        return fail();
    }

    if (refuse_if_job_busy(out, "burst"))
        return fail();

    uint32_t id = 0;
    if (!job_launch(job_kind_t::burst, burst_body, len, n, &id, out))
        return fail();

    out.print(klog::level::INFO,
              "[e1000e] job: start id=%u kind=burst len=%u n=%u\n",
              (unsigned)id, (unsigned)len, (unsigned)n);
    return KURD_t{};
}

/// 收割作业日志：库存在静态环里的「未读」行，逐行倒进本命令切片。
/// 每行先拷到 ≤160 B 栈缓冲，**锁外**打印（环锁只在 pop 期间持有）。
void drain_job_log(exec_log_slice& out)
{
    char line[160];
    while (job_log_pop_line(line, (uint32_t)sizeof(line)) > 0)
        out.print(klog::level::INFO, "%s", line);
}

/// `e1000e status` —— 只读、绝不 join。
/// 返回值语义：pending 或最近一次作业 failed → 本条命令失败，
/// 于是脚本的 `status` 行把作业失败传播成 `##SCRIPT_DONE## status=FAIL`。
KURD_t do_status(exec_log_slice& out)
{
    const job_snapshot_t job = job_snapshot();

    // ① 作业日志（作业体不持有命令切片，日志只能落在这里）
    drain_job_log(out);

    // ② 设备状态（pending 时不读 ICR：读清是单消费者，会偷走 TXDW）
    if (g_dev == nullptr) {
        out.print(klog::level::INFO, "[e1000e] status: no device object\n");
    } else {
        print_status(out, *g_dev, job.state == job_state_t::pending);
    }

    // ③ 作业状态行（脚本判据）
    out.print(klog::level::INFO,
              "[e1000e] job: state=%s id=%u kind=%s rc=%lu\n",
              job_state_name(job.state), (unsigned)job.id,
              job_kind_name(job.kind), (unsigned long)job.rc);

    if (job.state == job_state_t::pending) {
        out.print(klog::level::WARNING,
                  "[e1000e] status: job still pending (not joined) -> FAIL\n");
        return fail();
    }
    if (job.state == job_state_t::failed)
        return fail();
    return KURD_t{};
}

/// `e1000e jobs` —— 只读快照（排障用；判据仍在 `status` 上）。
KURD_t do_jobs(exec_log_slice& out)
{
    const job_snapshot_t job = job_snapshot();
    out.print(klog::level::INFO,
              "[e1000e] job: state=%s id=%u kind=%s rc=%lu len=%u n=%u\n",
              job_state_name(job.state), (unsigned)job.id,
              job_kind_name(job.kind), (unsigned long)job.rc,
              (unsigned)job.len, (unsigned)job.n);
    return KURD_t{};
}

KURD_t cmd_e1000e(const line_t* line, exec_log_slice& out)
{
    if (line == nullptr || line->token_count < 2) {
        out.print(klog::level::ERROR,
                  "[e1000e] usage: e1000e online [BDF] | offline | phy [BDF] | "
                  "phyrd <page> <reg> | phywr <page> <reg> <value> | "
                  "tx <len> <n> | txhold <len> <n> | hello [cycles] | "
                  "burst <len> <n> | rx [ms] | status | jobs | regs\n");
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
    if (tok_is(line->tokens[1], "phywr"))
        return do_phywr(line, out);
    if (tok_is(line->tokens[1], "tx"))
        return do_tx(line, out, false);
    if (tok_is(line->tokens[1], "txhold"))
        return do_tx(line, out, true);
    if (tok_is(line->tokens[1], "hello"))
        return do_hello(line, out);
    if (tok_is(line->tokens[1], "burst"))
        return do_burst(line, out);
    if (tok_is(line->tokens[1], "rx"))
        return do_rx(line, out);
    if (tok_is(line->tokens[1], "status"))
        return do_status(out);
    if (tok_is(line->tokens[1], "jobs"))
        return do_jobs(out);
    if (tok_is(line->tokens[1], "regs")) {
        if (g_dev == nullptr || g_dev->phase() < e1000e_device_v1_t::phase_t::located) {
            out.print(klog::level::ERROR, "[e1000e] regs: not located\n");
            return fail();
        }
        do_regs(out, *g_dev, job_is_pending());
        return KURD_t{};
    }

    out.print(klog::level::ERROR,
              "[ERROR] e1000e: unknown subcommand "
              "(online / offline / phy / phyrd / phywr / tx / txhold / hello / "
              "burst / rx / status / jobs / regs)\n");
    return KURD_t{};
}

const kshell_v2_cmd_t g_e1000e_v2_command_table[] = {
    {"e1000e",
     "Intel e1000e (82574): online [BDF] | offline | phy [BDF] | "
     "phyrd <page> <reg> | phywr <page> <reg> <value> (DANGEROUS) | "
     "tx <len> <n> | txhold <len> <n> | hello [cycles] | "
     "burst <len> <n> | rx [ms] | status | jobs | regs",
     cmd_e1000e, command_risk_level_t::SAFE, false},
};

}  // namespace

void register_e1000e_kshell_v2_commands()
{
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
