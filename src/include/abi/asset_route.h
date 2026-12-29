#pragma once
#include "abi/base_types.h"
#include "memory/memory_base.h"
#include "abi/boot.h"
// ════════════════════════════════════════════════════════════════
// asset_route — 多arg name 的 arg1 路由表（纯数据字典，init/kernel 两世界共用）
//
// 多arg 语法："<arg0> <arg1> <arg2...>"
//   arg0 = 资产本名 → 红黑树键（锚点）
//   arg1 = void* 解释类型 → 查本表得 asset_kind / desc_size
//   arg2+ = 由 arg1 类型自行定义
//
// 路由表只决定"解释类型"（kind / desc_size）；具体解释逻辑留在各消费模块
// 按 kind 自处理——避免 abi 头反向依赖模块实现。
//
// ⚠ 单一来源：路由解析【只此通用表】。历史上曾有 arch 专属补充表（arch/x86_64/
//   abi/asset_route.h）给 arch 类型（如 "gop"）在表里写死 desc_size，属放行捷径；
//   已删除：arch 专属类型改走通用 "blob <size>"（尺寸随名字显式携带），abi 层不再
//   反向依赖 arch 类型。
//
// inline constexpr 数组：编译期常量，零运行时构造（不违反无全局构造纪律），
// 跨 TU ODR 安全，落在 .rodata。
// ════════════════════════════════════════════════════════════════

enum asset_kind : u8 {
    ASSET_KIND_MEM_INTERVAL = 0,   // data → vm_interval
    ASSET_KIND_MOVABLE_FILE = 1,   // data → movable_file_entry_t
    ASSET_KIND_PHYMEM_BLOB  = 2,   // data → 裸 blob（大小看后续 arg）
    ASSET_KIND_ARCH         = 3,   // 架构复合（GS/hdstacks 等）
    ASSET_KIND_SCALAR       = 4,   // data → uint64 标量
    ASSET_KIND_PINTERVAL    = 5,   // data → p_interval（物理区间：ppn<<12 + 0 即资产本体；hd_stacks 用）
};
struct asset_entry_t {          // 是init.elf,kernel.elf以及中间transfer_pages共用的资产格式，虽然都是指针，在init.elf是物理指针，在transfer_pages存放的是偏移量，不过可以“链接”，也就是根据那个下面的基址重算后的可访问虚拟地址进行访问，kernel.elf处是内核虚拟地址
    char*     name;            //多arg语法，arg0是资产本名，arg1是void*解释类型，由一张专用的路由表决定，后续arg自定 
    void*     data;
};
struct asset_route_entry_t {
    const char* type_name;    // 多arg name 的 arg1
    u8     kind;
    u16    desc_size;    // 该类型 desc blob 字节数（包内重定位/校验用）
};

inline constexpr asset_route_entry_t asset_route_table[] = {
    { "mem",     ASSET_KIND_MEM_INTERVAL, sizeof(vm_interval) },
    { "movable", ASSET_KIND_MOVABLE_FILE, sizeof(movable_file_entry_t) },
    { "blob",    ASSET_KIND_PHYMEM_BLOB,  0 },
    { "arch",    ASSET_KIND_ARCH,         0 },
    { "scalar",  ASSET_KIND_SCALAR,       sizeof(u64) },
    { "pint",    ASSET_KIND_PINTERVAL,    sizeof(p_interval) },
};

inline constexpr u32 asset_route_table_count() {
    return sizeof(asset_route_table) / sizeof(asset_route_table[0]);
}

// arg1 与类型名精确匹配（token 级，不带空格；arg1_len = 首个空格前长度）
inline bool asset_route_token_match(const char* arg1, u64 arg1_len, const char* type_name) {
    u64 tl = 0;
    while (type_name[tl]) ++tl;
    if (tl != arg1_len) return false;
    for (u64 k = 0; k < arg1_len; ++k)
        if (arg1[k] != type_name[k]) return false;
    return true;
}

// arg1（多arg name 首个空格后的 token）→ 路由条目；未命中返回 nullptr
inline const asset_route_entry_t* resolve_asset_route(const char* arg1) {
    if (!arg1) return nullptr;
    u64 l = 0;
    while (arg1[l] && arg1[l] != ' ') ++l;

    for (u32 i = 0; i < asset_route_table_count(); ++i)
        if (asset_route_token_match(arg1, l, asset_route_table[i].type_name))
            return &asset_route_table[i];
    return nullptr;
}
