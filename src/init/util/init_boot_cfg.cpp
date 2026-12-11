/**
 * init_boot_cfg.cpp — init.elf 侧装载 /boot.cfg.blob（boot_cfg_blob v1）
 *
 * 设计边界（去中心化后，见 Docs/boot_cfg_decentralize_draft.md）：
 *   · 线格式 / 校验 / 解析只认 abi/boot_cfg_blob.h + boot_blob_praser；
 *     本文件不登记键表、不定义线格式、不做统一落地。
 *   · 本文件只做两件事：
 *       ① Phase 2.5 把 blob 解包到专属物理页（三端唯一事实源，交接给 bbs）；
 *       ② 构造并发布一份已校验只读视图 init_boot_cfg_view()。
 *   · 具体旋钮由各消费点现场用 knob_* 取（leave_with_log.cpp 等），默认值就地。
 *     本文件只额外消费 init.uart / init.log.gop 去设置 printk 后端。
 *   · 任何损坏（校验和 / 语法 / 类型）都只让视图为空或丢该键，绝不 init_fatal。
 */
#include "init/util/init_boot_cfg.h"

#include "abi/boot_cfg_blob.h"
#include "boot/boot_cfg_view.h"                 // knob_bool（去中心化取值助手）
#include "boot_blob_praser.hpp"                 // prase_status / blob_praser（只读视图）
#include "initramfs/fs_format.h"
#include "init/initramfs_lookup.h"
#include "init/kernel_mmu.h"                    // init 世界的 PHYACC_VA
#include "init/page_allocator_v2.h"             // free_ram_explore / pages_set
#include "init/util/printk.h"
#include "util/OS_utils.h"                      // memmove / ksetmem_8 / align_up

#include <new>                                  // placement new

uint64_t   g_init_boot_cfg_pa = 0;               // 解包区物理基址（0 = 未提供）
uint32_t   g_init_boot_cfg_size = 0;             // 实际字节数（不是页大小）

namespace {

// 已校验只读视图的对象存储（.bss 生内存；宪法 §3.4 禁全局 C++ 构造函数）。
// 构造在单线程解包点、发布在构造之后——见 boot_blob_praser.hpp 并发契约。
alignas(blob_praser) uint8_t g_cfg_store[sizeof(blob_praser)];
const blob_praser*          g_cfg_view = nullptr;

}  // namespace

const blob_praser* init_boot_cfg_view()
{
    return g_cfg_view;
}

uint32_t init_boot_cfg_load(const initramfs_header* ramfs_va)
{
    g_init_boot_cfg_pa = 0;
    g_init_boot_cfg_size = 0;

    if (ramfs_va == nullptr) {
        return 0;
    }

    uint64_t cfg_sz = 0;
    const uint64_t cfg_va =
        initramfs_lookup(ramfs_va, "/boot.cfg.blob", &cfg_sz);
    if (cfg_va == 0 || cfg_sz == 0) {
        // 缺失是正常状态（老镜像 / 只想跑默认值），不报警。
        return 0;
    }

    // 结构上限：先挡明显异常的文件，再按真实 size 分配。
    if (cfg_sz > BOOT_CFG_BLOB_MAX_BYTES) {
        init_printk("boot.cfg: /boot.cfg.blob too large (%lu > %u), "
                    "keep defaults",
                    (unsigned long)cfg_sz, (unsigned)BOOT_CFG_BLOB_MAX_BYTES);
        return 0;
    }

    // ── Phase 2.5 解包：按实际字节数动态分配，作为三端唯一事实源 ──
    // 不在 initramfs 原地读：文件首尾相接，固定上限会越过文件边界。
    const uint64_t npg   = (cfg_sz + 0xFFF) >> 12;
    const uint64_t frame = page_allocator_v2::free_ram_explore(npg, 12);
    if (frame == 0 ||
        page_allocator_v2::pages_set({frame, npg << 12},
                                     page_state_t::panic_property) != 0) {
        init_printk("boot.cfg: unpack alloc failed (size=%lu pages=%lu), "
                    "keep defaults",
                    (unsigned long)cfg_sz, (unsigned long)npg);
        return 0;
    }

    char* const dst = reinterpret_cast<char*>(PHYACC_VA(frame));
    memmove(dst, reinterpret_cast<void*>(cfg_va), cfg_sz);
    // 只暴露真实文件长度：末页剩余字节清零，不把上一任页内容带进三端。
    ksetmem_8(reinterpret_cast<void*>(PHYACC_VA(frame + cfg_sz)), 0,
              (npg << 12) - cfg_sz);

    g_init_boot_cfg_pa   = frame;
    g_init_boot_cfg_size = static_cast<uint32_t>(cfg_sz);
    init_printk("boot.cfg: unpack pa=0x%lx size=%lu pages=%lu",
                (unsigned long)frame, (unsigned long)cfg_sz,
                (unsigned long)npg);

    // 构造常驻只读视图，供后续去中心化消费点现场查询。
    // 构造落在这个单线程解包点，构造期「整文件趟雷 #PF」就在这里发生。
    // 先做 file_bytes 越界检查，避免构造期越界读。
    if (g_cfg_view == nullptr) {
        const auto* hdr = reinterpret_cast<const boot_cfg_blob_header*>(dst);
        if (hdr->file_bytes >= sizeof(boot_cfg_blob_header) &&
            hdr->file_bytes <= g_init_boot_cfg_size) {
            int rc = 0;
            g_cfg_view = new (g_cfg_store) blob_praser(hdr, &rc);
        }
    }

    // init_printk 的 UART / GOP 后端都是【运行期】开关：有键则按值覆盖，
    // 无键则保持 printk 模块自己的编译期初值（INIT_LOG_UART / INIT_LOG_GOP）。
    bool uart_on = false;
    if (knob_bool(g_cfg_view, "init.uart", &uart_on))
        init_printk_set_uart(uart_on);
    bool gop_on = false;
    if (knob_bool(g_cfg_view, "init.log.gop", &gop_on))
        init_printk_set_gop(gop_on);

    return (g_cfg_view != nullptr && g_cfg_view->ok()) ? 1u : 0u;
}
