#include "console/textConsole.h"
#include "util/OS_utils.h"
#include "memory/FreePagesAllocator.h"
#include "unifont_embed.h"            // unifont_plane0（内联字体；ter16x32 已弃，2026-09-24）
#include "log/printk.h"
TextViewport textconsole_GoP::view = {};
TextCursor textconsole_GoP::cursor = {};
const unsigned char* textconsole_GoP::font_bitmap = nullptr;
uint32_t textconsole_GoP::font_color = 0;
uint32_t textconsole_GoP::background_color = 0;
bool textconsole_GoP::ready = false;
KURD_t textconsole_GoP::default_kurd()
{
    return KURD_t(
        0,
        0,
        module_code::INFRA,
        infrastructure_location_code::location_code_textconsole_GoP,
        0,
        0,
        err_domain::CORE_MODULE
    );
}

KURD_t textconsole_GoP::default_success()
{
    KURD_t kurd = default_kurd();
    kurd.result = result_code::SUCCESS;
    kurd.level = level_code::INFO;
    return kurd;
}

KURD_t textconsole_GoP::default_fail()
{
    KURD_t kurd = default_kurd();
    kurd = set_result_fail_and_error_level(kurd);
    return kurd;
}

KURD_t textconsole_GoP::default_fatal()
{
    KURD_t kurd = default_kurd();
    kurd = set_fatal_result_level(kurd);
    return kurd;
}

KURD_t textconsole_GoP::Init(
    const unsigned char* font_bitmap_param,
    Vec2i cell_size,
    uint32_t font_color_param,
    uint32_t background_color_param
)
{
    KURD_t success = default_success();
    KURD_t fail = default_fail();
    success.event_code = infrastructure_location_code::textconsole_GoP_events::textconsole_GoP_event_init;
    fail.event_code = infrastructure_location_code::textconsole_GoP_events::textconsole_GoP_event_init;

    if (ready) {
        fail.reason = infrastructure_location_code::textconsole_GoP_events::init_results::fail_reasons::already_init;
        return fail;
    }
    if (font_bitmap_param == nullptr) {
        fail.reason = infrastructure_location_code::textconsole_GoP_events::init_results::fail_reasons::font_bitmap_is_null;
        return fail;
    }
    if (UEFI_inherited_gop_fb == nullptr) {
        fail.reason = infrastructure_location_code::textconsole_GoP_events::init_results::fail_reasons::gfx_not_ready;
        return fail;
    }
    if (cell_size.x != 8 || cell_size.y != 16) {   // unifont 半角格（只画 0~0x7F → 恒半角 8×16）
        fail.reason = infrastructure_location_code::textconsole_GoP_events::init_results::fail_reasons::bad_cell_size;
        return fail;
    }

    const RawFB_t::Info info = UEFI_inherited_gop_fb->GetInfo();
    view.pos = {0, 0};
    view.size = {static_cast<int>(info.width), static_cast<int>(info.height)};
    view.cell = cell_size;
    view.cols = view.size.x / view.cell.x;
    view.rows = view.size.y / view.cell.y;
    if (view.cols <= 0 || view.rows <= 0) {
        fail.reason = infrastructure_location_code::textconsole_GoP_events::init_results::fail_reasons::zero_grid;
        return fail;
    }

    // 初始化直接位图渲染模式所需的参数
    font_bitmap = font_bitmap_param;
    font_color = font_color_param;
    background_color = background_color_param;

    // 初始化状态：直接位图渲染（无字形缓存）
    cursor = {0, 0};
    ready = true;
    return success;
}
bool textconsole_GoP::Ready()
{
    return ready;
}

void textconsole_GoP::PutChar(char ch)
{
    if (!ready) return;

    switch (ch) {
        case '\0':
            return;
        case '\n':
            cursor.m = 0;
            cursor.n += 1;
            break;
        case '\r'://整行绘制为空
            cursor.m = 0;
            break;
        case '\t': {
            static constexpr int kTabWidth = 4;
            cursor.m += kTabWidth;
            break;
        }
        case '\b': {
            // 标准终端行为：\b 仅移动光标，不擦除字符
            if (cursor.m > 0) {
                cursor.m -= 1;
            } else if (cursor.n > 0) {
                cursor.n -= 1;
                cursor.m = view.cols - 1;
            }
            break;
        }
        default: {
            unsigned char uch = static_cast<unsigned char>(ch);
            if (uch > 0x7F) break;   // 只打印 0~0x7F 段：非 ASCII 字节不画、不占列

            // unifont plane0 契约（unifont_embed.h）：码点恒等索引，32B/码点，
            // 行主 MSB-first，半角字形只占每行左 1 字节（右半恒 0，不画）。
            const uint8_t* glyph = font_bitmap + (uint32_t)uch * UNIFONT_CELL_BYTES;

            Vec2i base_pos = {
                view.pos.x + cursor.m * view.cell.x,
                view.pos.y + cursor.n * view.cell.y
            };

            // 先用背景色填充字符区域
            UEFI_inherited_gop_fb->FillRect(base_pos, view.cell, background_color);

            // 逐行逐 bit 绘制前景像素（cell 8 宽 = 每行左 1 字节）
            for (int row = 0; row < view.cell.y; ++row) {
                const uint8_t bitmap_byte = glyph[row * UNIFONT_ROW_BYTES];
                for (int bit = 0; bit < 8; ++bit) {
                    if (bitmap_byte & (0x80 >> bit)) {
                        Vec2i pixel_pos = { base_pos.x + bit, base_pos.y + row };
                        UEFI_inherited_gop_fb->PutPixel(pixel_pos, font_color);
                    }
                }
            }

            cursor.m += 1;
            break;
        }
    }

    if (cursor.m >= view.cols) {
        cursor.m = 0;
        cursor.n += 1;
    }
    if (cursor.n >= view.rows) {
        UEFI_inherited_gop_fb->MoveUp(view.pos, view.size, view.cell.y, background_color);
        cursor.n = view.rows - 1;
        /* 直写 FB，无需 flush */ 
    }
}

void textconsole_GoP::PutString(const char* s,uint64_t len)
{
    if (!ready || s == nullptr) return;
    uint64_t left=len;
    for (const char* p = s; *p&&left; ++p,left--) {
        PutChar(*p);
    }
}

void textconsole_GoP::Clear()
{
    if (!ready) return;
    UEFI_inherited_gop_fb->FillRect(view.pos, view.size, background_color);
    cursor.m = 0;
    cursor.n = 0;
    /* 直写 FB，无需 flush */
}
