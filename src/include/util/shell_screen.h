#pragma once
/**
 * shell_screen.h —— ShellScreen：kshell_v2 SCREEN 前端专属屏幕管理器【draft】
 *
 * ════════════════════════════════════════════════════════════════
 * 定位（2026-09-19/20 与设计方对齐，本文为落笔草案，待审）
 * ────────────────────────────────────────────────────────────────
 * kshell_v2 的 `SCREEN` 前端（kshell_v2_frontend_id_t::SCREEN）的**专属屏幕层**。
 * runtime 阶段**独占**屏 + 键盘；**纯函数调用**，无 ring / 无 service thread / 无锁
 * （单线程 by construction：只被 kshell 线程访问）。
 *
 * 所有权三阶段（见 Docs/output_stack_redesign.md）：
 *   early boot : text_console 直驱（kshell 未起）
 *   runtime    : ShellScreen 独占   ← 本头文件
 *   panic      : text_console 直驱（ShellScreen 不掺和）
 *
 * ════════════════════════════════════════════════════════════════
 * 设计铁律（本文档即契约）
 * ────────────────────────────────────────────────────────────────
 * 1) **无状态渲染**：一切绘制原语都是 `(col,row,内容,样式)` 的**纯函数**、幂等、
 *    可乱序、可局部重绘。**没有 cursor / 没有"当前输出位置"成员**——
 *    旧 text_console::PutChar 那套"内部 m,n + 自动换行 + 自动滚屏"正是要消灭的。
 *    光标 = 调用方对某一格用光标样式再画一遍。
 * 2) **grid 真值归 ShellScreen**：屏幕内容（cell grid）是本类的事实；
 *    但写操作一律**显式给坐标**，本类绝不"记得画到哪了"。
 * 3) **定宽格 + 双宽**：`x = origin.x + col*cell_w`（`(col,row)` 的纯函数，无状态）；
 *    宽字形（汉字/emoji）固定占 **2 格**，靠 `cell_half` 拆成左右半格各自独立绘制。
 * 4) **字号解耦**：16/24/32 一律**不得写死**；`cell_w`/行高从 `font_face` 度量推出，
 *    Init 时断言一致性（见 font_face 注释）。换字号/换字库 → 只换 face，代码不动。
 * 5) **同高约定**：ASCII 面与 CJK/Unicode 面**必须同高**（= 行高）。
 *    宽字形宽 = `2*cell_w`；窄字形宽 ≤ `cell_w`。
 * 6) 直驱 `GfxPrim`（PutPixel/FillRect/Blit/MoveUp/Flush/FlushRect）；无 backbuffer 时直写。
 *
 * ════════════════════════════════════════════════════════════════
 * 与其他层的关系
 * ────────────────────────────────────────────────────────────────
 * · 输入（键盘）：**不经本类**。前端直接订阅 i8042 原始事件环
 *   (`ps_2_keyboard_event`，seq API)；字符解析走幂等库（见 util/glyph_map.h TODO）。
 * · 行编辑态（行缓冲 / 光标下标 / 历史）：**在前端**，不在本类。
 * · 输出：kshell_v2 核心把 `exec_log_slice` 交给前端；前端在本类上"追加-滚动-重绘"。
 * · transcript 落盘：**kshell 框架自己的事**，本类不管。
 *
 * ⚠️ 本文件为 draft：接口签名可被设计方重排；标记 TODO/[审] 处待定。
 * ════════════════════════════════════════════════════════════════
 */

#include <stdint.h>
#include "abi/os_error_definitions.h"                          // KURD_t
#include "arch/x86_64/core_hardwares/primitive_gop_types.h"    // Vec2i / GfxImage

// ════════════════════════════════════════════════════════════════
// 错误定位（KURD 五层；沿用 textConsole 的风格）
// ════════════════════════════════════════════════════════════════
namespace infrastructure_location_code {
    // 接在 textconsole_GoP(4) 之后。 [审] 确认未与其它模块冲突。
    constexpr uint8_t location_code_ShellScreen = 5;
    namespace ShellScreen_events {
        constexpr uint8_t event_init = 0;
        namespace init_results {
            namespace fail_reasons {
                constexpr uint8_t no_face          = 0;
                constexpr uint8_t bad_metrics      = 1;  // 面度量不自洽（不同高/宽不符）
                constexpr uint8_t gfx_not_ready    = 2;
                constexpr uint8_t zero_grid        = 3;
                constexpr uint8_t already_init     = 4;
                constexpr uint8_t glyph_cache_fail = 5;
            }
        }
    }
}

namespace shell_screen_cfg {
    // 端点默认颜色（BGRA32，对齐 GfxPrim 像素格式）。[审] 与启动期 text_console 取齐？
    constexpr uint32_t DEFAULT_FG = 0x00FFFFFFu;
    constexpr uint32_t DEFAULT_BG = 0x00000000u;
    // 调色板容量：attr 索引 0..N-1 → (fg,bg)。v0 至少 attr0=普通、attr1=反显光标。
    constexpr uint32_t PALETTE_CAP = 16;
    constexpr uint8_t  ATTR_NORMAL = 0;
    constexpr uint8_t  ATTR_CURSOR = 1;   // 反显（光标）
    // HUD（右上角光标位置提示，替代闪烁光标）
    constexpr uint32_t HUD_MAX_CHARS = 24;
}

// ── 格子的"半格"标记：宽字形占两格，拆成左右半格各自独立绘制/重绘 ──
enum class cell_half : uint8_t { NONE = 0, LEFT = 1, RIGHT = 2 };

// ── 一个字符格（定宽格；内容 = 字形引用 + 样式 + 半格）──
//   宽字形 = 相邻两格 {LEFT, RIGHT}；窄字形 = 单格 NONE。
struct Cell {
    uint32_t glyph;    // 字形引用（全局，跨 face；0 = 空白/占位）
    uint8_t  attr;     // 调色板索引（fg/bg/反显）
    uint8_t  half;     // cell_half
    uint16_t _rsv;     // 对齐
};

// ════════════════════════════════════════════════════════════════
// font_face —— 字体面抽象（**字号解耦**的关键）
//
// 一种"面" = 一类字形的来源（ASCII 点阵 / HZK32 汉字 / 未来的 emoji）。
// 本类只认"面孔"（函数指针表），**不认任何具体字号字库**。
//
// 约定：
//   · **所有面必须同高**（height == 行高）；Init 断言。
//   · 共用一个格宽 cell_w（= ASCII 面字形宽）。窄字形宽 ≤ cell_w；
//     宽字形宽 == 2*cell_w（Init 断言）。
//   · 字形位图：**1bpp、行主序、每行 ceil(px_width/8) 字节、MSB 在左**。
//     ⚠ 存储序是契约项：若字库是列主序/转置（如某族 HZK），**在构建期转成行主序**
//       归一化后再进内核（见 Tools 生成脚本），内核侧只认行主序。
// ════════════════════════════════════════════════════════════════
struct font_face {
    const char* name;
    uint32_t    height;      // 字形高（px），== 行高，所有面相等
    uint32_t    cell_width;  // 格宽（px），== 窄字形宽（ASCII 面）

    // 码点 → 本面局部字形索引。返回 false = 本面不覆盖（由 face 链继续 / 落占位）。
    bool (*resolve)(const font_face* self, uint32_t cp, uint32_t* out_index);

    // 局部索引 → 字形位图（1bpp，行主序，MSB 左），高度 = height。
    const uint8_t* (*glyph_bits)(const font_face* self, uint32_t index);
    // 局部索引 → 字形像素宽（应为 cell_width 或 2*cell_width）。
    uint32_t (*glyph_px_width)(const font_face* self, uint32_t index);

    void*  self;
};

// ── 度量快照 ──
struct shell_screen_metrics {
    Vec2i    origin;    // 视口左上（像素）——ShellScreen 只占这一块
    Vec2i    size;      // 视口大小（像素）
    uint32_t cell_w;    // 格宽（px）
    uint32_t cell_h;    // 格高（px，== 行高）
    uint32_t cols;      // size.x / cell_w
    uint32_t rows;      // size.y / cell_h
};

// ── 初始化时"继承"既有屏幕内容的来源 [审：Q4 待定] ──
//   背景：早期 text_console 已把启动日志画在 fb 上；直接抹掉不好。
enum class inherit_source : uint8_t {
    NONE,           // 清屏，空 grid
    REPLAY_DMESG,   // 从 dmesg 环重放尾部若干行进 grid（**字符级、可滚**；推荐）
    KEEP_PIXELS,    // 保留现有像素不清屏，grid 从现光标下方起（不可滚，仅兜底）
};

// ════════════════════════════════════════════════════════════════
// ShellScreen —— 纯静态类（无实例；对齐 GfxPrim / textconsole_GoP 风格）
// ════════════════════════════════════════════════════════════════
class ShellScreen {
public:
    // ── 唯一入口：接管一个区域（默认全屏），绑定字体面链 ──
    //   faces: 面链（按序 resolve）；face_count >= 1
    //   origin/size: 像素视口（默认 {0,0} / 全屏）
    //   inherit: 见 inherit_source
    static KURD_t Init(const font_face* const* faces, uint32_t face_count,
                       Vec2i origin, Vec2i size,
                       uint32_t fg, uint32_t bg,
                       inherit_source inherit = inherit_source::REPLAY_DMESG);

    static bool Ready();
    static const shell_screen_metrics& GetMetrics();

    // ════════════════════════════════════════════════════════════
    // 绘制原语——**显式坐标、幂等、无内部游标**
    //   · 所有 col/row 为格子坐标；越界静默裁剪。
    //   · 每次调用只依赖于当日参数，重复/乱序/局部调用结果一致。
    // ════════════════════════════════════════════════════════════

    // 画一个"字形引用"格（宽字形需调用方给相邻 LEFT/RIGHT 两格，或经 PaintText）。
    static void PaintCell(uint32_t col, uint32_t row,
                          uint32_t glyph, uint8_t attr, cell_half half);

    // 画一个码点（内部经 face 链 resolve；宽字形自动落 LEFT/RIGHT 两格）。
    // 返回实际占用格数（1 或 2；未覆盖码点 → 占位，返回 1）。
    static uint32_t PaintChar(uint32_t col, uint32_t row, uint32_t cp, uint8_t attr);

    // 画一串 UTF-8（就地解码 → PaintChar）。便于 emit_one_run/面板直接落文本。
    // 返回写入的格数。不换行（换行/滚屏是**调用方**的事）。
    static uint32_t PaintText(uint32_t col, uint32_t row, const char* utf8, uint8_t attr);

    // 用同一 (ch,attr) 填一片格子。
    static void FillCells(uint32_t col, uint32_t row, uint32_t w, uint32_t h,
                          uint32_t cp, uint8_t attr);

    // 清一格 / 清一行 / 清全屏（都是显式坐标的 FillCells 便捷封装）。
    static void ClearCell(uint32_t col, uint32_t row);
    static void ClearRow (uint32_t row);
    static void Clear();

    // ════════════════════════════════════════════════════════════
    // 滚动——**显式区域**（不自动）；映射到 GfxPrim::MoveUp
    //   把 [top_row, bottom_row] 区域整体上移 dy 行，底部空行用 bg 填。grid 同步搬移。
    // ════════════════════════════════════════════════════════════
    static void ScrollRegion(uint32_t top_row, uint32_t bottom_row, int dy);

    // ════════════════════════════════════════════════════════════
    // 提交（backbuffer 场景）
    // ════════════════════════════════════════════════════════════
    static void Flush();
    static void FlushRect(uint32_t col, uint32_t row, uint32_t w, uint32_t h);
    static void FlushCells(uint32_t col, uint32_t row, uint32_t w, uint32_t h); // = FlushRect(格→像素)

    // ════════════════════════════════════════════════════════════
    // HUD —— 右上角"光标位置提示"（替代闪烁光标方案）
    //   在视口右上角一小块反显区显示 `col,row`（及可选标签）。纯显式绘制。
    // ════════════════════════════════════════════════════════════
    static void DrawHud(uint32_t col, uint32_t row, const char* label /*可为 nullptr*/);
    static void ClearHud();

    // ════════════════════════════════════════════════════════════
    // 查询（供编辑器做"宽感知"光标/退格/Home/End）
    // ════════════════════════════════════════════════════════════
    // 码点显示宽度（格数：1 或 2；未覆盖 → 1）。行编辑器据此把宽字形当**一个原子**。
    static uint32_t CellWidthOf(uint32_t cp);

private:
    // ── 私有状态（纯静态类全部状态）──
    static const font_face* const* s_faces;
    static uint32_t                s_face_count;
    static shell_screen_metrics    s_metrics;
    static Cell*                   s_grid;       // cols*rows 的 .bss 网格（真值）
    static uint32_t                s_fg, s_bg;
    static uint32_t                s_palette_fg[shell_screen_cfg::PALETTE_CAP];
    static uint32_t                s_palette_bg[shell_screen_cfg::PALETTE_CAP];
    static bool                    s_ready;

    static KURD_t default_success();
    static KURD_t default_fail();

    // 内部：格 → 像素起点
    static Vec2i cell_origin(uint32_t col, uint32_t row);
    // 内部：把一个字形（含半格）blit 到目标格
    static void  blit_glyph(uint32_t col, uint32_t row, uint32_t glyph, cell_half half, uint8_t attr);
    // 内部：face 链 resolve cp → (face, index)；未覆盖返回 false
    static bool  resolve_cp(uint32_t cp, const font_face** out_face, uint32_t* out_index);
};

// ════════════════════════════════════════════════════════════════
// 待审 / 开放点（明日对齐用）  [审]
// ────────────────────────────────────────────────────────────────
// [ ] Q4 继承：REPLAY_DMESG（重放 dmesg 尾部进 grid）是否为默认？重放多少行？
//     依赖 DmesgRingBuffer 读 API（output_stack_redesign 真空①"ring 无读 API"）。
// [ ] HUD 内容：仅 `col,row`，还是带"行宽/历史序号/命令名/模式"？
// [ ] 调色板：是否按 log level 上色（emit 的 exec_log_record.level）？v0 先单色+反显？
// [ ] 视口：是否需要多区域（scrollback 区 + 底部固定输入区）？[倾向：需要，输入行不滚走]
//     若需要，ScrollRegion 只对上区生效、输入区固定 → 这层"分区"落在本类还是前端？
// [ ] 文本后端：是否为宿主单测/CI 预留"dump grid 成文本"的后端钩子？
// [ ] glyph 引用编码：Face<<16|index 还是全局连续命名空间？Cell.glyph 用 u32 定稿？
// [ ] 宽字形越界（col == cols-1 放不下 2 格）的裁剪策略。
// [ ] 名字/文件：shell_screen.h 是否合适（vs shellScreen.h 对齐 textConsole.h 风格）？
// [ ] 解析/字形库（utf8_decode / CellWidthOf / HZK32 面构造）是否应独立成 util/glyph_map.h？
// ════════════════════════════════════════════════════════════════
