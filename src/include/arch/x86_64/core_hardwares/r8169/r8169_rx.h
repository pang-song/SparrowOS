#pragma once
/**
 * r8169_rx.h — RX 环 + 轮询收包（第三跳 W-R1/W-R2 的驱动半边）
 *
 * 设计契约见 kernel 仓 `Docs/r8169/rx_first_hop_draft.md`（draft，2026-11-04）。
 * 本文件只写"代码怎么用"，不重复文档里的论证。
 *
 * 形状取 Linux 全量（`r8169_main.c`）：
 *   · 256 个 16B「正常」描述符（不是 jumbo 描述符），环 4 KiB；
 *   · 每个描述符一个 **16383 B** 缓冲（`R8169_RX_BUF_SIZE = SZ_16K - 1`），
 *     各自独立分配（不要求物理连续 —— 描述符自带 addr，连续与否无关）；
 *   · `RxMaxSize = 16384`。这三条一起构成的副产品：**9K 巨帧在这颗芯片上
 *     免费**（`rtl_jumbo_max()` 对 VER_46 返回 JUMBO_9K，`rtl_jumbo_config()`
 *     对 VER_46 什么都不配），以后换 MTU 不用动环。
 *
 * OWN 的方向与 TX 相反，别记反：
 *   · 我们写 `opts1 = DescOwn | len(缓冲大小)` ⇒ "这块给你了"；
 *   · MAC 写完清 OWN、把帧长（**含 4 B FCS**）填进低 14 位；
 *   · 我们读完再把它交回去（`release_desc`），顺序：opts2 → 屏障 → opts1。
 *
 * 轮询模型：单线程、无中断、`IntrMask = 0`。`poll()` 一次 = 扫一圈（有预算），
 * 返回本圈取到的帧数；**一次取到多帧不是"同时到达"**，是轮询分辨率 ——
 * 调用方要把 `pass_index()` 和"本圈几帧"一起记下来。
 */
#include <stdint.h>

#include "arch/x86_64/core_hardwares/r8169/r8169_controller.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_platform.h"

namespace r8169 {

/**
 * 一个 RX 变体的配置（W-R2 的消融就是"只改其中一个字段"）。
 *
 * 六个变体的取值都对照过 Linux 的默认行为（`rtl_init_rxcfg` / `rtl_set_rx_mode`
 * / `rtl_disable_rxdvgate`），`base` = Linux 全量。
 */
struct rx_config {
    const char* name;            ///< 变体名（进日志，见 §7 的表）
    bool        disable_rxdvgate;///< true = 清 MISC.bit19（Linux 每次都清）
    uint32_t    accept;          ///< RxConfig 低 6 位（AcceptErr..AcceptAllPhys）
    uint32_t    max_size;        ///< RxMaxSize（Linux: 16384）
    uint32_t    mar0;            ///< MAR0 / MAR0+4（组播 hash；Linux: 全 1）

    // ── 该变体"应该看到什么"（W-R2 的判据由数据驱动，不靠人现场读）──
    // 位 = 类别下标（B=0 M=1 U=2 X=3 L=4 R=5，见 r8169_rx_window.cpp）。
    uint32_t    required_mask;   ///< 这些类别**必须**收到
    uint32_t    forbidden_mask;  ///< 这些类别**必须收不到**（被过滤掉）
    bool        expect_no_frames;///< 强预测：一帧都不该进来（0 帧也是"符合预期"）
};

/// 变体名 → 配置。未知名返回 nullptr（调用方据此打"未知变体"并跳过）。
const rx_config* rx_config_by_name(const char* name, uint32_t len);

/// 变体总数 + 按下标取（日志里列可选值用）。
uint32_t rx_config_count();
const rx_config* rx_config_at(uint32_t index);

/// 一帧的读回结果（判读只需要这些字段）。
struct rx_frame_info {
    uint32_t       desc_index;   ///< 环下标
    uint32_t       len_with_fcs; ///< opts1 & 0x3FFF —— **含 4 B FCS**
    uint32_t       status;       ///< opts1 原始值（RxRES/RxRUNT/RxCRC/RxRWT）
    const uint8_t* data;         ///< 缓冲首地址（L2 帧内容 + FCS）
    uint32_t       capacity;     ///< 该缓冲字节数（kBufBytes）
};

/// 收帧回调。约定：**回调里不许打印**（热路径），只累加。
class rx_consumer {
public:
    virtual ~rx_consumer() = default;
    virtual void on_frame(const rx_frame_info& f) = 0;
};

class rx_ring {
public:
    /// Linux `NUM_RX_DESC`。
    static constexpr uint32_t kDescCount = 256;
    /// Linux `R8169_RX_BUF_SIZE`（SZ_16K - 1）。
    static constexpr uint32_t kBufBytes = 16383;

    rx_ring(platform& plat, controller& ctl);

    /// 分配环 + 256 个缓冲并把描述符全部交给 MAC（OWN=1）。失败**整体回滚**。
    loc_code_t setup();

    /// 按变体编程寄存器并使能 RX（顺序照 Linux，见 .cpp 的注释）。失败 → SRC_LOC()。
    loc_code_t start(const rx_config& cfg);

    /// 停 RX（ChipCmd 清 CmdRxEnb）。不释放 DMA。
    void stop();

    /**
     * 分配无关地重新武装整条环（W-R3，panic 路径的硬要求：不能再分配）。
     *
     * 把所有描述符恢复成 `OWN|EOR|kBufBytes`，游标/计数归零。**必须在 RX
     * 已停（或芯片在复位中）之后调用** —— 否则会与 MAC 的写回抢同一块
     * 描述符，属于数据竞争而不是"重新武装"。
     *
     * @return 被丢弃的"已完成但还没被取走"的描述符数（OWN=0）。
     *         复位边界上这几帧的 RMON 已经计过数、但内容没被读走 ——
     *         判据要把这个数加回去，否则会误判"设备多记了帧"。
     */
    uint32_t rearm();

    /// 归还全部 DMA（幂等）。环里的描述符内容一并丢弃。
    void release();

    /**
     * 扫一圈：从软件游标起，最多取 budget 个已完成的描述符。
     *
     * @return 本圈取到的帧数（0 = 环空）。取到即回调 + 立即归还描述符。
     */
    uint32_t poll(uint32_t budget, rx_consumer& sink);

    uint32_t pass_index() const { return pass_; }
    uint32_t frames_total() const { return frames_total_; }
    bool     ready() const { return ready_; }
    uint64_t ring_pa() const { return ring_.pa; }

private:
    struct rx_desc {
        volatile uint32_t opts1;
        volatile uint32_t opts2;
        volatile uint64_t addr;
    };
    static_assert(sizeof(rx_desc) == 16, "r8169 RX 描述符必须是 16 字节");

    /// 把 idx 号描述符交回 MAC：opts2 → 屏障 → opts1（顺序不能反）。
    void release_desc(uint32_t idx);

    platform&   plat_;
    controller& ctl_;

    dma_buffer ring_{};
    dma_buffer buf_[kDescCount]{};
    rx_desc*   desc_ = nullptr;

    uint32_t cur_ = 0;            ///< 软件游标（环下标）
    uint32_t pass_ = 0;           ///< poll() 调用次数
    uint32_t frames_total_ = 0;
    uint32_t bufs_allocated_ = 0;
    bool     ready_ = false;
};

} // namespace r8169
