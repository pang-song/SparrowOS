# SHELLSCREEN —— kshell_v2 的 SCREEN 前端（执行层）

> 状态：**draft v2（2026-09-23 重做）**。起点「RawFB → DeepSeek vision API」，中途漂到 vFB 验收层，最终收束到本层。
> 阅读法：**§2 已决策 = 已拍板**（依此写代码）；**§6 待决策 = 显式空位**（未拍板前不视为 spec）。
> **本层「灵魂」= `shell_screen_cfg_t`**（见 §4）——执行层的一切行为从它长出来；其余皆可改。
> 落点：`src/include/shell/shell_screen.h`（现为旧骨架，含**已作废**的旧契约，待按 §3/§4/§5 重写）。
> 相关：`README.md`（kshell_v2 总览）、`MAGIC_BP_FRONTEND.md`、`../CICD/kshell_magic_port.md`、`../text_console_design.md`。

---

## 1. 一句话定位

**ShellScreen = kshell_v2 的 SCREEN 前端，是「执行层」**：往一块 RawFB 里画 / 合成**文本与布局**。
`shell_screen_cfg_t` 是本层的灵魂。

分层（四者别搞混）：

| 层 | 载体 | 角色 | 备注 |
|---|---|---|---|
| 裸帧缓冲 | `RawFB_t`（`primitive_gop.h`） | 像素内存 + 几何 + 绘制原语 | 与真屏解耦、可多实例 |
| **验收层** | **vFB**（`vfb.h`，已落地） | 只造/销/点名 vFB，**不画** | 命令组 `vfb` |
| **执行层** | **ShellScreen**（本文） | 往 RawFB 画文本/布局 | 命令组 `vsh`（未落地） |
| early/panic 文本 | `textConsole` | 固定 cell、**有状态**色 | 另一条路，互不迁就 |

命令一律以 `v` 开头（vfb / vsh），与真屏前端解耦。

---

## 2. 已决策（D 系列）

**D1｜分层定位**：ShellScreen = 执行层；vFB = 验收层；`RawFB_t` = 裸帧缓冲。三者配对，不互相越界。

**D2｜编码契约：统一 UTF-8。**
- 前提：本机一切文本皆 UTF-8（「马屁股效应」），且内核运行在**不缺内存**的 PC 上 → **不为省内存做任何编码侧妥协**（"一力破万法"）。
- **UTF-8 字节 → 码点** 是本层**唯一的转换**：纯前缀码位运算，**零表、零查表**。
- **只处理 1–3 字节段 = BMP = U+0000–U+FFFF**；**4 字节段（U+10000+）明确不支持** → 码点 > 0xFFFF 一律 tofu / 丢弃。

**D3｜索引恒等**：**`idx = 码点`**。零码表、零查表、零函数指针、零编解码。
- ⇒ 原「码表形态」议题**整体消解**（既不要 `code_to_idx` 函数指针，也不要 Unicode↔GB 大表）。
- ⇒ `bitmap_layout_t` **无任何行为字段**，纯数据（无魔数、无策略）。

**D4｜字体数据 = 定长、码点索引、稠密 BMP 数组**（65536 槽）。
- 寻址：`字形 = data + 码点 * bytes_per_char`。**定长 stride 是"恒等索引"能成立的前提。**
- 规模（`65536 × bytes_per_char`）：16×16 → **2 MiB**；24×24 → **4.5 MiB**；32×32 → **8 MiB**。
- 约束：`px_w` 必须是 8 的倍数（点阵按字节对齐）。
- 取舍：RAM 不限 → **稠密、不优化、不留索引表**；size 的唯一现实约束是**进 `.rodata` / initramfs 的启动镜像体积**（8 MiB 亦不阻塞）。

**D5｜颜色无状态**：每次渲染调用**入参**给 `fg` / `bg` **原始 dword**（RawFB 为 BGRA8888，字节序 B,G,R,X）；`cfg` **不带色**。与 textConsole 的有状态色路线**不强行统一**。

**D6｜归一化在构建期**（`font_packer`，宿主侧）：
- 吃源（Unifont `.hex` 或 HZK），吐**定长、码点索引、稠密 BMP** 的 blob。
- 半角字形**归一进全角格**（左对齐 + 补空），使全表**单一 stride**。
- 运行期**零解包、零临时分配、零码表**。

**D7｜与 textConsole 分权**：`ter16x32_data` 归 **textConsole 独占**；`shell_screen_cfg_t` **不得**对其有编译期依赖。ascii 的来源策略归 `font_packer`。
  *（2026-09-24 更新：kernel 侧 textConsole 已换装**内联 unifont 半角 8×16**（`unifont_embed.{h,cpp}`，只画 0~0x7F）——`ter16x32_data` 仅余 init.elf 一次性跳板使用；本条对 kernel 侧事实失效，分权对象改为「unifont 两消费方（textConsole / kshell_v2_screen）共享同一 blob、互不私藏」。）*

**D8｜`shell_screen_cfg_t` = 本层灵魂**：见 §4；**必须含 `RawFB_t* front_end;`**。

---

## 3. 数据类型

```cpp
// 运行期视图：定长、码点索引的常量字形库（借用，不拥有；生命周期归构造者）
struct bitmap_layout_t {
    const void* data;            // blob 基址；字形 = data + 码点 * bytes_per_char
    uint16_t    px_w, px_h;      // 字形格（px_w 为 8 的倍数）
    uint16_t    bytes_per_char;  // = px_w * px_h / 8
    bool        msb_first;       // 位序（packer 归一，通常 true）
    bool        row_major;       // 行主序（packer 归一，通常 true）
    // 码点即索引：base = 0，count = 0x10000（BMP）—— 硬约定，不入结构（D3）
};

// 诊断 + 防错配；layout 为借用视图
struct font_descriptor_t {
    const char*            name;    // "unifont16" / "hzk32-reindexed" ...（可空）
    const bitmap_layout_t* layout;
};
```
> 注：D3 之下，**`code_to_idx` 函数指针不再需要**。若将来出现"索引 ≠ 码点"的字库（分区 / 稀疏），再议是否加一个策略叶——**当前不加**（不做过度工程化）。

---

## 4. `shell_screen_cfg_t`（本层灵魂）

```cpp
struct shell_screen_cfg_t {
    RawFB_t*          front_end;  // 【必有】渲染目标（借引用，非拥有）
    font_descriptor_t font;       // UTF-8 码点字库（BMP 稠密）；半/全角方案见 P1
    // ⚠️ 显式空位（P1）：网格 cell / 基线 / 文本区 —— 暂不谈，但留位
};
```
**无颜色字段**（D5）。

---

## 5. 渲染契约（写死条款）

1. **输入**：UTF-8 字节流 → 解码为码点（零表）。
2. **4 字节拒绝**：码点 > 0xFFFF → 吐 tofu（或丢弃），**绝不越界索引**。
3. **控制字符**（`\n \r \t \b \0`）：**渲染器自行拦截**（换行 / 制表 / 退格），**不得**当普通字形画（它们在数组里是空字形）。
4. **代理区 / PUA / 未分配码点**：合法 UTF-8 永不产生代理码点；PUA 极少用；未分配留空 → 天然 tofu。**不做任何针对性优化。**
5. **颜色**：每次调用入参 `fg` / `bg`（原始 dword，D5）。
6. **寻址**：`data[码点]`，定长；码点 ≥ 0x10000 即回条款 2。
7. **整屏清零（`clear_screen(bg)`）**：matrix 全复位为清空格 + `front_end` **全幅**
   `FillRect`（含 cell 网格外的余量）。会话语义要求「进会话（打印）之前先整屏清零」——
   不信任任何残留（固件文本 / 上游 kout / 热重启没清的 VRAM）。

---

## 6. 待决策（P 系列，显式空位）

| # | 项 | 现状 / 待定 |
|---|---|---|
| **P1** | **半/全角混排与网格（cell / 基线 / 文本区）** | 若半角归一进全角格 → 全表**单一格**、网格天然统一（最简）；若保留双宽（ASCII 窄、更好看）→ 需**双阵列或宽度标记**。**需拍。** |
| **P2** | 叠加语义 | `bg` 的"只压 1-bit、不清底（叠加）"如何表达——透明哨兵 or `overlay` 标志？**不定会成隐形约定。** |
| **P3** | 运行时态归属 | `shell_screen_t`：光标 / 脏区 / 滚动。cfg = 不可变构造元数据；**逐项归属表待写**。 |
| **P4** | 字号终值 | 16 / 24 / 32？决定 blob 2 / 4.5 / 8 MiB 与观感。 |
| **P5** | 字体源落地 | **Unifont `.hex`**（16×16 现成、码点直寻址）vs **HZK 构建期重排**（24/32，packer 侧借 iconv 生成码点序）；产物进 `.rodata` 还是 initramfs；descriptor 由 `kthread_ymir` 还是 `vsh` 构造。 |

> **已消解**（记录于此，防重开）：
> - 原「码表形态」议题 → D3 恒等索引消解。
> - 原「命名 FE → target」 → 定名 **`front_end`**（D8）。
> - 原「解包发生点」 → D6 归构建期。

---

## 7. 落点清单（待实施）

1. `src/include/abi/bitmap_font.h`（`bitmap_layout_t` + `font_descriptor_t`；kernel / init 两 elf 共用）
2. `build_utils/font_packer/`（`.hex` / HZK → 定长码点稠密 blob + 断言；照 `initramfs_builder` 结构）
3. CMake 接线（产物进 initramfs 或 `.rodata`）
4. `src/include/shell/shell_screen.h` 按 §3/§4/§5 重写（旧骨架含作废旧契约）
5. （后续）`vsh` 命令组

---

## 8. 锚点

- 产出：2026-09-23 会话（RawFB → vision API 起点；vFB 验收层落地；本层元数据重做）。
- 实测依据：HZK24 = 8836×72B（24×24，**列主序**）；HZK32 = 8836×128B（32×32，**行主序**，commit `35f87fd`）；
  `ter16x32_data[256][32][2]`（16×32，行主，MSB-first）。GB2312 索引 `(qu-0xA1)*94+(wei-0xA1)`，无文件头。
- 候选源：**GNU Unifont** 18.0.01（2026-09-16）—— `.hex` 按**码点直寻址**、覆盖**整个 BMP**、双宽 8×16 / 16×16、
  许可 GPL2+字体豁免 或 OFL-1.1；本地 `archlinuxcn/bdf-unifont` / `otf-unifont`。
  其他：文泉驿点阵宋（`wqy-bitmapfont`，PCF/Unicode）、缝合像素字体 Fusion Pixel（OFL-1.1，8/10/12px）。
- 相关落地：`src/include/shell/vfb.h` + `src/utils/vfb.cpp`（vFB 验收层，已端到端验证）；
  `RawFB_t` 解耦见 commit `cb0715d`（GfxPrim 静态类 → 可多实例裸帧缓冲）。
