#pragma once
/**
 * nvme_hw_contract.h — 平台中立 NVMe 驱动的「队列 / Doorbell 契约补充层」
 *
 * 寄存器布局的权威定义已经完全归入 base.h：
 *   `NVMe::head_regs_t`（BAR0，0x0000-0x0FFF，packed，偏移由 static_assert 锁定）
 *
 * 因此本文件**不再重复** CAP / VS / INTMS / INTMC / CC / CSTS / AQA / ASQ / ACQ
 * 等寄存器偏移，也不定义“私有寄存器视图”。驱动直接持有
 * `volatile NVMe::head_regs_t*`，与 kernel.elf 的 NVMe 驱动共用同一份硬件 ABI。
 *
 * 本文件只补 base.h 没有覆盖、但一次性顺序执行环境必须钉死的最小契约：
 *   · 队列规模 = 2 条目（规范允许的最小值）
 *   · Doorbell 基址与偏移公式（doorbell 区在 BAR0 0x1000 之外）
 *   · CSTS 位语义
 *   · AQA 编码
 *   · MMIO 原语 + 顺序栅栏
 *   · 完成条目 phase/status 解释
 *
 * 队列契约（一次性顺序执行环境）：
 *   · Admin SQ / CQ 各 2 条目；IO SQ / CQ 各 2 条目（IO 只有一对，qid = 1）。
 *   · 任一时刻每个队列对最多 1 条命令在飞；提交后必须轮询到完成才可提交下一条。
 *   · CID 直接使用 SQ 槽位号（0/1），不需要位图、分配表或等待队列。
 *   · 完成判定只依赖 CQ 的 Phase Tag；不使用 MSI-X、不使用中断。
 *   · 没有并发，因此没有锁、没有内存序协商、没有超时恢复线程。
 *
 * 单条命令的数据上限也不再是常量：由 controller 在 Identify 之后
 * 按 min(MDTS 折算值, PRP List 容量) 现场计算（见 nvme_controller.h）。
 */
#include <stdint.h>
#include "arch/x86_64/core_hardwares/NVMe/base.h"

namespace nvme {

// ────────────────────────────────────────────────────────────────
// 队列规模与队列号
// ────────────────────────────────────────────────────────────────
// NVMe 的 AQA / Create Queue 的队列深度字段是 0's based，因此最小值 1
// 对应 2 个条目。这里取规范允许的最小值：后续所有下标运算都可以用
// `& 1` / `^ 1` 完成，也不需要为在飞命令维护任何表。
inline constexpr uint16_t ADMIN_QUEUE_ENTRIES = 2;
inline constexpr uint16_t IO_QUEUE_ENTRIES    = 2;

inline constexpr uint16_t ADMIN_QID = 0;
inline constexpr uint16_t IO_QID    = 1;

inline constexpr uint32_t SQ_ENTRY_BYTES = sizeof(NVMe::command::submit_command_common);
inline constexpr uint32_t CQ_ENTRY_BYTES = sizeof(NVMe::command::complete_command_common);
static_assert(SQ_ENTRY_BYTES == 64, "NVMe SQ entry 必须是 64 字节");
static_assert(CQ_ENTRY_BYTES == 16, "NVMe CQ entry 必须是 16 字节");

// Doorbell 区起点：BAR0 + 0x1000（head_regs_t 只覆盖 0x0000-0x0FFF）。
inline constexpr uint32_t DOORBELL_BASE = 0x1000;

// ────────────────────────────────────────────────────────────────
// CSTS 位（base.h 没有 CSTS 位域；CC 已由 NVMe::controler_ctrl_t 覆盖，
// 故这里不再重复 CC 掩码）
// ────────────────────────────────────────────────────────────────
namespace csts {
inline constexpr uint32_t RDY           = 1u << 0;   // Controller Ready
inline constexpr uint32_t CFS           = 1u << 1;   // Controller Fatal Status
inline constexpr uint32_t SHST_MASK     = 0x3u << 2; // Shutdown Status
inline constexpr uint32_t SHST_NORMAL   = 0x1u << 2;
inline constexpr uint32_t SHST_COMPLETE = 0x2u << 2;
} // namespace csts

// AQA：ASQS[11:0] = ASQ 深度 - 1；ACQS[27:16] = ACQ 深度 - 1。
constexpr uint32_t make_aqa(uint16_t asq_entries, uint16_t acq_entries)
{
    return ((uint32_t)(asq_entries - 1u) & 0x0FFFu) |
           (((uint32_t)(acq_entries - 1u) & 0x0FFFu) << 16);
}

// ────────────────────────────────────────────────────────────────
// Doorbell 偏移
//   SQyTDBL = BAR0 + 1000h + (2*y)   * (4 << CAP.DSTRD)
//   CQyHDBL = BAR0 + 1000h + (2*y+1) * (4 << CAP.DSTRD)
// ────────────────────────────────────────────────────────────────
constexpr uint32_t doorbell_stride_bytes(uint32_t dstrd)
{
    return 4u << dstrd;
}

constexpr uint32_t sq_tail_doorbell_offset(uint16_t qid, uint32_t stride_bytes)
{
    return DOORBELL_BASE + (2u * qid) * stride_bytes;
}

constexpr uint32_t cq_head_doorbell_offset(uint16_t qid, uint32_t stride_bytes)
{
    return DOORBELL_BASE + (2u * qid + 1u) * stride_bytes;
}

// ────────────────────────────────────────────────────────────────
// MMIO 原语
//
// 控制器寄存器：直接读写 volatile NVMe::head_regs_t 的字段。
// ECAM config：用下面的 8/16/32 位原语访问 function 的 4 KiB 窗口。
// BAR 与 ECAM 都必须由平台映射为 UC（或等价属性）。
// ────────────────────────────────────────────────────────────────
inline uint8_t mmio_read8(const volatile uint8_t* base, uint32_t offset)
{
    return *reinterpret_cast<const volatile uint8_t*>(base + offset);
}

inline uint16_t mmio_read16(const volatile uint8_t* base, uint32_t offset)
{
    return *reinterpret_cast<const volatile uint16_t*>(base + offset);
}

inline uint32_t mmio_read32(const volatile uint8_t* base, uint32_t offset)
{
    return *reinterpret_cast<const volatile uint32_t*>(base + offset);
}

inline uint64_t mmio_read64(const volatile uint8_t* base, uint32_t offset)
{
    return *reinterpret_cast<const volatile uint64_t*>(base + offset);
}

inline void mmio_write16(volatile uint8_t* base, uint32_t offset, uint16_t value)
{
    *reinterpret_cast<volatile uint16_t*>(base + offset) = value;
}

inline void mmio_write32(volatile uint8_t* base, uint32_t offset, uint32_t value)
{
    *reinterpret_cast<volatile uint32_t*>(base + offset) = value;
}

inline void mmio_write64(volatile uint8_t* base, uint32_t offset, uint64_t value)
{
    *reinterpret_cast<volatile uint64_t*>(base + offset) = value;
}

/// 全序栅栏：提交前保证 SQ 条目 / PRP List 已写入；
/// 读 CQE 前保证观察到控制器写入。
inline void mmio_fence()
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

// ────────────────────────────────────────────────────────────────
// 完成条目解释
//
// complete_command_common.fields.status 是 15-bit 状态字段
// （base.h 的 status:15），不含 Phase Tag。
// ────────────────────────────────────────────────────────────────
inline uint16_t cqe_status_field(const NVMe::command::complete_command_common& cqe)
{
    return cqe.fields.status;
}

inline bool cqe_ok(const NVMe::command::complete_command_common& cqe)
{
    return !NVMe::status::is_error(cqe.fields.status);
}

/// 状态字段的 Status Code（SC）与 Status Code Type（SCT）
inline uint8_t status_code(uint16_t status_field)
{
    return (uint8_t)(status_field & 0x00FFu);
}

inline uint8_t status_code_type(uint16_t status_field)
{
    return (uint8_t)((status_field >> 8) & 0x0007u);
}

} // namespace nvme
