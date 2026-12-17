// inode_private_link_host_test.cpp — S2 inode→private_file_t 反指链宿主单测
//
// 覆盖（Docs/SparrowOS_user_call/mmap_premap_cow_draft.md §3.1 / §3.4 / §5 / §8.1）：
//   1) 创建校验失败不入链、不漏源 inode 引用、不分配帧；
//   2) 多个 private_file_t 入 src->i_private_files 链、源引用递增、布局断言；
//   3) vfs_private_invalidate_borrowed_range 骨架（无 BORROWED）no-op：
//      不动 owned 私有页内容/记录、不动链、不泄漏；区间夹取（source_off
//      偏移、源尾部 UINT64_MAX、空区间、nullptr 拒绝）；>批大小（16）分批
//      快照遍历不漏项；
//   4) private_file_release 在 put/delete 前幂等摘链（含未入链 erase=false）；
//   5) vfs_inode_try_destroy 反指链非空时拒绝销毁（账目违约防御）；
//   6) tmpfs truncate 回归：源截断后 owned 私有页/链保持、释放无泄漏。

#include "fs/tmpfs/tmpfs.h"
#include "fs/tmpfs/tmpfs_inode.h"
#include "fs/tmpfs/tmpfs_dir.h"
#include "fs/tmpfs/tmpfs_pages.h"
#include "vfs/vfs.h"
#include "vfs/private_file.h"
#include "vfs/namespace.h"
#include "memory/FreePagesAllocator.h"
#include "memory/AddresSpace.h"
#include "memory/main_phyaddr_access_window.h"
#include "ummu/ummu.h"
#include "ummu/ensure.h"
#include "abi/usercall_abi.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>

/* ── krwlock 宿主桩（与 tmpfs_host_test 同款）── */
namespace {
std::mutex g_rw_registry_lock;
std::unordered_map<const krwlock*, std::shared_mutex*> g_rw_registry;
std::shared_mutex& rw_of(const krwlock* k)
{
    std::lock_guard<std::mutex> g(g_rw_registry_lock);
    auto it = g_rw_registry.find(k);
    if (it != g_rw_registry.end()) return *it->second;
    auto* m = new std::shared_mutex();
    g_rw_registry.emplace(k, m);
    return *m;
}
} // namespace
void krwlock::lock_shared()  { rw_of(this).lock_shared(); }
void krwlock::unlock_shared(){ rw_of(this).unlock_shared(); }
void krwlock::lock()         { rw_of(this).lock(); }
void krwlock::unlock()       { rw_of(this).unlock(); }
uint32_t krwlock::waiter_count() { return 0; }

namespace {
std::mutex g_mx_registry_lock;
std::unordered_map<const kmutex*, std::mutex*> g_mx_registry;
std::mutex& mx_of(const kmutex* k)
{
    std::lock_guard<std::mutex> g(g_mx_registry_lock);
    auto it = g_mx_registry.find(k);
    if (it != g_mx_registry.end()) return *it->second;
    auto* m = new std::mutex();
    g_mx_registry.emplace(k, m);
    return *m;
}
} // namespace
void     kmutex::lock()       { mx_of(this).lock(); }
bool     kmutex::try_lock()   { return mx_of(this).try_lock(); }
void     kmutex::unlock()     { mx_of(this).unlock(); }
uint32_t kmutex::waiter_count(){ return 0; }

/* ── tmpfs 页数据面 4 个 OS 钩子（宿主桩，与 tmpfs_host_test 同款）── */
static int g_tmpfs_frames = 0;
extern "C" uint64_t tmpfs_frame_alloc()
{
    void* p = std::malloc(4096);
    if (!p) return 0;
    ++g_tmpfs_frames;
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(p));
}
extern "C" void tmpfs_frame_free(uint64_t paddr)
{
    if (paddr == 0) return;
    std::free(reinterpret_cast<void*>(static_cast<uintptr_t>(paddr)));
    --g_tmpfs_frames;
}
extern "C" void* tmpfs_frame_map(uint64_t paddr)
{
    return reinterpret_cast<void*>(static_cast<uintptr_t>(paddr));
}
extern "C" uint64_t tmpfs_time_us() { return 1234567; }

extern int g_host_fpa_frames_outstanding;

static int g_pass = 0;
static int g_fail = 0;

static void check(bool ok, const char* what)
{
    if (ok) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("##INODE_PRIV_UNIT_FAIL## %s\n", what);
    }
}

static void check_u64(uint64_t got, uint64_t want, const char* what)
{
    if (got == want) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("##INODE_PRIV_UNIT_FAIL## %s: got=%llu want=%llu\n", what,
                    static_cast<unsigned long long>(got),
                    static_cast<unsigned long long>(want));
    }
}

static uint64_t chain_size(inode_t* ino)
{
    spinlock_interrupt_about_guard g(ino->i_lock);
    return static_cast<uint64_t>(ino->i_private_files.size());
}

static uint64_t chain_count_linked(inode_t* ino)
{
    spinlock_interrupt_about_guard g(ino->i_lock);
    uint64_t n = 0;
    for (auto it = ino->i_private_files.begin();
         it != ino->i_private_files.end(); ++it) {
        if (it->i_src_link.linked) ++n;
    }
    return n;
}

static private_file_t* make_pf(inode_t* src, uint64_t so, uint64_t fb,
                               uint64_t wb, private_file_mode_t mode,
                               const char* label)
{
    KURD_t k{};
    content_host_t* h = vfs_private_file_create(src, so, fb, wb, mode, k);
    check(h != nullptr && k.result == result_code::SUCCESS, label);
    if (!h) return nullptr;
    return reinterpret_cast<private_file_t*>(h);
}

static void release_pf(private_file_t* pf, const char* label)
{
    if (!pf) return;
    KURD_t k{};
    KURD_t r = ummu_host_put(&pf->host, k);
    check(r.result == result_code::SUCCESS, label);
}

static uint64_t pf_chunks(private_file_t* pf)
{
    spinlock_interrupt_about_guard g(pf->host.lock);
    return pf->tree.pages.nr_entries();
}

static void pf_unpin(private_file_t* pf, chunk* c)
{
    if (!c) return;
    spinlock_interrupt_about_guard g(pf->host.lock);
    if (c->pin_count > 0) --c->pin_count;
}

static chunk* pf_load(private_file_t* pf, uint64_t off, const char* label)
{
    KURD_t k{};
    chunk* c = pf->host.ops->chunk_load_or_found(&pf->host, off, &k);
    check(c != nullptr && k.result == result_code::SUCCESS, label);
    return c;
}

static uint8_t* page_va(chunk* c)
{
    return reinterpret_cast<uint8_t*>(
        static_cast<uintptr_t>(PHYACC_VA(c->real_address)));
}

static bool success_kurd(KURD_t k)
{
    return !error_kurd(k);
}

static void test_s2_chain_and_invalidate()
{
    vfs_view_t* view = vfs_view_create();
    check(view != nullptr, "s2: view_create");
    if (!view) return;

    vfsmount_t* root = nullptr;
    tmpfs_mount_opts_t opts{ 256, 64 };
    check(vfs_mount_tmpfs(view, "/", &opts, &root) == 0, "s2: mount /");
    if (!root) { vfs_view_put(view); return; }

    superblock_t* sb = root->mnt_sb;
    tmpfs_sb_info_t* info = sb->s_fs_info;
    const int fpa_base = g_host_fpa_frames_outstanding;

    /* 布局断言（编译期已 static_assert；运行时再锚一次）。 */
    check_u64(offsetof(private_file_t, host), 0, "s2: private_file_t.host offset 0");
    check_u64(offsetof(private_file_t, tree), sizeof(content_host_t),
              "s2: private_file_t.tree follows host inline");
    {
        private_file_t probe{};
        check(!probe.i_src_link.linked,
              "s2: value-init i_src_link.linked == false");
    }

    /* ── 准备源文件 /src：8192 字节（两页驻留）── */
    static uint8_t src_data[8192];
    for (size_t i = 0; i < sizeof src_data; ++i) {
        src_data[i] = static_cast<uint8_t>((i * 29u + 7u) & 0xffu);
    }
    file_t* fd_src = nullptr;
    check(vfs_open(view, nullptr, "/src", O_CREAT | O_RDWR, 0644, &fd_src) == 0,
          "s2: open /src");
    if (!fd_src) { vfs_view_put(view); return; }
    inode_t* src = fd_src->f_inode;
    check(vfs_write(fd_src, src_data, sizeof src_data) == (int64_t)sizeof src_data,
          "s2: write 8192 source bytes");
    check_u64(src->i_size, 8192, "s2: source i_size == 8192");
    check(chain_size(src) == 0, "s2: source chain initially empty");
    const uint32_t src_ref = src->i_count;

    /* ── A. 创建失败不入链、不漏源引用、不分配帧 ── */
    {
        KURD_t k{};
        check(vfs_private_file_create(nullptr, 0, 0, 4096,
                                      PRIVATE_FILE_USER_MAP, k) == nullptr,
              "s2A: null src rejected");
        check(vfs_private_file_create(src, 1, 0, 4096,
                                      PRIVATE_FILE_USER_MAP, k) == nullptr,
              "s2A: unaligned source_off rejected");
        check(vfs_private_file_create(src, 0, 5000, 4096,
                                      PRIVATE_FILE_USER_MAP, k) == nullptr,
              "s2A: file_bytes > window rejected");
        check(vfs_private_file_create(src, 0, 8193, 12288,
                                      PRIVATE_FILE_USER_MAP, k) == nullptr,
              "s2A: beyond source i_size rejected");
        check(chain_size(src) == 0, "s2A: rejected creates leave chain empty");
        check_u64(src->i_count, src_ref, "s2A: rejected creates leak no src ref");
        check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)fpa_base,
                  "s2A: rejected creates allocate no private frame");
    }

    /* ── B. 多个 private_file_t 入链 + owned 私有页 ── */
    private_file_t* pf1 = make_pf(src, 0, 8192, 8192, PRIVATE_FILE_USER_MAP,
                                  "s2B: create pf1 (0,8192)");
    private_file_t* pf2 = make_pf(src, 4096, 4096, 4096, PRIVATE_FILE_USER_MAP,
                                  "s2B: create pf2 (4096,4096)");
    private_file_t* pf3 = make_pf(src, 0, 4096, 8192, PRIVATE_FILE_ELF_TAIL,
                                  "s2B: create pf3 (0,4096) ELF_TAIL");
    check(pf1 && pf2 && pf3, "s2B: all three private_file created");
    if (pf1 && pf2 && pf3) {
        check_u64(chain_size(src), 3, "s2B: chain size == 3");
        check_u64(chain_count_linked(src), 3, "s2B: 3 linked nodes");
        check(pf1->i_src_link.linked && pf2->i_src_link.linked &&
                  pf3->i_src_link.linked,
              "s2B: each i_src_link linked");
        check(pf1->source_inode == src && pf2->source_inode == src &&
                  pf3->source_inode == src,
              "s2B: source_inode backref matches");
        check_u64(src->i_count, src_ref + 3, "s2B: src ref +3");
        check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)fpa_base,
                  "s2B: create allocates no frame");

        /* pf1 两个自有 RESIDENT 私有页并写标记。 */
        chunk* c0 = pf_load(pf1, 0, "s2B: load pf1 page 0");
        chunk* c1 = pf_load(pf1, 4096, "s2B: load pf1 page 4096");
        check_u64(pf_chunks(pf1), 2, "s2B: pf1 owns 2 chunks");
        check_u64((uint64_t)g_host_fpa_frames_outstanding,
                  (uint64_t)(fpa_base + 2), "s2B: 2 private frames allocated");
        bool content_ok = false;
        if (c0 && c1) {
            uint8_t* p0 = page_va(c0);
            uint8_t* p1 = page_va(c1);
            p0[0] = 0xAB;
            p1[0] = 0xCD;
            content_ok = (std::memcmp(p0 + 1, src_data + 1, 4095) == 0) &&
                         (std::memcmp(p1 + 1, src_data + 4097, 4095) == 0);
        }
        check(content_ok, "s2B: seeded owned pages match source except markers");
        pf_unpin(pf1, c0);
        pf_unpin(pf1, c1);

        /* ── C. invalidate 骨架 no-op：不撤 owned 页、不动链 ── */
        check(success_kurd(vfs_private_invalidate_borrowed_range(
                  src, 0, UINT64_MAX)),
              "s2C: invalidate [0,MAX) success");
        check_u64(chain_size(src), 3, "s2C: chain unchanged after invalidate");
        check_u64(src->i_count, src_ref + 3, "s2C: src ref unchanged after invalidate");
        check_u64(pf_chunks(pf1), 2, "s2C: owned chunks preserved");
        check_u64((uint64_t)g_host_fpa_frames_outstanding,
                  (uint64_t)(fpa_base + 2), "s2C: no frame freed/allocated");
        {
            chunk* g = nullptr;
            spinlock_interrupt_about_guard lg(pf1->host.lock);
            g = pf1->tree.pages.find(0);
            check(g != nullptr && g->state() == ummu::chunk_state::resident,
                  "s2C: page 0 still RESIDENT");
            check(g != nullptr && page_va(g)[0] == 0xAB,
                  "s2C: owned page marker preserved");
        }
        /* 边界夹取：空区间 / source_off 之后 / source_off 之前 / 尾部裁剪。 */
        check(success_kurd(vfs_private_invalidate_borrowed_range(src, 100, 100)),
              "s2C: empty range no-op");
        check(success_kurd(vfs_private_invalidate_borrowed_range(src, 0, 4096)),
              "s2C: range before pf2 source_off no-op");
        check(success_kurd(vfs_private_invalidate_borrowed_range(src, 8192,
                                                                 UINT64_MAX)),
              "s2C: range beyond file bytes no-op");
        check(success_kurd(vfs_private_invalidate_borrowed_range(src, 4096, 8192)),
              "s2C: range [4096,8192) no-op");
        check(!success_kurd(vfs_private_invalidate_borrowed_range(
                  nullptr, 0, 4096)),
              "s2C: null src rejected");
        check_u64(chain_size(src), 3, "s2C: chain still 3 after edge calls");
        check_u64(pf_chunks(pf1), 2, "s2C: owned chunks still 2");
        check_u64((uint64_t)g_host_fpa_frames_outstanding,
                  (uint64_t)(fpa_base + 2), "s2C: no frame change after edges");

        /* ── E. release 摘链（顺序释放）── */
        release_pf(pf1, "s2E: release pf1");
        check_u64(chain_size(src), 2, "s2E: chain -> 2 after pf1 release");
        check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)fpa_base,
                  "s2E: pf1 release frees 2 private frames");
        check_u64(src->i_count, src_ref + 2, "s2E: src ref -> +2 after pf1");
        release_pf(pf2, "s2E: release pf2");
        check_u64(chain_size(src), 1, "s2E: chain -> 1 after pf2 release");
        release_pf(pf3, "s2E: release pf3");
        check_u64(chain_size(src), 0, "s2E: chain -> 0 after pf3 release");
        check_u64(src->i_count, src_ref, "s2E: src ref back to base");
    }

    /* ── D. inode try_destroy 反指链非空防御 ── */
    {
        file_t* fd_v = nullptr;
        check(vfs_open(view, nullptr, "/victim", O_CREAT | O_RDWR, 0644, &fd_v) == 0,
              "s2D: open /victim");
        if (fd_v) {
            inode_t* v = fd_v->f_inode;
            check(vfs_write(fd_v, src_data, 4096) == 4096,
                  "s2D: write 4096 to /victim");
            private_file_t* pfv = make_pf(v, 0, 4096, 4096,
                                          PRIVATE_FILE_USER_MAP,
                                          "s2D: create pf on victim");
            if (pfv) {
                check_u64(chain_size(v), 1, "s2D: victim chain size 1");
                const uint32_t saved_count = v->i_count;
                const uint32_t saved_nlink = v->i_nlink;
                v->i_count = 0;
                v->i_nlink = 0;
                vfs_inode_try_destroy(v);
                check((v->i_flags & I_FREEING) == 0,
                      "s2D: try_destroy refuses non-empty private chain");
                check_u64(chain_size(v), 1,
                          "s2D: chain intact after refused destroy");
                v->i_count = saved_count;
                v->i_nlink = saved_nlink;
                release_pf(pfv, "s2D: release pf on victim");
                check_u64(chain_size(v), 0, "s2D: victim chain empty after release");
            }
            vfs_file_put(fd_v);
        }
        check(vfs_unlink(view, nullptr, "/victim") == 0, "s2D: unlink /victim");
    }

    /* ── F. 幂等摘链：未入链时 erase 返回 false 不报错 ── */
    {
        file_t* fd_i = nullptr;
        check(vfs_open(view, nullptr, "/idem", O_CREAT | O_RDWR, 0644, &fd_i) == 0,
              "s2F: open /idem");
        if (fd_i) {
            inode_t* ino = fd_i->f_inode;
            const uint32_t ref_base = ino->i_count;
            private_file_t* pfi = make_pf(ino, 0, 0, 4096,
                                          PRIVATE_FILE_USER_MAP,
                                          "s2F: create pf on /idem (empty file)");
            if (pfi) {
                bool erased = false;
                {
                    spinlock_interrupt_about_guard ig(ino->i_lock);
                    erased = ino->i_private_files.erase(*pfi);
                }
                check(erased, "s2F: manual erase from chain true");
                check(!pfi->i_src_link.linked, "s2F: unlink clears linked");
                check(chain_size(ino) == 0, "s2F: chain empty after manual erase");
                /* release 时再摘一次：erase 返回 false 必须幂等且不崩。 */
                release_pf(pfi, "s2F: release already-unlinked pf idempotent");
                check_u64(ino->i_count, ref_base,
                          "s2F: release still drops source ref");
                check_u64(chain_size(ino), 0, "s2F: chain stays empty");
            }
            vfs_file_put(fd_i);
        }
        check(vfs_unlink(view, nullptr, "/idem") == 0, "s2F: unlink /idem");
    }

    /* ── G. tmpfs truncate 回归 + owned 页 D4 保留 ── */
    {
        file_t* fd_t = nullptr;
        check(vfs_open(view, nullptr, "/trunc", O_CREAT | O_RDWR, 0644, &fd_t) == 0,
              "s2G: open /trunc");
        if (fd_t) {
            inode_t* t = fd_t->f_inode;
            check(vfs_write(fd_t, src_data, 8192) == 8192,
                  "s2G: write 8192 to /trunc");
            const uint32_t ref_base = t->i_count;
            const uint64_t nr_before = info->nr_pages;
            private_file_t* pft = make_pf(t, 0, 8192, 8192,
                                          PRIVATE_FILE_USER_MAP,
                                          "s2G: create pf over /trunc");
            if (pft) {
                chunk* tc0 = pf_load(pft, 0, "s2G: load trunc page 0");
                chunk* tc1 = pf_load(pft, 4096, "s2G: load trunc page 1");
                check_u64(pf_chunks(pft), 2, "s2G: pf owns 2 chunks");
                check_u64((uint64_t)g_host_fpa_frames_outstanding,
                          (uint64_t)(fpa_base + 2), "s2G: 2 private frames");
                if (tc0 && tc1) {
                    page_va(tc0)[0] = 0x5A;
                    page_va(tc1)[0] = 0xA5;
                }
                pf_unpin(pft, tc0);
                pf_unpin(pft, tc1);

                check(vfs_truncate(view, nullptr, "/trunc", 4096) == 0,
                      "s2G: truncate /trunc 8192 -> 4096");
                check_u64(t->i_size, 4096, "s2G: source i_size == 4096");
                check_u64(info->nr_pages, nr_before - 1,
                          "s2G: tmpfs freed truncated source page");
                check_u64(chain_size(t), 1,
                          "s2G: chain remains linked after truncate");
                check_u64(pf_chunks(pft), 2,
                          "s2G: owned chunks preserved after truncate (D4)");
                check(success_kurd(vfs_private_invalidate_borrowed_range(
                          t, 4096, UINT64_MAX)),
                      "s2G: invalidate over truncated tail no-op success");
                check_u64(pf_chunks(pft), 2,
                          "s2G: invalidate preserves owned chunks (no BORROWED)");
                check_u64((uint64_t)g_host_fpa_frames_outstanding,
                          (uint64_t)(fpa_base + 2),
                          "s2G: private frames intact after truncate/invalidate");
                {
                    spinlock_interrupt_about_guard lg(pft->host.lock);
                    chunk* g0 = pft->tree.pages.find(0);
                    chunk* g1 = pft->tree.pages.find(4096);
                    check(g0 && g1 && page_va(g0)[0] == 0x5A &&
                              page_va(g1)[0] == 0xA5,
                          "s2G: owned page markers preserved across truncate");
                }
                /* 源已缩短：新创建越过新 i_size 的 private_file 被拒绝且不入链。 */
                {
                    KURD_t k{};
                    check(vfs_private_file_create(
                              t, 0, 8192, 8192, PRIVATE_FILE_USER_MAP, k) == nullptr,
                          "s2G: new create beyond shrunk i_size rejected");
                    check_u64(chain_size(t), 1,
                              "s2G: rejected create leaves chain size 1");
                    check_u64(t->i_count, ref_base + 1,
                              "s2G: rejected create leaks no src ref");
                }

                release_pf(pft, "s2G: release pf over /trunc");
                check_u64(chain_size(t), 0, "s2G: chain empty after release");
                check_u64((uint64_t)g_host_fpa_frames_outstanding,
                          (uint64_t)fpa_base, "s2G: private frames freed");
                check_u64(t->i_count, ref_base, "s2G: source ref back to base");
            }
            vfs_file_put(fd_t);
        }
        check(vfs_unlink(view, nullptr, "/trunc") == 0, "s2G: unlink /trunc");
    }

    /* ── H. >批大小（16）的分批快照遍历：20 个 private_file 不漏项 ── */
    {
        file_t* fd_m = nullptr;
        check(vfs_open(view, nullptr, "/many", O_CREAT | O_RDWR, 0644, &fd_m) == 0,
              "s2H: open /many");
        if (fd_m) {
            inode_t* m = fd_m->f_inode;
            check(vfs_write(fd_m, src_data, 4096) == 4096,
                  "s2H: write 4096 to /many");
            const uint32_t ref_base = m->i_count;
            private_file_t* pfs[20];
            for (int i = 0; i < 20; ++i) {
                pfs[i] = make_pf(m, 0, 4096, 4096, PRIVATE_FILE_USER_MAP,
                                 "s2H: create batch pf");
            }
            check_u64(chain_size(m), 20, "s2H: chain size == 20");
            check_u64(chain_count_linked(m), 20, "s2H: 20 linked nodes");
            check_u64(m->i_count, ref_base + 20, "s2H: src ref +20");
            /* 首尾两项各载入一个 owned 页作为不动标记。 */
            chunk* hc0 = pfs[0] ? pf_load(pfs[0], 0, "s2H: load pf[0]") : nullptr;
            chunk* hc1 = pfs[19] ? pf_load(pfs[19], 0, "s2H: load pf[19]") : nullptr;
            if (hc0) page_va(hc0)[0] = 0x3C;
            if (hc1) page_va(hc1)[0] = 0xC3;
            pf_unpin(pfs[0], hc0);
            pf_unpin(pfs[19], hc1);
            check_u64((uint64_t)g_host_fpa_frames_outstanding,
                      (uint64_t)(fpa_base + 2), "s2H: 2 frames for markers");

            check(success_kurd(vfs_private_invalidate_borrowed_range(
                      m, 0, UINT64_MAX)),
                  "s2H: batched invalidate traversal success");
            check_u64(chain_size(m), 20,
                      "s2H: batched traversal touches no chain entry");
            check_u64(chain_count_linked(m), 20, "s2H: all 20 still linked");
            check_u64(m->i_count, ref_base + 20, "s2H: refs unchanged");
            check_u64((uint64_t)g_host_fpa_frames_outstanding,
                      (uint64_t)(fpa_base + 2), "s2H: frames unchanged");
            if (hc0 && hc1) {
                check(page_va(hc0)[0] == 0x3C && page_va(hc1)[0] == 0xC3,
                      "s2H: marker pages preserved");
            }
            for (int i = 0; i < 20; ++i) {
                release_pf(pfs[i], "s2H: release batch pf");
            }
            check_u64(chain_size(m), 0, "s2H: chain empty after releasing 20");
            check_u64(m->i_count, ref_base, "s2H: src ref back to base");
            check_u64((uint64_t)g_host_fpa_frames_outstanding,
                      (uint64_t)fpa_base, "s2H: all private frames freed");
            vfs_file_put(fd_m);
        }
        check(vfs_unlink(view, nullptr, "/many") == 0, "s2H: unlink /many");
    }

    /* 收尾 /src（先关 fd 再 unlink；释放后链为空不会阻碍 inode 销毁）。 */
    check(chain_size(src) == 0, "s2: /src chain empty at cleanup");
    vfs_file_put(fd_src);
    check(vfs_unlink(view, nullptr, "/src") == 0, "s2: unlink /src");
    check_u64((uint64_t)g_host_fpa_frames_outstanding, (uint64_t)fpa_base,
              "s2: no private frame leak at end");
    check_u64((uint64_t)g_tmpfs_frames, 0, "s2: no tmpfs frame leak at end");

    sb->s_root->d_inode->i_nlink = 0;
    check(vfs_umount(view, root) == 0, "s2: umount /");
    vfs_view_put(view);
}

int main()
{
    {
        KURD_t ik{};
        (void)ummu_init(ik);
        (void)ummu_tree_registry_init(64, ik);
    }
    test_s2_chain_and_invalidate();

    std::printf("pass=%d fail=%d\n", g_pass, g_fail);
    if (g_fail == 0) {
        std::printf("##INODE_PRIV_UNIT_PASS##\n");
        return 0;
    }
    return 1;
}
