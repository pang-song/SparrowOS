#pragma once
#include <stdint.h>
#include "abi/asset_route.h"
#include "boot/info_pkg_link.h"

// ════════════════════════════════════════════════════════════════
// asset_view — kernel.elf 侧资产"只读视图"（init.elf → kernel.elf handoff）
//
// 定位：输出子系统（kout）的**前驱**——在任何打印能力就绪之前就要被消费。
// 消费模型与 boot.cfg.blob 同构：**一次校验 → const 视图 → 现场读取**。
//
// 与旧 asset_table 的区别（2026-12-11 重写）：
//   - 不再堆分配控制器 / entries[] / valid_bits[]
//   - 不再 pour 深拷贝 name + desc blob
//   - 不再有 PENDING/DEALED 状态机、pending_count、deal()、dispose()
//   - 条目指针直接指向包内（包页状态 transfer_package，终身常驻）
//
// 数据生命周期：
//   init 建包后把 8 页登记为 page_state_t::transfer_package；该状态不是 free，
//   kernel FreePagesAllocator 永不再分配这些页。因此 name/data 指针在整个
//   内核生命周期内有效，消费方无需自拷即可直接读取（但仍建议拷出值使用，
//   避免长期持有包内指针）。
//
// 只读契约：
//   - asset_view_entry::data 是 const void*，消费方不得写入
//   - 视图本身只由 asset_view_init 在 boot 单线程点填充一次
//   - 无堆、无锁、无动态扩容
//
// 全名语法（多arg）："<arg0> <arg1> <arg2...>"
//   arg0 = 资产本名（查找键，字典序由包内 properties 排序保证）
//   arg1 = 解释类型（查 abi/asset_route.h 的唯一通用路由表）
//   arg2+ = 由 arg1 类型自行定义（如 blob 的十六进制字节数）
// ════════════════════════════════════════════════════════════════

// 视图容量上限：当前 asset_names::all[] = 43 条，留一倍余量兜住未来增补。
// 超出即视为生产者/消费者分叉，asset_view_init 返回 false（调用方 boot_halt）。
constexpr uint32_t ASSET_VIEW_CAP = 64;

struct asset_view_entry {
    const char* name;      // 完整多arg 串，指向包内；键 = arg0
    const void* data;      // desc blob，指向包内；只读
    uint8_t     kind;      // asset_kind（init 时按 arg1 路由解析定死）
    uint16_t    desc_size; // data blob 字节数
};

// 一次校验 + 建立只读视图。只能成功调用一次（s_ready 后返回 false）。
// 校验内容：
//   - properties_count ∈ [1, ASSET_VIEW_CAP]
//   - 每条 name 在包内且 NUL 结尾；data + desc_size 在包内
//   - arg1 能解析到路由；desc_size 规则与旧 pour 一致
//   - arg0 两两不同
// 失败时视图保持不可用（asset_find 返回 nullptr）。
bool asset_view_init(const info_pkg_view* pkg);

// 按 arg0（首个空格前的本名）查找。未命中 / 视图未就绪 → nullptr。
// 只读偷看，不消费、不改状态。
const asset_view_entry* asset_find(const char* arg0);

// 视图是否已就绪（asset_view_init 成功）。供需要区分"表不可用"与"条目缺失"
// 的消费方使用；不关心的消费方直接 asset_find 判空即可。
bool asset_view_ready();

// 有效条目总数（未就绪返回 0）。
uint64_t asset_view_count();
