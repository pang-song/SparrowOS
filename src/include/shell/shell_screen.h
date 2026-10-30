#pragma once
#include <stdint.h>
#include <stddef.h>
#include "arch/x86_64/core_hardwares/primitive_gop_types.h"   // Vec2i（网格/像素通用二维向量）

// ════════════════════════════════════════════════════════════════
// shell_screen.h —— ShellScreen：kshell_v2 的 SCREEN 前端（执行层）
//
// 分层（四者别搞混）：
//   · RawFB_t    ：裸帧缓冲——像素内存 + 几何 + 绘制原语（primitive_gop.h）
//   · vFB        ：验收层——只造/销/点名一块 RawFB，不画（vfb.h）
//   · ShellScreen：执行层——本文件。往一块 RawFB 里画 / 合成文本与布局
//   · textConsole：early/panic 文本前端（固定 cell、有状态色），另一条路
//
// 本层「灵魂」= shell_screen_cfg_t —— 执行层行为皆自它长出。
// 命令组一律以 v 开头：vfb（验收层）/ vsh（本层，未落地）。
//
// ── 编码契约（本层唯一转换）──────────────────────────────────
//   · 统一 UTF-8；「UTF-8 字节 → 码点」= 唯一转换（前缀码位运算，零表）。
//   · 只处理 1–3 字节段 = BMP = U+0000–U+FFFF；4 字节段（U+10000+）不支持。
//   · 索引恒等：idx = 码点（无码表、无查表、无函数指针）。
//
// ── 渲染契约（写死条款）──────────────────────────────────────
//   1. 输入 UTF-8 字节流 → 解码为码点（零表）。
//   2. 码点 > 0xFFFF → 吐 tofu / 丢弃，绝不越界索引。
//   3. 控制字符（\n \r \t \b \0）由渲染器拦（换行/制表/退格），不当字形画。
//   4. 代理区 / PUA / 未分配码点：留空即成 tofu，不做任何针对性优化。
//   5. 颜色无状态：每次渲染调用入参给 fg / bg 原始 dword（RawFB 为 BGRA8888）。
//      ——【厘清】「无状态」指的是渲染器不持有 current_fg/bg 隐状态；
//         颜色作为「每格数据」存进 cell_matrix（见 cell_t）是本契约的正面落地。
//
// ── 保留内容模型（cell_matrix 的定位，别当双缓冲）────────────
//   · write-through：打印立即写 FB；cell_matrix【不是】backbuffer，无 Flush。
//   · cell_matrix 存在的唯一理由 =【滚动重绘的依据】：体段上移一行后，
//     被搬动/暴露的行必须能从「内容」重画；像素 FB 反推不出文本，故留矩阵。
//   · 上移 / 清行借用 RawFB_t 现成原语：MoveUp(...) / FillRect(...)。
// ════════════════════════════════════════════════════════════════
struct RawFB_t;

// cell_matrix 每格预留字节数 —— 跨世界契约。
//   · init.elf 按它算 panic 世界的 arena 大小（bbs->cell_matrix_arena）；
//   · panic.elf 按它算"这块 arena 能放多少格"，装不下就减行数。
// cell_t 是 private 类型，本常量是它对外唯一可引用的大小口径；类内 static_assert
// 保证实际值永远不超过预留（涨了就在编译期炸，而不是在 panic 现场静默越界）。
constexpr uint32_t SHELL_SCREEN_CELL_BYTES_RESERVED = 16;

// ── 字形库（借用视图，不拥有；生命周期与可达性归构造者）──────────
// 定位：ASCII 与 CJK **统一**、按 Unicode 码点**恒等索引**的位图字库；
//       一个实例覆盖一个 Unicode plane（64K 码点）。
// 原则：这是**信任契约**——「谁造谁担保合法性」；内核渲染路径不做运行期校验。
//
// ── font_bitmaps 的 explicit 布局规范（本文件之核心）────────────
//   cell        : H×H 方格（H = height），每码点占一格
//   row_bytes   : ceil(H / 8)                 // 全角行宽；H=16 → 2
//   cell_bytes  : H * row_bytes               // H=16 → 32 B
//   数据总量     : 64K * cell_bytes            // H=16 → 2 MiB
//   寻址         : cell = (uint8_t*)font_bitmaps + (码点 & 0xFFFF) * cell_bytes
//   位序         : 行主(row-major) + MSB-first(bit7 = 最左像素) + 每行字节对齐
//   bpp         : 1（单色）
//   半角字形     : 只占每行**左侧** ceil((H/2)/8) 字节，右侧补 0   // H=16 → 左 1 B
//   全角字形     : 占满每行 row_bytes 字节
//   空/未分配     : 全 0（空白，天然 tofu）
//
//   硬契约（构造方 / font_packer 负责；内核不查）：
//     · H % 8 == 0（保证每行字节对齐）；H ∈ {16,24,32} 均满足
//     · 源字形只有两种尺寸：H×H（全角）与 (H/2)×H（半角）
//     · DWIDTH 与字形宽一致（16 → 全角、8 → 半角）
//     · 数据总量 == 64K * cell_bytes
//
// ── full_or_half_width_bitmap 的规范 ─────────────────────────────
//   粒度 : 1 bit / 码点          → 64K bit = 8 KiB
//   取值 : 1 = 全角（advance = H）、0 = 半角（advance = H/2）
//   取位 : (bitmap[cp >> 3] >> (7 - (cp & 7))) & 1     // 同 MSB-first
//   来源 : DWIDTH —— 16→1、8→0
//   空码点 : 置 0 即可（不渲染，无意义）
//   原理 : 存储格宽恒 H×H；**步进(advance)** 按本位图取 H 或 H/2；
//          半角字形左对齐在自己的半格内。
//
// ── plane_choose 语义 ───────────────────────────────────────────
//   Unifont 等源只含 plane 0（U+0000–U+FFFF），故当前恒 0。
//   该字段旨在复用本结构于 plane 1/2；**但 plane>0 的码点即 4 字节 UTF-8**，
//   与上文「4 字节不支持」冲突 → 支持 4 字节前，此字段保持恒 0（待决）。
struct unicode_codepoint_idx_bitmaps_font_t{
    uint8_t height;//字符存储在height*height的像素的位图中
    uint8_t plane_choose;//选择的unicode的第几个plane
    void*   font_bitmaps;//很明显是行主列，64k个字符的
    void*   full_or_half_width_bitmap;//引索为codepoint,1表示全角，0表示半角
};

// ── shell_screen_cfg_t —— 本层「灵魂」 ─────────────────────────
// 不变构造元数据；运行时态（光标 / 脏区 / 滚动）归 shell_screen_t。
// **无颜色字段**：颜色走每次渲染调用入参（无状态色，与 textConsole 相反）。
struct shell_screen_cfg_t{
    RawFB_t*front_end;//【必有】渲染目标（借引用，非拥有）
    unicode_codepoint_idx_bitmaps_font_t plane0_fonts;

};

// ── cell 哨兵（不渲染槽）────────────────────────────────────────
//   cell.code_point == ~0（0xFFFFFFFF）→ 该槽【不渲染】（渲染扫描遇到即跳过）。
//   两个用途：
//     · 全角右槽占位：全角（advance = 2 格）由【左槽 lead】独占
//       code_point + fg/bg，整字 H×H 一次 blit（覆盖相邻两格）；右槽置哨兵，只占位。
//       故右半的底色也由 lead 的 bg 统一填 → 无中缝色差。
//     · 头部区「洞」：头部区里预留的【外部预绘内容】（logo / 预制图）所在槽置哨兵
//       → 任何全绘制 / 重绘扫描遇到即跳过，不会把预制像素覆盖掉。
//   渲染单位约定：遇全角 lead 画整字、遇哨兵槽跳过、空白格（空格 0x20）照画底色。

class shell_screen_t{
    private:
    shell_screen_cfg_t cfg;
    // 每格内容（保留态；write-through，改动即刻同步 FB）
    //   code_point : BMP 码点；恒等索引 font_bitmaps。哨兵 ~0 = 不渲染（见上）。
    //   fg_pixel   : 前景色（BGRA8888 dword）
    //   bg_pixel   : 背景色（BGRA8888 dword）
    struct cell_t{
        uint32_t code_point;
        uint32_t fg_pixel;
        uint32_t bg_pixel;
    };
    static_assert(sizeof(cell_t) <= SHELL_SCREEN_CELL_BYTES_RESERVED,
                  "cell_t 超过 SHELL_SCREEN_CELL_BYTES_RESERVED：init 预分配的 "
                  "panic arena 会不够，同步抬高该常量");
    // 栅格以【半角格】为最小单位：列粒度 = height/2 像素，行粒度 = height 像素。
    uint16_t cell_width;//根据cfg->front_end的宽度/(cfg.plane0_fonts.height/2)（也就是实际上的半角宽度）向下取整得到；右侧余 < height/2 像素留空
    uint16_t cell_height;//根据cfg->front_end的高度/(cfg.plane0_fonts.height)向下取整得到；底部余 < height 像素留空
    cell_t* cell_matrix;//拥有：cell_width * cell_height 行主一维数组；析构释放
    // 【变量必须隐身】：head_line_idx 本身 private，只经下方 public getter/setter 访问
    // —— 它带副作用（改动即触发重绘），裸改会绕过副作用，故不暴露。
    uint16_t head_line_idx;//矩阵二维数组的话是行主，列随着引索增加而下移，而这个则是刻意设计出来的隐状态，[0,head_line_idx)是头部，[head_line_idx,cell_height)是下面滚动区域
    
    // ── 私有绘制辅助（print / fill_cells 共用；触碰 cell_matrix）──
    void paint_cells(int x, int y, int cols, uint32_t color);   // 像素区填色（不动 cell_matrix）
    void draw_glyph_pixels(int x, int y, uint32_t cp, int cols, uint32_t fg, uint32_t bg); // 画 cp 字形像素
    void reset_cell(size_t idx, uint32_t bg);                   // 某格复位为「空格 + fg==bg==bg」
    void break_wide_pair(int x, int y);                         // 解 (x,y) 处全角配对（还原空白 + 重铺底色）

    public:
    // cfg 定几何 / 字体；fg/bg = 初始底色（清 FB + 把整个 cell_matrix 初始化成「空格 + fg/bg」）。
    // —— 底色作构造入参而非 cfg 字段，正是「无状态色」契约下的取色出口。
    shell_screen_t(const shell_screen_cfg_t& config, uint32_t fg, uint32_t bg);
    // 所有权：cell_matrix 独占。浅拷贝 = 双 free；深拷贝在真内核场景更不现实（还得再找
    // 一块具真屏意义的同源目标）→ 深浅拷贝【一律禁止】。
    shell_screen_t(const shell_screen_t&) = delete;
    shell_screen_t& operator=(const shell_screen_t&) = delete;
    ~shell_screen_t();

    uint16_t get_cell_width() const;
    uint16_t get_cell_height() const;
    uint16_t get_head_line_idx() const;
    // setter【必须 public】（调用方要能改头部/体段切分）；副作用：清屏 FB + cell_matrix 清零
    // （状态一变即应重绘，用 fg/bg 作底色）。变量本身仍 private（见上）。
    void head_line_idx_update(uint16_t new_idx, uint32_t fg, uint32_t bg);
    // 整屏清零（matrix 全部复位为「空格 + fg==bg==bg」+ FB 全幅 FillRect）。
    // 用途：进会话前把整块显存清干净——不信任任何残留（固件文本 / 上游 kout / 热重启的 VRAM），
    // 之后才开始打印。与构造/head 切换的副作用同源，拆出来作会话语义的显式契约。
    void clear_screen(uint32_t bg);
    // 通用填格：从网格 (x,y) 起连续 cols 个半角格 → 码点 cp（fg/bg）；同时复位 cell_matrix。
    //   cp == 空格 时退化为纯底色一次 FillRect；非空码点按【半角格】逐格绘字形(只取左半)。
    //   会碾过哨兵；两端的全角配对会被解开（含范围外那一半）。
    void fill_cells(Vec2i from, int cols, uint32_t cp, uint32_t fg, uint32_t bg);
    // 清到行尾：= fill_cells(from, cell_width - from.x, ' ', bg, bg)。本层契约：清空格 fg==bg。
    void clear_to_eol(Vec2i from, uint32_t bg);

    /**
     * print —— 本层唯一打印入口（单函数）。
     * 入参：
     *   start  : 起始【网格坐标】Vec2i(x=列, y=行)；列以半角格为单位。
     *   buf    : UTF-8 字节缓冲
     *   len    : 显式长度（**不以 '\0' 终止**；U+0000 仍是可拦控制字符）
     *   fg/bg  : 本次前景/背景色（BGRA8888）
     *   scroll : 本次调用【是否允许纵向推进】的总闸（见下方 3.0）
     * 返回：打印完后的【下一可开始位置】(网格坐标 Vec2i)。
     *   设计目的：连续滚动打印时，上一次的返回 vec 直接喂给下一次，天然衔接。
     *
     * scroll 位 = 「本次调用是否允许纵向推进」的总闸：
     *   scroll == true  → 终端语义：横向越界折行、纵向越界按需滚体段。
     *   scroll == false → 【纵坐标冻结】：本次调用 y 绝不改变。
     *       · 换行符（\n \r）当【空格】处理（推进 1 列，不下移）。
     *       · 横向越界不折行，【直接截断】；起始 y 越界则不输出。
     *       · 换行由调用者自理（可先取 get_cell_width/height 自行规划）——"咎由自取"。
     *
     * 落点规则：
     * 3.1 起始在头部区 [0, head_line_idx)：纵向下溢【不触发滚动，静默截断】（忽略 scroll 位）。
     * 3.2 起始在体段 [head_line_idx, cell_height)：纵向下溢按 scroll 位——true 滚体段，false 截断。
     * 3.3 起始在体段但已超出 cell_height（越界起始）：scroll=true 自动滚到倒数第一行；false 则不输出。
     * 3.4 横向越界：scroll=true 时【统一折行】（col + advance > cell_width → 折到下一行首列；
     *     半角 advance=1、全角 advance=2；全角不得跨行劈裂）；scroll=false 时截断。
     * 3.5 渲染单位：遇全角 lead 画整字（H×H 一次 blit，覆盖相邻两格）；遇哨兵槽跳过。
     * 3.6 滚动只作用体段（MoveUp 上移 height 像素，头部区不动）；新暴露的底行清为
     *     「空格 + 本次 bg」。(head_line_idx == cell_height 全头部属病态边界，不处理。)
     */
    Vec2i print(Vec2i start, const char* buf, size_t len, uint32_t fg, uint32_t bg, bool scroll);
};
