#pragma once
#include "stdint.h"
#include "arch/x86_64/core_hardwares/primitive_gop_types.h"

// init.elf 文本控制台：直接复用 kernel/panic 共用的打印层
// （RawFB_t 帧缓冲 + shell_screen_t UTF-8 滚动渲染 + unifont plane0 blob）。
// 本类只保留 init 侧的一次性初始化 / 全局光标封装，不再自造逐像素渲染器。
class shell_screen_t;

class init_textconsole {
public:
    // metainf : 包内 GOP 元信息（经 PHYACC_VA 读取）
    // fb_vaddr: init 在 P1 里自映射出的帧缓冲 VA（v4：MMIO PA 不可直接当 VA）
    static bool Init(
        const GlobalBasicGraphicInfoType* metainf,
        uintptr_t fb_vaddr,
        uint32_t font_color,
        uint32_t background_color
    );

    static bool Ready();
    static void PutChar(char ch);
    static void PutString(const char* s, uint64_t len);
    static void Clear();

private:
    static shell_screen_t* screen;
    static Vec2i cursor;
    static uint32_t font_color;
    static uint32_t background_color;
    static bool ready;
};
