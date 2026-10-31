#pragma once
/**
 * rowhammer_attack.h — Row Hammer 实体机攻击（init 侧）的**业务入口**
 *
 * 这个位置就是业务函数
 * -------------------
 *   设计方 2026-10-31 定：`init_leave_with_log()` 里、`init_leave_with_log_sink()`
 *   之前那一处调用，从此是行锤攻击研究的主入口，不再是"顺手打印一下"。
 *   任何阶段的实验逻辑（R1 MCHBAR / ACT 计数、R3 bank 指纹、R5 无害 hammer、
 *   R6 ECC oracle）都从本函数往里长，不再新增兄弟调用点 —— 这样"每次启动跑了
 *   什么"永远只有一处可以回答。规划见 Docs/Debug/rowhammer_plan_draft.md。
 *
 * 目录定位
 * --------
 *   `src/init/rowhammer/` 是行锤研究的独立业务目录（设计方定的新目录）：
 *   研究代码不散进 util/ 与 phase_*。
 *
 * 为什么放在 sink 之前
 * -------------------
 *   sink 把整条 ring_log 落进 RavenFS 的 `init_log_<salt>.txt`。业务逻辑的每一条
 *   输出（包括"这台机器是谁"）都随那次落盘一起被带走，于是机器身份与机器上做了
 *   什么落在同一份证据里。
 *
 * 当前形态
 * --------
 *   只读资产表、只打印 init 在 Phase 1a 从 SMBIOS 打捞的身份事实。不读寄存器、
 *   不碰 EFI 配置表、不改任何资产 —— 纯粹是资产系统的一个消费者，顺带验证
 *   "生产方登记 → 消费方按名字取用"这条链路在真机上是否成立。
 *
 * 纪律
 * ----
 *   · 缺失要能分辨：资产"不存在"与"存在但内容为空"是两回事，分别打
 *     `(absent)` 与 `""`；末尾汇总 ok/absent/bad_size 三个计数。
 */
void rowhammer_attack();
