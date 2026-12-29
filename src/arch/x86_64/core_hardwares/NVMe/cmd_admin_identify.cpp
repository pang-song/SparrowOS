/**
 * cmd_admin_identify.cpp — Identify (06h) 的命令构造
 *
 * 纯函数：只写字面字段，不做校验、不碰控制器。
 * 三端共用（kernel.elf / init.elf / panic.elf）。
 */
#include "abi/base_types.h"
#include "arch/x86_64/core_hardwares/NVMe/cmd_build.h"

namespace NVMe {
namespace cmd {

NVMe::command::submit_command_common identify(
    u32 nsid, u8 cns, u16 cntid,
    u64 prp1, u64 prp2)
{
    NVMe::command::submit_command_common cmd{};
    cmd.fiedls.opcode = NVMe::command::admin_opcode::IDENTIFY;
    cmd.fiedls.nsid   = nsid;
    cmd.fiedls.DPTR1  = prp1;
    cmd.fiedls.DPTR2  = prp2;

    // Figure 308：CNS[7:0]，CNTID[31:16]（CNTID 仅 CNS=14h 有意义，
    // 其余 CNS 调用方传 0，与既往实现一致）。
    cmd.dwords[10] = static_cast<u32>(cns) |
                     (static_cast<u32>(cntid) << 16);
    return cmd;
}

} // namespace cmd
} // namespace NVMe
