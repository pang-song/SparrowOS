#pragma once
/**
 * rowhammer_identity.h — Row Hammer 实体机研究（init 侧）· 第一步：验明正身
 *
 * 目录定位
 * --------
 *   `src/init/rowhammer/` 是行锤研究的独立业务目录（设计方 2026-10-31 定：
 *   研究代码不散进 util/ 与 phase_*）。后续阶段按 R 序列在这里加同级入口：
 *     R1 MCHBAR / ACT 计数骨架、R3 bank 指纹、R5 无害 hammer、R6 ECC oracle；
 *   规划与已确认事实见 Docs/Debug/rowhammer_plan_draft.md。
 *
 * 本函数（第一回合只做一件事）
 * ---------------------------
 *   把 init 在 Phase 1a 从 SMBIOS 打捞、**已经躺在资产表里**的身份事实打印出来。
 *   不读寄存器、不碰 EFI 配置表、不改任何资产 —— 纯粹是资产系统的一个消费者，
 *   顺带验证"生产方登记 → 消费方按名字取用"这条链路在真机上是否成立。
 *
 * 调用点
 * ------
 *   `init_leave_with_log()` 里、`init_leave_with_log_sink()` **之前**（设计方原话）。
 *   sink 把整条 ring_log 落进 RavenFS，因此本函数的输出会随那次落盘一起被带走
 *   —— 这是"机器是谁"与"机器上做了什么"在同一份证据里对上的前提。
 *
 * 纪律
 * ----
 *   · 只打印、不判定：本回合不设"期望指纹"、不做匹配、不因缺字段中止启动。
 *     指纹比对属于后续闸门（L3：D0:F0 DID + SMBIOS），那时才需要设计方拍板
 *     期望值写在哪里。
 *   · 缺失要能分辨：资产"不存在"与"存在但内容为空"是两回事，分别打
 *     `(absent)` 与 `""`；末尾汇总 ok/absent/bad_size 三个计数。
 */
void rowhammer_identity_report();
