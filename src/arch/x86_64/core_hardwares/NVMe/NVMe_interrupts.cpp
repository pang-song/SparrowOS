/* ═══════════════════════════════════════════════════════════════════════
 * NVMe 中断与提交路径 — 锁纪律（第 4 跳：阻塞单位从 SQ 下沉到 cid 单槽）
 *
 * 两把锁 + 一条单向层级（不再有独立的等待队列锁）：
 *
 *    cq_lock  (cq_complex::cq_lock)
 *         │
 *         ├ 保护：head_idx / unprocessed_entry_expect / is_first_time / 计数器
 *         ├ 仅中断路径持有(cq_interrupt_handler)
 *         ├ 提交/清理路径不碰此锁
 *         │
 *         ▼ 可在临界区内嵌套拿 sq_lock
 *
 *    sq_lock  (sq_complex_t::sq_lock)
 *         ├ 保护：flying_slots、tail_idx、block_tokens[]（完成谓词）、
 *         │        waiters[]（每 cid 单槽等待位）、complete_commands_bank[]、
 *         │        两个 accumulated 计数器
 *         ├ 提交路径(try_cmd_submit)持有
 *         ├ 清理路径(release_cmd)持有
 *         ├ 等待侧：锁内「读谓词 → set_blocked → 落槽」(block_if_equal_slot)
 *         └ 中断路径在 cq_lock 内嵌套持有（只落 CQE + 翻谓词 + 取走槽）
 *
 * 路径拆解：
 *
 *   [提交] try_cmd_submit
 *     sq_lock → flying_slots.set + sq_ring[cid] + block_tokens[cid] = entry_block_token
 *             → submit_count++ → sq_lock.unlock()
 *     sq_dorbell_write(qid, sq.tail_idx)
 *     返回 cid
 *
 *   [等待/释放] cmd_submit_and_process
 *     block_if_equal_slot(&sq.sq_lock, &sq.waiters[cid], &sq.block_tokens[cid],
 *                         entry_block_token, wait_io)
 *       → 谓词已翻则直接返回 0；否则落槽阻塞，由中断精准唤醒返回 1
 *     谓词重判循环保留（防御性：醒来只代表本 cid 谓词已翻，仍以谓词为唯一判据）
 *     release_cmd(qid,cid) → sq_lock → 清 flying_slots + 边界检查
 *     返回 command_result_t
 *
 *   [中断] cq_interrupt_handler —— 「先发布、后唤醒」两段式
 *     段 1（持 cq_lock）：扫 CQ ring
 *       对每完成：持 sq_id 的 sq_lock 写 complete_commands_bank[] + block_tokens[]=0
 *                + processed_count++
 *       扫完推进 head_idx / phase / doorbell
 *     段 1 出锁（此时 CQE 与谓词全部可见；等待者要么已看到谓词翻而不落槽，
 *       要么已落槽 → 段 2 必然取到它，故两段之间无丢唤醒窗口）
 *     段 2（不持 cq_lock）：对本 CQ 隶属的每条 SQ
 *       持 sq_lock 收集「槽非空」的等待者（不变式：槽非空 ⇒ 谓词已翻）
 *       → 出锁 bq_flush_pending
 *
 *   第 3 跳是「整条 SQ 一个 wait_queue」：一条 SQ 上多笔在飞时，任一完成会
 *   弹醒同 SQ 的全部等待者，再由 block_tokens 重判送回去睡。第 4 跳把等待位
 *   改成每 cid 一个 task* 单槽：完成哪条只醒等那条的人，伪唤醒归零，也不再
 *   有链表节点分配。锁序总表见 Docs/LockDiscipline.md §三。
 * ═══════════════════════════════════════════════════════════════════════ */
#include "arch/x86_64/core_hardwares/NVMe/NVMe_surface.h"
#include "arch/x86_64/core_hardwares/NVMe/cmd_build.h"
#include "arch/x86_64/core_hardwares/NVMe/PRPs.h"
#include "Scheduler/kthread_abi.h"
#include "Scheduler/bq_system.h"   // blocked_tasks_clamps_t / bq_pop_all / bq_flush_pending
#include <memory/FreePagesAllocator.h>
#include <memory/phyaddr_accessor.h>
#include <memory/main_phyaddr_access_window.h>
#include <log/printk.h>
NVMe::command_result_t NVMe_Controller::cmd_submit_and_process(uint16_t qid, NVMe::command::submit_command_common cmd)
{
    // 结构约定：旧 BlockDevice 同步 IO 路径删除后，本函数只剩 Admin（qid == 0）
    // 调用者（Identify / Create-Delete Queue / Set Features / HMB / kshell 诊断）。
    // 外部 I/O 一律走 try_cmd_submit + 每 SQ 等待队列；非 0 走这里等于绕过闸门，
    // 因此这里直接拒绝而不是静默放行。
    if (qid != 0 || sqs == nullptr || sq_count == 0) {
        KURD_t kurd(result_code::FAIL, 0,
                    module_code::DEVICE, DEVICES_locs::NVMe,
                    DEVICES_locs::NVMe_events::submit_command,
                    level_code::ERROR, err_domain::CORE_MODULE);
        return NVMe::make_not_success_kurd(kurd);
    }

    sq_complex_t& sq = sqs[qid];

    // 同步路径不背压：调用方本应保证「同一 SQ 的在飞数 < 深度」，满队列说明
    // 契约被破坏（旧实现会静默覆盖在飞槽）。这里按既有 KURD 拓扑显式失败，
    // 让错误可见而不是让数据悄悄错位。
    uint16_t cid = NVMe::cid_invalid;
    if (!try_cmd_submit(qid, cmd, cid)) {
        KURD_t kurd(result_code::FAIL,
                    DEVICES_locs::NVMe_events::submit_command_results::fail_results::
                        tail_increas_fail_dueto_unrelased_cmd,
                    module_code::DEVICE, DEVICES_locs::NVMe,
                    DEVICES_locs::NVMe_events::submit_command,
                    level_code::ERROR, err_domain::CORE_MODULE);
        return NVMe::make_not_success_kurd(kurd);
    }

    // 谓词重判循环（对齐 i8042 publish_seq 的用法）。
    // 第 4 跳后等待位是每 cid 单槽：中断完成哪条只醒等那条的人，正常路径不会
    // 有伪唤醒。循环仍保留——醒来只代表「本 cid 谓词已翻」，判定权威永远是
    // 谓词本身，不许出现「醒来直接当成功」的第二条路径。
    //
    // 无超时：block_if_equal_slot 的返回值只有 0（谓词已翻、没等）/ 1（阻塞后被
    // 唤醒），控制器挂死的可观测性移交 CI。
    while (sq.block_tokens[cid] == NVMe::entry_block_token) {
        block_if_equal_slot(&sq.sq_lock,
                            &sq.waiters[cid],
                            &sq.block_tokens[cid],
                            NVMe::entry_block_token,
                            task::event_type_t::wait_io);
    }

    NVMe::command_result_t r;
    memmove(&r, &sq.complete_commands_bank[cid], 16);
    release_cmd(qid,cid);
    r.fields.result_type = NVMe::command_result_types::command_executed;
    return r;
}
bool NVMe_Controller::try_cmd_submit(uint16_t qid, NVMe::command::submit_command_common cmd,
                                     uint16_t& cid_out)
{
    // 队列不存在（越界 / offline 已释放 sqs[]）：不碰任何指针。
    if (sqs == nullptr || qid >= sq_count) return false;

    sq_complex_t& sq = sqs[qid];

    // 队列未创建（协商裁剪或创建失败留下的洞）：按「不可用」失败，不碰 SQ 环。
    // 实体机上 sq_ring==0 时 PHYACC_VA(0) 会落到主窗口基址，写进去就是灾难。
    if (sq.sq_ring == 0 || sq.num_of_entries == 0) return false;

    auto* sq_ring = (NVMe::command::submit_command_common*)PHYACC_VA(sq.sq_ring);

    uint16_t new_tail;
    {
        interrupt_guard g;
        spinlock_interrupt_about_guard l(sq.sq_lock);

        // 生命周期闸门：外部 I/O（qid != 0）只允许在 READY 提交。
        // 必须在 sq_lock 内复查——锁外的快检（gendisk 的 try_queue_one）
        // 可能已经过时，锁内这一句才是唯一权威判据。
        // qid == 0 不设闸门：初始化 / 拆除 / kshell 诊断本身就在非 READY 状态下
        // 提交管理命令（见 completion_word_draft.md §9.6）。
        if (qid != 0 && NVMe::load_ctrl_state(&state) != NVMe::CTRL_READY)
            return false;

        // 队列满：tail 指向的槽仍被占（该命令已完成但尚未 release_cmd，
        // complete_commands_bank[cid] 还没被拷走）。不改任何状态直接返回。
        if (sq.flying_slots[sq.tail_idx]) return false;

        uint16_t cid = sq.tail_idx;
        sq.flying_slots[cid] = true;
        sq_ring[cid] = cmd;
        sq_ring[cid].fiedls.cid = cid;
        // 谓词与 payload 解耦：block_tokens[cid] 专职作等待谓词，不再复用 CQE 头 64 位。
        sq.block_tokens[cid] = NVMe::entry_block_token;
        sq.accumulated_submit_cmds_count++;
        sq.tail_idx = (sq.tail_idx + 1) % sq.num_of_entries;
        new_tail = sq.tail_idx;
        cid_out = cid;
    }

    // doorbell 在锁外敲：doorbell 值在锁内取好，避免与并发提交争 tail_idx。
    sq_dorbell_write(qid, new_tail);
    return true;
}

uint16_t NVMe_Controller::asynchronized_cmd_submit(uint16_t qid,
                                                   NVMe::command::submit_command_common cmd)
{
    uint16_t cid = NVMe::cid_invalid;
    (void)try_cmd_submit(qid, cmd, cid);
    return cid;
}
bool NVMe_Controller::release_cmd(uint16_t qid, uint64_t cid)
{
    
        if(qid>=this->sq_count)return false;
        sq_complex_t& sq = sqs[qid];
        if(cid>=sq.num_of_entries)return false;
        interrupt_guard g;
        spinlock_interrupt_about_guard l(sq.sq_lock);
        sq.flying_slots[cid] = false;
        // Return the full CQE
        return true;
    
}

uint64_t NVMe_Controller::interrupt_handle(interrupt_token_t *token)
{
    // token_private 的 [0:63] 是 NVMe_Controller* 指针，[64:79] 是 cq_id
    __uint128_t token_private = token->token_private;
    NVMe_Controller* dev = (NVMe_Controller*)token_private;
    uint16_t cqid = token->token_private >> 64;
    dev->cq_interrupt_handler(cqid);
    return 1; // TOKEN_FLAG_MASK_TOKEN_SCHEDULE
}

// ============================================================
// 通用 CQ 中断处理 —— 「先发布、后唤醒」两段式
//
// 段 1（持 cq_lock）：把 CQ ring 里已完成的条目落进各 SQ 的
//   complete_commands_bank[] / block_tokens[]（per-entry 持对应 sq_lock），
//   并推进 CQ 环状态与 doorbell。段 1 只发布，不碰任何等待位。
// 段 2（不持 cq_lock）：对本 CQ 隶属的每条 SQ，持 sq_lock 收集「槽非空」的
//   等待者 → 出锁 bq_flush_pending。
//
// 两段之间为什么不会丢唤醒：等待侧的「读谓词 → 落槽」在同一把 sq_lock 内
// 完成（block_if_equal_slot）。段 1 已把谓词翻掉，因此等待者只可能处于两种
// 状态——已落槽（段 2 必然取到）或尚未落槽但一读谓词就发现已翻、直接不阻塞
// 返回。本原语无超时兜底，这条推理是唯一的正确性依据，不许把段 1 挪到唤醒
// 之后、也不许把落槽拆出 sq_lock 临界区。
// ============================================================
void NVMe_Controller::cq_interrupt_handler(uint16_t qid)
{
    cq_complex& cq = cqs[qid];
    uint16_t processed = 0;

    {
        spinlock_interrupt_about_guard l(cq.cq_lock);

        cq.interrupt_count++;

        if (cq.is_first_time) {
            cq.unprocessed_entry_expect = true;
            cq.is_first_time = false;
        }

        auto* cq_ring = (NVMe::command::complete_command_common*)PHYACC_VA(cq.cq_ring);
        uint16_t cursor = cq.head_idx;

        while (processed < cq.num_of_entries) {
            auto& entry = cq_ring[cursor];
            if (entry.fields.phase != cq.unprocessed_entry_expect) break;

            uint16_t sq_id  = entry.fields.sq_id;
            uint16_t cmd_id = entry.fields.cmd_id;

            if (cmd_id >= AER_base_cid) {
                uint8_t aer_type  = entry.fields.cmd_spcify & 0xFF;
                uint32_t aer_info = entry.fields.cmd_spcify >> 8;
                switch (aer_type) {
                case 1: aer_handle_error(aer_info); break;
                case 2: aer_handle_smart_health(aer_info); break;
                case 3: aer_handle_notice(aer_info); break;
                case 4: aer_handle_io_cmd_specific(aer_info); break;
                case 5: aer_handle_one_shot(aer_info); break;
                }
            } else {
                spinlock_interrupt_about_guard g(sqs[sq_id].sq_lock);
                // 先落 CQE payload，再翻谓词（x86 TSO 保证 store-store 有序）：
                // 等待者观察到 block_tokens 翻转时，完整 CQE 已可见。
                sqs[sq_id].complete_commands_bank[cmd_id] = entry;
                sqs[sq_id].block_tokens[cmd_id] = 0;   // 0 != entry_block_token(~0ull)
                sqs[sq_id].accumulated_processed_cmds_count++;
            }
            // sq_lock 的 guard 在 else 作用域结束时已释放：下面的 cursor / CQ
            // 状态更新不持 sq_lock，唤醒动作更不在它里面（段 2 才做）。

            cursor = (cursor + 1) % cq.num_of_entries;
            processed++;
            cq.accumulated_count++;
            if (cursor == 0) cq.unprocessed_entry_expect ^= 1;
        }

        if (processed > 0) {
            cq.head_idx = cursor;
            cq_dorbell_write(qid, cursor);
        }
    }

    if (processed == 0) return;

    // ── 段 2：只唤醒本 CQ 隶属的 SQ；逐 SQ「持 sq_lock 摘槽 → 出锁 flush」──
    //
    // 不变式（由 block_if_equal_slot 与段 1 共同保证）：
    //   waiters[cid] 非空 ⇒ block_tokens[cid] 已翻（等待侧先判谓词后落槽，
    //   翻谓词与落槽共用 sq_lock）。所以这里不需要再比谓词：槽里有人就是要醒；
    //   即便有人误留，醒来重判谓词也只会让他继续睡，不会假成功。
    for (uint16_t s = 0; s < sq_count; ++s) {
        sq_complex_t& sq = sqs[s];
        if (sq.belonged_cqid != qid) continue;

        // 一条 SQ 至多 num_of_entries 个等待位；clamp 一次装 64 个，装满就
        // 先出锁 flush，再从断点继续扫（已处理过的 cid 不重扫）。
        constexpr uint16_t clamp_cap =
            (uint16_t)(sizeof(blocked_tasks_clamps_t::arr) / sizeof(task*));
        uint16_t cid = 0;
        blocked_tasks_clamps_t clamp;
        while (cid < sq.num_of_entries) {
            bool more;
            {
                spinlock_interrupt_about_guard g(sq.sq_lock);
                clamp.batch_count = 0;
                while (cid < sq.num_of_entries && clamp.batch_count < clamp_cap) {
                    task* t = sq.waiters[cid];
                    if (t != nullptr) {
                        sq.waiters[cid] = nullptr;
                        clamp.arr[clamp.batch_count++] = t;
                    }
                    cid++;
                }
                more = (cid < sq.num_of_entries);
            }
            bq_flush_pending(&clamp);
            if (!more) break;
        }
    }
}

// ============================================================
// AER 提交（非阻塞）
//
// 注意：AER CID 使用高位范围（AER_base_cid + aer_index），
// 不经过常规 flying_slots 位图（位图仅覆盖 256 个 slot）。
// AER 在 Admin SQ 上提交，提交端不阻塞；其中断完成走 admin CQ 路径。
// ============================================================
void NVMe_Controller::aer_submit(uint16_t aer_index, KURD_t& kurd)
{
    uint16_t cid = AER_base_cid + aer_index;
    {
    spinlock_interrupt_about_guard l(sqs[0].sq_lock);
    // Build AER command.
    NVMe::command::submit_command_common cmd = NVMe::cmd::async_event_request();
    cmd.fiedls.cid = cid;

    auto* sq_ring = (NVMe::command::submit_command_common*)PHYACC_VA(sqs[0].sq_ring);
    uint16_t to_write_idx = sqs[0].tail_idx;
    sqs[0].tail_idx = (sqs[0].tail_idx + 1) % sqs[0].num_of_entries;
    sq_ring[to_write_idx]=cmd;
    sq_ring[to_write_idx].fiedls.cid=cid;
    }

    // Ring doorbell
    sq_dorbell_write(0, sqs[0].tail_idx);
}

// ============================================================
// AER event handlers（stub）
// ============================================================
void NVMe_Controller::aer_handle_error(uint32_t info)
{
    pr_err("[NVMe] AER: Error Status event, info=0x%x\n", info);
}

void NVMe_Controller::aer_handle_smart_health(uint32_t info)
{
    pr_warn("[NVMe] AER: SMART/Health event, info=0x%x\n", info);
}

void NVMe_Controller::aer_handle_notice(uint32_t info)
{
    pr_notice("[NVMe] AER: Notice event, info=0x%x\n", info);
}

void NVMe_Controller::aer_handle_io_cmd_specific(uint32_t info)
{
    pr_warn("[NVMe] AER: I/O Command Specific event, info=0x%x\n", info);
}

void NVMe_Controller::aer_handle_one_shot(uint32_t info)
{
    pr_info("[NVMe] AER: One Shot event, info=0x%x\n", info);
}


