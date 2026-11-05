#include "arch/x86_64/core_hardwares/NVMe/NVMe_surface.h"
#include "arch/x86_64/core_hardwares/NVMe/Identify_structues.h"
#include "arch/x86_64/core_hardwares/NVMe/cmd_build.h"
#include "arch/x86_64/core_hardwares/NVMe/get_set_features.h"
#include "arch/x86_64/core_hardwares/NVMe/PRPs.h"
#include <memory/FreePagesAllocator.h>
#include <memory/phyaddr_accessor.h>
#include "log/printk.h"

static NVMe::command_result_t do_identify(NVMe_Controller* ctrl,
                                           uint32_t nsid, uint8_t cns,
                                           phyaddr_t buf_pa)
{
    return ctrl->cmd_submit_and_process(
        0, NVMe::cmd::identify(nsid, cns, 0, buf_pa));
}

NVMe::command_result_t NVMe_Controller::identify_ctrl(phyaddr_t buf_pa)
{
    return do_identify(this, 0, 0x01, buf_pa);  // CNS 01h
}

NVMe::command_result_t NVMe_Controller::identify_ns(uint32_t nsid, phyaddr_t buf_pa)
{
    return do_identify(this, nsid, 0x00, buf_pa);  // CNS 00h
}

NVMe::command_result_t NVMe_Controller::identify_ns_list(uint32_t nsid, phyaddr_t buf_pa)
{
    return do_identify(this, nsid, 0x02, buf_pa);  // CNS 02h
}

NVMe::command_result_t NVMe_Controller::identify_ns_indep(uint32_t nsid, phyaddr_t buf_pa)
{
    return do_identify(this, nsid, 0x08, buf_pa);  // CNS 08h
}

NVMe::command_result_t NVMe_Controller::identify_primary_ctrl_caps(uint16_t cntid,
                                                                     phyaddr_t buf_pa)
{
    // CNS 14h + CNTID：CDW10[7:0]=CNS，CDW10[31:16]=CNTID（Figure 308）
    return cmd_submit_and_process(0, NVMe::cmd::identify(0, 0x14, cntid, buf_pa));
}
