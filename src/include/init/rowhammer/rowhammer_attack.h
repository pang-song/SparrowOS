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
 *   输出（包括"这台机器是谁、闸门过没过"）都随那次落盘一起被带走，于是机器身份
 *   与机器上做了什么落在同一份证据里。
 *
 * 执行顺序：先验明正身，再开逻辑
 * -----------------------------
 *   ① 打印资产表里的身份事实（证据）；
 *   ② 拿硬编码的期望指纹逐字段比对（机器身份 + BIOS + DRAM 拓扑）；
 *   ③ 全过才进入业务逻辑；任何一项不符 → 整段跳过。
 *
 * 纪律
 * ----
 *   · 期望指纹只写在 .cpp 里（`expect::` 段），**不提供 force / unsafe 逃生口**，
 *     改它必须单独 commit 写明理由（换机器 / 换内存 / 换 BIOS）；
 *   · 指纹不匹配不 `init_fatal`：这不是启动必需项，机器换了就该安静地不打实验，
 *     而不是开不了机；
 *   · 缺失要能分辨：资产"不存在"与"存在但内容为空"是两回事，分别打
 *     `(absent)` 与 `""`；末尾给出 ok/absent/bad_size 与闸门 summary。
 *
 * @return true  = 身份闸门通过，后续实验逻辑已放行（本回合到此为止）
 *         false = 不是目标机器 / 资产缺失 / 字段不符 —— 已打印原因，未启动实验
 */

class mmu_partition;

/**
 * @param mmio init 世界的 P1 页表分区。
 *
 * 为什么业务入口要拿页表分区
 * -------------------------
 *   身份事实（SMBIOS 资产）只读内存就行，但 R1 起要读 MCHBAR —— 那是 MMIO，
 *   不在 init 的物理窗口里。窗口是 [0, dram_top) 的 DRAM 直映射：MCHBAR 在
 *   0xFEDC_0000，**数值上落在窗口内**（32 GB 机器的 dram_top ≈ 33 GB），
 *   经 PHYACC_VA 读会以 WB 属性打到一块 MMIO 上，拿到垃圾。唯一正确的路子是
 *   走 P1 的 vbase_alloc_map + KSPACE_RW_UC_ACCESS 单独按 UC 映射。
 *   P1 是 init_main 的栈对象，只能由调用点（init_leave_with_log）传进来，
 *   全局化会破坏「页表真源只有台账」的纪律。
 */
bool rowhammer_attack(mmu_partition& mmio);
