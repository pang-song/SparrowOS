// inode_lifecycle_host_test.cpp — 0.2.3 阶段 9C-IV：inode 生命周期根治回归
//
// 覆盖：
//   1) 指针绑定与统一计数：
//        · inode host.refcount == &ino->i_count；vfs get/put 与 ummu host
//          get/put 操作同一个计数；
//        · pure_mem_t / private_file_t 的 host.refcount 指向各自 own_refcount；
//   2) vfs_inode_try_get 在 I_FREEING 后拒绝；inode_hash_find 不复活（返回 miss）；
//   3) 并发最后归零：vfs_inode_put 与 ummu_host_put 竞争同一统一计数，恰好
//      一个归零者触发 destroy_inode 一次（多轮 barrier 压测，无 UAF/双删）；
//   4) ummu_bind 顺序：先 host_ref 再 range_ok；失败逆序 unref（归零则 release）；
//      参数/对齐非法时不取引用；
//   5) private_file_release 遇 SWAPPED 归还失败 fail-closed 后无重试入口：
//      复位状态并带诊断 panic_v2 fail-fast（子进程 abort 验证）。

#include "vfs/vfs.h"
#include "vfs/private_file.h"
#include "vfs/inode.h"
#include "ummu/ummu.h"
#include "ummu/ensure.h"
#include "ummu/host.h"

#include <atomic>
#include <barrier>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <thread>

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

int g_pass = 0;
int g_fail = 0;

void check(bool ok, const char* what)
{
    if (ok) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("##INODE_LIFECYCLE_FAIL## %s\n", what);
    }
}

void check_u64(uint64_t got, uint64_t want, const char* what)
{
    if (got == want) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("##INODE_LIFECYCLE_FAIL## %s: got=%llu want=%llu\n", what,
                    static_cast<unsigned long long>(got),
                    static_cast<unsigned long long>(want));
    }
}

std::atomic<int> g_destroy_count{0};

inode_t* test_alloc_inode(superblock_t*)
{
    return new inode_t{};
}

void test_destroy_inode(inode_t* ino)
{
    if (ino == nullptr) return;
    g_destroy_count.fetch_add(1, std::memory_order_acq_rel);
    delete ino;
}

const super_ops g_test_sops = {
    test_alloc_inode,
    test_destroy_inode,
    nullptr,
    nullptr,
};

/* ── 1) 指针绑定与统一计数 ── */
void test_unified_counter_and_binding()
{
    superblock_t* sb = vfs_sb_alloc(&g_test_sops, 0x9001, 32);
    check(sb != nullptr, "unified: sb alloc");
    if (!sb) return;

    inode_t* ino = vfs_inode_alloc(sb);
    check(ino != nullptr, "unified: inode alloc");
    if (!ino) { vfs_sb_free(sb); return; }

    check(ino->host.refcount == &ino->i_count,
          "unified: inode host.refcount == &i_count");
    check_u64(ino->i_count, 1, "unified: initial i_count 1");
    check_u64(host_refcount_load(&ino->host), 1,
              "unified: host_refcount_load == 1");

    vfs_inode_get(ino);
    check_u64(ino->i_count, 2, "unified: vfs get -> 2");
    check(ummu_host_get(&ino->host) == 0, "unified: ummu_host_get ok");
    check_u64(ino->i_count, 3, "unified: ummu get shares i_count -> 3");
    check_u64(host_refcount_load(&ino->host), 3,
              "unified: host_refcount_load == 3");

    check(ummu_host_put(&ino->host) == 0, "unified: ummu_host_put ok");
    check_u64(ino->i_count, 2, "unified: ummu put -> 2");
    vfs_inode_put(ino);
    check_u64(ino->i_count, 1, "unified: vfs put -> 1");

    /* pure_mem_t 自身计数器 */
    content_host_t* h = nullptr;
    check(ummu_host_zero_create(4096, &h) == 0 && h != nullptr,
          "unified: pure host create");
    if (h != nullptr) {
        pure_mem_t* pm = host_as_pure_mem(h);
        check(h->refcount == &pm->own_refcount,
              "unified: pure host.refcount == &own_refcount");
        check_u64(pm->own_refcount, 1, "unified: pure own_refcount 1");
        check(ummu_host_get(h) == 0, "unified: pure host_get ok");
        check_u64(pm->own_refcount, 2, "unified: pure host_get -> 2");
        check(ummu_host_put(h) == 0, "unified: pure host_put 2->1 ok");
        check_u64(pm->own_refcount, 1, "unified: pure own_refcount back 1");
        check(ummu_host_put(h) == 0, "unified: pure host_put 1->0 releases");
        /* pm 已 release/delete，不再访问 h。 */
    }

    /* private_file_t 自身计数器 + 源 inode 引用计入统一 i_count */
    ino->i_size = 4096;
    ino->i_nlink = 1;
    content_host_t* ph = nullptr;
    check(vfs_private_file_create(ino, {0, 4096, 4096},
                                  PRIVATE_FILE_ELF_TAIL, &ph) == 0 &&
              ph != nullptr,
          "unified: private host create");
    if (ph != nullptr) {
        private_file_t* pf = reinterpret_cast<private_file_t*>(ph);
        check(ph->refcount == &pf->own_refcount,
              "unified: private host.refcount == &own_refcount");
        check_u64(pf->own_refcount, 1, "unified: private own_refcount 1");
        check_u64(ino->i_count, 2,
                  "unified: private create takes source inode ref");
        check(ummu_host_get(ph) == 0, "unified: private host_get ok");
        check_u64(pf->own_refcount, 2, "unified: private host_get -> 2");
        check(ummu_host_put(ph) == 0, "unified: private host_put 2->1 ok");
        check_u64(pf->own_refcount, 1, "unified: private own_refcount back 1");
        check(ummu_host_put(ph) == 0, "unified: private host_put 1->0 releases");
        check_u64(ino->i_count, 1,
                  "unified: private release drops source inode ref");
    }

    ino->i_nlink = 0;
    vfs_inode_put(ino);
    vfs_sb_free(sb);
}

/* ── 2) try_get 在 I_FREEING 后失败；inode_hash_find 不复活 ── */
void test_try_get_and_hash_no_resurrect()
{
    superblock_t* sb = vfs_sb_alloc(&g_test_sops, 0x9002, 32);
    check(sb != nullptr, "tryget: sb alloc");
    if (!sb) return;

    inode_t* ino = vfs_inode_alloc(sb);
    check(ino != nullptr, "tryget: inode alloc");
    if (!ino) { vfs_sb_free(sb); return; }

    ino->i_ino = 42;
    ino->i_nlink = 1;
    inode_hash_add(ino);

    inode_t* found = inode_hash_find(sb, 42);
    check(found == ino, "tryget: hash find hit");
    check_u64(ino->i_count, 2, "tryget: hash find takes one ref");
    vfs_inode_put(found);
    check_u64(ino->i_count, 1, "tryget: baseline count 1");

    {
        spinlock_interrupt_about_guard g(ino->i_lock);
        ino->i_flags |= I_FREEING;
    }
    check(!vfs_inode_try_get(ino),
          "tryget: vfs_inode_try_get rejects I_FREEING");
    check_u64(ino->i_count, 1, "tryget: rejected try_get leaves count");
    check(inode_hash_find(sb, 42) == nullptr,
          "tryget: inode_hash_find returns miss on I_FREEING (no resurrection)");
    check_u64(ino->i_count, 1,
              "tryget: hash miss does not resurrect count");

    {
        spinlock_interrupt_about_guard g(ino->i_lock);
        ino->i_flags &= ~I_FREEING;
    }
    found = inode_hash_find(sb, 42);
    check(found == ino, "tryget: hash find works after clearing I_FREEING");
    check_u64(ino->i_count, 2, "tryget: hash find +1 after clear");
    vfs_inode_put(found);

    ino->i_nlink = 0;
    vfs_inode_put(ino);
    check(inode_hash_find(sb, 42) == nullptr,
          "tryget: hash removed after destroy");
    vfs_sb_free(sb);
}

/* ── 3) 并发最后归零：单一 destroy_inode，无 UAF/双删 ── */
void test_concurrent_last_zero_single_destroy()
{
    constexpr int kIters = 400;
    superblock_t* sb = vfs_sb_alloc(&g_test_sops, 0x9003, 32);
    check(sb != nullptr, "conc: sb alloc");
    if (!sb) return;

    const int base_destroy = g_destroy_count.load(std::memory_order_acquire);
    std::atomic<int> bad{0};
    std::atomic<inode_t*> slot{nullptr};
    std::barrier sync(3);

    std::thread t_put([&]() {
        for (;;) {
            sync.arrive_and_wait();
            inode_t* ino = slot.load(std::memory_order_acquire);
            if (ino == nullptr) {
                sync.arrive_and_wait();
                return;
            }
            vfs_inode_put(ino);
            sync.arrive_and_wait();
        }
    });
    std::thread t_host([&]() {
        for (;;) {
            sync.arrive_and_wait();
            inode_t* ino = slot.load(std::memory_order_acquire);
            if (ino == nullptr) {
                sync.arrive_and_wait();
                return;
            }
            if (ummu_host_put(&ino->host) != 0) {
                bad.fetch_add(1, std::memory_order_acq_rel);
            }
            sync.arrive_and_wait();
        }
    });

    for (int i = 0; i < kIters; ++i) {
        inode_t* ino = vfs_inode_alloc(sb);
        if (ino == nullptr) { bad.fetch_add(1); break; }
        ino->i_nlink = 0;
        if (ummu_host_get(&ino->host) != 0) {
            bad.fetch_add(1);
        }
        slot.store(ino, std::memory_order_release);
        sync.arrive_and_wait();
        sync.arrive_and_wait();
        if (g_destroy_count.load(std::memory_order_acquire) !=
            base_destroy + i + 1) {
            bad.fetch_add(1, std::memory_order_acq_rel);
        }
    }

    slot.store(nullptr, std::memory_order_release);
    sync.arrive_and_wait();
    sync.arrive_and_wait();
    t_put.join();
    t_host.join();

    check_u64(static_cast<uint64_t>(bad.load()), 0,
              "conc: no errors during last-zero race");
    check_u64(static_cast<uint64_t>(g_destroy_count.load() - base_destroy),
              static_cast<uint64_t>(kIters),
              "conc: exactly one destroy_inode per inode");
    vfs_sb_free(sb);
}

/* ── 4) ummu_bind 顺序：host_ref 先于 range_ok；失败逆序 unref ── */
struct bind_probe_t {
    content_host_t host;
    uint64_t own_refcount = 0;
    int range_calls = 0;
    uint64_t ref_seen_in_range = 0;
    bool range_result = false;
    int release_calls = 0;
};

bool probe_range_ok(content_host_t* h, uint64_t, uint64_t)
{
    bind_probe_t* p = reinterpret_cast<bind_probe_t*>(h);
    ++p->range_calls;
    p->ref_seen_in_range = host_refcount_load(h);
    return p->range_result;
}

void probe_release(content_host_t* h)
{
    bind_probe_t* p = reinterpret_cast<bind_probe_t*>(h);
    ++p->release_calls;
}

const content_host_ops g_probe_ops = {
    .chunk_load_or_found = nullptr,
    .release = probe_release,
    .range_ok = probe_range_ok,
};

void test_ummu_bind_order_and_rollback()
{
    ummu_interval_t* iv = nullptr;
    pgaccess prot{};
    check(ummu_interval_create(0x10000, 1, prot, &iv) == 0 && iv != nullptr,
          "bind order: interval create");
    if (!iv) return;

    bind_probe_t p{};
    p.host.klass = CONTENT_ANON;
    p.host.ops = &g_probe_ops;
    p.host.refcount = &p.own_refcount;
    p.own_refcount = 1;
    p.range_result = true;

    check(ummu_bind(iv, &p.host, 0x10000, 4096, 0) == 0,
          "bind order: success bind");
    check_u64(static_cast<uint64_t>(p.range_calls), 1,
              "bind order: range_ok called once");
    check_u64(p.ref_seen_in_range, 2,
              "bind order: host_ref taken before range_ok (2)");
    check_u64(p.own_refcount, 2, "bind order: count 2 after bind");
    check(ummu_unbind_all(iv) == 0, "bind order: unbind all");
    check_u64(p.own_refcount, 1, "bind order: count back 1 after unbind");
    check_u64(static_cast<uint64_t>(p.release_calls), 0,
              "bind order: no release while refs remain");

    /* range_ok 拒绝：逆序 unref，计数不变、不触发 release。 */
    p.range_result = false;
    p.range_calls = 0;
    p.ref_seen_in_range = 0;
    check(ummu_bind(iv, &p.host, 0x10000, 4096, 0) == -EINVAL,
          "bind order: range_ok reject returns -EINVAL");
    check_u64(static_cast<uint64_t>(p.range_calls), 1,
              "bind order: rejected bind still ran range_ok under ref");
    check_u64(p.ref_seen_in_range, 2,
              "bind order: rejected bind held ref during range_ok");
    check_u64(p.own_refcount, 1,
              "bind order: rejected bind rolls back ref");
    check_u64(static_cast<uint64_t>(p.release_calls), 0,
              "bind order: rejected bind does not release non-zero host");

    /* 参数/对齐非法：廉价校验先返回，不取引用、不调 range_ok。 */
    p.range_calls = 0;
    p.own_refcount = 1;
    check(ummu_bind(iv, &p.host, 0x10000, 4096, 1) == -EINVAL,
          "bind order: unaligned host_off rejected");
    check_u64(static_cast<uint64_t>(p.range_calls), 0,
              "bind order: unaligned reject before host_ref/range_ok");
    check_u64(p.own_refcount, 1,
              "bind order: unaligned reject leaves refcount");

    /* 回滚后恰好归零：仍按 unbind 同口径锁外 release。 */
    bind_probe_t q{};
    q.host.klass = CONTENT_INODE;   /* 允许 0->1 取引用 */
    q.host.ops = &g_probe_ops;
    q.host.refcount = &q.own_refcount;
    q.own_refcount = 0;
    q.range_result = false;
    check(ummu_bind(iv, &q.host, 0x10000, 4096, 0) == -EINVAL,
          "bind order: zero-ref host range reject");
    check_u64(static_cast<uint64_t>(q.range_calls), 1,
              "bind order: zero-ref host range_ok called");
    check_u64(q.ref_seen_in_range, 1,
              "bind order: zero-ref host_ref 0->1 before range_ok");
    check_u64(q.own_refcount, 0,
              "bind order: rollback unref returns to zero");
    check_u64(static_cast<uint64_t>(q.release_calls), 1,
              "bind order: rollback to zero calls release");

    check(ummu_interval_destroy(iv) == 0, "bind order: interval destroy");
}

/* ── 5) private_file_release fail-closed 后 fail-fast panic ── */
void test_private_file_release_fail_fast()
{
    std::fflush(nullptr);
    const pid_t pid = fork();
    if (pid == 0) {
        (void)std::freopen("/dev/null", "w", stderr);
        superblock_t* sb = vfs_sb_alloc(&g_test_sops, 0x9005, 32);
        if (!sb) _exit(2);
        inode_t* src = vfs_inode_alloc(sb);
        if (!src) _exit(3);
        src->i_size = 4096;
        src->i_nlink = 1;

        content_host_t* h = nullptr;
        if (vfs_private_file_create(src, {0, 4096, 4096},
                                    PRIVATE_FILE_ELF_TAIL, &h) != 0 ||
            h == nullptr) {
            _exit(4);
        }
        private_file_t* pf = reinterpret_cast<private_file_t*>(h);
        chunk* c = new chunk{};
        c->set_state(ummu::chunk_state::swapped);
        c->set_order(0);
        c->real_address = 0;   /* area 0；本测试未链 swap 引擎 → -ENODEV */
        {
            spinlock_interrupt_about_guard g(h->lock);
            if (!pf->tree.pages.insert(0, c)) _exit(5);
        }
        /* 放弃创建引用：release 遇 SWAPPED 还槽失败，无重试入口 → panic。 */
        (void)ummu_host_put(h);
        _exit(6);
    }

    int st = 0;
    check(pid > 0 && waitpid(pid, &st, 0) == pid,
          "pf fail-fast: fork/wait child");
    check(WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT,
          "pf fail-fast: private_file_release dispose failure aborts via panic_v2");
}

} // namespace

int main()
{
    check(ummu_init() == 0, "init: ummu_init");
    check(ummu_tree_registry_init(64) == 0, "init: tree registry");
    inode_hash_init(16);

    test_unified_counter_and_binding();
    test_try_get_and_hash_no_resurrect();
    test_concurrent_last_zero_single_destroy();
    test_ummu_bind_order_and_rollback();
    test_private_file_release_fail_fast();

    std::printf("##INODE_LIFECYCLE_HOST_RESULT## pass=%d fail=%d\n",
                g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
