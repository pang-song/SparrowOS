#pragma once
/**
 * vfb.h —— vFB 验收层（RawFB_t 多实例的「名录 + 生命周期」）
 *
 * ════════════════════════════════════════════════════════════════
 * 定位（务必先读，别放错层）：
 *   · 本层【不是】工具层，也【不是】执行层。它是【验收层】：
 *     只负责「造 / 销 / 点名」一块由 RawFB_t 覆盖的普通内存。
 *   · 「谁来画、画什么」= 执行层（ShellScreen）或测试的事。本层概不关心。
 *   · 命名与职责上都与 kshell 的 Screen 前端（shell_screen.h）解耦：
 *     命令一律以 `v` 开头（virtual），不混入真屏前端。
 *
 * 为什么能「伪造」FB（关键洞察，2026-09-23 定）：
 *   RawFB_t 的契约（见 primitive_gop.h / cb0715d）本就把「绘制目标」与
 *   「真屏」解开了 —— 无 static 状态、无 KURD、构造不失败，`_t` 即「可多实例」。
 *   故：一块 FPA 普通内存 + 一个 RawFB_t 实例 = 一个与真屏无关的绘制目标。
 *   屏幕扫不扫描出去，绘制原语（PutPixel/FillRect/Blit）根本不知道。
 *
 * 两个让宿主渲染更便宜的事实（都已在 primitive_gop.cpp 核实）：
 *   ① RawFB_t 从不读 `format` / `fb_paddr` —— 二者纯约定字段；
 *   ② 伪造 FB 的 `pitch_pixels` 可直接 = width（FPA 连续页，无 UEFI 行 padding），
 *      故宿主侧渲染【无需 crop】，只要把 BARX 重排成 RGB 即可。
 *
 * 内存来源：`__wrapped_pgs_valloc / __wrapped_pgs_vfree`（FPA 页 + 内核 VM 映射，
 *   直接返回可写 VA）。见 memory/all_pages_arr.h。
 *
 * 验收怎么发生：宿主经 gdb 直接读全局符号 `g_vfb_roster`（先例：
 *   `g_kshell_v2_ci_mailbox`），按 {fb_vaddr|fb_paddr, w, h, pitch} 把像素读走
 *   → 渲染成 PNG → 人验「画对了没」/ 机验（丢给 vision 模型读屏）。
 * ════════════════════════════════════════════════════════════════
 */
#include <stdint.h>
#include <stddef.h>
#include "abi/os_error_definitions.h"   // KURD_t
#include "memory/memory_base.h"         // page_state_t

class RawFB_t;   // 前向声明：本层只在 .cpp 里碰完整类型（保持命令/宿主侧头轻量）

namespace vfb_cfg
{
constexpr size_t MAX_VFB = 8;    // 名录上限（有界，避开无界堆增长）
constexpr size_t TAG_MAX = 24;   // tag 长度上限（含结尾 '\0'）
}  // namespace vfb_cfg

// ── 策略（叶）：决定一块 vFB 怎么向内存后端要空间 ────────────────
//   「策略树」现为「tag 前缀 → 叶」的静态查表 + 默认叶；只留扩展位，
//   不引入通用框架（遵「不做过度工程化」）。将来需要更细的分配策略
//   （如按用途分流 page_state / 对齐粒度）时，在此表增叶即可。
struct vfb_policy_t
{
    page_state_t state;           // FPA 记账状态（默认 kernel_pinned）
    uint8_t      align_log2;      // FPA 对齐（默认 12 = 页对齐）
    bool         pitch_eq_width;  // pitch 是否 = width（默认 true，无 padding）
};

// 取 tag 对应的策略叶；未命中回落默认叶（永不为 nullptr）。
const vfb_policy_t* vfb_policy_for(const char* tag);

// ── 名录条目（POD 只读快照；供 `vfb list` 与宿主 gdb 直接寻址）────
struct vfb_entry_t
{
    char     tag[vfb_cfg::TAG_MAX];
    uint32_t width;
    uint32_t height;
    uint32_t pitch_pixels;
    uint32_t format;
    uint32_t pages;      // 已分配页数（vfree 用）
    uint8_t  active;     // 1 = 槽位占用
    uint8_t  pad[3];
    uint64_t fb_vaddr;   // 内核可写视图（CPU 绘制入口）
    uint64_t fb_paddr;   // 物理基址（宿主 pmemsave 用；取不到时为 0）
};

// 名录（全局符号，宿主经 gdb/kernel.elf 符号直接寻址）
extern "C" vfb_entry_t g_vfb_roster[vfb_cfg::MAX_VFB];

// ── 生命周期 API（命令层与将来的执行层 / 测试共用）──────────────
// 造：valloc 页 → 出生即全零 → placement-new RawFB_t → 登记名录。
//     返回槽位 id(>=0)；失败返回负值并把一手 KURD 写入 *kurd_out。
//     tag 为空 → 自动赋 "vfb<idx>"。
int      vfb_create(uint32_t w, uint32_t h, const char* tag, KURD_t* kurd_out);
// 销：析构 RawFB_t → vfree → 清条目。tag_or_id 可为 tag 字符串或十进制 id。
KURD_t   vfb_destroy(const char* tag_or_id);
// 取实例指针（供执行层 / 测试往其绘制）；未找到返回 nullptr。
RawFB_t* vfb_at(const char* tag_or_id);

// ── kshell_v2 命令组登记（`vfb` 一条命令 + 后缀分派）────────────
void register_vfb_kshell_v2_commands();
