/**
 * e1000e_tx_hello.cpp — 第一帧 TX 冒烟 + 生命周期幂等（init.elf / TCG）
 *
 * 流程（每一轮都完整走一遍）：
 *   DMAR 关闭 → ACPI MCFG/ECAM 找 Intel Ethernet
 *   → e1000e::controller::init（generic: 软静默；pch: ich8lan 完整 bring-up）
 *   → 组一帧广播 SpDB 帧 → send_frame 等 DD
 *   → controller::shutdown（generic: 软静默；pch: reset + PHY 掉电）
 *   → 检查 DMA / MMIO 计数是否归零
 *
 * 为什么必须跑 3 轮：
 *   “能发一帧”只证明第一次 bring-up 没写错；“能连续 init→send→shutdown
 *   三次且资源零残留”才证明生命周期是幂等的。I219 的复位/PHY 状态最容易
 *   在第二次 init 暴露问题（ULP 没关干净、SWFLAG 没释放、环基址悬空）。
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

// 3 轮：证明 init/shutdown 可重复，而不是只跑得通一次。
constexpr uint32_t kLifecycleCycles = 3;

void build_hello_frame(uint8_t* frame, const uint8_t mac[6])
{
    // Ethernet II：dst[6] + src[6] + ethertype[2] + payload。
    // dst 全 1 = 广播；src 用 RAR0 里的本机 MAC。
    for (uint32_t i = 0; i < 6; ++i) frame[i] = 0xFF;
    for (uint32_t i = 0; i < 6; ++i) frame[6 + i] = mac[i];
    frame[12] = kSpdbEtherTypeHi;
    frame[13] = kSpdbEtherTypeLo;
    for (uint32_t i = 0; i < kPayloadLen; ++i) {
        frame[kMacHeaderLen + i] = static_cast<uint8_t>(kPayload[i]);
    }
}

const char* family_name(e1000e::family f)
{
    return (f == e1000e::family::pch) ? "pch" : "generic";
}

} // namespace

namespace e1000e {

bool e1000e_tx_hello(mmu_partition& mmio_partition)
{
    init_printk("e1000e: tx_hello: begin (%u cycles: init->hello->shutdown)",
                static_cast<unsigned>(kLifecycleCycles));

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

    bool all_ok = true;
    uint32_t completed = 0;
    uint8_t first_mac[6] = {};
    bool have_first_mac = false;

    for (uint32_t cycle = 1; cycle <= kLifecycleCycles; ++cycle) {
        init_printk("e1000e: tx_hello: cycle %u/%u: init",
                    static_cast<unsigned>(cycle),
                    static_cast<unsigned>(kLifecycleCycles));

        controller ctrl;
        result r = ctrl.init(host, dev);
        if (!r.ok()) {
            init_printk("e1000e: tx_hello: cycle %u: controller init failed "
                        "(code=%u stage=%u)",
                        static_cast<unsigned>(cycle),
                        static_cast<unsigned>(r.code),
                        static_cast<unsigned>(r.step));
            ctrl.shutdown();
            all_ok = false;
            break;
        }

        const uint8_t* mac = ctrl.mac();
        const family fam = ctrl.dev_family();
        const pch_generation gen = ctrl.pch_gen();
        const bool link = ctrl.link_up();

        // 幂等的另一半：复位不能把 MAC 改掉。第一轮记下来，后面每轮对比。
        bool mac_same = true;
        if (!have_first_mac) {
            for (uint32_t i = 0; i < 6; ++i) first_mac[i] = mac[i];
            have_first_mac = true;
        } else {
            for (uint32_t i = 0; i < 6; ++i) {
                if (first_mac[i] != mac[i]) mac_same = false;
            }
        }
        if (!mac_same) {
            init_printk("e1000e: tx_hello: cycle %u: MAC changed across reset "
                        "(%02x:%02x:%02x:%02x:%02x:%02x -> "
                        "%02x:%02x:%02x:%02x:%02x:%02x)",
                        static_cast<unsigned>(cycle),
                        first_mac[0], first_mac[1], first_mac[2],
                        first_mac[3], first_mac[4], first_mac[5],
                        mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
            all_ok = false;
        }

        init_printk("e1000e: tx_hello: cycle %u: ready family=%s pch_gen=%u "
                    "link=%u src=%02x:%02x:%02x:%02x:%02x:%02x",
                    static_cast<unsigned>(cycle),
                    family_name(fam),
                    static_cast<unsigned>(gen),
                    static_cast<unsigned>(link ? 1u : 0u),
                    mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

        uint8_t frame[kFrameLen];
        build_hello_frame(frame, mac);

        r = ctrl.send_frame(frame, static_cast<uint16_t>(sizeof(frame)));
        const uint32_t sent = ctrl.tx_frames_sent();
        if (r.ok()) {
            // ⚠ 日志形状是 LpVice 对账工具的输入契约：
            //   必须保持 `tx_hello: sent <N>B dst=… src=… ethertype=… payload="…"
            //   … frames_sent=<n>` 的相邻顺序（见 /opt/sparrowos/docs/hello-rx.md
            //   的 RE_SENT）。轮次信息只能追加在 frames_sent 之后。
            init_printk("e1000e: tx_hello: sent %uB "
                        "dst=ff:ff:ff:ff:ff:ff "
                        "src=%02x:%02x:%02x:%02x:%02x:%02x ethertype=0x%02x%02x "
                        "payload=\"%s\" (DD observed, frames_sent=%u, cycle %u/%u)",
                        static_cast<unsigned>(sizeof(frame)),
                        mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
                        static_cast<unsigned>(kSpdbEtherTypeHi),
                        static_cast<unsigned>(kSpdbEtherTypeLo),
                        kPayload, static_cast<unsigned>(sent),
                        static_cast<unsigned>(cycle),
                        static_cast<unsigned>(kLifecycleCycles));
        } else {
            init_printk("e1000e: tx_hello: cycle %u: send_frame failed "
                        "(code=%u stage=%u)",
                        static_cast<unsigned>(cycle),
                        static_cast<unsigned>(r.code),
                        static_cast<unsigned>(r.step));
        }

        init_printk("e1000e: tx_hello: cycle %u: shutdown",
                    static_cast<unsigned>(cycle));
        ctrl.shutdown();

        const uint64_t live_dma = host.live_dma_allocations();
        const uint64_t live_mmio = host.live_mmio_mappings();
        const bool balanced = (live_dma == 0) && (live_mmio == 0);

        init_printk("e1000e: tx_hello: cycle %u: done sent_ok=%u "
                    "dma_alloc=%lu dma_free=%lu live_dma=%lu "
                    "mmio_map=%lu mmio_unmap=%lu live_mmio=%lu %s",
                    static_cast<unsigned>(cycle),
                    static_cast<unsigned>(r.ok() ? 1u : 0u),
                    static_cast<unsigned long>(host.resources().dma_allocs),
                    static_cast<unsigned long>(host.resources().dma_frees),
                    static_cast<unsigned long>(live_dma),
                    static_cast<unsigned long>(host.resources().mmio_maps),
                    static_cast<unsigned long>(host.resources().mmio_unmaps),
                    static_cast<unsigned long>(live_mmio),
                    balanced ? "BALANCED" : "LEAK");

        if (!r.ok()) all_ok = false;
        ++completed;

        if (!balanced) {
            // 资源没归零就继续下一轮只会把泄漏放大；停在这里留证据。
            init_printk("e1000e: tx_hello: cycle %u leaked resources, stop",
                        static_cast<unsigned>(cycle));
            all_ok = false;
            break;
        }
    }

    nvme::release_ecam(host, &scan);

    init_printk("e1000e: tx_hello: verdict %s (%u/%u cycles completed, "
                "live_dma=%lu live_mmio=%lu)",
                all_ok ? "PASS" : "FAIL",
                static_cast<unsigned>(completed),
                static_cast<unsigned>(kLifecycleCycles),
                static_cast<unsigned long>(host.live_dma_allocations()),
                static_cast<unsigned long>(host.live_mmio_mappings()));

    return all_ok;
}

} // namespace e1000e
