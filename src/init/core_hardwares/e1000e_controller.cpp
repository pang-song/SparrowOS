/**
 * e1000e_controller.cpp — e1000e 单队列 TX/RX 控制器（init.elf 原型）
 *
 * 规格与接口契约见 e1000e_controller.h。本文件只做寄存器/DMA/描述符操作，
 * 不包含 PCIe 枚举、不包含平台适配、不包含 SpDB 帧构造。
 *
 * 初始化顺序（刻意不做完整 MAC reset）：
 *   1. 使能 PCI Command.MEM + BusMaster；
 *   2. UC 映射 BAR0；
 *   3. 从 RAR0 读 MAC，要求 RAH0.AV=1 且是合法单播；
 *   4. 软静默：关 TX/RX、屏蔽全部中断、读 ICR 清挂起、等 10ms；
 *   5. 分配 TX/RX ring 与每 entry 的缓冲区；
 *   6. 编程 TDBAL/TDBAH/TDLEN/TDH/TDT、TCTL（先不 EN）；
 *   7. 编程 RFCTL/RDBAL/RDBAH/RDLEN/RDH/RDT、RCTL（EN=0，接收留白）；
 *   8. TCTL.EN=1，TX 可用。
 *
 * 为什么第 4 步只做“软静默”而不是 CTRL.RST：
 *   QEMU e1000e 上固件留下的状态足够干净，重写 ring/TCTL 即可发包；
 *   完整 reset 会牵出 NVM 重读、PHY 训练、PCH manageability 等真机问题，
 *   属于实体机 I219 bring-up 的下一轮，不在本版伪造。
 *   代价：本版只保证在 QEMU（以及固件已把 MAC 交给 OS 的机器）上工作。
 */
#include "init/core_hardwares/e1000e/e1000e_controller.h"

#include "init/core_hardwares/e1000e/e1000e_defs.h"
#include "init/core_hardwares/e1000e/e1000e_regs.h"

namespace e1000e {

namespace R = e1000e::regs;
namespace D = e1000e::defs;

namespace {

// ════════════════════════════════════════════════════════════════
// PCI 配置空间（ECAM）：16 位访问用 32 位 RMW
// ════════════════════════════════════════════════════════════════
inline uint16_t cfg_read16(volatile uint8_t* cfg, uint32_t off)
{
    return *reinterpret_cast<volatile uint16_t*>(cfg + off);
}

inline uint32_t cfg_read32(volatile uint8_t* cfg, uint32_t off)
{
    return *reinterpret_cast<volatile uint32_t*>(cfg + off);
}

void cfg_write16(volatile uint8_t* cfg, uint32_t off, uint16_t value)
{
    // 有些 ECAM 实现只保证 32 位访问；不要直接写 16 位。
    const uint32_t aligned = off & ~3u;
    const uint32_t shift   = (off & 2u) * 8u;
    uint32_t v = cfg_read32(cfg, aligned);
    v = (v & ~(0xFFFFu << shift)) | (static_cast<uint32_t>(value) << shift);
    *reinterpret_cast<volatile uint32_t*>(cfg + aligned) = v;
}

bool mac_is_valid_unicast(const uint8_t mac[6])
{
    bool all_zero = true;
    bool all_ff   = true;
    for (uint32_t i = 0; i < 6; ++i) {
        if (mac[i] != 0x00) all_zero = false;
        if (mac[i] != 0xFF) all_ff   = false;
    }
    if (all_zero || all_ff) return false;
    if ((mac[0] & 0x01u) != 0) return false;   // 组播/广播位
    return true;
}

void dma_fence()
{
    // 提交描述符前保证 buffer_addr/length/cmd 已对设备可见，
    // 轮询 DD 前保证观察到设备写入。x86_64 上 cache 一致，不需要 flush。
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

inline uint32_t low32(uint64_t v)  { return static_cast<uint32_t>(v); }
inline uint32_t high32(uint64_t v) { return static_cast<uint32_t>(v >> 32); }

} // namespace

// ════════════════════════════════════════════════════════════════
// 寄存器访问
// ════════════════════════════════════════════════════════════════

uint32_t controller::rd32(uint32_t offset) const
{
    return *reinterpret_cast<volatile uint32_t*>(bar_ + offset);
}

void controller::wr32(uint32_t offset, uint32_t value)
{
    *reinterpret_cast<volatile uint32_t*>(bar_ + offset) = value;
}

// ════════════════════════════════════════════════════════════════
// bring-up
// ════════════════════════════════════════════════════════════════

result controller::enable_pci_device()
{
    if (device_.config == nullptr) {
        return failure(stage::pci_enable, status::invalid_param);
    }

    // 非破坏性检查：读 vendor，确认 ECAM 窗口真的指向一个 function。
    if (cfg_read16(device_.config, 0x00) == 0xFFFFu) {
        return failure(stage::pci_enable, status::not_found);
    }

    // Command 寄存器：Memory Space (bit1) + Bus Master (bit2)。
    // e1000e 是 PCIe 设备，寄存器走 MMIO、DMA 走 Bus Master；缺一不可。
    const uint16_t cmd = cfg_read16(device_.config, 0x04);
    const uint16_t new_cmd = static_cast<uint16_t>(cmd | 0x0006u);
    cfg_write16(device_.config, 0x04, new_cmd);

    host_->log(log_level::info,
               "pci cmd 0x%04x -> 0x%04x (MEM+BM)",
               static_cast<unsigned>(cmd), static_cast<unsigned>(new_cmd));
    return {};
}

result controller::detect_family()
{
    if (device_.config == nullptr) {
        return failure(stage::none, status::invalid_param);
    }

    const uint16_t vendor = cfg_read16(device_.config, 0x00);
    const uint16_t device = cfg_read16(device_.config, 0x02);
    if (vendor != 0x8086u) {
        return failure(stage::none, status::not_found);
    }

    device_id_ = device;
    const pch_generation gen = classify_pch_generation(device);
    if (gen == pch_generation::none) {
        family_ = family::generic;
        host_->log(log_level::info,
                   "family: generic (pci 8086:%04x, minimal bring-up)",
                   static_cast<unsigned>(device));
    } else {
        family_ = family::pch;
        pch_gen_ = gen;
        host_->log(log_level::info,
                   "family: pch generation=%u (pci 8086:%04x, ich8lan.c lifecycle)",
                   static_cast<unsigned>(gen), static_cast<unsigned>(device));
    }
    return {};
}

result controller::map_bar()
{
    if (device_.bar0_pa == 0 || device_.bar0_bytes < 0x6000u) {
        return failure(stage::bar_map, status::invalid_param);
    }

    bar_bytes_ = device_.bar0_bytes;
    bar_ = static_cast<volatile uint8_t*>(
        host_->map_mmio(device_.bar0_pa, bar_bytes_));
    if (bar_ == nullptr) {
        return failure(stage::bar_map, status::no_resource);
    }

    host_->log(log_level::info, "BAR0 pa=0x%lx bytes=0x%lx mapped",
               static_cast<unsigned long>(device_.bar0_pa),
               static_cast<unsigned long>(bar_bytes_));
    return {};
}

result controller::read_mac()
{
    const uint32_t ral = rd32(R::RAL(0));
    const uint32_t rah = rd32(R::RAH(0));

    if ((rah & D::RAH_AV) == 0) {
        return failure(stage::mac_read, status::no_mac);
    }

    uint8_t mac[6];
    mac[0] = static_cast<uint8_t>(ral);
    mac[1] = static_cast<uint8_t>(ral >> 8);
    mac[2] = static_cast<uint8_t>(ral >> 16);
    mac[3] = static_cast<uint8_t>(ral >> 24);
    mac[4] = static_cast<uint8_t>(rah);
    mac[5] = static_cast<uint8_t>(rah >> 8);

    if (!mac_is_valid_unicast(mac)) {
        return failure(stage::mac_read, status::no_mac);
    }

    for (uint32_t i = 0; i < 6; ++i) mac_[i] = mac[i];
    host_->log(log_level::info,
               "MAC %02x:%02x:%02x:%02x:%02x:%02x (RAH0.AV=1)",
               mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return {};
}

void controller::quiesce()
{
    // 先停数据面，再屏蔽中断；顺序与 e1000e_down 的“先关 RX/TX 再关 IRQ”一致。
    const uint32_t old_tctl = rd32(R::TCTL);
    wr32(R::TCTL, old_tctl & ~D::TCTL_EN);

    const uint32_t old_rctl = rd32(R::RCTL);
    wr32(R::RCTL, old_rctl & ~D::RCTL_EN);

    // IMC 写全 1 = 屏蔽全部中断；ICR 是 R/clr，读一次把固件挂起的位清掉。
    wr32(R::IMC, 0xFFFFFFFFu);
    (void)rd32(R::ICR);

    // 等正在进行的 DMA/描述符事务落地。Linux e1000e 在这条路径上等 10ms；
    // 第一版保持同样量级，不为省几毫秒把竞态留给下一跳。
    host_->delay_us(10'000);

    host_->log(log_level::info,
               "quiesce: TCTL 0x%08x -> 0x%08x, RCTL 0x%08x -> 0x%08x, IMS masked",
               static_cast<unsigned>(old_tctl),
               static_cast<unsigned>(old_tctl & ~D::TCTL_EN),
               static_cast<unsigned>(old_rctl),
               static_cast<unsigned>(old_rctl & ~D::RCTL_EN));
}

result controller::allocate_tx()
{
    tx_ring_ = host_->dma_alloc(TX_RING_ALLOC_BYTES, desc::RING_ALLOC_ALIGN);
    if (!tx_ring_.valid()) {
        return failure(stage::tx_alloc, status::no_resource);
    }

    tx_buffers_ = host_->dma_alloc(TX_BUFFER_POOL_BYTES, desc::RING_ALLOC_ALIGN);
    if (!tx_buffers_.valid()) {
        return failure(stage::tx_alloc, status::no_resource);
    }

    tx_desc_ = reinterpret_cast<volatile desc::tx_desc*>(tx_ring_.va);
    tx_buf_va_ = static_cast<volatile uint8_t*>(tx_buffers_.va);
    tx_tail_ = 0;
    tx_frames_sent_ = 0;

    host_->log(log_level::info,
               "TX: %u entries, ring pa=0x%lx bytes=0x%x (alloc=0x%x), "
               "buffers pa=0x%lx bytes=0x%lx",
               static_cast<unsigned>(TX_ENTRY_COUNT),
               static_cast<unsigned long>(tx_ring_.pa),
               static_cast<unsigned>(TX_RING_BYTES),
               static_cast<unsigned>(TX_RING_ALLOC_BYTES),
               static_cast<unsigned long>(tx_buffers_.pa),
               static_cast<unsigned long>(TX_BUFFER_POOL_BYTES));
    return {};
}

result controller::allocate_rx()
{
    rx_ring_ = host_->dma_alloc(RX_RING_ALLOC_BYTES, desc::RING_ALLOC_ALIGN);
    if (!rx_ring_.valid()) {
        return failure(stage::rx_alloc, status::no_resource);
    }

    rx_buffers_ = host_->dma_alloc(RX_BUFFER_POOL_BYTES, desc::RING_ALLOC_ALIGN);
    if (!rx_buffers_.valid()) {
        return failure(stage::rx_alloc, status::no_resource);
    }

    rx_desc_ = reinterpret_cast<volatile desc::rx_desc_extended*>(rx_ring_.va);
    rx_buf_va_ = static_cast<volatile uint8_t*>(rx_buffers_.va);

    // 每个 entry 预分配一块独立缓冲区：buffer_addr 指向 data 起点（+2 头空间），
    // reserved 必须为 0。即使 RCTL.EN=0，描述符也先挂好，接收 API 落地时
    // 只需要写消费逻辑，不再动分配。
    for (uint32_t i = 0; i < RX_ENTRY_COUNT; ++i) {
        rx_desc_[i].read.buffer_addr =
            rx_buffers_.pa + static_cast<uint64_t>(i) * RX_BUFFER_STRIDE +
            RX_BUFFER_HEADROOM;
        rx_desc_[i].read.reserved = 0;
    }

    host_->log(log_level::info,
               "RX: %u entries, ring pa=0x%lx bytes=0x%x (alloc=0x%x), "
               "buffers pa=0x%lx bytes=0x%lx stride=%u headroom=%u",
               static_cast<unsigned>(RX_ENTRY_COUNT),
               static_cast<unsigned long>(rx_ring_.pa),
               static_cast<unsigned>(RX_RING_BYTES),
               static_cast<unsigned>(RX_RING_ALLOC_BYTES),
               static_cast<unsigned long>(rx_buffers_.pa),
               static_cast<unsigned long>(RX_BUFFER_POOL_BYTES),
               static_cast<unsigned>(RX_BUFFER_STRIDE),
               static_cast<unsigned>(RX_BUFFER_HEADROOM));
    return {};
}

result controller::setup_tx()
{
    // ring 基址 / 长度 / 头尾。TDLEN 是真实 ring 字节数（2048），
    // 不是 allocation 的 4096——后者只是 e1000e 的分配策略。
    wr32(R::TDBAL(0), low32(tx_ring_.pa));
    wr32(R::TDBAH(0), high32(tx_ring_.pa));
    wr32(R::TDLEN(0), TX_RING_BYTES);
    wr32(R::TDH(0), 0);
    wr32(R::TDT(0), 0);

    // 每个描述符预先挂上自己的缓冲区；发包时只改 length/cmd。
    for (uint32_t i = 0; i < TX_ENTRY_COUNT; ++i) {
        tx_desc_[i].buffer_addr =
            tx_buffers_.pa + static_cast<uint64_t>(i) * TX_BUFFER_BYTES;
        tx_desc_[i].lower.data = 0;
        tx_desc_[i].upper.data = 0;
    }

    // TCTL：PSP 让硬件补齐短帧；RTLC 允许 late collision 重传；
    // CT/COLD 用 e1000e 的通用值（15 / 63）。
    // 先不置 EN：等 RX 环也写完再统一打开 TX。
    uint32_t tctl = rd32(R::TCTL);
    tctl &= ~(D::TCTL_CT | D::TCTL_COLD);
    tctl |= D::TCTL_PSP | D::TCTL_RTLC |
            (D::COLLISION_THRESHOLD << D::CT_SHIFT) |
            (D::COLLISION_DISTANCE << D::COLD_SHIFT);
    wr32(R::TCTL, tctl & ~D::TCTL_EN);

    host_->log(log_level::info,
               "TX setup: TDBAL=0x%08x TDBAH=0x%08x TDLEN=0x%x TCTL=0x%08x (EN=0)",
               low32(tx_ring_.pa), high32(tx_ring_.pa),
               static_cast<unsigned>(TX_RING_BYTES),
               static_cast<unsigned>(tctl));
    return {};
}

result controller::setup_rx()
{
    // 扩展 RX 描述符：RFCTL.EXTEN=1（与 e1000e 的 setup_rctl 一致）。
    const uint32_t rfctl = rd32(R::RFCTL);
    wr32(R::RFCTL, rfctl | D::RFCTL_EXTEN);

    wr32(R::RDBAL(0), low32(rx_ring_.pa));
    wr32(R::RDBAH(0), high32(rx_ring_.pa));
    wr32(R::RDLEN(0), RX_RING_BYTES);
    wr32(R::RDH(0), 0);
    // 硬件拥有 tail 之前的描述符：RX_ENTRY_COUNT 个全部交给它。
    wr32(R::RDT(0), RX_ENTRY_COUNT - 1u);

    // RCTL：广播使能、2048B 缓冲、SECRC 去 FCS、非混杂、非巨帧。
    // 0x00030000 是 size 字段（RCTL_SZ_*），先清干净再选 2048。
    uint32_t rctl = rd32(R::RCTL);
    rctl &= ~(D::RCTL_EN | D::RCTL_SBP | D::RCTL_LPE | D::RCTL_BSEX |
              D::RCTL_SZ_4096 | D::RCTL_MO_3 | D::RCTL_VFE |
              D::RCTL_UPE | D::RCTL_MPE);
    rctl |= D::RCTL_BAM | D::RCTL_LBM_NO | D::RCTL_RDMTS_HALF |
            D::RCTL_SZ_2048 | D::RCTL_SECRC;

    // 接收 API 留白：环和缓冲区已经挂好，但先不打开 RCTL.EN。
    // 这样无人回收时硬件不会把 ring 填满后静默丢包；等 receive API 落地，
    // 在“消费 + 回收 RDT”的同一段代码里再置 EN。
    rctl &= ~D::RCTL_EN;
    wr32(R::RCTL, rctl);
    rx_armed_ = true;

    host_->log(log_level::info,
               "RX setup: RDBAL=0x%08x RDBAH=0x%08x RDLEN=0x%x RDT=%u "
               "RCTL=0x%08x (EN=0, receive API intentionally absent)",
               low32(rx_ring_.pa), high32(rx_ring_.pa),
               static_cast<unsigned>(RX_RING_BYTES),
               static_cast<unsigned>(RX_ENTRY_COUNT - 1u),
               static_cast<unsigned>(rctl));
    return {};
}

result controller::init(platform& host, const pci_device& device)
{
    if (ready_) return {};

    // 不允许在未 shutdown 的对象上重入 init；第一版直接用 invalid_param
    // 把“调用方忘了 shutdown”暴露出来，而不是静默覆盖指针。
    if (host_ != nullptr) {
        return failure(stage::none, status::invalid_param);
    }

    host_ = &host;
    device_ = device;

    result r = enable_pci_device();
    if (!r.ok()) { shutdown(); return r; }

    // 家族判定只读 ECAM 配置空间，必须在碰任何 MAC 寄存器之前完成：
    // pch 家族要做 CTRL.RST / PHY 训练，generic 家族只做软静默。
    r = detect_family();
    if (!r.ok()) { shutdown(); return r; }

    r = map_bar();
    if (!r.ok()) { shutdown(); return r; }

    if (family_ == family::pch) {
        return init_pch();
    }
    return init_generic();
}

result controller::init_generic()
{
    result r = read_mac();
    if (!r.ok()) { shutdown(); return r; }

    quiesce();

    r = allocate_tx();
    if (!r.ok()) { shutdown(); return r; }

    r = allocate_rx();
    if (!r.ok()) { shutdown(); return r; }

    r = setup_tx();
    if (!r.ok()) { shutdown(); return r; }

    r = setup_rx();
    if (!r.ok()) { shutdown(); return r; }

    // TX 最后使能；RX 的 EN 仍为 0（接收留白）。
    const uint32_t tctl = rd32(R::TCTL);
    wr32(R::TCTL, tctl | D::TCTL_EN);

    ready_ = true;
    host_->log(log_level::info,
               "ready: TX %u entries enabled, RX %u entries armed "
               "(RCTL.EN=0); no interrupts, TX polled",
               static_cast<unsigned>(TX_ENTRY_COUNT),
               static_cast<unsigned>(RX_ENTRY_COUNT));
    return {};
}

void controller::free_dma_and_mmio()
{
    platform* host = host_;

    if (bar_ != nullptr && host != nullptr) {
        host->unmap_mmio(bar_, bar_bytes_);
    }
    bar_ = nullptr;
    bar_bytes_ = 0;

    if (host != nullptr) {
        host->dma_free(rx_buffers_);
        host->dma_free(rx_ring_);
        host->dma_free(tx_buffers_);
        host->dma_free(tx_ring_);
    }

    rx_buffers_ = dma_buffer{};
    rx_ring_ = dma_buffer{};
    tx_buffers_ = dma_buffer{};
    tx_ring_ = dma_buffer{};

    tx_desc_ = nullptr;
    rx_desc_ = nullptr;
    tx_buf_va_ = nullptr;
    rx_buf_va_ = nullptr;
}

void controller::shutdown()
{
    // PCH 路径先按 e1000e_down(reset=true) 的次序停数据面 + 复位 MAC/PHY；
    // generic 路径保持原来的“软静默 + 解除映射”。
    if (family_ == family::pch && bar_ != nullptr && host_ != nullptr) {
        shutdown_pch();
    } else if (bar_ != nullptr && host_ != nullptr) {
        const uint32_t tctl = rd32(R::TCTL);
        wr32(R::TCTL, tctl & ~D::TCTL_EN);
        const uint32_t rctl = rd32(R::RCTL);
        wr32(R::RCTL, rctl & ~D::RCTL_EN);
        wr32(R::IMC, 0xFFFFFFFFu);
        (void)rd32(R::ICR);
    }

    free_dma_and_mmio();

    tx_tail_ = 0;
    tx_frames_sent_ = 0;
    rx_armed_ = false;
    ready_ = false;
    host_ = nullptr;
    device_ = pci_device{};
    for (uint32_t i = 0; i < 6; ++i) mac_[i] = 0;

    family_ = family::generic;
    pch_gen_ = pch_generation::none;
    device_id_ = 0;
    phy_type_ = defs::phy_kind::unknown;
    phy_id_ = 0;
    phy_revision_ = 0;
    phy_addr_ = 2;
    phy_retry_enabled_ = false;
    phy_retry_count_ = 0;
    swflag_held_ = false;
    drv_load_set_ = false;
    link_up_ = false;
    fc_high_water_ = D::FC_HIGH_WATER_PCH;
    fc_low_water_ = D::FC_LOW_WATER_PCH;
    fc_current_ = D::fc_mode::full;
}

// ════════════════════════════════════════════════════════════════
// TX
// ════════════════════════════════════════════════════════════════

result controller::send_frame(const void* frame, uint16_t length,
                              uint32_t timeout_us)
{
    if (!ready_ || tx_desc_ == nullptr || bar_ == nullptr) {
        return failure(stage::tx_send, status::not_ready);
    }
    if (frame == nullptr || length == 0) {
        return failure(stage::tx_send, status::invalid_param);
    }
    if (length > TX_BUFFER_BYTES) {
        return failure(stage::tx_send, status::too_large);
    }

    const uint32_t idx = tx_tail_;
    const uint32_t next = (idx + 1u) % TX_ENTRY_COUNT;

    // 1. 拷进该 entry 的预分配缓冲区（不走堆、不跨 entry）。
    volatile uint8_t* dst = tx_buf_va_ + static_cast<uint64_t>(idx) * TX_BUFFER_BYTES;
    const uint8_t* src = static_cast<const uint8_t*>(frame);
    for (uint32_t i = 0; i < length; ++i) {
        dst[i] = src[i];
    }

    // 2. 写 legacy TX 描述符：EOP | IFCS | RS，DEXT=0。
    //    cso/css/special 保持 0；不做 TSO / 校验和卸载。
    volatile desc::tx_desc* d = tx_desc_ + idx;
    d->buffer_addr = tx_buffers_.pa +
                     static_cast<uint64_t>(idx) * TX_BUFFER_BYTES;
    d->lower.data = D::TXD_CMD_EOP | D::TXD_CMD_IFCS | D::TXD_CMD_RS |
                    static_cast<uint32_t>(length);
    d->upper.data = 0;                     // 清掉上一次的 DD/错误位

    dma_fence();

    // 3. 推进 tail，硬件开始 DMA。
    tx_tail_ = next;
    wr32(R::TDT(0), next);

    // 4. 轮询 DD。e1000e 的 TX 完成位由硬件回写到 descriptors[i].upper.status。
    const uint64_t start = host_->now_us();
    for (;;) {
        const uint32_t status = d->upper.fields.status;
        if ((status & D::TXD_STAT_DD) != 0) {
            if ((status & (D::TXD_STAT_EC | D::TXD_STAT_LC |
                           D::TXD_STAT_TU)) != 0) {
                host_->log(log_level::error,
                           "tx desc %u status=0x%02x (EC/LC/TU), tdh=%u tdt=%u",
                           static_cast<unsigned>(idx),
                           static_cast<unsigned>(status),
                           static_cast<unsigned>(rd32(R::TDH(0))),
                           static_cast<unsigned>(rd32(R::TDT(0))));
                return failure(stage::tx_send, status::hardware_fault);
            }
            ++tx_frames_sent_;
            return {};
        }

        if ((host_->now_us() - start) >= timeout_us) {
            host_->log(log_level::error,
                       "tx timeout: desc=%u len=%u status=0x%02x tdh=%u tdt=%u",
                       static_cast<unsigned>(idx),
                       static_cast<unsigned>(length),
                       static_cast<unsigned>(status),
                       static_cast<unsigned>(rd32(R::TDH(0))),
                       static_cast<unsigned>(rd32(R::TDT(0))));
            return failure(stage::tx_send, status::timeout);
        }
    }
}

} // namespace e1000e
