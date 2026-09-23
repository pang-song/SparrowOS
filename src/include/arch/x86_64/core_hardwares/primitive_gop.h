#pragma once
#include <stdint.h>
#include "arch/x86_64/core_hardwares/primitive_gop_types.h"

// ════════════════════════════════════════════════════════════════
// primitive_gop — RawFB_t（kernel 侧「裸帧缓冲」）
//
// 定位：RawFB_t = 一块可被 CPU/GPU **直接编辑的像素内存** + 其几何。
//   只提供「内存 + 几何 + 基础绘制原语」；**不含**协议语义、格式转换、
//   同步、合成、屏/多屏拓扑、设备编程 —— 那些都在外部「自己看着办」。
//   `_t` = 可多实例：一块 RawFB 对应一个绘制目标（ShellScreen 收其引用即
//   假定「该 FB 直接完全对应一个屏幕内容」）。
//
// 契约（每条都是隐性依赖，改代码前先读）：
//   · 无 static 状态、无 KURD、构造不失败 —— 调用方保证传入的 Info 有效；
//   · 「是否就绪」= 全局主 FB 指针 UEFI_inherited_gop_fb 是否为 nullptr；
//   · **直写 FB**：无 backbuffer、无 Flush（写即可见）；
//   · 全局 C++ 构造被禁 → 主实例经 .bss + placement new 出生
//     （见 arch/x86_64/boot/exec_env_prepare.cpp::init_output_subsystem）。
//
// init.elf 侧不使用本头（InitGop 在 init/core_hardwares/init_gop.h，
// 刻意保持简单；共享类型在 primitive_gop_types.h）。
// ════════════════════════════════════════════════════════════════
class RawFB_t{
    // 只画合法像素，越界部分静默失败
public:
    struct Info {
        uint32_t width;              // horizentalResolution
        uint32_t height;             // verticalResolution
        uint32_t pitch_pixels;       // PixelsPerScanLine
        uint32_t format;             // PixelBlueGreenRedReserved8BitPerColor
        uintptr_t fb_paddr;          // TFG 提供的物理地址
        uintptr_t fb_vaddr;          // 经过重映射的虚拟地址（WC）—— CPU 编辑入口
    };

    // 唯一入口：不返回错误（本质是「外部已把头铺好」的无状态构造）
    RawFB_t(Info* metainf);
    ~RawFB_t();

    Info GetInfo();

    // Pixel / Geometry
    void PutPixelUnsafe(Vec2i pos, uint32_t color);//不校验，直接根据pos计算内存位置写入
    void PutPixel(Vec2i pos, uint32_t color);
    void DrawHLine(Vec2i pos, int len, uint32_t color);
    void DrawVLine(Vec2i pos, int len, uint32_t color);
    void FillRect(Vec2i pos, Vec2i size, uint32_t color);
    // Screen move
    void MoveUp(Vec2i pos, Vec2i size, int dy, uint32_t fill_color);

    // Image blit
    // Blit：底层用ksysramcopy复制，调用者应该知晓像素格式合适渲染
    void Blit(Vec2i pos, const GfxImage* img);

private:
    Info s_info;
};

// 主 FB：由 UEFI GOP 继承而来，承接原纯静态类 GfxPrim 的职责。
// nullptr = 尚未出生（输出子系统未就绪）；非空 = 已构造且 Info 已校验。
extern RawFB_t* UEFI_inherited_gop_fb;
