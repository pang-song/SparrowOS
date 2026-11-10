#pragma once
#include <stdint.h>
#include "memory/memory_base.h"
#include "elf.h"
#include "abi/kernel_identity.h"

// 用 kIMG_self_window（mem_init.cpp 全局）替代内部的 KImage/Kbss
// 初始化后 sg_bss_phdr 缓存 BSS 段程序头指针
void self_introspection_init();
extern "C" phyaddr_t get_phyaddr_for_Kbss(vaddr_t vaddr);

// ── kernel 自身身份（init 经资产 "kernel_build_id_struct blob 0x70" 交接）──
//
// 放 .bss：这个结构体本身随 kintervals[BSS] 进转储，所以"离线工具问
// 这份 dump 是哪个 kernel.elf 跑出来的"有一条不依赖资产表、不依赖 kimg
// 的直读路径（符号名 g_kernel_identity）。
//
// 语义：
//   kernel_identity_is_usable(&g_kernel_identity) == false
//     → init 没交接 / 版本不符：所有字段按"未知"处理，不要拿来比对上号。
//   build_id_len == 0 → 该 kernel.elf 构建时没打 --build-id。
//   seg_hash_mask 的位 i 为 0 → 段 i 是 SHT_NOBITS（.bss），源字节无意义。
extern kernel_identity_t g_kernel_identity;

/// 内核四段在运行期的物理安置（init Phase 3a 经资产表交接；note 的
/// kintervals[] 直接搬这四份）。下标映射见 abi/sparrowos_vmcore.h。
extern vm_interval running_code;
extern vm_interval running_rodata;
extern vm_interval running_data;
extern vm_interval running_bss;

/// init 没交接时的占位（struct_bytes = 0 ⇒ kernel_identity_is_usable 为 false）
inline bool kernel_identity_known() {
    return kernel_identity_is_usable(&g_kernel_identity);
}
