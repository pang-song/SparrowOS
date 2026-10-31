# 行锤（Row Hammer）实体机研究 —— 阶段规划

> 状态：**draft**（非契约）。设计方已拍板的部分标「已定」，未拍板的标「待定」。
> 记录人：AI（Raven）｜日期：2026-10-31
> 关联工具：`Tools/dram-probe/`（commit `48aa2a1`、`ab68658`）

---

## 一、研究问题

| 层次 | 问题 | 本阶段 |
|---|---|---|
| L1 可观测 | 能不能测到 DRAM 的激活/行缓冲行为 | ✅ 已解决 |
| L2 可定位 | 能不能反推 PA → {MC, channel, bank, row} | ← 当前 |
| L3 可构造 | 能不能在 256 B 网格上找到"同 bank 相邻 row"的 aggressor 对 | 下一步 |
| L4 可复现 | 能不能打出翻转并观测到 | 远期 |

不在本期解决：翻转复现、DDR5 on-die ECC 的完整 oracle 验证。

---

## 二、已确认的事实（2026-10-31 实测，附证据）

### 2.1 硬件拓扑

| 项 | 值 | 来源 |
|---|---|---|
| 机型 / BIOS | Lenovo 21LE / NJCN62WW | SMBIOS |
| CPU | Core Ultra 7 155H，P 核 0-11，E/LP-E 12-21 | `/sys/devices/cpu_core/cpus` |
| 内存 | 2 × 16 GB SK hynix `HMCG78AGBSA095N` DDR5-5600 **1Rx8** | `dmidecode -t 17` |
| 通道 | 2 MC × 2 channel = 4 × 32-bit × 8 GB（DDR5 无 sub-channel 概念） | MCHBAR + 手册 |
| 颗粒 | 每通道 4 颗 x8 16 Gb，32 banks，物理 page 4 KB | 推导 |
| ECC | 无 sideband ECC，只有 on-die ECC | SMBIOS `Error Correction Type: None` |

### 2.2 MCHBAR 地址解码寄存器（实测值）

| offset | 寄存器 | 值 | 解读 |
|---|---|---|---|
| `0xD800` | `MAD_INTER_CHANNEL` | `0x08010001` | DDR5 / x32 / 8 GB per channel |
| `0xD804` | `MAD_INTRA_CH0` | `0x01018100` | `eim=1`、`decoder_ebh=1`、`bg0hash=A[8]`、`bg1/bg2=0` |
| `0xD808` | `MAD_INTRA_CH1` | 同上 | |
| `0xD80C` | `MAD_DIMM_CH0` | `0x00000010` | x8 / 1 rank / 8 GB |
| `0x1D80x` | MC1 对应 | 同上 | |

**地址打散全开**：`eim`（Enhanced Interleaving）+ `decoder_ebh`（XaB）+ `bg0hash=A[8]`。

### 2.3 时间/电源寄存器

| 寄存器 | 值 | 换算 |
|---|---|---|
| `PM_OPP_SREF_IDLE_TIMER` (`0xD838`) | `0x320` = 800 DCLK | **≈571 ns 空闲即进 self refresh** |
| `TC_ACT` (`0xE138`) | `0x1a06841020` | tRCD=26、tFAW=32、tRRD_sg/dg=8（DCLK≈1400 MHz） |
| `TC_REFm` (`0xE40C`) | `0xD0` = 208 | tRFM ≈ 148.6 ns（RFM 存在） |
| `ECCERRLOG0/1` | 0 | on-die ECC 纠错不上报 MC |

> **更正（2026-10-31 真机首跑，`init_log_9714a8970c6f244e`）：上表是 3200 MT/s 的 OPP 快照，
> 不是"这台机器的固有值"。** 同一个 init 在 5600 MT/s 下读到的四个字段全部乘 1.750：
>
> | 寄存器 | 3200 态（上表） | 5600 态（init 实测） | 比值 |
> |---|---|---|---|
> | `SREF_IDLE` | 800 | 1401 | 1.7512 |
> | `TC_ACT.rrd_sg` | 8 | 14 | 1.7500 |
> | `TC_ACT.trcd` | 26 | 45 | 1.7308 |
> | `TC_REFm` | 208 | 364 | 1.7500 |
> | `TC_ACT.tfaw` | 32 | 32 | 1.0000 |
>
> 1.75 = 5600/3200。按 tCK（5600 下 357 ps）换算，两次都落在同一物理值：
> **SREF idle = 500 ns、tRRD_sg = 5.0 ns、tRCD = 16.1 ns、tRFM = 130 ns**。
> 所以上表里 "571 ns / tRCD=26 / DCLK≈1400 MHz" 三处解读作废：**这些寄存器按 DRAM
> 时钟周期编程，数值随当前 OPP 变**；上表那次取样时内存停在 3200，而 tRCD=26 在 3200 下
> 恰好也是 16.25 ns。
> `tfaw` 是唯一不缩放的一个（20 ns → 11.4 ns），要么字段映射不对、要么固件没重编程，
> 记为未决。单位判据已埋进代码：`TC_CAS.tcl` 读出 46 即证明 TC_* 家族按 tCK 编程。

### 2.4 激活粒度（核心结论）

`--sec 2 --threads 12`，ACT 计数 = MC0 + MC1：

| 步长 | ACT/访问 | 模型 `min(1, s/256)` |
|---|---|---|
| 64 B | 0.321 | 0.25 |
| 128 B | 0.569 | 0.50 |
| 192 B | 0.740 | 0.75 |
| 256 B | 0.887 | 1.00 |
| 4 KB | 0.970 | 1.00 |
| 256 KB | 0.927 | 1.00 |

**激活粒度 ≈ 256 B**（小步长反推 185~268 B）。物理 4 KB page 在系统地址
空间被切散成约 16 个激活单元。**"连续地址 = 同一条 row"在本平台不成立。**

### 2.5 计数器口径（踩过的坑，务必记住）

- `PWM_ACT_COUNT` 默认**不统计**真实 ACT，须置 `OS_TELEMETRY_CONTROL(0xDA10).bit0`；
- `OS_TELEMETRY_CONTROL` **每个 MC 一份**（MC0 `0xDA10` / MC1 `0x1DA10`）；
- ACT 计数 = MC0(`0xD8C0`) + MC1(`0x1D8C0`)，只读 MC0 会稳定少一半；
- 大步长平台 0.93 而非 1.00，缺口约 7%，推测 `clflush` 在高并发下少量未命中失败。

---

### 2.6 真机首跑记要（2026-10-31，`init_log_9714a8970c6f244e`）

第一次带 R1 代码上实体机，结果按"成 / 败 / 意外"三类记：

**成的**
- 身份闸门 13/13 PASS → `VERIFIED`（机器身份 + DRAM 拓扑硬编码指纹首次真机验正）。
- `bsp` 四行齐全：`apic=0x20`（P 核 `0x40`）、`cpus=22`、`l3=24576KB`、
  `tsc=2995.2MHz`、`fpu cr0.ts=0 em=0 osfxsr=1 osxmexcpt=1`、`cr4.osxsave=0 avx=0`
  —— SSE 可用、AVX 确实如预期没开。
- MCHBAR：`raw=0xfedc0001 en=1 base=0xfedc0000`，UC 映射 32 页成功，
  `MAD_*` 十项全 PASS（解码配置没变：DDR5/x32/8GB/x8/rank1/eim/ebh/bg0hash=A8）。
- 四个通道窗口的 `TC_ACT` 完全一致（`0x2d0b441c20`），说明映射没串窗口。

**败的（我的设计错误）**
- 把 OPP 状态的时序寄存器写进了硬闸门 → 3 项 FAIL → `REFUSED` →
  **rate 三组一条都没跑**，一次真机启动只换回一张"闸门说不行"的截图。
  修正见 §2.3 更正 + commit `22ed65c`（闸门只留 MAD_*）。

**意外的**
- `telemetry=0`（bit0=0）但 `act=2764 / 2840` **非零**：整个 init 搬了几十 MB，
  真按 256 B 粒度算至少 20 万次 ACT。所以 bit0=0 时这个计数器**不是** ACT 计数器
  （数量级差两个半数量级）。→ 写这一位仍是 R2 的硬前置，现在的证据比之前硬。
- **每条日志行 ~90 ms**：从 Phase 3b 起，相邻记录的 ts 差稳定在 89.7 ms
  （205 行 ≈ 18.4 s 全花在画屏上）。GOP 文本后端每行一次整屏重绘，而 framebuffer
  在 DRAM 里 —— 既拖启动，又往 DRAM 灌与实验无关的写。选项：实验窗口内
  `init_printk_set_gop(false)`（代价是真机没有 UART，屏幕是唯一活体视图，
  实验中途挂了就看不见死在哪）。**这条要设计方拍板，代码暂不动。**
- `uart: 无串口` —— 真机上屏幕是唯一实时输出，落盘日志才是事后取证的主渠道。

**未跑**
- R1 的速率三组（被闸门拦）；R2 及以后。

---

### 2.6b tCK 定死：DDR5-5600、tCK=358 ps、tREFI≈1.96 µs（=2× 刷新）

第三跑（`init_log_f0bcee97b1267944`）第一次**实测**到 MC 时钟：`PWM_NON_SR_COUNT`
在 d64 稳态轮里给出 **698.1 MHz**，且 `SC_GS_CFG.gear_mode` 读出 **Gear4**。

于是 tCK 频率 = gear × MC 时钟 = 4 × 698.1 MHz = **2792 MHz** → **tCK = 358 ps**
（DDR5-5600）。四条独立证据全部落回已知物理常量：

| 字段 | 原始计数 | ×358 ps | 旧 3200 态读数 |
|---|---|---|---|
| `SREF_IDLE` | 1401 | **501 ns** | 500 ns |
| `tRRD_sg` | 14 | **5.0 ns** | 5.0 ns |
| `tRCD` | 45 | **16.1 ns** | 16.25 ns |
| `tRFM` | 364 | **130 ns** | 130 ns |
| `tCL` | 46 | **16.5 ns** | — |

**上一版代码把 gear4 的因子写成 1**，于是 tCK=1432 ps、下游 ns 全部放大 4 倍
（sref 打成 2006 ns）。自证就在同一份日志：若 tCK=1432 ps，CL46 = 65.9 ns ——
DDR5 不可能。修法：`tCK 频率 = gear × dclk`，并在 `report_opp` 里加 **CL 看门狗**
（CL 物理时间落在 10~30 ns 之外就报 IMPLAUSIBLE）。

**顺带被改写的两个常数**

- `tREFI` = 5460 tCK × 358 ps = **1.955 µs**。JEDEC 1× 刷新是 3.9 µs，所以这台机器
  **跑在 2× 刷新率**上。对 R5 是硬约束：刷新窗口只有一半（32 ms 而非 64 ms），
  电荷累积时间减半、背景刷新流量翻倍。
- `tRC` = `TC_PRE.tras + trppb` = 90 + 45 = **135 tCK = 48.3 ns**
  → **单 bank ACT 天花板 = 1/tRC ≈ 20.7 M ACT/s**。这是 R5 唯一真正的速率天花板，
  与「总访问/s」是两回事（后者 86.7 M/s，靠的是 16 个激活单元在轮转）。


### 2.7 R1 速率上限（2026-10-31 第二跑，`init_log_4228cdd743d7bbc2`）

第一次真正拿到 R1 的数字（闸门不再拦 OPP 差异之后）：

| 配置 | 每次访问 | 访问/s | 等效带宽 | 轮间预热 |
|---|---|---|---|---|
| `d64` 64B 步长 / 128 MB | **2.89 ns** | **345.9 M** | 22.1 GB/s | 1.020（无） |
| `d256` 256B 步长 / 32 MB | 12.03 ns | 83.1 M | 5.3 GB/s | 1.014（无） |
| `d256` 256B 步长 / 128 MB | 11.80 ns | 84.8 M | 5.4 GB/s | 1.011（无） |

**读法（三条，按重要性排）**

1. **256B 步长的天花板 ≈ 84 M 访问/s，且与工作集大小无关。**
   32 MB 与 128 MB 差 2%，且都不预热 → 不是缓存问题，是**内存级并行度**
   （MLP）钉住的：11.8 ns/访问 × 约 7-8 个未决请求 ≈ DRAM 延迟，正好在
   单核 LFB 上限附近。原来"必须 span > 4×L3 = 96 MB"的推理**作废**。
   最可能的物理原因：256B 是 2 的幂，游标在 L3 组里落不满、重复利用率趋零
   —— 这正好解释"为什么没有预热"，两条证据互相咬合。
2. **64B 步长能到 346 M/s（22 GB/s），但那是预取器的功劳。**
   它的 ACT/访问只有 0.32（§2.4），不是行锤要用的步长；能到 346 M/s 说明
   带宽不是瓶颈，**"步长能否被预取器识别"才是**。
3. **对 R5 的意义：单核完全够用，瓶颈不在速率。**
   256B 步长下 ACT/访问 ≈ 0.89 ⇒ 总 ACT ≈ **75 M/s**。而真正的天花板是
   **单 bank** 的 `tRC`：同 bank 反复开关行时每次 ACT 都要等 tRC，量级 1/tRC
   ≈ 20 M/s per bank（tRC 待 TC_PRE 读数确认）。经典 rowhammer 只要
   1-10 M ACT/s 量级 —— 我们高一个数量级。
   **结论：R5 可行性成立；要不要做多核/多线程不是速率问题。**

**顺带被证实的两件事**

- `TC_CAS.tcl = 46` ⇒ TC_* 家族按 **tCK** 编程（tRCD=45 tCK = 16.06 ns），
  §2.3 更正里"按 tCK 解释"的推断由寄存器本身确认。
- `PWM_NON_SR_COUNT` **不能空闲着测**：它统计的是"非 self-refresh"的 DCLK，
  而本平台 SREF 空闲阈值只有 500 ns —— 自旋 2 ms 就足以把计数器测停
  （第一版实测拿到 dclk≈27 kHz，下游 ns 全线变成 1e7 量级）。只能在**满载
  扫描期间**夹窗口测。

---

### 2.8 ACT 计量落地（2026-10-31 第三跑）与它的两个坑

**telemetry 写入成功**：`mc0/mc1 写入 bit0=1 before=0x0 after=0x1` —— 两个 MC
都读回 1，设计方批准的那一次写到底了。**计数器活着**：d256/128M 三轮合计
341 358 次 ACT，不为 0，`verdict=OK`。

**坑一（已修）：归一化错了 3 倍。** 第一版拿 `act_delta / acc_per_round`，
但 `act_delta` 覆盖的是三轮访问 → 打印 0.65，真值 0.217；`act/s` 同样虚高
3 倍（56.4 M 而非 18.7 M）。现在按轮存进 `rate_t::act[]`，口径唯一。

**坑二（已修）：背景没量就下结论。** 计划里把显示扫描按「256 B 一次 ACT」
估成 5%，但那是猜测。现在加了一组 **L3 对照**：16 MB span、256 B 步长
（只触碰 4 MB 行，装得进 24 MB L3），第 1 轮是首触 DRAM、第 2/3 轮基本命中
L3 —— `rounds=` 三个数直接把「背景 ACT」量出来，不用再估。

**act/acc = 0.217 不是异常，是重要线索**

§2.4 的 0.89 来自 Linux 侧 12 线程 + `clflush` 的**冲突型**访问（每次访问都撞
新 row）。这里是单线程 256 B 顺序流，MC 会把连续几个 256 B 单元并进同一条已
打开的 row —— **row hit 不产生 ACT**，所以数字更低。

这条差异直接改写 R5 的打法前提：

> **顺序扫描远不是最凶的打法。** 行锤要的是同 bank 内 A→B→A 的强制冲突，
> 那必须靠地址选择（R3 的 bank 指纹），不能靠顺序扫。顺序扫出来的 18.7 M ACT/s
> 里绝大部分是"被合并掉的 row hit"，不是可用的锤击力。

**R1 到此闭环**，可用的三个数：

| 量 | 值 | 来源 |
|---|---|---|
| 总访问速率 | 86.7 M/s（11.54 ns/访问，128 MB，无预热） | `rate d256` |
| 总 ACT 速率 | 18.7 M/s（顺序流，含 row hit 合并） | `act d256` |
| 单 bank ACT 天花板 | **20.7 M/s**（tRC = 48.3 ns） | `tc_pre` + tCK |

下一步（R2）最省事的一刀：把步长扫一遍（64/128/192/256/512/4K），拿 ACT/访问
曲线去反推「一次 ACT 覆盖多少个 256 B 单元」——那就是本平台真实的 row 内跨度，
R3 的网格也就是按它来定。


### 2.9 R2 前哨：步长扫描（已落地，待下一次真机）

R2 的第一刀不是 bank 指纹，而是**步长曲线**。理由是第三跑给出的反例：256 B
顺序流的 `ACT/访问` 只有 0.217，远低于 Linux 12 线程的 0.89 —— 顺序流里绝大
多数访问被 row hit 合并掉了。**不先量清"合并在什么尺度上发生"，R3 的网格间距
就是拍脑袋**，测出来的 bank 编号还会把 row hit 误当成 bank 冲突。

一次扫描打七个点（沿用 R1 的 128 MB 工作集，不额外分配，整段 ~75 ms）：

```
stride = 64 / 128 / 192 / 256 / 512 / 1024 / 4096 B
每点：act / acc、B/act（一次 ACT 摊到多少字节）、Macc/s
小步长再加一行逐轮细节（act 与 ticks 三轮分开），用来看 row hit 是否按轮稳定
```

**怎么读（已写进代码，免得下次重新推理）**

| 观测 | 结论 |
|---|---|
| 小步长的 `B/act` ≈ 大步长的 `B/act` | 简单模型成立：一次 ACT = 一个固定跨度，该值就是**激活跨度**，R3 网格间距取下界 |
| 小步长 `B/act` 明显小于大步长 | 顺序流里存在**跨单元 row hit**，任何"激活跨度 = 某个单值"的结论都不成立，R3 必须靠定向 A→B→A 定位，不能靠顺序扫 |
| `act/acc` 首次 ≥ 0.90 的步长 | **饱和步长**：超过它再加步长只会减少访问次数，不会更凶 |

Linux 侧的历史曲线（§2.4）作为对照：64B→0.321、128B→0.569、192B→0.740、
256B→0.887、4K→0.970。注意它本身也不是"B/act 恒定"（200→4216 B 一路上升），
所以**不预设我们的曲线一定收敛**，扫出来是什么就记什么。


## 三、已排除的路径（不要再走）

| 路径 | 结论 | 原因 |
|---|---|---|
| DRAMA 式时延法（clflush-pair） | ❌ 弃用 | 冷读基线 250 ns，row conflict 增量仅 ~30 ns；`row-scan` 512 点全平。**SREF 空闲阈值只有 500 ns**（原记 571 ns，2026-10-31 更正）让 row 无法保持打开 |
| 用户态 ACT 秒级窗口法 | ⚠️ 可出数但不干净 | 背景 5~8 M ACT/s 不可控；工作集 8 MB < L3 24 MB，边缘效应脏 |
| `row-scan` + 2 MB = 32 bank × 32 row 的理想模型 | ❌ 证伪 | 实测粒度 256 B，模型从第一步就错 |
| kshell 运行时做实验 | ❌ 设计方否决 | 运行时有多核负载均衡与调度噪音 |

---

## 四、实验环境决策（设计方已定）

> **实验放在 `init.elf` 启动前做，不进 kshell 运行时。**
> 理由（设计方）：kshell 是运行时，每个 CPU 仍要做负载均衡、有调度噪音；
> init 阶段没有调度器、没有其他核、没有其他进程。结果经 RavenFS 落盘。

### 4.1 已核实的支撑设施

| 能力 | 位置 | 状态 |
|---|---|---|
| 日志面 | `init_printk` → `ring_log`（`init_v4.ld: INIT_RING_SIZE = 2M`） | ✅ 现成 |
| 落盘触发 | `init_leave_with_log()`，`init_init.cpp` Phase 4，`/boot.cfg` `init.leave_with_log=1` 门控 | ✅ 现成 |
| 落盘实现 | `init_leave_with_log_sink()`：SB 三连验 → inline/direct 写 → close/sync → **全量回读 + XXH64 校验** → 盐化文件名 `init_log_<salt>.txt` | ✅ 现成（W7/M1） |
| 单核保证 | init 无 AP 启动；`init_entry.asm` 入口 `cli` | ✅ |
| 连续物理内存 | `page_allocator_v2::free_ram_explore(page_count, align_log2)` | ✅ 现成 |
| 物理内存访问 | v4 非恒等窗口，`PHYACC_VA(pa)` | ✅ 现成 |
| MMIO 访问 | `P1.vbase_alloc_map` + `KSPACE_RW_UC_ACCESS`（R1 已接线：读 MCHBAR 128 KB；**不能用 PHYACC_VA**，窗口只覆盖 DRAM） | ✅ 现成 |
| 微时序时基 | `init_time` 导出 `init_tsc_now` / `init_tsc_fs_per_tick` / `init_tsc_to_ns`；测量只用 TSC，原始 tick 全量落盘 | ✅ 现成 |
| 工作集 | `page_allocator_v2::free_ram_explore` + `pages_set`（R1 取 128 MB，拿不到就 64/32 逐级退；用完 `pages_set(free)` 归还 kernel。**真机待验**） | ✅ 现成 |
| FPU/SSE | init.elf 解除 GPR-only（`-msse2`）；`init_entry` 自证打开 FPU/SSE，`bsp` 横幅报 CR0/CR4 | ✅ 现成 |

### 4.2 必须承认的约束

1. **ring 只有 2 MiB** → 结果必须压缩成汇总表，不能存原始采样。
2. **init 堆只有 2 MiB** → 大缓冲必须走 `free_ram_explore`，不能上堆。
3. **init 只消除"人"的噪音，不消除"固件"的噪音**：571 ns 的 SREF 空闲阈值、
   uncore 频率、C-state 由 BIOS/EC 决定，init 阶段一样存在。
   这一点必须写进每次实验记录，否则会把固件策略误判成硬件属性。
4. **结果不覆盖**：每次启动生成新日志文件，老日志堆积留档。
5. 实验若在 Phase 4 之前跑，必须保证不破坏 kernel 映像占位与 `P1` 台账。

---

### 4.3 GOP / 显存（FB）噪音的口径 —— 不消除，先量化

> 2026-10-31 设计方提问：iGPU 直接拿 DRAM 当显存，FB 就在里面，画屏的噪音怎么办？

**先把事实摆清（全部可查，不靠推理）**

| 事实 | 值 | 来源 |
|---|---|---|
| FB 物理位置 | `0x7a800000` + `0xfa0000`（15.6 MB） | 日志 `MMIO selfmap: FB p=...` |
| R1 工作集位置 | `0x3400000` ~ `0xB400000`（128 MB） | 日志 `r1: ws pa=0x3400000` |
| 两者关系 | **地址完全不相交** | FB 是 stolen，不进空闲池，`free_ram_explore` 拿不到 |
| 每行画屏代价 | 一次 `MoveUp` 全屏滚动 ≈ 24×32×1280×4 B ≈ **3.9 MB FB 读写** | `textconsole_GoP::PutChar` → `InitGop::MoveUp` |
| 何时开始变贵 | 屏幕填满之后（此前每行 ~100 µs） | 日志 ts 差分在 record ~85 处从 ~100 µs 跳到 89.7 ms |

**所以它不会"污染测量"，只可能"改变测量前的状态"**

- printk 永远在计时区间之外（`run_stride` 内部一次 printk 都没有）；
- SREF 空闲阈值只有 500 ns —— 一次打印留下的行打开状态，在测量开始前早已散掉；
- 地址不重叠，所以也不存在"FB 把工作集挤出去"这种事。

真正的耦合只有两条：**① 3.9 MB 突发把 OPP 顶到高频、并冲掉缓存；② 长时间画屏
改变热/功耗状态。** 这两条都发生在"测量之前"，用推理争不出结果，只能测。

**处理办法：可观测 + 对照，而不是一刀切关屏**

1. 每条 `rate` 行自带**本轮实测 DCLK** —— OPP 若被画屏带跑，当场可见。
2. `d256` 之后立刻用同参数再跑一次 `d256b`，中间隔三行画屏：差值即**画屏系数**。
   同一次启动、同一台机器，唯一变量就是那 3.9 MB×3 的 FB 写。
3. ~~**默认不关屏**……等系数出来再决定值不值。~~ → **已拍板改口径（§4.4）**：
   窗口内**关屏**。理由：每行 3.9 MB / 90 ms 的代价远超"活体视图"的价值，
   而记录本来就在环里、事后可从 `init_log_<salt>.txt` 读到。窗口边界留两行面包屑。

**顺带记一个与行锤无关的独立缺陷**：`InitGop::MoveUp` 每次滚动搬 3.9 MB，
按 90 ms 算只有 ~43 MB/s，说明它是在 WC 映射上做**逐行 memmove（含读）**。
改成 dirty 区 + 整块拷贝（或直接在 `shell_screen` 的 cell_matrix 上重画）
应该能到毫秒级。这是通用收益，但属于 console 的活，不在本课题里顺手改。

### 4.4 决定：实验窗口关屏（2026-10-31，commit `45f4dcf`）

§4.3 把噪音定义清楚了，但没给处置。设计方追问后**拍板：窗口内不上屏**。
落地方式不是"再加一个环"，而是**关掉 GOP 文本后端**——因为 `init_printk`
本来就双写（`ring_log` + 屏幕），关屏只是把三条腿中的一条收起来，记录一条不丢：

```
init_printk ──► ring_log（结构化记录）──► sink ──► init_log_<salt>.txt   ← 主证据
             ├─► GOP 文本（屏幕）        ← 窗口内关闭（3.9 MB/行 + 90 ms/行）
             └─► UART                    ← 本机无串口，polling_puts 是 no-op
```

**为什么"独立环"不是降噪手段**

| 方案 | 每行开销 | 内存噪音 | 时序噪音 |
|---|---|---|---|
| 现状（环 + 屏幕） | ring ~1 µs + GOP ~90 ms | 3.9 MB FB 写 | 90 ms MMIO 忙 + L3 冲光 |
| 环 + 关屏 | ring ~1 µs | ~200 B | ~1 µs |
| 独立环 + 关屏 | ring ~1 µs | ~200 B | ~1 µs |

**独立环相对"共用环 + 关屏"不省一分噪音** —— 噪音来自 GOP，不来自环。
独立环的真实价值在别处（见 §4.5）。

**代价与边界**

- 本机 `uart: 无串口`，屏幕是唯一活体视图。窗口内静默 ⇒ 卡死时只能看到
  "实验已开始"那一行，看不到死在第几步。**接受**：结果是事后从文件读的。
- 窗口边界各留一行（进场 / 出场），中间全静默；`kRhScreenTrace = true`
  重编即恢复逐行刷屏（排障用）。
- 恢复屏幕必须**读回现场值**（`init_printk_gop_enabled()`），不能直接写 true：
  否则会盖掉 `/boot.cfg` 的 `init.log.gop=0`。

**副产品**：`d256b` 那条"画屏系数 A/B"随静默失效，已改注为同参重跑
（run-to-run 抖动 + 静默后 OPP 是否还漂）。画屏的真实代价改由**跨启动对照**
得到：上一份日志（开屏）`d256 = 11.80 ns` vs 本份（静默）的 `d256`。

### 4.5 独立环的**真正**用途：R3/R5 的批量数据（未落地，待设计方定）

共用的 `init` 环是 2 MiB、文本记录（每条一个 8 B 头 + body），够放 R1/R2 的几十行，
**不够放 R3/R5 的逐地址数据**：

| 阶段 | 数据形态 | 粗估 |
|---|---|---|
| R3 bank 指纹 | 256 B 网格 × 每格 {PA, ACT 增量} | 1 GB 扫描 = 4 M 格 ≈ 32 MB（二进制） |
| R5 锤击战役 | 每个候选 (aggressor, victim) 一对 {翻转位图, ACT 次数} | 10 k 对 × 32 B ≈ 320 KB |
| R6 | 翻转地址表 | 同上量级 |

这些东西**不能塞进文本环**：比例失衡（一个 32 MB 的十六进制表）、且会把
init 的启动日志淹掉。所以后面需要：

1. **专用环**：`page_allocator_v2` 取 1–4 MiB（不新增 `.bss`/`.section`——`init.ld`
   的 `.ringlog` 布局牵动 phase_3b 的 claim 与自裁区间，不值得为省一次分配去动），
   用完 `pages_set(free)` 归还。写入用现成的 `debug_tmp_ring_buff` 语义（裸文本/
   裸字节，无记录头，无情覆盖）——它是 kernel.elf 的 TU，init 侧只借头文件与
   `klog::vprintkv2` 自己实现一份薄件，不链接 kernel 实例。
2. **第二个文件**：`rowhammer_<salt>.txt`（与主日志同 salt，便于配对）。落盘点
   在 `leave_with_log` 主 sink 之后、`env.shutdown()` 之前，复用
   `ravenfs_entity_t`。**失败策略**：第二份写失败只报一行，绝不影响主日志；
   名字冲突沿用主日志的"不覆盖旧日志"纪律。
3. 这一条**现在不做**：R1/R2 的数据量根本用不到，而它要动的是
   "日志必须落盘"这条关键路径。等 R3 的网格扫描真的要跑时再上，
   届时它同时解决"R5 战役期间必须完全静默"的记录问题（先静默开打，结束后
   一次性把结果写进专用环）。

## 五、分阶段计划

### R0 — 立项与口径（本文档）

- 产出：本 draft + `Tools/dram-probe/` 两笔 commit。
- 验收：设计方认可"事实 / 排除 / 决策"三节。

### R1 — init 侧实验骨架

> **已定（2026-10-31）**：代码落 **`src/init/rowhammer/`**（独立业务目录，与
> `src/init/ravenfs/` 同级惯例，不散进 `util/` 与 `phase_*`）。
> 第一回合只做**验明正身**：把 Phase 1a 打捞的 24 条身份资产原样打印，不做判定、
> 不设期望指纹。调用点在 `init_leave_with_log()` 内、`init_leave_with_log_sink()`
> 之前 —— 输出随 sink 落进 RavenFS 的 `init_log_<salt>.txt`。
> 实测（TCG）：`assets ok=24/24`，sink 写入 2097240 B，宿主回读 xxh64 一致，
> 文件内可直接 grep 到全部 11 行 `rowhammer:` 记录。
>
> **已定（2026-10-31，第二回合）**：该调用点即**行锤攻击业务入口**，函数改名
> `rowhammer_identity_report()` → `rowhammer_attack()`；业务逻辑之前加**身份闸门**：
> 期望指纹（机器身份 + BIOS + DRAM 拓扑）硬编码在 `expect::` 段，来源是真机实测
> `init_log_335b1f5619dff719.txt`；**不提供 force / unsafe 逃生口**，不匹配就整段
> 跳过、不 `init_fatal`。负样本已验（TCG/QEMU）：`0 PASS / 13 FAIL → REFUSED`，
> 业务入口行未出现。正样本待真机。

> **已落地（2026-10-31，第三回合，R1 代码）**：`rowhammer_attack()` 内长出两块，
> 全部**只读、不写硬件**，且任何一块不成立就整段跳过（不 init_fatal）：
>
> 1. **MCHBAR 只读底座**（`r1_mc_probe`，commit `4981c1a`）
>    - 基址从 D0:F0 +0x48 读（CF8/CFC），**不写死**；`en=0` 或 `base=0` 即放弃；
>    - 128 KB 走 `P1.vbase_alloc_map` + `KSPACE_RW_UC_ACCESS`；
>      纪律：**MCHBAR 绝不能走 `PHYACC_VA`** —— 窗口是 `[0,dram_top)` 的 DRAM
>      直映射，`0xFEDC0000` 数值上落在窗口内，经窗口读等于把 MMIO 当 WB 内存；
>    - **寄存器身份闸门**：`MAD_INTER` / `MAD_INTRA_CH0-1` / `MAD_DIMM_CH0-1` /
>      `SREF_IDLE`（两 MC 各一遍）+ `MC0.ch0` 的 `TC_ACT`，与 2026-10-31 真机
>      实测逐位比对；不符只跳过。理由：`eim`/`decoder_ebh`/`bg0hash`/时序是
>      **固件决定**的，BIOS 升级可以在内存条没换的情况下改掉，而行锤结论依赖它们；
>    - raw 与解码分两行相邻打印（raw 是证据，解码可能被我的字段理解弄错）；
>      `TC_ACT` 四个通道窗口全打 —— 互相不一致就是映射错了。
> 2. **可达访问速率上限**（`r1_rate_probe`，commit `0b848a0`）
>    - 工作集 **128 MB**（拿不到退 64/32），`free_ram_explore` 取、逐页写读回验、
>      `pages_set(init_tmp_property)` 记账，**结束 `pages_set(free)` 归还 kernel**；
>    - 三组对照：`d64`（64B/整段，必破 L3）、`d256/32M`（故意掉进 L3）、
>      `d256`（256B/整段）；每轮分别计时并全量落盘 → 第 2/3 轮明显快于第 1 轮
>      就是"缓存骗局"的现场证据；
>    - 计时**只用 TSC**，只落原始 tick + 一行 `fs/tick` 换算常量，宿主可完全重演。
>
> 同时落地两条**政策**（不是 R1 专属）：
> - init.elf 解除 GPR-only：`-msse2` + `init_entry` 自证 FPU/SSE + `bsp` 横幅报
>   CR0/CR4（commit `8fcb848`，宪法 §1.3 同步修宪 `3448924`）；
> - `bsp` 横幅（commit `0968b8c` + `a6f71e2`）：vendor/brand/signature/APIC ID/
>   P·E 核/L3/TSC 名义频率 —— 日志第一屏就能回答"这次是哪颗核在跑、时间戳怎么换算"。
>
> **尚未拍板、卡在关键路径上的一项**：`OS_TELEMETRY_CONTROL.bit0` 是 MCHBAR
> **写**操作，目前一律只读。bit0=0 时 `PWM_ACT_COUNT` 不统计真实 ACT，日志会
> 显式打"ACT 计数未启用"。**R2 的 ACT/访问 在此之前没有任何意义**。

- 内容（原计划，已被上面的"第三回合"取代，留作对照）：
  - ~~MCHBAR 映射（P1 临时映射或 `mmu_map_foreign_identity_4k`）~~ → 定为
    `P1.vbase_alloc_map` + UC，禁止 `PHYACC_VA`
  - ~~读 `MAD_*` / `PM_OPP_SREF_IDLE_TIMER` / `PWM_ACT_COUNT`，与 Linux 侧 dump 对照~~
    → 与 Linux 对照升级成**硬编码寄存器闸门**（不符即跳过）
  - ~~`free_ram_explore` 拿一块 N MB 连续物理内存并铺满~~ → 128 MB，跑完归还
- 产出：`init` 里能跑通的 R1 两块（底座 + 速率上限）+ 一次落盘日志
- 验收（真机，尚未执行）：
  1. `bsp:` 三行 + `fpu` 行齐全，`apic` 与 `cpus` 自洽，`tsc` 是合理频率；
  2. `r1: pci/mchbar` 行与 Linux 侧 `lspci`、`mchbar_dump` 一致；
  3. `r1: gate regs: N PASS / 0 FAIL → VERIFIED`；
  4. `r1: telemetry` 行如实反映 bit0（预计为 0 —— 那就说明写位是 R2 的硬前置）；
  5. ~~`r1: rate` 三组各有 `ticks` 与 `ns/acc`，看 `d256/32M` 是否明显快于 `d256`~~
     → **已由第二跑回答（§2.7）：两者相当、且都不预热 ⇒ span 不敏感，
     速率由 MLP 决定。原判读方向作废；128 MB 可缩到 32 MB。**
  6. `r1: ws released ... rc=0`（内存已归还）。
  6c. `r1: act` 行给出 `act_delta` / `act/acc` / `act/s` 与 `verdict`；
      `FROZEN` ⇒ R2 路线作废（设计方已预授权此判定），`OK` ⇒ R1 彻底闭环。
  6b. `r1: opp` 行给出实测 `dclk`/`gear`/`tck`，且 `sref/ref3200` 与 `tc_cas.tcl`
      自洽（tcl=46 ⇒ TC_* 按 tCK）；若 `dclk=?` 则说明 `PWM_NON_SR_COUNT` 也被
      telemetry 位挡住 —— 那 OPP 只能靠外部换算，需要在日志里保住原始值。
- 依赖：Phase 1b（内存底座）之后

### R2 — 校准复现

- 内容：在 init 里重跑步长扫描（64 B ~ 256 KB）
- 验收：复现出 `64 B≈0.32 / 128 B≈0.57 / 192 B≈0.74 / 256 B≈0.89 / 大步长≈0.93`
- 意义：证明 init 环境确实更干净（噪声应显著低于 Linux 侧的 ±5%）
- 若对不上：优先查 `rdtsc` 时基、连续内存是否真的物理连续、telemetry 是否两个 MC 都开

### R3 — bank 指纹

- 内容：工作集 > L3（≥32 MB）的指针链，依赖链天然打穿缓存，**不需要 clflush**
- 方法：在两地址间交替访问，测 ACT/访问；同 bank 会强制冲突 → 高出峰
- 验收：扫 256 B 网格（0 ~ 2 MB）能得到可解释的周期
- 风险：这是全项目最不确定的一步；`bg0hash`/`eim` 可能把周期糊掉

### R4 — 相邻行定位

- 内容：在 R3 找到的 bank 分组内，区分"同 bank 不同 row"与"同 bank 同 row"
- 判据：row hit 会少一次 ACT（0.5 vs 1.0），同 bank 不同 row 稳定 1.0

### R5 — 无害 hammer

- 内容：只测 ACT 速率上限、RFM 触发点、时序抖动，不追求翻转
- 意义：这一步就能出"这平台的防御在哪触发"的实测结论
- 验收：给出 ACT/s 上限与 RFM 阈值的实测值

### R6 — 翻转与 ECC oracle（远期）

- 前提：R5 证明 ACT 速率能压过 RFM 阈值
- 手段：`ECCERRLOG0/1` 的 `ERRBANK/ERRRANK/ERRBANKGROUP/ERRCOL/ERRROW`

---

## 六、需要设计方拍板的开放问题

1. **代码放哪**：~~新增 `src/init/experiments/`，还是挂在现有 phase 里？~~
   → **已定（2026-10-31）**：`src/init/rowhammer/`，独立业务目录。
2. **插在哪个 Phase**：~~推荐 Phase 3c 之后、Phase 4 之前~~
   → **已定（2026-10-31）**：`init_leave_with_log()` 内、sink 调用之前
   （输出必须与实验记录同在一份落盘文件里）。
3. **结果格式** → **已定（2026-10-31）**：`key=value` 单行汇总（`rowhammer: r1: ...`），
   理由不是好看，是宿主侧能直接 diff 两次启动；原始采样一律以**原始计数**
   （TSC tick）落盘，不让日志里出现无法复核的换算结果。
4. **是否允许改 `INIT_RING_SIZE`**（若要存原始采样而非汇总）—— 仍未触发：R1 只出汇总，
   目前 2 MiB 环连零头都没用掉。等真需要逐点采样（R3 网格）再议。
5. **是否允许在 init 写 MCHBAR**（telemetry 位）→ **已批准（2026-10-31），带兜底**：
   - 写失败 / 读回 bit0 仍为 0 → 报一行、`s_telemetry_ok=false`、**放弃 R2**，
     不 `init_fatal`（诊断计数器不值得让机器开不了机）；R1 速率测量照跑；
   - 写成功但计数不涨 → 由 `r1_rate_probe` 用**访问量已知**的 d256 扫描判定
     （`act/acc ≈ 0`），判 `FROZEN`：本代 MC 不吐 ACT，R2 整条路线作废，
     转 R5 纯速率判据；
   - 判据阈值：`act/acc` 落在 [0.30, 1.50] 之外判 `IMPLAUSIBLE`（先怀疑计数器
     语义，不拿去推算 bank/row），0.89 附近判 `OK`。
   2026-10-31 真机首跑的硬证据：bit0=0 时 `PWM_ACT_COUNT` 读 2764/2840，
   而整个 init 搬了几十 MB —— 真按 256 B 粒度该是 20 万量级。差两个半数量级
   说明这时它**根本不是 ACT 计数器**。不写这一位，R2 的「ACT/访问」无从谈起。
6. **大工作集额度** → **已定并已修正（2026-10-31 第二跑）**：128 MB 能用，
   但 §2.7 证明 **span 不敏感**（32 MB 与 128 MB 的 256B 步长速率差 2%），
   所以 128 MB 只是"留余量"，下一步可缩到 32 MB 省一次大分配。
   纪律不变：**拿的必须还** —— 结束 `pages_set(_, free)`，还的是 kernel 的 free_segs。
7. **门控方式** → **已答（无需新开关）**：`rowhammer_attack()` 的调用点在
   `init_leave_with_log()` 内，而该函数第一句就是 `if (!g_init_boot_cfg.leave_with_log)
   return false;` —— `init.leave_with_log=1` 已隐式充当实验总闸，再加开关是重复门控。
8. **验收脚本**：kshell-ci 只覆盖 kernel 侧，init 侧要不要另起一套
   —— 仍开放。R1 的输出目前靠人读 `init_log_*.txt`（`Tools/logtext` 已能转全量文本），
   建议真机跑过两次之后再决定要不要写提取/diff 脚本（先有数据再谈自动化）。

---

## 七、纪律

- 每阶段一个 commit；设计方反馈与否决理由写进 message（CONSTITUTION §七）。
- 数据落盘后由宿主侧读回校验，口径沿用 `src/tests/ravenfs_readback_verify.cpp`。
- 本文档 → `_spec.md` 的条件：**R2 验收通过 + 冷却**（HISTORIAN.md）。
- 实验代码默认不参与 kernel.elf 构建；若涉及链接布局改动，同一 commit 更新
  `Docs/KERNEL_REFERENCE.md`。
