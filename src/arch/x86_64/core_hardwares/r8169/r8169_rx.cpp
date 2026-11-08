// ── 隔离守卫（Docs/r8169/interrupt_test_draft.md §12）──────────────
// 本文件是共享核心：纯轮询、无锁、无线程、无中断，只依赖 r8169::platform。
#if defined(R8169_KERNEL_LAYER)
#  error "shared r8169 core must not be compiled as kernel layer"
#endif
#if !defined(R8169_CORE_TU)
#  error "shared r8169 core must be compiled with R8169_CORE_TU"
#endif

/**
 * r8169_rx.cpp — RX 环 + 轮询收包（第三跳驱动半边）
 *
 * 契约与论证见 `Docs/r8169/rx_first_hop_draft.md`。本文件把最有价值的三段
 * 判断就地写成注释：寄存器顺序、OWN 归还顺序、游标归零。
 */
#include "arch/x86_64/core_hardwares/r8169/r8169_rx.h"

#include "arch/x86_64/core_hardwares/r8169/r8169_defs.h"
#include "arch/x86_64/core_hardwares/r8169/r8169_regs.h"

namespace R = r8169::regs;
namespace D = r8169::defs;

namespace {

inline uint32_t lo32(uint64_t v) { return static_cast<uint32_t>(v); }
inline uint32_t hi32(uint64_t v) { return static_cast<uint32_t>(v >> 32); }

// 文本比较（不信任外部 NUL）：变体名来自 /boot.cfg，长度已知。
inline bool text_is(const char* value, uint32_t len, const char* want)
{
    uint32_t i = 0;
    for (; i < len; ++i) {
        if (want[i] == '\0') return false;
        if (value[i] != want[i]) return false;
    }
    return want[i] == '\0';
}

} // namespace

namespace r8169 {

// ── 变体表 ────────────────────────────────────────────────────────
// base = Linux 全量：accept 广播/组播/本机物理地址、MAR0 全 1（组播全通）、
// RxMaxSize 16384、清 rxdvgate。其余五个各只改一个字段（W-R2 单变量）。
namespace {

constexpr uint32_t kAcceptBase =
    D::AcceptBroadcast | D::AcceptMulticast | D::AcceptMyPhys;

// 类别位掩码（与 r8169_rx_window.cpp 的 kClassChars 顺序一致）：
constexpr uint32_t cls_bit(uint32_t i) { return 1u << i; }
constexpr uint32_t kClsB = cls_bit(0), kClsM = cls_bit(1), kClsU = cls_bit(2),
                   kClsX = cls_bit(3), kClsL = cls_bit(4), kClsR = cls_bit(5);
constexpr uint32_t kClsAll = kClsB | kClsM | kClsU | kClsX | kClsL | kClsR;

// 每个变体的"应该看到什么"都来自 Linux 的默认行为，不是猜的：
//   base          accept=BC|MC|MyPhys + MAR0 全 1 ⇒ B/M/U/X/L 都该进；
//                 R 是被对端网卡补 pad 的假 runt，允许缺席也允许进；
//   no_rxdvgate   数据通路被 gate 住 ⇒ 预测一帧都进不来（若进了，Q3 3.7 要改）；
//   accept0       accept 全关 ⇒ 预测一帧都不进（证 accept 字段是总闸）；
//   myphys_only   只收本机单播 ⇒ 只有 U 进，其余（含广播的 L/X）全被过滤；
//   maxsize96     96 B 上限 ⇒ 60 B 类照进，L(1518) 被拒；
//   mar0_zero     组播 hash 全 0 且 accept 仍含 Multicast ⇒ 组播进不来。
// B=0 M=1 U=2 X=3 L=4 R=5
const rx_config kVariants[] = {
    { "base",        true,  kAcceptBase,    16384, 0xFFFFFFFFu,
      kClsB | kClsU | kClsX | kClsL, 0u, false },
    { "no_rxdvgate", false, kAcceptBase,    16384, 0xFFFFFFFFu,
      0u, kClsAll, true },
    { "accept0",     true,  0u,             16384, 0xFFFFFFFFu,
      0u, kClsAll, true },
    { "myphys_only", true,  D::AcceptMyPhys, 16384, 0xFFFFFFFFu,
      kClsU, kClsAll & ~kClsU, false },
    { "maxsize96",   true,  kAcceptBase,    96,    0xFFFFFFFFu,
      kClsB | kClsM | kClsU | kClsX, kClsL, false },
    { "mar0_zero",   true,  kAcceptBase,    16384, 0u,
      kClsB | kClsU | kClsX | kClsL, kClsM, false },
};

constexpr uint32_t kVariantCount = sizeof(kVariants) / sizeof(kVariants[0]);

} // namespace

const rx_config* rx_config_by_name(const char* name, uint32_t len)
{
    if (name == nullptr) return nullptr;
    for (uint32_t i = 0; i < kVariantCount; ++i) {
        if (text_is(name, len, kVariants[i].name)) return &kVariants[i];
    }
    return nullptr;
}

uint32_t rx_config_count() { return kVariantCount; }

const rx_config* rx_config_at(uint32_t index)
{
    return (index < kVariantCount) ? &kVariants[index] : nullptr;
}

// ── rx_ring ──────────────────────────────────────────────────────

rx_ring::rx_ring(platform& plat, controller& ctl) : plat_(plat), ctl_(ctl) {}

loc_code_t rx_ring::setup()
{
    if (ready_) return 0;

    // 环：256 × 16 B = 4 KiB，**4 KiB 对齐**（Linux 靠 dma_alloc_coherent 拿
    // 页对齐；这里显式要求，别指望分配器"通常"给对齐）。
    ring_ = plat_.dma_alloc(kDescCount * sizeof(rx_desc), 4096);
    if (!ring_.valid()) {
        plat_.log(log_level::error, "rx: ring dma_alloc(%lu) failed",
                  static_cast<unsigned long>(kDescCount * sizeof(rx_desc)));
        return SRC_LOC();
    }
    desc_ = static_cast<rx_desc*>(ring_.va);

    // 缓冲：每个描述符一块独立的 16 KiB（Linux 是 alloc_pages(get_order(16383))
    // ⇒ 16 KiB）。**不要求物理连续** —— 描述符自带 addr，连续与否无关；
    // 独立分配反而更容易成功，也便于失败时逐块回滚。
    bufs_allocated_ = 0;
    for (uint32_t i = 0; i < kDescCount; ++i) {
        buf_[i] = plat_.dma_alloc(kBufBytes, 16384);
        if (!buf_[i].valid()) {
            plat_.log(log_level::error,
                      "rx: buffer[%u] dma_alloc(%lu) failed "
                      "(allocated %u/%u before giving up)",
                      static_cast<unsigned>(i),
                      static_cast<unsigned long>(kBufBytes),
                      static_cast<unsigned>(bufs_allocated_),
                      static_cast<unsigned>(kDescCount));
            release();           // 整体回滚，不留半套环
            return SRC_LOC();
        }
        ++bufs_allocated_;
    }

    // 描述符初始化：链接阶段就把 OWN 交出去 —— MAC 一旦使能即可写。
    // 长度字段写的是**缓冲大小**（Linux 同样写 R8169_RX_BUF_SIZE），不是帧长。
    for (uint32_t i = 0; i < kDescCount; ++i) {
        const uint32_t eor = (i == kDescCount - 1) ? D::RingEnd : 0u;
        desc_[i].opts2 = 0;
        desc_[i].addr = buf_[i].pa;
        desc_[i].opts1 = D::DescOwn | eor | kBufBytes;
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    cur_ = 0;
    pass_ = 0;
    frames_total_ = 0;
    ready_ = true;

    plat_.log(log_level::info,
              "rx: ring ready %u desc x %u B @pa=0x%lx (align 4096), "
              "buffers %u KiB total",
              static_cast<unsigned>(kDescCount),
              static_cast<unsigned>(kBufBytes),
              static_cast<unsigned long>(ring_.pa),
              static_cast<unsigned>((kDescCount * 16384u) / 1024u));
    return 0;
}

loc_code_t rx_ring::start(const rx_config& cfg)
{
    if (!ready_) return SRC_LOC();

    // ① rxdvgate：`MISC(0xf0).bit19` 必须清。Linux 在 `rtl_hw_start_8168h_1`
    //    清一次、在 `rtl_wol_enable_rx` 又清一次 —— 说明掉电/复位会把它重新
    //    置上，所以这是**每次 bring-up 都要做**的动作，不是一次性开关。
    //    只做 read-modify-write：同地址还有别的位。
    const uint32_t misc_before = ctl_.r32(R::MISC);
    if (cfg.disable_rxdvgate) {
        ctl_.w32(R::MISC, misc_before & ~D::RXDV_GATED_EN);
    }

    // ② 配置窗口：RxMaxSize 与环基址都在 Cfg9346 解锁期间写。
    ctl_.w8(R::Cfg9346, static_cast<uint8_t>(D::Cfg9346_Unlock));
    ctl_.w16(R::RxMaxSize, static_cast<uint16_t>(cfg.max_size));

    // ③ 环基址：与 TX 同一段 magic —— **先 high 后 low**，然后回读自证。
    ctl_.w32(R::RxDescAddrHigh, hi32(ring_.pa));
    ctl_.w32(R::RxDescAddrLow, lo32(ring_.pa));
    const uint64_t back = static_cast<uint64_t>(ctl_.r32(R::RxDescAddrLow)) |
                          (static_cast<uint64_t>(ctl_.r32(R::RxDescAddrHigh)) << 32);
    ctl_.w8(R::Cfg9346, static_cast<uint8_t>(D::Cfg9346_Lock));
    if (back != ring_.pa) {
        plat_.log(log_level::error,
                  "rx: RxDescAddr write-back mismatch (wrote 0x%lx read 0x%lx)",
                  static_cast<unsigned long>(ring_.pa),
                  static_cast<unsigned long>(back));
        return SRC_LOC();
    }

    (void)ctl_.r8(R::ChipCmd);   // PCI commit：读一个寄存器把上面的 MMIO 推下去

    // ④ **先使能、后配 RxConfig** —— 与 TX 相反，照 Linux `rtl_hw_start`。
    //    这里只**置** CmdRxEnb（read-modify-write，不碰 CmdTxEnb）：本轮
    //    本身不武装 TX（TSAD 指向固件残值，置 TxEnb 会让 MAC 从随便什么
    //    地方取描述符）。但 W-R3（panic 路径）要求 RX 与 TX 能共用一个环集：
    //    两个模块各自整写 ChipCmd 会互相把对方的使能位抹掉，所以从 2026-11-04
    //    起两处都改成"置自己那一位"。单独跑 RX 时读回值仍是 0x08，与 W-R1
    //    的实测一致（`chipcmd(0x00->0x08)`），行为不变。
    const uint32_t chipcmd_before = ctl_.r8(R::ChipCmd);
    ctl_.w8(R::ChipCmd, static_cast<uint8_t>(chipcmd_before | D::CmdRxEnb));

    // ⑤ RxConfig = rtl_init_rxcfg(VER_46)：40..52 分支 = 128B 中断合并 +
    //    multi + DMA burst + early off。中断位照抄（IntrMask=0 ⇒ 不会真来中断，
    //    但保留 Linux 的取值，避免"我们少配了一位"这种变量混进来）。
    const uint32_t rxcfg =
        D::RX128_INT_EN | D::RX_MULTI_EN | D::RX_DMA_BURST | D::RX_EARLY_OFF;
    ctl_.w32(R::RxConfig, rxcfg);

    // ⑥ MAR0 / MAR0+4：组播 hash（Linux 默认全 1 = 全通）。
    ctl_.w32(R::MAR0 + 4, cfg.mar0);
    ctl_.w32(R::MAR0 + 0, cfg.mar0);

    // ⑦ accept 字段：只改低 6 位（burst/fifo/中断位必须留着）。
    const uint32_t tmp = ctl_.r32(R::RxConfig);
    ctl_.w32(R::RxConfig, (tmp & ~D::RX_CONFIG_ACCEPT_MASK) | cfg.accept);

    // ⑧ 轮询模型：中断全屏蔽，并清一次 IntrStatus（W1C）。
    ctl_.w16(R::IntrMask, 0x0000);
    ctl_.w16(R::IntrStatus, 0xFFFF);

    // ⑨ 软件游标归零。写 RxDescAddr 会把 MAC 的取描述符指针**复位到环首**，
    //    而软件游标是我们自己的状态、芯片不会来通知 —— 与 W-W3 踩出的 TX
    //    那个 bug（accf8c8）同源。RX 侧这条**尚未在真机上证实**：若归零反而
    //    收不到、不归零才收得到，说明 RX 读指针行为与 TX 不同，那也是结论，
    //    写进台账。
    cur_ = 0;
    pass_ = 0;
    frames_total_ = 0;

    // 读回几个关键值：配置到底有没有生效，别只在纸面上相信。
    const uint32_t rxcfg_now = ctl_.r32(R::RxConfig);
    const uint32_t maxsize_now = ctl_.r16(R::RxMaxSize);
    const uint32_t misc_now = ctl_.r32(R::MISC);
    const uint32_t chipcmd_now = ctl_.r8(R::ChipCmd);
    plat_.log(log_level::info,
              "rx: start variant=%s rxdvgate(0x%lx->0x%lx)=%s "
              "maxsize=%u rxconfig=0x%08lx accept=0x%lx mar0=0x%08lx "
              "chipcmd(0x%02lx->0x%02lx)",
              cfg.name,
              static_cast<unsigned long>(misc_before),
              static_cast<unsigned long>(misc_now),
              (misc_now & D::RXDV_GATED_EN) ? "SET" : "clear",
              static_cast<unsigned>(maxsize_now),
              static_cast<unsigned long>(rxcfg_now),
              static_cast<unsigned long>(rxcfg_now & D::RX_CONFIG_ACCEPT_MASK),
              static_cast<unsigned long>(cfg.mar0),
              static_cast<unsigned long>(chipcmd_before),
              static_cast<unsigned long>(chipcmd_now));
    return 0;
}

void rx_ring::stop()
{
    if (!ready_) return;
    ctl_.w8(R::ChipCmd, 0);
    (void)ctl_.r8(R::ChipCmd);   // 提交
}

uint32_t rx_ring::rearm()
{
    if (!ready_ || desc_ == nullptr) return 0;

    // 顺序与 release_desc 一致：先清 opts2 → 屏障 → 最后写 opts1 的 OWN。
    // 整环重写是**有意的**：复位边界上那些"MAC 写了一半"或"写完还没取"的
    // 描述符，内容已经不可信；与其猜哪一条是干净的，不如全部重发。
    uint32_t discarded = 0;
    for (uint32_t i = 0; i < kDescCount; ++i) {
        if ((desc_[i].opts1 & D::DescOwn) == 0) ++discarded;
        desc_[i].opts2 = 0;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        const uint32_t eor = (i == kDescCount - 1) ? D::RingEnd : 0u;
        desc_[i].opts1 = D::DescOwn | eor | kBufBytes;
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    cur_ = 0;
    pass_ = 0;
    frames_total_ = 0;
    return discarded;
}

void rx_ring::release()
{
    for (uint32_t i = 0; i < kDescCount; ++i) {
        if (buf_[i].valid()) {
            plat_.dma_free(buf_[i]);
            buf_[i] = dma_buffer{};
        }
    }
    if (ring_.valid()) {
        plat_.dma_free(ring_);
        ring_ = dma_buffer{};
    }
    desc_ = nullptr;
    bufs_allocated_ = 0;
    cur_ = 0;
    pass_ = 0;
    frames_total_ = 0;
    ready_ = false;
}

void rx_ring::release_desc(uint32_t idx)
{
    volatile rx_desc& d = desc_[idx];
    d.opts2 = 0;
    // OWN 就是"MAC 可以覆盖这块内存了"的旗子：先立旗再写内容 = 让 MAC 写一半。
    // 所以顺序固定：清 opts2 → 全屏障 → 最后写 opts1。
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    const uint32_t eor = (idx == kDescCount - 1) ? D::RingEnd : 0u;
    d.opts1 = D::DescOwn | eor | kBufBytes;
}

uint32_t rx_ring::poll(uint32_t budget, rx_consumer& sink)
{
    if (!ready_ || desc_ == nullptr) return 0;

    uint32_t got = 0;
    for (uint32_t i = 0; i < budget; ++i) {
        volatile rx_desc& d = desc_[cur_];
        const uint32_t status = d.opts1;
        if ((status & D::DescOwn) != 0) break;   // MAC 还没写回 = 环到此为止

        // OWN 已清 ⇒ 帧内容可信。屏障挡住"先读缓冲、后读 OWN"的重排。
        __atomic_thread_fence(__ATOMIC_ACQUIRE);

        rx_frame_info f{};
        f.desc_index = cur_;
        f.len_with_fcs = status & 0x3FFFu;   // 含 4 B FCS
        f.status = status;
        f.data = static_cast<const uint8_t*>(buf_[cur_].va);
        f.capacity = kBufBytes;
        sink.on_frame(f);

        release_desc(cur_);                  // 交回去，MAC 才能继续写
        ++cur_;
        if (cur_ >= kDescCount) cur_ = 0;
        ++got;
        ++frames_total_;
    }
    ++pass_;
    return got;
}

} // namespace r8169
