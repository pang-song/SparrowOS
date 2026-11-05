/**
 * cmd_admin_features.cpp — Get / Set Features (0Ah / 09h) 的命令构造
 *
 * 纯函数：只写字面字段，不做校验、不碰控制器。
 * 三端共用（kernel.elf / init.elf / panic.elf）。
 */
#include "arch/x86_64/core_hardwares/NVMe/cmd_build.h"

namespace NVMe {
namespace cmd {

NVMe::command::submit_command_common get_features(
    uint8_t fid, uint8_t sel, uint64_t prp1, uint64_t prp2)
{
    NVMe::command::submit_command_common cmd{};
    cmd.fiedls.opcode = NVMe::command::admin_opcode::GET_FEATURES;
    cmd.fiedls.nsid   = 0;   // Get Features 的 NSID 为 reserved（Figure 312）
    cmd.fiedls.DPTR1  = prp1;
    cmd.fiedls.DPTR2  = prp2;

    // CDW10：FID[7:0]，SEL[10:8]
    cmd.dwords[10] = static_cast<uint32_t>(fid) |
                     (static_cast<uint32_t>(sel) << 8);
    return cmd;
}

NVMe::command::submit_command_common set_features(
    uint8_t fid, uint32_t cdw11, uint64_t prp1, uint64_t prp2, bool save)
{
    NVMe::command::submit_command_common cmd{};
    cmd.fiedls.opcode = NVMe::command::admin_opcode::SET_FEATURES;
    cmd.fiedls.nsid   = 0;   // Set Features 的 NSID 为 reserved（Figure 310）
    cmd.fiedls.DPTR1  = prp1;
    cmd.fiedls.DPTR2  = prp2;

    // CDW10：FID[7:0]，SV[31]
    cmd.dwords[10] = static_cast<uint32_t>(fid) |
                     (save ? (1u << 31) : 0u);
    cmd.dwords[11] = cdw11;
    return cmd;
}

NVMe::command::submit_command_common set_features_extended(
    uint8_t fid,
    uint32_t cdw11, uint32_t cdw12, uint32_t cdw13, uint32_t cdw14, uint32_t cdw15,
    uint64_t prp1, uint64_t prp2, bool save)
{
    NVMe::command::submit_command_common cmd{};
    cmd.fiedls.opcode = NVMe::command::admin_opcode::SET_FEATURES;
    cmd.fiedls.nsid   = 0;
    cmd.fiedls.DPTR1  = prp1;
    cmd.fiedls.DPTR2  = prp2;

    cmd.dwords[10] = static_cast<uint32_t>(fid) |
                     (save ? (1u << 31) : 0u);
    cmd.dwords[11] = cdw11;
    cmd.dwords[12] = cdw12;
    cmd.dwords[13] = cdw13;
    cmd.dwords[14] = cdw14;
    cmd.dwords[15] = cdw15;
    return cmd;
}

} // namespace cmd
} // namespace NVMe
