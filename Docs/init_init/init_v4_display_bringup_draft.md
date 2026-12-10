# init.elf 自建显示 bring-up 草案（2026-12-10）

> **状态：草案，未落地，不承诺过编译/过测试。**
> 本文只描述"如果要做，长什么样"：顶层入口、boot.cfg 旋钮、MMIO 驱动分层、
> 以及给 kernel/panic 的 GOP 契约产物如何保持不变。
> 设计方审核通过后才允许按本文改代码；每次修正的上下文进 git commit message。
>
> 触发背景（实测，2026-12-10）：本机固件 POST 阶段只初始化内屏 eDP，
> `GopProbe.efi` 枚举到 2 个 GOP 实例，`modes[0]` 均为 2560×1600，
> `[1]` 带 CSO EDID、`[0]` 无 devpath 无 EDID —— **外接 HDMI 无 GOP 实例**。
> 固件世代不点 HDMI，但 Linux(xe) 自己做了完整 modeset，所以"外屏在用"。
> 结论：想在 SparrowOS 启动链里用外屏，必须自己写 MMIO 驱动。

---

## 1. 目标与非目标

### 目标

1. init.elf（**ExitBootServices 之后**）用自己的 MMIO 驱动，按策略选择一个显示口，
   完成最小 modeset，点亮相应屏幕。
2. 产出**与现行 GOP 契约完全一致**的交接物，kernel.elf / panic.elf 一行不改。
3. 所有行为由 `/boot.cfg` 旋钮控制；init.elf 内部**不得出现任何实体机特化信息**
   （面板厂牌、EDID mfg、DDI 编号、分辨率常量都不行）。
4. 失败永不黑屏：建立新口失败就回退固件遗留帧缓冲或走 UART/ring 日志。

### 非目标（本期明确不做）

- 热插拔 / 运行期 modeset（init 跑完就交接，之后不再管）
- HDMI 音频、DSC、FRL、多屏同显
- 面板背光调节、PSR、DRR
- 固件侧 VBT patch（另一条路，见 §11）

---

## 2. 现状与硬约束（决定架构的事实）

| # | 事实 | 影响 |
|---|---|---|
| 1 | init.elf 在 `ExitBootServices` 之后进入（loader 先 EBS 再跳 `init_main`） | **没有 gBS / GOP / Print**；只有轮询 UART、ring、TSC/HPET |
| 2 | init 已有 `mmu_partition P1` + `P1.vbase_alloc_map()`，可自映射任意 MMIO（WC/UC） | 显示寄存器访问不需要新造轮子 |
| 3 | init 已有 PCIe ECAM 扫描（`nvme_pci_scan.cpp`）与 port I/O | 能找到 `00:02.0` 并映射 BAR0 |
| 4 | 当前屏幕来自 `pass_through_device_info`（loader 从固件 GOP 抄来） | 自建 bring-up 后这个来源降级为"回退选项" |
| 5 | `gop_info blob 0x20` + `gop_framebuffer mem` 是 kernel/panic 的唯一图形来源 | 产物格式必须原样保持 |
| 6 | 固件把 scanout 缓冲放在 DSM/stolen（本机 `0x7A800000`），且已进 GGTT | 复用同一 PA 就**不必自己管 GGTT** |
| 7 | VBT 的 `boot_display` 字节 = 0（default=LFP），外接口从未被点亮 | 没有可"选择"的现成实例，必须自己编程 DDI/PHY |

> 约束 1 决定了：**这不是"选屏"，是"写一个精简显示驱动 + 一个策略层"**。
> 选屏逻辑只有几百行；点屏是主体工作量。

---

## 3. 总体分层

```
                    ┌──────────────────────────────────────────────┐
   boot.cfg ───────▶│  L5 策略层  display_policy                   │ 纯逻辑，可单测
                    │   probe 结果 → 选口 → 选 mode → 回退链        │
                    └───────────────┬──────────────────────────────┘
                                    │ display_port_t（抽象）
                    ┌───────────────▼──────────────────────────────┐
                    │  L4 显示口驱动  display_port                 │
                    │   internal(DDI) / external(DDI+HDMI TMDS)     │
                    └───────────────┬──────────────────────────────┘
                    ┌───────────────▼──────────────────────────────┐
                    │  L3 引擎编程  pipe/transcoder/plane/watermark │
                    └───────────────┬──────────────────────────────┘
                    ┌───────────────▼──────────────────────────────┐
                    │  L2 电源/时钟  PWR_WELL / CDCLK / DBUF / PLL  │
                    └───────────────┬──────────────────────────────┘
                    ┌───────────────▼──────────────────────────────┐
                    │  L1 寄存器原语  rd32/wr32/wr32_masked/wait    │
                    └───────────────┬──────────────────────────────┘
                    ┌───────────────▼──────────────────────────────┐
                    │  L0 平台接入  ECAM→BAR0 映射 / TSC 超时       │
                    └──────────────────────────────────────────────┘

  产出：display_result { gop_info(32B), fb_pa, fb_va, 已点亮的口 }
        → phase_3b / init_init 用它填 gop_framebuffer + gop_info 资产
```

---

## 4. 代码层顶层入口

### 4.1 新模块

```
src/init/core_hardwares/display/
    display_bringup.h        // 对外唯一入口 + display_result
    display_bringup.cpp      // 编排：策略 → 端口 → 引擎 → 结果
    display_policy.h/.cpp    // L5 纯逻辑（不碰 MMIO，可 host 测试）
    display_port.h/.cpp      // L4 端口抽象与实现
    display_engine.h/.cpp    // L3 pipe/transcoder/plane
    display_power.h/.cpp     // L2 PWR_WELL/CDCLK/DBUF/PLL
    display_regs.h           // L1 原语 + 寄存器偏移常量
    display_probe.h/.cpp     // EDID/DDC+AUX 读取、HPD 判定
    display_types.h          // 通用结构（端口类别、mode、结果）
```

命名遵循现有 `core_hardwares/` 风格；不引入全局 C++ 构造（沿用 `.bss` + 显式 Init）。

### 4.2 对外入口（唯一）

```cpp
// display_bringup.h
struct display_result {
    GlobalBasicGraphicInfoType info;   // 32B，布局见 primitive_gop_types.h
    vaddr_t  fb_va;                    // init 页表里的 WC 映射 VA
    bool     valid;
    uint8_t  port_kind;                // internal / external / firmware_fallback / none
    uint8_t  log_lines;                // 决策横幅行数（观测用）
};

// 在 Phase 1 "MMIO 自映射" 之后、InitGop::Init 之前调用。
// 成功/失败都必须返回，绝不 halt（显示不是启动的必要条件）。
display_result display_bringup_run(const BootInfoHeader_v2* header,
                                   mmu_partition* P1);
```

### 4.3 接线点（`init_init.cpp` Phase 1 段）

现状（约 594–641 行）：

```cpp
// 扫描 pass_through → 映射固件 FB → InitGop::Init(gfx, fb_va)
```

改为：

```cpp
// ── MMIO 自映射段之后 ──
display_result disp = display_bringup_run(header, &P1);
if (!disp.valid) {
    // 回退：沿用固件 pass_through 的 FB（现有逻辑），再不行则无屏
    disp = display_firmware_fallback(header, &P1);
}
if (disp.valid) {
    g_display_result = disp;          // init .bss 全域保存，phase_3b 复用
    InitGop::Init(&disp.info, disp.fb_va);
} else {
    init_printk("display: no usable output, headless boot");
}
```

`phase_3b::build_gop()` 与 `init_init` 的 `gop_info` 登记改为**优先读
`g_display_result`**，只有 `valid == false` 时才走旧的 `pass_through` 扫描：

```cpp
const GlobalBasicGraphicInfoType* gfx = display_result_info_or_passthrough(header);
```

> **契约不变性**：`gop_info blob 0x20` 的名字/尺寸、`gop_framebuffer mem` 的
> `vm_interval` 语义、`InitGop::Init` 的入参类型都不变。消费方
> （`exec_env_prepare.cpp`、`phase_4_panic_prepare.cpp::handover_screen`）
> 零改动，这是本方案成立的前提。

---

## 5. boot.cfg 旋钮

### 5.1 设计原则

- 键名/类型/归属只登记在 `src/include/boot/boot_cfg.h` 的 `BOOT_CFG_SCHEMA`；
- 全部 `BOOT_CFG_OWNER_INIT`；
- **默认值 = 维持现状**（`source = firmware`），不做任何硬件动作；
- 实体机特化只允许出现在 `/boot.cfg` 的**取值**里，不允许出现在 init.elf 代码里。

### 5.2 建议键表（草案）

| 键 | 类型 | 默认 | 语义 |
|---|---|---|---|
| `display.source` | TEXT | `firmware` | `firmware` = 完全沿用现状；`own` = 自建 bring-up |
| `display.policy` | TEXT | `internal_only` | `internal_only` / `internal_first` / `external_first` / `external_only` |
| `display.mode` | TEXT | `auto` | `auto` = EDID preferred；或 `1920x1080@60` 形式 |
| `display.fallback` | TEXT | `firmware` | 自建失败后：`firmware` = 用固件遗留 FB；`none` = 无屏 |
| `display.debug` | BOOL | `0` | 1 = 每个阶段打一行寄存器级日志（会显著变慢） |
| `display.force_edid` | TEXT | 空 | 可选：`MFG:PRODUCT`（如 `HKC:9238`）强制优先该 EDID；空 = 不强制 |
| `display.fb_source` | TEXT | `firmware` | `firmware` = 复用固件 scanout PA；`alloc` = 自己分配 DRAM（需 GGTT，预留） |

说明：

- `display.force_edid` 是"把实体机信息放配置里"的合法出口——
  代码里只有"解析 EDID 并按 mfg:product 匹配"的通用逻辑。
- `display.policy` 的判定依据来自 **VBT child device 的
  `DEVICE_TYPE_INTERNAL_CONNECTOR` 位**（`0x1000`），不是厂牌名。
  VBT 由 loader 作为资产带入（见 §11 待定项），init 只做通用解析。
- `display.mode = auto` 时取 EDID preferred timing；显式模式只允许
  在 VBT/EDID 通用 DTD 里存在的项，不存在则回退 auto。

### 5.3 schema 落地改动（两处）

1. `BOOT_CFG_SCHEMA` 增加上述行（`BOOT_CFG_VAL_TEXT` / `BOOL`）；
2. `boot_cfg_t` + `BOOT_CFG_DEFAULT` 增加对应字段；
3. `init_boot_cfg.cpp` 只落地 `OWNER_INIT` 的键（现有机制，无需改）。

> 注意：`display.mode` 之类是**有界文本**，沿用 `BOOT_CFG_TEXT_STR_MAX`；
> 语义校验在消费端做，非法值 = 丢弃并计 invalid，不 halt（现行纪律）。

---

## 6. 底层 MMIO 驱动分层

### L0 平台接入

- 用现有 ECAM 扫描定位 `00:02.0`，读 BAR0（64-bit MMIO）；
- `P1.vbase_alloc_map({0, bar0>>12, npages, KSPACE_RW_UC_ACCESS})` 映射；
- 超时统一用 TSC（`init_tsc_probe` 已就绪），不用 gBS Stall；
- 注意：BAR0 是 UC；显示引擎寄存器与 GGTT 窗口都在其中，**不要**用 WC。

### L1 寄存器原语（`display_regs.h`）

```cpp
uint32_t dreg_rd(uint32_t off);
void     dreg_wr(uint32_t off, uint32_t v);
void     dreg_wr_masked(uint32_t off, uint32_t mask, uint32_t v);
bool     dreg_wait_bits(uint32_t off, uint32_t mask, uint32_t want,
                        uint32_t timeout_us);   // 失败返回 false，绝不死等
```

纪律：每个 wait 都有超时；超时返回 false 由上层决定回退，**禁止 while(true)**。

### L2 电源/时钟

| 单元 | 寄存器域 | 说明 |
|---|---|---|
| PWR_WELL | `0x45400` 区 | DDI/aux 电源井；先查固件是否已上电，避免重复关断 |
| CDCLK | `0x42000` 区 | 读现有 CDCLK，只在不足时改；改前查 DBUF |
| DBUF | `0x46000` 区 | slice 分配；复用固件已分配则跳过 |
| PLL | `0x46000/0x16xxxx` | DDI PLL 频率 = mode 像素时钟 |

**MVP 原则**：固件已经为 eDP 配好 CDCLK/DBUF，点 HDMI 时**先复用**；
只有读回的时钟不足以支撑目标 mode 时才重配。

### L3 引擎编程

- pipe / transcoder / plane 选择：优先找固件未占用的 pipe；
- 写 plane surface = 帧缓冲 PA（GGTT 已由固件建立时直接写 PA）；
- 顺序：先配 pipe/plane → 再开 transcoder → 最后开 DDI；
- 每个阶段读回状态位确认，失败即停，不继续往下写。

### L4 显示口驱动（`display_port_t`）

```cpp
struct display_port_ops {
    bool (*probe)(port*);          // EDID 可读？HPD？
    bool (*read_edid)(port*, uint8_t buf[128]);
    bool (*set_mode)(port*, const mode*);
    void (*disable)(port*);
};
```

- `internal`：DDI 输出，按 VBT 给的 eDP 参数（power_seq、link rate、lane 数）；
- `external`：DDI + HDMI TMDS，**只做 TMDS 8b/10b，不做 FRL**；
- EDID 走 DDC（GMBUS）或 AUX，按口类型选。

### L5 策略层（`display_policy`，纯逻辑）

```cpp
struct probe_item { port_kind kind; bool present; edid_summary edid; };
display_decision decide(const display_cfg* cfg,
                        const probe_item* items, uint32_t n);
```

决策顺序（示例 `external_first`）：

1. 枚举 external 口 → 有 present 且 EDID 可解析 → 选它（`force_edid` 命中优先）；
2. 否则枚举 internal 口 → present → 选它；
3. 都不行 → `fallback` 决定走固件 FB 还是 headless。

判定 **present** = EDID 头 `00 FF FF FF FF FF FF 00` 可读，而不是靠 lid/EC。

---

## 7. 交付契约（不变式）

| 资产 | 名字 | 生产方 | 消费方 |
|---|---|---|---|
| `gop_info blob 0x20` | 不变 | init（`display_result.info`） | kernel `exec_env_prepare` |
| `gop_framebuffer mem` | 不变 | init（`phase_3b`） | kernel `RawFB_t` |
| `bbs->screen` / `bbs->gop` | 不变 | init `phase_4_panic_prepare` | panic |

硬性要求：

1. `gop_info` 必须恰好 32 字节且字段顺序不变（`primitive_gop_types.h` 已有
   `static_assert`，`asset_names` 里 `0x20` 已有对应断言）；
2. `FrameBufferBase` 必须 4K 对齐、`FrameBufferSize` 覆盖
   `PixelsPerScanLine × height × 4`；
3. `pixelFormat` 只允许 `PixelBlueGreenRedReserved8BitPerColor`
   （`InitGop::Init` 与 panic `handover_screen` 都只认这一种）；
4. `gop_framebuffer` 的 `vm_interval` 必须是 WC 映射的真实 VA。

> 只要守住这四条，kernel/panic 侧不需要知道"屏幕是谁点的"。

---

## 8. 失败与回退（永不黑屏）

```
own bring-up
   ├─ 成功 → 用新口，gop_info 指向它
   ├─ 任一步超时/读回不符 → 停止，不写后续寄存器
   │     ├─ fallback=firmware → 用 pass_through 的固件 FB（现状路径）
   │     └─ fallback=none     → headless（UART/ring）
   └─ 策略判定无可用口 → 同上
```

两条纪律：

1. **不拆固件已点亮的 pipe**：新口验证成功后才决定是否关旧口；
   MVP 阶段干脆不关（多一个 pipe 亮着不致命）。
2. **bring-up 期间日志只走 UART/ring**：`InitGop::Init` 还没跑，
   不能依赖屏上输出。

---

## 9. 观测性

- `init_printk` 每个阶段一行：`display: source=own policy=external_first`
  → `port=external edid=HKC:9238` → `mode=1920x1080@60` → `fb=0x...`
  → `engine: pipe=2 trans=A ddi=B`；
- `display.debug=1` 时追加寄存器读写日志（含超时点）；
- 最终一行固定格式，便于 CI/串口抓取：
  `display: result=<port_kind> fb=0x%lx %ux%u pitch=%u fmt=%u`。

---

## 10. 分阶段落地（建议）

| 阶段 | 内容 | 验收 |
|---|---|---|
| S0 | 冷启动 + 显示器唤醒重跑 `GopProbe` | 排除"外屏当时不在"的误判 |
| S1 | 只做策略层 + 现有实例选择 + 决策横幅 | 日志可见 policy 生效，行为不变 |
| S2 | 口探测（EDID/DDC）上线，只打印不点屏 | 能正确分类内/外口 |
| S3 | internal 口自建 modeset（复用固件 FB PA） | 不依赖固件也能点亮内屏 |
| S4 | external 口 TMDS modeset | 外屏在 SparrowOS 阶段点亮 |
| S5 | 回退链与 headless 打磨 | 断线/失败不黑屏 |

每阶段独立可回滚；S3/S4 允许长期停留（不必追求一次到位）。

---

## 11. 待设计方拍板（未决）

1. **VBT 来源**：loader 把 `IntelGopVbt` 当资产带入（推荐，init 无需 AML 解析）
   vs init 自己从 ACPI OpRegion 取 vs 只在 boot.cfg 里给端口表。
2. **帧缓冲来源**：复用固件 scanout PA（MVP，省 GGTT）vs 自己分配 DRAM
   （干净但要写 GGTT 页表）。
3. **是否允许保留 eDP pipe**：MVP 倾向"不关"，需确认是否违反"单屏"目标。
4. **`display.force_edid` 是否算"泄露实体机信息"**：按本文理解它属于
   配置取值而非代码，需设计方确认边界。
5. 是否需要在 `boot_cfg.h` 之外新增 `display.*` 的 `static_assert` 约束表。

---

## 12. 附：本机证据摘要（供复核）

- `GopProbe.efi`（`edk2/GopProbePkg`）实机输出：
  `Total GOP instances: 2`，`[0]` 无 devpath 无 EDID，`[1]` devpath
  `PciRoot(0x0)/Pci(0x2,0x0)/AcpiAdr(0x80011400)` + `EDID mfg=CSO model=0x1615`，
  两者 `modes[0]=2560x1600`；`ConOut` 绑在文本句柄上（非 GOP 句柄）。
- VBT block2：`boot_display = 0x0000`（default=LFP），child table 含
  eDP×2 / HDMI / DP×3，HDMI 的 `dvo_port = HDMIB(1)`。
- Linux 侧同时 `eDP-1 connected/disabled`、`HDMI-A-1 connected/enabled`，
  lid=closed —— 与"固件只点 eDP、OS 自己点 HDMI"一致。
