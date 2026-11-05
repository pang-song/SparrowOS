/**
 * cmd_io_rw.cpp — READ / WRITE / COMPARE 的命令构造
 *
 * 纯函数：只写字面字段，不做校验、不碰控制器。
 * 三端共用（kernel.elf / init.elf / panic.elf）。
 *
 * 三个命令共用 CDW10/11（SLBA）与 CDW12（NLB + 位域）布局，
 * 差异只有 opcode 与位域语义（COMPARE 的 PRINFO.PRACT 必须为 0）。
 */
#include "arch/x86_64/core_hardwares/NVMe/cmd_build.h"

namespace NVMe {
namespace cmd {

namespace {

/// 三个命令的公共装填：opcode / NSID / PRP / SLBA / CDW12 位域。
NVMe::command::submit_command_common build_rwc(
    uint8_t opcode, uint32_t nsid, uint64_t slba, uint16_t nlb_0based,
    uint64_t prp1, uint64_t prp2, io_rw_flags flags)
{
    NVMe::command::submit_command_common cmd{};
    cmd.fiedls.opcode = opcode;
    cmd.fiedls.nsid   = nsid;
    cmd.fiedls.DPTR1  = prp1;
    cmd.fiedls.DPTR2  = prp2;

    // CDW10/11：SLBA（64-bit 拆低/高）
    cmd.dwords[10] = static_cast<uint32_t>(slba & 0xFFFFFFFFull);
    cmd.dwords[11] = static_cast<uint32_t>(slba >> 32);

    io_cdw12_t cdw12{};
    cdw12.nlb    = nlb_0based;
    cdw12.cetype = flags.cetype;
    cdw12.dtype  = flags.dtype;
    cdw12.stc    = flags.stc;
    cdw12.prinfo = flags.prinfo;
    cdw12.fua    = flags.fua;
    cdw12.lr     = flags.lr;
    cmd.dwords[12] = cdw12.raw;
    return cmd;
}

} // namespace

NVMe::command::submit_command_common read(
    uint32_t nsid, uint64_t slba, uint16_t nlb_0based,
    uint64_t prp1, uint64_t prp2, io_rw_flags flags)
{
    return build_rwc(NVMe::command::io_opcode::READ,
                     nsid, slba, nlb_0based, prp1, prp2, flags);
}

NVMe::command::submit_command_common write(
    uint32_t nsid, uint64_t slba, uint16_t nlb_0based,
    uint64_t prp1, uint64_t prp2, io_rw_flags flags)
{
    return build_rwc(NVMe::command::io_opcode::WRITE,
                     nsid, slba, nlb_0based, prp1, prp2, flags);
}

NVMe::command::submit_command_common compare(
    uint32_t nsid, uint64_t slba, uint16_t nlb_0based,
    uint64_t prp1, uint64_t prp2, io_rw_flags flags)
{
    return build_rwc(NVMe::command::io_opcode::COMPARE,
                     nsid, slba, nlb_0based, prp1, prp2, flags);
}

} // namespace cmd
} // namespace NVMe
