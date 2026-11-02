/**
 * e1000e_tx_hello.cpp — 第一帧 TX 冒烟（init.elf / QEMU TCG）
 *
 * 流程：
 *   DMAR 关闭（QEMU 带 intel-iommu）→ ACPI MCFG/ECAM 找 Intel Ethernet
 *   → 建 e1000e::controller（256 TX / 256 RX，轮询、无中断）
 *   → 组一帧广播 SpDB 帧 → send_frame 等 DD → shutdown。
 *
 * 只验证 TX；RX 环和每个 entry 的缓冲区由 controller::init 预分配并挂好，
 * 但 RCTL.EN 保持 0，接收路径留白。
 */
#include "init/core_hardwares/e1000e/e1000e_tx_hello.h"

#include "init/core_hardwares/e1000e/e1000e_controller.h"
#include "init/core_hardwares/e1000e/e1000e_init_env.h"
#include "init/core_hardwares/nvme/nvme_pci_scan.h"
#include "init/init_xsdt.h"          /* g_init_xsdt_pbase */
#include "init/util/printk.h"        /* init_printk */

namespace {

constexpr uint8_t  kSpdbEtherTypeHi = 0x88;
constexpr uint8_t  kSpdbEtherTypeLo = 0xB5;
constexpr char     kPayload[] = "Hello,World";
constexpr uint32_t kPayloadLen = sizeof(kPayload) - 1u;   // 不含 NUL
constexpr uint32_t kMacHeaderLen = 14;
constexpr uint32_t kFrameLen = kMacHeaderLen + kPayloadLen;

void put_mac(uint8_t* dst, const uint8_t mac[6])
{
    for (uint32_t i = 0; i < 6; ++i) dst[i] = mac[i];
}

} // namespace

namespace e1000e {

bool e1000e_tx_hello(mmu_partition& mmio_partition)
{
    init_printk("e1000e: tx_hello: begin (broadcast SpDB 0x88b5)");

    init_platform host(mmio_partition);

    // QEMU TCG 的命令行带 intel-iommu；任何 DMA 之前先关 DMAR。
    // 失败只记录不阻断：没有 VT-d 的机器本来就不需要这一步。
    (void)nvme::dmar_disable(host, g_init_xsdt_pbase);

    nvme::scan_result scan{};
    pci_device dev{};
    if (!locate_pcie_device(host, g_init_xsdt_pbase, &dev, &scan)) {
        init_printk("e1000e: tx_hello: no Intel Ethernet (class 02/00) on PCIe/ECAM");
        nvme::release_ecam(host, &scan);
        return false;
    }

    init_printk("e1000e: tx_hello: device %02x:%02x.%u bar0=0x%lx/0x%lx",
                static_cast<unsigned>(dev.bus),
                static_cast<unsigned>(dev.device),
                static_cast<unsigned>(dev.function),
                static_cast<unsigned long>(dev.bar0_pa),
                static_cast<unsigned long>(dev.bar0_bytes));

    controller ctrl;
    result r = ctrl.init(host, dev);
    if (!r.ok()) {
        init_printk("e1000e: tx_hello: controller init failed "
                    "(code=%u stage=%u)",
                    static_cast<unsigned>(r.code),
                    static_cast<unsigned>(r.step));
        ctrl.shutdown();
        nvme::release_ecam(host, &scan);
        return false;
    }

    const uint8_t* mac = ctrl.mac();
    init_printk("e1000e: tx_hello: controller ready, src MAC "
                "%02x:%02x:%02x:%02x:%02x:%02x",
                mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    // Ethernet II：dst[6] + src[6] + ethertype[2] + payload。
    // dst 全 1 = 广播；src 用 RAR0 里的本机 MAC。
    uint8_t frame[kFrameLen];
    for (uint32_t i = 0; i < 6; ++i) frame[i] = 0xFF;
    put_mac(frame + 6, mac);
    frame[12] = kSpdbEtherTypeHi;
    frame[13] = kSpdbEtherTypeLo;
    for (uint32_t i = 0; i < kPayloadLen; ++i) {
        frame[kMacHeaderLen + i] = static_cast<uint8_t>(kPayload[i]);
    }

    r = ctrl.send_frame(frame, static_cast<uint16_t>(sizeof(frame)));
    if (r.ok()) {
        init_printk("e1000e: tx_hello: sent %uB dst=ff:ff:ff:ff:ff:ff "
                    "src=%02x:%02x:%02x:%02x:%02x:%02x ethertype=0x%02x%02x "
                    "payload=\"%s\" (DD observed, frames_sent=%u)",
                    static_cast<unsigned>(sizeof(frame)),
                    mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
                    static_cast<unsigned>(kSpdbEtherTypeHi),
                    static_cast<unsigned>(kSpdbEtherTypeLo),
                    kPayload,
                    static_cast<unsigned>(ctrl.tx_frames_sent()));
    } else {
        init_printk("e1000e: tx_hello: send_frame failed "
                    "(code=%u stage=%u)",
                    static_cast<unsigned>(r.code),
                    static_cast<unsigned>(r.step));
    }

    ctrl.shutdown();
    nvme::release_ecam(host, &scan);
    return r.ok();
}

} // namespace e1000e
