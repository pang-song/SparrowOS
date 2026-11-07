/**
 * shutdown_x86.cpp — 关机收尾的硬编码 GOP 提示 + x86 复位（M4）
 *
 * 契约见 include/arch/x86_64/core_hardwares/shutdown_x86.h。
 *
 * 为什么直接画 RawFB_t 而不复用 shell_screen_t：
 *   · shell_screen_t 要一块 cell_matrix（要堆），且依赖前端几何；关机路径
 *     越少活动部件越好；
 *   · 这里只需要「左上角几行字」，字形直接取 kernel 内嵌 unifont（32B/码点，
 *     行主 MSB-first），不经过 UTF-8 文本控制台。
 *
 * 复位顺序（从「最有可能一次成功」到「最不可能失败」）：
 *   ① PCI 复位控制寄存器 0xCF9：bit1 置 SYS_RST#，再 bit2|bit1 = full reset。
 *      绝大多数 x86 芯片组支持；QEMU q35 也实现。
 *   ② i8042 键盘控制器 0xFE：脉冲 RESET# 线。老平台常用。
 *   ③ 三重故障：cli → 装 limit=0 的 IDT → int3。IDT 空 → #GP → #DF →
 *      三重故障 → CPU 复位。这条不依赖任何外设，真机与 TCG 都成立。
 *
 * 任何一步成功都不会执行到下一行；全部失败则 cli/hlt 永久停住 —— 绝不返回
 * kshell（日志卷已卸载，回去只会产生"看似在跑、实际没落盘"的假象）。
 */
#include "arch/x86_64/core_hardwares/shutdown_x86.h"

#include "arch/x86_64/core_hardwares/primitive_gop.h"
#include "unifont_embed.h"

namespace {

constexpr uint32_t kFgColor = 0x00E6E6E6;   // 0xAARRGGBB（BGRR 下直接可用）
constexpr uint32_t kBgColor = 0x00101820;
constexpr uint32_t kMargin  = 8;

inline void outb(uint16_t port, uint8_t value)
{
    asm volatile("outb %0, %1" : : "a"(value), "Nd"(port));
}

inline uint8_t inb(uint16_t port)
{
    uint8_t v;
    asm volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

inline void io_wait() { outb(0x80, 0); }

/// 颜色通道顺序适配（与 panic 的 GOP 后端同一口径）。
uint32_t adapt_color(uint32_t c, uint32_t format)
{
    if (format == 0) {   // PixelRedGreenBlueReserved8BitPerColor
        return (c & 0xFF00FF00u) | ((c & 0x000000FFu) << 16) |
               ((c >> 16) & 0x000000FFu);
    }
    return c;
}

bool is_wide(uint32_t cp)
{
    if (cp >= 0x10000u) return true;
    return ((unifont_width[cp >> 3] >> (7 - (cp & 7))) & 1u) != 0;
}

/// 最小 UTF-8 解码：返回码点并推进 *p；非法字节按 '?' 处理。
uint32_t next_cp(const char** p)
{
    const uint8_t* s = reinterpret_cast<const uint8_t*>(*p);
    const uint8_t c = s[0];
    if (c < 0x80u) { *p += 1; return c; }
    if ((c & 0xE0u) == 0xC0u && (s[1] & 0xC0u) == 0x80u) {
        *p += 2;
        return ((uint32_t)(c & 0x1Fu) << 6) | (uint32_t)(s[1] & 0x3Fu);
    }
    if ((c & 0xF0u) == 0xE0u && (s[1] & 0xC0u) == 0x80u &&
        (s[2] & 0xC0u) == 0x80u) {
        *p += 3;
        return ((uint32_t)(c & 0x0Fu) << 12) |
               ((uint32_t)(s[1] & 0x3Fu) << 6) |
               (uint32_t)(s[2] & 0x3Fu);
    }
    if ((c & 0xF8u) == 0xF0u && (s[1] & 0xC0u) == 0x80u &&
        (s[2] & 0xC0u) == 0x80u && (s[3] & 0xC0u) == 0x80u) {
        *p += 4;
        return ((uint32_t)(c & 0x07u) << 18) |
               ((uint32_t)(s[1] & 0x3Fu) << 12) |
               ((uint32_t)(s[2] & 0x3Fu) << 6) |
               (uint32_t)(s[3] & 0x3Fu);
    }
    *p += 1;
    return '?';
}

void draw_glyph(RawFB_t* fb, int x, int y, uint32_t cp, uint32_t scale,
                uint32_t fg)
{
    const uint8_t* g = unifont_plane0 + (uint64_t)cp * UNIFONT_CELL_BYTES;
    const uint32_t cols = is_wide(cp) ? 16u : 8u;
    for (uint32_t ry = 0; ry < UNIFONT_CELL_H; ++ry) {
        const uint16_t row = (uint16_t)((uint16_t)g[ry * UNIFONT_ROW_BYTES] << 8) |
                             (uint16_t)g[ry * UNIFONT_ROW_BYTES + 1];
        for (uint32_t rx = 0; rx < cols; ++rx) {
            if ((row & (uint16_t)(0x8000u >> rx)) == 0) continue;
            fb->FillRect(Vec2i{ x + (int)(rx * scale),
                                y + (int)(ry * scale) },
                         Vec2i{ (int)scale, (int)scale }, fg);
        }
    }
}

}  // namespace

void shutdown_x86_banner(const char* const* lines, uint32_t count,
                         uint32_t scale)
{
    if (UEFI_inherited_gop_fb == nullptr || lines == nullptr || count == 0) {
        return;
    }
    if (scale == 0) scale = 1;

    RawFB_t* fb = UEFI_inherited_gop_fb;
    const RawFB_t::Info info = fb->GetInfo();
    if (info.fb_vaddr == 0 || info.width == 0 || info.height == 0) return;

    const uint32_t fg = adapt_color(kFgColor, info.format);
    const uint32_t bg = adapt_color(kBgColor, info.format);

    // 「抢占」：先把左上角整块刷成自己的底色，避免盖在 kshell 旧内容上看不清。
    const uint32_t line_px = UNIFONT_CELL_H * scale + 4 * scale;
    int band_h = (int)(count * line_px) + (int)(2 * kMargin);
    if (band_h > (int)info.height) band_h = (int)info.height;
    fb->FillRect(Vec2i{ 0, 0 }, Vec2i{ (int)info.width, band_h }, bg);

    int y = (int)kMargin;
    for (uint32_t i = 0; i < count; ++i) {
        const char* p = lines[i];
        if (p == nullptr) { y += (int)line_px; continue; }
        int x = (int)kMargin;
        while (*p != '\0') {
            uint32_t cp = next_cp(&p);
            if (cp == '\n') {
                x = (int)kMargin;
                y += (int)line_px;
                continue;
            }
            if (cp >= 0x10000u) cp = '?';
            draw_glyph(fb, x, y, cp, scale, fg);
            x += (int)((is_wide(cp) ? 16u : 8u) * scale);
            if (x >= (int)info.width) break;
        }
        y += (int)line_px;
        if (y >= (int)info.height) break;
    }
}

void shutdown_x86_reset()
{
    asm volatile("cli" : : : "memory");

    // ① PCI 复位控制（0xCF9）：SYS_RST# → full reset。
    outb(0xCF9, 0x02);
    io_wait();
    outb(0xCF9, 0x06);
    io_wait();

    // ② i8042：等输入缓冲空，再发 0xFE（脉冲 RESET#）。
    for (uint32_t i = 0; i < 100000u; ++i) {
        if ((inb(0x64) & 0x02u) == 0) break;
    }
    outb(0x64, 0xFE);

    // ③ 三重故障：空 IDT + int3（不依赖任何外设，最后兜底）。
    struct __attribute__((packed)) idtr_t {
        uint16_t limit;
        uint64_t base;
    } idtr = { 0, 0 };
    asm volatile("lidt %0" : : "m"(idtr));
    asm volatile("int3");

    // 理论上到不了这里；到了就永久停住，绝不返回 kshell。
    for (;;) {
        asm volatile("cli; hlt" : : : "memory");
    }
}
