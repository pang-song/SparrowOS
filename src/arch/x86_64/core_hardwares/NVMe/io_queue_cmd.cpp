#include "arch/x86_64/core_hardwares/NVMe/NVMe_surface.h"
#include "arch/x86_64/core_hardwares/NVMe/Identify_structues.h"
#include "arch/x86_64/core_hardwares/NVMe/cmd_build.h"
#include "arch/x86_64/core_hardwares/NVMe/get_set_features.h"
#include "arch/x86_64/core_hardwares/NVMe/PRPs.h"
#include <memory/FreePagesAllocator.h>
#include <memory/phyaddr_accessor.h>
#include <memory/main_phyaddr_access_window.h>
#include <log/printk.h>
#include <arch/x86_64/cpuid_intel.h>   // fast_get_processor_id()（pick_submit_qid）
#include "Scheduler/kthread_abi.h"

extern uint32_t logical_processor_count;

// ============================================================
// 常量 & 辅助
// ============================================================
static constexpr uint32_t CQ_ENTRY_SIZE = 16;
static constexpr uint32_t SQ_ENTRY_SIZE = 64;

// ============================================================
// create_io_cq：完整创建 I/O Completion Queue
//
// 1. 分配 ring buffer
// 2. msix_vec_alloc 分配中断向量
// 3. 初始化 cqs[] 状态
// 4. 发送 Create I/O CQ 命令
// 5. 失败 -> 回滚释放所有资源
// ============================================================
NVMe::command_result_t NVMe_Controller::create_io_cq(uint16_t qid, uint16_t qsize,
                                                      bool ien)
{
    // ---- 1. 分配 ring buffer ----
    uint32_t cq_bytes = align_up(qsize * CQ_ENTRY_SIZE, 4096);
    phyaddr_t cq_ring_pa = 0;
    int alloc_rc = FreePagesAllocator::alloc(
        cq_bytes, BUDDY_ALLOC_DEFAULT_FLAG, page_state_t::kernel_pinned, &cq_ring_pa);
    if (alloc_rc < 0 || cq_ring_pa == 0) {
        KURD_t fail(result_code::FAIL,
                    static_cast<uint16_t>(alloc_rc < 0 ? -alloc_rc : ENOMEM),
                    module_code::MEMORY, 0, 0, level_code::ERROR,
                    err_domain::CORE_MODULE);
        return NVMe::make_not_success_kurd(fail);
    }
    void* cq_ring_va = (void*)PHYACC_VA(cq_ring_pa);
    ksetmem_8(cq_ring_va, 0, cq_bytes);

    // ---- 2. 分配 MSI-X vector（先 Mask，create 成功后 Unmask）----
    KURD_t msix_kurd;
    msix_kurd = msix_vec_alloc(qid - 1, qid);
    if (error_kurd(msix_kurd)) {
        FreePagesAllocator::free(cq_ring_pa, cq_bytes);
        return NVMe::make_not_success_kurd(msix_kurd);
    }

    // ---- 3. 预填 cqs[] 状态 ----
    cqs[qid].num_of_entries  = qsize;
    cqs[qid].is_first_time   = true;
    cqs[qid].head_idx        = 0;

    // ---- 4. 发送 Create 命令 ----
    NVMe::command_result_t r = cmd_submit_and_process(
        0, NVMe::cmd::create_io_cq(qid, qsize, ien, qid, cq_ring_pa));
    if (r.fields.result_type != NVMe::command_result_types::command_executed || NVMe::status::is_error(r.fields.status)) {
        // 失败回滚
        msix_vec_free(qid);
        FreePagesAllocator::free(cq_ring_pa, cq_bytes);
        cqs[qid] = cq_complex{};  // zero
        return r;
    }

    // ---- 5. 成功：记录 ring 信息（仅物理基址，经主窗口访问）----
    // 等待位不在这里分配：每 cid 一个 task* 单槽，随 sqs[] 数组内嵌
    // （第 4 跳），CQ 只保留环状态与自己的 cq_lock。
    cqs[qid].cq_ring = cq_ring_pa;

    return NVMe::command_result_t{};
}

// ============================================================
// create_io_sq：完整创建 I/O Submission Queue
//
// 1. 分配 ring buffer
// 2. 构造 sq_bitmap
// 3. 发送 Create I/O SQ 命令
// 4. 失败 -> 回滚释放所有资源
// ============================================================
NVMe::command_result_t NVMe_Controller::create_io_sq(uint16_t qid, uint16_t qsize,
                                                      uint16_t cqid, uint8_t qprio)
{
    // ---- 1. 分配 ring buffer ----
    uint32_t sq_bytes = align_up(qsize * SQ_ENTRY_SIZE, 4096);
    phyaddr_t sq_ring_pa = 0;
    int alloc_rc = FreePagesAllocator::alloc(
        sq_bytes, BUDDY_ALLOC_DEFAULT_FLAG, page_state_t::kernel_pinned, &sq_ring_pa);
    if (alloc_rc < 0 || sq_ring_pa == 0) {
        KURD_t fail(result_code::FAIL,
                    static_cast<uint16_t>(alloc_rc < 0 ? -alloc_rc : ENOMEM),
                    module_code::MEMORY, 0, 0, level_code::ERROR,
                    err_domain::CORE_MODULE);
        return NVMe::make_not_success_kurd(fail);
    }
    void* sq_ring_va = (void*)PHYACC_VA(sq_ring_pa);
    ksetmem_8(sq_ring_va, 0, sq_bytes);

    // ---- 2. 预填 sqs[] 状态（内嵌数据，无需额外分配）----
    sqs[qid].flying_slots.enable(sqs[qid].flying_slots_raw_map, qsize);
    sqs[qid].sqid           = qid;
    sqs[qid].num_of_entries = qsize;
    sqs[qid].belonged_cqid  = cqid;
    sqs[qid].tail_idx       = 0;

    // ---- 4. 发送 Create 命令 ----
    NVMe::command_result_t r = cmd_submit_and_process(
        0, NVMe::cmd::create_io_sq(qid, qsize, cqid, qprio, sq_ring_pa));
    if (r.fields.result_type != NVMe::command_result_types::command_executed || NVMe::status::is_error(r.fields.status)) {
        // 失败回滚（内嵌数据无需释放，只回滚外部资源）
        FreePagesAllocator::free(sq_ring_pa, sq_bytes);
        sqs[qid] = sq_complex_t{};  // zero
        return r;
    }

    // ---- 5. 成功：记录 ring 信息（仅物理基址，经主窗口访问）----
    sqs[qid].sq_ring = sq_ring_pa;

    return NVMe::command_result_t{};
}

// ============================================================
// delete_io_sq：完整释放 I/O Submission Queue
//
// 1. 逐 bit 轮询等待释放（每 bit 500ms）
// 2. 发送 Delete I/O SQ 命令
// 3. 释放 ring / bitmap
// ============================================================
NVMe::command_result_t NVMe_Controller::delete_io_sq(uint16_t qid)
{
    constexpr uint32_t DRAIN_PER_BIT_MS = 500;

    if (sqs[qid].sq_ring == 0)
        return NVMe::command_result_t{};

    // ---- 1. 逐 bit 等待排空 ----
    for (uint32_t i = 0; i < (uint32_t)sqs[qid].num_of_entries; i++) {
        if (!sqs[qid].flying_slots[i]) continue;

        uint32_t waited = 0;
        while (waited < DRAIN_PER_BIT_MS) {
            if (!sqs[qid].flying_slots[i]) break;
            kthread_sleep_hres(1 * 1000);
            waited++;
        }

        if (sqs[qid].flying_slots[i]) {
            pr_err("[NVMe] SQ %u slot %u drain timeout\n",
                   (uint32_t)qid, (uint32_t)i);
            return NVMe::command_result_t{ .fields = { .result_type = NVMe::command_result_types::timeout } };
        }
    }

    // ---- 2. 发送 Delete 命令 ----
    NVMe::command_result_t r =
        cmd_submit_and_process(0, NVMe::cmd::delete_io_sq(qid));

    // ---- 3. 释放资源（内嵌数据无需释放，只释放外部 ring）----
    if (sqs[qid].sq_ring != 0) {
        FreePagesAllocator::free(sqs[qid].sq_ring,
                                 align_up((uint32_t)sqs[qid].num_of_entries * SQ_ENTRY_SIZE, 4096));
        sqs[qid].sq_ring = 0;
    }
    sqs[qid] = sq_complex_t{};

    return r;
}

// ============================================================
// delete_io_cq：完整释放 I/O Completion Queue
//
// 1. 发送 Delete I/O CQ 命令
// 2. 释放 ring buffer
// 3. 释放 MSI-X 向量
// ============================================================
NVMe::command_result_t NVMe_Controller::delete_io_cq(uint16_t qid)
{
    if (cqs[qid].cq_ring == 0)
        return NVMe::command_result_t{};

    // ---- 1. 发送 Delete 命令 ----
    NVMe::command_result_t r =
        cmd_submit_and_process(0, NVMe::cmd::delete_io_cq(qid));

    // ---- 2. 释放 ring ----
    if (cqs[qid].cq_ring != 0) {
        FreePagesAllocator::free(cqs[qid].cq_ring,
                                 align_up((uint32_t)cqs[qid].num_of_entries * CQ_ENTRY_SIZE, 4096));
        cqs[qid].cq_ring = 0;
    }

    // ---- 3. 释放 MSI-X 向量 ----
    msix_vec_free(qid);

    // ---- 4. 清空 CQ 状态（等待位不在这里：每 cid 单槽，随 sqs[] 生命周期）----
    cqs[qid] = cq_complex{};  // zero

    return r;
}

// ============================================================
// io_queue_init：批量 I/O 队列初始化
// ============================================================
NVMe::command_result_t NVMe_Controller::io_queue_init(uint16_t iosq_count,
                                                       uint16_t iocq_count)
{
    pr_info("[NVMe] queue negotiation: req iosq=%u iocq=%u\n",
            (uint32_t)iosq_count, (uint32_t)iocq_count);

    // ---- 1. Set Features Number of Queues ----
    NVMe::command_result_t r = set_features_num_queues(iosq_count, iocq_count);
    if (r.fields.result_type != NVMe::command_result_types::command_executed || NVMe::status::is_error(r.fields.status)) {
        pr_err("[NVMe] set_features_num_queues FAILED\n");
        return r;
    }

    // Set Features – Number of Queues 的完成 DW0 回报**实际授予数**（0's based）：
    //   bits 15:0  = NSQR（已分配的 I/O SQ 数 - 1）
    //   bits 31:16 = NCQR（已分配的 I/O CQ 数 - 1）
    // 控制器可以少于请求（客户端盘常见，如 16 个 I/O 队列 vs 22 个逻辑核）。
    // 必须按授予数创建：否则 sq_count 会虚高，提交路径把命令投到从未创建的
    // 队列（sq_ring == 0）——实体机上就是写空指针 / 等待永不完成的谓词。
    const uint32_t grant_dw   = (uint32_t)r.fields.cmd_spcify;
    uint32_t       granted_sq = (grant_dw & 0xFFFFu) + 1u;
    uint32_t       granted_cq = (grant_dw >> 16) + 1u;
    if (granted_sq > iosq_count) granted_sq = iosq_count;
    if (granted_cq > iocq_count) granted_cq = iocq_count;
    if (granted_sq == 0) granted_sq = 1;
    if (granted_cq == 0) granted_cq = 1;
    pr_info("[NVMe] queue grant: sq=%u cq=%u (requested sq=%u cq=%u)\n",
            granted_sq, granted_cq, (uint32_t)iosq_count, (uint32_t)iocq_count);

    // ---- 2. 创建 I/O CQ (qid 1..granted_cq) ----
    for (uint16_t qid = 1; qid <= (uint16_t)granted_cq; qid++) {
        r = create_io_cq(qid, IO_CQ_ENTRY_COUNT, true);
        if (r.fields.result_type != NVMe::command_result_types::command_executed || NVMe::status::is_error(r.fields.status)) {
            pr_err("[NVMe] create_io_cq qid=%u failed\n", (uint32_t)qid);
            continue;
        }
        pr_info("[NVMe] CQ %u created\n", (uint32_t)qid);
    }

    // ---- 3. 创建 I/O SQ (sqid 1..granted_sq), round-robin -> CQ ----
    for (uint16_t sqid = 1; sqid <= (uint16_t)granted_sq; sqid++) {
        uint16_t cqid = (uint16_t)(((sqid - 1) % granted_cq) + 1);

        r = create_io_sq(sqid, IO_SQ_ENTRY_COUNT, cqid,
                          NVMe::cmd::sq_prio::HIGH);
        if (r.fields.result_type != NVMe::command_result_types::command_executed || NVMe::status::is_error(r.fields.status)) {
            pr_err("[NVMe] create_io_sq sqid=%u failed\n", (uint32_t)sqid);
            continue;
        }
        pr_info("[NVMe] SQ %u (->CQ %u) created\n", (uint32_t)sqid, (uint32_t)cqid);
    }

    // 数组下标上界跟着「实际授予」收缩：pick_submit_qid() / 旧路径都靠
    // sq_count 判断队列是否存在。创建失败留下的洞由 pick_submit_qid 的
    // sq_ring 检查兜住。
    this->sq_count = (uint16_t)(granted_sq + 1);
    this->cq_count = (uint16_t)(granted_cq + 1);

    pr_info("[NVMe] io_queue_init done\n");
    return NVMe::command_result_t{};
}

// ============================================================
// pick_submit_qid：选一个「确实存在」的 I/O 提交队列
// ============================================================
uint16_t NVMe_Controller::pick_submit_qid() const
{
    // 没有 I/O 队列（只有 Admin）：返回 1，让 try_cmd_submit 的 sq_ring==0
    // 检查把它当成「不可用」拒绝，绝不落到 qid 0 的 Admin 队列上。
    if (sq_count <= 1) return 1;

    uint32_t qid = fast_get_processor_id() + 1;
    if (qid >= sq_count) qid = (uint32_t)sq_count - 1;

    // 向下回退到第一个已建好的队列（协商裁剪或创建失败会留洞）。
    while (qid > 1 &&
           (sqs[qid].sq_ring == 0 || sqs[qid].num_of_entries == 0))
        --qid;
    return (uint16_t)qid;
}

// ============================================================
// io_queue_free：批量 I/O 队列释放
// ============================================================
NVMe::command_result_t NVMe_Controller::io_queue_free()
{
    // ---- 1. 删除所有 I/O SQ ----
    for (uint16_t qid = 1; qid < sq_count; qid++) {
        if (sqs[qid].sq_ring == 0) continue;
        NVMe::command_result_t r = delete_io_sq(qid);
        if (r.fields.result_type != NVMe::command_result_types::command_executed || NVMe::status::is_error(r.fields.status)) {
            pr_err("[NVMe] delete_io_sq qid=%u failed\n", (uint32_t)qid);
        }
    }

    // ---- 2. 删除所有 I/O CQ ----
    for (uint16_t qid = 1; qid < cq_count; qid++) {
        if (cqs[qid].cq_ring == 0) continue;
        NVMe::command_result_t r = delete_io_cq(qid);
        if (r.fields.result_type != NVMe::command_result_types::command_executed || NVMe::status::is_error(r.fields.status)) {
            pr_err("[NVMe] delete_io_cq qid=%u failed\n", (uint32_t)qid);
        }
    }

    return NVMe::command_result_t{};
}
