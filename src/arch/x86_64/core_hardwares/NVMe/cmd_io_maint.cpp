/**
 * cmd_io_maint.cpp — FLUSH / WRITE ZEROES / DATASET MANAGEMENT 的命令构造
 *
 * 纯函数：只写字面字段，不做校验、不碰控制器。
 * 三端共用（kernel.elf / init.elf / panic.elf）。
 */
#include "abi/base_types.h"
#include "arch/x86_64/core_hardwares/NVMe/cmd_build.h"

namespace NVMe {
namespace cmd {

void dsm_range_fill(dsm_range_t* range, u64 slba, u32 length_field)
{
    range->context_attributes = 0;          // CATTR：Deallocate 用不到
    range->length_in_lbs      = length_field;
    range->starting_lba       = slba;
}

NVMe::command::submit_command_common flush(u32 nsid)
{
    NVMe::command::submit_command_common cmd{};
    cmd.fiedls.opcode = NVMe::command::io_opcode::FLUSH;
    cmd.fiedls.nsid   = nsid;
    return cmd;
}

NVMe::command::submit_command_common write_zeroes(
    u32 nsid, u64 slba, u16 nlb_0based,
    u64 prp1, u64 prp2, wz_flags flags)
{
    NVMe::command::submit_command_common cmd{};
    cmd.fiedls.opcode = NVMe::command::io_opcode::WRITE_ZEROES;
    cmd.fiedls.nsid   = nsid;
    cmd.fiedls.DPTR1  = prp1;
    cmd.fiedls.DPTR2  = prp2;

    cmd.dwords[10] = static_cast<u32>(slba & 0xFFFFFFFFull);
    cmd.dwords[11] = static_cast<u32>(slba >> 32);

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
    u32 nsid, dsm_cdw10_t cdw10, dsm_cdw11_t cdw11,
    u64 prp1, u64 prp2)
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
