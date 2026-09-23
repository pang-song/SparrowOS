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

void RawFB_t::PutPixelUnsafe(Vec2i pos, uint32_t color)
{
    if (s_info.fb_vaddr == 0) return;
    uint32_t* base = reinterpret_cast<uint32_t*>(s_info.fb_vaddr);
    base[static_cast<uint64_t>(pos.y) * s_info.pitch_pixels + static_cast<uint64_t>(pos.x)] = color;
}

void RawFB_t::PutPixel(Vec2i pos, uint32_t color)
{
    if (s_info.fb_vaddr == 0) return;
    if (pos.x < 0 || pos.y < 0) return;
    if (static_cast<uint32_t>(pos.x) >= s_info.width || static_cast<uint32_t>(pos.y) >= s_info.height) return;
    PutPixelUnsafe(pos, color);
}

void RawFB_t::DrawHLine(Vec2i pos, int len, uint32_t color)
{
    if (s_info.fb_vaddr == 0) return;
    if (pos.y < 0 || static_cast<uint32_t>(pos.y) >= s_info.height) return;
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

    uint32_t* base = reinterpret_cast<uint32_t*>(s_info.fb_vaddr);
    uint64_t row = static_cast<uint64_t>(pos.y) * s_info.pitch_pixels;
    uint32_t* start = base + row + static_cast<uint64_t>(x0);
    uint32_t count = static_cast<uint32_t>(x1 - x0 + 1);
    uint64_t color64 = (static_cast<uint64_t>(color) << 32) | color;
    ksetmem_64(start, color64, static_cast<uint64_t>(count) * sizeof(uint32_t));
}

void RawFB_t::DrawVLine(Vec2i pos, int len, uint32_t color)
{
    if (s_info.fb_vaddr == 0) return;
    if (pos.x < 0 || static_cast<uint32_t>(pos.x) >= s_info.width) return;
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

    uint32_t* base = reinterpret_cast<uint32_t*>(s_info.fb_vaddr);
    for (int y = y0; y <= y1; ++y) {
        base[static_cast<uint64_t>(y) * s_info.pitch_pixels + static_cast<uint64_t>(pos.x)] = color;
    }
}

void RawFB_t::FillRect(Vec2i pos, Vec2i size, uint32_t color)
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

    const uint32_t row_len = static_cast<uint32_t>(x1 - x0 + 1);
    uint32_t* base = reinterpret_cast<uint32_t*>(s_info.fb_vaddr);
    uint64_t color64 = (static_cast<uint64_t>(color) << 32) | color;
    for (int y = y0; y <= y1; ++y) {
        uint32_t* row = base + static_cast<uint64_t>(y) * s_info.pitch_pixels + static_cast<uint64_t>(x0);
        ksetmem_64(row, color64, static_cast<uint64_t>(row_len) * sizeof(uint32_t));
    }
}

void RawFB_t::MoveUp(Vec2i pos, Vec2i size, int dy, uint32_t fill_color)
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

    const uint32_t row_len = static_cast<uint32_t>(x1 - x0 + 1);
    const uint64_t row_bytes = static_cast<uint64_t>(row_len) * sizeof(uint32_t);
    const uint64_t pitch_bytes = static_cast<uint64_t>(s_info.pitch_pixels) * sizeof(uint32_t);

    uint8_t* base = reinterpret_cast<uint8_t*>(s_info.fb_vaddr);

    // 从下往上复制，避免数据覆盖问题
    for (int y = 0; y < height - dy; ++y) {
        uint8_t* dst = base + static_cast<uint64_t>(y0 + y) * pitch_bytes + static_cast<uint64_t>(x0) * sizeof(uint32_t);
        uint8_t* src = base + static_cast<uint64_t>(y0 + y + dy) * pitch_bytes + static_cast<uint64_t>(x0) * sizeof(uint32_t);
        ksystemramcpy(src, dst, row_bytes);
    }

    // 填充底部区域
    uint32_t* fill_base = reinterpret_cast<uint32_t*>(base);
    uint64_t color64 = (static_cast<uint64_t>(fill_color) << 32) | fill_color;
    for (int y = height - dy; y < height; ++y) {
        uint32_t* row = fill_base + static_cast<uint64_t>(y0 + y) * s_info.pitch_pixels + static_cast<uint64_t>(x0);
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

    uint32_t copy_w = static_cast<uint32_t>(x1 - x0 + 1);
    uint32_t copy_h = static_cast<uint32_t>(y1 - y0 + 1);
    if (copy_w == 0 || copy_h == 0) return;

    const uint8_t* src_base = static_cast<const uint8_t*>(img->pixels);
    const uint32_t bytes_per_pixel = 4;
    const uint64_t src_row_bytes = static_cast<uint64_t>(img->stride_bytes);
    const uint64_t dst_pitch_bytes = static_cast<uint64_t>(s_info.pitch_pixels) * bytes_per_pixel;

    uint8_t* dst_base = reinterpret_cast<uint8_t*>(s_info.fb_vaddr);
    uint8_t* dst = dst_base + static_cast<uint64_t>(y0) * dst_pitch_bytes + static_cast<uint64_t>(x0) * bytes_per_pixel;
    const uint8_t* src = src_base + static_cast<uint64_t>(src_y0) * src_row_bytes + static_cast<uint64_t>(src_x0) * bytes_per_pixel;

    const uint64_t row_copy_bytes = static_cast<uint64_t>(copy_w) * bytes_per_pixel;
    for (uint32_t row = 0; row < copy_h; ++row) {
        ksystemramcpy(const_cast<uint8_t*>(src), dst, row_copy_bytes);
        src += src_row_bytes;
        dst += dst_pitch_bytes;
    }
}
