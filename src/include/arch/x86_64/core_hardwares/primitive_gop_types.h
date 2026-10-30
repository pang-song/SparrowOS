#pragma once
#include <stdint.h>

// ════════════════════════════════════════════════════════════════
// primitive_gop_types — GOP 图形原语共享类型
//
// 从 primitive_gop.h 拆出：仅数据类型，无任何错误语义（KURD）依赖。
// init.elf 与 kernel.elf 共用，各自经 InitGop / RawFB_t 头文件引入。
//
// 本头刻意【不 include "efi.h"】：panic.elf 要编同一份 primitive_gop.cpp
// （GOP 屏幕复用 RawFB_t），而 EFI 头不该扩散进 panic 世界。这里只用定宽
// 类型，字段布局与 EFI 原类型逐位相同：
//   EFI_GRAPHICS_PIXEL_FORMAT → uint32_t（4B enum，原值语义不变）
//   EFI_PHYSICAL_ADDRESS      → uint64_t
// 布局由下面的 sizeof == 0x20 断言锁死；真正需要枚举常量本身的代码
// （如 vfb.cpp 的 PixelBlueGreenRedReserved8BitPerColor）自己 include efi.h。
// ════════════════════════════════════════════════════════════════
typedef struct {
    uint32_t horizentalResolution;
    uint32_t verticalResolution;
    uint32_t pixelFormat;        // EFI_GRAPHICS_PIXEL_FORMAT 原值
    uint32_t PixelsPerScanLine;
    uint64_t FrameBufferBase;    // EFI_PHYSICAL_ADDRESS（PA）
    uint32_t FrameBufferSize;
} GlobalBasicGraphicInfoType;

// gop_info 资产名（asset_names::gop_info = "gop_info blob 0x20"）把 desc 尺寸写死为
// 0x20；结构变更会在此处被拦下（改了结构就同步改 asset_names.h 的十六进制串）。
static_assert(sizeof(GlobalBasicGraphicInfoType) == 0x20,
              "gop_info 资产名写死 0x20，改结构请同步 asset_names::gop_info");

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t stride_bytes;
    const void* pixels;
} GfxImage;

// 统一二维向量：用于像素坐标与平面向量
struct Vec2i {
    int x;
    int y;
};
