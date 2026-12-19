# Init TextConsole - 复用 kernel/panic 打印层

## 设计目标

为 init.elf 阶段提供文本控制台：字形来自构建期 `.incbin` 的 unifont blob
（`src/console/assets/`），渲染与滚动直接复用 kernel.elf / panic.elf 同一份
`shell_screen_t` + `RawFB_t`，init 侧只保留初始化与全局光标封装。

## 组成

| 层 | 来源 | 职责 |
|----|------|------|
| 字形 | `unifont_embed.h` / `unifont_plane0`（16×16 格，半角 8×16） | 码点恒等索引位图 + 全半角宽度位图 |
| 文本前端 | `src/console/shell_screen.cpp` | UTF-8 解码、折行 / 滚动 / 退格 / TAB |
| 帧缓冲原语 | `src/arch/x86_64/core_hardwares/x86_arch/primitive_gop.cpp` | `RawFB_t` 直写 GOP 帧缓冲 |
| init 封装 | `src/init/util/textConsole.cpp` | `init_textconsole::{Init,PutChar,PutString,Clear,Ready}` |

## 使用方法

```cpp
#include "init/util/textConsole.h"

// gfx 为包内 GOP 元信息，fb_va 为 init 在 P1 里自映射出的帧缓冲 VA
if (gfx) {
    init_textconsole::Init(gfx, fb_va, 0xFFFFFFFF, 0xFF000000);
}

init_textconsole::PutString("Hello, World\n", 13);
```

- `cell_size` 由 unifont 契约固定（H=16，半角 8×16），不再由调用方传入。
- 只支持 BGR/RGB 两种逐像素格式；帧缓冲尺寸不足时按 `FrameBufferSize` 截高度。
- 非线程安全，单核 BSP 阶段使用。
