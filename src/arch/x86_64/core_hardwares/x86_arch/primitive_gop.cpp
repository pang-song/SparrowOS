#include "abi/base_types.h"
#include "arch/x86_64/core_hardwares/primitive_gop.h"
#include "util/OS_utils.h"

// 主 FB 指针（出生见 exec_env_prepare::init_output_subsystem）。
RawFB_t* UEFI_inherited_gop_fb = nullptr;

RawFB_t::RawFB_t(Info* metainf) : s_info(*metainf) {}

RawFB_t::~RawFB_t() {}

RawFB_t::Info RawFB_t::GetInfo()
{
    return s_info;
}

void RawFB_t::PutPixelUnsafe(Vec2i pos, u32 color)
{
    if (s_info.fb_vaddr == 0) return;
    u32* base = reinterpret_cast<u32*>(s_info.fb_vaddr);
    base[static_cast<u64>(pos.y) * s_info.pitch_pixels + static_cast<u64>(pos.x)] = color;
}

void RawFB_t::PutPixel(Vec2i pos, u32 color)
{
    if (s_info.fb_vaddr == 0) return;
    if (pos.x < 0 || pos.y < 0) return;
    if (static_cast<u32>(pos.x) >= s_info.width || static_cast<u32>(pos.y) >= s_info.height) return;
    PutPixelUnsafe(pos, color);
}

void RawFB_t::DrawHLine(Vec2i pos, int len, u32 color)
{
    if (s_info.fb_vaddr == 0) return;
    if (pos.y < 0 || static_cast<u32>(pos.y) >= s_info.height) return;
    if (len == 0) return;

    if (len < 0) {
        pos.x -= (len + 1);
        len = -len;
    }

    int x0 = pos.x;
    int x1 = pos.x + len - 1;
    if (x1 < 0 || x0 >= static_cast<int>(s_info.width)) return;

    if (x0 < 0) x0 = 0;
    if (x1 >= static_cast<int>(s_info.width)) x1 = static_cast<int>(s_info.width) - 1;

    u32* base = reinterpret_cast<u32*>(s_info.fb_vaddr);
    u64 row = static_cast<u64>(pos.y) * s_info.pitch_pixels;
    u32* start = base + row + static_cast<u64>(x0);
    u32 count = static_cast<u32>(x1 - x0 + 1);
    u64 color64 = (static_cast<u64>(color) << 32) | color;
    ksetmem_64(start, color64, static_cast<u64>(count) * sizeof(u32));
}

void RawFB_t::DrawVLine(Vec2i pos, int len, u32 color)
{
    if (s_info.fb_vaddr == 0) return;
    if (pos.x < 0 || static_cast<u32>(pos.x) >= s_info.width) return;
    if (len == 0) return;

    if (len < 0) {
        pos.y -= (len + 1);
        len = -len;
    }

    int y0 = pos.y;
    int y1 = pos.y + len - 1;
    if (y1 < 0 || y0 >= static_cast<int>(s_info.height)) return;

    if (y0 < 0) y0 = 0;
    if (y1 >= static_cast<int>(s_info.height)) y1 = static_cast<int>(s_info.height) - 1;

    u32* base = reinterpret_cast<u32*>(s_info.fb_vaddr);
    for (int y = y0; y <= y1; ++y) {
        base[static_cast<u64>(y) * s_info.pitch_pixels + static_cast<u64>(pos.x)] = color;
    }
}

void RawFB_t::FillRect(Vec2i pos, Vec2i size, u32 color)
{
    if (s_info.fb_vaddr == 0) return;
    if (size.x <= 0 || size.y <= 0) return;

    int x0 = pos.x;
    int y0 = pos.y;
    int x1 = pos.x + size.x - 1;
    int y1 = pos.y + size.y - 1;

    if (x1 < 0 || y1 < 0) return;
    if (x0 >= static_cast<int>(s_info.width) || y0 >= static_cast<int>(s_info.height)) return;

    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 >= static_cast<int>(s_info.width)) x1 = static_cast<int>(s_info.width) - 1;
    if (y1 >= static_cast<int>(s_info.height)) y1 = static_cast<int>(s_info.height) - 1;

    const u32 row_len = static_cast<u32>(x1 - x0 + 1);
    u32* base = reinterpret_cast<u32*>(s_info.fb_vaddr);
    u64 color64 = (static_cast<u64>(color) << 32) | color;
    for (int y = y0; y <= y1; ++y) {
        u32* row = base + static_cast<u64>(y) * s_info.pitch_pixels + static_cast<u64>(x0);
        ksetmem_64(row, color64, static_cast<u64>(row_len) * sizeof(u32));
    }
}

void RawFB_t::MoveUp(Vec2i pos, Vec2i size, int dy, u32 fill_color)
{
    if (s_info.fb_vaddr == 0) return;
    if (dy <= 0) return;
    if (size.x <= 0 || size.y <= 0) return;

    int x0 = pos.x;
    int y0 = pos.y;
    int x1 = pos.x + size.x - 1;
    int y1 = pos.y + size.y - 1;

    if (x1 < 0 || y1 < 0) return;
    if (x0 >= static_cast<int>(s_info.width) || y0 >= static_cast<int>(s_info.height)) return;

    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 >= static_cast<int>(s_info.width)) x1 = static_cast<int>(s_info.width) - 1;
    if (y1 >= static_cast<int>(s_info.height)) y1 = static_cast<int>(s_info.height) - 1;

    int height = y1 - y0 + 1;
    if (dy >= height) {
        FillRect({x0, y0}, {x1 - x0 + 1, height}, fill_color);
        return;
    }

    const u32 row_len = static_cast<u32>(x1 - x0 + 1);
    const u64 row_bytes = static_cast<u64>(row_len) * sizeof(u32);
    const u64 pitch_bytes = static_cast<u64>(s_info.pitch_pixels) * sizeof(u32);

    u8* base = reinterpret_cast<u8*>(s_info.fb_vaddr);

    // 从下往上复制，避免数据覆盖问题
    for (int y = 0; y < height - dy; ++y) {
        u8* dst = base + static_cast<u64>(y0 + y) * pitch_bytes + static_cast<u64>(x0) * sizeof(u32);
        u8* src = base + static_cast<u64>(y0 + y + dy) * pitch_bytes + static_cast<u64>(x0) * sizeof(u32);
        memmove(dst, src, row_bytes);
    }

    // 填充底部区域
    u32* fill_base = reinterpret_cast<u32*>(base);
    u64 color64 = (static_cast<u64>(fill_color) << 32) | fill_color;
    for (int y = height - dy; y < height; ++y) {
        u32* row = fill_base + static_cast<u64>(y0 + y) * s_info.pitch_pixels + static_cast<u64>(x0);
        ksetmem_64(row, color64, row_bytes);
    }
}

void RawFB_t::Blit(Vec2i pos, const GfxImage* img)
{
    if (s_info.fb_vaddr == 0 || img == nullptr || img->pixels == nullptr) return;
    if (img->width == 0 || img->height == 0 || img->stride_bytes == 0) return;

    int x0 = pos.x;
    int y0 = pos.y;
    int x1 = pos.x + static_cast<int>(img->width) - 1;
    int y1 = pos.y + static_cast<int>(img->height) - 1;

    if (x1 < 0 || y1 < 0) return;
    if (x0 >= static_cast<int>(s_info.width) || y0 >= static_cast<int>(s_info.height)) return;

    int src_x0 = 0;
    int src_y0 = 0;
    if (x0 < 0) { src_x0 = -x0; x0 = 0; }
    if (y0 < 0) { src_y0 = -y0; y0 = 0; }

    if (x1 >= static_cast<int>(s_info.width)) {
        x1 = static_cast<int>(s_info.width) - 1;
    }
    if (y1 >= static_cast<int>(s_info.height)) {
        y1 = static_cast<int>(s_info.height) - 1;
    }

    u32 copy_w = static_cast<u32>(x1 - x0 + 1);
    u32 copy_h = static_cast<u32>(y1 - y0 + 1);
    if (copy_w == 0 || copy_h == 0) return;

    const u8* src_base = static_cast<const u8*>(img->pixels);
    const u32 bytes_per_pixel = 4;
    const u64 src_row_bytes = static_cast<u64>(img->stride_bytes);
    const u64 dst_pitch_bytes = static_cast<u64>(s_info.pitch_pixels) * bytes_per_pixel;

    u8* dst_base = reinterpret_cast<u8*>(s_info.fb_vaddr);
    u8* dst = dst_base + static_cast<u64>(y0) * dst_pitch_bytes + static_cast<u64>(x0) * bytes_per_pixel;
    const u8* src = src_base + static_cast<u64>(src_y0) * src_row_bytes + static_cast<u64>(src_x0) * bytes_per_pixel;

    const u64 row_copy_bytes = static_cast<u64>(copy_w) * bytes_per_pixel;
    for (u32 row = 0; row < copy_h; ++row) {
        memmove(dst, const_cast<u8*>(src), row_copy_bytes);
        src += src_row_bytes;
        dst += dst_pitch_bytes;
    }
}
