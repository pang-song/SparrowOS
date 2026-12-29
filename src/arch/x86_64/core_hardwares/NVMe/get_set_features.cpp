#include "abi/base_types.h"
#include "arch/x86_64/core_hardwares/NVMe/NVMe_surface.h"
#include "arch/x86_64/core_hardwares/NVMe/Identify_structues.h"
#include "arch/x86_64/core_hardwares/NVMe/cmd_build.h"
#include "arch/x86_64/core_hardwares/NVMe/get_set_features.h"
#include "arch/x86_64/core_hardwares/NVMe/PRPs.h"
#include <memory/FreePagesAllocator.h>
#include <memory/phyaddr_accessor.h>
#include "log/printk.h"

// 注：原 get_features_cmd / set_features_cmd 是「只做 builder + submit 一行」
// 的纯转发壳，已删除；下面的便捷包装直接落到 NVMe::cmd。

// ============================================================
// 便捷包装器：Number of Queues
// ============================================================
NVMe::command_result_t NVMe_Controller::get_features_num_queues()
{
    return cmd_submit_and_process(0, NVMe::cmd::get_features(
        NVMe::features::FID_NUMBER_OF_QUEUES, NVMe::features::GET_SEL_CURRENT));
}

NVMe::command_result_t NVMe_Controller::set_features_num_queues(u16 nsqr, u16 ncqr)
{
    NVMe::features_detail::nq_cdw11_t cdw11;
    cdw11.nsqr = nsqr;
    cdw11.ncqr = ncqr;

    return cmd_submit_and_process(0, NVMe::cmd::set_features(
        NVMe::features::FID_NUMBER_OF_QUEUES, cdw11.raw));
}

// ============================================================
// 便捷包装器：Interrupt Coalescing
// ============================================================
NVMe::command_result_t NVMe_Controller::get_features_int_coalescing()
{
    return cmd_submit_and_process(0, NVMe::cmd::get_features(
        NVMe::features::FID_INTERRUPT_COALESCING, NVMe::features::GET_SEL_CURRENT));
}

NVMe::command_result_t NVMe_Controller::set_features_int_coalescing(u8 thr, u8 time)
{
    NVMe::features_detail::int_coal_cdw11_t cdw11;
    cdw11.thr  = thr;
    cdw11.time = time;

    return cmd_submit_and_process(0, NVMe::cmd::set_features(
        NVMe::features::FID_INTERRUPT_COALESCING, cdw11.raw));
}

// ============================================================
// 便捷包装器：Interrupt Vector Config
// ============================================================
NVMe::command_result_t NVMe_Controller::get_features_int_vector_config()
{
    return cmd_submit_and_process(0, NVMe::cmd::get_features(
        NVMe::features::FID_INTERRUPT_VECTOR_CONFIG, NVMe::features::GET_SEL_CURRENT));
}

NVMe::command_result_t NVMe_Controller::set_features_int_vector_config(u16 iv)
{
    NVMe::features_detail::iv_config_cdw11_t cdw11;
    cdw11.iv = iv;
    cdw11.cd = 0;

    return cmd_submit_and_process(0, NVMe::cmd::set_features(
        NVMe::features::FID_INTERRUPT_VECTOR_CONFIG, cdw11.raw));
}

// ============================================================
// 便捷包装器：Async Event Config
// ============================================================
NVMe::command_result_t NVMe_Controller::get_features_async_event_config()
{
    return cmd_submit_and_process(0, NVMe::cmd::get_features(
        NVMe::features::FID_ASYNC_EVENT_CONFIG, NVMe::features::GET_SEL_CURRENT));
}

NVMe::command_result_t NVMe_Controller::set_features_async_event_config(
    u8 sm, u8 err, u8 ns, u8 fw, u8 tel)
{
    NVMe::features_detail::aer_cfg_cdw11_t cdw11;
    cdw11.sm  = sm;
    cdw11.err = err;
    cdw11.ns  = ns;
    cdw11.fw  = fw;
    cdw11.tel = tel;

    return cmd_submit_and_process(0, NVMe::cmd::set_features(
        NVMe::features::FID_ASYNC_EVENT_CONFIG, cdw11.raw));
}

// ============================================================
// 便捷包装器：Host Controller Thermal Management
// ============================================================
NVMe::command_result_t NVMe_Controller::get_features_hctm()
{
    return cmd_submit_and_process(0, NVMe::cmd::get_features(
        NVMe::features::FID_HOST_CTRL_THERMAL_MGMT, NVMe::features::GET_SEL_CURRENT));
}

NVMe::command_result_t NVMe_Controller::set_features_hctm(u16 tmt2, u16 tmt1)
{
    NVMe::features_detail::hctm_cdw11_t cdw11;
    cdw11.tmt2 = tmt2;
    cdw11.tmt1 = tmt1;

    return cmd_submit_and_process(0, NVMe::cmd::set_features(
        NVMe::features::FID_HOST_CTRL_THERMAL_MGMT, cdw11.raw));
}
