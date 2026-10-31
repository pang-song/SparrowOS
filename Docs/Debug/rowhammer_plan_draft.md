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

## 三、已排除的路径（不要再走）

| 路径 | 结论 | 原因 |
|---|---|---|
| DRAMA 式时延法（clflush-pair） | ❌ 弃用 | 冷读基线 250 ns，row conflict 增量仅 ~30 ns；`row-scan` 512 点全平。**571 ns 的 SREF 空闲阈值**让 row 无法保持打开 |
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
| MMIO 访问 | init 窗口**只覆盖 DRAM**，MMIO 未映射 → 复用 P1 临时映射（NVMe 已用）或 `mmu_map_foreign_identity_4k` | ⚠️ 需接线 |
| 微时序时基 | `init_time` 只给墙钟；微秒/纳秒级测量需直接用 `rdtsc` | ⚠️ 需接线 |

### 4.2 必须承认的约束

1. **ring 只有 2 MiB** → 结果必须压缩成汇总表，不能存原始采样。
2. **init 堆只有 2 MiB** → 大缓冲必须走 `free_ram_explore`，不能上堆。
3. **init 只消除"人"的噪音，不消除"固件"的噪音**：571 ns 的 SREF 空闲阈值、
   uncore 频率、C-state 由 BIOS/EC 决定，init 阶段一样存在。
   这一点必须写进每次实验记录，否则会把固件策略误判成硬件属性。
4. **结果不覆盖**：每次启动生成新日志文件，老日志堆积留档。
5. 实验若在 Phase 4 之前跑，必须保证不破坏 kernel 映像占位与 `P1` 台账。

---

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

- 内容：
  - MCHBAR 映射（P1 临时映射或 `mmu_map_foreign_identity_4k`）
  - 读 `MAD_*` / `PM_OPP_SREF_IDLE_TIMER` / `PWM_ACT_COUNT`，与 Linux 侧 dump 对照
  - `free_ram_explore` 拿一块 N MB 连续物理内存并铺满
  - 结果用 `init_printk` 汇总输出
- 产出：`init` 里一条可跑的 `dram_probe` 骨架 + 一次落盘日志
- 验收：落盘日志里 MC0/MC1 的 `PWM_ACT_COUNT` 与 Linux 侧同量级；`MAD_*` 完全一致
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
3. **结果格式**：人类可读文本 vs 紧凑 CSV-in-log（受 2 MiB 限制）
4. **是否允许改 `INIT_RING_SIZE`**（若要存原始采样而非汇总）
5. **是否允许在 init 写 MCHBAR**（telemetry 位）；写失败/写坏的兜底口径
6. **大工作集额度**：`free_ram_explore` 拿 32 MB 是否可接受，会不会影响 kernel 启动
7. **门控方式**：是否与 `leave_with_log` 一样走 `/boot.cfg` 开关，默认关闭
8. **验收脚本**：kshell-ci 只覆盖 kernel 侧，init 侧要不要另起一套

---

## 七、纪律

- 每阶段一个 commit；设计方反馈与否决理由写进 message（CONSTITUTION §七）。
- 数据落盘后由宿主侧读回校验，口径沿用 `src/tests/ravenfs_readback_verify.cpp`。
- 本文档 → `_spec.md` 的条件：**R2 验收通过 + 冷却**（HISTORIAN.md）。
- 实验代码默认不参与 kernel.elf 构建；若涉及链接布局改动，同一 commit 更新
  `Docs/KERNEL_REFERENCE.md`。
