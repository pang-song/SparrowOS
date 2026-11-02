#pragma once
/**
 * e1000e_controller.h — 平台中立 e1000e 控制器（init.elf 原型）
 *
 * ════════════════════════════════════════════════════════════════
 * 一句话规格（2026-11-02 设计方拍板）
 * ════════════════════════════════════════════════════════════════
 *   · 只做一对 TX / RX 队列（queue 0）；
 *   · 无中断：IMS 全屏蔽，TX 完成靠轮询描述符 DD；
 *   · TX / RX 各 256 个 entry（与 Linux e1000e 默认值一致）；
 *   · RX 的“怎么收包”暂时留白：环、描述符、每个 entry 的预分配缓冲区
 *     全部就绪，但不打开 RCTL.EN，也不提供 receive API；
 *   · TX 提供同步 send_frame()：把一整个 MAC 帧（不含 FCS）拷进该
 *     entry 的预分配缓冲区，提交描述符并轮询到 DD。
 *
 * ════════════════════════════════════════════════════════════════
 * 为什么取 256
 * ════════════════════════════════════════════════════════════════
 *   Linux e1000e 的默认值（e1000.h）：
 *       E1000_DEFAULT_TXD = 256，E1000_DEFAULT_RXD = 256
 *       E1000_MIN_TXD/RXD = 64，E1000_MAX_TXD/RXD = 4096
 *   本原型直接对齐默认值 256：
 *       · 16B 描述符 × 256 = 4096B，正好 128B 的整数倍；
 *       · 按 e1000e 的 ALIGN(ring->size, 4096) 分配 4KiB；
 *       · 后续要调 4096 只改这里，分配与 TDLEN/RDLEN 都会跟着走。
 *
 * ════════════════════════════════════════════════════════════════
 * 内存布局（全部经 platform::dma_alloc，物理连续、CPU 可访问）
 * ════════════════════════════════════════════════════════════════
 *   TX ring      : 256 × 16B = 4096B，分配 4096B（4KiB 对齐）
 *   TX buffers   : 256 × 2048B = 512KiB，每个 entry 一块
 *   RX ring      : 256 × 16B = 4096B，分配 4096B
 *   RX buffers   : 256 × (2048B + 2B NET_IP_ALIGN) = 512KiB + 512B
 *
 *   TX 的 2048B 覆盖标准以太网帧（含 VLAN 1522B），但不覆盖巨帧；
 *   巨帧是后续实验，需要 RCTL.LPE / BSEX / PBA 重配，不在本版。
 *   RX 的 +2B 是 NET_IP_ALIGN 头空间：让 IP 头落在 4B 边界，与 e1000e 的
 *   __netdev_alloc_skb_ip_align 同目的；不是 DMA 硬件对齐要求。
 *
 * ════════════════════════════════════════════════════════════════
 * TX 帧接口契约
 * ════════════════════════════════════════════════════════════════
 *   result send_frame(const void* frame, uint16_t length,
 *                     uint32_t timeout_us = DEFAULT_TX_TIMEOUT_US);
 *
 *   · frame 指向完整 Ethernet II 帧：dst[6] + src[6] + ethertype[2] + payload；
 *   · 长度不包含 FCS；描述符用 IFCS 让硬件追加 FCS；
 *   · 帧长可以小于 60B（不含 FCS）：TCTL.PSP=1 由硬件补齐；
 *   · 同步语义：返回 ok 时该描述符已 DD，缓冲区可以安全复用；
 *   · 调用方负责构造 MAC 头；驱动不解析 EtherType，也不做 VLAN/TSO/校验和卸载。
 *
 * ════════════════════════════════════════════════════════════════
 * 两条生命周期（2026-11-03 设计方拍板）
 * ════════════════════════════════════════════════════════════════
 * init() 先读 PCI device id 判定家族，再走对应生命周期：
 *
 *   · generic — 82571/82572/82573/82574/82583/80003es2lan（82571.c）。
 *       QEMU `-device e1000e` 是 82574L（8086:10d3），走这条：只做
 *       “软静默 + 重写环 + TCTL.EN”，不碰 MAC/PHY 复位。TCG 回归用这条。
 *
 *   · pch — I219（ich8lan.c）。本机 I219-LM 18（8086:550b）走这条：
 *       完整的 MAC 全局复位、集成 PHY（LANPHYPC/SMBus/K1/ULP）、
 *       LAN_INIT_DONE、autoneg 广告、流控水位、I219 描述符环 hang 复位。
 *       细节与逐条 Linux 出处见 e1000e_pch_bringup.cpp 文件头。
 *
 * shutdown() 对称：generic 只停数据面；pch 走 e1000e_down(reset=true)
 * + PHY 掉电，并在归还 DMA 页前清掉 TDBAL/TDLEN/RDBAL/RDLEN。
 *
 * ════════════════════════════════════════════════════════════════
 * 当前不做（明确留白）
 * ════════════════════════════════════════════════════════════════
 *   · RX 收包 / 回收 / 上层投递（RCTL.EN 保持 0）；
 *   · 中断、MSI-X、多队列、RSS；
 *   · NVM/Flash 读取（校验和、LED 扩展配置、EEE 广告、PBA 字符串）、
 *     manageability pass-through、WoL、PTP、PHY 统计；
 *   · 巨帧、VLAN、TSO、校验和卸载。
 *   PCH 路径的 “SKIP” 点在 e1000e_pch_bringup.cpp 与
 *   Docs/NIC_I219/e1000e_pch_lifecycle_draft.md 里逐条列明。
 */
#include <stdint.h>

#include "init/core_hardwares/e1000e/e1000e_defs.h"
#include "init/core_hardwares/e1000e/e1000e_desc.h"
#include "init/core_hardwares/e1000e/e1000e_platform.h"

namespace e1000e {

// ── 队列规模 ──────────────────────────────────────────────────
inline constexpr uint32_t TX_ENTRY_COUNT = 256;
inline constexpr uint32_t RX_ENTRY_COUNT = 256;

// ── 每个 entry 的预分配缓冲区 ─────────────────────────────────
inline constexpr uint32_t TX_BUFFER_BYTES   = 2048;
inline constexpr uint32_t RX_BUFFER_BYTES   = 2048;
inline constexpr uint32_t RX_BUFFER_HEADROOM = 2;   // NET_IP_ALIGN
inline constexpr uint32_t RX_BUFFER_STRIDE  = RX_BUFFER_BYTES + RX_BUFFER_HEADROOM;

// ── ring 尺寸（e1000e 分配策略：size 取 ALIGN(...,4096)）──────
inline constexpr uint32_t TX_RING_BYTES =
    TX_ENTRY_COUNT * desc::DESC_ALIGN;
inline constexpr uint32_t RX_RING_BYTES =
    RX_ENTRY_COUNT * desc::DESC_ALIGN;
inline constexpr uint32_t TX_RING_ALLOC_BYTES =
    (TX_RING_BYTES + desc::RING_ALLOC_ALIGN - 1u) & ~(desc::RING_ALLOC_ALIGN - 1u);
inline constexpr uint32_t RX_RING_ALLOC_BYTES =
    (RX_RING_BYTES + desc::RING_ALLOC_ALIGN - 1u) & ~(desc::RING_ALLOC_ALIGN - 1u);

inline constexpr uint32_t TX_BUFFER_POOL_BYTES = TX_ENTRY_COUNT * TX_BUFFER_BYTES;
inline constexpr uint32_t RX_BUFFER_POOL_BYTES = RX_ENTRY_COUNT * RX_BUFFER_STRIDE;

inline constexpr uint32_t DEFAULT_TX_TIMEOUT_US = 100'000;   // 100 ms

// 描述符 ring 的硬件粒度自检：count 取 8 的倍数（16B 描述符）即满足 128B。
static_assert(TX_RING_BYTES % desc::RING_LEN_ALIGN == 0,
              "TX ring length must be a multiple of 128B");
static_assert(RX_RING_BYTES % desc::RING_LEN_ALIGN == 0,
              "RX ring length must be a multiple of 128B");
static_assert(TX_RING_ALLOC_BYTES % desc::RING_ALLOC_ALIGN == 0,
              "TX ring allocation must be 4KB aligned");
static_assert(RX_RING_ALLOC_BYTES % desc::RING_ALLOC_ALIGN == 0,
              "RX ring allocation must be 4KB aligned");
static_assert(TX_BUFFER_BYTES >= 1522,
              "TX buffer must hold a standard VLAN-tagged Ethernet frame");

// ── 状态 / 阶段 ───────────────────────────────────────────────
enum class status : uint8_t {
    ok = 0,
    invalid_param,
    not_found,
    no_resource,
    no_mac,
    not_ready,
    too_large,
    timeout,
    hardware_fault,
};

/**
 * 设备家族：决定 init/shutdown 走哪条生命周期。
 *
 *   · generic — 82571/82572/82573/82574/82583/80003es2lan 家族
 *       (Linux 82571.c / 80003es2lan.c)。QEMU `-device e1000e`
 *       (82574L, 8086:10d3) 属于这一族，走既有的最小 bring-up。
 *   · pch — ICH8/ICH9/ICH10/PCH 家族（Linux ich8lan.c）。本机
 *       I219-LM 18 (8086:550b) 走这一族，做完整的 MAC/PHY 生命周期。
 */
enum class family : uint8_t {
    generic = 0,
    pch,
};

/**
 * PCH 世代。数值顺序与 Linux `enum e1000_mac_type` 的 PCH 段一致，
 * 因此 ich8lan.c 里所有 `hw->mac.type >= e1000_pch_xxx` 的判据都能
 * 原样翻译成 `pch_gen_ >= pch_generation::xxx`。
 */
enum class pch_generation : uint8_t {
    none = 0,     // 非 PCH（generic 家族）
    ich8lan,
    ich9lan,
    ich10lan,
    pchlan,
    pch2lan,
    lpt,
    spt,
    cnp,
    tgp,
    adp,
    mtp,
    lnp,
    ptp,
    nvp,
};

enum class stage : uint8_t {
    none = 0,
    pci_enable,
    bar_map,
    mac_read,
    quiesce,
    tx_alloc,
    rx_alloc,
    tx_setup,
    rx_setup,
    tx_send,
    pch_phy,
    pch_reset,
    pch_hw_init,
    pch_link,
    shutdown,
};

struct result {
    status code = status::ok;
    stage  step = stage::none;

    constexpr bool ok() const { return code == status::ok; }
};

/**
 * 把 PCI device id 映射到 PCH 世代。
 *
 * 分档依据 Linux e1000e/netdev.c 的 `e1000_pci_tbl`（driver_data）以及
 * `ich8lan.c` 里各 `e1000_pch_*_info` 的 `.mac` 字段：
 *   board_pch_lpt → lpt, board_pch_spt → spt, board_pch_cnp → cnp,
 *   board_pch_tgp → tgp, board_pch_adp → adp, board_pch_mtp → mtp,
 *   board_pch_ptp → ptp。
 * 非 PCH 的 8257x/80003es2lan 返回 none。
 */
pch_generation classify_pch_generation(uint16_t device_id);

/**
 * 一对 TX/RX 队列的同步控制器。
 *
 * 生命周期（显式两段式，禁止全局对象）：
 *   controller ctrl;                          // 栈 / placement new
 *   result r = ctrl.init(host, device);       // 失败时自动回滚
 *   ...
 *   r = ctrl.send_frame(frame, len);          // 同步、轮询 DD
 *   ...
 *   ctrl.shutdown();                          // 显式拆除，幂等
 *
 * 线程模型：单线程、无中断、不睡眠；所有寄存器访问都是 MMIO，DMA 内存
 * 由 platform 保证物理连续且 cache 一致。
 */
class controller {
public:
    controller() = default;
    ~controller() = default;

    controller(const controller&) = delete;
    controller& operator=(const controller&) = delete;

    /**
     * 绑定平台与设备并完成 bring-up。
     *
     * @param host    平台服务（生命周期必须长于 controller）
     * @param device  平台已定位的设备（ECAM + BAR0）
     *
     * 已 ready 时重复调用返回 ok（不会重复分配）。
     * 失败时：不留下半建控制器；DMA、映射全部回滚，state 回未初始化。
     */
    result init(platform& host, const pci_device& device);

    /// 对称拆除：停 TX/RX、屏蔽中断、解除 BAR0 映射、归还 DMA。幂等。
    void shutdown();

    bool ready() const { return ready_; }

    /// 本机 MAC（RAH0.AV 有效且是合法单播时才有意义）。
    const uint8_t* mac() const { return mac_; }

    uint32_t tx_entry_count() const { return TX_ENTRY_COUNT; }
    uint32_t rx_entry_count() const { return RX_ENTRY_COUNT; }
    uint32_t tx_frames_sent() const { return tx_frames_sent_; }

    /// 走的是哪条生命周期（generic = 82574L 等；pch = I219/ich8lan）。
    family dev_family() const { return family_; }

    /// PCH 世代；generic 家族返回 none。
    pch_generation pch_gen() const { return pch_gen_; }

    /// PCI device id（配置空间 0x02，小端 16 位）。
    uint16_t device_id() const { return device_id_; }

    /// 最近一次 link 判定（PCH 路径会读 PHY BMSR / STATUS）。
    bool link_up() const { return link_up_; }

    /// RX 环是否已就绪（缓冲区已挂好；接收 API 尚未实现，RCTL.EN=0）。
    bool rx_armed() const { return rx_armed_; }

    /**
     * 发送一个完整 Ethernet II MAC 帧（不含 FCS）。
     *
     * 同步：返回 ok 时描述符已 DD，entry 的 TX 缓冲区可以复用。
     * 长度上限 = TX_BUFFER_BYTES（2048B）；超过返回 too_large。
     * 帧短于 60B 由 TCTL.PSP 补齐。
     */
    result send_frame(const void* frame, uint16_t length,
                      uint32_t timeout_us = DEFAULT_TX_TIMEOUT_US);

private:
    result failure(stage step, status code) const { return {code, step}; }

    result detect_family();
    result init_generic();
    result init_pch();
    void   shutdown_pch();
    void   free_dma_and_mmio();

    result enable_pci_device();
    result map_bar();
    result read_mac();
    void   quiesce();
    result allocate_tx();
    result allocate_rx();
    result setup_tx();
    result setup_rx();

    // ── PCH（I219 / ich8lan.c）生命周期 ──────────────────────
    // 所有名字去掉 E1000_ 前缀后与 Linux 源一一对应；返回 false 表示
    // 该步骤失败（调用方负责记录 stage/status 并回滚）。
    bool pch_acquire_swflag();
    void pch_release_swflag();
    bool pch_reset_blocked();
    bool pch_disable_pcie_master();

    bool phy_mdic_read(uint32_t addr, uint32_t reg, uint16_t* out);
    bool phy_mdic_write(uint32_t addr, uint32_t reg, uint16_t value);
    bool phy_set_page(uint32_t page_shifted);
    bool phy_hv_read(uint32_t offset, uint16_t* out);
    bool phy_hv_write(uint32_t offset, uint16_t value);
    bool pch_get_phy_id();
    defs::phy_kind phy_kind_from_id(uint32_t id) const;

    bool pch_init_phy_workarounds();
    bool pch_phy_is_accessible(uint32_t* id);
    bool pch_toggle_lanphypc();
    bool pch_reconfigure_k1();
    bool pch_disable_ulp(bool force);
    bool pch_phy_hw_reset_generic();
    bool pch_get_cfg_done();
    bool pch_lan_init_done();
    bool pch_post_phy_reset();
    bool pch_oem_bits_config(bool d0_state);
    bool pch_reset_hw();
    bool pch_read_mac();
    bool pch_init_hw();
    bool pch_initialize_hw_bits();
    bool pch_setup_link();
    bool pch_setup_copper_link_pch_lpt();
    bool pch_copper_link_setup_82577();
    bool pch_phy_setup_autoneg();
    bool pch_force_mac_fc();
    bool pch_config_fc_after_link_up();
    bool pch_has_link(bool* link, uint32_t iterations, uint32_t interval_us);
    bool pch_flush_desc_rings();
    void pch_clear_hw_cntrs();
    void pch_power_up_phy();
    void pch_power_down_phy();
    bool pch_check_mng_mode() const;
    void pch_get_hw_control();
    void pch_release_hw_control();

    uint32_t rd32(uint32_t offset) const;
    void     wr32(uint32_t offset, uint32_t value);

    // ── 外部世界 ─────────────────────────────────────────────
    platform*   host_ = nullptr;
    pci_device  device_{};

    // ── 设备窗口 ─────────────────────────────────────────────
    volatile uint8_t* bar_ = nullptr;
    uint64_t          bar_bytes_ = 0;

    // ── 身份 ─────────────────────────────────────────────────
    uint8_t mac_[6] = {};
    bool    ready_ = false;

    // ── 设备家族 / PCH 世代 ──────────────────────────────────
    family         family_ = family::generic;
    pch_generation pch_gen_ = pch_generation::none;
    uint16_t       device_id_ = 0;

    // ── PCH 集成 PHY 状态 ────────────────────────────────────
    defs::phy_kind phy_type_ = defs::phy_kind::unknown;
    uint32_t       phy_id_ = 0;
    uint32_t       phy_revision_ = 0;
    uint32_t       phy_addr_ = 2;          // I219 普通 MII 页走 PHY addr 2
    bool           phy_retry_enabled_ = false;
    uint32_t       phy_retry_count_ = 0;
    bool           swflag_held_ = false;
    bool           drv_load_set_ = false;
    bool           link_up_ = false;

    // e1000e_reset() 给 PCH 的默认水位（MTU <= 1500）。
    uint32_t       fc_high_water_ = defs::FC_HIGH_WATER_PCH;
    uint32_t       fc_low_water_ = defs::FC_LOW_WATER_PCH;
    defs::fc_mode  fc_current_ = defs::fc_mode::full;

    // ── DMA 资源 ─────────────────────────────────────────────
    dma_buffer tx_ring_{};
    dma_buffer tx_buffers_{};
    dma_buffer rx_ring_{};
    dma_buffer rx_buffers_{};

    volatile desc::tx_desc*         tx_desc_ = nullptr;
    volatile desc::rx_desc_extended* rx_desc_ = nullptr;
    volatile uint8_t*               tx_buf_va_ = nullptr;
    volatile uint8_t*               rx_buf_va_ = nullptr;

    uint32_t tx_tail_ = 0;
    uint32_t tx_frames_sent_ = 0;
    bool     rx_armed_ = false;
};

} // namespace e1000e
