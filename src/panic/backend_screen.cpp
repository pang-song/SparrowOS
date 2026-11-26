#include "panic/panic_backends.h"
#include "panic/panic_printk.h"
#include "panic/panic_heap.h"
#include "abi/panic_v2.h"

#include "arch/x86_64/core_hardwares/primitive_gop.h"   // RawFB_t 完整类型
#include "shell/shell_screen.h"                         // shell_screen_t（本后端直接复用）
#include "unifont_embed.h"                              // UNIFONT_* 布局契约（与 init 同一份）

#include <stddef.h>
#include <stdint.h>

// ════════════════════════════════════════════════════════════════
// backend_screen.cpp — panic 世界的 GOP 文本后端
//
// 设计边界（刻意窄）：
//  · 不自己写渲染器：文本前端整块复用 kernel 的 shell_screen_t（UTF-8 解码、
//    全/半角步进、滚动重绘、头部区冻结都在它里面，host 测试已经验收过）；
//    像素落地复用 RawFB_t（pitch/裁剪/填充都在它里面）。
//  · 本文件只做三件事：把 bbs 的几何/字库/账本拼成 RawFB_t::Info + 字体
//    描述、画两行头部、把 sink 挂到 panic_log。
//  · 地址一律 `vbase + PA`：与 panic_main 读 bbs 自己用的是同一条表达式。
//    字库两块是 kernel.elf .rodata 的物理页（init 已恒等映射进 panic_table），
//    这里只借不拷。
//  · 颜色是 BGRA8888 dword（shell_screen 契约）；帧缓冲若是 RGBR 顺序则换 R/B。
// ════════════════════════════════════════════════════════════════

namespace {

// 头部区行数：行 0 = 标题，行 1 = 常驻状态（转储进度用），正文从行 2 起滚。
constexpr uint32_t kHeadRows = 2;

// 配色（0xAARRGGBB）：暗底浅字，投影/拍屏都还能读。
constexpr uint32_t kFgColor = 0x00E6E6E6;
constexpr uint32_t kBgColor = 0x00101820;

// RawFB_t 有成员函数但没有默认构造，且 panic 世界禁全局 C++ 构造：
// 用静态存储 + placement new 出生（与 kernel 里 UEFI_inherited_gop_fb 同构）。
alignas(RawFB_t) unsigned char g_fb_storage[sizeof(RawFB_t)];
RawFB_t* g_fb = nullptr;

shell_screen_t* g_screen = nullptr;   // 从 panic arena 分配（无堆世界的唯一出口）
Vec2i           g_cursor = {0, 0};
uint32_t        g_fg = 0;
uint32_t        g_bg = 0;

uint32_t popcount8(uint8_t v)
{
    uint32_t n = 0;
    for (; v != 0; v &= (uint8_t)(v - 1)) ++n;
    return n;
}

// 颜色通道顺序适配：EFI 的 BGRR 与我们的 0xAARRGGBB 天然同序；RGBR 要换 R/B。
uint32_t adapt_color(uint32_t c, uint32_t format)
{
    if (format == 0) {   // PixelRedGreenBlueReserved8BitPerColor
        return (c & 0xFF00FF00u) | ((c & 0x000000FFu) << 16) |
               ((c >> 16) & 0x000000FFu);
    }
    return c;
}

// 字库结构探针：符号指错位置、块被截断、全/半角位图拿错，都会在这里露馅。
// 只查三条最便宜、最不可能撞巧的：
//   · 空格 (U+0020) 全零；
//   · 'A' 的置位数像一张字（不是全零 / 全满）；
//   · 宽度位图里 'A' 是半角、U+4E2D（"中"）是全角。
bool font_plausible(const uint8_t* bitmaps, const uint8_t* width_bitmap)
{
    if (bitmaps == nullptr || width_bitmap == nullptr) return false;

    const uint32_t row_bytes = UNIFONT_CELL_H / 8u;
    const uint32_t cell_bytes = UNIFONT_CELL_H * row_bytes;

    const uint8_t* space = bitmaps + (uint64_t)0x20u * cell_bytes;
    for (uint32_t i = 0; i < cell_bytes; ++i) {
        if (space[i] != 0) return false;
    }

    const uint8_t* glyph_a = bitmaps + (uint64_t)0x41u * cell_bytes;
    uint32_t bits = 0;
    for (uint32_t i = 0; i < cell_bytes; ++i) bits += popcount8(glyph_a[i]);
    if (bits < 16 || bits > 128) return false;

    auto is_wide = [width_bitmap](uint32_t cp) {
        return ((width_bitmap[cp >> 3] >> (7 - (cp & 7))) & 1u) != 0;
    };
    if (is_wide(0x41u)) return false;      // 'A' 必须半角
    if (!is_wide(0x4E2Du)) return false;   // '中' 必须全角

    return true;
}

// panic_log sink：整行字节 → 文本前端（\n / 折行 / 滚动都由 shell_screen 管）。
void screen_sink(const char* buf, uint64_t len)
{
    if (g_screen == nullptr || buf == nullptr || len == 0) return;
    g_cursor = g_screen->print(g_cursor, buf, len, g_fg, g_bg, true);
}

// 头部区直写（scroll=false → 纵坐标冻结，永不被正文滚动带走）。
void put_header_line(int row, const char* s, uint64_t len)
{
    if (g_screen == nullptr) return;
    g_screen->print(Vec2i{0, row}, s, len, g_fg, g_bg, false);
}

}  // namespace

// panic 世界的 placement new（-nostdlib，不引 <new>）。
void* operator new(size_t, void* p) noexcept { return p; }

bool panic_screen_backend_attach(const panic_bbs_t* bbs, uint64_t vbase)
{
    if (bbs == nullptr) return false;

    const bootinfo_graphic_info_t& scr = bbs->screen;
    if (bbs->gop.npages == 0 || scr.FrameBufferBase == 0 ||
        scr.horizentalResolution == 0 || scr.verticalResolution == 0 ||
        scr.PixelsPerScanLine < scr.horizentalResolution) {
        return false;
    }
    // 只支持两种逐像素可写的格式；BitMask(2)/BltOnly(3) 直接放弃，
    // 不猜掩码（猜错就是把整屏涂成噪点，比没有字更糟）。
    if (scr.pixelFormat > 1u) return false;

    if (bbs->kernel_dot_matrix_base == 0 ||
        bbs->kernel_dot_matrix_width_base == 0) {
        return false;
    }
    const auto* bitmaps =
        reinterpret_cast<const uint8_t*>(vbase + bbs->kernel_dot_matrix_base);
    const auto* width_bitmap =
        reinterpret_cast<const uint8_t*>(vbase + bbs->kernel_dot_matrix_width_base);
    if (!font_plausible(bitmaps, width_bitmap)) return false;

    // 几何：列按半角格算（H/2 像素），行按 H 像素算。
    const uint32_t cols = scr.horizentalResolution / (UNIFONT_CELL_H / 2u);
    const uint32_t rows = scr.verticalResolution / UNIFONT_CELL_H;
    if (cols == 0 || rows == 0) return false;

    // cell_matrix 从 panic 世界的全局堆出（panic_heap，128 MiB 数据面）。
    // 大小完全由 GOP 分辨率推出：cols × rows × 每格预留字节。
    // 先做预算闸门：装不下就整屏放弃（串口继续）——不在崩溃现场二次规划，
    // 也绝不让 new 走到 OOM halt。余量覆盖 init_heap 单次分配的
    // data_meta(8B) + canary 对齐补齐（≤ 8B）。
    if ((bbs->mem_view_flags & PANIC_MEM_VIEW_LOW_WINDOW) == 0 ||
        bbs->dram_top == 0) {
        return false;   // 物理访问窗没就绪 = 分配出来的页不可写
    }
    const uint64_t matrix_bytes = (uint64_t)cols * rows *
                                  SHELL_SCREEN_CELL_BYTES_RESERVED;
    if (panic_heap_free_bytes() < matrix_bytes + 64) return false;

    RawFB_t::Info info = {};
    info.width        = scr.horizentalResolution;
    info.height       = rows * UNIFONT_CELL_H;   // 装不下的部分不归控制台
    info.pitch_pixels = scr.PixelsPerScanLine;
    info.format       = scr.pixelFormat;
    info.fb_paddr     = (uintptr_t)scr.FrameBufferBase;
    info.fb_vaddr     = (uintptr_t)(vbase + bbs->gop.pbase());

    g_fb = new (g_fb_storage) RawFB_t(&info);
    g_fg = adapt_color(kFgColor, scr.pixelFormat);
    g_bg = adapt_color(kBgColor, scr.pixelFormat);

    unicode_codepoint_idx_bitmaps_font_t fnt = {};
    fnt.height                    = UNIFONT_CELL_H;
    fnt.plane_choose              = 0;           // 只支持 plane 0（4 字节 UTF-8 前恒 0）
    fnt.font_bitmaps              = const_cast<uint8_t*>(bitmaps);
    fnt.full_or_half_width_bitmap = const_cast<uint8_t*>(width_bitmap);

    shell_screen_cfg_t cfg = {};
    cfg.front_end     = g_fb;
    cfg.plane0_fonts  = fnt;

    // cell_matrix 从 panic 堆出（预算已在上面闸过，这里不应失败 —— 
    // 失败就整块放弃：new 内部会打日志并停住，不会返回 nullptr）。
    g_screen = new shell_screen_t(cfg, g_fg, g_bg);
    if (g_screen == nullptr || g_screen->get_cell_width() == 0 ||
        g_screen->get_cell_height() == 0) {
        return false;
    }

    // 头部 2 行固定 + 整屏清零（不信任 kernel 留下的任何像素）。
    g_screen->head_line_idx_update((uint16_t)kHeadRows, g_fg, g_bg);
    g_cursor = Vec2i{0, (int)kHeadRows};

    static const char kTitle[]  = "SPARROWOS PANIC";
    static const char kStatus[] = "screen online -> shell_screen (UTF-8)";
    put_header_line(0, kTitle, sizeof(kTitle) - 1);
    put_header_line(1, kStatus, sizeof(kStatus) - 1);

    panic_log::attach(screen_sink);
    return true;
}
