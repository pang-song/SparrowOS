#pragma once
#include "abi/base_types.h"
#include "arch/x86_64/core_hardwares/primitive_gop_types.h"

// ════════════════════════════════════════════════════════════════
// InitGop — init.elf 侧 GOP 初始化原语
//
// 从 primitive_gop.h 拆出（原 4 号污染链）。init 侧无模块错误树语义，
// Init() 返回 bool 表示成败；失败由调用方决定打印与"收尸"。
// ════════════════════════════════════════════════════════════════

class InitGop {
public: 
    struct Info {
        u32 width;
        u32 height;
        u32 pitch_pixels;
        u32 format;
        u32 fb_bytes;
        uintptr_t fb_paddr;
        uintptr_t fb_vaddr;
    };

    // metainf：GOP 元信息（包内，经 arg0 可读）；fb_vaddr：init 在 P1 里
    // 自映射出的帧缓冲 VA（v4：MMIO 不在 DRAM 窗口内，Init 之前必须由
    // init_main 映射好，本函数不再改页表属性——没有 modify_access）。
    static bool Init(GlobalBasicGraphicInfoType* metainf, uintptr_t fb_vaddr);
    static bool Ready();
    static const Info GetInfo();
    static void* FrameBuffer();

    static void Flush();
    static void FlushRect(Vec2i pos, Vec2i size);

    static void PutPixelUnsafe(Vec2i pos, u32 color);
    static void PutPixel(Vec2i pos, u32 color);
    static void DrawHLine(Vec2i pos, int len, u32 color);
    static void DrawVLine(Vec2i pos, int len, u32 color);
    static void FillRect(Vec2i pos, Vec2i size, u32 color);
    static void MoveUp(Vec2i pos, Vec2i size, int dy, u32 fill_color);
    static void Blit(Vec2i pos, const GfxImage* img);
    
private:
    static Info s_info;
    static bool s_ready;
};
