#include "init/util/textConsole.h"
#include "arch/x86_64/core_hardwares/primitive_gop.h"
#include "shell/shell_screen.h"
#include "unifont_embed.h"
#include <stddef.h>

// -nostdlib 下不引 <new>；placement new 实现在 src/init/init_heap_new.cpp。
void* operator new(size_t, void* p) noexcept;

// ════════════════════════════════════════════════════════════════
// init_textconsole.cpp — init.elf 的 GOP 文本后端
//
// 不再自带字模表与逐像素渲染器：字形来自构建期 .incbin 的 unifont
// plane0 blob，文本布局/UTF-8/滚动复用 kernel.elf 与 panic.elf 同一份
// shell_screen_t，像素落地复用 RawFB_t。与 src/panic/backend_screen.cpp
// 同构（panic 侧从 bbs 物理页取字库，init 侧直接引用本镜像的 blob）。
// ════════════════════════════════════════════════════════════════

namespace {

// RawFB_t 有成员函数但无默认构造，且禁全局 C++ 构造：静态存储 + placement new。
alignas(RawFB_t) unsigned char g_fb_storage[sizeof(RawFB_t)];

// 颜色通道顺序适配：EFI BGR 与 0xAARRGGBB 同序；RGB 要换 R/B。
uint32_t adapt_color(uint32_t c, uint32_t format)
{
    if (format == 0) {   // PixelRedGreenBlueReserved8BitPerColor
        return (c & 0xFF00FF00u) | ((c & 0x000000FFu) << 16) |
               ((c >> 16) & 0x000000FFu);
    }
    return c;
}

}  // namespace

shell_screen_t* init_textconsole::screen = nullptr;
Vec2i init_textconsole::cursor = {0, 0};
uint32_t init_textconsole::font_color = 0;
uint32_t init_textconsole::background_color = 0;
bool init_textconsole::ready = false;

bool init_textconsole::Init(
    const GlobalBasicGraphicInfoType* metainf,
    uintptr_t fb_vaddr,
    uint32_t font_color_param,
    uint32_t background_color_param
)
{
    if (ready) {
        return false;
    }
    if (metainf == nullptr || fb_vaddr == 0) {
        return false;
    }
    if (metainf->FrameBufferBase == 0 || metainf->FrameBufferSize == 0 ||
        metainf->horizentalResolution == 0 || metainf->verticalResolution == 0 ||
        metainf->PixelsPerScanLine < metainf->horizentalResolution) {
        return false;
    }
    // 与 panic backend_screen 一致：只支持两种逐像素可写格式（BGR/RGB），
    // BitMask/BltOnly 不猜掩码。
    if (metainf->pixelFormat > 1u) {
        return false;
    }

    // 固件报的 FrameBufferSize 可能小于全屏所需：按它截高度，避免越界写。
    const uint64_t stride = (uint64_t)metainf->PixelsPerScanLine * 4u;
    uint32_t usable_h = metainf->verticalResolution;
    if (metainf->FrameBufferSize < stride * usable_h) {
        usable_h = (uint32_t)(metainf->FrameBufferSize / stride);
        if (usable_h == 0) {
            return false;
        }
    }

    RawFB_t::Info info = {};
    info.width        = metainf->horizentalResolution;
    info.height       = usable_h;
    info.pitch_pixels = metainf->PixelsPerScanLine;
    info.format       = metainf->pixelFormat;
    info.fb_paddr     = (uintptr_t)metainf->FrameBufferBase;
    info.fb_vaddr     = fb_vaddr;

    RawFB_t* fb = new (g_fb_storage) RawFB_t(&info);
    const uint32_t fg = adapt_color(font_color_param, metainf->pixelFormat);
    const uint32_t bg = adapt_color(background_color_param, metainf->pixelFormat);

    unicode_codepoint_idx_bitmaps_font_t fnt = {};
    fnt.height                    = UNIFONT_CELL_H;
    fnt.plane_choose              = 0;
    fnt.font_bitmaps              = const_cast<uint8_t*>(unifont_plane0);
    fnt.full_or_half_width_bitmap = const_cast<uint8_t*>(unifont_width);

    shell_screen_cfg_t cfg = {};
    cfg.front_end    = fb;
    cfg.plane0_fonts = fnt;

    screen = new shell_screen_t(cfg, fg, bg);
    if (screen == nullptr || screen->get_cell_width() == 0 ||
        screen->get_cell_height() == 0) {
        screen = nullptr;
        return false;
    }

    font_color = fg;
    background_color = bg;
    cursor = {0, 0};
    ready = true;   // 构造已完成整屏底色清屏

    return true;
}

bool init_textconsole::Ready()
{
    return ready;
}

void init_textconsole::PutChar(char ch)
{
    if (!ready || screen == nullptr) return;
    cursor = screen->print(cursor, &ch, 1, font_color, background_color, true);
}

void init_textconsole::PutString(const char* s, uint64_t len)
{
    if (!ready || screen == nullptr || s == nullptr || len == 0) return;
    cursor = screen->print(cursor, s, (size_t)len, font_color, background_color, true);
}

void init_textconsole::Clear()
{
    if (!ready || screen == nullptr) return;
    screen->clear_screen(background_color);
    cursor = {0, 0};
}
