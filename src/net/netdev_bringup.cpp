/**
 * netdev_bringup.cpp — NIC 装配层实现（见 netdev_bringup.h）
 *
 * 本文件是**唯一**同时认识两个具体驱动的网络侧 TU：
 *   · e1000e：扫 class 02/00 + vendor 0x8086 + 82574 家族 device id，
 *     静态存储 + placement new + `probe()`；
 *   · r8169：扫 10ec:8168，从 VFS 读 `/firmware/rtl8168h-2.fw` 到内核
 *     缓冲，再 `online(&blob)`（online 返回后即释放缓冲）。
 *
 * 纪律
 * ----
 *   · 前端与 `src/net/spdb/` 不 include 本文件之外的任何驱动头；
 *   · 设备对象是静态存储、placement new、永不 delete（与两个驱动的对象纪律
 *     一致）；构造后不重复构造，避免把在跑的数据面换掉；
 *   · ready 才返回指针；失败原因落 kout（前端只看到 nullptr）。
 */
#include "net/netdev_bringup.h"

#include "abi/usercall_abi.h"                                // O_RDONLY / sparrow_stat
#include "arch/x86_64/PCIe/pcie_config.h"                     // pcie_cfg::enumerate
#include "arch/x86_64/core_hardwares/e1000e/device.hpp"       // 82574 家族 device id
#include "arch/x86_64/core_hardwares/e1000e/device_v1.hpp"    // e1000e_device_v1_t
#include "arch/x86_64/core_hardwares/r8169/r8169_device_v1.hpp" // r8169_device_v1_t
#include "log/printk.h"                                       // pr_info / pr_err
#include "memory/FreePagesAllocator.h"                        // FPA exact 分配（固件缓冲）
#include "memory/kpoolmemmgr.h"                               // placement new
#include "memory/main_phyaddr_access_window.h"                // PHYACC_VA
#include "memory/memory_base.h"                               // BUDDY_ALLOC_EXACT
#include "vfs/file.h"                                         // file_t / vfs_file_put
#include "vfs/kshell_view.h"                                  // vfs_kshell_view_acquire
#include "vfs/open.h"                                         // vfs_open / vfs_read / vfs_fstat
#include "vfs/view.h"                                         // vfs_view_t / vfs_view_put

namespace netdev {
namespace {

constexpr const char* kE1000e = "e1000e";
constexpr const char* kR8169  = "r8169";

bool streq(const char* a, const char* b)
{
    if (a == nullptr || b == nullptr)
        return false;
    uint32_t i = 0;
    while (a[i] != '\0' && b[i] != '\0') {
        if (a[i] != b[i])
            return false;
        ++i;
    }
    return a[i] == '\0' && b[i] == '\0';
}

bool is_e1000e_82574_family(uint16_t device_id)
{
    using namespace e1000e_abi::device::id;
    return device_id == E82574L || device_id == E82574LA ||
           device_id == E82583V;
}

// ── PCIe 扫描上下文（两个驱动各一份，避免用 void* 猜类型）──────────
struct scan_ctx {
    pcie_cfg::bdf_t first{};
    uint32_t        count;
};

void scan_e1000e_cb(const pcie_cfg::bdf_t& bdf, void* ud)
{
    auto* c = static_cast<scan_ctx*>(ud);
    if (pcie_cfg::read16(bdf, 0x00) != 0x8086u)          // vendor
        return;
    if (pcie_cfg::read8(bdf, 0x0B) != 0x02u)             // class: network
        return;
    if (pcie_cfg::read8(bdf, 0x0A) != 0x00u)             // subclass: Ethernet
        return;
    if (!is_e1000e_82574_family(pcie_cfg::read16(bdf, 0x02)))
        return;
    ++c->count;
    if (c->count == 1)
        c->first = bdf;
}

void scan_r8169_cb(const pcie_cfg::bdf_t& bdf, void* ud)
{
    auto* c = static_cast<scan_ctx*>(ud);
    if (pcie_cfg::read16(bdf, 0x00) != 0x10ECu)          // vendor Realtek
        return;
    if (pcie_cfg::read16(bdf, 0x02) != 0x8168u)          // device RTL8168
        return;
    if (pcie_cfg::read8(bdf, 0x0B) != 0x02u)
        return;
    if (pcie_cfg::read8(bdf, 0x0A) != 0x00u)
        return;
    ++c->count;
    if (c->count == 1)
        c->first = bdf;
}

// ── 静态设备实例（每驱动一份；永不 delete）─────────────────────────
alignas(64) uint8_t g_e1000e_storage[sizeof(e1000e_device_v1_t)];
alignas(64) uint8_t g_r8169_storage[sizeof(r8169_device_v1_t)];
e1000e_device_v1_t* g_e1000e = nullptr;
r8169_device_v1_t*  g_r8169  = nullptr;
bool g_e1000e_built = false;
bool g_r8169_built  = false;

// 前端已占用的实例（claimed 守卫）。
net::device* g_claimed_dev = nullptr;
const char*  g_claimed_driver = nullptr;

/**
 * r8169 的固件读取（B5.3）：经 VFS 根打开 `/firmware/rtl8168h-2.fw`，校验
 * 普通文件并按 4 KiB 对齐从 FPA exact(kernel_pinned) 分配临时缓冲读取。
 * 设备层只在 `online()` 调用期间同步使用 blob（不保存指针），因此调用方
 * 在 online 返回后必须用 `r8169_free_firmware()` 释放。
 * 失败路径（含 profile 未打包固件时的 -ENOENT）不 panic、不找 initramfs 兜底。
 */
bool r8169_lookup_firmware(r8169_blob_desc* out, phyaddr_t* out_pa,
                           uint64_t* out_alloc_bytes)
{
    if (out == nullptr || out_pa == nullptr || out_alloc_bytes == nullptr)
        return false;
    out->data = nullptr;
    out->bytes = 0;
    *out_pa = 0;
    *out_alloc_bytes = 0;

    vfs_view_t* view = vfs_kshell_view_acquire();
    if (view == nullptr) {
        pr_err("[netdev] r8169 fw: kshell view unavailable\n");
        return false;
    }

    file_t* f = nullptr;
    const int oret = vfs_open(view, nullptr, "/firmware/rtl8168h-2.fw",
                              O_RDONLY, 0, &f);
    if (oret != 0 || f == nullptr) {
        if (f != nullptr)
            vfs_file_put(f);
        vfs_view_put(view);
        pr_err("[netdev] r8169 fw: /firmware/rtl8168h-2.fw open failed rc=%d\n",
               oret);
        return false;
    }

    sparrow_stat st{};
    if (vfs_fstat(f, &st) != 0 || !SPARROW_S_ISREG(st.st_mode) ||
        st.st_size <= 0 || static_cast<uint64_t>(st.st_size) > 0xFFFFFFFFull) {
        pr_err("[netdev] r8169 fw: not a regular file or bad size\n");
        vfs_file_put(f);
        vfs_view_put(view);
        return false;
    }
    const uint64_t size = static_cast<uint64_t>(st.st_size);
    const uint64_t alloc_bytes = (size + 4095ull) & ~4095ull;

    KURD_t kurd{};
    const phyaddr_t pa = FreePagesAllocator::alloc(
        alloc_bytes, BUDDY_ALLOC_EXACT, page_state_t::kernel_pinned, kurd);
    if (pa == 0 || pa == FreePagesAllocator::INVALID_ALLOC_BASE ||
        error_kurd(kurd)) {
        pr_err("[netdev] r8169 fw: buffer alloc failed\n");
        vfs_file_put(f);
        vfs_view_put(view);
        return false;
    }

    auto* buf = reinterpret_cast<uint8_t*>(
        static_cast<uintptr_t>(PHYACC_VA(pa)));
    uint64_t got = 0;
    while (got < size) {
        const int64_t n = vfs_read(f, buf + got, size - got);
        if (n <= 0) {
            pr_err("[netdev] r8169 fw: read failed at %lu/%lu rc=%ld\n",
                   static_cast<unsigned long>(got),
                   static_cast<unsigned long>(size),
                   static_cast<long>(n));
            (void)FreePagesAllocator::free(pa, alloc_bytes, true);
            vfs_file_put(f);
            vfs_view_put(view);
            return false;
        }
        got += static_cast<uint64_t>(n);
    }
    vfs_file_put(f);
    vfs_view_put(view);

    out->data = buf;
    out->bytes = static_cast<uint32_t>(size);
    *out_pa = pa;
    *out_alloc_bytes = alloc_bytes;
    pr_info("[netdev] r8169 fw: bytes=%u\n", static_cast<unsigned>(out->bytes));
    return true;
}

void r8169_free_firmware(phyaddr_t pa, uint64_t alloc_bytes)
{
    if (pa != 0 && alloc_bytes != 0)
        (void)FreePagesAllocator::free(pa, alloc_bytes, true);
}

net::device* bring_up_e1000e()
{
    if (g_e1000e_built)
        return (g_e1000e != nullptr && g_e1000e->ready()) ? g_e1000e : nullptr;

    scan_ctx ctx{};
    pcie_cfg::enumerate(scan_e1000e_cb, &ctx);
    if (ctx.count == 0) {
        pr_err("[netdev] e1000e: no 82574-family controller (class 02/00)\n");
        return nullptr;
    }
    if (ctx.count > 1)
        pr_info("[netdev] e1000e: %u controllers, using first bdf=%02x:%02x.%x\n",
                static_cast<unsigned>(ctx.count), static_cast<unsigned>(ctx.first.bus),
                static_cast<unsigned>(ctx.first.dev),
                static_cast<unsigned>(ctx.first.func));

    g_e1000e = ::new (static_cast<void*>(g_e1000e_storage))
        e1000e_device_v1_t(ctx.first);
    g_e1000e_built = true;

    const loc_code_t rc = g_e1000e->probe();
    if (rc != 0) {
        pr_err("[netdev] e1000e: probe failed rc=0x%lx phase=%u\n",
               static_cast<unsigned long>(rc),
               static_cast<unsigned>(g_e1000e->phase()));
        return nullptr;
    }
    if (!g_e1000e->ready()) {
        pr_err("[netdev] e1000e: probe returned but not ready\n");
        return nullptr;
    }
    return g_e1000e;
}

net::device* bring_up_r8169()
{
    if (g_r8169_built)
        return (g_r8169 != nullptr && g_r8169->ready()) ? g_r8169 : nullptr;

    scan_ctx ctx{};
    pcie_cfg::enumerate(scan_r8169_cb, &ctx);
    if (ctx.count == 0) {
        pr_err("[netdev] r8169: no 10ec:8168 controller (class 02/00)\n");
        return nullptr;
    }
    if (ctx.count > 1)
        pr_info("[netdev] r8169: %u controllers, using first bdf=%02x:%02x.%x\n",
                static_cast<unsigned>(ctx.count), static_cast<unsigned>(ctx.first.bus),
                static_cast<unsigned>(ctx.first.dev),
                static_cast<unsigned>(ctx.first.func));

    r8169_blob_desc fw{};
    phyaddr_t fw_pa = 0;
    uint64_t fw_alloc_bytes = 0;
    if (!r8169_lookup_firmware(&fw, &fw_pa, &fw_alloc_bytes))
        return nullptr;

    g_r8169 = ::new (static_cast<void*>(g_r8169_storage))
        r8169_device_v1_t(ctx.first);
    g_r8169_built = true;

    const loc_code_t rc = g_r8169->online(&fw);
    r8169_free_firmware(fw_pa, fw_alloc_bytes);
    if (rc != 0) {
        pr_err("[netdev] r8169: online failed rc=0x%lx phase=%u\n",
               static_cast<unsigned long>(rc),
               static_cast<unsigned>(g_r8169->phase()));
        return nullptr;
    }
    if (!g_r8169->ready()) {
        pr_err("[netdev] r8169: online returned but not ready\n");
        return nullptr;
    }
    return g_r8169;
}

}  // namespace

net::device* bring_up(const char* driver)
{
    net::device* dev = nullptr;
    if (streq(driver, kE1000e))
        dev = bring_up_e1000e();
    else if (streq(driver, kR8169))
        dev = bring_up_r8169();
    else {
        pr_err("[netdev] unknown driver '%s' (want e1000e / r8169)\n",
               driver != nullptr ? driver : "(null)");
        return nullptr;
    }

    if (dev == nullptr)
        return nullptr;

    g_claimed_dev = dev;
    g_claimed_driver = streq(driver, kR8169) ? kR8169 : kE1000e;
    pr_info("[netdev] %s: up, link=%u speed=%u fd=%u\n", dev->name(),
            dev->link_up() ? 1u : 0u, static_cast<unsigned>(dev->link_speed_mbps()),
            dev->link_full_duplex() ? 1u : 0u);
    return dev;
}

bool claimed(const char* driver)
{
    return g_claimed_dev != nullptr && g_claimed_driver != nullptr &&
           streq(driver, g_claimed_driver);
}

void release(const char* driver)
{
    // 只清占用标记：设备对象与硬件状态归驱动自己，前端不 offline、不
    // 析构静态实例（两个驱动都要求对象活得比前端久）。
    if (g_claimed_dev != nullptr && g_claimed_driver != nullptr &&
        streq(driver, g_claimed_driver)) {
        g_claimed_dev = nullptr;
        g_claimed_driver = nullptr;
    }
}

}  // namespace netdev
