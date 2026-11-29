#pragma once
/**
 * phy_access.hpp — e1000e PHY 家族接口（H1：复用过桥）
 *
 * 定位
 * ----
 *   这里放的是**驱动策略接口**，不是硅片契约：
 *   · 硅片契约（寄存器偏移 / 位 / PHY ID / 页编码）一律在 `csr.hpp` /
 *     `csr_bits.hpp` / `phy.hpp` / `device.hpp`；
 *   · 本文件只定义「一个家族要提供哪几个动作」以及共用层的入口。
 *
 * 为什么需要这一层（计划 §2.1）
 * ---------------------------
 *   82574 与 I219（PCH）的 `online()` 骨架相同，差异集中在 6 个 PHY 动作：
 *   分页读写 / prepare / reset / copper_setup / link_up。把差异收进 `family_ops`
 *   之后，`device_v1_*.cpp` 的骨架里**不出现任何 `if (pch)` / 设备 ID 判断**；
 *   家族判断只在 `e1000e_device_v1_t::profile_for()` 一处。
 *
 * 纪律
 * ----
 *   1. 接口里不放设备 ID 判断，也不放家族常量表（表在 `family_*.cpp`）；
 *   2. 每个 op 自己管等待 / 超时 /（将来 PCH 的）SWFLAG，共用层只看返回码；
 *   3. `phy_ctx` 是 **POD**：调用方用 `phy_ctx ctx{}` 清零后逐字段填，
 *      禁止在栈上留未初始化字段（page 缓存有 `page_unknown` 哨兵语义）。
 *   4. 共用层只做三件事：`read BMCR 清 PDOWN`、`读 PHY ID`、`MDIC 传输`。
 *      它们都通过 `family_ops::read_reg / write_reg` 走向量，所以 PCH 的
 *      HV 分页不需要改共用层。
 *
 * 家族注册
 * --------
 *   每个 `family_*.cpp` 暴露一个 `family_xxx_lookup(device_id)`；
 *   `device_v1_lifecycle.cpp::profile_for()` 依次询问。H1 只有 82574 一份，
 *   H2 增加 `family_pch_lookup()`，共用层不动。
 */
#include <stdint.h>

#include "abi/src_loc.h"                                 // loc_code_t / SRC_LOC()
#include "arch/x86_64/core_hardwares/e1000e/device.hpp"  // device::mac_type

namespace e1000e_phy {

/**
 * PHY 访问句柄。`regs` 是 BAR0 的 UC 窗口（MDIC / CTRL 所在），`addr` 是
 * MDIO 地址（82574 的 page 0 是 1；PCH 的 page 0 是 2，见
 * `family_profile::page0_addr`），`page` 是**页缓存**。
 *
 * `page` 的语义：调用方在第一次访问前置 `page_unknown`，表示「PHY 硬件里
 * 当前是哪一页未知」——第一次访问会先写页选择寄存器，避免继承固件留下的
 * 页号读到错误寄存器。家族实现每次成功选页后把新页号写回缓存。
 */
inline constexpr uint32_t page_unknown = 0xFFFFFFFFu;

struct phy_ctx {
    volatile uint8_t* regs;
    uint16_t          addr;
    uint32_t          page;
};

/**
 * 一个家族要提供的动作。函数指针而非虚函数：本层要能在 kernel 的
 * freestanding 构建里零开销使用，也不需要构造/析构。
 *
 * 前 6 项是 PHY 生命周期动作；`tx_tipg_init` 是 MAC 侧 TIPG 初始化（H3）。
 */
struct family_ops {
    /// 分页读：`0 <= page <= 0xFFFF`，`reg` 是 PHY 寄存器号（实现取低 5 位）。
    loc_code_t (*read_reg)(phy_ctx& ctx, uint32_t page, uint32_t reg, uint16_t* out);
    /// 分页写。成功后调用方负责回读校验（共用层不假设硬件自证）。
    loc_code_t (*write_reg)(phy_ctx& ctx, uint32_t page, uint32_t reg, uint16_t value);
    /// 家族私有准备动作：82574 空实现；PCH 上放 gate/ULP/SMBus/LANPHYPC/K1。
    loc_code_t (*prepare)(phy_ctx& ctx);
    /// PHY 复位：82574 是 `CTRL.PHY_RST` 脉冲；PCH 还要等 `LAN_INIT_DONE`。
    loc_code_t (*reset)(phy_ctx& ctx);
    /// 铜缆物理层 + 自协商：advertise 的**具体寄存器组合**属于家族（M88 / 82577）。
    loc_code_t (*copper_setup)(phy_ctx& ctx);
    /// link up 之后的家族 workaround（H2c：PCH post-link）。
    /// 82574 填 `nullptr`（Linux `check_for_copper_link` 的 82574 路径没有这一段）。
    /// 传入的是 MAC `STATUS` 解出的当前速率/双工；失败只告警，不阻断。
    loc_code_t (*link_up)(phy_ctx& ctx, uint32_t speed_mbps, bool full_duplex);
    /**
     * 巨帧（MTU > 1500）的家族 workaround（H4）。
     *
     * 82574 填 `nullptr`（82571.c 的 82574 PHY 路径没有巨帧 workaround）。
     * PCH（pch2lan 及更新）必须做 Linux
     * `e1000_lv_jumbo_workaround_ich8lan(hw, true)`（ich8lan.c:2705）里对
     * **发送**生效的部分：KMRN 模式 + PHY 的 Tx FIFO 读写指针间隙
     * （`E1000_TX_PTR_GAP`，Linux commit 493004d 把 0x1A 提到 0x1F，修的是
     * 巨帧 CRC 错误）。不做 RX 侧动作（RAR→PHY / FFLT_DBG / RCTL.SECRC）：
     * 本驱动没有 RX 环。
     *
     * 失败只告警，不阻断 online（与 Linux `e_dbg` 的 non-fatal 语义一致）；
     * 但巨帧发不出去时要先看这一步的日志。
     */
    /**
     * H4 巨帧 PHY workaround（`e1000_lv_jumbo_workaround_ich8lan(enable)`）。
     *
     * `mask` 逐位选择要执行哪几组写 —— D0b1 的实机证据表明这一整块会把
     * PHY→MAC 的交付口径带偏（每帧短 2 字节、CRC 全错），所以要能**逐组
     * 开关**做一次启动内的 bisect，而不是每次重烧镜像：
     *   bit0 = KMRN `CTRL` bit0
     *   bit1 = `769.23`（CV_SMB）bits11:5 = 0x37
     *   bit2 = `769.16`（KMRN mode）清 bit13
     *   bit3 = `776.20` tx_ptr_gap + `776.23`=0xF100
     * `mask == 0` 表示整块不跑（默认）。KMRN `HD_CTRL` bits11:8=0xB 与
     * `HV_PM_CTRL` bit10 在 enable/disable 两个分支里取值相同，不作为变量。
     */
    loc_code_t (*jumbo)(phy_ctx& ctx, uint32_t mask);
    /**
     * TX 环建立时的 `TIPG` 初始化（H3）。
     *
     * 存在的理由：`TIPG` 的三个字段中，`IPGT` 是「随链路速率变的运行期参数」，
     * 而 `IPGR1/IPGR2` 是「NVM/上游固件给的本家族缺省值」。82574 没有链路
     * 速率维护者，整写 82543 缺省是安全的；PCH（I219）的 `IPGT` 只由
     * `link_up` 按速率读-改-写（Linux `e1000_check_for_copper_link_ich8lan`，
     * ich8lan.c:1560，掩 `E1000_TIPG_IPGT_MASK`），且实机 NVM 的 `IPGR2=9`
     * 与 82543 的 6 不同——整写会破坏厂商缺省。
     *
     * 所以：
     *   · 82574 填「写 82543 缺省」的实现（保持既有行为）；
     *   · PCH 填 `nullptr`（让 link-up 路径独占 `IPGT`，`IPGR2` 保持原值）。
     * `regs` 是 BAR0 的 UC 窗口；实现内部走 MMIO 写，不在这里返回错误。
     */
    void (*tx_tipg_init)(volatile uint8_t* regs);
    /**
     * NVM 字读（R0.5）。`word_off` / `count` 都是 NVM **字**（不是字节），
     * `out` 由调用方提供，长度至少 `count`。
     *
     * 为什么要它：PCH 的 PHY 平台配置存放在 NVM 扩展配置区，
     * `e1000_sw_lcd_config_ich8lan()`（ich8lan.c:2240）在**每次 PHY 复位后**
     * 都要把它读出来重新写回 PHY（NVM 配置在掉电/复位后不会自动重载）。
     * 没有这一层，D0b1 的回灌无从落地。
     *
     * 82574 填 `nullptr`：那一代走 `EERD`，本轮不实现（也没有调用方）。
     * 本 op **只读**，不改任何持久状态；失败返回非 0，调用方决定是否降级。
     */
    loc_code_t (*nvm_read)(volatile uint8_t* regs, uint16_t word_off,
                           uint16_t count, uint16_t* out);
};

/**
 * 一个家族的静态描述。`device_ids` 以 0 结尾；`phy_ids` 同理（最多 3 个，
 * 同一条代码路径上可能出现的 PHY 型号）。
 *
 * `mac` 只用于 `status` 显示与后续分支，不参与门禁——门禁是「查得到 profile」。
 */
struct family_profile {
    uint16_t                     device_ids[4];
    e1000e_abi::device::mac_type mac;
    uint32_t                     phy_ids[3];
    /// page 0 / IEEE 寄存器（BMCR/BMSR/PHYID…）的 MDIO 地址。
    /// 82574 是 1；I219（PCH HV）是 2（Linux `e1000_get_phy_addr_for_hv_page`）。
    /// 共用层（`read_phy_report`）直接取这个字段，不写 `if (pch)`。
    uint16_t                     page0_addr;
    const family_ops*            ops;
};

/**
 * 一次 MDIC 传输的分解结果。三项判据缺一不可：
 * `READY=1 && ERROR=0 && 回读的 reg 字段 == 请求 reg`。
 * 共用层只看返回值；`detail` 给 `e1000e phy` 的逐项输出与排障用。
 */
struct mdic_detail {
    bool     ready;
    bool     error;
    bool     echo_ok;
    uint16_t data;
};

/**
 * MDIC 读 / 写（IEEE 802.3 clause 22）。
 *
 * `reg` 是 PHY 寄存器号（0..31），`ctx.addr` 是 MDIO 地址。两个家族这段
 * 代码一字不差（计划 §3 H1），页策略在 `family_*::read_reg/write_reg` 里。
 *
 * 返回 0 仅当三项判据同时成立；超时 / ERROR / 回读不符都返回 `SRC_LOC()`。
 * `detail` 可为 nullptr；非空时无论成败都写入本次传输的分解结果。
 */
loc_code_t mdic_read(phy_ctx& ctx, uint32_t reg, uint16_t* out,
                     mdic_detail* detail = nullptr);
loc_code_t mdic_write(phy_ctx& ctx, uint32_t reg, uint16_t value,
                      mdic_detail* detail = nullptr);

/**
 * 共用上电：读 BMCR → 清 `PDOWN` → 写回 → 回读确认 `PDOWN=0`。
 * 走 `ops.write_reg` / `ops.read_reg`，因此 PCH 的 HV 分页对这里透明。
 * 失败点由调用方（`phy_bringup`）记日志。
 */
loc_code_t phy_power_up(phy_ctx& ctx, const family_ops& ops);

/// 共用 PHY ID 读：PHYSID1（reg 2）<< 16 | PHYSID2（reg 3），低 4 位是 rev。
loc_code_t phy_read_id(phy_ctx& ctx, const family_ops& ops, uint32_t* out_id);

/// `id` 是否命中 profile 的 PHY ID 表（表中 0 表示表尾）。
bool phy_id_matches(const family_profile& profile, uint32_t id);

/// 82574 / 82574LA / 82583V 家族（`family_82574.cpp`）。命中返回 profile，否则 nullptr。
const family_profile* family_82574_lookup(uint16_t device_id);

/// I219（PCH MTP，`family_pch.cpp`）家族。命中返回 profile，否则 nullptr。
const family_profile* family_pch_lookup(uint16_t device_id);

/// I219（`pch_spt` 及以后）的 NVM 字读（`family_pch_nvm.cpp`，R0.5）。
/// 只读；入参是 NVM 字偏移与字数。SPT+ 走 flash 窗口的 32 位访问。
loc_code_t pch_nvm_read_words(volatile uint8_t* regs, uint16_t word_off,
                              uint16_t count, uint16_t* out);

} // namespace e1000e_phy
