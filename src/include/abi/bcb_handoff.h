#pragma once
#include <stdint.h>

// ════════════════════════════════════════════════════════════════
// bcb_handoff — init.elf → kernel.elf 的 BCB 位图交接契约
//
// 这是两个世界唯一的字节级契约（KURD-free，两世界都 include）：
//   - init.elf 用独立的纯幼年 BCB 分配器产出此描述数组 + 穿越位图
//   - kernel.elf 用 BuddyControlBlock_foundation 收养（init_from_leaves）
//     并按自己的节奏执行成年仪式（fold_up_from_leaves）
//
// 位图布局（V5，每 BCB 全布局 2·2^N bits）：
//   bit 0                保留（恒 0）
//   [1, 2^N)             非 order0 内部节点 — 1-bit/node，heap 编码
//   [2^N, 2^(N+1))       order0 叶子区        — 1-bit/page，init 写实
//   节点位 1 = 该块整块空闲，0 = 非空闲（与 kernel foundation 一致）
//
// 约定：交接时所有 BCB 的位图都处于幼年态（只叶子区有意义），
//       由 kernel.elf 自行决断每个 BCB 何时成年。
// ════════════════════════════════════════════════════════════════

// ── 布局常量（单一事实源：两世界据此算叶子位偏移/区大小） ──

// 叶子区起点位偏移（= 2^N），页 o 的叶子位 = 该值 + o
constexpr uint64_t bcb_leaf_bit_offset(uint8_t order) { return 1ull << order; }

// 每 BCB 全布局总位数（= 2·2^N）
constexpr uint64_t bcb_region_bits(uint8_t order)     { return 2ull << order; }

// 每 BCB 位图字节数
constexpr uint64_t bcb_region_bytes(uint8_t order)    { return bcb_region_bits(order) >> 3; }

// 叶子区起始字节偏移（= 2^N/8 = 2^(N-3)）
constexpr uint64_t bcb_leaf_byte_offset(uint8_t order){ return bcb_leaf_bit_offset(order) >> 3; }

// ── BCB 描述（唯一 plan 源：init.elf 产出 → kernel.elf 收养） ──

struct bcb_desc_t {
    uint64_t managed_base_phyaddr_base;   // 该 BCB 管理的物理内存基址（span = 2^order 页）
    uint64_t bitmap_region_base_pa;       // 该 BCB 全布局位图区的物理基址（绝对 PA，各自独立分配）
    uint8_t  order;                       // 最大 order（span = 2^order × 4KB）
};
struct bcb_desc_v2_t {
    uint64_t bcb_district_descriptor;   // [0:5]是order[6:11]目前保留，[12:63]是描述物理基址的[12:63],
    // 位图区基址，双世界语义：
    //   init.elf 侧（源 desc，init_bcb_juvenile 产出）：绝对物理基址（UEFI 恒等映射下即访问地址）
    //   packet 内（info_fill 序列化）：重定位为相对 fpa_bitmaps 位图池基址的偏移
    //   kernel 侧：bitmap_va = fpa_bitmaps.vbase() + offset
    uint64_t bitmap_region_base_pa;       // 该 BCB 全布局位图区的位图池内偏移（packet 内语义）
};
