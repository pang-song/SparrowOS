/**
 * nvme_gendisk_reap.cpp — 原语 2/3：try_reap（非阻塞结案）与 wait_one（阻塞等一片结案）
 *
 * 完成判据（NVMe_interrupts.cpp 第 3 跳后的两段式）：
 *   中断在 sq_lock 内先写 complete_commands_bank[slot]，再翻 block_tokens[slot]=0
 *   （x86 TSO：store-store 有序）。因此「block_tokens[slot] != entry_block_token」
 *   就意味着完整 CQE 已可见，提交线程可以无锁读 bank —— 槽位在 release_cmd
 *   之前不会被控制器复用，唯一写者是中断且已写完。
 *
 * 记账职责（block_device.hpp 契约）：
 *   · 本函数只写 p.st / p.detail，并用 release_cmd 回收驱动槽位；
 *   · **不写 p.inflight**（块层的账），**不改 p.cid**（块层靠它区分
 *     「从未投出」与「已投出且已结案」）；
 *   · PRP 的销毁是本函数的责任：结案后设备不会再读 PRP List。
 *
 * 伪唤醒（第 4 跳前）：旧实现一条 SQ 一个等待队列，醒来只代表「这条 SQ 上
 * 至少有一片结案」。现在等待位是每 cid 单槽，完成哪条只醒等那条的人；
 * 重判循环仍保留为防御，调用方（gendisk::pump）照旧全量 try_reap 后重判。
 */
#include "nvme_gendisk.h"
#include <util/OS_utils.h>            // memmove
#include <Scheduler/kthread_abi.h>    // block_if_equal_slot
#include <Scheduler/task.h>           // task::event_type_t
#include <log/printk.h>

namespace {

/// cid → (qid, slot)。返回 false 表示句柄不合法（不属于任何本控制器的 SQ）。
bool split_cid(uint32_t cid, uint16_t& qid, uint16_t& slot)
{
    if (cid == kblk::CID_INVALID) return false;
    qid  = (uint16_t)(cid >> 16);
    slot = (uint16_t)(cid & 0xFFFFu);
    return true;
}

} // anonymous namespace

bool NVMe_gendisk::try_reap(kblk::bio& b, kblk::piece& p)
{
    (void)b;
    uint16_t qid = 0;
    uint16_t slot = 0;
    if (ctrl_ == nullptr || !split_cid(p.cid, qid, slot) || qid >= ctrl_->sq_count) {
        // 句柄不属于本控制器：无法回收任何东西，但要解除块层的等待
        // （返回 true = 「结案」，否则泵循环会永远等一个不存在的完成）。
        p.detail = 0;
        p.st = kblk::status::io_error;
        return true;
    }

    NVMe_Controller::sq_complex_t& sq = ctrl_->sqs[qid];
    if (slot >= sq.num_of_entries) {
        p.detail = 0;
        p.st = kblk::status::io_error;
        return true;
    }

    // 谓词仍是我方哨兵 → 命令还在飞。
    if (sq.block_tokens[slot] == NVMe::entry_block_token) return false;

    NVMe::command::complete_command_common cqe{};
    memmove(&cqe, &sq.complete_commands_bank[slot], sizeof(cqe));

    const uint16_t native_status = (uint16_t)(cqe.fields.status & 0x7FFFu);
    p.detail = native_status;                      // 15-bit 原生状态，诊断用
    p.st = NVMe::status::is_error(native_status) ? kblk::status::io_error
                                                 : kblk::status::ok;

    // 设备不会再读这条 List 了：先归还 PRP（可能含跨页链），再放 SQ 槽位。
    prp_root_t& prp = ctrl_->prp_table[(uint32_t)qid * NVMe_Controller::DEFAULT_IO_SQ_ENTRY_COUNT + slot];
    const int destroy_rc = destroy_PRP_root(prp, mps_shift_);
    if (destroy_rc < 0) {
        pr_err("[NVMe] PRP destroy failed qid=%u slot=%u rc=%d\n",
               (unsigned)qid, (unsigned)slot, destroy_rc);
    }
    prp = prp_root_t{};                            // 防重复结案误释放
    ctrl_->release_cmd(qid, slot);
    return true;
}

void NVMe_gendisk::wait_one(kblk::bio& b, uint32_t cid)
{
    (void)b;
    if (ctrl_ == nullptr || ctrl_->sqs == nullptr)
        return;

    // UNINIT 表示 offline 已释放 sqs/cqs：绝不能再碰等待谓词。
    // 直接返回，泵循环随后的全量 try_reap 会把这些片按 io_error 结案。
    if (ctrl_->get_state() == NVMe::CTRL_UNINIT)
        return;

    uint16_t qid = 0;
    uint16_t slot = 0;
    if (!split_cid(cid, qid, slot) || qid >= ctrl_->sq_count)
        return;
    NVMe_Controller::sq_complex_t& sq = ctrl_->sqs[qid];
    if (slot >= sq.num_of_entries) return;

    // 谓词重判循环：等待位是每 cid 单槽，醒来通常就是本槽完成；仍以谓词为
    // 唯一判据（与 cmd_submit_and_process 同一条纪律）。
    // 无超时（控制器挂死交由 CI 观测）。
    while (sq.block_tokens[slot] == NVMe::entry_block_token) {
        block_if_equal_slot(&sq.sq_lock, &sq.waiters[slot], &sq.block_tokens[slot],
                            NVMe::entry_block_token, task::event_type_t::wait_io);
    }
}
