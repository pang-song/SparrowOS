# panic.elf 只读时间源（RTC / TSC / HPET）设计草案

> 状态：draft — 2026-10-31 落地，TCG（panic.mvp=1）验收通过；未过冷却，不升 spec。
> 设计方基调：**只解读时间源，不写、不改变状态**；三层 RTC/TSC/HPET；
> TSC 必须完成"三端解析"（KVM 与实体机的微观主力）。
> 代码：`src/panic/panic_time.cpp` / `src/include/panic/panic_time.h`，
> 共享 CMOS 读取 `src/arch/x86_64/core_hardwares/x86_arch/cmos_rtc.cpp`，运行期 UC 映射 `panic_mmu_map_mmio()`。

---

## 1. 基调落地成三条硬约束

| 时间源 | 允许做 | **禁止做** |
|---|---|---|
| RTC（CMOS 0x70/0x71） | 写**地址锁存端口**选索引；读数据端口；读 STATUSA.UIP / STATUSB 模式位 | 写数据端口；写 STATUSB.SET / 中断使能；任何"设置时间"的路径 |
| TSC | `rdtsc`（lfence 后读）；CPUID 能力位 | `wrmsr` —— 包括 KVM pvclock 注册（MSR `0x4b564d01` 的语义就是"交一块页"） |
| HPET | 读 GCAP_ID / GEN_CONFIG / MAIN_CNT | 写 GEN_CONFIG（**连"停机清计数器"都不做**）；写比较器 / 中断状态 |

这三条来自一个判断：panic.elf 的职责是**取证**，不是**接管**。
init.elf 的 `hpet_early` 会停计数、清零、再使能——那是"接管硬件"；
panic 读到什么就是什么。设备已经被 init 启动过，panic 只借它的读数。

副作用边界：RTC 的地址锁存写是**读协议的一部分**（不选索引就读不到），
不是状态改写；这一点在 `cmos_rtc.h` 的文件头写死，避免后人"顺手"加一句设置时间。

---

## 2. 三层的职责（不是三个同级时钟，而是三种角色）

```
        ┌────────────── 墙钟（epoch 秒）──────────────┐
RTC ────┤ 只在 init 时读一次，做锚点（秒粒度）        │
        └──────────────────────────────────────────────┘
        ┌────────────── 微秒主力（会走字）────────────┐
TSC ────┤ KVM / 实体机：rdtsc × fs_per_cycle          │
HPET ───┤ TCG：QEMU 虚拟时钟；以及 TSC 的校准源        │
        └──────────────────────────────────────────────┘
```

- **RTC 只当锚点**：一次读取给出 `posix_s`，此后不再读 —— 秒级的 CMOS
  读一次要跨多个端口，panic 现场不值得重复；
- **TSC 是微观主力**（设计方点明）：`rdtsc` 不碰设备、不碰页表、不需要映射，
  是 panic 世界唯一"零副作用"的计时手段；
- **HPET 有两个身份**：TCG 下它是唯一可信的微秒源；在 KVM/实体机上它是
  TSC 频率的**实测校准源**（也是唯一能自证的那一端）。

锚点方法：在 RTC 读的**前后**各取一次所选时基的 tick，用中点配那一刻的秒值。
RTC 只有秒粒度，微秒级偏斜本来就不可见；中点只是把误差对折掉，不引入额外状态。

---

## 3. TSC 频率「三端解析」

```
端 1  CPUID.15H   hz = ECX × EBX / EAX        （晶体频率 × TSC:晶体 倍率）
端 2  CPUID.16H   hz = EAX × 1 MHz            （标称基频，兜底）
端 3  HPET 实测   fs/tick = Δns × 1e6 / Δtick  （20 ms 窗口，唯一自证值）
```

- 端 1 先卡病态值再加乘（晶体 ≤ 1 GHz、倍率 ≤ 1e5），避免 `ECX×EBX` 溢出；
- 端 2 按 Intel SDM 的语义**只在 15H 缺失时兜底**，并标记 `trusted=0`
  （标称基频 ≠ 实测 TSC，尤其在睿频/虚拟化下）；
- 端 3 只读：窗口起点就是"当前计数器值"，不停止、不清零、不重启 HPET；
  窗口 20 ms，失败（计数器冻结 / 窗口没走完）就返回 0，绝不挂死。

**互证与择一**：

| 可用端 | 采用 | `confirmed` / `trusted` |
|---|---|---|
| 15H + 实测，相对误差 ≤ 1% | 15H（名义精确值） | 1 / 1 |
| 15H + 实测，误差 > 1% | **实测**（打 `DIFF` 行） | 0 / 1 |
| 只有 15H | 15H | 0 / 1 |
| 只有实测 | 实测 | 0 / 1 |
| 只有 16H | 16H | 0 / **0** |
| 都没有 | 无 TSC 频率（降级到 HPET/RTC） | 0 / 0 |

为什么误差大时信实测：实测包含固件与虚拟化层的真实倍率，15H 在部分平台上
给的是"设计值"而非"跑起来的频率"。日志里两端都摊开打，谁被选中一眼可查。

---

## 4. 环境三端（TCG / KVM / BARE）与 kernel 同口径

| 环境 | 微秒源 | 理由 |
|---|---|---|
| TCG | HPET | QEMU 虚拟时钟下 TSC 不可信（kernel `tsc_regist()` 同一判据） |
| KVM | TSC | invariant TSC + 实测给频率；**不注册 pvclock**。注意 KVM 常把 CPUID.15H 填零（拿不到 tsc_khz 时），端 3 实测是主力兜底 |
| BARE | TSC | 同上；TSC 非 invariant 且 HPET 可用时退回 HPET |

TCG 下仍然把三端解析完整跑一遍并打日志——因为 TCG 是这套解析代码**唯一能
自动验收**的环境；不跑就等于交付一份没执行过的分支。

非 invariant TSC 的处理：会随 P-state 变率，取证窗口里"慢一点但确定"比
"快但可能漂"更值钱，所以在 HPET 可用时改用 HPET，并打一行说明。

---

## 5. bbs v7：只加一个字段

```c
// ── v7：HPET MMIO 物理基址（panic 只读时间源之一）──
// ACPI HPET 表 Base_Address，4K 对齐；0 = init 没找到 HPET 表。
phyaddr_t hpet_mmio_pa;
```

- 设备基址事实上固定（`0xFED00000`），但 panic **不猜**：init Phase 1 已经用
  XSDT 解析过一次（`g_init_hpet_pa`），Phase 4 交接的是同一次解析结果。
  两边对"哪颗 HPET"必须没有第二种答案。
- 字段加在结构体末尾，既有偏移（含 `panic_stack_top == 208`）一个没动；
  `PANIC_BBS_VERSION` 6 → 7，kernel/init/panic 三个镜像同一次构建一起换。
- 交接的是**地址**，不是"怎么初始化"：panic 自己读 GCAP/GEN_CONFIG 判可用性。

---

## 6. HPET 只读判据与访问路径

```
panic_time_init
  └─ probe_hpet(bbs)
       ├─ bbs->hpet_mmio_pa == 0 / 非 4K 对齐        → off
       ├─ panic_mmu_map_mmio(pa, 0x400, &va)         → UC，运行期分区
       ├─ GCAP_ID.COUNTER_CLK_PERIOD != 0 ?
       └─ GEN_CONFIG.ENABLE_CNF == 1 ?               → 只读这一位，不去置位
```

- 映射走 `panic_mmu_map_mmio`（P4 是封印的证据模型；运行期映射一律走
  槽 `[129..255]` 的未封印分区），缓存策略固定 **UC**；
- 物理窗只铺 RAM，HPET 不在窗里，所以必须另开页表叶子——这也顺带把
  NVMe BAR 要用的那条路先打通了；
- 32-bit 计数器机型：`hpet_ticks()` 在读取侧累计回绕（`+2^32`），
  不写硬件；
- 换算不用 128 位除法：
  `ns = (count/1e6)×period_fs + (count%1e6)×period_fs/1e6`。

---

## 7. 降级矩阵（任何一层失败都不 halt）

| 失败点 | 后果 | 仍可用 |
|---|---|---|
| MMU 未重建 / HPET 映射失败 | 没有 HPET | TSC（KVM/BARE）+ RTC |
| CPUID 15H/16H 都无 + 无 HPET | 没有 TSC 频率 | RTC 秒级 |
| TSC 非 invariant 且无 HPET | 用 TSC（标记未验证） | TSC + RTC |
| RTC 读失败 | 墙钟 = uptime（posix=0） | TSC/HPET 间隔 |
| 全部失败 | `clock=none` | 串口/屏幕出口 |

`panic_time_spin_us()` 只在"会走字"的时基（TSC/HPET）上等待；RTC-only 时
直接返回，不假装能定时。NVMe 平台的 `delay_us` / 超时判定将基于它。

---

## 8. TCG 验收（panic.mvp=1，`/tmp/opencode/tcg/time_mvp1.serial`）

```
panic_time: env=2 tsc(present=1 invariant=0 deadline=0)
panic_time: hpet pa=0xfed00000 va=0x408000100000 period_fs=10000000 enabled=1 64bit=1 usable=1
panic_time: tsc/cpuid15 absent (max_leaf=0xd)
panic_time: tsc/cpuid16 absent
panic_time: tsc/measured -> 2960884691Hz fs/tick=337736 (window=20ms, hpet)
panic_time: tsc chosen 2960884691Hz fs/tick=337736 confirmed=0 trusted=1
panic_time: rtc 2026-10-31 14:37:31 UTC epoch=1793457451
panic_time: clock=hpet anchor_ns=1793457451000000000 anchor_tick=0x2af27cd9
panic_time: now epoch=1793457451 ns=001716175 src=3 us_ok=1
```

验收判据：

1. `hpet ... usable=1`（UC 映射 + 只读判据都成立）；
2. `tsc/measured` 有值（实测分支真的执行过，而不是被跳过）；
3. `clock=hpet`（TCG 策略生效：TSC 不作微秒源）；
4. `rtc ... epoch=` 与宿主日期一致；
5. 末尾 `now` 与 `anchor` 的差 ≈ 串口走到这一行的时间；
6. 全篇无 `PANIC-IN-PANIC` / `#PF`。

普通启动（panic.mvp=0）回归 3/3 `RESULT=KSHELL`；init 侧 HPET 自映射日志不变
（`MMIO selfmap: HPET p=0xfed00000 -> v=... (UC)`）。

### 8.1 KVM 实测（`dev_tools/kvm-run`，`/tmp/opencode/tcg/kvm_time_mvp1.serial`）

```
panic_time: env=1 tsc(present=1 invariant=1 deadline=1)
panic_time: hpet pa=0xfed00000 va=0x408000100000 period_fs=10000000 enabled=1 64bit=1 usable=1
panic_time: tsc/cpuid15 absent (max_leaf=0x23)
panic_time: tsc/cpuid16 absent
panic_time: tsc/measured -> 2995212057Hz fs/tick=333866 (window=20ms, hpet)
panic_time: tsc chosen 2995212057Hz fs/tick=333866 confirmed=0 trusted=1
panic_time: rtc 2026-10-31 14:40:45 UTC epoch=1793457645
panic_time: clock=tsc anchor_ns=1793457645000000000 anchor_tick=0xd060238f
panic_time: now epoch=1793457645 ns=000604562 src=2 us_ok=1
```

三点值得记：

1. **端 1/端 2 都空，端 3 顶上**：本机 KVM 的 `CPUID.15H` 存在叶子但返回全零
   （hypervisor 没拿到 `tsc_khz` 时不填），`CPUID.16H` 也没有 —— 如果只做 15H，
   这里就只剩 RTC 秒。实测分支把 TSC 救了回来，`trusted=1`、`clock=tsc`。
2. **与 kernel 的独立路径互证**：kernel `tsc_regist()` 走 KVM pvclock（要写
   MSR 注册页），日志 `tsc_fs_per_cycle = 0x5182b = 333867`；panic 不写 MSR，
   只用 HPET 实测得 `333866` —— **差 1 fs / 333867 ≈ 3 ppm**。
3. `now` 的 ns 在锚点后 0.6 ms，与串口走到这一行的耗时同量级；`env=1`
   说明 KVM 判据（CPUID 0x40000000 厂商串）与 kernel 一致。

KVM 普通启动（panic.mvp=0）2/2 到达 `##KSH_READY##`，无 panic；AP wake
延迟从 TCG 的 `0 ns` 变成 40–98 µs，说明 TSC 确实在走。

工具备注：本机 `dev_tools/kvm-run` 默认的 patched QEMU（`~/PS_git/qemu/build`）
目前加载失败（`libnfs.so.16`，系统只有 libnfs 7 / `.so.17`）。本轮改用系统
`qemu-system-x86_64`（11.1.2）+ `QEMU_BIN=` 覆盖，停机判据走串口正则而不是
魔法断点；这不影响时间源验收，但 `--ring` / vmcore 打捞本轮不可用。

---

## 9. 尚未覆盖 / 待补

| 项 | 现状 | 计划 |
|---|---|---|
| KVM 分支实测 | ✅ 2026-10-31 已验（`env=1`，15H/16H 均空，实测 333866 fs/tick，与 kernel pvclock 的 333867 差 3 ppm） | 保持 |
| 实体机 invariant TSC | 未验 | 真机一轮，记录 `cpuid15` 与实测差异 |
| RTC 时区 | CMOS 本地时间按 UTC 解读（与 init 同口径） | 需要时在 bbs 里加时区偏移，别在 panic 里猜 |
| 32-bit HPET 回绕 | 代码有累计逻辑 | 找一台 32-bit 计数器机型验证 |
| kernel `rtc.cpp` 的 macro_tm 方言 | 仍是旧实现，未切到 `cmos_rtc` | 独立提交（改 kernel 链接集，需单独回归） |

---

## 10. 与 NVMe / FS 的关系

- NVMe 平台层的 `now_us` / `delay_us` / 超时判定直接落在
  `panic_time_now_us()` / `panic_time_spin_us()`，不需要第二套时基；
- dump 头、RavenFS 占位文件的 inode 时间戳都从 `panic_time_now()`（epoch 秒 +
  纳秒）取，与 init 侧 `init_time_now()` 同一锚点口径；两份实现共用
  `cmos_rtc.cpp`，不产生"两个世界时间对不上"的分叉。
