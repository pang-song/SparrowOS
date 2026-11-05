/**
 * cmd_admin_identify.cpp — Identify (06h) 的命令构造
 *
 * 纯函数：只写字面字段，不做校验、不碰控制器。
 * 三端共用（kernel.elf / init.elf / panic.elf）。
 */
#include "arch/x86_64/core_hardwares/NVMe/cmd_build.h"

namespace NVMe {
namespace cmd {

NVMe::command::submit_command_common identify(
    uint32_t nsid, uint8_t cns, uint16_t cntid,
    uint64_t prp1, uint64_t prp2)
{
    NVMe::command::submit_command_common cmd{};
    cmd.fiedls.opcode = NVMe::command::admin_opcode::IDENTIFY;
    cmd.fiedls.nsid   = nsid;
    cmd.fiedls.DPTR1  = prp1;
    cmd.fiedls.DPTR2  = prp2;

    // Figure 308：CNS[7:0]，CNTID[31:16]（CNTID 仅 CNS=14h 有意义，
    // 其余 CNS 调用方传 0，与既往实现一致）。
    cmd.dwords[10] = static_cast<uint32_t>(cns) |
                     (static_cast<uint32_t>(cntid) << 16);
    return cmd;
}

} // namespace cmd
} // namespace NVMe
