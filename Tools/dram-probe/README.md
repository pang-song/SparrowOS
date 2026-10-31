# Tools/dram-probe —— DRAM row buffer / 地址映射测量探针

> 定位：**阶段 1** 的无害实验工具。不做任何 hammer，只回答一个问题：
> **本机能不能观察到 DRAM 的 row buffer 行为（row hit / row conflict）？**
> 观察不到，后面的地址映射反推、aggressor 构造全部无从谈起。
>
> 归属：host 侧实验工具，与 `Tools/tcg-trace`、`Tools/kvm-run` 同级。
> 不受内核构建纪律（§1.2 g++ / §3.1 零标准库）约束 —— 它是用户态程序。

---

## 一、本机实验对象（2026-10-31 实测记录）

| 项 | 值 | 来源 |
|---|---|---|
| 机型 | LENOVO 21LE / BIOS NJCN62WW | SMBIOS type 0/1 |
| CPU | Core Ultra 7 155H（Meteor Lake-H），P 核 0-11，E/LP-E 12-21 | `lscpu` / `/sys/devices/cpu_core/cpus` |
| 内存 | 2 × 16 GB，SK hynix `HMCG78AGBSA095N`，DDR5-5600，**1Rx8**，SODIMM | `dmidecode -t 17` |
| 拓扑 | MC0-ChannelA-DIMM0 / MC1-ChannelA-DIMM0 → **每条 DIMM 独占一个控制器的通道** | SMBIOS locator |
| 子通道 | DDR5 一条 DIMM = 2 个 32-bit 子通道 → 全机 **4 × 8 GB** | `igen6_edac` |
| 颗粒 | 每子通道 4 颗 x8 16 Gb，32 bank（8 BG × 4），65536 row，单颗 page 1 KB | 由型号与容量推导 |
| 逻辑 row | **4 KB / 子通道**（1024 列 × 4 B） | 同上 |
| ECC | SMBIOS `Error Correction Type: None` → 只有 DDR5 on-die ECC | `dmidecode -t 16` |
| TSC | 2995.2 MHz（invariant） | `dmesg` + 本工具校准 |

### 理想映射模型（可证伪的预测）

若"无 hash、子通道交织粒度 ≥ 4 KB"成立，则 2 MB 连续物理地址恰好等于
32 bank × 32 row：

```
bit[1:0]   字节内偏移
bit[11:2]  列
bit[16:12] bank group + bank
bit[32:17] row
```

于是 `row-scan` 应当出现 **每 128 KB 一个周期** 的尖峰（同 bank、不同 row）。

---

## 二、测量原理

对每个偏移 `off`，取两个地址 `a = base`、`b = base + off`：

```
cold  = clflush(b) → 计时读 b                 ← 基准：b 是纯冷读
pair  = clflush(a) clflush(b) → 读 a → 计时读 b ← a 先把 a 所在 bank 的 row 打开
ratio = p5(pair) / p5(cold)
```

`ratio` 是唯一判据（绝对值会被电源状态漂移污染）：

| ratio | 含义 |
|---|---|
| < 0.80 | **row hit** —— a 把 b 的 row 打开了 |
| 0.90 ~ 1.10 | 无关系 —— 不同 bank，**或 MC 根本不保持 row 打开** |
| > 1.20 | **row conflict** —— 同 bank 不同 row，多付一次 tRP |

统计量统一用 **5% 分位**而不是最小值：min 会被单次计时抖动打穿
（实测 min 会在 20 ns ~ 280 ns 之间乱跳，p5 稳定）。

---

## 三、构建与运行

```sh
./build.sh                       # gcc -O2，只依赖 libc
sudo ./prep.sh on                # 锁频 / 锁 uncore / 关 C6-C10（见下节）
sudo ./dram_probe info           # 环境 + 大页 + 物理连续性
sudo ./dram_probe baseline       # 控制组，验证测量链路
sudo ./dram_probe pair-sweep     # 时延 vs a/b 偏移
sudo ./dram_probe row-scan --csv-out /tmp/rowscan.csv
sudo ./prep.sh off               # 恢复
```

`info` 需要 root 才能读 `/proc/self/pagemap` 拿到 PFN、确认 2 MB 大页物理连续。
拿不到时探针仍能跑，但"物理连续"这个前提无法证实，结论要打折。

---

## 四、为什么要 `prep.sh`（不锁就测不出东西）

本机默认状态实测：

| 项 | 默认值 | 影响 |
|---|---|---|
| `scaling_governor` | `powersave` | 核心 1.45~1.7 GHz 反复跳 |
| `intel_pstate/min_perf_pct` | 8 | 同上 |
| uncore 频率 | min **400 MHz** / max 3300 MHz | 空载掉到最低档，ring 穿越时延暴涨 |
| cpuidle | POLL / C1E / C6 / C10 全开 | 进出 C6 一次几十 ns |

后果是**单次冷读时延高达 246~270 ns**（典型 DDR5 约 90 ns），
而 row conflict 的增量只有 ~30 ns —— 相对信号被压到 10% 以下，
不锁频就会被抖动完全淹没。

`prep.sh` 做的事：governor → performance、`min_perf_pct=100`、
uncore `min_freq_khz` 拉满、关掉 C6/C10（保留 POLL/C1E），
原值备份到 `/tmp/dram-probe-orig`，`off` 逆序恢复。

---

## 五、当前结论（2026-10-31，未锁频状态）

### 测量链路是好的

| 对照 | 实测 | 说明 |
|---|---|---|
| L1 命中（clflush 后同址再读） | 26.0 ns | |
| 对偶 `offset=0`（b == a） | **34.7 ns** | 比冷读快 **7 倍** |
| 单次冷读 | 245.7 ns（min）/ 297.8 ns（med） | 注意：比典型 DDR5 慢约 3 倍 |

`offset=0` 能测出 7 倍差 → **计时链路没有问题**，能分辨"命中"与"未命中"。

### row buffer 行为：完全测不到

`row-scan` 扫 2 MB 内 512 个 4 KB 页（`--reps 2000`）：

```
row hit 候选     : 0 / 511
row conflict 候选: 0 / 511
ASCII 剖面: （全空，ratio 全部落在 0.90 ~ 1.10）
```

`pair-sweep` 补充证据 —— **即使 a/b 在同一个 4 KB row 内**（delta = 64/128/192 B，
相邻 cache line），b 的时延也毫无改善（0.96x / 1.02x / 1.01x）：

```
       delta     min_ns      p5_ns     med_ns  vs_base
        64 B      26.71     255.75     290.47     0.96x   ← min 是抖动假象，p5 才是真的
       128 B      30.72     270.44     309.83     1.02x
       192 B      35.39     268.43     301.15     1.01x
       256 B     273.78     279.12     304.49     1.05x
```

**prime 一个地址，对同 row 的邻居访问没有任何帮助** —— 说明 row 在被读完之后
并没有保持打开。

### 判读

两种可能，需要锁频后区分：

1. **MC 采用 close-page（auto-precharge）策略** —— 每次访问都付
   precharge + activate，那么 row hit 不存在、row conflict 也不额外收费，
   ratio 恒等于 1.0。**这正是当前数据的样子。**
2. 电源状态把 250 ns 的固定开销叠在上面，30 ns 的差异被稀释到噪声里。

第 2 条可以靠 `prep.sh` 排除；如果锁频后仍然全平，那就基本可判定是第 1 条。

### 若是 close-page，方法必须换

DRAMA 式的"先开 row 再测邻居"依赖 open-page 策略。若平台关页，则要换成
**激活速率（throughput）法**：

- 在固定时间窗内对一组地址反复访问，测 **ACT 吞吐**
- 全部落在同一 bank → 受 tRC 限制，吞吐被卡死
- 分散到多个 bank → 吞吐成倍上升
- 扫描地址集合的构造方式，吞吐的台阶就是 bank 位落点

这条路不依赖 row 保持打开，是 Blacksmith / TRRespass 在 DDR4 上用的同一思路。

---

## 六、已知局限

| 局限 | 说明 |
|---|---|
| 硬件预取器 | 小偏移（64~192 B）会被 L2 streamer 干扰，`min` 造出 20~40 ns 的假快值；已改用 p5 规避 |
| 混合架构 | 必须 pin 到 P 核（0-11），E 核时延体系不同，混在一起数据无意义 |
| 大页依赖 | 2 MB 扫描要求 THP 生效且物理连续；拿不到 PFN 时无法证明 |
| 单点对照 | 只用了 `a = base` 一个参考点；若 base 本身落在特殊位置（如与某子通道绑定），可能整体偏移 |
| 未做 hammer | 本工具**故意**不做 hammer。翻转复现属于阶段 3，前置条件尚未满足 |

---

## 七、MCHBAR 地址解码寄存器（2026-10-31 新增，重要）

`mchbar_dump` 读 Intel 官方寄存器手册
`Intel-Core-Ultra-H-U-CFG-and-MEM-Registers` 里的地址解码组。**这是绕开时序反推的正路**。

MCHBAR 共享区（MC0 `D800-DFFF`，MC1 整体 `+0x10000`）：

| offset | 寄存器 | 关键字段 |
|---|---|---|
| `D800` | `MAD_INTER_CHANNEL` | `DDR_TYPE(2:0)`、`CH_L_MAP(4)`、`CH_S_SIZE(19:12)`×0.5GB、`CH_WIDTH(28:27)` |
| `D804` | `MAD_INTRA_CH0` | `bg0hash(17:15)`、`bg1hash(20:18)`、`bg2hash(23:21)`、`decoder_ebh(24)`、`eim(8)`、`ecc(13:12)` |
| `D808` | `MAD_INTRA_CH1` | 同上 |
| `D80C` | `MAD_DIMM_CH0` | L/S 两个 DIMM 的 size / x8-x16 / rank 数 |
| `D810` | `MAD_DIMM_CH1` | 同上 |

### bg*hash 就是"未知"的答案

```
0x0 disable   0x1 A[6]   0x2 A[7]   0x3 A[8]
0x4 A[9]      0x5 A[10]  0x6 A[11] (DDR5 only)
```

即 `BG[n] ^= A[k]`。手册注明 **`BGHash XOR is not affected by EIM`**，
哈希与交织模式是两套独立机制。

### 两个必须记住的坑

1. **哈希用的是 DRAM 列地址位 `A[6]`–`A[11]`，不是系统 PA 位。** `A[i] → PA[i]`
   的换算取决于几何（x32 通道 / x8 颗粒 / BL16），不能拍脑袋，**必须用
   `dram_probe` 的时序测量交叉验证**。时序探针由此从"发现手段"降级为"验证手段"。
2. **DDR5 没有 sub-channel 概念。** 手册明确：DDR5 = 2 MC × 2 channel（共 4），
   无 sub channel。一条 DDR5 SODIMM 的两个 32-bit 半区分别挂在 MC 的 Ch0 / Ch1 上
   —— 与 `igen6_edac` 报的 4 × 8 GB 完全一致。`CH_WIDTH` 应读出 `x32`。

### 访问路径

MCHBAR 在 PCI `0:0.0` offset `0x48`（bit0=MCHBAREN，基址 `41:17`，128 KB 对齐）。
`lspci -xxx` 非 root 只读得到前 64 字节，`0x48` 够不着 → 必须 root + `/dev/mem`。
TXT 模式下寄存器被锁，但只读不受影响。

```sh
./build.sh
sudo ./mchbar_dump
```

### 实测值（2026-10-31，本机）

| 寄存器 | 值 | 解读 |
|---|---|---|
| `MAD_INTER_CHANNEL` | `0x08010001` | DDR5 / x32 / 8 GB / 虚拟通道 L→物理 Ch0 |
| `MAD_INTRA_CH0/1` | `0x01018100` | `eim=1`、`decoder_ebh=1`、`bg0hash=A[8]`、`bg1/bg2=0` |
| `MAD_DIMM_CH0/1` | `0x00000010` | x8、1 rank、8 GB |
| `PM_OPP_SREF_IDLE_TIMER` | `0x320` = 800 | **≈571 ns 空闲即进 self refresh** |
| `TC_ACT` | `0x1a06841020` | tRCD=26、tFAW=32、tRRD_sg/dg=8（DCLK≈1400 MHz） |
| `TC_REFm` | `0xD0` = 208 | tRFM ≈ 148.6 ns（RFM 存在） |
| `ECCERRLOG0/1` | 0 | on-die ECC 纠错不上报 MC |

### 坑：`PWM_ACT_COUNT` 默认不统计真实 ACT

`0xDA10 OS_TELEMETRY_CONTROL` 的 `bit0 EnableOSTelemetry` 默认 = **0**，
此时 `PWM_ACT_COUNT` 只在它自己的 PWM 窗口累加，**不反映真实激活流量**。
实测症状：512 KB 窗口 8192 次冷读 → ACT 增量 0，而空闲背景却是 315 ACT/s。

```sh
sudo ./mchbar_dump --telemetry on     # 打开 0xDA10.bit0
sudo ./dram_probe act-sweep           # 再量字节/激活
```



### 刷新窗口：per-row 间隔是 64 还是 32 ms（`--dclk` / `--tck-ps`）

行锤的判据是"一条 row 在一个刷新窗口里被开合多少次"。**窗口取错 2 倍，对外报的
倍数就全错**，而且这个错在日志里看起来完全正常（24.8 万 vs 12.4 万都很"像个数"）。
所以它必须从寄存器读，不能从"JEDEC 说是 64ms"或"tREFI 只有一半所以是 2×"推。

三处读数，缺一不可：

| 读数 | 偏移 | 回答什么 |
|---|---|---|
| `TC_RFTP.tREFI`（18 bit，tCK） | 通道 +`0x4A0` | 刷新**命令**间隔（不是 row 间隔！差 rows_per_bank 倍） |
| `DDR_PTM_CTL.REFRESH_2X_MODE`（3:2） | `0x5880` | 2× 刷新**允许不允许**：00=永不，01=WARM/HOT，10=仅 HOT |
| `RANK_TEMPERATURE`（每 rank 一字节） | 通道 +`0x424` | MC 认的是 1× 还是 2×（手册：DDR5 1× = `0x2`） |

判读规则：**1× ⇒ 窗口 = tREFW = 64 ms；2× ⇒ 32 ms**。这条与 `rows_per_bank`
无关 —— tREFI 本来就是按 `tREFW / rows_per_bank` 定额的。行数只用于自洽性反查
（`64ms / tREFI` 应落在 32K 量级）。

tCK 从哪来：`PWM_NON_SR_COUNT` 数的是非自刷新的 DCLK，`SC_GS_CFG.bit31` 给 gear
（0=Gear2, 1=Gear4），`tCK 频率 = gear × DCLK`。注意**空闲 500 ns 就进自刷新**，
计数器会停走，所以自测期间必须一直有请求（`--dclk` 里用 64 MB 顺序读改写压着）。

```sh
sudo ./mchbar_dump --dclk 1        # 自测 DCLK（忙等 1 s），再算 tCK 并 dump 刷新窗口
sudo ./mchbar_dump --tck-ps 358    # 不想跑忙等：直接给 tCK（默认 358 = DDR5-5600）
```

`--dclk` 会**先临时打开** `OS_TELEMETRY_CONTROL.bit0`（否则 `PWM_NON_SR_COUNT`
只在它自己的 PWM 窗口累加，1 s 只涨两万多，换算出的 tCK 会是 11 µs 这种垃圾），
结束后按原值恢复。两道闸门：DCLK 不在 [100, 4000) MHz、tCK 不在 [0.2, 2.0) ns
就**拒绝换算**，只打原始 tCK 计数——宁可缺一列，也不让假换算数进日志。

本机实测（2026-10-31）：`REFRESH_2X_MODE=00`、`tREFI=5460 tCK`、器件 16 Gb
⇒ **1×，窗口 64 ms**（详见 `Docs/Debug/rowhammer_plan_draft.md` §2.31）。

自检：DDR5-5600 应读出 tCK 357~358 ps；若读出 1432 ps（4 倍），说明 gear 因子写反了
（`init.elf` 上踩过这个坑，CL46 会变成 65.9 ns —— DDR5 不可能）。


### act-rate 实测结论（2026-10-31 定稿）

前提：`--sec 2 --threads 12`，ACT 计数 = MC0(`0xD8C0`) + MC1(`0x1D8C0`)，
两个 MC 的 `OS_TELEMETRY_CONTROL`（`0xDA10` / `0x1DA10`）都需置 bit0，
否则稳定少一半（曾长期卡在 0.5 就是这个原因）。

| 步长 | ACT/访问 | 模型 `min(1, s/256)` |
|---|---|---|
| 64 B | 0.321 | 0.25 |
| 128 B | 0.569 | 0.50 |
| 192 B | 0.740 | 0.75 |
| 256 B | 0.887 | 1.00 |
| 512 B | 0.949 | 1.00 |
| 4 KB | 0.970 | 1.00 |
| 128 KB | 0.914 | 1.00 |
| 256 KB | 0.927 | 1.00 |

判读：

- **激活粒度 ≈ 256 B 量级**（按小步长反推 185~268 B，随步长缓升，
  不是硬台阶）。物理 4 KB page 在系统地址空间里被切散成约 16 份，
  与 `eim=1` + `bg0hash=A[8]` 的打散设定一致。
- 大步长平台 0.93 而非 1.00，缺口约 7%，推测为 `clflush` 在
  60 M 访问/s 下少量未命中失败，不产生 ACT。
- **对行锤的含义**：aggressor 对不在"相邻 4 KB 页"，而在 256 B 网格上。
  "连续地址 = 同一条 row"这个基本假设在本平台不成立。

刻度基准：128 KB / 256 KB 步长跨越 32~64 个 bank，数学上保证每次访问
必然换 row，理想值 1.0 —— 实测 0.91/0.93，即计数器口径基本正确。

## 八、下一步

1. `sudo ./mchbar_dump` → 拿到 `CH_WIDTH` / `CH_S_SIZE` / 三个 `bg*hash` / `eim` /
   `decoder_ebh` 的实际值。**这一步直接产出 bank 位映射，不需要再猜。**
2. `sudo ./prep.sh on` 后重跑 `baseline` + `row-scan`：
   - 冷读降到 ~100 ns 量级且 ratio 出现结构化 → 时延法可用，接着验证寄存器结论
   - 冷读明显下降但 ratio 仍全平 → 判定 close-page，转 throughput 法
3. 把寄存器值换算成 PA 位掩码，与 `row-scan` 的周期做交叉验证（两者一致才算落地）。
4. 阶段 3 才谈翻转与 DDR5 on-die ECC 的 oracle。

> 另注：MRC 逆向工程（`reverse_research_center/.../mrc_re`）里已有
> `ProgramChannelRegisters` / `ProgramDdrChannelRegs`，且反编译产物出现
> `param_2 + 0xd800` 的引用。**寄存器语义从手册拿，实际写入值从 MRC 挖**，
> 两边可以互证 —— 这是我们相对纯时序方法最大的优势。
