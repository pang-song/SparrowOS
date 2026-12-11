#pragma once
#include <stdint.h>
#include "abi/boot.h"
#include "abi/asset_route.h"
#include "abi/src_loc.h"
#include "memory/memory_base.h"

// ════════════════════════════════════════════════════════════════
// info_pkg_view — v2 信息包"只读视图"（偏移式 → 有界访问器）
//
// 与旧的 link_init_to_kernel_header（原地把 offset 改写成指针）不同：
// 本视图**不改写包内容**，只保存包基址和长度，按 offset 现场计算地址。
// 参考 boot.cfg_blob 的消费模型：一次校验 → const 视图 → 现场读取。
//
// 包的生命周期：init 把包页登记为 page_state_t::transfer_package，
// 该状态不是 free，kernel 侧 FreePagesAllocator 永不再分配；因此包
// 在整机生命周期内常驻，视图指向包内的 name/data 无需拷贝。
//
// 语义边界：
//   - 只做地址计算，不分配、不拷贝、不改写数据
//   - 校验：magic、self_pages_count、三个顶层 offset 与长度均落在包内
//   - properties[] 内每条 name/data 的细校验由 asset_view_init 完成
//     （需要字符串 NUL 与 desc blob 大小，属于资产层语义）
// ════════════════════════════════════════════════════════════════

struct info_pkg_view {
    const init_to_kernel_header_v2* hdr;   // 包基址（也是 header）
    const uint8_t*                  base;  // = reinterpret_cast<const uint8_t*>(hdr)
    uint64_t                        bytes; // = self_pages_count * 4096

    // 有界访问器：仅在 info_pkg_validate 成功后可用。
    const phymem_segment*        phymem_segments() const;
    const free_seg_descriptor_t* free_segs()       const;
    const asset_entry_t*         properties()      const;
};

// 原地校验包（不改写），成功返回 true 并填充 view。
//   pkg — 包在 kernel 侧可访问的线性基址（exec_env_prepare 的 arg0）
// 失败（magic / 页数 / offset 越界 / 乘法溢出）返回 false。
bool info_pkg_validate(const init_to_kernel_header_v2* pkg, info_pkg_view* out);
