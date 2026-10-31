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
  5. `r1: rate` 三组各有 `ticks` 与 `ns/acc`。判读方向要小心：`d256/32M` 明显**快**于
     `d256` ⇒ 32 MB span 的访问被缓存吃掉了，确认"32 MB 不够、R5 必须用大 span"；
     两者相当 ⇒ 32 MB 也已经打到 DRAM 上，R3 的网格可以小一些。
  6. `r1: ws released ... rc=0`（内存已归还）。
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
5. **是否允许在 init 写 MCHBAR**（telemetry 位）；写失败/写坏的兜底口径
   —— **仍卡着，且是 R2 的前置**。代码现状：只读并显式报 bit0 状态。
6. **大工作集额度** → **已定（2026-10-31）**：取 **128 MB**（不是 32 MB）。原因见
   §五 R1 第三回合：256B 步长只触碰 span/4 行，32 MB span 只有 8 MB 行，
   全在 L3 里，测不出 DRAM 速率。设计方已确认 init 阶段整机 32 GB 只用掉 ~80 MB。
   纪律：**拿的必须还** —— 结束 `pages_set(_, free)`，还的是 kernel 的 free_segs。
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
