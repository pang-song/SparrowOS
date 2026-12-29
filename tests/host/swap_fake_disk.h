/**
 * swap_fake_disk.h — swap 引擎 L1 宿主测试用可门控假 gendisk
 *
 * 与 kblk_fake_disk.h 的差异：
 *   · 线程安全（std::mutex/condition_variable），但 L1 主要单线程确定性使用；
 *   · 完成门闩 gate_open：false 时 try_reap 不结案、wait_one 阻塞等待开闸
 *     （确定性构造 async 返回后、wait 提交前的两阶段窗口，不靠 sleep）；
 *   · 内存背衬 backing（盘坐标字节），在结案时按读写方向拷贝，验证换出/换入
 *     数据一致与 LBA 换算；backing 由调用方提供，不在 I/O 路径分配；
 *   · 可按队列调用序号 full/reject（submit 失败注入）+ 按投出序号失败完成
 *     （wait 失败注入）；均不分配。
 */
#pragma once
#include "block_device.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace kblk_test {

class gated_fake_disk : public kblk::gendisk {
public:
    static constexpr int MAXP = 256;

    kblk::limits lim{};
    uint64_t cap = 0;
    uint8_t* backing = nullptr;
    uint64_t backing_bytes = 0;

    // ── gendisk 三描述 ──────────────────────────────────────────────────
    const char* name() const override { return "gated0"; }
    const kblk::limits& get_limits() const override { return lim; }
    uint64_t capacity_lbas() const override { return cap; }

    // ── 测试控制 ────────────────────────────────────────────────────────
    void close_gate()
    {
        std::lock_guard<std::mutex> lk(mu_);
        gate_open_ = false;
    }
    void open_gate()
    {
        std::lock_guard<std::mutex> lk(mu_);
        gate_open_ = true;
        gate_cv_.notify_all();
    }
    bool gate_is_open() const
    {
        std::lock_guard<std::mutex> lk(mu_);
        return gate_open_;
    }
    void reset_stats()
    {
        std::lock_guard<std::mutex> lk(mu_);
        issued_cnt_ = 0;
        settled_cnt_ = 0;
        wait_enter_count_ = 0;
        wait_timeouts_ = 0;
        cid_next_ = 1;
        queue_calls_ = 0;
        reject_on_call_ = 0;
        full_on_call_ = 0;
        read_issues_ = 0;
        write_issues_ = 0;
        discard_issues_ = 0;
        flush_issues_ = 0;
        for (int i = 0; i < MAXP; ++i) {
            ptr_[i] = nullptr;
            bios_[i] = nullptr;
            settled_[i] = false;
            failed_[i] = false;
            fail_st_[i] = kblk::status::ok;
            fail_detail_[i] = 0;
        }
    }
    void reject_queue_call(int n)  // n>=1; 0 = off
    {
        std::lock_guard<std::mutex> lk(mu_);
        reject_on_call_ = n;
    }
    void full_queue_call(int n)
    {
        std::lock_guard<std::mutex> lk(mu_);
        full_on_call_ = n;
    }
    void set_fail(int issued_index, kblk::status st, uint16_t detail = 0)
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (issued_index >= 0 && issued_index < MAXP) {
            failed_[issued_index] = true;
            fail_st_[issued_index] = st;
            fail_detail_[issued_index] = detail;
        }
    }

    int issued_count() const
    {
        std::lock_guard<std::mutex> lk(mu_);
        return issued_cnt_;
    }
    int settled_count() const
    {
        std::lock_guard<std::mutex> lk(mu_);
        return settled_cnt_;
    }
    int wait_enter_count() const
    {
        std::lock_guard<std::mutex> lk(mu_);
        return wait_enter_count_;
    }
    int wait_timeouts() const
    {
        std::lock_guard<std::mutex> lk(mu_);
        return wait_timeouts_;
    }
    int unissued_piece_count() const
    {
        std::lock_guard<std::mutex> lk(mu_);
        int n = 0;
        for (int i = 0; i < issued_cnt_; ++i)
            if (!settled_[i]) ++n;
        return n;
    }
    int read_issues() const
    {
        std::lock_guard<std::mutex> lk(mu_);
        return read_issues_;
    }
    int write_issues() const
    {
        std::lock_guard<std::mutex> lk(mu_);
        return write_issues_;
    }
    int discard_issues() const
    {
        std::lock_guard<std::mutex> lk(mu_);
        return discard_issues_;
    }
    int flush_issues() const
    {
        std::lock_guard<std::mutex> lk(mu_);
        return flush_issues_;
    }
    /* 有界等待已投出片数达到 n（确定性门闩：不 sleep 赌时序）。 */
    bool wait_for_issued_at_least(int n, int timeout_ms = 5000)
    {
        std::unique_lock<std::mutex> lk(mu_);
        return issue_cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                                  [&] { return issued_cnt_ >= n; });
    }
    /* 多失败脚本：给 [first, first+count) 投出序号全部注入同一错误。 */
    void set_fail_range(int first, int count, kblk::status st,
                        uint16_t detail = 0)
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (int i = first; i < first + count && i < MAXP; ++i) {
            if (i < 0) continue;
            failed_[i] = true;
            fail_st_[i] = st;
            fail_detail_[i] = detail;
        }
    }

protected:
    kblk::issue_result try_queue_one(kblk::bio& b, kblk::piece& p) override
    {
        std::lock_guard<std::mutex> lk(mu_);
        ++queue_calls_;
        if (full_on_call_ > 0 && queue_calls_ == full_on_call_)
            return kblk::issue_result::full;
        if (reject_on_call_ > 0 && queue_calls_ == reject_on_call_)
            return kblk::issue_result::rejected;
        if (issued_cnt_ >= MAXP) return kblk::issue_result::full;
        const int idx = issued_cnt_++;
        p.cid = cid_next_++;
        ptr_[idx] = &p;
        bios_[idx] = &b;
        settled_[idx] = false;
        switch (b.operation()) {
        case kblk::op::read: ++read_issues_; break;
        case kblk::op::write: ++write_issues_; break;
        case kblk::op::discard: ++discard_issues_; break;
        case kblk::op::flush: ++flush_issues_; break;
        default: break;
        }
        issue_cv_.notify_all();
        return kblk::issue_result::ok;
    }

    bool try_reap(kblk::bio&, kblk::piece& p) override
    {
        std::lock_guard<std::mutex> lk(mu_);
        const int idx = find_locked(p.cid);
        if (idx < 0) return false;
        if (settled_[idx]) return true;
        if (!gate_open_) return false;
        settle_locked(idx);
        return true;
    }

    void wait_one(kblk::bio&, uint32_t cid) override
    {
        std::unique_lock<std::mutex> lk(mu_);
        ++wait_enter_count_;
        const bool ready = gate_cv_.wait_for(
            lk, std::chrono::seconds(5),
            [&] { return gate_open_ || settled_for_cid_locked(cid); });
        if (!ready) {
            ++wait_timeouts_;
            lk.unlock();
            std::abort(); // 测试门闩失败快速暴露，不无限挂起
        }
        const int idx = find_locked(cid);
        if (idx >= 0 && !settled_[idx]) settle_locked(idx);
    }

private:
    mutable std::mutex mu_;
    std::condition_variable gate_cv_;
    std::condition_variable issue_cv_;
    bool gate_open_ = true;
    int read_issues_ = 0;
    int write_issues_ = 0;
    int discard_issues_ = 0;
    int flush_issues_ = 0;

    kblk::piece* ptr_[MAXP]{};
    kblk::bio* bios_[MAXP]{};
    bool settled_[MAXP]{};
    bool failed_[MAXP]{};
    kblk::status fail_st_[MAXP]{};
    uint16_t fail_detail_[MAXP]{};
    uint32_t cid_next_ = 1;
    int issued_cnt_ = 0;
    int settled_cnt_ = 0;
    int wait_enter_count_ = 0;
    int wait_timeouts_ = 0;
    int queue_calls_ = 0;
    int reject_on_call_ = 0;
    int full_on_call_ = 0;

    int find_locked(uint32_t cid) const
    {
        if (cid == kblk::CID_INVALID) return -1;
        /* 反向查找最新提交：swap_io_pool 复用同一 bio 槽时旧条目 ptr_[i]
         * 指向的 piece 地址会被新请求覆写（cid 变新），正查会命中已结案
         * 的旧条目而跳过 settle_locked（数据不拷贝）。 */
        for (int i = issued_cnt_ - 1; i >= 0; --i) {
            if (ptr_[i] != nullptr && ptr_[i]->cid == cid) return i;
        }
        return -1;
    }

    bool settled_for_cid_locked(uint32_t cid) const
    {
        const int idx = find_locked(cid);
        return idx >= 0 && settled_[idx];
    }

    void settle_locked(int idx)
    {
        settled_[idx] = true;
        ++settled_cnt_;
        kblk::piece* p = ptr_[idx];
        if (p == nullptr) return;
        if (failed_[idx]) {
            p->st = fail_st_[idx];
            p->detail = fail_detail_[idx];
            return;
        }
        p->st = kblk::status::ok;
        p->detail = 0;
        kblk::bio* b = bios_[idx];
        if (backing == nullptr || b == nullptr) return;
        const kblk::op o = b->operation();
        if (o != kblk::op::read && o != kblk::op::write) return;
        const uint64_t lbs = lim.logical_block_size;
        if (lbs == 0 || p->count == 0) return;
        const uint64_t disk_byte_off = p->lba * lbs;
        const uint64_t bytes = static_cast<uint64_t>(p->count) * lbs;
        const uint64_t window_byte_off = (p->lba - b->disk_lba()) * lbs;
        if (disk_byte_off > backing_bytes ||
            bytes > backing_bytes - disk_byte_off ||
            window_byte_off > b->buffer().size ||
            bytes > b->buffer().size - window_byte_off)
            return;
        void* host = reinterpret_cast<void*>(
            static_cast<uintptr_t>(b->buffer().pbase + window_byte_off));
        if (o == kblk::op::read)
            std::memcpy(host, backing + disk_byte_off, static_cast<size_t>(bytes));
        else
            std::memcpy(backing + disk_byte_off, host, static_cast<size_t>(bytes));
    }
};

} // namespace kblk_test
