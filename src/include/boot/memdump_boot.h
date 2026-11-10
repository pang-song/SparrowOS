#pragma once
/**
 * memdump_boot.h — TCG 启动期整卷转储钩子（ymir.mode = TEST_MEMDUMP）
 *
 * 为什么不在 kshell 里点：这个实验要在 VMM 下反复看"NVMe 完成路径会不会
 * 丢中断"，而 magic_port 前端是单线程假设、SCREEN 前端还要键盘注入。
 * 启动期跑一次能把变量压到最少：NVMe init 完成 → 挂载 boot.cfg 里
 * `panic.dump.target_volume_uuid` 指定的卷 → spawn 与 kshell 完全相同的
 * dump 线程 → 串口打进度/结论。
 *
 * 边界：
 *   · 目标卷来自 panic.dump.target_volume_uuid（boot.cfg），与日志卷
 *     kshell_log.target_uuid 必须不同；相同则拒绝。
 *   · 只在 ymir.mode = TEST_MEMDUMP 时调用；正常启动零影响。
 *   · 跑完打印 ##MEMDUMP_TEST_DONE##，随后 ymir 线程睡死（不 spawn shell）。
 */
void memdump_boot_test();
