/**
 * @file shell_screen.cpp
 * @brief ShellScreen 实现（kshell_v2 SCREEN 前端 · 执行层）
 *
 * 设计意图 / 契约见 include/shell/shell_screen.h 头注释。此处只记实现侧的取舍：
 *
 *   · 内存：cell_matrix 走全局 `operator new[]`（kpoolmemmgr；OOM 时内部 panic，
 *     故构造「不失败」，与 RawFB_t 同一哲学）。析构 `delete[]`；深浅拷贝均禁。
 *   · 绘制：字形 1bpp → 逐像素展开成 BGRA 直写 FB（PutPixelUnsafe；落点由
 *     cell_width/height 反推，恒在 FB 内，故不走校验路径）。半角只画左半 H/2 列，
 *     全角画满 H 列并跨两格。
 *   · 颜色：本层【不存】默认色。凡需「清底」的动作都自带颜色入参——
 *       构造(fg,bg) / head_line_idx_update(fg,bg) / print(fg,bg) / fill_cells / clear_to_eol。
 *       滚动清底行用【本次 print 的 bg】。
 *   · 清空格契约：复位成空白的格子【fg == bg】（空格不显字形，fg 无意义）。
 *   · 全角配对：解耦逻辑收在私有 `break_wide_pair()`，print / fill_cells 共用，
 *     避免"两份撕裂逻辑"。凡覆写/清除落在全角字任一槽，都会把配对整体还原。
 *   · 落点规则（header 3.0–3.6）的边界取舍，见下方常量与 print 内注释。
 */
#include "shell/shell_screen.h"
#include "arch/x86_64/core_hardwares/primitive_gop.h"   // RawFB_t 完整类型
#include "memory/kpoolmemmgr.h"                         // 全局 operator new[]/delete[]

namespace
{
constexpr uint32_t CELL_SENTINEL   = 0xFFFFFFFFu;   // code_point == ~0 → 不渲染槽
constexpr uint32_t BLANK_CODEPOINT = 0x20u;         // 空格
constexpr uint32_t REPLACEMENT_CP  = 0xFFFDu;       // 非 BMP / 非法 UTF-8 → tofu
constexpr int      TAB_STOP        = 8;             // 制表位（单位：半角格）

// 是否全角：查 full_or_half_width_bitmap 的 1 bit/码点（MSB-first）。
bool glyph_is_wide(const unicode_codepoint_idx_bitmaps_font_t& f, uint32_t cp)
{
    if (f.full_or_half_width_bitmap == nullptr) return false;
    const uint8_t* bm = static_cast<const uint8_t*>(f.full_or_half_width_bitmap);
    cp &= 0xFFFFu;
    return ((bm[cp >> 3] >> (7 - (cp & 7))) & 1u) != 0u;
}

// UTF-8 → 码点。返回消耗字节数；`*ok==false` 表示「非法 / 非 BMP」，交上层走 tofu。
// 只解 1–3 字节段（BMP）；4 字节段合法消费 4 字节但判 ok=false（越界 → tofu）。
// used==0 仅当 len==0。
int utf8_decode(const uint8_t* s, size_t len, uint32_t* cp, bool* ok)
{
    *ok = false;
    if (len == 0) return 0;
    const uint8_t b0 = s[0];
    if (b0 < 0x80u) { *cp = b0; *ok = true; return 1; }
    if (b0 < 0xC2u) return 1;                                   // 非法首字节（含孤立续字节）
    if (b0 < 0xE0u) {                                           // 2 字节
        if (len < 2 || (s[1] & 0xC0u) != 0x80u) return 1;
        *cp = ((uint32_t)(b0 & 0x1Fu) << 6) | (uint32_t)(s[1] & 0x3Fu);
        *ok = true; return 2;
    }
    if (b0 < 0xF0u) {                                           // 3 字节 = BMP 上限
        if (len < 3 || (s[1] & 0xC0u) != 0x80u || (s[2] & 0xC0u) != 0x80u) return 1;
        *cp = ((uint32_t)(b0 & 0x0Fu) << 12) | ((uint32_t)(s[1] & 0x3Fu) << 6) |
              (uint32_t)(s[2] & 0x3Fu);
        *ok = true; return 3;
    }
    if (b0 < 0xF8u) {                                           // 4 字节：>BMP，拒绝
        if (len < 4 || (s[1] & 0xC0u) != 0x80u ||
            (s[2] & 0xC0u) != 0x80u || (s[3] & 0xC0u) != 0x80u) return 1;
        *cp = 0x110000u; return 4;                              // 标记越界，ok 仍 false
    }
    return 1;                                                   // 非法首字节
}
}  // namespace

// ════════════════════════════════════════════════════════════════
// 私有绘制辅助（print / fill_cells 共用）
// ════════════════════════════════════════════════════════════════
// 从 (x,y) 起，把 cols 个半角格宽 × H 高的像素区填色（不动 cell_matrix）
void shell_screen_t::paint_cells(int x, int y, int cols, uint32_t color)
{
    RawFB_t* fb = cfg.front_end;
    const uint32_t H = cfg.plane0_fonts.height;
    if (fb == nullptr || H < 2u || cols <= 0) return;
    const int half_w = (int)(H / 2u);
    fb->FillRect({x * half_w, y * (int)H}, {cols * half_w, (int)H}, color);
}

// 在 (x,y) 处，用字形 cp 画 cols 像素宽 × H 高的点阵（bit=1→fg，否则 bg）
void shell_screen_t::draw_glyph_pixels(int x, int y, uint32_t cp, int cols,
                                       uint32_t fg, uint32_t bg)
{
    RawFB_t* fb = cfg.front_end;
    const unicode_codepoint_idx_bitmaps_font_t& font = cfg.plane0_fonts;
    const uint32_t H = font.height;
    if (fb == nullptr || H < 2u || cols <= 0) return;
    const uint8_t* font_base = static_cast<const uint8_t*>(font.font_bitmaps);
    if (font_base == nullptr) return;

    const uint32_t row_bytes  = H / 8u;               // H%8==0 契约：每行字节对齐
    const uint32_t cell_bytes = H * row_bytes;
    const int half_w = (int)(H / 2u);
    const uint8_t* g = font_base + (size_t)(cp & 0xFFFFu) * cell_bytes;
    const int px0 = x * half_w;
    const int py0 = y * (int)H;
    for (uint32_t gy = 0; gy < H; ++gy) {
        const uint8_t* r = g + (size_t)gy * row_bytes;
        for (int gx = 0; gx < cols; ++gx) {
            const uint32_t bit = (uint32_t)(r[gx >> 3] >> (7 - (gx & 7))) & 1u;
            fb->PutPixelUnsafe({px0 + gx, py0 + (int)gy}, bit ? fg : bg);
        }
    }
}

// 某格复位为「空格」；本层契约：清空格 fg == bg
void shell_screen_t::reset_cell(size_t idx, uint32_t bg)
{
    cell_matrix[idx] = { BLANK_CODEPOINT, bg, bg };
}

// 解 (x,y) 处的全角配对（若落在某全角字的任一槽）：整字还原为空白 + 重铺其底色
void shell_screen_t::break_wide_pair(int x, int y)
{
    if (cell_matrix == nullptr) return;
    if (x < 0 || y < 0 || x >= (int)cell_width || y >= (int)cell_height) return;

    const unicode_codepoint_idx_bitmaps_font_t& font = cfg.plane0_fonts;
    const size_t i = (size_t)y * cell_width + (size_t)x;
    const uint32_t cp = cell_matrix[i].code_point;

    if (cp == CELL_SENTINEL) {
        if (x > 0) {                                             // 右槽：还原左邻 lead
            const size_t j = i - 1;
            if (glyph_is_wide(font, cell_matrix[j].code_point)) {
                const uint32_t obg = cell_matrix[j].bg_pixel;
                reset_cell(j, obg);
                paint_cells(x - 1, y, 2, obg);
            }
        }
    } else if (glyph_is_wide(font, cp) && (x + 1) < (int)cell_width &&
               cell_matrix[i + 1].code_point == CELL_SENTINEL) {
        const uint32_t obg = cell_matrix[i].bg_pixel;            // lead：还原右槽
        reset_cell(i + 1, obg);
        paint_cells(x, y, 2, obg);
    }
}

// ════════════════════════════════════════════════════════════════
// 构造 / 析构 / getter
// ════════════════════════════════════════════════════════════════
shell_screen_t::shell_screen_t(const shell_screen_cfg_t& config, uint32_t fg, uint32_t bg)
    : cfg(config), cell_width(0), cell_height(0), cell_matrix(nullptr), head_line_idx(0)
{
    (void)fg;   // 初始格为「清空格」→ 按契约 fg==bg，fg 入参不再参与（保留签名待裁定）
    RawFB_t* fb = cfg.front_end;
    const uint32_t H = cfg.plane0_fonts.height;
    if (fb == nullptr || H < 2u) return;                  // 退化：全 0，print 直接空转（H<2 还会致 H/2 除零）

    const RawFB_t::Info info = fb->GetInfo();
    cell_width  = (uint16_t)(info.width / (H / 2u));
    cell_height = (uint16_t)(info.height / H);
    if (cell_width == 0u || cell_height == 0u) return;    // FB 装不下一个字

    const size_t n = (size_t)cell_width * (size_t)cell_height;
    cell_matrix = new cell_t[n];
    for (size_t i = 0; i < n; ++i) reset_cell(i, bg);

    // 清 FB 到初始底色
    fb->FillRect({0, 0}, {(int)info.width, (int)info.height}, bg);
}

shell_screen_t::~shell_screen_t()
{
    delete[] cell_matrix;
    cell_matrix = nullptr;
}

uint16_t shell_screen_t::get_cell_width() const  { return cell_width; }
uint16_t shell_screen_t::get_cell_height() const { return cell_height; }
uint16_t shell_screen_t::get_head_line_idx() const { return head_line_idx; }

// ════════════════════════════════════════════════════════════════
// 头部/体段切分点（public setter，带副作用：清屏 + 清矩阵 → 强制重绘）
// ════════════════════════════════════════════════════════════════
void shell_screen_t::head_line_idx_update(uint16_t new_idx, uint32_t fg, uint32_t bg)
{
    (void)fg;                                             // 清空格 fg==bg，fg 入参不再参与
    if (new_idx > cell_height) new_idx = cell_height;     // 钳制；全头部属病态，不特殊处理
    head_line_idx = new_idx;
    clear_screen(bg);                                     // 状态一变即整屏重绘（与构造同源）
}

// 整屏清零：matrix 复位为清空格 + FB 全幅 FillRect。
// 与构造/head 切换共用，抽出来做「进会话前先清整屏」的显式契约（见 shell_screen.h）。
void shell_screen_t::clear_screen(uint32_t bg)
{
    if (cell_matrix != nullptr) {
        const size_t n = (size_t)cell_width * (size_t)cell_height;
        for (size_t i = 0; i < n; ++i) reset_cell(i, bg);
    }
    RawFB_t* fb = cfg.front_end;
    const uint32_t H = cfg.plane0_fonts.height;
    if (fb == nullptr || H < 2u) return;
    const RawFB_t::Info info = fb->GetInfo();
    fb->FillRect({0, 0}, {(int)info.width, (int)info.height}, bg);   // 全幅（含 cell 网格外的余量）
}

// ════════════════════════════════════════════════════════════════
// 填格 / 清到行尾（无状态；底色入参）
// ════════════════════════════════════════════════════════════════
void shell_screen_t::fill_cells(Vec2i from, int cols, uint32_t cp, uint32_t fg, uint32_t bg)
{
    if (cell_matrix == nullptr || cell_width == 0u || cell_height == 0u) return;

    const int y = from.y;
    if (y < 0 || y >= (int)cell_height) return;
    int x0 = from.x < 0 ? 0 : from.x;
    if (x0 >= (int)cell_width) return;
    int n = cols;
    if (n > (int)cell_width - x0) n = (int)cell_width - x0;
    if (n <= 0) return;
    const int xe = x0 + n - 1;

    // 解开两端被切断的全角配对（含范围外那一半）
    break_wide_pair(x0, y);
    break_wide_pair(xe, y);
    break_wide_pair(xe + 1, y);

    // 复位 cell_matrix
    for (int x = x0; x <= xe; ++x)
        cell_matrix[(size_t)y * cell_width + (size_t)x] = { cp, fg, bg };

    // 直写 FB
    if (cp == BLANK_CODEPOINT) {
        paint_cells(x0, y, n, bg);                        // 空格 → 纯底色，一次 FillRect
    } else {
        const int half_w = (int)(cfg.plane0_fonts.height / 2u);
        for (int x = x0; x <= xe; ++x) draw_glyph_pixels(x, y, cp, half_w, fg, bg);
    }
}

void shell_screen_t::clear_to_eol(Vec2i from, uint32_t bg)
{
    if (cell_matrix == nullptr || cell_width == 0u) return;
    int x0 = from.x < 0 ? 0 : from.x;
    if (x0 >= (int)cell_width) return;
    fill_cells({x0, from.y}, (int)cell_width - x0, BLANK_CODEPOINT, bg, bg);
}

// ════════════════════════════════════════════════════════════════
// 打印（本层唯一打印入口）
// ════════════════════════════════════════════════════════════════
Vec2i shell_screen_t::print(Vec2i start, const char* buf, size_t len,
                            uint32_t fg, uint32_t bg, bool scroll)
{
    if (buf == nullptr || len == 0 || cell_matrix == nullptr ||
        cell_width == 0u || cell_height == 0u) return start;

    const unicode_codepoint_idx_bitmaps_font_t& font = cfg.plane0_fonts;
    const uint32_t H        = font.height;
    if (H < 2u) return start;
    const int      half_w   = (int)(H / 2u);              // 半角格像素宽

    RawFB_t* fb = cfg.front_end;
    const RawFB_t::Info info = fb->GetInfo();
    const int front_w = (int)info.width;

    auto cell_idx = [&](int x, int y) -> size_t {
        return (size_t)y * (size_t)cell_width + (size_t)x;
    };
    // 写一格字形（含全角哨兵占位）+ 立即直写 FB
    auto write_glyph = [&](int x, int y, uint32_t cp) {
        const bool wide = glyph_is_wide(font, cp);
        break_wide_pair(x, y);
        if (wide) break_wide_pair(x + 1, y);
        cell_matrix[cell_idx(x, y)] = { cp, fg, bg };
        if (wide) cell_matrix[cell_idx(x + 1, y)] = { CELL_SENTINEL, fg, bg };
        draw_glyph_pixels(x, y, cp, wide ? (int)H : half_w, fg, bg);
    };
    // 体段上移一行（头段不动）：像素 MoveUp + 矩阵搬行 + 清底行（用本次 bg）
    auto scroll_body = [&]() {
        if (head_line_idx >= cell_height) return;
        const int region_rows = (int)(cell_height - head_line_idx);
        fb->MoveUp({0, (int)head_line_idx * (int)H},
                   {front_w, region_rows * (int)H}, (int)H, bg);
        for (int y = (int)head_line_idx; y < (int)cell_height - 1; ++y)
            for (int x = 0; x < (int)cell_width; ++x)
                cell_matrix[cell_idx(x, y)] = cell_matrix[cell_idx(x, y + 1)];
        for (int x = 0; x < (int)cell_width; ++x)
            reset_cell(cell_idx(x, (int)cell_height - 1), bg);
    };

    int x = start.x < 0 ? 0 : start.x;
    int y = start.y < 0 ? 0 : start.y;
    const bool head_mode = (y < (int)head_line_idx);      // 模式由【初始位置】决定

    // 3.3 体段但初始位置越过底部：scroll=true → 滚到倒数第一行；scroll=false → 冻结，不输出
    if (!head_mode && y >= (int)cell_height) {
        if (!scroll) return Vec2i{ x, y };
        uint32_t need = (uint32_t)(y - ((int)cell_height - 1));
        const uint32_t cap = (uint32_t)(cell_height - head_line_idx);
        if (need > cap) need = cap;
        for (uint32_t k = 0; k < need; ++k) scroll_body();
        y = (int)cell_height - 1;
    }

    // 下溢（换行）处理：头部截断；体段按 scroll 位
    auto newline = [&]() -> bool {
        ++y;
        if (head_mode) return (y < (int)head_line_idx);   // 3.1 进体段即静默截断
        if (y >= (int)cell_height) {                       // 3.2 体段下溢
            if (!scroll) return false;
            scroll_body();
            y = (int)cell_height - 1;
        }
        return true;
    };

    bool stopped = false;
    size_t i = 0;
    while (i < len && !stopped) {
        uint32_t cp = 0; bool ok = false;
        const int used = utf8_decode(reinterpret_cast<const uint8_t*>(buf) + i, len - i, &cp, &ok);
        if (used == 0) break;
        i += (size_t)used;
        if (!ok) cp = REPLACEMENT_CP;                     // 非法 / 非 BMP → tofu（U+FFFD）

        if (ok) {                                         // 控制字符拦截（渲染器自拦）
            bool printable = false;                       // true=当普通字形画（含降级成空格的换行符）
            if (cp == 0x0Au || cp == 0x0Du) {             // 换行符 \n \r
                if (scroll) { if (cp == 0x0Au) { x = 0; if (!newline()) stopped = true; } else x = 0; }
                else { cp = BLANK_CODEPOINT; printable = true; }   // scroll=false：当空格，不下移
            } else if (cp == 0x08u) { if (x > 0) --x; }   // 退格
            else if (cp == 0x00u) { }                     // NUL：忽略
            else if (cp == 0x09u) {                        // TAB → 下一制表位
                const int nx = ((x / TAB_STOP) + 1) * TAB_STOP;
                if (nx >= (int)cell_width) {
                    if (scroll) { x = 0; if (!newline()) stopped = true; }
                    else stopped = true;                   // 冻结：横向越界即截断
                } else x = nx;
            } else printable = true;
            if (stopped) break;
            if (!printable) continue;
        }

        const int advance = glyph_is_wide(font, cp) ? 2 : 1;
        if (advance > (int)cell_width) continue;          // 放不下的宽字：丢弃（防死循环）
        if (scroll) {                                      // 3.4 横向越界统一折行
            while (x + advance > (int)cell_width) {
                x = 0;
                if (!newline()) { stopped = true; break; }
            }
            if (stopped) break;
        } else if (x + advance > (int)cell_width) {        // scroll=false：冻结，越界即截断
            stopped = true; break;
        }
        write_glyph(x, y, cp);
        x += advance;
    }

    // 末尾归一：游标可能停在 cell_width（行满）；折到下一行首列。
    // 溢出【不在此触发滚动】，留给下次调用按 3.3 处理 → 保证返回的是可链式衔接的位置。
    while (x >= (int)cell_width) { x -= (int)cell_width; ++y; }
    return Vec2i{ x, y };
}
