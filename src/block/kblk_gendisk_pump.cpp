/**
 * kblk_gendisk_pump.cpp — 泵循环（gendisk::pump）：投 → 收 → 判定 → 睡 → 重判
 *
 * 契约（block_device.hpp 文件头 + 设计方拍板）：
 *   · drain=false（submit 用）：投出全部片即返回，不等完成；
 *   · drain=true （wait  用）：投完 + 全部片结案才返回；
 *   · 某片失败 → stop_issue_ 不再投新片，已在飞的照常排干，返回第一个错误
 *     （首错保留：b.result_ 一旦非 ok 不再改写）；
 *   · try_queue_one 返回 full → wait_one(最老在飞片的 cid) 后重试；
 *     返回 rejected → 停止并以 status::rejected 结案；
 *   · 伪唤醒是常态：每次醒来全量 try_reap 再重判，不假设完成顺序。
 *
 * 已投出的判据 = p.cid 已回填：驱动只在「投出时」写 cid，结案时回收的是
 * 驱动自己的槽位、不改写 p.cid（契约字段写入权限），所以结案后 cid 仍在，
 * 可用来区分「从未投出」与「已投出且已结案」。
 *
 * 本层不加锁：try_reap / wait_one 的锁在驱动里。
 */
#include "block_device.hpp"

namespace kblk {

status gendisk::pump(bio& b, bool drain) {
    piece* pv = b.pieces_ ? b.pieces_ : &b.single_; // 单片内联 / 堆数组
    const uint32_t n = b.piece_count_;

    for (;;) {
        // ── 收：全量 try_reap（含刚醒来的那次，伪唤醒是常态）──────────────
        uint32_t oldest_cid = CID_INVALID;
        uint32_t issued_cnt = 0;
        uint32_t inflight_cnt = 0;
        for (uint32_t i = 0; i < n; i++) {
            piece& p = pv[i];
            if (p.cid == CID_INVALID) continue; // 尚未投出
            issued_cnt++;
            if (!p.inflight) continue;          // 已结案（投过且账已平）
            if (try_reap(b, p)) {
                p.inflight = false;             // 结案记账是块层的账
                if (p.st != status::ok) {
                    b.stop_issue_ = true;       // fail-fast：不再投新片
                    if (b.result_ == status::ok)
                        b.result_ = p.st;       // 首错保留
                }
            } else {
                inflight_cnt++;
                if (oldest_cid == CID_INVALID)
                    oldest_cid = p.cid;         // 最老在飞片 = 最小下标的在飞片
            }
        }

        // ── 判定：没有在飞，且（全部投出 或 已停投：没投的一定没动）────────
        bool all_issued = (issued_cnt == n);
        if (inflight_cnt == 0 && (all_issued || b.stop_issue_)) {
            b.state_ = bio_state::drained;
            return b.result_;
        }

        // ── 投：还有片没投且未 fail-fast ───────────────────────────────────
        if (!b.stop_issue_ && !all_issued) {
            uint32_t next = 0;
            while (next < n && pv[next].cid != CID_INVALID) next++;
            switch (try_queue_one(b, pv[next])) {
                case issue_result::ok:
                    pv[next].inflight = true; // cid 已由驱动回填
                    continue;                 // 回顶部：先收再投
                case issue_result::full:
                    // 背压：睡在最老在飞片上，醒来全量收再重判
                    if (inflight_cnt > 0) {
                        wait_one(b, oldest_cid);
                        continue;
                    }
                    // 自己一片都没在飞却满（队列被别的 bio 占满）：无 cid 可等
                    b.stop_issue_ = true;
                    if (b.result_ == status::ok)
                        b.result_ = status::no_resource;
                    continue;
                case issue_result::rejected:
                    // 驱动拒绝（队列已死 / 该 op 不支持）：整个 IO 到此为止
                    b.stop_issue_ = true;
                    if (b.result_ == status::ok)
                        b.result_ = status::rejected;
                    continue;
            }
        }

        // ── 出口 ───────────────────────────────────────────────────────────
        if (!drain)
            return b.result_; // submit：全部投出（或已停投）即返，不等完成
        if (inflight_cnt > 0) {
            wait_one(b, oldest_cid); // drain：睡等，醒后回顶部全量收
            continue;
        }
        return b.result_; // 防御：drain 无在飞又投不了 —— 上面判定应已返回
    }
}

} // namespace kblk
