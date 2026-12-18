# pt-capability —— 逐逻辑处理器枚举 Intel PT 能力，判断「全核是否同构」

异构封装（P 核 / E 核 / LPE 核）上，同一份 `IA32_RTIT_*` 配置可能在某些核上
直接 `#GP`。手册对每一处 `#GP` 条件都给了明确的 CPUID 判据（Table 36-11 /
36-12 的 Behavior 列），所以**配置前逐核查 CPUID 是契约要求，不是保险**。

本工具把这条要求做成一条命令：绑到每个逻辑处理器各读一次 CPUID，把结果分组、
逐字段比对，最后算出「一套配置能不能同时套用到全部核」。

---

## 1. 判据出处（唯一权威）

| 内容 | 出处 |
|---|---|
| PT 是否存在 | `CPUID.07H.00H:EBX[25]`（§36.3.1 第一句） |
| 能力位 / 输出方案位 | Table 36-11（`CPUID.14H.00H` 的 EAX/EBX/ECX） |
| 范围数 / 频率编码位图 | Table 36-12（`CPUID.14H.01H` 的 EAX/EBX） |
| RIP vs LIP | §36.3.1.1 + Table 36-11 `ECX[31]` |
| 核类型 | Vol.1 Table 21-63（`CPUID.1AH.00H:EAX[31:24]`，0x20=Atom / 0x40=Core） |

关键点：**`CPUID.14H.01H` 只在 `14H.00H:EAX > 0` 时才有效**，工具里按这个条件取值。

## 2. 构建与运行

```sh
cmake -S dev_tools/pt-capability -B build-pt-capability
cmake --build build-pt-capability
./build-pt-capability/pt-capability
```

常用参数：

```sh
./pt-capability --verbose            # 再打印每核完整解码
./pt-capability --cpu 12             # 只测一个核
./pt-capability --cpus 0,12-21       # 测指定核
./pt-capability --repeat 20          # 每核重复读 20 次，查读数是否稳定
```

退出码：`0` = 全核一致；`1` = 不一致；`2` = 用法/环境错误（可直接进 CI）。

## 3. 输出怎么读

1. **逐核原始值**：`cpu / apic / core / fms / PT / 14H.00H.EAX / EBX / ECX / 14H.01H.EAX / EBX`
   —— 原始值全量打印，不丢信息，肉眼或 `diff` 都能直接比。
2. **能力分组**：按能力字段去重，每组给出完整解码。异构机器通常 2~3 组。
3. **逐字段差异**：只列不一致的字段，并标明是哪几个 cpu。
4. **全核公共可用集合**：逐位 AND —— 这就是「一套 MSR 配置能同时开满所有核」的上限。
   频率类字段是**编码位图**，不是数值，用之前必须查这张表。
5. **结论 + 退出码**。

## 4. 边界：这个工具不做什么

- **只读 CPUID，不碰任何 MSR**（无 root、无副作用、不影响正在跑的 trace）。
- 因此它**不能证明 MSR 真的可写**。真正的验收要在内核里做一次
  `WRMSR → RDMSR 回读 → 检查 IA32_RTIT_STATUS.TriggerEn/Error` 的往返，
  那一步必须在内核态做（见 `src/arch/x86_64/core_hardwares/x86_arch/pt_blackbox.cpp`）。
- 虚拟机里的 CPUID 会被 hypervisor 过滤（PT 通常整个隐藏）。**必须在真机 Linux
  或裸金属 OS 里跑**；判断是否真机：`systemd-detect-virt` 输出 `none`，
  且 `/proc/cpuinfo` 里没有 `hypervisor` 标记。

## 5. 已知实测（本仓库开发机，2026-11-01）

```
Intel(R) Core(TM) Ultra 7 155H（Meteor Lake，6P×2 + 8E + 2LPE = 22 逻辑核），真机 Linux
```

- 22 核 **全部** `CPUID.07H.00H:EBX[25] = 1`。
- 能力分 **2 组**，唯一差异是 `14H.00H:ECX[31]`：

  | | cpu 0-11（P 核） | cpu 12-21（E 核 / LPE 核） |
  |---|---|---|
  | `ECX[31]` IP payload | 0 = **RIP** | 1 = **LIP** |

- 其余全同：`EBX = 0x5f`（CR3 过滤 / 可配置 PSB+CYC / IP 过滤 / MTC / PTWRITE /
  PSB-PMI 保留；**无**电源事件、**无**事件 trace、**无** TNT 禁用）、
  `ECX[2:0] = 111`（ToPA + 多输出项 + 单区间输出，无 FabricEn）、
  `RANGECNT = 2`。
- 频率编码位图（全核一致）：
  - `MTCFreq` ∈ {0, 3, 6, 9}（bitmap `0x0249`）
  - `CycThresh` ∈ {0..5}（bitmap `0x003f`）
  - `PSBFreq` ∈ {0..5}（bitmap `0x003f`）

结论：这台机器可以用**一套配置**开满 22 核；但 `MTCFreq`/`PSBFreq` 必须落在上面
那几档编码里，随手填个 `5` 或 `6` 会 `#GP`。
