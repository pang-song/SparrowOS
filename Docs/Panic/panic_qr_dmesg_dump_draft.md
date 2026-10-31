# Panic 屏：QR/dmesg 快信道 + 遗言状态面板 设计草案

> 版本：**v2 — 2026-09-20**
> 前身：v1（2026-08-04，仅"dmesg 压进 QR 带走"）
> 本次性质变更：**① 重定位**——QR 与 NVMe 全量 dump 是**并行双信道**，不是"被替代"；
> **② 并入**——panic 屏合成器 / 遗言状态面板 / 幽默横幅（烘焙图）。

---
<!-- 审慎不落地的记录。设计方已确认大方向，实现细节可被覆盖。
     状态：draft，不承诺过编译、过测试。升级 spec 需过编译+测试+冷却。 -->

## 0. 一句话

panic 时把屏幕当成一次**现场直播**：**先**甩出 QR（尾部 dmesg，手机即拍即得），
同时开一块**遗言状态面板**盯着各条转储信道（NVMe 全量 dump / 以太网广播 / QR）的进度，
标题位贴一张**离线烘焙的幽默横幅**（「哦豁系统完蛋了😰」）。

## 1. 背景与动机

现状 panic 的信息出口是 GOP 文本控制台 + 串口：信息密度低、一屏放不下、要手动抄录。

v1 的解法是"dmesg 压进 QR，拍照带走"。这一层依然成立，但**定位要修正**：见 §2。

## 2. 与 NVMe 全量 dump 的关系：**并行，不是替代**（本次核心修正）

`panic_nvme_dram_dump_draft.md`（已删除，见 git 历史）把本文档列入了"降级/被替代"。**撤回该判定**：

| | QR/dmesg **快信道** | NVMe **全量 dump** |
|---|---|---|
| 内容 | dmesg 尾部 / 摘要报告（压缩后单码 ≤2953B，多片 ~十几 KB） | 整个物理 DRAM（页表/全局量/栈/PT/dmesg/现场寄存器） |
| 前置 | 无（纯本地：屏 + 拍照） | 有盘 + 控制器 CTRL_READY + 尾部预留区 |
| 用时 | 毫秒级（当场可拍） | ~15–20s（32GB 估） |
| 分析门槛 | 手机 + 宿主解码脚本，**零构建树依赖** | 需 kernel.elf + DWARF + 宿主工具链 |
| 失效面 | 拍照糊了 | 无盘 / 盘挂 / 控制器卡死 / dump 中途失败 |

**并行语义（"先尝鲜，再重型分析"）**：
- QR 是**第一时间尝一口**：现场即得、无需盘、无需等宿主工具链。哪怕全量 dump 稍后成功，QR 也已经把"崩溃瞬间的一屏"钉在证据里。
- 全量 dump 是**事后重武器**：信息量碾压，但慢、且可能失败。
- **二者互为兜底**：dump 失败时 QR 仍在；QR 拍不清时 dump 在。

→ 结论：**qr_dmesg 不降级**，与 nvme_dram_dump **并列**。
（`panic_qr_self_parse_draft.md` 仍是本文档的**内核侧自解析扩展**，承接关系不变。）

> 待办：`panic_nvme_dram_dump_draft.md`（已删除，见 git 历史）开头那段"使以下三篇进入降级通道"里，
> `panic_qr_dmesg_dump_draft.md` 一条应改为"**并列双信道**"（本次未擅改，待设计方点头）。

## 3. 现状 panic 管线（已考古确认，集成前提）

```
入口（~30 处）：exceptions_handler、FPA/kpool/AddresSpace、scheduler、
                lapic/ioapic/DMAR、x86_vecs_deliver_mgr、kinit
  │
  ▼ Panic::panic(behaviors, message, context, panic_info, arg5)   src/arch/x86_64/panic.cpp:109
  panic_winner.add_ka(1) 抢 0                     ← 原子争胜者（prev==0 者干活）
  GlobalKernelStatus>=SCHEDUL_READY → broadcast_halt()   ← IPI_HALT(252) 冻结其它核
  每核 disable_blackbox(PT)                       ← 停处理器 trace
  胜者:
    GlobalKernelStatus=PANIC
    resources_shift()                            ← far retfq 重载 CS/段寄存器（GS 被拍平）
    填 will（magic/panic_seq/Whistleblower/KURD 或 err_locator）
    // write_will()  ← 当前被注释，未落地
    bsp_kout 打印: [KURD]/[ERR_LOCATOR] → message → PANIC ON → dumpregisters
                → RIP 符号 → else_trace 回溯 → task tid
  cli; hlt                                       ← 停机
```

**插入点：胜者打印块之后、`cli; hlt` 之前。**

关键前提（决定设计约束）：
- `resources_shift` 已把 GS 拍平 → **panic 路径不能依赖任何 GS 槽位 / 带 pid 的锁**
- kout 在 `PANIC` 态跳过锁、统一走各后端 `panic_write`
- `DmesgRingBuffer` 持 2MB 环形 dmesg（`log_buffer`，`panic_write` 已持续灌入）
- `GfxPrim` 已 Init（backbuffer + Flush，BGRA32），可用 PutPixel/FillRect/Blit
- 胜者独占全机（其它核已 IPI_HALT）→ 快照 dmesg 可免锁
- NVMe / 网卡状态：见各自驱动；panic 时一律**轮询**、**零分配**、**禁调度器**

## 4. 目标屏布局（直驱 GfxPrim，分区合成）

```
┌───────────────────────────────────────────────────────────────┐
│  [幽默横幅]  <- 离线烘焙图，Blit 贴上去（哦豁系统完蛋了😰）      │
│                                                               │
│  [崩溃摘要]  KURD / err_locator / RIP+符号 / else_trace 首帧    │
│              （文本，走 text_console 直驱）                    │
│  ┌───────────┐  [遗言 · 转储通道状态面板]                       │
│  │           │   NVMe 全量 dump : ████████░░ 78%  12.3s @1.9GB/s │
│  │    QR     │   以太网 SpDB 广播: 未检出网卡                    │
│  │ (dmesg 尾)│   QR(dmesg 快照) : ✔ done                        │
│  │           │   will/panic_seq : #0007                          │
│  └───────────┘                                                 │
└───────────────────────────────────────────────────────────────┘
```

三个区域解耦，各自独立刷新：

1. **幽默横幅**（横幅区）：一张**离线烘焙的裸图**，`GfxPrim::Blit(pos, &GfxImage)`。
   **不走字库、不走 Unicode 管线**——省内存、且可离线自由排版上色（见 §8.4）。
2. **QR 区**：dmesg 尾部 → zstd → QR（§6/§8.1）。
3. **遗言状态面板**：各转储信道注册 + 进度上报（§8.3）。
   文本用 `text_console` 直驱（`PutChar`），**进度条/分隔线**用 `GfxPrim::FillRect`。

## 5. 已拍板决策

| 项 | 决策 | 理由 |
|----|------|------|
| 信道定位 | QR 与 NVMe dump **并列** | §2 |
| 渲染顺序 | **QR 先渲染**（先尝鲜），再跑重型 dump | 保证 info 第一时间上屏，不被 dump 卡住 |
| 压缩 | **zstd**（Linux 内核内嵌版） | 压缩率最狠；`lib/zstd` 在盘且为 freestanding 设计 |
| 分发 | **单 QR 截断**（多片是 self_parse 的扩展） | 贴近 Linux `drm_panic`，实现最简 |
| EC 等级 | **L** | 最大容量 2953B |
| 幽默横幅 | **离线烘焙图 + Blit**，**不养字库** | 固定短语不值得为它上 emoji/CJK 管线 |
| 面板内容 | 转储**通道级**进度（NVMe/eth/QR） | "遗言"= 各条信道有没有把现场带出去 |
| 屏驱动 | 直驱 `GfxPrim` + `text_console`（**不走 ShellScreen**） | panic 时 kshell 已死，无并发顾虑 |

## 6. 数据流 / 时间线（关键：先尝鲜）

```
panic → 胜者冻结CPU / 关PT / resources_shift → 现有文本打印
  │
  ├─[新] ① 渲染幽默横幅 + 崩溃摘要头          GfxPrim::Blit + text_console   → Flush
  ├─[新] ② QR：DmesgRingBuffer::snapshot_latest() → zstd 压缩（迭代截断）
  │        → payload → QR 编码 → GfxPrim 绘制   → Flush   ★ 先上屏（尝鲜完成）
  ├─[新] ③ 开遗言状态面板（初始各通道 pending） → Flush
  ├─[新] ④ 若 NVMe CTRL_READY：panic_nvme_dump_ram(进度回调)
  │          每 N MB / 每 2s → 回调重绘面板 → Flush
  ├─[新] ⑤ 若网卡在手：以太网(SpDB)广播转储（尽力）→ 面板更新
  └─[新] ⑥ 面板标 done → cli; hlt
```

**要点**：② 必须在 ④ 之前完成并 Flush——否则一次 15–20s 的全量 dump 会把屏幕冻结在"什么都没有"的状态上，
最坏情况下 dump 卡死，屏上一片空白、拍无可拍。

## 7. Payload 格式（宿主/内核共同契约）

沿用 v1 的 32B 定长头 + zstd 帧（自描述）。`panic_qr_self_parse_draft.md` 的 v0.2（56B，含 build-id/fragment）
为其超集，本管线保持 v1 头即可向后兼容。

```
offset  大小  字段              说明
0       8    magic            0x535057515A535452 ("SPWQZSTR")
8       1    version           0x01
9       1    flags             bit0=截断; bit1=zstd
10      2    reserved          =0
12      4    raw_len           原始 dmesg 字节数（未压缩）
16      4    comp_len          zstd 帧字节数
20      4    crc32             原始字节的 CRC32
24      4    panic_seq         will.panic_seq
28      4    reserved          =0
32      …    zstd 帧           压缩的 dmesg 尾部
```

## 8. 组件设计

新增 OBJECT 库 `src/arch/x86_64/panic_qr/`（`panic_qr_module`，仅 KERNEL_MODE）。

### 8.1 QR 编码器 / 压缩（承接 v1，不变）

| 文件 | 职责 |
|------|------|
| `qr_encode.{h,cpp}` | 自研 QR：Byte 模式、容量表自动选版 ≤40、GF(256) RS、8 掩码打分、format/version。静态缓冲，不 malloc |
| `zstd_shim.{h,cpp}` | 静态 arena（BSS ~4MB）+ `ZSTD_compress2` 封装；`ZSTD_DEPS_NEED_MALLOC`→always-fail，走 `ZSTD_customMem` |
| `outsbmodules/zstd/` | vendored `lib/zstd`（`common/`+`compress/`，BSD-3/GPL 双许可头） |

压缩级别从 9 起步，windowLog 按 staging 尺寸封顶，实机调参。**这是最大风险项**（见 §11）。

### 8.2 `panic_qr_dump.{h,cpp}`（dmesg 快信道）

`panic_qr_render()`：快照 → 压缩截断循环（压 → 超 2953B 则输入减半重压，直到装下或到下限）
→ payload → 编码 → 交给 §8.5 的屏合成器绘制。

### 8.3 `panic_panel.{h,cpp}`（遗言状态面板）— 新增

**信道注册表**：panic 期间，谁要报告状态谁注册一行。契约极简（panic 安全：无锁、无分配、固定数组）：

```
struct panic_channel {
    const char* name;                 // 如 "NVMe dump"
    void* ctx;                        // 通道私有
    // 上报：phase ∈ {PENDING, RUNNING, DONE, FAILED, ABSENT}
    void (*report)(void* ctx, panic_panel_line_t* out);
};
```

- 静态 `panic_channel g_channels[N]`（N≤8），单文件写、单文件读（胜者独占，免锁）。
- 面板每帧重绘：文本行走 `text_console`，进度条走 `GfxPrim::FillRect`，最后 `Flush()`。
- 预留通道行：NVMe dump / 以太网广播 / QR / PT / will 状态。
- **与 §8.5 分区联动**：面板占用屏右下固定区，QR 占左。

### 8.4 幽默横幅资产管线 — 新增

- 宿主脚本 `build_utils/panic_banner_bake.py`：把一张 PNG（或"文本 + 指定字体"离线渲染）
  → **裸 BGRA 像素数组 + `{w,h,stride}` 小头** → 打包成 initramfs 资产 `/panic_banner.img`
  （或足够小就编成 `const` 数组进 `.rodata`）。
- 内核侧：boot 期按名认领该资产（照 `boot_cfg.cpp` 的 `initramfs_lookup` 取法），panic 时 `Blit`。
- 离线烘焙的好处：**排版/配色/字体/表情全在宿主定死**，内核零字库依赖、零 Unicode 依赖、体积几 KB~几十 KB。
- 「哦豁系统完蛋了😰」只是默认素材；换图不改内核。

### 8.5 `panic_screen.{h,cpp}`（屏合成器）— 新增

直驱 `GfxPrim` 的小分区合成器（**不复用 ShellScreen**，panic 无并发、要极简）：

- `Init()`：算屏幕分区（横幅区 / 摘要区 / QR 区 / 面板区），`Clear`（文本层）+ 铺底色（`FillRect`）。
- `DrawQR(matrix)`、`DrawBanner(GfxImage*)`、`RefreshPanel()`、`Flush()`。
- **不持有任何跨 panic 复用的状态机**；每个绘制都是显式坐标贴图，随调随画。
- 不依赖 textconsole 的服务线程（panic 下不保证运行），需要文本时直接 `text_console::PutChar`（直驱模式）。

### 8.6 以太网(SpDB)广播转储 — 新增（简）

- 与 `Docs/Debug/spdb_roadmap.md` 对齐：若 panic 时网卡在，尽力把 dmesg/摘要/进度广播出去。
- panic 下同样**轮询、零分配、禁调度器**；只发不收。
- 检出网卡 → 面板 `以太网 SpDB 广播: RUNNING(已发 N 帧)`；无网卡 → `未检出网卡`。
- v1 只做"有则广播 dmesg 快照"，全量 RAM 广播留后。

## 9. 宿主工具链（零新增 pip）

| 工具 | 职责 |
|------|------|
| `build_utils/panic_qr_decode.py` | `cv2.QRCodeDetector` 检测 → 校验(magic/version/CRC32) → `ctypes` libzstd 解压 → 还原 dmesg + 头部信息 |
| `build_utils/panic_banner_bake.py` | PNG/文本 → 裸 BGRA + 头 → initramfs 资产（§8.4） |

## 10. 验证策略

1. **QR 编码器正确性**：宿主编译同一份 `qr_encode.cpp` → PBM → opencv 解码 → 字节比对
2. **zstd 正确性**：宿主封装编译 → 压样本 → ctypes 解压比对；与 `zstd` CLI 交叉验证
3. **QEMU 端到端**：kshell `panic qr-test <payload>` 渲染 → `screendump` → 完整解码链 → 比对
4. **面板/横幅**：同一条 `panic qr-test` 强制路径渲染整屏（横幅+QR+面板）→ 截图目视
5. **实机 panic**：真机触发 → 手机拍照 → 解码还原
6. **链路回归**：1+2 并入构建目标，宿主脚本自动跑

## 11. 开放问题 / 风险

- [ ] **zstd shim 是最大风险**：linux 头文件链入面广，需精简 shim（缓解：DEBUGLEVEL 0、只编 compress）
- [ ] **压缩级别 / staging 尺寸**：level 9 vs 19 的压缩率与 arena 空间权衡，实机定
- [ ] **截断语义**：取最新多少日志（拟 staging 上限 512KB，迭代减半）
- [ ] **QR 自研编码器正确性**：靠往返测试；不过则换 qrcodegen（MIT）
- [ ] **panic 中 GfxPrim 可用性**：backbuffer 就绪与否取决于 panic 时机，需 `Ready()` 兜底（退化只打文本）
- [ ] **渲染顺序硬保证**：QR 必须早于 NVMe dump 上屏（§6）——需在集成时明确调用序
- [ ] **横幅资产体积/认领时机**：编进 `.rodata` 还是 initramfs 资产；后者需确认 panic 前已 pinned
- [ ] **面板刷新与 dump 循环的耦合**：进度回调必须 panic-safe（无锁、无分配、固定缓冲）
- [ ] **与现有遗言机制的关系**：`write_will()` 未落地，QR/面板是否一起补（设计方定）
- [ ] **截图/照片容错**：L 级 7% 纠错 vs 摩尔纹/反光，实机验证
- [ ] **`panic_behaviors_flags` 新增位**：`render_qr:1` / `render_banner:1`（默认开？）
- [ ] **以太网广播的必要性**：无网卡是常态，是否值得 v1 就做

## 12. 实施顺序（建议）

1. vendored zstd + freestanding shim + 宿主交叉验证（§10.2）
2. QR 编码器 + 宿主往返测试（§10.1）
3. `panic_screen` + 横幅烘焙管线 + `panic_panel` 骨架（**先出能看的屏**，QR 用假 payload）
4. `panic_qr_dump` + `DmesgRingBuffer::snapshot_latest` + 真 QR 上屏
5. 与 `panic_nvme_dump` 对接：进度回调 → 面板刷新（**先尝鲜 → 重型** 时序落地）
6. 宿主解码工具链 `panic_qr_decode.py`
7. kshell `panic qr-test` + QEMU 端到端
8. 实机验证 + 调参

## 13. 配套改动

- `src/include/panic.h`：`panic_behaviors_flags` 新增 `render_qr:1`、`render_banner:1`
- `src/arch/x86_64/panic.cpp`：胜者打印块后插入 `panic_screen::Init()` → `panic_qr_render()` → 面板 → dump
- `src/utils/kcirclebufflogMgr.{h,cpp}`：新增免锁 `snapshot_latest()`（禁中断即可；`resources_shift` 后 GS 无效）
- `src/arch/x86_64/core_hardwares/CMakeLists.txt`（或根 CMake）：注册 `panic_qr_module`
- `initramfs_config.json`：追加 `/panic_banner.img`（若走资产路线）

## 14. 关联文档

- `Docs/Panic/panic_nvme_dram_dump_draft.md`（已删除，见 git 历史）— **并列**的全量 dump（"重武器"，§2 关系表）
- `Docs/Panic/panic_qr_self_parse_draft.md` — 本文档的内核侧自解析扩展（v0.2 payload 超集）
- `Docs/Panic/Panic_Memory_Broadcast.md` — **淘汰**（PT 链式救援；现场 PT 缓冲已在 RAM，由全量 dump 覆盖）
- `Docs/Debug/spdb_roadmap.md` — 以太网广播信道
- `src/arch/x86_64/panic.cpp`（插入点）、`src/include/arch/x86_64/core_hardwares/primitive_gop.h`（Blit/FillRect/Flush）
