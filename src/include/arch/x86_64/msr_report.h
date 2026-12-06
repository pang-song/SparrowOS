#pragma once
/**
 * msr_report —— 把一个逻辑核看到的「电源 / C-state / P-state 相关 MSR」快照
 * 打进全局日志环（init_printk → 环 + 串口），供 boots 之后从 kernel 日志卷打捞。
 *
 * 为什么需要它（2026-12-07）：
 *   MSR 的作用域是 per-logical-processor（SDM Vol.4 每行都有 Scope 列；
 *   IA32_ENERGY_PERF_BIAS 的正文甚至明写"每个逻辑处理器可以编不同值"）。
 *   kshell 的 `rdmsr` 只在 kshell 所在核执行 —— 想看"8 个核各自看到什么"，
 *   就必须让每个核自己读一遍。AP bring-up 正好是"每个核都在跑自己的代码"的
 *   唯一窗口，于是把这份报告挂在那里，BSP 顺手也打一份做对照。
 *
 * 用法（两个调用点，都由 boot.cfg 旋钮控制，默认关）：
 *   · AP  ：ap_bootstrap_init() 里，GS 基址装好之后（能取 processor_id）；
 *   · BSP ：kinit 里，ap_init_one_by_one() 之前。
 *
 * 输出形态（**一条 MSR 一行**，刻意如此）：
 *   [msr] ---- cpu=2 apic=0x0c role=ap ----
 *   [msr] cpu=2 0e2=0x0000000000024002
 *   ...
 * 逐行打的原因：读一个未实现的 MSR 会 #GP→panic，而内核没有 exception table。
 * 崩溃时"最后一条打出来的行"就是证据 —— 下一条就是肇事者。整块合成一行反而
 * 什么都留不下。
 *
 * 门禁（2026-12-07 实机校准过）：
 *   · 0x1B0 需 CPUID.06H:ECX[3]；
 *   · 0x770 需 CPUID.06H:EAX[7]；
 *   · 0x774 **还要**该核 HWP 已使能（IA32_PM_ENABLE[0]=1）—— 只查 CPUID 不够：
 *     本机 CPUID 说有 HWP、PM_ENABLE=0，读 774H 会 #GP。Linux 同构判据：
 *     intel_pstate_hwp_is_enabled() = rdmsr(MSR_PM_ENABLE) & 1。
 * 门禁不满足就打印 gate=off（带原因），绝不试探。
 */
void msr_report_emit(const char* role);   // role: "bsp" / "ap"
