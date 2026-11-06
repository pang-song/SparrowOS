/**
 * kblk_block_device_test.cpp — 块层宿主单测（前半）
 * 被测：src/block/*.cpp 全链真实源（零驱动依赖，与 kernel.elf 同一份代码）。
 * 覆盖：①片数 ③flush 单片 ④首错保留 ⑨bio 不可拷贝。
 * 后半（②空操作 ⑤fail-fast ⑥背压 ⑦not_ready ⑧窗口 ⑩语法糖 ⑪自动
 * submit）在 kblk_block_device_test_b.cpp。失败打印 FAIL 行，退出码非零。
 */
#include "block_device.hpp"
#include "kblk_fake_disk.h"
#include <cstdint>
#include <cstdio>
#include <cstdlib>

// 单测自带 operator new/delete（照 test_kpoolmemmgr/test_main.cpp）：
// 被测的片数组走 new/delete，宿主链接必须有定义。
void* operator new(size_t sz) { return malloc(sz); }
void* operator new[](size_t sz) { return malloc(sz); }
void operator delete(void* p) noexcept { free(p); }
void operator delete(void* p, size_t) noexcept { free(p); }
void operator delete[](void* p) noexcept { free(p); }
void operator delete[](void* p, size_t) noexcept { free(p); }

// 覆盖点 ⑨：bio 不可拷贝（片数组指回自身，拷贝即野指针）
static_assert(!__is_constructible(kblk::bio, const kblk::bio&),
              "bio must not be copy-constructible");

using kblk::bio;
using kblk::block_device;
using kblk::op;
using kblk::status;
using kblk_test::fake_gendisk;

static int g_fail = 0;
#define CHECK(cond)                                                \
    do {                                                           \
        if (!(cond)) {                                             \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            g_fail++;                                              \
        }                                                          \
    } while (0)

// 16MB、4096 对齐的假 DMA 缓冲（pbase 用宿主地址，fake 不真 DMA）
alignas(4096) static unsigned char g_buf[16u << 20];
kblk::pbuf_t big_buf() { return {(uint64_t)(uintptr_t)g_buf, sizeof(g_buf)}; }

int run_part_b(); // 后半（另一 TU）

// ── 覆盖点 ①：片数 1MB/2MB=1 片；8MB/2MB=4 片；dma_alignment 取整 ──────
static void test_split_counts() {
    fake_gendisk d;
    d.lim.logical_block_size = 512;
    d.lim.max_hw_bytes = 2u << 20; // 2MB → 4096 块/片
    d.cap = 1u << 20;
    block_device dev;
    CHECK(d.open_window(dev, 0, d.cap, "w") == status::ok);
    kblk::pbuf_t buf = big_buf();

    bio b1(dev, op::read, 0, 2048, buf); // 1MB → 1 片
    CHECK(b1.submit() == status::ok);
    CHECK(b1.piece_count() == 1);
    CHECK(b1.pieces() == nullptr); // 单片内联，零分配
    CHECK(b1.wait() == status::ok);

    bio b2(dev, op::read, 0, 16384, buf); // 8MB → 4 片
    CHECK(b2.submit() == status::ok);
    CHECK(b2.piece_count() == 4);
    CHECK(b2.pieces() != nullptr);
    for (int i = 0; i < 4; i++) {
        CHECK(b2.pieces()[i].count == 4096);
        CHECK(b2.pieces()[i].lba == (uint64_t)i * 4096);
    }
    CHECK(b2.wait() == status::ok);

    // dma_alignment=4096 > lbs：max_blocks 2049 向下取整到 8 的整数倍 → 2048
    d.lim.dma_alignment = 4096;
    d.lim.max_hw_bytes = (1u << 20) + 512; // 2049 块上限
    bio b3(dev, op::read, 0, 2049, buf);   // → 2 片（2048 + 1）
    CHECK(b3.submit() == status::ok);
    CHECK(b3.piece_count() == 2);
    if (b3.pieces()) {
        CHECK(b3.pieces()[0].count == 2048);
        CHECK(b3.pieces()[1].count == 1);
    }
    CHECK(b3.wait() == status::ok);
}

// ── 覆盖点 ③：flush → 恰好 1 片、count==0 ────────────────────────────────
static void test_flush_single_piece() {
    fake_gendisk d;
    d.lim.logical_block_size = 512;
    d.lim.max_hw_bytes = 2u << 20;
    d.cap = 1024;
    block_device dev;
    CHECK(d.open_window(dev, 0, d.cap, "w") == status::ok);
    bio b(dev, op::flush, 0, 0);
    CHECK(b.submit() == status::ok);
    CHECK(b.piece_count() == 1);
    CHECK(b.pieces() == nullptr); // 单片内联
    CHECK(d.issued_cnt == 1);
    if (d.issued_cnt == 1) CHECK(d.snap[0].count == 0);
    CHECK(b.wait() == status::ok);
    CHECK(d.issued_cnt == 1); // 不多投
}

// ── 覆盖点 ④：首错保留 —— 第 2、5 片都失败，result() 是第 2 片的错 ──────
static void test_first_error_wins() {
    fake_gendisk d;
    d.lim.logical_block_size = 512;
    d.lim.max_hw_bytes = 2u << 20;
    d.cap = 1u << 20;
    block_device dev;
    CHECK(d.open_window(dev, 0, d.cap, "w") == status::ok);
    d.hold = true; // 推迟完成：submit 只管投，6 片全投出
    bio b(dev, op::read, 0, 6 * 4096, big_buf());
    CHECK(b.submit() == status::ok);
    CHECK(d.issued_cnt == 6);
    d.set_fail(1, status::io_error, 0x2222);    // 第 2 片
    d.set_fail(4, status::unsupported, 0x5555); // 第 5 片
    d.hold = false; // 放行：wait 排干时按片序结案
    CHECK(b.wait() == status::io_error);
    CHECK(b.result() == status::io_error);
    if (b.pieces()) {
        CHECK(b.pieces()[1].st == status::io_error);
        CHECK(b.pieces()[1].detail == 0x2222); // 第 2 片的错被保留
        CHECK(b.pieces()[4].st == status::unsupported);
        CHECK(b.pieces()[4].detail == 0x5555); // 第 5 片也失败了
    } else {
        CHECK(false);
    }
}

int main() {
    test_split_counts();
    test_flush_single_piece();
    test_first_error_wins();
    g_fail += run_part_b(); // 后半：②⑤⑥⑦⑧⑩⑪
    if (g_fail == 0) {
        printf("PASS kblk_block_device_test (11 groups)\n");
        return 0;
    }
    printf("FAIL kblk_block_device_test: %d checks failed\n", g_fail);
    return 1;
}
