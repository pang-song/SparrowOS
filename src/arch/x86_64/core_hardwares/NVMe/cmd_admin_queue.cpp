/**
 * cmd_admin_queue.cpp — I/O 队列管理与 AER 的命令构造
 *
 * 纯函数：只写字面字段，不做校验、不碰控制器。
 * 三端共用（kernel.elf / init.elf / panic.elf）。
 */
#include "abi/base_types.h"
#include "arch/x86_64/core_hardwares/NVMe/cmd_build.h"

namespace NVMe {
namespace cmd {

NVMe::command::submit_command_common create_io_cq(
    u16 qid, u16 entries, bool interrupts_enabled, u16 iv,
    u64 prp1)
{
    NVMe::command::submit_command_common cmd{};
    cmd.fiedls.opcode = NVMe::command::admin_opcode::CREATE_IO_COMPLETION_QUEUE;
    cmd.fiedls.nsid   = 0;   // reserved
    cmd.fiedls.DPTR1  = prp1;

    // CDW10：QID[15:0]，QSIZE[31:16]（0's based）
    cmd.dwords[10] = static_cast<u32>(qid) |
                     (static_cast<u32>(entries - 1u) << 16);

    // CDW11：PC=1（内存物理连续），IEN，IV
    create_cq_cdw11_t cdw11{};
    cdw11.pc  = 1;
    cdw11.ien = interrupts_enabled ? 1u : 0u;
    cdw11.iv  = iv;
    cmd.dwords[11] = cdw11.raw;
    return cmd;
}

NVMe::command::submit_command_common create_io_sq(
    u16 qid, u16 entries, u16 cqid, u8 qprio,
    u64 prp1)
{
    NVMe::command::submit_command_common cmd{};
    cmd.fiedls.opcode = NVMe::command::admin_opcode::CREATE_IO_SUBMISSION_QUEUE;
    cmd.fiedls.nsid   = 0;   // reserved
    cmd.fiedls.DPTR1  = prp1;

    cmd.dwords[10] = static_cast<u32>(qid) |
                     (static_cast<u32>(entries - 1u) << 16);

    // CDW11：PC=1，QPRIO，CQID
    create_sq_cdw11_t cdw11{};
    cdw11.pc    = 1;
    cdw11.qprio = qprio;
    cdw11.cqid  = cqid;
    cmd.dwords[11] = cdw11.raw;
    return cmd;
}

NVMe::command::submit_command_common delete_io_sq(u16 qid)
{
    NVMe::command::submit_command_common cmd{};
    cmd.fiedls.opcode = NVMe::command::admin_opcode::DELETE_IO_SUBMISSION_QUEUE;
    cmd.fiedls.nsid   = 0;   // reserved
    cmd.dwords[10]    = static_cast<u32>(qid);
    return cmd;
}

NVMe::command::submit_command_common delete_io_cq(u16 qid)
{
    NVMe::command::submit_command_common cmd{};
    cmd.fiedls.opcode = NVMe::command::admin_opcode::DELETE_IO_COMPLETION_QUEUE;
    cmd.fiedls.nsid   = 0;   // reserved
    cmd.dwords[10]    = static_cast<u32>(qid);
    return cmd;
}

NVMe::command::submit_command_common async_event_request()
{
    NVMe::command::submit_command_common cmd{};
    cmd.fiedls.opcode = NVMe::command::admin_opcode::ASYNCHRONOUS_EVENT_REQUEST;
    cmd.fiedls.nsid   = 0;   // reserved
    return cmd;
}

} // namespace cmd
} // namespace NVMe
