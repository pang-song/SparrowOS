/**
 * e1000e_pch_bringup.cpp — I219 / PCH 家族的 init→shutdown 生命周期
 *
 * 为什么单独一份文件：
 *   QEMU 的 `-device e1000e` 是 82574L（generic 家族，82571.c），只要
 *   “软静默 + 重写环 + TCTL.EN” 就能发包；真机 I219（ich8lan.c）则必须走
 *   MAC 全局复位、集成 PHY 的 LANPHYPC/SMBus 解锁、K1 重配、LAN_INIT_DONE、
 *   autoneg 广告、I219 描述符环 hang 复位等一整套“阴间”流程。两条路径
 *   目标不同、失败模式不同，混在一个函数里会让人误以为 generic 也覆盖了
 *   真机。这里把 PCH 生命周期独立成 TU，generic 路径保持原样。
 *
 * 权威来源（逐条可 grep 对拍）：
 *   Linux 7.2.10 drivers/net/ethernet/intel/e1000e/
 *     · ich8lan.c  : reset_hw / init_hw / initialize_hw_bits /
 *                    init_phy_workarounds / post_phy_reset /
 *                    setup_link / setup_copper_link_pch_lpt /
 *                    disable_ulp / oem_bits_config / rar_set / lan_init_done
 *     · phy.c      : MDIC 访问、HV 分页寄存器、PHY reset、autoneg、
 *                    has_link、force_mac_fc
 *     · netdev.c   : e1000e_reset / e1000e_down / e1000_flush_desc_rings /
 *                    get_hw_control / release_hw_control
 *     · ich8lan.h  : FWSM / H2ME / FEXTNVM* / HV_* / ULP 位
 *
 * 刻意不做（每一处都在代码里标了 “SKIP”，文档同步记录）：
 *   · NVM/Flash 读取（校验和、MAC 备份、PBA 字符串、LCD 扩展配置、EEE 广告）
 *     —— init.elf 没有 NVM 子系统，且本跳只需要数据面；
 *   · manageability pass-through / WoL / PTP / PHY 统计；
 *   · 中断、MSI-X、多队列、RSS；
 *   · PHY 的 page 800（Host Wakeup）特殊访问 —— I219 的 post-reset 只用到
 *     page 769/770/779，page 800 保留为显式“未实现”，避免假装支持。
 *
 * 与 Linux 的一处自觉偏差（安全所需）：
 *   shutdown 在归还 DMA 页之前显式把 TDBAL/TDBAH/TDLEN/TDH/TDT 与
 *   RDBAL/RDBAH/RDLEN/RDH/RDT 清零。Linux 的 free 路径依赖“设备已 down”，
 *   但它不会把这些页再交给别人；我们的 page_allocator 会立刻复用，
 *   留着悬空环基址等于给下一轮 init 埋 DMA 写坏内存的雷。
 */
#include "init/core_hardwares/e1000e/e1000e_controller.h"

#include "init/core_hardwares/e1000e/e1000e_defs.h"
#include "init/core_hardwares/e1000e/e1000e_regs.h"

namespace e1000e {

namespace R = e1000e::regs;
namespace D = e1000e::defs;

namespace {

// ── ECAM 配置空间：16 位非破坏读（与控制器同法，但本 TU 独立）──
inline uint16_t cfg_read16(volatile uint8_t* cfg, uint32_t off)
{
    return *reinterpret_cast<volatile uint16_t*>(cfg + off);
}

bool mac_is_valid_unicast(const uint8_t mac[6])
{
    bool all_zero = true;
    bool all_ff = true;
    for (uint32_t i = 0; i < 6; ++i) {
        if (mac[i] != 0x00) all_zero = false;
        if (mac[i] != 0xFF) all_ff = false;
    }
    if (all_zero || all_ff) return false;
    if ((mac[0] & 0x01u) != 0) return false;
    return true;
}

// e1000_fc_tx_pause 位属于 current_mode（full/rx_pause/tx_pause）。
bool fc_has_tx_pause(D::fc_mode mode)
{
    return mode == D::fc_mode::full || mode == D::fc_mode::tx_pause;
}

void dma_fence()
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

} // namespace

// ════════════════════════════════════════════════════════════════
// 器件识别：device id → PCH 世代
// ════════════════════════════════════════════════════════════════

pch_generation classify_pch_generation(uint16_t device_id)
{
    using namespace dev_id;

    switch (device_id) {
    // ── LPT / I217 / I218 (board_pch_lpt) ──
    case E1000_DEV_ID_PCH_LPT_I217_LM:
    case E1000_DEV_ID_PCH_LPT_I217_V:
    case E1000_DEV_ID_PCH_LPTLP_I218_LM:
    case E1000_DEV_ID_PCH_LPTLP_I218_V:
    case E1000_DEV_ID_PCH_I218_LM2:
    case E1000_DEV_ID_PCH_I218_V2:
    case E1000_DEV_ID_PCH_I218_LM3:
    case E1000_DEV_ID_PCH_I218_V3:
        return pch_generation::lpt;

    // ── SPT (board_pch_spt) ──
    case E1000_DEV_ID_PCH_SPT_I219_LM:
    case E1000_DEV_ID_PCH_SPT_I219_V:
    case E1000_DEV_ID_PCH_SPT_I219_LM2:
    case E1000_DEV_ID_PCH_SPT_I219_V2:
    case E1000_DEV_ID_PCH_LBG_I219_LM3:
    case E1000_DEV_ID_PCH_SPT_I219_LM4:
    case E1000_DEV_ID_PCH_SPT_I219_V4:
    case E1000_DEV_ID_PCH_SPT_I219_LM5:
    case E1000_DEV_ID_PCH_SPT_I219_V5:
    case E1000_DEV_ID_PCH_CMP_I219_LM12:
    case E1000_DEV_ID_PCH_CMP_I219_V12:
        return pch_generation::spt;

    // ── CNP (board_pch_cnp)：CNP / ICP / CMP 10-11 同一 .mac ──
    case E1000_DEV_ID_PCH_CNP_I219_LM6:
    case E1000_DEV_ID_PCH_CNP_I219_V6:
    case E1000_DEV_ID_PCH_CNP_I219_LM7:
    case E1000_DEV_ID_PCH_CNP_I219_V7:
    case E1000_DEV_ID_PCH_ICP_I219_LM8:
    case E1000_DEV_ID_PCH_ICP_I219_V8:
    case E1000_DEV_ID_PCH_ICP_I219_LM9:
    case E1000_DEV_ID_PCH_ICP_I219_V9:
    case E1000_DEV_ID_PCH_CMP_I219_LM10:
    case E1000_DEV_ID_PCH_CMP_I219_V10:
    case E1000_DEV_ID_PCH_CMP_I219_LM11:
    case E1000_DEV_ID_PCH_CMP_I219_V11:
        return pch_generation::cnp;

    // ── TGP (board_pch_tgp) ──
    case E1000_DEV_ID_PCH_TGP_I219_LM13:
    case E1000_DEV_ID_PCH_TGP_I219_V13:
    case E1000_DEV_ID_PCH_TGP_I219_LM14:
    case E1000_DEV_ID_PCH_TGP_I219_V14:
    case E1000_DEV_ID_PCH_TGP_I219_LM15:
    case E1000_DEV_ID_PCH_TGP_I219_V15:
        return pch_generation::tgp;

    // ── ADP (board_pch_adp)：ADR/RPL/ADP 同一 .mac ──
    case E1000_DEV_ID_PCH_RPL_I219_LM23:
    case E1000_DEV_ID_PCH_RPL_I219_V23:
    case E1000_DEV_ID_PCH_ADP_I219_LM16:
    case E1000_DEV_ID_PCH_ADP_I219_V16:
    case E1000_DEV_ID_PCH_ADP_I219_LM17:
    case E1000_DEV_ID_PCH_ADP_I219_V17:
    case E1000_DEV_ID_PCH_RPL_I219_LM22:
    case E1000_DEV_ID_PCH_RPL_I219_V22:
    case E1000_DEV_ID_PCH_ADP_I219_LM19:
    case E1000_DEV_ID_PCH_ADP_I219_V19:
        return pch_generation::adp;

    // ── MTP / LNP / ARL (board_pch_mtp)：本机 I219-LM 18 = 0x550b ──
    case E1000_DEV_ID_PCH_MTP_I219_LM18:
    case E1000_DEV_ID_PCH_MTP_I219_V18:
    case E1000_DEV_ID_PCH_LNP_I219_LM20:
    case E1000_DEV_ID_PCH_LNP_I219_V20:
    case E1000_DEV_ID_PCH_LNP_I219_LM21:
    case E1000_DEV_ID_PCH_LNP_I219_V21:
    case E1000_DEV_ID_PCH_ARL_I219_LM24:
    case E1000_DEV_ID_PCH_ARL_I219_V24:
        return pch_generation::mtp;

    // ── PTP / NVL (board_pch_ptp) ──
    case E1000_DEV_ID_PCH_PTP_I219_LM25:
    case E1000_DEV_ID_PCH_PTP_I219_V25:
    case E1000_DEV_ID_PCH_PTP_I219_LM27:
    case E1000_DEV_ID_PCH_PTP_I219_V27:
    case E1000_DEV_ID_PCH_NVL_I219_LM29:
    case E1000_DEV_ID_PCH_NVL_I219_V29:
        return pch_generation::ptp;

    default:
        return pch_generation::none;
    }
}

// ════════════════════════════════════════════════════════════════
// SW/FW 信号量（EXTCNF_CTRL.SWFLAG）
// ════════════════════════════════════════════════════════════════

bool controller::pch_acquire_swflag()
{
    // Linux e1000_acquire_swflag_ich8lan：先等别的 owner 放手（100ms），
    // 再自己抢（1000ms）。全局复位会清掉硬件 SWFLAG，所以 reset_hw 里
    // 拿到之后不需要显式释放。
    uint32_t timeout = D::PHY_CFG_TIMEOUT;
    while (timeout != 0) {
        if ((rd32(R::EXTCNF_CTRL) & D::EXTCNF_CTRL_SWFLAG) == 0) break;
        host_->delay_us(1'000);
        --timeout;
    }
    if (timeout == 0) {
        host_->log(log_level::error,
                   "pch: swflag busy (EXTCNF_CTRL=0x%08x), cannot acquire",
                   static_cast<unsigned>(rd32(R::EXTCNF_CTRL)));
        return false;
    }

    timeout = D::SW_FLAG_TIMEOUT;
    uint32_t extcnf = rd32(R::EXTCNF_CTRL);
    extcnf |= D::EXTCNF_CTRL_SWFLAG;
    wr32(R::EXTCNF_CTRL, extcnf);

    while (timeout != 0) {
        if ((rd32(R::EXTCNF_CTRL) & D::EXTCNF_CTRL_SWFLAG) != 0) {
            swflag_held_ = true;
            return true;
        }
        host_->delay_us(1'000);
        --timeout;
    }

    extcnf = rd32(R::EXTCNF_CTRL);
    extcnf &= ~D::EXTCNF_CTRL_SWFLAG;
    wr32(R::EXTCNF_CTRL, extcnf);
    host_->log(log_level::error,
               "pch: swflag acquire timeout (FWSM=0x%08x EXTCNF_CTRL=0x%08x)",
               static_cast<unsigned>(rd32(R::FWSM)),
               static_cast<unsigned>(rd32(R::EXTCNF_CTRL)));
    return false;
}

void controller::pch_release_swflag()
{
    const uint32_t extcnf = rd32(R::EXTCNF_CTRL);
    if ((extcnf & D::EXTCNF_CTRL_SWFLAG) != 0) {
        wr32(R::EXTCNF_CTRL, extcnf & ~D::EXTCNF_CTRL_SWFLAG);
    } else {
        host_->log(log_level::debug,
                   "pch: swflag already released (EXTCNF_CTRL=0x%08x)",
                   static_cast<unsigned>(extcnf));
    }
    swflag_held_ = false;
}

// ════════════════════════════════════════════════════════════════
// PHY 访问：MDIC + HV 分页
// ════════════════════════════════════════════════════════════════

bool controller::phy_mdic_read(uint32_t addr, uint32_t reg, uint16_t* out)
{
    if (out == nullptr || reg > D::MAX_PHY_REG_ADDRESS || addr > 31u) {
        return false;
    }

    // phy->retry_enabled / retry_count：MTP 在 init_phy_params_pchlan 里
    // 设 retry_count=2，SDK 只在“切换 PHY 接口”等已知误报路径临时关闭。
    const uint32_t retry_max = phy_retry_enabled_ ? phy_retry_count_ : 0u;

    for (uint32_t attempt = 0; attempt <= retry_max; ++attempt) {
        uint32_t mdic = ((reg & D::MAX_PHY_REG_ADDRESS) << D::MDIC_REG_SHIFT) |
                        ((addr & 0x1Fu) << D::MDIC_PHY_SHIFT) |
                        D::MDIC_OP_READ;
        wr32(R::MDIC, mdic);

        bool ready = false;
        for (uint32_t i = 0; i < (D::GEN_POLL_TIMEOUT * 3u); ++i) {
            host_->delay_us(50);
            mdic = rd32(R::MDIC);
            if ((mdic & D::MDIC_READY) != 0) { ready = true; break; }
        }

        const uint32_t got_reg =
            (mdic & D::MDIC_REG_MASK) >> D::MDIC_REG_SHIFT;
        if (ready && (mdic & D::MDIC_ERROR) == 0 && got_reg == reg) {
            *out = static_cast<uint16_t>(mdic);
            return true;
        }
        if (attempt != retry_max) host_->delay_us(10'000);
    }

    host_->log(log_level::error,
               "pch: phy mdic read failed addr=%u reg=0x%02x",
               static_cast<unsigned>(addr), static_cast<unsigned>(reg));
    return false;
}

bool controller::phy_mdic_write(uint32_t addr, uint32_t reg, uint16_t value)
{
    if (reg > D::MAX_PHY_REG_ADDRESS || addr > 31u) return false;

    const uint32_t retry_max = phy_retry_enabled_ ? phy_retry_count_ : 0u;

    for (uint32_t attempt = 0; attempt <= retry_max; ++attempt) {
        uint32_t mdic = static_cast<uint32_t>(value) |
                        ((reg & D::MAX_PHY_REG_ADDRESS) << D::MDIC_REG_SHIFT) |
                        ((addr & 0x1Fu) << D::MDIC_PHY_SHIFT) |
                        D::MDIC_OP_WRITE;
        wr32(R::MDIC, mdic);

        bool ready = false;
        for (uint32_t i = 0; i < (D::GEN_POLL_TIMEOUT * 3u); ++i) {
            host_->delay_us(50);
            mdic = rd32(R::MDIC);
            if ((mdic & D::MDIC_READY) != 0) { ready = true; break; }
        }

        const uint32_t got_reg =
            (mdic & D::MDIC_REG_MASK) >> D::MDIC_REG_SHIFT;
        if (ready && (mdic & D::MDIC_ERROR) == 0 && got_reg == reg) {
            return true;
        }
        if (attempt != retry_max) host_->delay_us(10'000);
    }

    host_->log(log_level::error,
               "pch: phy mdic write failed addr=%u reg=0x%02x val=0x%04x",
               static_cast<unsigned>(addr), static_cast<unsigned>(reg),
               static_cast<unsigned>(value));
    return false;
}

bool controller::phy_set_page(uint32_t page_shifted)
{
    // e1000_set_page_igp：写 MII reg 31，PHY 地址固定 1。
    return phy_mdic_write(1, D::IGP01E1000_PHY_PAGE_SELECT,
                          static_cast<uint16_t>(page_shifted));
}

bool controller::phy_hv_read(uint32_t offset, uint16_t* out)
{
    uint32_t page = D::BM_PHY_REG_PAGE(offset);
    const uint32_t reg = D::BM_PHY_REG_NUM(offset);
    const uint32_t addr = (page >= D::HV_INTC_FC_PAGE_START) ? 1u : 2u;

    if (page == D::BM_WUC_PAGE) {
        // page 800 需要 BM_WUC_ADDRESS/DATA 两段 opcode + 使能序列；
        // 本跳没有任何调用点需要它，明确拒绝而不是假装读到 0。
        host_->log(log_level::error,
                   "pch: phy page 800 (wakeup) access is not implemented");
        return false;
    }
    if (page > 0 && page < D::HV_INTC_FC_PAGE_START) {
        host_->log(log_level::error,
                   "pch: phy debug page %u access is not implemented",
                   static_cast<unsigned>(page));
        return false;
    }

    if (page == D::HV_INTC_FC_PAGE_START) page = 0;
    if (reg > D::MAX_PHY_MULTI_PAGE_REG) {
        if (!phy_set_page(page << D::PHY_PAGE_SHIFT)) return false;
    }

    phy_addr_ = addr;
    return phy_mdic_read(addr, reg & D::MAX_PHY_REG_ADDRESS, out);
}

bool controller::phy_hv_write(uint32_t offset, uint16_t value)
{
    uint32_t page = D::BM_PHY_REG_PAGE(offset);
    const uint32_t reg = D::BM_PHY_REG_NUM(offset);
    const uint32_t addr = (page >= D::HV_INTC_FC_PAGE_START) ? 1u : 2u;

    if (page == D::BM_WUC_PAGE) {
        host_->log(log_level::error,
                   "pch: phy page 800 (wakeup) access is not implemented");
        return false;
    }
    if (page > 0 && page < D::HV_INTC_FC_PAGE_START) {
        host_->log(log_level::error,
                   "pch: phy debug page %u access is not implemented",
                   static_cast<unsigned>(page));
        return false;
    }

    if (page == D::HV_INTC_FC_PAGE_START) page = 0;
    if (reg > D::MAX_PHY_MULTI_PAGE_REG) {
        if (!phy_set_page(page << D::PHY_PAGE_SHIFT)) return false;
    }

    phy_addr_ = addr;
    return phy_mdic_write(addr, reg & D::MAX_PHY_REG_ADDRESS, value);
}

D::phy_kind controller::phy_kind_from_id(uint32_t id) const
{
    switch (id) {
    case D::M88E1000_I_PHY_ID:
    case D::M88E1000_E_PHY_ID:
    case D::M88E1111_I_PHY_ID:
    case D::M88E1011_I_PHY_ID:
        return D::phy_kind::m88;
    case D::IGP01E1000_I_PHY_ID:
        return D::phy_kind::igp_2;
    case D::IGP03E1000_E_PHY_ID:
        return D::phy_kind::igp_3;
    case D::IFE_E_PHY_ID:
    case D::IFE_PLUS_E_PHY_ID:
    case D::IFE_C_E_PHY_ID:
        return D::phy_kind::ife;
    case D::BME1000_E_PHY_ID:
    case D::BME1000_E_PHY_ID_R2:
        return D::phy_kind::bm;
    case D::I82578_E_PHY_ID:
        return D::phy_kind::p_82578;
    case D::I82577_E_PHY_ID:
        return D::phy_kind::p_82577;
    case D::I82579_E_PHY_ID:
        return D::phy_kind::p_82579;
    case D::I217_E_PHY_ID:
        return D::phy_kind::i217;
    default:
        return D::phy_kind::unknown;
    }
}

bool controller::pch_get_phy_id()
{
    // e1000e_get_phy_id：id 为 0 或 PHY_REVISION_MASK（0xFFFFFFF0）时重试一次。
    // PHY 访问必须持 EXTCNF_CTRL.SWFLAG（与 e1e_rphy 的 acquire 对应）。
    if (!pch_acquire_swflag()) return false;

    bool io_ok = true;
    for (uint32_t retry = 0; retry < 2; ++retry) {
        uint16_t id1 = 0;
        if (!phy_hv_read(D::MII_PHYSID1, &id1)) { io_ok = false; break; }

        phy_id_ = static_cast<uint32_t>(id1) << 16;
        host_->delay_us(30);

        uint16_t id2 = 0;
        if (!phy_hv_read(D::MII_PHYSID2, &id2)) { io_ok = false; break; }

        phy_id_ |= (static_cast<uint32_t>(id2) & D::PHY_REVISION_MASK);
        phy_revision_ = static_cast<uint32_t>(id2) & ~D::PHY_REVISION_MASK;

        if (phy_id_ != 0 && phy_id_ != D::PHY_REVISION_MASK) break;
    }

    pch_release_swflag();
    // 读不到（id 仍为 0）不算 I/O 失败：Linux 也把判定留给
    // get_phy_type_from_id，probe 后面才决定是否接受。
    return io_ok;
}

// ════════════════════════════════════════════════════════════════
// 复位前置：PCIe master + reset block
// ════════════════════════════════════════════════════════════════

bool controller::pch_disable_pcie_master()
{
    const uint32_t ctrl = rd32(R::CTRL);
    wr32(R::CTRL, ctrl | D::CTRL_GIO_MASTER_DISABLE);

    for (uint32_t timeout = 0; timeout < D::MASTER_DISABLE_TIMEOUT; ++timeout) {
        if ((rd32(R::STATUS) & D::STATUS_GIO_MASTER_ENABLE) == 0) return true;
        host_->delay_us(100);
    }

    host_->log(log_level::warn,
               "pch: PCIe master still enabled (STATUS=0x%08x)",
               static_cast<unsigned>(rd32(R::STATUS)));
    return false;
}

bool controller::pch_reset_blocked()
{
    // e1000_check_reset_block_ich8lan：FWSM.RSPCIPHY 在 30×10ms 内不出现
    // 就视为 firmware（ME）拒绝 PHY 复位。
    uint32_t i = 0;
    while ((rd32(R::FWSM) & D::ICH_FWSM_RSPCIPHY) == 0) {
        if (++i >= D::CHECK_RESET_BLOCK_COUNT) return true;
        host_->delay_us(10'000);
    }
    return false;
}

// ════════════════════════════════════════════════════════════════
// PHY 上电 / 掉电
// ════════════════════════════════════════════════════════════════

void controller::pch_power_up_phy()
{
    if (!pch_acquire_swflag()) {
        host_->log(log_level::warn, "pch: power_up_phy cannot acquire swflag");
        return;
    }
    uint16_t bmcr = 0;
    if (!phy_hv_read(D::MII_BMCR, &bmcr)) {
        host_->log(log_level::warn, "pch: power_up_phy read BMCR failed");
        pch_release_swflag();
        return;
    }
    bmcr &= ~D::BMCR_PDOWN;
    (void)phy_hv_write(D::MII_BMCR, bmcr);
    pch_release_swflag();
}

void controller::pch_power_down_phy()
{
    // e1000_power_down_phy_copper_ich8lan：管理接口被 ME 使用时不允许掉电。
    if (pch_check_mng_mode() || pch_reset_blocked()) {
        host_->log(log_level::info,
                   "pch: PHY power-down skipped (mng_mode=%u reset_blocked=1)",
                   static_cast<unsigned>(pch_check_mng_mode() ? 1u : 0u));
        return;
    }

    if (!pch_acquire_swflag()) {
        host_->log(log_level::warn, "pch: power_down_phy cannot acquire swflag");
        return;
    }
    uint16_t bmcr = 0;
    if (!phy_hv_read(D::MII_BMCR, &bmcr)) {
        host_->log(log_level::warn, "pch: power_down_phy read BMCR failed");
        pch_release_swflag();
        return;
    }
    bmcr |= D::BMCR_PDOWN;
    (void)phy_hv_write(D::MII_BMCR, bmcr);
    pch_release_swflag();
    host_->delay_us(1'500);
}

bool controller::pch_check_mng_mode() const
{
    const uint32_t fwsm = rd32(R::FWSM);
    return ((fwsm & D::ICH_FWSM_FW_VALID) != 0) &&
           ((fwsm & (D::ICH_MNG_IAMT_MODE << D::FWSM_MODE_SHIFT)) != 0);
}

void controller::pch_get_hw_control()
{
    const uint32_t ctrl_ext = rd32(R::CTRL_EXT);
    wr32(R::CTRL_EXT, ctrl_ext | D::CTRL_EXT_DRV_LOAD);
    drv_load_set_ = true;
}

void controller::pch_release_hw_control()
{
    if (!drv_load_set_) return;
    const uint32_t ctrl_ext = rd32(R::CTRL_EXT);
    wr32(R::CTRL_EXT, ctrl_ext & ~D::CTRL_EXT_DRV_LOAD);
    drv_load_set_ = false;
}

// ════════════════════════════════════════════════════════════════
// PHY reset / cfg done / post-reset
// ════════════════════════════════════════════════════════════════

bool controller::pch_lan_init_done()
{
    uint32_t loop = D::ICH8_LAN_INIT_TIMEOUT;
    uint32_t data = 0;
    do {
        data = rd32(R::STATUS) & D::STATUS_LAN_INIT_DONE;
        host_->delay_us(150);
    } while (data == 0 && --loop != 0);

    if (loop == 0) {
        host_->log(log_level::warn,
                   "pch: LAN_INIT_DONE not set after %u polls (STATUS=0x%08x)",
                   static_cast<unsigned>(D::ICH8_LAN_INIT_TIMEOUT),
                   static_cast<unsigned>(rd32(R::STATUS)));
    }

    // Clear the Init Done bit for the next init event.
    data = rd32(R::STATUS);
    data &= ~D::STATUS_LAN_INIT_DONE;
    wr32(R::STATUS, data);
    return true;
}

bool controller::pch_get_cfg_done()
{
    // e1000_get_cfg_done_ich8lan → e1000e_get_cfg_done_generic (10ms)。
    host_->delay_us(10'000);

    // 所有 PCH 都 >= e1000_ich10lan，走 lan_init_done。
    pch_lan_init_done();

    const uint32_t status = rd32(R::STATUS);
    if ((status & D::STATUS_PHYRA) != 0) {
        wr32(R::STATUS, status & ~D::STATUS_PHYRA);
    } else {
        host_->log(log_level::debug,
                   "pch: STATUS.PHYRA not set after PHY reset (STATUS=0x%08x)",
                   static_cast<unsigned>(status));
    }
    return true;
}

bool controller::pch_phy_hw_reset_generic()
{
    // e1000e_phy_hw_reset_generic：reset block 生效时直接返回成功（不动 PHY）。
    if (pch_reset_blocked()) {
        host_->log(log_level::warn,
                   "pch: PHY reset blocked by firmware, skipping generic reset");
        return true;
    }
    if (!pch_acquire_swflag()) return false;

    const uint32_t ctrl = rd32(R::CTRL);
    wr32(R::CTRL, ctrl | D::CTRL_PHY_RST);
    (void)rd32(R::CTRL);                 // e1e_flush
    host_->delay_us(100);                // phy->reset_delay_us

    wr32(R::CTRL, ctrl);
    (void)rd32(R::CTRL);
    host_->delay_us(200);                // usleep_range(150, 300)

    pch_release_swflag();
    return pch_get_cfg_done();
}

bool controller::pch_oem_bits_config(bool d0_state)
{
    if (pch_gen_ < pch_generation::pchlan) return true;

    if (!pch_acquire_swflag()) return false;
    bool ok = true;

    if (pch_gen_ == pch_generation::pchlan) {
        if ((rd32(R::EXTCNF_CTRL) & D::EXTCNF_CTRL_OEM_WRITE_ENABLE) != 0) {
            goto release;
        }
    }

    // 与 Linux 相同：NVM 没把 SW_CONFIG 交给软件时，OEM bits 不由驱动改。
    if ((rd32(R::FEXTNVM) & D::FEXTNVM_SW_CONFIG_ICH8M) == 0) {
        host_->log(log_level::debug,
                   "pch: FEXTNVM.SW_CONFIG_ICH8M=0, skip OEM bits config");
        goto release;
    }

    {
        const uint32_t mac_reg = rd32(R::PHY_CTRL);
        uint16_t oem_reg = 0;
        if (!phy_hv_read(D::HV_OEM_BITS, &oem_reg)) { ok = false; goto release; }

        oem_reg &= ~(D::HV_OEM_BITS_GBE_DIS | D::HV_OEM_BITS_LPLU);

        if (d0_state) {
            if ((mac_reg & D::PHY_CTRL_GBE_DISABLE) != 0)
                oem_reg |= D::HV_OEM_BITS_GBE_DIS;
            if ((mac_reg & D::PHY_CTRL_D0A_LPLU) != 0)
                oem_reg |= D::HV_OEM_BITS_LPLU;
        } else {
            if ((mac_reg & (D::PHY_CTRL_GBE_DISABLE |
                            D::PHY_CTRL_NOND0A_GBE_DISABLE)) != 0)
                oem_reg |= D::HV_OEM_BITS_GBE_DIS;
            if ((mac_reg & (D::PHY_CTRL_D0A_LPLU |
                            D::PHY_CTRL_NOND0A_LPLU)) != 0)
                oem_reg |= D::HV_OEM_BITS_LPLU;
        }

        if ((d0_state || pch_gen_ != pch_generation::pchlan) &&
            !pch_reset_blocked()) {
            oem_reg |= D::HV_OEM_BITS_RESTART_AN;
        }

        ok = phy_hv_write(D::HV_OEM_BITS, oem_reg);
    }

release:
    pch_release_swflag();
    return ok;
}

bool controller::pch_post_phy_reset()
{
    if (pch_reset_blocked()) return true;

    host_->delay_us(10'000);

    // pchlan/pch2lan 的 PHY workaround 不适用于 LPT+；这里只做 >=pchlan 的
    // 公共项：清 PHY 的 host wakeup 位（PHY 访问需持 SWFLAG）。
    if (pch_gen_ >= pch_generation::pchlan) {
        if (pch_acquire_swflag()) {
            uint16_t reg = 0;
            if (phy_hv_read(D::BM_PORT_GEN_CFG, &reg)) {
                reg &= ~D::BM_WUC_HOST_WU_BIT;
                (void)phy_hv_write(D::BM_PORT_GEN_CFG, reg);
            }
            pch_release_swflag();
        }
    }

    // e1000_sw_lcd_config_ich8lan 需要读 NVM 的 extended configuration region
    // 来配 LCD/LED；本跳没有 NVM 子系统，且它不影响数据面。显式留痕，避免
    // 后人以为“照抄 Linux 但漏了”。
    host_->log(log_level::info,
               "pch: sw_lcd_config skipped (NVM extended config out of scope; "
               "LED/LCD only)");

    return pch_oem_bits_config(true);
}

// ════════════════════════════════════════════════════════════════
// ULP / K1 / LANPHYPC
// ════════════════════════════════════════════════════════════════

bool controller::pch_toggle_lanphypc()
{
    // 先告诉硬件 PHY 配置计数窗口是 50ms。
    uint32_t mac_reg = rd32(R::FEXTNVM3);
    mac_reg &= ~D::FEXTNVM3_PHY_CFG_COUNTER_MASK;
    mac_reg |= D::FEXTNVM3_PHY_CFG_COUNTER_50MSEC;
    wr32(R::FEXTNVM3, mac_reg);

    mac_reg = rd32(R::CTRL);
    mac_reg |= D::CTRL_LANPHYPC_OVERRIDE;
    mac_reg &= ~D::CTRL_LANPHYPC_VALUE;
    wr32(R::CTRL, mac_reg);
    (void)rd32(R::CTRL);
    host_->delay_us(15);

    mac_reg &= ~D::CTRL_LANPHYPC_OVERRIDE;
    wr32(R::CTRL, mac_reg);
    (void)rd32(R::CTRL);

    if (pch_gen_ < pch_generation::lpt) {
        host_->delay_us(50'000);
        return true;
    }

    int count = static_cast<int>(D::PHY_WUC_TOGGLE_POLL_COUNT);
    do {
        host_->delay_us(5'000);
    } while (((rd32(R::CTRL_EXT) & D::CTRL_EXT_LPCD) == 0) && (count-- > 0));

    host_->delay_us(30'000);
    return true;
}

bool controller::pch_reconfigure_k1()
{
    // e1000_reconfigure_k1_params：调用方必须已持有 PHY 信号量。
    if (pch_gen_ < pch_generation::mtp) {
        // 老世代只在 FLAG2_DISABLE_K1（DMI 黑名单）时关 K1；本驱动没有 DMI 表。
        return true;
    }

    uint32_t fextnvm12 = rd32(R::FEXTNVM12);
    fextnvm12 &= ~D::FEXTNVM12_PHYPD_CTRL_MASK;
    fextnvm12 |= D::FEXTNVM12_PHYPD_CTRL_P1;
    wr32(R::FEXTNVM12, fextnvm12);

    host_->delay_us(1'000);

    uint16_t phy_timeout = 0;
    if (!phy_hv_read(D::I217_PHY_TIMEOUTS_REG, &phy_timeout)) return false;

    phy_timeout &= ~D::I217_PHY_TIMEOUTS_K1_EXIT_TO_MASK;
    phy_timeout |= 0x0F00;

    return phy_hv_write(D::I217_PHY_TIMEOUTS_REG, phy_timeout);
}

bool controller::pch_disable_ulp(bool force)
{
    // e1000_disable_ulp_lpt_lp 的适用条件
    if (pch_gen_ < pch_generation::lpt) return true;
    if (device_id_ == dev_id::E1000_DEV_ID_PCH_LPT_I217_LM ||
        device_id_ == dev_id::E1000_DEV_ID_PCH_LPT_I217_V ||
        device_id_ == dev_id::E1000_DEV_ID_PCH_I218_LM2 ||
        device_id_ == dev_id::E1000_DEV_ID_PCH_I218_V2) {
        return true;
    }

    if ((rd32(R::FWSM) & D::ICH_FWSM_FW_VALID) != 0) {
        // ME 接管 ULP：通过 H2ME 请求 ME 取消配置，轮询 FWSM.ULP_CFG_DONE。
        if (force) {
            uint32_t h2me = rd32(R::H2ME);
            h2me &= ~D::H2ME_ULP;
            h2me |= D::H2ME_ENFORCE_SETTINGS;
            wr32(R::H2ME, h2me);
        }

        uint32_t i = 0;
        while ((rd32(R::FWSM) & D::FWSM_ULP_CFG_DONE) != 0) {
            if (i++ == 250) {
                host_->log(log_level::error,
                           "pch: ME did not clear ULP_CFG_DONE in 2.5s");
                return false;
            }
            host_->delay_us(10'000);
        }

        uint32_t h2me = rd32(R::H2ME);
        if (force) h2me &= ~D::H2ME_ENFORCE_SETTINGS;
        else       h2me &= ~D::H2ME_ULP;
        wr32(R::H2ME, h2me);
        return true;
    }

    // 非 ME 路径：软件自己把 PHY 从 ULP/SMBus 状态拉回。
    if (!pch_acquire_swflag()) return false;

    if (force) pch_toggle_lanphypc();

    // 切 PHY 接口一定伴随 MDI error，临时关掉重试。
    const bool retry_saved = phy_retry_enabled_;
    phy_retry_enabled_ = false;

    uint16_t phy_reg = 0;
    bool ok = phy_hv_read(D::CV_SMB_CTRL, &phy_reg);
    if (!ok) {
        // MAC 可能仍在 PCIe 模式：临时强制 SMBus 再试。
        uint32_t mac_reg = rd32(R::CTRL_EXT);
        mac_reg |= D::CTRL_EXT_FORCE_SMBUS;
        wr32(R::CTRL_EXT, mac_reg);
        host_->delay_us(50'000);
        ok = phy_hv_read(D::CV_SMB_CTRL, &phy_reg);
    }

    if (ok) {
        phy_reg &= ~D::CV_SMB_CTRL_FORCE_SMBUS;
        ok = phy_hv_write(D::CV_SMB_CTRL, phy_reg);
    }

    phy_retry_enabled_ = retry_saved;

    {
        uint32_t mac_reg = rd32(R::CTRL_EXT);
        mac_reg &= ~D::CTRL_EXT_FORCE_SMBUS;
        wr32(R::CTRL_EXT, mac_reg);
    }

    if (ok) {
        uint16_t pm = 0;
        ok = phy_hv_read(D::HV_PM_CTRL, &pm);
        if (ok) {
            pm |= D::HV_PM_CTRL_K1_ENABLE;
            ok = phy_hv_write(D::HV_PM_CTRL, pm);
        }
    }

    if (ok) {
        uint16_t ulp = 0;
        ok = phy_hv_read(D::I218_ULP_CONFIG1, &ulp);
        if (ok) {
            ulp &= ~(D::I218_ULP_CONFIG1_IND |
                     D::I218_ULP_CONFIG1_STICKY_ULP |
                     D::I218_ULP_CONFIG1_RESET_TO_SMBUS |
                     D::I218_ULP_CONFIG1_WOL_HOST |
                     D::I218_ULP_CONFIG1_INBAND_EXIT |
                     D::I218_ULP_CONFIG1_EN_ULP_LANPHYPC |
                     D::I218_ULP_CONFIG1_DIS_CLR_STICKY_ON_PERST |
                     D::I218_ULP_CONFIG1_DISABLE_SMB_PERST);
            ok = phy_hv_write(D::I218_ULP_CONFIG1, ulp);
            if (ok) {
                ulp |= D::I218_ULP_CONFIG1_START;
                ok = phy_hv_write(D::I218_ULP_CONFIG1, ulp);
            }
        }
    }

    {
        uint32_t fextnvm7 = rd32(R::FEXTNVM7);
        fextnvm7 &= ~D::FEXTNVM7_DISABLE_SMB_PERST;
        wr32(R::FEXTNVM7, fextnvm7);
    }

    pch_release_swflag();

    if (force) {
        (void)pch_phy_hw_reset_generic();
        host_->delay_us(50'000);
    }

    if (!ok) host_->log(log_level::warn, "pch: ULP disable flow incomplete");
    return ok;
}

// ════════════════════════════════════════════════════════════════
// init_phy_workarounds_pchlan
// ════════════════════════════════════════════════════════════════

bool controller::pch_phy_is_accessible(uint32_t* id)
{
    uint16_t phy_reg = 0;
    uint32_t phy_id = 0;

    for (uint32_t retry = 0; retry < 2; ++retry) {
        if (!phy_hv_read(D::MII_PHYSID1, &phy_reg) || phy_reg == 0xFFFF) {
            continue;
        }
        phy_id = static_cast<uint32_t>(phy_reg) << 16;

        if (!phy_hv_read(D::MII_PHYSID2, &phy_reg) || phy_reg == 0xFFFF) {
            phy_id = 0;
            continue;
        }
        phy_id |= (static_cast<uint32_t>(phy_reg) & D::PHY_REVISION_MASK);
        break;
    }

    if (phy_id_ != 0) {
        if (phy_id_ != phy_id) return false;
    } else if (phy_id != 0) {
        phy_id_ = phy_id;
        phy_revision_ = static_cast<uint32_t>(phy_reg) & ~D::PHY_REVISION_MASK;
    } else {
        return false;
    }

    if (pch_gen_ >= pch_generation::lpt) {
        // 只有在 ME 不活跃时才可以解除 MAC/PHY 的 SMBus 强制。
        if ((rd32(R::FWSM) & D::ICH_FWSM_FW_VALID) == 0) {
            const bool retry_saved = phy_retry_enabled_;
            phy_retry_enabled_ = false;

            uint16_t smb = 0;
            if (phy_hv_read(D::CV_SMB_CTRL, &smb)) {
                smb &= ~D::CV_SMB_CTRL_FORCE_SMBUS;
                (void)phy_hv_write(D::CV_SMB_CTRL, smb);
            }

            phy_retry_enabled_ = retry_saved;

            uint32_t mac_reg = rd32(R::CTRL_EXT);
            mac_reg &= ~D::CTRL_EXT_FORCE_SMBUS;
            wr32(R::CTRL_EXT, mac_reg);
        }
    }

    if (id != nullptr) *id = phy_id_;
    return true;
}

bool controller::pch_init_phy_workarounds()
{
    // Linux 在 init_phy_params_pchlan 里先把 ULP 状态标 unknown 再强制关闭。
    if (!pch_disable_ulp(true)) {
        host_->log(log_level::warn,
                   "pch: failed to disable ULP (continue like Linux)");
    }

    if (!pch_acquire_swflag()) return false;

    phy_retry_enabled_ = false;

    // mtp/lnp/ptp/nvp 在摸 PHY 之前要先改 K1 参数。
    if (pch_gen_ >= pch_generation::mtp) {
        if (!pch_reconfigure_k1()) {
            host_->log(log_level::warn, "pch: failed to reconfigure K1 parameters");
        }
    }

    bool accessible = false;
    if (pch_gen_ >= pch_generation::pch2lan) {
        if (pch_phy_is_accessible(nullptr)) accessible = true;
    }

    if (!accessible && pch_gen_ >= pch_generation::lpt) {
        // 先排队等待 MAC 之前的 PHY 重试结束，再强制 SMBus 试探。
        uint32_t mac_reg = rd32(R::CTRL_EXT);
        mac_reg |= D::CTRL_EXT_FORCE_SMBUS;
        wr32(R::CTRL_EXT, mac_reg);
        host_->delay_us(50'000);
        if (pch_phy_is_accessible(nullptr)) accessible = true;
    }

    if (!accessible) {
        if (pch_reset_blocked()) {
            host_->log(log_level::warn,
                       "pch: LANPHYPC toggle blocked by ME/SOL");
        } else {
            pch_toggle_lanphypc();
            if (pch_phy_is_accessible(nullptr)) {
                accessible = true;
            } else if (pch_gen_ >= pch_generation::lpt) {
                // LANPHYPC 会把 PHY 拉出 SMBus，MAC 也要跟着退出。
                uint32_t mac_reg = rd32(R::CTRL_EXT);
                mac_reg &= ~D::CTRL_EXT_FORCE_SMBUS;
                wr32(R::CTRL_EXT, mac_reg);
                if (pch_phy_is_accessible(nullptr)) accessible = true;
            }
        }
    }

    phy_retry_enabled_ = true;
    pch_release_swflag();

    if (!accessible) {
        // 自觉偏差：Linux 在这条路径上返回 -E1000_ERR_PHY，probe 直接失败；
        // 本跳的目的是“把设备救回来”，仍尝试一次 PHY reset。失败会在
        // pch_phy_hw_reset_generic 里显式报错，不伪装成功。
        host_->log(log_level::warn,
                   "pch: PHY not reported accessible; attempting reset anyway");
    }

    if (pch_reset_blocked()) {
        host_->log(log_level::error,
                   "pch: reset blocked by ME (FWSM=0x%08x)",
                   static_cast<unsigned>(rd32(R::FWSM)));
        return true;   // Linux: e_err 后仍返回 0
    }

    if (!pch_phy_hw_reset_generic()) return false;

    if (pch_reset_blocked()) {
        host_->log(log_level::error,
                   "pch: ME blocked PHY access after reset");
        return true;
    }

    if (pch_gen_ >= pch_generation::mtp) {
        if (pch_acquire_swflag()) {
            if (!pch_reconfigure_k1()) {
                host_->log(log_level::warn,
                           "pch: K1 reconfigure after PHY reset failed");
            }
            pch_release_swflag();
        }
    }

    return true;
}

// ════════════════════════════════════════════════════════════════
// MAC reset / init_hw
// ════════════════════════════════════════════════════════════════

bool controller::pch_initialize_hw_bits()
{
    // e1000_initialize_hw_bits_ich8lan
    uint32_t reg = rd32(R::CTRL_EXT);
    reg |= D::CTRL_EXT_BIT22;
    if (pch_gen_ >= pch_generation::pchlan) reg |= D::CTRL_EXT_PHYPDEN;
    wr32(R::CTRL_EXT, reg);

    reg = rd32(R::TXDCTL(0));
    reg |= D::TXDCTL_BIT22;
    wr32(R::TXDCTL(0), reg);

    reg = rd32(R::TXDCTL(1));
    reg |= D::TXDCTL_BIT22;
    wr32(R::TXDCTL(1), reg);

    reg = rd32(R::TARC(0));
    reg |= D::BIT(23) | D::BIT(24) | D::BIT(26) | D::BIT(27);
    wr32(R::TARC(0), reg);

    reg = rd32(R::TARC(1));
    if ((rd32(R::TCTL) & D::TCTL_MULR) != 0) reg &= ~D::BIT(28);
    else                                           reg |= D::BIT(28);
    reg |= D::BIT(24) | D::BIT(26) | D::BIT(30);
    wr32(R::TARC(1), reg);

    // NFS v2 UDP 描述符损坏的 workaround：关掉 NFS 过滤。
    reg = rd32(R::RFCTL);
    reg |= (D::RFCTL_NFSW_DIS | D::RFCTL_NFSR_DIS);
    wr32(R::RFCTL, reg);

    if (pch_gen_ >= pch_generation::lpt) {
        reg = rd32(R::PBECCSTS);
        reg |= D::PBECCSTS_ECC_ENABLE;
        wr32(R::PBECCSTS, reg);

        reg = rd32(R::CTRL);
        reg |= D::CTRL_MEHE;
        wr32(R::CTRL, reg);
    }
    return true;
}

bool controller::pch_reset_hw()
{
    // e1000_reset_hw_ich8lan
    host_->log(log_level::info,
               "pch: reset_hw begin (gen=%u FWSM=0x%08x STATUS=0x%08x CTRL=0x%08x)",
               static_cast<unsigned>(pch_gen_),
               static_cast<unsigned>(rd32(R::FWSM)),
               static_cast<unsigned>(rd32(R::STATUS)),
               static_cast<unsigned>(rd32(R::CTRL)));

    (void)pch_disable_pcie_master();

    wr32(R::IMC, 0xFFFFFFFFu);
    wr32(R::RCTL, 0);
    wr32(R::TCTL, D::TCTL_PSP);
    (void)rd32(R::CTRL);                 // e1e_flush
    host_->delay_us(10'000);

    uint32_t ctrl = rd32(R::CTRL);
    bool do_phy_reset = false;
    if (!pch_reset_blocked()) {
        // 全局复位时同时复位 MAC/PHY，保证两者之间的接口也复位。
        ctrl |= D::CTRL_PHY_RST;
        do_phy_reset = true;
    }

    const bool got_swflag = pch_acquire_swflag();
    wr32(R::CTRL, ctrl | D::CTRL_RST);
    host_->delay_us(20'000);             // msleep(20)

    // CTRL.RST 会清掉硬件 SWFLAG；不要再写 EXTCNF_CTRL，否则等于
    // “释放一个已经被硬件释放的信号量”。
    if (got_swflag) swflag_held_ = false;

    if (do_phy_reset) {
        if (!pch_get_cfg_done()) return false;
        if (!pch_post_phy_reset()) return false;
    }

    wr32(R::IMC, 0xFFFFFFFFu);
    (void)rd32(R::ICR);

    uint32_t reg = rd32(R::KABGTXD);
    reg |= D::KABGTXD_BGSQLBIAS;
    wr32(R::KABGTXD, reg);

    // Hardware reset value of DPG_EN is 1; clear it on PTP+ parts to avoid
    // autonomous power gating. MTP 在枚举里早于 ptp，故本机不触发。
    if (pch_gen_ >= pch_generation::ptp) {
        reg = rd32(R::CTRL_EXT);
        reg &= ~D::CTRL_EXT_DPG_EN;
        wr32(R::CTRL_EXT, reg);
    }

    host_->log(log_level::info,
               "pch: reset_hw done (do_phy_reset=%u FWSM=0x%08x STATUS=0x%08x)",
               static_cast<unsigned>(do_phy_reset ? 1u : 0u),
               static_cast<unsigned>(rd32(R::FWSM)),
               static_cast<unsigned>(rd32(R::STATUS)));
    return true;
}

bool controller::pch_read_mac()
{
    // Linux 在 reset 之后从 RAR0 读 MAC（硬件已从 NVM 装入）。
    uint32_t ral = 0;
    uint32_t rah = 0;
    for (uint32_t i = 0; i < 100; ++i) {
        ral = rd32(R::RAL(0));
        rah = rd32(R::RAH(0));
        if ((rah & D::RAH_AV) != 0) break;
        host_->delay_us(1'000);
    }

    if ((rah & D::RAH_AV) == 0) {
        host_->log(log_level::error,
                   "pch: RAR0.AV=0 after reset (RAL=0x%08x RAH=0x%08x)",
                   static_cast<unsigned>(ral), static_cast<unsigned>(rah));
        return false;
    }

    uint8_t mac[6];
    mac[0] = static_cast<uint8_t>(ral);
    mac[1] = static_cast<uint8_t>(ral >> 8);
    mac[2] = static_cast<uint8_t>(ral >> 16);
    mac[3] = static_cast<uint8_t>(ral >> 24);
    mac[4] = static_cast<uint8_t>(rah);
    mac[5] = static_cast<uint8_t>(rah >> 8);

    if (!mac_is_valid_unicast(mac)) {
        host_->log(log_level::error, "pch: RAR0 MAC is not a valid unicast");
        return false;
    }

    for (uint32_t i = 0; i < 6; ++i) mac_[i] = mac[i];
    host_->log(log_level::info,
               "pch: MAC %02x:%02x:%02x:%02x:%02x:%02x (RAR0.AV=1 after reset)",
               mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return true;
}

bool controller::pch_init_hw()
{
    // e1000_init_hw_ich8lan
    pch_initialize_hw_bits();

    if (!pch_acquire_swflag()) return false;
    const bool k1_ok = pch_reconfigure_k1();
    pch_release_swflag();
    if (!k1_ok) {
        host_->log(log_level::error,
                   "pch: init_hw failed at reconfigure_k1_params");
        return false;
    }

    // id_led_init 依赖 NVM/LED 配置，本跳不实现（只影响 Identify LED）。
    host_->log(log_level::debug, "pch: id_led_init skipped (NVM/LED out of scope)");

    // 把 RAR0 写回一遍（Linux e1000e_init_rx_addrs），并把其余 SHRA 清零。
    {
        const uint32_t ral = static_cast<uint32_t>(mac_[0]) |
                             (static_cast<uint32_t>(mac_[1]) << 8) |
                             (static_cast<uint32_t>(mac_[2]) << 16) |
                             (static_cast<uint32_t>(mac_[3]) << 24);
        const uint32_t rah = static_cast<uint32_t>(mac_[4]) |
                             (static_cast<uint32_t>(mac_[5]) << 8) |
                             D::RAH_AV;
        wr32(R::RAL(0), ral);
        (void)rd32(R::RAL(0));
        wr32(R::RAH(0), rah);
        (void)rd32(R::RAH(0));

        // e1000_rar_set_pch_lpt(index>0)：ME 可以锁住部分 SHRA，写之前
        // 必须看 FWSM.WLOCK_MAC。
        const uint32_t wlock_mac =
            (rd32(R::FWSM) & D::FWSM_WLOCK_MAC_MASK) >> D::FWSM_WLOCK_MAC_SHIFT;
        for (uint32_t index = 1; index < D::PCH_LPT_RAR_ENTRIES; ++index) {
            if (wlock_mac == 1) break;                      // 只有 RAR0 可用
            if (wlock_mac != 0 && index > wlock_mac) break; // 更后面的也被锁
            if (!pch_acquire_swflag()) break;
            wr32(R::SHRAL_PCH_LPT(index - 1), 0);
            (void)rd32(R::SHRAL_PCH_LPT(index - 1));
            wr32(R::SHRAH_PCH_LPT(index - 1), 0);
            (void)rd32(R::SHRAH_PCH_LPT(index - 1));
            pch_release_swflag();
        }
    }

    // Zero out the multicast HASH table.
    for (uint32_t i = 0; i < D::PCH_MTA_REG_COUNT; ++i) {
        wr32(R::MTA + i * 4u, 0);
    }

    // setup_link
    if (!pch_setup_link()) {
        host_->log(log_level::error, "pch: init_hw failed at setup_link");
        return false;
    }

    // TX descriptor write-back policy（两个队列都设，erratum）。
    uint32_t txdctl = rd32(R::TXDCTL(0));
    txdctl = (txdctl & ~D::TXDCTL_WTHRESH) | D::TXDCTL_FULL_TX_DESC_WB;
    txdctl = (txdctl & ~D::TXDCTL_PTHRESH) | D::TXDCTL_MAX_TX_DESC_PREFETCH;
    wr32(R::TXDCTL(0), txdctl);

    txdctl = rd32(R::TXDCTL(1));
    txdctl = (txdctl & ~D::TXDCTL_WTHRESH) | D::TXDCTL_FULL_TX_DESC_WB;
    txdctl = (txdctl & ~D::TXDCTL_PTHRESH) | D::TXDCTL_MAX_TX_DESC_PREFETCH;
    wr32(R::TXDCTL(1), txdctl);

    // PCIe no-snoop：PCH 不是 ich8lan，Linux 走 ~PCIE_NO_SNOOP_ALL。
    {
        uint32_t gcr = rd32(R::GCR);
        gcr &= ~D::PCIE_NO_SNOOP_ALL;
        gcr |= ~D::PCIE_NO_SNOOP_ALL;
        wr32(R::GCR, gcr);
    }

    // TGP+ 的 packet-loss workaround：不 gate modPHY 的 DMA clock。
    if (pch_gen_ >= pch_generation::tgp) {
        uint32_t fflt = rd32(R::FFLT_DBG);
        fflt |= D::FFLT_DBG_DONT_GATE_WAKE_DMA_CLK;
        wr32(R::FFLT_DBG, fflt);
    }

    {
        uint32_t ctrl_ext = rd32(R::CTRL_EXT);
        ctrl_ext |= D::CTRL_EXT_RO_DIS;
        wr32(R::CTRL_EXT, ctrl_ext);
    }

    pch_clear_hw_cntrs();
    return true;
}

void controller::pch_clear_hw_cntrs()
{
    // e1000e_clear_hw_cntrs_base + e1000_clear_hw_cntrs_ich8lan 的寄存器部分。
    // 统计寄存器都是 R/clr，读一次即清零；PHY 统计（HV_STATS_PAGE）留白。
    static constexpr uint32_t kCntrs[] = {
        R::CRCERRS, R::SYMERRS, R::MPC, R::SCC, R::ECOL, R::MCC,
        R::LATECOL, R::COLC, R::DC, R::SEC, R::RLEC, R::XONRXC,
        R::XONTXC, R::XOFFRXC, R::XOFFTXC, R::FCRUC, R::GPRC,
        R::BPRC, R::MPRC, R::GPTC, R::GORCL, R::GORCH, R::GOTCL,
        R::GOTCH, R::RNBC, R::RUC, R::RFC, R::ROC, R::RJC,
        R::TORL, R::TORH, R::TOTL, R::TOTH, R::TPR, R::TPT,
        R::MPTC, R::BPTC,
        // ich8 额外
        R::ALGNERRC, R::RXERRC, R::TNCRS, R::CEXTERR, R::TSCTC,
        R::TSCTFC, R::MGTPRC, R::MGTPDC, R::MGTPTC, R::IAC,
        R::ICRXOC,
    };
    for (uint32_t off : kCntrs) (void)rd32(off);
}

// ════════════════════════════════════════════════════════════════
// Link / autoneg / flow control
// ════════════════════════════════════════════════════════════════

bool controller::pch_has_link(bool* link, uint32_t iterations,
                              uint32_t interval_us)
{
    *link = false;
    for (uint32_t i = 0; i < iterations; ++i) {
        uint16_t status = 0;
        // BMSR 的 link 位是 sticky，Linux 连读两次。
        if (!phy_hv_read(D::MII_BMSR, &status)) {
            host_->delay_us(interval_us);
        }
        if (!phy_hv_read(D::MII_BMSR, &status)) return false;
        if ((status & D::BMSR_LSTATUS) != 0) {
            *link = true;
            break;
        }
        host_->delay_us(interval_us);
    }
    return true;
}

bool controller::pch_force_mac_fc()
{
    uint32_t ctrl = rd32(R::CTRL);
    switch (fc_current_) {
    case D::fc_mode::none:
        ctrl &= ~(D::CTRL_TFCE | D::CTRL_RFCE);
        break;
    case D::fc_mode::rx_pause:
        ctrl &= ~D::CTRL_TFCE;
        ctrl |= D::CTRL_RFCE;
        break;
    case D::fc_mode::tx_pause:
        ctrl &= ~D::CTRL_RFCE;
        ctrl |= D::CTRL_TFCE;
        break;
    case D::fc_mode::full:
        ctrl |= (D::CTRL_TFCE | D::CTRL_RFCE);
        break;
    default:
        return false;
    }
    wr32(R::CTRL, ctrl);
    return true;
}

bool controller::pch_config_fc_after_link_up()
{
    // e1000e_config_fc_after_link_up（copper + autoneg 分支）
    if (!pch_force_mac_fc()) return false;

    uint16_t bmsr = 0;
    if (!phy_hv_read(D::MII_BMSR, &bmsr)) return false;
    if (!phy_hv_read(D::MII_BMSR, &bmsr)) return false;

    if ((bmsr & D::BMSR_ANEGCOMPLETE) == 0) {
        host_->log(log_level::info,
                   "pch: copper PHY autoneg not complete yet (BMSR=0x%04x)",
                   static_cast<unsigned>(bmsr));
        return true;
    }

    uint16_t adv = 0;
    uint16_t lpa = 0;
    if (!phy_hv_read(D::MII_ADVERTISE, &adv)) return false;
    if (!phy_hv_read(D::MII_LPA, &lpa)) return false;

    if ((adv & D::ADVERTISE_PAUSE_CAP) && (lpa & D::LPA_PAUSE_CAP)) {
        // requested_mode 在 PCH 默认是 full（e1000_setup_link_ich8lan）。
        fc_current_ = D::fc_mode::full;
    } else if (!(adv & D::ADVERTISE_PAUSE_CAP) &&
               (adv & D::ADVERTISE_PAUSE_ASYM) &&
               (lpa & D::LPA_PAUSE_CAP) && (lpa & D::LPA_PAUSE_ASYM)) {
        fc_current_ = D::fc_mode::tx_pause;
    } else if ((adv & D::ADVERTISE_PAUSE_CAP) &&
               (adv & D::ADVERTISE_PAUSE_ASYM) &&
               !(lpa & D::LPA_PAUSE_CAP) && (lpa & D::LPA_PAUSE_ASYM)) {
        fc_current_ = D::fc_mode::rx_pause;
    } else {
        fc_current_ = D::fc_mode::none;
    }

    const uint32_t status = rd32(R::STATUS);
    if ((status & D::STATUS_FD) == 0) fc_current_ = D::fc_mode::none;

    host_->log(log_level::info,
               "pch: flow control current_mode=%u (adv=0x%04x lpa=0x%04x STATUS=0x%08x)",
               static_cast<unsigned>(fc_current_),
               static_cast<unsigned>(adv), static_cast<unsigned>(lpa),
               static_cast<unsigned>(status));
    return pch_force_mac_fc();
}

bool controller::pch_phy_setup_autoneg()
{
    // e1000_phy_setup_autoneg：autoneg_advertised 默认 0x2f（全速全双工）。
    const uint16_t mask = static_cast<uint16_t>(D::AUTONEG_ADVERTISE_SPEED_DEFAULT);

    uint16_t adv = 0;
    uint16_t c1000 = 0;
    if (!phy_hv_read(D::MII_ADVERTISE, &adv)) return false;
    if ((mask & D::ADVERTISE_1000_FULL) != 0) {
        if (!phy_hv_read(D::MII_CTRL1000, &c1000)) return false;
    }

    adv &= ~(D::ADVERTISE_100FULL | D::ADVERTISE_100HALF |
             D::ADVERTISE_10FULL | D::ADVERTISE_10HALF);
    c1000 &= ~(D::ADVERTISE_1000HALF | D::ADVERTISE_1000FULL);

    if ((mask & D::ADVERTISE_10_HALF) != 0) adv |= D::ADVERTISE_10HALF;
    if ((mask & D::ADVERTISE_10_FULL) != 0) adv |= D::ADVERTISE_10FULL;
    if ((mask & D::ADVERTISE_100_HALF) != 0) adv |= D::ADVERTISE_100HALF;
    if ((mask & D::ADVERTISE_100_FULL) != 0) adv |= D::ADVERTISE_100FULL;
    // 1000BASE-T half duplex 不允许广告。
    if ((mask & D::ADVERTISE_1000_FULL) != 0) c1000 |= D::ADVERTISE_1000FULL;

    switch (fc_current_) {
    case D::fc_mode::none:
        adv &= ~(D::ADVERTISE_PAUSE_ASYM | D::ADVERTISE_PAUSE_CAP);
        break;
    case D::fc_mode::rx_pause:
        adv |= (D::ADVERTISE_PAUSE_ASYM | D::ADVERTISE_PAUSE_CAP);
        break;
    case D::fc_mode::tx_pause:
        adv |= D::ADVERTISE_PAUSE_ASYM;
        adv &= ~D::ADVERTISE_PAUSE_CAP;
        break;
    case D::fc_mode::full:
        adv |= (D::ADVERTISE_PAUSE_ASYM | D::ADVERTISE_PAUSE_CAP);
        break;
    default:
        return false;
    }

    if (!phy_hv_write(D::MII_ADVERTISE, adv)) return false;
    if ((mask & D::ADVERTISE_1000_FULL) != 0) {
        if (!phy_hv_write(D::MII_CTRL1000, c1000)) return false;
    }
    return true;
}

bool controller::pch_copper_link_setup_82577()
{
    // e1000_copper_link_setup_82577
    uint16_t cfg = 0;
    if (!phy_hv_read(D::I82577_CFG_REG, &cfg)) return false;
    cfg |= (D::I82577_CFG_ASSERT_CRS_ON_TX |
            static_cast<uint16_t>(D::I82577_CFG_ENABLE_DOWNSHIFT));
    if (!phy_hv_write(D::I82577_CFG_REG, cfg)) return false;

    uint16_t ctrl2 = 0;
    if (!phy_hv_read(D::I82577_PHY_CTRL_2, &ctrl2)) return false;
    ctrl2 &= ~D::I82577_PHY_CTRL2_MDIX_CFG_MASK;
    // phy.mdix = AUTO_ALL_MODES(0) → auto MDI/MDIX。
    ctrl2 |= D::I82577_PHY_CTRL2_AUTO_MDI_MDIX;
    if (!phy_hv_write(D::I82577_PHY_CTRL_2, ctrl2)) return false;

    // e1000_set_master_slave_mode：ms_type = AUTO_ALL 时清 ENABLE_MASTER。
    uint16_t c1000 = 0;
    if (!phy_hv_read(D::MII_CTRL1000, &c1000)) return false;
    c1000 &= ~D::CTL1000_ENABLE_MASTER;
    return phy_hv_write(D::MII_CTRL1000, c1000);
}

bool controller::pch_setup_copper_link_pch_lpt()
{
    // e1000_setup_copper_link_pch_lpt
    uint32_t ctrl = rd32(R::CTRL);
    ctrl |= D::CTRL_SLU;
    ctrl &= ~(D::CTRL_FRCSPD | D::CTRL_FRCDPX);
    wr32(R::CTRL, ctrl);

    if (!pch_copper_link_setup_82577()) return false;

    // e1000e_setup_copper_link（autoneg 分支）
    if (!pch_phy_setup_autoneg()) return false;

    uint16_t bmcr = 0;
    if (!phy_hv_read(D::MII_BMCR, &bmcr)) return false;
    bmcr |= (D::BMCR_ANENABLE | D::BMCR_ANRESTART);
    if (!phy_hv_write(D::MII_BMCR, bmcr)) return false;

    bool link = false;
    if (!pch_has_link(&link, D::COPPER_LINK_UP_LIMIT, 10)) return false;
    link_up_ = link;

    if (!link) {
        host_->log(log_level::warn,
                   "pch: no link after autoneg restart (STATUS=0x%08x)",
                   static_cast<unsigned>(rd32(R::STATUS)));
        return true;
    }

    host_->log(log_level::info,
               "pch: valid link established (STATUS=0x%08x)",
               static_cast<unsigned>(rd32(R::STATUS)));

    // config_collision_dist
    {
        uint32_t tctl = rd32(R::TCTL);
        tctl &= ~D::TCTL_COLD;
        tctl |= D::COLLISION_DISTANCE << D::COLD_SHIFT;
        wr32(R::TCTL, tctl);
        (void)rd32(R::TCTL);
    }

    return pch_config_fc_after_link_up();
}

bool controller::pch_setup_link()
{
    // e1000_setup_link_ich8lan
    if (pch_reset_blocked()) return true;

    // ICH 没有 NVM 流控默认值：requested_mode 为 default 时显式设 full。
    // pchlan 例外（rx_pause）；本函数的 PCH 分支只对 lpt+ 生效。
    fc_current_ = D::fc_mode::full;

    // 这一整段都碰 PHY 寄存器；与 Linux 的 e1e_rphy/e1e_wphy 一样必须
    // 持 EXTCNF_CTRL.SWFLAG（ME 可能同时在访问集成 PHY）。
    if (!pch_acquire_swflag()) return false;

    bool ok = pch_setup_copper_link_pch_lpt();
    if (ok) {
        wr32(R::FCTTV, D::FC_PAUSE_TIME_PCH);
        if (phy_type_ == D::phy_kind::p_82578 ||
            phy_type_ == D::phy_kind::p_82579 ||
            phy_type_ == D::phy_kind::i217 ||
            phy_type_ == D::phy_kind::p_82577) {
            wr32(R::FCRTV_PCH, D::FC_REFRESH_TIME_PCH);
            ok = phy_hv_write(D::PHY_REG(D::BM_PORT_CTRL_PAGE, 27),
                              static_cast<uint16_t>(D::FC_PAUSE_TIME_PCH));
        }
    }
    pch_release_swflag();

    // e1000e_set_fc_watermarks（MAC 寄存器，不需要 PHY 信号量）
    uint32_t fcrtl = 0;
    uint32_t fcrth = 0;
    if (fc_has_tx_pause(fc_current_)) {
        fcrtl = fc_low_water_;
        fcrtl |= D::FCRTL_XONE;
        fcrth = fc_high_water_;
    }
    wr32(R::FCRTL, fcrtl);
    wr32(R::FCRTH, fcrth);
    return ok;
}

// ════════════════════════════════════════════════════════════════
// I219 描述符环 hang 复位
// ════════════════════════════════════════════════════════════════

bool controller::pch_flush_desc_rings()
{
    // netdev.c e1000_flush_desc_rings：I219 在复位前必须把环清空，否则硬件
    // 会进入只能靠 PCI reset 解开的 unit hang。
    uint32_t fextnvm11 = rd32(R::FEXTNVM11);
    fextnvm11 |= D::FEXTNVM11_DISABLE_MULR_FIX;
    wr32(R::FEXTNVM11, fextnvm11);

    const uint32_t tdlen = rd32(R::TDLEN(0));
    if (device_.config == nullptr) return true;

    uint16_t hang_state = cfg_read16(device_.config, D::PCICFG_DESC_RING_STATUS);
    if ((hang_state & D::FLUSH_DESC_REQUIRED) == 0 || tdlen == 0) return true;

    host_->log(log_level::warn,
               "pch: desc ring hang detected (cfg[0x%02x]=0x%04x), flushing",
               static_cast<unsigned>(D::PCICFG_DESC_RING_STATUS),
               static_cast<unsigned>(hang_state));

    if (tx_desc_ != nullptr && tx_ring_.valid()) {
        const uint32_t tctl = rd32(R::TCTL);
        wr32(R::TCTL, tctl | D::TCTL_EN);

        volatile desc::tx_desc* d = tx_desc_ + tx_tail_;
        d->buffer_addr = tx_ring_.pa;
        d->lower.data = D::TXD_CMD_IFCS | 512u;
        d->upper.data = 0;
        dma_fence();

        const uint32_t next = (tx_tail_ + 1u) % TX_ENTRY_COUNT;
        wr32(R::TDT(0), next);
        host_->delay_us(220);
    }

    hang_state = cfg_read16(device_.config, D::PCICFG_DESC_RING_STATUS);
    if ((hang_state & D::FLUSH_DESC_REQUIRED) == 0) return true;

    // 故障可能来自 RX 环：把 RX 环也强制走一遍消费/重挂。
    {
        const uint32_t rctl = rd32(R::RCTL);
        wr32(R::RCTL, rctl & ~D::RCTL_EN);
        (void)rd32(R::RCTL);
        host_->delay_us(120);

        uint32_t rxdctl = rd32(R::RXDCTL(0));
        rxdctl &= 0xFFFFC000u;
        rxdctl |= (0x1Fu | D::BIT(8) | D::RXDCTL_THRESH_UNIT_DESC);
        wr32(R::RXDCTL(0), rxdctl);

        wr32(R::RCTL, rctl | D::RCTL_EN);
        (void)rd32(R::RCTL);
        host_->delay_us(120);
        wr32(R::RCTL, rctl & ~D::RCTL_EN);
    }
    return true;
}

// ════════════════════════════════════════════════════════════════
// 生命周期：init_pch / shutdown_pch
// ════════════════════════════════════════════════════════════════

result controller::init_pch()
{
    host_->log(log_level::info,
               "pch: init begin (device 8086:%04x, generation=%u)",
               static_cast<unsigned>(device_id_),
               static_cast<unsigned>(pch_gen_));

    // init_phy_params_pchlan：mtp/ptp 先打开 PHY 重试（retry_count=2）。
    if (pch_gen_ >= pch_generation::mtp) {
        phy_retry_count_ = 2;
        phy_retry_enabled_ = true;
    }

    // get_variants → init_phy_workarounds_pchlan
    if (!pch_init_phy_workarounds()) {
        host_->log(log_level::error, "pch: init_phy_workarounds failed");
        shutdown();
        return failure(stage::pch_phy, status::hardware_fault);
    }

    if (phy_id_ == 0) {
        (void)pch_get_phy_id();
    }
    phy_type_ = phy_kind_from_id(phy_id_);
    host_->log(log_level::info,
               "pch: PHY id=0x%08x revision=0x%08x type=%u "
               "(i217=%u, FWSM=0x%08x)",
               static_cast<unsigned>(phy_id_),
               static_cast<unsigned>(phy_revision_),
               static_cast<unsigned>(phy_type_),
               static_cast<unsigned>(D::phy_kind::i217),
               static_cast<unsigned>(rd32(R::FWSM)));

    // probe 的第一次 reset
    //
    // 自觉简化：Linux probe 先 reset_hw 一次（为了在 NVM 读取前把 MAC 放到
    // 已知状态），随后 e1000e_reset() 里再 reset_hw 一次、再 init_hw。
    // 我们没有 NVM 读取，所以省掉第一次；一次 reset_hw + init_hw 已覆盖
    // “MAC 已知状态 + 环/链路就绪”。PBA 也在 reset 之后再写，确保不被
    // 全局复位吃掉。
    if (!pch_reset_hw()) {
        host_->log(log_level::error, "pch: reset_hw failed");
        shutdown();
        return failure(stage::pch_reset, status::hardware_fault);
    }

    if (!pch_read_mac()) {
        shutdown();
        return failure(stage::mac_read, status::no_mac);
    }

    // e1000e_reset()：PBA / WUC / init_hw / VET / adaptive / S0ix 时钟位
    wr32(R::PBA, D::PBA_26K);
    wr32(R::WUC, 0);

    if (!pch_init_hw()) {
        shutdown();
        return failure(stage::pch_hw_init, status::hardware_fault);
    }

    wr32(R::VET, D::ETH_P_8021Q);
    wr32(R::AIT, 0);

    // e1000e_reset() 末尾：>=spt 且 legacy 中断模式下放开 IOSF 时钟门。
    if (pch_gen_ >= pch_generation::spt) {
        uint32_t reg = rd32(R::FEXTNVM7);
        reg |= D::FEXTNVM7_SIDE_CLK_UNGATE;
        wr32(R::FEXTNVM7, reg);

        reg = rd32(R::FEXTNVM9);
        reg |= (D::FEXTNVM9_IOSFSB_CLKGATE_DIS |
                D::FEXTNVM9_IOSFSB_CLKREQ_DIS);
        wr32(R::FEXTNVM9, reg);
    }

    // open()：PHY 可能被上一次 shutdown 掉电，先 power_up 再 setup_link。
    pch_power_up_phy();
    if (!pch_setup_link()) {
        host_->log(log_level::error, "pch: setup_link failed");
        shutdown();
        return failure(stage::pch_link, status::hardware_fault);
    }

    // 一对 TX/RX 环（与 generic 路径共用同一份分配/编程实现）
    result r = allocate_tx();
    if (!r.ok()) { shutdown(); return r; }

    r = allocate_rx();
    if (!r.ok()) { shutdown(); return r; }

    r = setup_tx();
    if (!r.ok()) { shutdown(); return r; }

    r = setup_rx();
    if (!r.ok()) { shutdown(); return r; }

    // TX 最后使能；RX 仍留 EN=0（接收 API 未实现）。
    wr32(R::TCTL, rd32(R::TCTL) | D::TCTL_EN);

    pch_get_hw_control();

    ready_ = true;
    host_->log(log_level::info,
               "pch: ready (link=%u speed=%u duplex=%u) TX %u entries, "
               "RX %u armed (RCTL.EN=0)",
               static_cast<unsigned>(link_up_ ? 1u : 0u),
               static_cast<unsigned>((rd32(R::STATUS) & D::STATUS_SPEED_MASK) ==
                                             D::STATUS_SPEED_1000
                                         ? 1000u
                                         : ((rd32(R::STATUS) & D::STATUS_SPEED_MASK) ==
                                                    D::STATUS_SPEED_100
                                                ? 100u
                                                : 10u)),
               static_cast<unsigned>((rd32(R::STATUS) & D::STATUS_FD) != 0 ? 2u : 1u),
               static_cast<unsigned>(TX_ENTRY_COUNT),
               static_cast<unsigned>(RX_ENTRY_COUNT));
    return {};
}

void controller::shutdown_pch()
{
    // e1000e_down(adapter, reset=true) + e1000e_close() 的时序
    host_->log(log_level::info, "pch: shutdown begin");

    // 1. 关接收
    uint32_t rctl = rd32(R::RCTL);
    wr32(R::RCTL, rctl & ~D::RCTL_EN);

    // 2. 关发送
    uint32_t tctl = rd32(R::TCTL);
    tctl &= ~D::TCTL_EN;
    wr32(R::TCTL, tctl);

    // 3. flush + 等 10ms，让在途描述符落地
    (void)rd32(R::RCTL);
    host_->delay_us(10'000);

    // 4. 屏蔽中断
    wr32(R::IMC, 0xFFFFFFFFu);
    (void)rd32(R::ICR);

    // 5. I219：复位前必须处理描述符环 hang
    if (pch_gen_ >= pch_generation::spt) {
        (void)pch_flush_desc_rings();
    }

    // 6. e1000e_reset()：PBA + 全复位 + init_hw（Linux close 也这么做）
    wr32(R::PBA, D::PBA_26K);
    if (!pch_reset_hw()) {
        host_->log(log_level::warn, "pch: shutdown reset_hw reported failure");
    }
    // 只有真正 open 过才需要重新 init_hw。init 中途失败的回滚只复位，
    // 不写 RAR0 —— 那时 mac_[] 还是空的，写进去等于把硬件 MAC 抹掉。
    if (ready_ && !pch_init_hw()) {
        host_->log(log_level::warn, "pch: shutdown init_hw reported failure");
    }

    // 7. PHY 掉电（e1000e_reset 末尾 !netif_running 分支）
    pch_power_down_phy();

    // 8. 安全偏差：归还 DMA 页前把环基址/长度清零，避免下一轮 init
    //    或其它分配者拿到这些页后仍被设备 DMA 命中。
    wr32(R::TDBAL(0), 0);
    wr32(R::TDBAH(0), 0);
    wr32(R::TDLEN(0), 0);
    wr32(R::TDH(0), 0);
    wr32(R::TDT(0), 0);
    wr32(R::RDBAL(0), 0);
    wr32(R::RDBAH(0), 0);
    wr32(R::RDLEN(0), 0);
    wr32(R::RDH(0), 0);
    wr32(R::RDT(0), 0);

    // 9. 交回 DRV_LOAD，让 firmware 重新接管
    pch_release_hw_control();

    // 10. 若还有残留的 SW/FW 信号量，释放掉
    if (swflag_held_) pch_release_swflag();

    host_->log(log_level::info,
               "pch: shutdown done (FWSM=0x%08x STATUS=0x%08x CTRL=0x%08x)",
               static_cast<unsigned>(rd32(R::FWSM)),
               static_cast<unsigned>(rd32(R::STATUS)),
               static_cast<unsigned>(rd32(R::CTRL)));
}

} // namespace e1000e
