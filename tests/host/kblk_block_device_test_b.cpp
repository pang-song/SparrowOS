/**
 * kblk_block_device_test_b.cpp — 块层宿主单测（后半）
 * 覆盖：②空操作 ⑤fail-fast ⑥full 背压 ⑦not_ready ⑧窗口三态 ⑩语法糖 ⑪自动 submit。
 * 前半（new/delete、CHECK、big_buf、main）在 kblk_block_device_test.cpp。
 */
#include "block_device.hpp"
#include "kblk_fake_disk.h"
#include <cstdio>

using kblk::bio;
using kblk::block_device;
using kblk::op;
using kblk::status;
using kblk_test::fake_gendisk;
kblk::pbuf_t big_buf(); // 前半 TU 提供（16MB、4096 对齐）

static int b_fail = 0;
#define CHECK(cond) \
    do { if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); b_fail++; } } while (0)
// ── ② read count==0 → 0 片、submit ok、驱动 0 条命令 ─────────────────────
static void test_count_zero_read() {
    fake_gendisk d;
    d.lim.logical_block_size = 512;
    d.lim.max_hw_bytes = 2u << 20;
    d.cap = 1024;
    block_device dev;
    CHECK(d.open_window(dev, 0, d.cap, "w") == status::ok);
    bio b(dev, op::read, 0, 0, big_buf());
    CHECK(b.submit() == status::ok);
    CHECK(b.piece_count() == 0);
    CHECK(d.issued_cnt == 0);
    CHECK(b.wait() == status::ok);
    CHECK(d.issued_cnt == 0);
    CHECK(b.state() == kblk::bio_state::drained);
}

// ── ⑤ fail-fast：出错后不再投新片（已在飞的照常排干）────────────────────
static void test_fail_fast() {
    fake_gendisk d;
    d.lim.logical_block_size = 512;
    d.lim.max_hw_bytes = 2u << 20;
    d.cap = 1u << 20;
    block_device dev;
    CHECK(d.open_window(dev, 0, d.cap, "w") == status::ok);
    d.set_fail(1, status::io_error, 0x1111); // 第 2 片结案即错（立即结案）
    bio b(dev, op::read, 0, 8 * 4096, big_buf()); // 8 片
    CHECK(b.submit() == status::io_error);
    CHECK(d.issued_cnt == 2); // 只投了第 1、2 片
    CHECK(b.result() == status::io_error);
    CHECK(b.wait() == status::io_error); // 排干不补投
    CHECK(d.issued_cnt == 2);
}

// ── ⑥ full 背压：连返两次 full 再 ok → 全部片最终投出 ────────────────────
static void test_full_backpressure() {
    fake_gendisk d;
    d.lim.logical_block_size = 512;
    d.lim.max_hw_bytes = 2u << 20;
    d.cap = 1u << 20;
    block_device dev;
    CHECK(d.open_window(dev, 0, d.cap, "w") == status::ok);
    d.hold = true;                        // 完成只由 wait_one 驱动
    d.full_on[0] = 2;
    d.full_on[1] = 3;
    d.full_n = 2;                         // 第 2、3 次投递返回 full
    d.spurious_wake = 1;                  // 第一次 wait_one 伪唤醒
    bio b(dev, op::read, 0, 4 * 4096, big_buf()); // 4 片
    CHECK(b.submit() == status::ok);
    CHECK(d.full_seen == 2);
    CHECK(d.issued_cnt == 4);             // 全部片最终投出
    CHECK(b.wait() == status::ok);
    CHECK(d.wait_calls >= 3);             // 背压睡 + 伪唤醒 + 排干睡
}

// ── ⑦ logical_block_size == 0 → not_ready，且一片都没投 ──────────────────
static void test_lbs_zero() {
    fake_gendisk d;
    d.lim.logical_block_size = 0; // limits 未填
    d.lim.max_hw_bytes = 2u << 20;
    d.cap = 1024;
    block_device dev;
    CHECK(d.open_window(dev, 0, d.cap, "w") == status::ok);
    bio b(dev, op::read, 0, 1, big_buf());
    CHECK(b.submit() == status::not_ready);
    CHECK(b.piece_count() == 0);
    CHECK(d.issued_cnt == 0);
    CHECK(b.result() == status::not_ready);
    CHECK(b.wait() == status::not_ready); // fresh → 自动 submit → 同错
    CHECK(d.issued_cnt == 0);
}

// ── ⑧ open_window 三态：ok / 越界 out_of_range / nr==0 → bad_param ───────
static void test_open_window() {
    fake_gendisk d;
    d.lim.logical_block_size = 512;
    d.cap = 1000;
    block_device w1, w2, w3;
    CHECK(d.open_window(w1, 0, 1000, "w1") == status::ok);
    CHECK(w1.bound() && w1.start_lba() == 0 && w1.nr_lbas() == 1000);
    CHECK(d.open_window(w2, 500, 501, "w2") == status::out_of_range);
    CHECK(!w2.bound()); // 失败不写 out
    CHECK(d.open_window(w3, 0, 0, "w3") == status::bad_param);
    CHECK(!w3.bound());
}

// ── ⑩ read 语法糖：经 fake 驱动返回 ok（顺带验坐标平移 lba+start）────────
static void test_read_sugar() {
    fake_gendisk d;
    d.lim.logical_block_size = 512;
    d.lim.dma_alignment = 4096;
    d.lim.max_hw_bytes = 2u << 20;
    d.cap = 1u << 20;
    block_device dev;
    CHECK(d.open_window(dev, 100, 1024, "part") == status::ok); // 窗口起点 100
    CHECK(dev.read(5, 2, big_buf()) == status::ok);
    CHECK(d.issued_cnt == 1);
    if (d.issued_cnt == 1) {
        CHECK(d.snap[0].lba == 105); // 窗口 5 → 盘 105
        CHECK(d.snap[0].count == 2);
    }
}

// ── ⑪ wait() 在 fresh bio 上自动 submit ───────────────────────────────────
static void test_wait_auto_submit() {
    fake_gendisk d;
    d.lim.logical_block_size = 512;
    d.lim.max_hw_bytes = 2u << 20;
    d.cap = 1u << 20;
    block_device dev;
    CHECK(d.open_window(dev, 0, d.cap, "w") == status::ok);
    bio b(dev, op::read, 0, 4, big_buf()); // fresh，从未 submit
    CHECK(b.state() == kblk::bio_state::fresh);
    CHECK(b.wait() == status::ok);
    CHECK(b.state() == kblk::bio_state::drained);
    CHECK(b.piece_count() == 1);
    CHECK(d.issued_cnt == 1);
    CHECK(b.result() == status::ok);
}

int run_part_b() {
    test_count_zero_read();
    test_fail_fast();
    test_full_backpressure();
    test_lbs_zero();
    test_open_window();
    test_read_sugar();
    test_wait_auto_submit();
    return b_fail;
}
