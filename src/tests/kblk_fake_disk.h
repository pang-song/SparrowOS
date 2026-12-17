/**
 * kblk_fake_disk.h — 宿主单测用的脚本化 fake gendisk
 *
 * 可脚本化能力（对应单测覆盖点）：
 *   · hold            — true 时 try_reap 一律「仍在飞」（推迟完成），只认
 *                       已被 wait_one 结案的片；false 时首次 reap 即结案；
 *   · full_on[]       — 指定第 N 次 try_queue_one 返回 full（背压）；
 *   · reject_on       — 指定第 N 次 try_queue_one 返回 rejected（0 = 从不）；
 *   · spurious_wake   — 前 N 次 wait_one 伪唤醒（按 SQ 广播但本片没回来）；
 *   · set_fail(idx,…) — 按投出序号指定完成错误（首错/多错场景）。
 *
 * 记录面：issued_cnt（投出几条命令）、snap[]（投出时的片快照）、
 * full_seen / wait_calls（背压与唤醒次数）。
 * 契约对齐：驱动只在投出时写 p.cid、结案时回填 st/detail、不碰 p.inflight。
 */
#pragma once
#include "block_device.hpp"
#include <cstring>

namespace kblk_test {

class fake_gendisk : public kblk::gendisk {
public:
    kblk::limits lim{}; // get_limits()
    uint64_t cap = 0;   // capacity_lbas()

    static constexpr int MAXP = 128;
    static constexpr int MAXSCRIPT = 8;

    // ── 记录（按投出顺序） ────────────────────────────────────────────────
    kblk::piece snap[MAXP]{};      // 投出瞬间的片快照
    kblk::piece* ptr[MAXP]{};      // 指回 bio 片数组（reap 时定位）
    kblk::bio* bios[MAXP]{};       // 指回所属 bio（可选 backing 拷贝用）
    bool settled[MAXP]{};          // 已结案（含被 wait_one 结案的）
    int issued_cnt = 0;            // 成功投出的片数 = 驱动收到的命令数
    int flush_seen = 0;            // flush 投出计数（B-H09 验证用）
    int queue_calls = 0;           // try_queue_one 调用次数（含返 full 的）
    int full_seen = 0;             // 返回 full 的次数
    int wait_calls = 0;            // wait_one 调用次数

    // ── 可选内存背衬（0.2.2.5 S2 bdev 宿主单测；默认 nullptr = 纯记账）──
    // backing_bytes 必须覆盖整盘容量（capacity_lbas * logical_block_size）。
    // 在 settle() 时按读取/写入方向在 backing 与 bio 缓冲之间拷贝，模拟真实
    // 盘数据；未设置时行为与旧测试完全一致（只记 issued_cnt/snap）。
    uint8_t* backing = nullptr;
    uint64_t backing_bytes = 0;
    /* 可选 settle 钩子（B-H06 并发新写注入：在完成瞬间回调）。 */
    void (*settle_hook)(void* ctx, int issued_index) = nullptr;
    void* settle_hook_ctx = nullptr;

    // ── 脚本 ──────────────────────────────────────────────────────────────
    bool hold = false;                    // 推迟完成（见文件头）
    int full_on[MAXSCRIPT]{};             // 这些调用序号返回 full（1 起）
    int full_n = 0;
    int reject_on = 0;                    // 该序号返回 rejected（0 = 从不）
    int spurious_wake = 0;                // 前 N 次 wait_one 伪唤醒
    struct fail_t {
        kblk::status st;
        uint16_t detail;
    };
    fail_t fails[MAXP]{};                 // 按投出序号的完成错误（默认 ok）

    // ── gendisk 三描述 ────────────────────────────────────────────────────
    const char* name() const override { return "fake0"; }
    const kblk::limits& get_limits() const override { return lim; }
    uint64_t capacity_lbas() const override { return cap; }

    // ── 驱动三原语 ────────────────────────────────────────────────────────
    kblk::issue_result try_queue_one(kblk::bio& b, kblk::piece& p) override {
        queue_calls++;
        for (int i = 0; i < full_n; i++)
            if (full_on[i] == queue_calls) {
                full_seen++;
                return kblk::issue_result::full; // 不动 p
            }
        if (reject_on && queue_calls == reject_on)
            return kblk::issue_result::rejected;
        if (issued_cnt >= MAXP) return kblk::issue_result::full;
        p.cid = (uint32_t)issued_cnt + 1; // 1..N，绝不是 CID_INVALID
        snap[issued_cnt] = p;
        ptr[issued_cnt] = &p;
        bios[issued_cnt] = &b;
        settled[issued_cnt] = false;
        if (b.operation() == kblk::op::flush) flush_seen++;
        issued_cnt++;
        return kblk::issue_result::ok;
    }

    bool try_reap(kblk::bio&, kblk::piece& p) override {
        int i = index_of(&p);
        if (i < 0) return false; // 未投出的片不会被问到
        if (settled[i]) return true; // 已结案：再次确认（账在块层）
        if (hold) return false;      // 推迟完成：仍在飞
        settle(i);
        return true;
    }

    void wait_one(kblk::bio&, uint32_t cid) override {
        wait_calls++;
        if (wait_calls <= spurious_wake) return; // 伪唤醒：什么都不结案
        for (int i = 0; i < issued_cnt; i++)
            if (!settled[i] && snap[i].cid == cid) {
                settle(i); // 阻塞到该 cid 结案
                return;
            }
    }

    // 按投出序号登记完成错误（idx 从 0 起 = 第 idx+1 片）
    void set_fail(int idx, kblk::status st, uint16_t detail) {
        fails[idx] = fail_t{st, detail};
    }

private:
    int index_of(const kblk::piece* p) const {
        /* cid 在每次 try_queue_one 唯一分配（issued_cnt+1）；同一栈地址
         * 可能被后续 bio 复用，不能优先靠 ptr 地址反查（会误命中旧槽）。 */
        if (p != nullptr && p->cid != kblk::CID_INVALID &&
            p->cid <= (uint32_t)issued_cnt) {
            return static_cast<int>(p->cid) - 1;
        }
        for (int i = 0; i < issued_cnt; i++)
            if (ptr[i] == p) return i;
        return -1;
    }
    void settle(int i) {
        settled[i] = true;
        ptr[i]->st = fails[i].st;
        ptr[i]->detail = fails[i].detail;
        if (settle_hook != nullptr) settle_hook(settle_hook_ctx, i);
        if (ptr[i]->st != kblk::status::ok) return;
        kblk::bio* b = bios[i];
        if (backing == nullptr || b == nullptr) return;
        const kblk::op o = b->operation();
        if ((o != kblk::op::read && o != kblk::op::write) ||
            ptr[i]->count == 0) return;
        const uint64_t lbs = get_limits().logical_block_size;
        if (lbs == 0) return;
        const uint64_t byte_off = ptr[i]->lba * lbs;
        const uint64_t bytes = (uint64_t)ptr[i]->count * lbs;
        const uint64_t buf_off =
            (ptr[i]->lba - b->disk_lba()) * lbs;
        if (byte_off > backing_bytes ||
            bytes > backing_bytes - byte_off) return;
        if (buf_off > b->buffer().size ||
            bytes > b->buffer().size - buf_off) return;
        void* host = reinterpret_cast<void*>(
            static_cast<uintptr_t>(b->buffer().pbase + buf_off));
        if (o == kblk::op::read) {
            std::memcpy(host, backing + byte_off, bytes);
        } else {
            std::memcpy(backing + byte_off, host, bytes);
        }
    }
};

} // namespace kblk_test
