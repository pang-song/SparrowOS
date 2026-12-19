#pragma once
#include <stdint.h>

// ════════════════════════════════════════════════════════════════
// unifont_embed —— 内联 unifont plane0 的唯一声明处
//
// blob = font_packer 产物（src/console/assets/，与 host 测试同源），
// 构建期 .incbin 进 .rodata；唯一持有者 = src/console/unifont_embed.cpp。
// 消费方：kshell_v2_screen（全表 + 宽度位图）、kernel textConsole（0~0x7F 半角段）、
// panic backend_screen（经内核 rodata 物理页借用）、init_textconsole（本镜像直链 blob）。
//
// 布局契约（shell_screen.h 字体规范）：
//   64K 码点恒等索引；H=16 → row_bytes=2 → 32B/码点；
//   行主 + MSB-first；半角字形只占每行【左 1 字节】，右侧补 0。
// ════════════════════════════════════════════════════════════════
constexpr uint32_t UNIFONT_CELL_H       = 16;
constexpr uint32_t UNIFONT_ROW_BYTES    = 2;
constexpr uint32_t UNIFONT_CELL_BYTES   = UNIFONT_CELL_H * UNIFONT_ROW_BYTES;   // 32
constexpr uint32_t UNIFONT_PLANE0_BYTES = 0x10000u * UNIFONT_CELL_BYTES;        // 2 MiB
constexpr uint32_t UNIFONT_WIDTH_BYTES  = 0x10000u / 8;                          // 8 KiB

extern "C" {
extern const unsigned char unifont_plane0[UNIFONT_PLANE0_BYTES];   // 字形位图（恒等索引）
extern const unsigned char unifont_width[UNIFONT_WIDTH_BYTES];     // 全/半角位图（1bit/码点）
}
