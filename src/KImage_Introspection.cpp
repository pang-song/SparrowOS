#include "abi/base_types.h"
#include "KImage_Introspection.h"
#include "abi/asset_names.h"
#include "boot/asset_view.h"
#include "log/init_printk.h"

vm_interval running_code;
vm_interval running_rodata;
vm_interval running_data;
vm_interval running_bss;

// kernel 自身身份：init 在 Phase 3a 从借用的 kernel.elf 文件映像里抄出
// NT_GNU_BUILD_ID + 四段源字节 FNV-1a，经资产树交接；这里拷进 .bss 长期持有。
//
// 为什么必须拷一份而不是长期持有资产视图里的指针：
//   · 资产视图指向信息包，包页虽常驻，但 panic 世界读不到它 —— panic 只认
//     bbs / 物理窗；而 .bss 随 kintervals[BSS] 一定在转储里。
// 于是"离线工具问这份 dump 是哪个 kernel.elf 跑出来的"有一条直读路径：
// 符号名 g_kernel_identity。
kernel_identity_t g_kernel_identity{};

namespace {

/// 打印 build_id（16 进制小写）。没有就打印占位，不留空行歧义。
void print_kernel_identity(const kernel_identity_t& id)
{
    char hex[2 * KERNEL_BUILD_ID_MAX + 1];
    static const char k_digits[] = "0123456789abcdef";
    const u32 n = (id.build_id_len > KERNEL_BUILD_ID_MAX) ? KERNEL_BUILD_ID_MAX
                                                               : id.build_id_len;
    for (u32 i = 0; i < n; ++i) {
        hex[2 * i]     = k_digits[(id.build_id[i] >> 4) & 0xF];
        hex[2 * i + 1] = k_digits[id.build_id[i] & 0xF];
    }
    hex[2 * n] = '\0';
    init_printk("[self_introspection] kernel identity: build_id=%s segs=%u/4 image_bytes=0x%lx",
                (n != 0) ? hex : "(none)",
                (unsigned)__builtin_popcount(id.seg_hash_mask),
                (unsigned long)id.image_bytes);
}

} // namespace

void self_introspection_init()
{
    const asset_view_entry* tmp;
    tmp=asset_find(asset_names::kernel_code);
    running_code=*(const vm_interval*)tmp->data;
    tmp=asset_find(asset_names::kernel_bss);
    running_bss=*(const vm_interval*)tmp->data;
    tmp=asset_find(asset_names::kernel_data);
    running_data=*(const vm_interval*)tmp->data;
    tmp=asset_find(asset_names::kernel_rodata);
    running_rodata=*(const vm_interval*)tmp->data;

    // ── kernel 身份认领 ──
    // 资产视图只读、无 deal；这里仍把身份拷进 .bss（g_kernel_identity），
    // 因为 panic 世界只认 bbs / 物理窗，读不到信息包。
    const asset_view_entry* id = asset_find(asset_names::kernel_build_id_struct);
    if (id == nullptr || id->data == nullptr ||
        id->desc_size != sizeof(kernel_identity_t) ||
        !kernel_identity_is_usable(static_cast<const kernel_identity_t*>(id->data))) {
        // init 没交接 / 尺寸或版本不符：保持 g_kernel_identity 全零，
        // kernel_identity_known() 为 false，所有消费方按"未知"处理。
        init_printk("[self_introspection] kernel identity: absent (init handoff missing)");
        return;
    }
    g_kernel_identity = *static_cast<const kernel_identity_t*>(id->data);
    print_kernel_identity(g_kernel_identity);
}

phyaddr_t get_phyaddr_for_Kbss(vaddr_t vaddr)
{
    if(running_bss.vaddr_belong(vaddr)){
        return running_bss.pbase()+(vaddr-running_bss.vbase());
    }else{
        return ~0ull;
    };
}
