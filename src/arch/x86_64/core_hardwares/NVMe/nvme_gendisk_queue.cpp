/**
 * nvme_gendisk_queue.cpp — 原语 1：try_queue_one（把一片投到某个 SQ 上）
 *
 * 契约（block_device.hpp + 本任务）：
 *   · 槽满（try_cmd_submit 返回 false）→ 立刻销毁刚建的 PRP、返回 full，
 *     piece 的**任何字段都不动**（块层靠 p.cid 判断「是否投出」）。
 *   · 成功 → 回填 p.cid = (qid << 16) | slot，并把 PRP 根存进
 *     NVMe_Controller::prp_table[qid*256+slot]，活到该片结案。
 *   · 队列身份由本函数现算（fast_get_processor_id()+1），不持久化：
 *     同一 bio 的片可以散在不同 SQ 上，块层不依赖队列身份。
 *
 * 为什么 PRP 根要落后再拷进槽位：命令构造需要 prp1/prp2，而槽号只有
 * 提交成功后才由 try_cmd_submit 回填。提交成功后到拷贝完成之间没有其他
 * 线程会碰这个槽（同一 bio 的泵循环是本线程，release_cmd 只在 reap 里调），
 * 因此这段窗口安全。中断虽可能已发布 CQE，但它只翻 block_tokens，不回收
 * PRP —— 回收只由提交线程在 try_reap 做。
 *
 * discard / write_zeroes 本轮返回 rejected（占位）：下一轮接 io_fdw.cpp 的
 * DSM / WriteZeroes 命令构造，届时把 range 拆成命令同在这里做。
 */
#include "nvme_gendisk.h"
#include <arch/x86_64/core_hardwares/NVMe/cmd_build.h>

kblk::issue_result NVMe_gendisk::try_queue_one(kblk::bio& b, kblk::piece& p)
{
    // 锁外快检（真正的权威判据在 try_cmd_submit 的 sq_lock 内）。
    // 这里只是尽早把已进入拆除流程的控制器挡在 PRP 分配之前。
    if (ctrl_ == nullptr || ctrl_->get_state() != NVMe::CTRL_READY)
        return kblk::issue_result::rejected;

    const uint16_t qid = pick_qid();
    if (qid == 0 || qid >= ctrl_->sq_count)
        return kblk::issue_result::rejected;   // 没有 I/O 队列可用

    const kblk::op o = b.operation();
    NVMe::command::submit_command_common cmd{};
    prp_root_t prp{};

    if (o == kblk::op::flush) {
        if (!lim_.flush_supported) return kblk::issue_result::rejected;
        // 无数据命令：count == 0、无 PRP（块层分片时保证 count == 0）。
        cmd = NVMe::cmd::flush(nsid_);
    } else if (o == kblk::op::read || o == kblk::op::write) {
        const uint32_t lbs = lim_.logical_block_size;
        if (lbs == 0 || p.count == 0) return kblk::issue_result::rejected;
        if (p.lba < b.disk_lba()) return kblk::issue_result::rejected;

        const uint64_t bytes = (uint64_t)p.count * lbs;
        if (lim_.max_hw_bytes == 0 || bytes > lim_.max_hw_bytes)
            return kblk::issue_result::rejected;
        if ((uint64_t)(p.count - 1) > 0xFFFFu)   // NLB 是 16-bit (0's based)
            return kblk::issue_result::rejected;

        // 本片数据段 = 片起点相对 bio 起点的偏移（块层契约，见 piece 注释）。
        const uint64_t off_bytes = (p.lba - b.disk_lba()) * lbs;
        const uint64_t pbase     = b.buffer().pbase + off_bytes;

        const uint32_t mps_shift = mps_shift_;
        const uint64_t mps       = 1ull << mps_shift;
        if ((pbase & (mps - 1)) != 0) return kblk::issue_result::rejected;

        const uint32_t pages = (uint32_t)((bytes + mps - 1) >> mps_shift);
        KURD_t alloc_kurd;
        KURD_t prp_kurd = build_PRP_root(pbase, pages, mps_shift, &prp, alloc_kurd);
        if (error_kurd(prp_kurd)) {
            // build 失败时 root 里没有已分配的 List 页（见 PRPs.cpp）。
            return kblk::issue_result::rejected;
        }

        if (o == kblk::op::read)
            cmd = NVMe::cmd::read(nsid_, p.lba, (uint16_t)(p.count - 1),
                                  prp.prp1, prp.prp2);
        else
            cmd = NVMe::cmd::write(nsid_, p.lba, (uint16_t)(p.count - 1),
                                   prp.prp1, prp.prp2);
    } else {
        // discard / write_zeroes：下一轮接 io_fdw 的 DSM / WriteZeroes。
        return kblk::issue_result::rejected;
    }

    uint16_t slot = NVMe::cid_invalid;
    if (!ctrl_->try_cmd_submit(qid, cmd, slot)) {
        // 队列满：本片未投出 → PRP 立刻归还，piece 一个字段都不改。
        KURD_t dk;
        destroy_PRP_root(prp, mps_shift_, dk);
        return kblk::issue_result::full;
    }

    // 提交已生效：PRP 从此由 SQ 槽位持有，直到 try_reap 结案。
    ctrl_->prp_table[(uint32_t)qid * NVMe_Controller::DEFAULT_IO_SQ_ENTRY_COUNT + slot] = prp;
    p.cid = ((uint32_t)qid << 16) | (uint32_t)slot;
    return kblk::issue_result::ok;
}
