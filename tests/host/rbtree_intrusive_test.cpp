/**
 * rbtree_intrusive_test.cpp — Ktemplats::RBTreeIntrusive 宿主单测 + 百万级随机混沌
 *
 * 被测对象：src/include/lib/Ktemplats.h 的 RBIntrusiveNode / RBTreeIntrusive
 *   （侵入式、零分配、bool 返回值；主/从双树同挂是它的核心用途）。
 *
 * 为什么要有这个测试：
 *   红黑树的 bug 只在「删除的四种 case × 镜像 × 双黑修复」交叉处出现，
 *   随机小规模测不出来（错误常常只表现为"红黑不变量慢慢坏掉"而不是立即崩）。
 *   所以判据分三层：
 *     ① 边界单测（空树 / 单点 / 顺序 / 逆序 / 删根 / 重复键 / 边界 bound）；
 *     ② 双挂单测（一条元素同时挂两棵树，主从摘挂顺序）；
 *     ③ **百万次随机增删混沌**（std::set 做 oracle，逐 op 对账 + 周期性全树自检
 *        + 全量中序对拍 + 排空后边界检查）。
 *   通过才算这轮轮子移植成功。
 *
 * 编译（宿主；ASAN+UBSAN 是判据的一部分，不许关）：
 *   g++ -std=c++23 -O2 -g -fno-omit-frame-pointer -fsanitize=address,undefined \
 *       -I src/include tests/host/rbtree_intrusive_test.cpp \
 *       -o /tmp/opencode/rbtree_intrusive_test
 *
 * 运行：
 *   /tmp/opencode/rbtree_intrusive_test [seed]
 *
 * 通过判据：退出码 0，stdout 出现
 *   ##RBTREE_UNIT_PASS## ##RBTREE_SENTINEL_PASS## ##RBTREE_INPLACE_PASS##
 *   ##RBTREE_DUAL_PASS##
 *   ##RBTREE_CHAOS_PASS## ops=1000000
 */
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <set>
#include <utility>
#include <vector>

#include "lib/Ktemplats.h"

/* ══════════════════════════════════════════════════════════════════════
 * 失败即死：测试里不玩"收集错误继续跑"，第一处不符合判据就打印并退出。
 * ══════════════════════════════════════════════════════════════════════ */
[[noreturn]] static void die(const char* what, uint64_t a = 0, uint64_t b = 0)
{
    std::printf("##FAIL## %s (a=%llu b=%llu)\n", what,
                (unsigned long long)a, (unsigned long long)b);
    std::fflush(stdout);
    std::exit(1);
}
#define CHECK(cond) do { if (!(cond)) die(#cond, __LINE__, 0); } while (0)

/* ══════════════════════════════════════════════════════════════════════
 * 被测元素（单树）
 * ══════════════════════════════════════════════════════════════════════ */
struct rec {
    uint64_t key;
    uint32_t pos;   /* live 向量里的下标（混沌阶段随机删用） */
    uint32_t pad;
    Ktemplats::RBIntrusiveNode node;
};

struct rec_hooks {
    static Ktemplats::RBIntrusiveNode& node(rec& r) { return r.node; }
    static rec& owner(Ktemplats::RBIntrusiveNode& n)
    {
        return *reinterpret_cast<rec*>(reinterpret_cast<char*>(&n) - offsetof(rec, node));
    }
};

static int rec_cmp(const rec& a, const rec& b)
{
    return (a.key < b.key) ? -1 : (a.key > b.key) ? 1 : 0;
}

using tree_t = Ktemplats::RBTreeIntrusive<rec, rec_hooks, rec_cmp>;

/* ══════════════════════════════════════════════════════════════════════
 * 被测元素（双挂：主树 by base / 从树 by (len,base)）—— 对位 fr 主从树
 * ══════════════════════════════════════════════════════════════════════ */
struct run2 {
    uint64_t base;
    uint64_t len;
    Ktemplats::RBIntrusiveNode by_base;
    Ktemplats::RBIntrusiveNode by_size;
};

struct run_base_hooks {
    static Ktemplats::RBIntrusiveNode& node(run2& r) { return r.by_base; }
    static run2& owner(Ktemplats::RBIntrusiveNode& n)
    {
        return *reinterpret_cast<run2*>(reinterpret_cast<char*>(&n) - offsetof(run2, by_base));
    }
};
struct run_size_hooks {
    static Ktemplats::RBIntrusiveNode& node(run2& r) { return r.by_size; }
    static run2& owner(Ktemplats::RBIntrusiveNode& n)
    {
        return *reinterpret_cast<run2*>(reinterpret_cast<char*>(&n) - offsetof(run2, by_size));
    }
};

static int run_base_cmp(const run2& a, const run2& b)
{
    return (a.base < b.base) ? -1 : (a.base > b.base) ? 1 : 0;
}
static int run_size_cmp(const run2& a, const run2& b)
{
    if (a.len != b.len) return (a.len < b.len) ? -1 : 1;
    return (a.base < b.base) ? -1 : (a.base > b.base) ? 1 : 0;
}

using pos_tree_t = Ktemplats::RBTreeIntrusive<run2, run_base_hooks, run_base_cmp>;
using size_tree_t = Ktemplats::RBTreeIntrusive<run2, run_size_hooks, run_size_cmp>;

/* ══════════════════════════════════════════════════════════════════════
 * 确定性 RNG（xorshift64*）：同 seed 必复现，便于失败后重放
 * ══════════════════════════════════════════════════════════════════════ */
static uint64_t g_rng = 0x9E3779B97F4A7C15ULL;

static void rng_seed(uint64_t seed)
{
    g_rng = seed ? seed : 0x9E3779B97F4A7C15ULL;
}
static uint64_t rng_next()
{
    g_rng ^= g_rng >> 12;
    g_rng ^= g_rng << 25;
    g_rng ^= g_rng >> 27;
    return g_rng * 0x2545F4914F6CDD1DULL;
}
static uint64_t rng_below(uint64_t bound) { return bound ? (rng_next() % bound) : 0; }

/* ══════════════════════════════════════════════════════════════════════
 * ① 边界单测
 * ══════════════════════════════════════════════════════════════════════ */
static void test_unit()
{
    /* ── 空树：一切查找返 nullptr，erase 返 false，check 通过 ── */
    {
        tree_t t;
        CHECK(t.empty());
        CHECK(t.size() == 0);
        CHECK(t.first() == nullptr);
        CHECK(t.last() == nullptr);
        CHECK(t.find(rec{1, 0, 0, {}}) == nullptr);
        CHECK(t.lower_bound(rec{0, 0, 0, {}}) == nullptr);
        CHECK(t.upper_bound(rec{0, 0, 0, {}}) == nullptr);
        CHECK(t.check());
        rec r{7, 0, 0, {}};
        CHECK(t.erase(r) == false);
        CHECK(t.check());
    }

    /* ── 单点：first==last==it，next/prev 到头，重复插入被拒 ── */
    {
        tree_t t;
        rec a{42, 0, 0, {}};
        CHECK(t.insert(a) == true);
        CHECK(t.insert(a) == false);          /* 等键：树不动 */
        CHECK(t.size() == 1);
        CHECK(t.first() == &a);
        CHECK(t.last() == &a);
        CHECK(t.next(a) == nullptr);
        CHECK(t.prev(a) == nullptr);
        CHECK(t.lower_bound(rec{42, 0, 0, {}}) == &a);
        CHECK(t.upper_bound(rec{42, 0, 0, {}}) == nullptr);
        CHECK(t.lower_bound(rec{43, 0, 0, {}}) == nullptr);
        CHECK(t.upper_bound(rec{41, 0, 0, {}}) == &a);
        CHECK(t.check());

        /* 摘根：树空、节点可立即复用 */
        CHECK(t.erase(a) == true);
        CHECK(t.erase(a) == false);
        CHECK(t.empty() && t.size() == 0 && t.check());
        CHECK(t.insert(a) == true);            /* 复用同一节点再插一次 */
        CHECK(t.size() == 1 && t.check());
    }

    /* ── 顺序 1000 条：bound 边界 + 隔一个删一个 + 全序对拍 ── */
    {
        constexpr uint64_t N = 1000;
        static rec pool[N];
        tree_t t;
        for (uint64_t i = 0; i < N; ++i) {
            pool[i] = rec{i, 0, 0, {}};
            CHECK(t.insert(pool[i]) == true);
            CHECK(t.upper_bound(pool[i]) == nullptr);
            CHECK(t.lower_bound(pool[i]) == &pool[i]);
        }
        CHECK(t.size() == N);
        CHECK(t.check());
        CHECK(t.first() == &pool[0]);
        CHECK(t.last() == &pool[N - 1]);

        for (uint64_t i = 0; i < N; i += 2) CHECK(t.erase(pool[i]) == true);
        CHECK(t.size() == N / 2);
        CHECK(t.check());

        /* 中序 = 剩余奇数下标 */
        uint64_t expect = 1;
        for (rec* p = t.first(); p; p = t.next(*p)) {
            CHECK(p->key == expect);
            expect += 2;
        }
        CHECK(expect == N + 1);

        /* 反向遍历回到最小 */
        rec* last = t.last();
        CHECK(last != nullptr && last->key == N - 1);
        uint64_t back = N - 1;
        for (rec* p = last; p; p = t.prev(*p)) {
            CHECK(p->key == back);
            back -= 2;
        }
        CHECK(t.erase(pool[1]) == true);       /* 现在 back 会下溢到 ~0，只验最后一次是否到 1 */
        CHECK(t.check());
    }

    /* ── 逆序插入 + 反复删最小（偏斜形态）── */
    {
        constexpr uint64_t N = 5000;
        static rec pool[N];
        tree_t t;
        for (uint64_t i = N; i-- > 0;) {
            pool[i] = rec{i, 0, 0, {}};
            CHECK(t.insert(pool[i]) == true);
        }
        CHECK(t.check());
        uint64_t expect = 0;
        while (!t.empty()) {
            rec* mn = t.first();
            CHECK(mn != nullptr && mn->key == expect);
            CHECK(t.erase(*mn) == true);
            ++expect;
        }
        CHECK(expect == N && t.check());
    }

    /* ── 两头交替插入 / 中间插入后再顺序排空 ── */
    {
        constexpr uint64_t N = 5000;
        static rec pool[N];
        tree_t t;
        for (uint64_t i = 0; i < N; ++i) {
            const uint64_t idx = (i % 2 == 0) ? (i / 2) : (N - 1 - i / 2);
            pool[idx] = rec{idx, 0, 0, {}};
            CHECK(t.insert(pool[idx]) == true);
        }
        CHECK(t.check() && t.size() == N);
        for (uint64_t i = 0; i < N; ++i) CHECK(t.erase(pool[i]) == true);
        CHECK(t.check() && t.empty());
    }

    /* ── clear：只清根，不回调释放；清后立即复用 ── */
    {
        static rec pool[64];
        tree_t t;
        for (uint64_t i = 0; i < 64; ++i) {
            pool[i] = rec{i, 0, 0, {}};
            CHECK(t.insert(pool[i]) == true);
        }
        t.clear();
        CHECK(t.empty() && t.size() == 0 && t.check());
        CHECK(t.insert(pool[0]) == true && t.size() == 1 && t.check());
    }

    std::printf("##RBTREE_UNIT_PASS##\n");
    std::fflush(stdout);
}

/* ══════════════════════════════════════════════════════════════════════
 * ①b 哨兵位 / 按节点删除（2026-12-06，每核时钟队列 A 笔）
 *
 * 为什么单独测：
 *   定时器路径手里只有 `&timer_node`，必须能「按节点摘」而不查键；而且它会被
 *   两种序列真实击中：
 *     · ISR 已把节点摘走 → `sched()` 出口再 erase 同一节点（幂等，必须 false）；
 *     · 任务被提前唤醒 → 取消一个还在树里的节点（正常 true）。
 *   `erase_node` 若对「不在树里」的节点做 transplant，会静默毁树；
 *   这一组用例就是那条防线。
 * ══════════════════════════════════════════════════════════════════════ */
static void test_sentinel()
{
    /* ── 1. 重复 erase_node 幂等；删根两次也安全 ── */
    {
        tree_t t;
        static rec pool[8];
        for (uint64_t i = 0; i < 8; ++i) {
            pool[i] = rec{i * 10, 0, 0, {}};
            CHECK(t.insert(pool[i]) == true);
            CHECK(t.is_queued(pool[i].node) == true);
        }
        CHECK(t.check());

        CHECK(t.erase_node(pool[3].node) == true);
        CHECK(t.is_queued(pool[3].node) == false);
        CHECK(t.erase_node(pool[3].node) == false);    /* 第二次：false，树不动 */
        CHECK(t.size() == 7 && t.check());

        CHECK(t.erase_node(pool[0].node) == true);     /* 删根（同时是 leftmost） */
        CHECK(t.first() != nullptr && t.first()->key == 10);
        CHECK(t.erase_node(pool[0].node) == false);    /* 再删一次 */
        CHECK(t.check());
    }

    /* ── 2. 对「从未插入」/「已被 clear」的节点 erase_node → false ── */
    {
        tree_t t;
        static rec pool[4];
        for (uint64_t i = 0; i < 4; ++i) pool[i] = rec{i, 0, 0, {}};
        CHECK(t.insert(pool[0]) == true);
        CHECK(t.erase_node(pool[2].node) == false);    /* 没插过 */
        CHECK(t.size() == 1 && t.check());

        t.clear();
        CHECK(t.erase_node(pool[0].node) == false);    /* clear 之后也算不在树中 */
        CHECK(t.check());
    }

    /* ── 3. clear() 清 queued 位：同一批节点可立即重插（含逆序，逼 leftmost 重算）── */
    {
        tree_t t;
        static rec pool[32];
        for (uint64_t i = 0; i < 32; ++i) {
            pool[i] = rec{i, 0, 0, {}};
            CHECK(t.insert(pool[i]) == true);
        }
        t.clear();
        for (uint64_t i = 0; i < 32; ++i) CHECK(t.is_queued(pool[i].node) == false);
        CHECK(t.first() == nullptr && t.check());

        for (uint64_t i = 0; i < 32; ++i) CHECK(t.insert(pool[i]) == true);
        CHECK(t.size() == 32 && t.first() == &pool[0] && t.check());

        for (uint64_t i = 0; i < 32; ++i) CHECK(t.erase_node(pool[i].node) == true);
        CHECK(t.empty() && t.check());

        for (uint64_t i = 32; i-- > 0;) CHECK(t.insert(pool[i]) == true);   /* 逆序 */
        CHECK(t.first() == &pool[0] && t.check());
    }

    /* ── 4. 同一节点重复 insert → false（哨兵位拦在最前面）── */
    {
        tree_t t;
        static rec a{1, 0, 0, {}};
        CHECK(t.insert(a) == true);
        CHECK(t.insert(a) == false);
        CHECK(t.size() == 1 && t.check());
    }

    /* ── 5. 连续删最小 200 次：leftmost 缓存必须每次重算正确 ── */
    {
        constexpr uint64_t N = 200;
        static rec pool[N];
        tree_t t;
        for (uint64_t i = 0; i < N; ++i) {
            pool[i] = rec{N - i, 0, 0, {}};            /* 逆序插入 → 天然偏斜 */
            CHECK(t.insert(pool[i]) == true);
        }
        for (uint64_t k = 0; k < N; ++k) {
            rec* mn = t.first();
            CHECK(mn != nullptr && mn->key == k + 1);
            CHECK(t.erase_node(mn->node) == true);
            if ((k & 31) == 0) CHECK(t.check());
        }
        CHECK(t.empty() && t.check() && t.first() == nullptr && t.last() == nullptr);
    }

    std::printf("##RBTREE_SENTINEL_PASS##\n");
    std::fflush(stdout);
}

/* ══════════════════════════════════════════════════════════════════════
 * ①c 「原地改键」判据（key_fits_in_place，2026-12-07 F 笔）
 *
 * 判据是「新键仍严格落在本节点的中序前驱与后继之间」。这一步只做判定、不代写
 * 键，所以它必须是**纯函数**：判完树一点没动。
 * 对拍方式：std::set 给出真实的 prev/next，与判据逐次比较；判定为真时直接改键
 * 再 check() —— 若 BST 不变量或 leftmost 缓存因此坏掉，check() 会当场抓住。
 * ══════════════════════════════════════════════════════════════════════ */
static void test_inplace()
{
    constexpr uint64_t N = 400;
    static rec pool[N + 1];
    tree_t t;
    std::set<uint64_t> model;

    for (uint64_t i = 0; i < N; ++i) {
        pool[i] = rec{i * 2, 0, 0, {}};
        CHECK(t.insert(pool[i]) == true);
        model.insert(pool[i].key);
    }
    CHECK(t.check() && t.size() == N);

    for (uint64_t it = 0; it < 20000; ++it) {
        rec& r = pool[rng_below(N)];
        auto pos = model.find(r.key);
        CHECK(pos != model.end());

        rec probe = r;
        probe.key = rng_below(N * 3);

        auto nx = std::next(pos);
        auto pv = (pos == model.begin()) ? model.end() : std::prev(pos);
        const bool expect = (pv == model.end() || *pv < probe.key) &&
                            (nx == model.end() || probe.key < *nx);

        /* 判据是纯函数：调用前后树必须一模一样 */
        const size_t before = t.size();
        CHECK(t.key_fits_in_place(r, probe) == expect);
        CHECK(t.size() == before && t.is_queued(r.node));

        if (expect) {
            /* 原地改键：不动树结构，只改键 → 不变量与最左缓存必须仍然自洽 */
            model.erase(r.key);
            r.key = probe.key;
            model.insert(r.key);
            CHECK(t.check());
        }
        if ((it & 0x3FF) == 0) {
            /* 与模型的中序对拍 */
            auto mi = model.begin();
            for (rec* p = t.first(); p; p = t.next(*p)) {
                CHECK(mi != model.end() && p->key == *mi);
                ++mi;
            }
            CHECK(mi == model.end());
        }
    }

    std::printf("##RBTREE_INPLACE_PASS##\n");
    std::fflush(stdout);
}

/* ══════════════════════════════════════════════════════════════════════
 * ② 双挂单测：一条元素同时挂 pos 树与 size 树（fr 主从树的同构）
 *    验证两棵树各自独立正确、摘挂顺序（从先主后 / 主先从后）都不留脏链。
 * ══════════════════════════════════════════════════════════════════════ */
static void test_dual()
{
    constexpr uint64_t N = 2000;
    static run2 pool[N];

    pos_tree_t by_pos;
    size_tree_t by_size;
    std::set<uint64_t> m_pos;
    std::set<std::pair<uint64_t, uint64_t>> m_size;

    auto attach = [&](run2& r) {
        CHECK(by_pos.insert(r) == true);
        CHECK(by_size.insert(r) == true);
        m_pos.insert(r.base);
        m_size.insert({r.len, r.base});
    };
    auto detach_secondary_first = [&](run2& r) {
        CHECK(by_size.erase(r) == true);
        CHECK(by_pos.erase(r) == true);
        m_pos.erase(r.base);
        m_size.erase({r.len, r.base});
    };
    auto detach_primary_first = [&](run2& r) {
        CHECK(by_pos.erase(r) == true);
        CHECK(by_size.erase(r) == true);
        m_pos.erase(r.base);
        m_size.erase({r.len, r.base});
    };

    for (uint64_t i = 0; i < N; ++i) {
        pool[i] = run2{i * 3, (i * 7) % 97 + 1, {}, {}};
        attach(pool[i]);
    }
    CHECK(by_pos.size() == N && by_size.size() == N);
    CHECK(by_pos.check() && by_size.check());

    /* 两棵树的中序各自与 model 对拍 */
    {
        auto ip = m_pos.begin();
        for (run2* p = by_pos.first(); p; p = by_pos.next(*p)) {
            CHECK(ip != m_pos.end() && p->base == *ip);
            ++ip;
        }
        CHECK(ip == m_pos.end());

        auto is = m_size.begin();
        for (run2* p = by_size.first(); p; p = by_size.next(*p)) {
            CHECK(is != m_size.end() && p->len == is->first && p->base == is->second);
            ++is;
        }
        CHECK(is == m_size.end());
    }

    /* 交替使用两种摘挂顺序，最后排空 */
    for (uint64_t i = 0; i < N; ++i) {
        if (i & 1) detach_secondary_first(pool[i]);
        else       detach_primary_first(pool[i]);
    }
    CHECK(by_pos.empty() && by_size.empty());
    CHECK(by_pos.check() && by_size.check());
    CHECK(by_pos.size() == 0 && by_size.size() == 0);

    std::printf("##RBTREE_DUAL_PASS##\n");
    std::fflush(stdout);
}

/* ══════════════════════════════════════════════════════════════════════
 * ③ 百万次随机增删混沌（大魔王）
 *
 * 结构：
 *   · 元素池 pool[key]：key 即下标，1M 个固定槽位（节点可反复复用，
 *     复用前不清链接字段 —— 正是要证明轮子不依赖"干净节点"）；
 *   · oracle = std::set<uint64_t>；live = 当前在树元素指针（O(1) 随机删）；
 *   · 每次 op 后校验 size 一致；周期全树 check；周期全量中序对拍；
 *   · 收尾：全量排空 + 排空后再删必 false + 空树边界全 null。
 * ══════════════════════════════════════════════════════════════════════ */
static void test_chaos(uint64_t univ, uint64_t ops)
{
    const uint64_t UNIV = univ;                     /* key 宇宙 = 元素池容量 */
    std::vector<rec> pool(UNIV);                    /* 固定池，零动态节点 */
    for (uint64_t i = 0; i < UNIV; ++i) {
        pool[i].key = i;
        pool[i].pos = 0;
    }
    for (uint64_t i = 0; i < UNIV; ++i) {
        /* 故意把节点链接字段写成垃圾：轮子必须自己对插入节点重置链接 */
        auto& n = pool[i].node;
        n.left = reinterpret_cast<Ktemplats::RBIntrusiveNode*>(0x1);
        n.right = reinterpret_cast<Ktemplats::RBIntrusiveNode*>(0x2);
        n.parent = reinterpret_cast<Ktemplats::RBIntrusiveNode*>(0x3);
        n.is_red = true;
    }

    tree_t t;
    std::set<uint64_t> model;
    std::vector<rec*> live;
    live.reserve(UNIV);

    uint64_t n_ins = 0, n_dup = 0, n_del = 0, n_miss = 0, n_bound = 0, n_walk = 0;

    for (uint64_t op = 0; op < ops; ++op) {
        const uint64_t roll = rng_below(100);

        if (roll < 45) {                            /* 插入（含等键/重复插入路径） */
            rec& r = pool[rng_below(UNIV)];
            if (model.count(r.key)) {
                CHECK(t.insert(r) == false);        /* 同一节点已在树内：被拒 */
                CHECK(t.is_queued(r.node) == true);
                ++n_dup;
            } else {
                CHECK(t.insert(r) == true);
                CHECK(t.is_queued(r.node) == true);
                model.insert(r.key);
                r.pos = static_cast<uint32_t>(live.size());
                live.push_back(&r);
                ++n_ins;
            }
        } else if (roll < 75) {                     /* 删除（随机在树元素；两条入口交替） */
            if (!live.empty()) {
                const uint64_t i = rng_below(live.size());
                rec* r = live[i];
                live[i] = live.back();
                live[i]->pos = static_cast<uint32_t>(i);
                live.pop_back();
                if (op & 1) CHECK(t.erase(*r) == true);
                else        CHECK(t.erase_node(r->node) == true);
                /* 已摘节点：queued 位清掉，再摘必 false 且不毁树（定时器路径的常态） */
                CHECK(t.is_queued(r->node) == false);
                CHECK(t.erase_node(r->node) == false);
                model.erase(r->key);
                ++n_del;
            } else {
                rec& r = pool[rng_below(UNIV)];
                CHECK(t.erase(r) == false);         /* 空树删：必 false */
                CHECK(t.erase_node(r.node) == false);
                ++n_miss;
            }
        } else if (roll < 90) {                     /* lower/upper_bound 对拍 */
            rec probe{};
            probe.key = rng_below(UNIV + 16);       /* 探针允许落在宇宙外 */
            auto lb = model.lower_bound(probe.key);
            rec* got = t.lower_bound(probe);
            if (lb == model.end()) CHECK(got == nullptr);
            else CHECK(got != nullptr && got->key == *lb);

            auto ub = model.upper_bound(probe.key);
            rec* gotu = t.upper_bound(probe);
            if (ub == model.end()) CHECK(gotu == nullptr);
            else CHECK(gotu != nullptr && gotu->key == *ub);

            if (t.contains(probe) != (model.count(probe.key) != 0)) die("contains mismatch", op, probe.key);
            ++n_bound;
        } else {                                    /* next/prev 对拍 */
            if (!live.empty()) {
                rec* r = live[rng_below(live.size())];
                auto it = model.find(r->key);
                CHECK(it != model.end());
                auto nx = it; ++nx;
                rec* got_next = t.next(*r);
                if (nx == model.end()) CHECK(got_next == nullptr);
                else CHECK(got_next != nullptr && got_next->key == *nx);

                rec* got_prev = (it == model.begin()) ? nullptr : t.prev(*r);
                if (it != model.begin()) {
                    auto pv = it; --pv;
                    CHECK(got_prev != nullptr && got_prev->key == *pv);
                } else {
                    CHECK(got_prev == nullptr);
                }
            }
        }

        /* 逐 op 对账：size 是最便宜的"丢节点/多节点"探针 */
        if (t.size() != model.size()) die("size mismatch", op, model.size());

        /* 周期全树自检（O(n)） */
        if ((op & 0xFFF) == 0) {
            if (!t.check()) die("check failed", op, model.size());
        }
        /* 周期全量中序对拍（O(n)） */
        if ((op & 0xFFFF) == 0) {
            auto it = model.begin();
            size_t walked = 0;
            for (rec* p = t.first(); p; p = t.next(*p)) {
                if (it == model.end() || p->key != *it) die("walk mismatch", op, walked);
                ++it;
                ++walked;
            }
            if (it != model.end() || walked != model.size()) die("walk tail mismatch", op, walked);
            ++n_walk;
        }
    }

    /* 收尾 ①：终态全检 */
    CHECK(t.size() == model.size());
    CHECK(t.check());
    {
        auto it = model.begin();
        for (rec* p = t.first(); p; p = t.next(*p)) {
            CHECK(it != model.end() && p->key == *it);
            ++it;
        }
        CHECK(it == model.end());
    }

    /* 收尾 ②：随机顺序全量排空，每次 erase 必须 true */
    std::printf("##CHAOS_STATE## univ=%llu live=%zu ins=%llu dup=%llu del=%llu miss=%llu bound=%llu walk=%llu\n",
                (unsigned long long)UNIV, live.size(), (unsigned long long)n_ins, (unsigned long long)n_dup,
                (unsigned long long)n_del, (unsigned long long)n_miss,
                (unsigned long long)n_bound, (unsigned long long)n_walk);
    while (!live.empty()) {
        const uint64_t i = rng_below(live.size());
        rec* r = live[i];
        live[i] = live.back();
        live[i]->pos = static_cast<uint32_t>(i);
        live.pop_back();
        if (live.size() & 1) CHECK(t.erase_node(r->node) == true);
        else                 CHECK(t.erase(*r) == true);
        model.erase(r->key);
        if ((live.size() & 0x3FFF) == 0) CHECK(t.check());
    }
    CHECK(model.empty());
    CHECK(t.empty() && t.size() == 0 && t.check());
    CHECK(t.first() == nullptr && t.last() == nullptr);

    /* 收尾 ③：空树再删 / 再查，必须干净地 false / nullptr */
    for (uint64_t i = 0; i < 64; ++i) {
        rec& r = pool[rng_below(UNIV)];
        CHECK(t.erase(r) == false);
        CHECK(t.erase_node(r.node) == false);
        CHECK(t.is_queued(r.node) == false);
        CHECK(t.find(r) == nullptr);
    }
    CHECK(t.check());

    std::printf("##RBTREE_CHAOS_PASS## univ=%llu ops=%llu\n",
                (unsigned long long)UNIV, (unsigned long long)ops);
    std::fflush(stdout);
}

/* ══════════════════════════════════════════════════════════════════════ */
int main(int argc, char** argv)
{
    uint64_t seed = (argc > 1) ? std::strtoull(argv[1], nullptr, 0) : 0x5EED1234ULL;
    rng_seed(seed);
    std::printf("seed=0x%llx\n", (unsigned long long)seed);

    test_unit();
    test_sentinel();
    test_inplace();
    test_dual();
    /* 大魔王：百万随机增删（1M key 宇宙，常态 live ≈ 12 万） */
    test_chaos(1u << 20, 1000000ULL);
    /* 补刀：小宇宙高翻台（4096 key，20 万 op，节点反复复用/等键/删空混合） */
    test_chaos(1u << 12, 200000ULL);

    std::printf("##ALL_PASS##\n");
    return 0;
}
