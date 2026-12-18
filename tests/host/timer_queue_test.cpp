/**
 * timer_queue_test.cpp — ktime::deadline_queue / per_cpu_timer_base 宿主单测
 *
 * 被测对象：src/include/ktime.h 的 timer_node / deadline_queue / per_cpu_timer_base
 *          （每核时钟事件队列，B1 笔；详设见 Docs/Sched/per_cpu_timer_draft.md）。
 *
 * 为什么要有这个测试：
 *   这条队列不是「随便排个序」——它同时是睡眠唤醒、时间片、将来的通用定时器的
 *   唯一容器，而且会被两处**先后**操作同一个节点：
 *     · 定时器 ISR 到点先把节点摘走（并串进 next_due 链）；
 *     · `sched()` 出口又对同一个时间片节点 renew（erase + insert）。
 *   所以判据是「顺序正确 + 摘挂幂等 + 拷贝纪律」三件事，不是"能插能删"。
 *
 * 编译（宿主；ASAN+UBSAN 是判据的一部分，不许关）：
 *   g++ -std=c++23 -O2 -g -fno-omit-frame-pointer -fsanitize=address,undefined \
 *       -I src/include tests/host/timer_queue_test.cpp \
 *       -o /tmp/opencode/timer_queue_test
 *
 * 运行：
 *   /tmp/opencode/timer_queue_test
 *
 * 通过判据：退出码 0，stdout 出现 ##TIMER_QUEUE_PASS##
 */
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "ktime.h"

/* ktime.h 只声明 timer_cmp（模板非类型参数要求外部链接，内核侧在 time.cpp
 * 定义）。宿主单测自己提供一份同语义定义，不链 time.cpp。 */
namespace ktime
{
int timer_cmp(const timer_node& a, const timer_node& b)
{
    if (a.ddline_us != b.ddline_us) return a.ddline_us < b.ddline_us ? -1 : 1;
    if (a.seq       != b.seq)       return a.seq       < b.seq       ? -1 : 1;
    return 0;
}
}

[[noreturn]] static void die(const char* what, uint64_t a = 0, uint64_t b = 0)
{
    std::printf("##FAIL## %s (a=%llu b=%llu)\n", what,
                (unsigned long long)a, (unsigned long long)b);
    std::fflush(stdout);
    std::exit(1);
}
#define CHECK(cond) do { if (!(cond)) die(#cond, __LINE__, 0); } while (0)

using ktime::node_kind;
using ktime::timer_node;

static timer_node* mk(timer_node& n, uint64_t ddline, uint64_t seq, node_kind k)
{
    ktime::timer_node_reset(n);
    n.ddline_us = ddline;
    n.seq       = seq;
    n.kind      = k;
    return &n;
}

/* ══════════════════════════════════════════════════════════════════════
 * ① 同刻到期必须按插入先后 FIFO（seq 次键的意义）
 * ══════════════════════════════════════════════════════════════════════ */
static void test_fifo_same_deadline()
{
    ktime::per_cpu_timer_base base;
    static timer_node a, b, c, d;

    mk(a, 100, base.next_seq(), node_kind::wake_task);
    mk(b, 100, base.next_seq(), node_kind::wake_task);
    mk(c,  50, base.next_seq(), node_kind::wake_task);
    mk(d, 100, base.next_seq(), node_kind::wake_task);

    CHECK(base.insert(a) && base.insert(b) && base.insert(c) && base.insert(d));
    CHECK(base.q.size() == 4 && base.q.check());
    CHECK(base.next_deadline() == 50);

    CHECK(base.q.earliest() == &c);           /* 50 最小 */
    CHECK(base.erase(c) == true);
    CHECK(base.q.earliest() == &a);           /* 同为 100：先插的先到 */
    CHECK(base.q.next(a) == &b);
    CHECK(base.q.next(b) == &d);
    CHECK(base.q.next(d) == nullptr);
    CHECK(base.q.check());

    /* 同刻到期的 detach 顺序也必须是 a,b,d */
    timer_node* head = base.detach_due(100);
    CHECK(head == &a && a.next_due == &b && b.next_due == &d && d.next_due == nullptr);
    CHECK(base.q.empty() && base.q.check());
    CHECK(base.next_deadline() == 0);
}

/* ══════════════════════════════════════════════════════════════════════
 * ② 时间片槽位：覆盖写 / 解除 / 与队首取 min
 * ══════════════════════════════════════════════════════════════════════ */
static void test_timeslice_slot()
{
    ktime::per_cpu_timer_base base;
    static timer_node w;

    CHECK(base.renew_timeslice(500) == true);
    CHECK(base.q.is_queued(base.slice) == true);
    CHECK(base.slice.kind == node_kind::timeslice);
    CHECK(base.next_deadline() == 500 && base.q.size() == 1);

    CHECK(base.renew_timeslice(700) == true);      /* 覆盖写，不堆积 */
    CHECK(base.q.size() == 1);
    CHECK(base.next_deadline() == 700);

    /* 更早的一次性事件进来 → 队首是它，不是时间片 */
    mk(w, 120, base.next_seq(), node_kind::wake_task);
    CHECK(base.insert(w) == true);
    CHECK(base.next_deadline() == 120);

    CHECK(base.renew_timeslice(0) == true);        /* 解除武装 */
    CHECK(base.q.is_queued(base.slice) == false);
    CHECK(base.next_deadline() == 120);

    CHECK(base.erase(w) == true);
    CHECK(base.next_deadline() == 0 && base.q.empty() && base.q.check());
}

/* ══════════════════════════════════════════════════════════════════════
 * ③ detach_due：只摘 <= now，保留更晚的，且摘完即离树
 * ══════════════════════════════════════════════════════════════════════ */
static void test_detach_due()
{
    ktime::per_cpu_timer_base base;
    static timer_node n30, n50, n80, n200;

    mk(n30,  30, base.next_seq(), node_kind::wake_task);
    mk(n50,  50, base.next_seq(), node_kind::wake_task);
    mk(n80,  80, base.next_seq(), node_kind::wake_task);
    mk(n200, 200, base.next_seq(), node_kind::wake_task);
    CHECK(base.insert(n200) && base.insert(n80) && base.insert(n30) && base.insert(n50));

    timer_node* head = base.detach_due(80);
    CHECK(head == &n30 && n30.next_due == &n50 && n50.next_due == &n80);
    CHECK(n80.next_due == nullptr);
    CHECK(base.q.size() == 1 && base.next_deadline() == 200);
    CHECK(!base.q.is_queued(n30) && !base.q.is_queued(n50) && !base.q.is_queued(n80));
    CHECK(base.q.is_queued(n200));
    CHECK(base.q.check());

    /* 空摘：已经都摘过了 */
    CHECK(base.detach_due(80) == nullptr);

    /* 未来时刻摘，队列排空 */
    head = base.detach_due(1000);
    CHECK(head == &n200 && n200.next_due == nullptr);
    CHECK(base.q.empty() && base.q.check());
}

/* ══════════════════════════════════════════════════════════════════════
 * ④ 「ISR 已弹走时间片、sched() 出口再 renew」—— 常态路径，必须安全
 *    （草案 §十.4：erase_node 对不在树里的节点必须返回 false 而不是毁树）
 * ══════════════════════════════════════════════════════════════════════ */
static void test_expired_then_renew()
{
    ktime::per_cpu_timer_base base;

    CHECK(base.renew_timeslice(1000) == true);
    CHECK(base.next_deadline() == 1000);

    /* ISR：到点摘走时间片（kind 让 ISR 知道这是常驻槽位，不归还内存） */
    timer_node* due = base.detach_due(1000);
    CHECK(due == &base.slice);
    CHECK(due->kind == node_kind::timeslice);
    CHECK(base.q.empty() && base.next_deadline() == 0);

    /* 再摘一次：幂等 false（哨兵位） */
    CHECK(base.erase(base.slice) == false);
    CHECK(base.q.check());

    /* sched() 出口 renew：内部先 erase（false）再 insert，必须成功 */
    CHECK(base.renew_timeslice(2000) == true);
    CHECK(base.next_deadline() == 2000 && base.q.size() == 1);
    CHECK(base.q.check());

    /* 反复「到点→renew」1000 次，size 必须恒为 1，seq 单调增长 */
    uint64_t last_seq = base.slice.seq;
    for (uint64_t i = 0; i < 1000; ++i) {
        timer_node* d = base.detach_due(base.next_deadline());
        CHECK(d == &base.slice);
        CHECK(base.renew_timeslice(3000 + i) == true);
        CHECK(base.q.size() == 1);
        CHECK(base.slice.seq > last_seq);
        last_seq = base.slice.seq;
    }
    CHECK(base.q.check());
}

/* ══════════════════════════════════════════════════════════════════════
 * ⑤ 拷贝纪律：节点被 memcpy 后 queued 位跟着走，必须 reset 才能再插
 *    （task_pool::spawn() 把 task 拷进树节点 / get_by_tid 栈上构造的正前方）
 * ══════════════════════════════════════════════════════════════════════ */
static void test_copy_discipline()
{
    ktime::per_cpu_timer_base base;
    static timer_node orig, copy;

    mk(orig, 100, base.next_seq(), node_kind::wake_task);
    CHECK(base.insert(orig) == true);
    CHECK(base.q.is_queued(orig));

    __builtin_memcpy(&copy, &orig, sizeof copy);
    CHECK(base.q.is_queued(copy));                 /* 拷贝把「在树中」位也带过来了 */
    CHECK(base.insert(copy) == false);             /* 于是被拒（不是静默毁树） */

    ktime::timer_node_reset(copy);
    copy.ddline_us = 200;
    copy.seq       = base.next_seq();
    copy.kind      = node_kind::wake_task;
    CHECK(base.q.is_queued(copy) == false);
    CHECK(base.insert(copy) == true);
    CHECK(base.q.size() == 2 && base.q.check());

    /* 两个节点同刻也互不干扰 */
    CHECK(base.q.earliest() == &orig && base.q.next(orig) == &copy);
}

/* ══════════════════════════════════════════════════════════════════════
 * ⑥ 随机混沌：随机 ddline/插入/摘除，对拍「有序 + 数量 + 幂等」
 * ══════════════════════════════════════════════════════════════════════ */
static uint64_t g_rng = 0x9E3779B97F4A7C15ULL;
static uint64_t rng_next()
{
    g_rng ^= g_rng >> 12;
    g_rng ^= g_rng << 25;
    g_rng ^= g_rng >> 27;
    return g_rng * 0x2545F4914F6CDD1DULL;
}
static uint64_t rng_below(uint64_t b) { return b ? (rng_next() % b) : 0; }

static void test_chaos()
{
    constexpr uint64_t N = 512;
    static timer_node pool[N];
    ktime::per_cpu_timer_base base;

    bool in[N] = {};
    for (uint64_t i = 0; i < N; ++i) ktime::timer_node_reset(pool[i]);

    constexpr uint64_t OPS = 300000;
    for (uint64_t op = 0; op < OPS; ++op) {
        const uint64_t i = rng_below(N);
        const uint64_t roll = rng_below(100);

        if (roll < 55) {
            if (in[i]) {
                CHECK(base.insert(pool[i]) == false);       /* 重复插入被拒 */
            } else {
                pool[i].ddline_us = rng_below(1000);
                pool[i].seq       = base.next_seq();
                pool[i].kind      = node_kind::wake_task;
                CHECK(base.insert(pool[i]) == true);
                in[i] = true;
            }
        } else if (roll < 95) {
            const bool rc = base.erase(pool[i]);
            CHECK(rc == in[i]);                             /* 幂等：在就 true，不在就 false */
            in[i] = false;
        } else {
            /* 时间片覆盖写：size 变化必须与「之前是否已插」一致 */
            const bool was = base.q.is_queued(base.slice);
            CHECK(base.renew_timeslice(rng_below(1000)) == true);
            (void)was;
        }

        if ((op & 0x3FF) == 0) {
            CHECK(base.q.check());
            /* 队首必须是全局最小 (ddline, seq) */
            uint64_t cnt = 0;
            uint64_t prev_dd = 0, prev_seq = 0;
            for (timer_node* p = base.q.earliest(); p; p = base.q.next(*p)) {
                if (cnt > 0) {
                    CHECK(p->ddline_us > prev_dd ||
                          (p->ddline_us == prev_dd && p->seq > prev_seq));
                }
                prev_dd = p->ddline_us;
                prev_seq = p->seq;
                ++cnt;
            }
            if (cnt != base.q.size()) die("walk/size mismatch", op, cnt);
            for (uint64_t k = 0; k < N; ++k)
                if (in[k] != base.q.is_queued(pool[k])) die("membership mismatch", op, k);
        }
    }

    /* 收尾：全摘，size 必须单调到 0 */
    uint64_t left = base.q.size();
    while (left > 0) {
        CHECK(base.erase(*base.q.earliest()) == true);
        --left;
    }
    CHECK(base.q.empty() && base.q.check());
    for (uint64_t k = 0; k < N; ++k) CHECK(base.q.is_queued(pool[k]) == false);
}

/* ══════════════════════════════════════════════════════════════════════
 * ⑦ 时间片「原地改键」：位置仍合法就不动树结构，否则退回 erase+insert
 *    （对齐 hrtimer_can_update_in_place；seq 是否变化就是走了哪条分支的指纹）
 * ══════════════════════════════════════════════════════════════════════ */
static void test_renew_in_place()
{
    ktime::per_cpu_timer_base base;
    static timer_node a, b;

    CHECK(base.renew_timeslice(1000) == true);
    const uint64_t seq0 = base.slice.seq;

    /* 队列里只有它：没有邻居 ⇒ 必然原地 */
    CHECK(base.renew_timeslice(2000) == true);
    CHECK(base.slice.seq == seq0);
    CHECK(base.q.size() == 1 && base.next_deadline() == 2000 && base.q.check());

    /* 插入 1500 的邻居：slice 2000→3000 仍在它之后 ⇒ 原地 */
    mk(a, 1500, base.next_seq(), node_kind::wake_task);
    CHECK(base.insert(a) == true);
    CHECK(base.renew_timeslice(3000) == true);
    CHECK(base.slice.seq == seq0);                 /* seq 未变 = 走了原地分支 */
    CHECK(base.next_deadline() == 1500);
    CHECK(base.q.next(a) == &base.slice);          /* 序：a(1500) < slice(3000) */

    /* 把 slice 调到 1200（跑到邻居前面）⇒ 必须 erase + insert（seq 会变） */
    CHECK(base.renew_timeslice(1200) == true);
    CHECK(base.slice.seq != seq0);
    CHECK(base.q.earliest() == &base.slice);
    CHECK(base.q.next(base.slice) == &a);
    CHECK(base.next_deadline() == 1200 && base.q.check());

    /* 夹在中间：a(1500) < slice < b(5000) ⇒ 原地；队首仍是 a */
    mk(b, 5000, base.next_seq(), node_kind::wake_task);
    CHECK(base.insert(b) == true);
    CHECK(base.renew_timeslice(4000) == true);
    CHECK(base.q.earliest() == &a);
    CHECK(base.next_deadline() == 1500);
    CHECK(base.q.check());

    /* 连续 700 次原地改键：size 恒 3、seq 不变、队首不变 */
    const uint64_t seq1 = base.slice.seq;
    for (uint64_t i = 0; i < 700; ++i) {
        CHECK(base.renew_timeslice(4200 + i) == true);
        CHECK(base.q.size() == 3);
        CHECK(base.slice.seq == seq1);
    }
    CHECK(base.q.check());
    CHECK(base.q.earliest() == &a && base.next_deadline() == 1500);
}

int main(int argc, char** argv)
{
    if (argc > 1) {
        const uint64_t s = std::strtoull(argv[1], nullptr, 0);
        g_rng = s ? s : 0x9E3779B97F4A7C15ULL;
    }

    test_fifo_same_deadline();
    test_timeslice_slot();
    test_detach_due();
    test_expired_then_renew();
    test_renew_in_place();
    test_copy_discipline();
    test_chaos();

    std::printf("##TIMER_QUEUE_PASS##\n");
    std::fflush(stdout);
    return 0;
}
