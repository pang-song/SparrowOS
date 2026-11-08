#pragma once
/**
 * r8169_phy_fw.h — Realtek 厂商 PHY 固件（rtl8168h-2.fw）的播放器
 *
 * 定位：只做「格式校验 + opcode 解释 + 调回调」三件事。不认识 BAR、不认识
 * 寄存器窗口、不分配内存、不打日志——所有硬件动作由调用方注入的
 * phy_fw_ops 完成。这样它既能接 init 世界（r8169::phy::paged_write），
 * 也能被宿主机单测用假回调喂数据。
 *
 * 移植出处（Linux 7.2.10，逐条对齐）：
 *   r8169_firmware.c:32-38   struct fw_info（magic/version/fw_start/fw_len/chksum）
 *   r8169_firmware.c:42-84   rtl_fw_format_ok()：头 + 累加和 + 区间
 *   r8169_firmware.c:88-135  rtl_fw_data_ok()：opcode 合法性 + 跳转越界
 *   r8169_firmware.c:140-206 rtl_fw_write_firmware()：解释循环
 *
 * ── page / reg 编码结论（这是最容易照抄错的一处）───────────────────
 *   action 的位域（r8169_firmware.c:150-152 / 95-96）：
 *     data   = action & 0xffff          —— 立即数 / 目标比较值
 *     regno  = (action >> 16) & 0xfff   —— 12 位「寄存器号」
 *     opcode = action >> 28
 *   **regno 不是 page**：rtl_fw_data_ok()（r8169_firmware.c:88-135）只把 regno
 *   当跳转步长 / 比较用的裸 12 位字段做区间检查，从不解释分页——opcode 里
 *   根本没有 page 字段。
 *   **page 来自状态**：它由「写 0x1f 寄存器」这一步建立。Linux 的
 *   r8168g_mdio_write()（r8169_main.c:1249-1263）:
 *       if (reg == 0x1f) { ocp_base = value ? value << 4 : OCP_STD_PHY_BASE; return; }
 *   即：写 0x1f 不落到硬件，只是把 value 记成页基址；之后的访问用
 *       reg -= 0x10;  addr = ocp_base + reg * 2;      (r8169_main.c:1256-1262)
 *   读侧对称（r8169_main.c:1265-1273）。
 *   所以：
 *     · 本固件的 page 值就是「写到 0x1f 的那个 16 位数」的**原值**，如 0x0a42；
 *     · 页内的寄存器号是 0x10..0x1f（非分页时才是 0x00..0x1f）；
 *     · 播放器把 0x1f 写「吸收」成内部 page 状态，不转发给回调；之后每条
 *       PHY_READ / PHY_WRITE / PHY_WRITE_PREVIOUS 都带着当前 page 调回调。
 *   这正是 r8169_phy.h 里 paged_write(page, reg) 的约定：
 *       addr = (page << 4) | ((reg - 0x10) * 2)
 *
 * ── 通道：PHY_MDIO_CHG 与 MAC OCP（调用方必须知道）──────────────────
 *   真机教训（2026-11-04）：**不能靠 page 值猜通道**。固件第一条 MAC 侧
 *   访问的 page 是 0xf80（不是 0xfc2），靠 page 区间分流会把合法的 MAC
 *   写入当非法拒掉。通道只能由 PHY_MDIO_CHG 显式给出 → channel_chg。
 *   Linux 在 PHY_MDIO_CHG 时切 fw_write/fw_read 指针（r8169_firmware.c:168-176）:
 *     data == 1 → mac_mcu_write/read（MAC OCP，走 OCPAR/OCPDR 窗口）
 *     data == 0 → phy_write/read（GPHY_OCP，走 0xb8 窗口）
 *   两条路径共用同一个 ocp_base，但地址换算不同：
 *     分页 PHY : addr = ocp_base + (reg - 0x10) * 2   (r8169_main.c:1256-1262)
 *     MAC MCU  : addr = ocp_base + reg                (r8169_main.c:1276-1288)
 *   本模块的 ops 只有一对读写（调用方按接口注释给的是 PHY 分页语义），因此
 *   通道信息由 **page 值本身** 承载：page = ocp_base >> 4，调用方据 page 区间
 *   分流（本固件里 GPHY 段 page 是 0xa40..0xb82，MAC MCU 段是 0xfc2）。
 *   MAC 段 regno 会超出 0x1f（实测到 0x100），调用方若只实现 GPHY 分页，
 *   必须在 (page, reg) 上按上面两式自行换算，不能一律套 (reg-0x10)*2。
 *
 * ── 调用约定 ────────────────────────────────────────────────────────
 *   · run_phy_firmware() 返回 true 仅代表「格式合法 + 全部 opcode 按序执行完毕 +
 *     每次注入回调都成功」；链路是否起来不归它管。
 *   · 任何一次回调返回 false、任何下标越界、任何未知 opcode → 立即 false
 *     （不做部分回滚，PHY 侧由调用方决定重试策略）。
 *   · 不睡眠：延时只通过 ops.delay_ms 交给调用方。
 */
#include <stdint.h>

namespace r8169 {

// 固件里用到的 PHY 访问（由调用方注入；地址语义见 r8169_phy.h 的分页约定）
struct phy_fw_ops {
    // page: 分页 PHY 的 page（如 0x0a42）；reg: 页内 MII 寄存器号（0x10..0x1f）
    bool (*write)(void* ctx, uint32_t page, uint32_t reg, uint16_t val);
    bool (*read)(void* ctx, uint32_t page, uint32_t reg, uint16_t* out);
    // PHY_DELAY_MS 用；实现由调用方给
    void (*delay_ms)(void* ctx, uint32_t ms);
    // PHY_MDIO_CHG 用：0 = GPHY/分页 PHY 通道，1 = MAC MCU 通道。
    // 固件里两个通道的地址换算不同（PHY: (reg-0x10)*2；MAC: reg），所以
    // 调用方必须知道当前通道。允许为 nullptr（调用方自己不需要时）。
    void (*channel_chg)(void* ctx, uint32_t channel);
};

// 校验 + 播放。返回 false = 格式非法 / 校验失败 / 任何一次 PHY 访问失败。
bool run_phy_firmware(const uint8_t* data, uint32_t bytes,
                      const phy_fw_ops& ops, void* ctx);

class init_platform;
class phy;
class platform;

/**
 * 用已解析出的固件字节播放（kernel / init 共用）。
 *
 * 只做「固件头校验 + opcode 解释 + 通道/分页地址换算 + 注入 phy 访问」，
 * 不认识文件系统、不分配、不持有指针。文件从哪里来（init 的 boot.cfg 路径 /
 * kernel 的资产表）由两个世界的薄层各自负责。
 *
 * @param plat 延时与日志出口（实现不得在回调里做重活）。
 * @return true = 格式合法且全部 opcode 按序执行成功；false = 任一步失败
 *         （首个失败点已通过 plat.log 打印 ch/page/reg/val）。
 */
bool play_phy_firmware_bytes(platform& plat, phy& p,
                             const uint8_t* data, uint32_t bytes);

/**
 * init 世界的那一半：boot.cfg 路径 → initramfs 找固件 → 注入回调播放。
 * 实现见 `r8169_phy_fw_play.cpp`（2026-11-04 从 tx_hello 的匿名 namespace
 * 搬出来，供第二个实验复用；搬家不改逻辑）。
 *
 * @return 1 = 播过且成功；0 = 没配置/没找到（跳过，不是错误）；-1 = 播了但失败
 */
int play_phy_firmware(init_platform& host, phy& p);

} // namespace r8169
