#pragma once
#include "stdint.h"
#include "arch/x86_64/core_hardwares/primitive_gop.h"
#include "log/printk.h"
class task;
struct TextViewport {
    Vec2i pos;      // 文字区域左上角（像素）
    Vec2i size;     // 文字区域大小（像素）
    Vec2i cell;     // 字符宽高（像素）
    int cols;       // size.x / cell.x
    int rows;       // size.y / cell.y
};
struct TextCursor {
    int m;          // 列
    int n;          // 行
};
class textconsole_GoP {
public:
    /*
     * 初始化 GOP 文本控制台（屏幕分辨率取自 RawFB，起始向量为（0,0）；
     * 初始化后即直接位图渲染，无字形缓存）。
     * 返回：
     *   0        成功（置 ready=true，可立即 PutChar/PutString/Clear）
     *   -EBUSY   已初始化过（幂等保护，不改状态）
     *   -EINVAL  font_bitmap 为空，或格尺寸非 unifont 半角 8x16
     *   -ENODEV  GOP 帧缓冲未就绪（UEFI_inherited_gop_fb == nullptr）
     *   -ERANGE  由分辨率算出的行列网格为空（width/height 过小）
     * 失败副作用：无（全部全局状态保持原值）。
     */
    static int Init(
        const unsigned char* font_bitmap,
        Vec2i cell_size,
        uint32_t font_color,
        uint32_t background_color
    );
    static bool Ready();
    static void PutChar(char ch);
    static void PutString(const char* s,uint64_t len);
    static void Clear();

private:
    static TextViewport view;
    static TextCursor cursor;
    static const unsigned char* font_bitmap;
    static uint32_t font_color;
    static uint32_t background_color;
    static bool ready;
};
