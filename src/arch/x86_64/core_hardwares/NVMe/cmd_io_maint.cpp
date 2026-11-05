/**
 * cmd_io_maint.cpp — FLUSH / WRITE ZEROES / DATASET MANAGEMENT 的命令构造
 *
 * 纯函数：只写字面字段，不做校验、不碰控制器。
 * 三端共用（kernel.elf / init.elf / panic.elf）。
 */
#include "arch/x86_64/core_hardwares/NVMe/cmd_build.h"

namespace NVMe {
namespace cmd {

void dsm_range_fill(dsm_range_t* range, uint64_t slba, uint32_t length_field)
{
    range->context_attributes = 0;          // CATTR：Deallocate 用不到
    range->length_in_lbs      = length_field;
    range->starting_lba       = slba;
}

NVMe::command::submit_command_common flush(uint32_t nsid)
{
    NVMe::command::submit_command_common cmd{};
    cmd.fiedls.opcode = NVMe::command::io_opcode::FLUSH;
    cmd.fiedls.nsid   = nsid;
    return cmd;
}

NVMe::command::submit_command_common write_zeroes(
    uint32_t nsid, uint64_t slba, uint16_t nlb_0based,
    uint64_t prp1, uint64_t prp2, wz_flags flags)
{
    NVMe::command::submit_command_common cmd{};
    cmd.fiedls.opcode = NVMe::command::io_opcode::WRITE_ZEROES;
    cmd.fiedls.nsid   = nsid;
    cmd.fiedls.DPTR1  = prp1;
    cmd.fiedls.DPTR2  = prp2;

    cmd.dwords[10] = static_cast<uint32_t>(slba & 0xFFFFFFFFull);
    cmd.dwords[11] = static_cast<uint32_t>(slba >> 32);

    wz_cdw12_t cdw12{};
    cdw12.nlb    = nlb_0based;
    cdw12.cetype = flags.cetype;
    cdw12.dtype  = flags.dtype;
    cdw12.nsz    = flags.nsz;
    cdw12.stc    = flags.stc;
    cdw12.deac   = flags.deac;
    cdw12.prinfo = flags.prinfo;
    cdw12.fua    = flags.fua;
    cdw12.lr     = flags.lr;
    cmd.dwords[12] = cdw12.raw;
    return cmd;
}

NVMe::command::submit_command_common dataset_management(
    uint32_t nsid, dsm_cdw10_t cdw10, dsm_cdw11_t cdw11,
    uint64_t prp1, uint64_t prp2)
{
    NVMe::command::submit_command_common cmd{};
    cmd.fiedls.opcode = NVMe::command::io_opcode::DATASET_MANAGEMENT;
    cmd.fiedls.nsid   = nsid;
    cmd.fiedls.DPTR1  = prp1;
    cmd.fiedls.DPTR2  = prp2;
    cmd.dwords[10]    = cdw10.raw;
    cmd.dwords[11]    = cdw11.raw;
    return cmd;
}

} // namespace cmd
} // namespace NVMe
