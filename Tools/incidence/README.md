# Tools/incidence —— 发病率战役（连跑 + 逐轮分类 + 汇总）

> **判据与结论的权威文档：`Docs/Debug/BUG_ap_bringup_iret_race_incidence.md`**；
> 本文件只是速查，冲突以报告为准。QEMU 参数 / 档位纪律 → `Docs/Debug/TCG_TRACE_ARSENAL.md`。

## 30 秒上手

```bash
cd /home/PS/PS_git/OS_pj_uefi/kernel

# 0) patched QEMU 自检（TCG / KVM 各一次）
QEMU_BIN=/home/PS/PS_git/qemu/build/qemu-system-x86_64 Tools/tcg-trace/tcg-trace.sh --selfcheck
QEMU_BIN=/home/PS/PS_git/qemu/build/qemu-system-x86_64 Tools/kvm-run/kvm-run.sh   --selfcheck

# 1) 三类战役
Tools/incidence/run_camp.sh tcg 100 tcr                # TCG 默认档
Tools/incidence/run_camp.sh kvm 100 kvr                # KVM 基线
D_CATS=int Tools/incidence/run_camp.sh tcg 100 tno     # TCG 去 in_asm 对照档

# 2) 汇总（计数 + Wilson95%） / 分类器修订后重判
Tools/incidence/summarize.py "$SPARROW_DEBUG_STORE/incidence/kvm_kvr.tsv"
Tools/incidence/reclass.py old.tsv new.tsv
```

## 三条不许动的判据红线

1. **到 kshell = 串口出现硬编码 `##KSH_READY##`**；`kshell>` 提示符只画 GOP 屏幕、
   **不入串口**（`src/utils/kshell_v2.cpp` / `kshell_v2_screen.cpp`）。
2. **不信工具的 `RESULT=`**：`kvm-run.sh` 的 KSHELL 判据是 `grep 'kshell>'`、默认
   `--stop-on` 也没有 `##KSH_READY##` ⇒ 绿轮会被白等成 `HANG`。run_camp.sh 已显式传
   stop-on，最终分类一律以 `classify.py` 为准。
3. **命中面 = `src/scheduler/` 交接段 + 野地址**；判据细节/回验样本见报告 §2.3，
   分类器判据改了必须 `reclass.py` 重跑全表，不许只改新增轮。

## 文件

| 文件 | 角色 |
|---|---|
| `run_camp.sh` | 战役驱动：连跑 N 轮 → 逐轮分类 → TSV 台账 |
| `classify.py` | 单轮分类（GREEN / BUG_* / OTHER_* / HANG），v2 含三种 trace dump 布局兼容 |
| `reclass.py` | 判据修订后对既有样本整表重判 |
| `summarize.py` | 计数 + Wilson 95% + 命中现场去重明细 |

## 产出与生命周期

- 台账：`$SPARROW_DEBUG_STORE/incidence/<mode>_<prefix>.tsv`（+ `.tool.log`）—— **留**
- 样本：`$SPARROW_DEBUG_STORE/traces/<prefix>NNN.{serial,trace}` —— 可弃（见 ARSENAL §4）
- 大工件（vmcore）默认**不产**（战役不传 `--dump-vmcore`；要取证单轮另跑）

## 坑（实测）

- 单轮耗时：TCG 绿/故障轮 ~7s、卡死轮吃满 `TMO`（默认 45s）；KVM 绿轮 ~2-3s。
  所以 timeout 给 45s 是安全的，别放大——卡死轮会把战役拖成小时级。
- 绑核扰动（`taskset -c 0,1 ./run_camp.sh kvm 100 kvp`）已实测 **0/100**，
  「抢占是充分条件」不成立，解读见报告 §4。
- 去 `in_asm` 档（`D_CATS=int`）已实测 **71% → 2%**（同为 TCG、同镜像）：**默认档的高发病率
  大半是测量装置自己造的**，定量必须报 `D_CATS`，见报告 §5 / ARSENAL §9.1。
- 战役**不**重建 RavenFS 测试卷：panic 轮会往卷里留 0 字节 vmcore 文件（inode 消耗），
  量级（百轮内）不影响 mount/时序；要严格 fresh 按报告 §1 的环境说明重建。
