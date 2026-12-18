// ════════════════════════════════════════════════════════════════
// unifont_embed.cpp —— 内联 unifont plane0 的唯一嵌入点
//
// font_packer 产物构建期 .incbin 进 .rodata（2 MiB + 8 KiB）。
// 独立成 TU 的理由：textConsole 是 early/panic 路径，不得依赖 SCREEN 前端 TU
// 的内部数据（反向耦合会在前端裁剪/改名时以链接错误的形式炸在 early 路径上）。
// UNIFONT_BLOB_DIR 由 CMake 注入绝对路径；兜底值假定 CWD == 源码根。
// ════════════════════════════════════════════════════════════════
#include "unifont_embed.h"

#ifndef UNIFONT_BLOB_DIR
#define UNIFONT_BLOB_DIR "src/console/assets"
#endif

asm(".pushsection .rodata,\"a\"\n"
    ".global unifont_plane0\n"
    "unifont_plane0:\n"
    ".incbin \"" UNIFONT_BLOB_DIR "/unifont_plane0.bin\"\n"
    ".size unifont_plane0, .-unifont_plane0\n"
    ".global unifont_width\n"
    "unifont_width:\n"
    ".incbin \"" UNIFONT_BLOB_DIR "/unifont_width.bin\"\n"
    ".size unifont_width, .-unifont_width\n"
    ".popsection\n");
