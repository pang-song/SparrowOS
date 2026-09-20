# kshell 实战战果（已发生事例）

> **用途**：记录 kshell 在真实工程中**改变了结果**的事例——不是功能清单，而是"**因为它**，某件事被解决 / 被发现 / 被证明"。
> **纪律**：一事一节；每条必须给出**可核验锚点**（日期 + revision + 会话 id / 文件），可回溯、不口述。
> **定位**：这是"**已发生事实链**"，不是排期。用于回答"kshell 到底值不值"这类问题，并作为项目非线性成长的一手证据。

---

## 例证 1 · 2026-05：真机 NVMe 首笔 DMA 触发 `Received Master Abort` → kshell 手写寄存器定位并关闭 VT-d

### 0. 为什么这条值得记（非线性锚点）

**2026-03-28 的工程状态**（revision `9298d71`，见「竞赛可行性」考古）：`src/` 下 **NVMe 与 kshell 均不存在**，运行时为零。
**kshell 于 2026-04-28 才首次落库**（`355c5b7` / `2b5401b` / `1f9c62c`）。

**七天后（2026-05-05）**，kshell 就成了破案工具：它是真机上一个**跑在内核线程运行时上的交互式硬件探针**——可以当场翻转硬件寄存器状态、并立刻观察 DMA 是否复活。这正是 QEMU 里拿不到的对照（模拟环境没有真实 VT-d 拦路）。

> 这条时间线在 3-28 是**不可预测**的——`kshell` 这个"后来用来捅穿硬件拦路虎的工具"，当时还不存在。这正是"年尺度排期无效"的标本。

### 1. 事件链

| 日期 | 事件 | 锚点 |
|---|---|---|
| 2026-04-14 | i8042 首次落库（键盘/输入通路） | `f723598` |
| 2026-04-24 | dmar 相关首次落库 | `91608e3` |
| 2026-04-28 | **NVMe 控制器支持** + **kshell 首次落库** | `b1d68ab` / `355c5b7` / `2b5401b` |
| 2026-05-01 | 一度移除 DMAR 相关代码 | `5974e89` |
| 2026-05-04 | NVMe 模块 + 中断组件接入；真机调试会话开始 | `7ca3c6c` |
| **2026-05-04 22:01** | 真机现象：MMIO 正常，**首笔 SQ 提交 / CQ 回应即报 `Received Master Abort`（该位被置 1）** | 会话 `bc446c72` |
| 2026-05-04 22:11 | 归因到 **VT-d / Kernel DMA Protection**（BIOS 关不掉） | 会话 `bc446c72` |
| **2026-05-05 01:08** | **通过 SparrowOS 的 kshell 手写寄存器，成功关闭 VT-d** → 假设被证实 | 会话 `bc446c72` |
| 2026-05-05 | 固化：DMAR 支持接入内核启动（`kinit.cpp`），NVMe 识别/I/O 补齐 | `27fdc0a` / `bcf810e` / `cfc9c91` |
| 2026-07-13 | 实机可运行到 DMAR 初始化 | `bd914e9` |
| 2026-07-14 | DMAR 驱动精简为"**只 map 寄存器 + 关闭 DMA remapping**" | `ed38510` |

### 2. 一手证据（原文）

**① 现象（用户贴的规范原文，2026-05-04 22:01）**：

> `Received Master Abort - See Section 7.5.1.1.14 .`
> `This bit is Set when a Requester receives a Completion with Unsupported Request Completion Status.`
> `On a Function with a Type 1 Configuration Space Header, the bit is Set when the Unsupported Request is received by its Primary Side.`
> `Functions with a Type 0 Configuration Space Header that do not make Non-Posted Requests on their own behalf are permitted to hardwire this bit to 0b.`
> `Default value of this bit is 0b.`
> **「位置1」**

（即：读写 NVMe 配置空间（经 ECAM 访问）时，该状态位被置 1。）

**② 破案动作（用户原话，2026-05-05 01:08）**：

> **"实际上我手动写寄存器（当然是 sparrowOS 的 kshell 里面结果是成功关闭）"**

**③ 机理结论**：现代 Intel 笔记本的 **Kernel DMA Protection**（`DMAR.flag_DMA_CTRL_PLATFORM_OPT_IN_FLAG`）会让固件开机时**强制使能 VT-d**，BIOS 选项关不掉——那是"OS/固件层协议"，不是硬件熔断。而 SparrowOS 当时**根本不碰 DMAR**（DMAR 代码 05-01 刚被移除，`5974e89`），VT-d 便从固件那里一路开着进来 → 对找不到合法映射的 DMA 请求回 **UR Completion** → 置位 `Received Master Abort`。
**kshell 的价值**在于：它从第一行代码起就**跑在内核线程运行时上**（不是早期引导、更与 ACPI 解析无关），是**真机在线、可交互的硬件状态探针**——直接写寄存器把 VT-d 关掉，当场验证"关掉 → NVMe DMA 复活"这条假设（写的是 `GCMD_REG.TE` / 芯片组 RC 寄存器一类的 VT-d 全局使能位）。
> ⚠️ 教训留档：DS 会话里"如果你的 kshell 是在内核启动早期、页表刚建立、ACPI 表尚未解析的时刻执行的……"那一句是**它的猜测，不是事实**。kshell 从第一天起就在线程运行时上跑。引用 AI 分析时勿把"它猜的可能情形"当"已发生事实"。

### 3. 意义

1. **kshell 提供了 QEMU 里拿不到的能力**：真机运行时的**在线硬件状态探针**（当场读写寄存器、当场看结果）。这是"从现象 → 假设 → 验证 → 修复"闭环里**唯一缺的那一环**。
2. **证明"VT-d 打死关不掉"是软件层表象**——它是固件的默认使能，不是硬件熔断；内核可直接写寄存器把它关掉。此发现直接推动了内核侧 DMAR 处理（最终固化为"关闭 DMA remapping"）。
3. **同时是"非线性/排期无效"的一手证据**（见 §0）。

### 4. 可核验锚点

- **主会话**：`~/Downloads/deepseek_data-2026-09-14/sessions/2026-05-04_0376_PCIe桥DMA配置方法_bc446c72.md`
  （会话 id `bc446c72-2ce3-4651-80ad-cd87dac6cc02`，**127 轮**，`2026-05-04 21:46` → `2026-05-07 00:41`）
- **相邻同线会话**：
  - `2026-04-06_0194_全量扫描ECAM后果`（ECAM 枚举）
  - `2026-04-18_0271_无IOMMU下NVMe驱动异常写入检测`
  - `2026-05-04_0377_关闭Intel笔记本VT-d方法`
- **git**：`f723598` `91608e3` `b1d68ab` `355c5b7` `2b5401b` `5974e89` `7ca3c6c` `27fdc0a` `bcf810e` `cfc9c91` `bd914e9` `ed38510`
- **源码**：`src/arch/x86_64/core_hardwares/x86_arch/DMAR.cpp`、`src/include/arch/x86_64/core_hardwares/DMAR.h`、`src/arch/x86_64/boot/kinit.cpp:193`（`dmar::Init`）

---

<!-- 新例证追加在下方；模板：
## 例证 N · <日期>：<一句话标题>
### 0. 背景/非线性锚点
### 1. 事件链（表格：日期 | 事件 | 锚点）
### 2. 一手证据（原文引用）
### 3. 意义
### 4. 可核验锚点
-->
