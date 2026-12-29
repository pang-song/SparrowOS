// phase4_swapon_host_test.cpp — 0.2.3 阶段 4 swapon 入口 / 防呆 / 窗口 claim 验收
//
// 覆盖：
//   · VFS vfs_swapon 路径解析：S_IFBLK 节点经 i_rdev 重定向到共享 bdev inode，
//     tmpfs 文件/目录 -EOPNOTSUPP，未登记 rdev -ENODEV（/dev fixture 注册）；
//   · bdev inode swapon 回调防呆：接受 Linux swap 分区（magic SWAPSPACE2 +
//     version==1 + last_page 合理），显式拒绝 RavenFS v2.0 / ext / ntfs / btrfs
//     等非 swap 分区，失败无全局/窗口/资源残留；
//   · 成功 swapon：构造单 interval → swap_storage_t::swapon 启用 area 0、登记
//     gendisk 区 claim；8B 引擎头写入 bootbits 0..7 且 Linux 头字段不变；
//     swap_global_status_snapshot 字段与 storage 对账；
//   · /dev 节点注册（整盘 + 分区重叠）不写区间 claim；真正 claim 才查重叠；
//     重复/重叠 swapon 被拒且原 storage/窗口零变化；
//   · bdev_unregister 对覆盖 claim 的 entry（分区与原整盘）返回 -EBUSY，非
//     重叠分区可正常注销；swapoff 清 claim 后可注销并回收资源。

#include "fs/bdev/bdev.h"
#include "block_device.hpp"
#include "kblk_fake_disk.h"

#include "ummu/ummu.h"
#include "ummu/swap.hpp"
#include "memory/FreePagesAllocator.h"
#include "memory/main_phyaddr_access_window.h"
#include "vfs/vfs.h"
#include "vfs/open.h"
#include "vfs/fd_table.h"
#include "fs/tmpfs/tmpfs.h"
#include "fs/tmpfs/tmpfs_pages.h"
#include "abi/usercall_abi.h"
#include "Scheduler/process.h"
#include "Scheduler/sleep_sync.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <atomic>
#include <chrono>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <unordered_map>
#include <functional>
#include "swap_fake_disk.h"

/* ── 宿主 krwlock / kmutex 桩（与 bdev_vfs_host_test 同款）── */
namespace {
std::mutex g_rw_registry_lock;
std::unordered_map<const krwlock*, std::shared_mutex*> g_rw_registry;
std::shared_mutex& rw_of(const krwlock* k) {
    std::lock_guard<std::mutex> g(g_rw_registry_lock);
    auto it = g_rw_registry.find(k);
    if (it != g_rw_registry.end()) return *it->second;
    auto* m = new std::shared_mutex();
    g_rw_registry.emplace(k, m);
    return *m;
}
std::mutex g_mx_registry_lock;
std::unordered_map<const kmutex*, std::mutex*> g_mx_registry;
std::mutex& mx_of(const kmutex* k) {
    std::lock_guard<std::mutex> g(g_mx_registry_lock);
    auto it = g_mx_registry.find(k);
    if (it != g_mx_registry.end()) return *it->second;
    auto* m = new std::mutex();
    g_mx_registry.emplace(k, m);
    return *m;
}
} // namespace

void krwlock::lock_shared()  { rw_of(this).lock_shared(); }
void krwlock::unlock_shared(){ rw_of(this).unlock_shared(); }
void krwlock::lock()         { rw_of(this).lock(); }
void krwlock::unlock()       { rw_of(this).unlock(); }
uint32_t krwlock::waiter_count() { return 0; }
void     kmutex::lock()       { mx_of(this).lock(); }
bool     kmutex::try_lock()   { return mx_of(this).try_lock(); }
void     kmutex::unlock()     { mx_of(this).unlock(); }
uint32_t kmutex::waiter_count(){ return 0; }

/* tmpfs 页数据面 OS 钩子：走共享 FPA 宿主桩，保证与 swap 引擎/frame 对账一致。 */
extern "C" uint64_t tmpfs_frame_alloc()
{
    phyaddr_t pa = 0;
    if (FreePagesAllocator::alloc(4096, BUDDY_ALLOC_EXACT,
                                  page_state_t::user_file, &pa) < 0) {
        return 0;
    }
    return static_cast<uint64_t>(pa);
}
extern "C" void tmpfs_frame_free(uint64_t paddr)
{
    if (paddr != 0) {
        (void)FreePagesAllocator::free(static_cast<phyaddr_t>(paddr), 4096,
                                       /*exact=*/true);
    }
}
extern "C" void* tmpfs_frame_map(uint64_t paddr)
{
    return reinterpret_cast<void*>(static_cast<uintptr_t>(paddr));
}
extern "C" uint64_t tmpfs_time_us() { return 1234567; }

extern int g_host_fpa_frames_outstanding;
extern uint64_t g_host_fpa_free_calls;
extern uint64_t g_host_fpa_bad_frees;
extern uint64_t g_host_fpa_outstanding_bytes;
extern uint64_t g_host_fpa_alloc_calls;
extern int g_host_fpa_fail_at;
extern int g_host_fpa_fail_rc;
extern int g_host_fpa_fail_repeat;
extern uint64_t g_host_fpa_free_pages;
extern uint64_t g_host_fpa_total_pages;
extern bool g_host_block_if_equal_blocking;
extern uint64_t g_host_bq_pop_all_calls;
extern uint64_t g_host_block_if_equal_sleep_entries;
extern uint64_t g_host_block_if_equal_timeouts;
extern void host_fake_as_reset();

namespace {

constexpr uint64_t kPage = 4096;
int g_pass = 0;
int g_fail = 0;
void check(bool ok, const char* what) {
    if (ok) ++g_pass;
    else { ++g_fail; std::printf("##PHASE4_SWAPON_FAIL## %s\n", what); }
}
void check_u64(uint64_t got, uint64_t want, const char* what) {
    if (got == want) ++g_pass;
    else {
        ++g_fail;
        std::printf("##PHASE4_SWAPON_FAIL## %s: got=%llu want=%llu\n", what,
                    (unsigned long long)got, (unsigned long long)want);
    }
}
void check_i64(int64_t got, int64_t want, const char* what) {
    if (got == want) ++g_pass;
    else {
        ++g_fail;
        std::printf("##PHASE4_SWAPON_FAIL## %s: got=%lld want=%lld\n", what,
                    (long long)got, (long long)want);
    }
}

struct fake_disk_ctx {
    kblk_test::fake_gendisk d;
    std::vector<uint8_t> data;
    uint32_t lbs = 4096;
    uint64_t cap_lbas = 0;
    uint64_t bytes = 0;

    void setup(uint32_t lbs_, uint64_t cap_) {
        lbs = lbs_;
        cap_lbas = cap_;
        bytes = cap_ * lbs_;
        data.assign(static_cast<size_t>(bytes), 0);
        d.lim.logical_block_size = lbs;
        d.lim.max_hw_bytes = 1u << 20;
        d.lim.dma_alignment = 0;
        d.lim.max_inflight = 16;
        d.cap = cap_;
        d.backing = data.data();
        d.backing_bytes = bytes;
    }
};

void put_u32(std::vector<uint8_t>& buf, size_t off, uint32_t v)
{
    buf[off + 0] = static_cast<uint8_t>(v & 0xffu);
    buf[off + 1] = static_cast<uint8_t>((v >> 8) & 0xffu);
    buf[off + 2] = static_cast<uint8_t>((v >> 16) & 0xffu);
    buf[off + 3] = static_cast<uint8_t>((v >> 24) & 0xffu);
}

void craft_linux_swap(std::vector<uint8_t>& data, uint64_t window_off_bytes,
                      uint64_t window_bytes)
{
    std::memset(data.data() + window_off_bytes, 0, kPage);
    put_u32(data, window_off_bytes + 1024, 1); /* version */
    put_u32(data, window_off_bytes + 1028,
            static_cast<uint32_t>(window_bytes / kPage - 1)); /* last_page */
    static const uint8_t uuid[16] = {
        0x10, 0x21, 0x32, 0x43, 0x54, 0x65, 0x76, 0x87,
        0x98, 0xa9, 0xba, 0xcb, 0xdc, 0xed, 0xfe, 0x0f
    };
    std::memcpy(data.data() + window_off_bytes + 1036, uuid, sizeof uuid);
    static const char magic[10] = {'S','W','A','P','S','P','A','C','E','2'};
    std::memcpy(data.data() + window_off_bytes + 4086, magic, sizeof magic);
}

void craft_ext(std::vector<uint8_t>& data, uint64_t off)
{
    std::memset(data.data() + off, 0, kPage);
    data[off + 1080] = 0x53;
    data[off + 1081] = 0xEF;
}

void craft_ntfs(std::vector<uint8_t>& data, uint64_t off)
{
    std::memset(data.data() + off, 0, kPage);
    static const char m[8] = {'N','T','F','S',' ',' ',' ',' '};
    std::memcpy(data.data() + off + 3, m, sizeof m);
}

void craft_ravenfs(std::vector<uint8_t>& data, uint64_t off)
{
    std::memset(data.data() + off, 0, kPage);
    static const uint8_t m[8] = {'R','A','V','E','N','F','S',0};
    std::memcpy(data.data() + off, m, sizeof m);
    put_u32(data, off + 32, 0);   /* RAVENFS_VERSION v2.0 */
}

vfs_view_t* make_view(vfsmount_t** out_mnt)
{
    vfs_view_t* view = vfs_view_create();
    tmpfs_mount_opts_t opts{ 2048, 512 };
    vfsmount_t* mnt = nullptr;
    check(view != nullptr, "fixture: view_create");
    if (view) {
        check(vfs_mount_tmpfs(view, "/", &opts, &mnt) == 0,
              "fixture: mount tmpfs /");
    }
    if (out_mnt) *out_mnt = mnt;
    return view;
}

bool make_node(vfs_view_t* view, const char* name, uint32_t rdev)
{
    char path[128];
    std::snprintf(path, sizeof path, "/dev/%s", name);
    return vfs_mknod(view, {nullptr, path},
                     static_cast<uint32_t>(S_IFBLK) | 0660u, rdev) == 0;
}

uint32_t active_storage_count()
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < SWAP_MAX_STORAGES; ++i)
        if (global_swap_storages[i] != nullptr) ++n;
    return n;
}

void test_swapon_entry()
{
    const int base_frames = g_host_fpa_frames_outstanding;
    vfsmount_t* mnt = nullptr;
    vfs_view_t* view = make_view(&mnt);
    if (!view || !mnt) return;

    fake_disk_ctx fd{};
    fd.setup(4096, 128);   /* 128 x 4K = 512 KiB fake disk */
    uint32_t whole_rdev = 0;
    check(bdev_register(&fd.d, "swp0", &whole_rdev) == 0 && whole_rdev != 0,
          "fixture: register whole disk");

    struct part_t {
        const char* name;
        uint64_t start;
        uint64_t nr;
        uint32_t rdev;
    };
    part_t parts[] = {
        {"swap_ok",  8, 16, 0},
        {"raven",   24, 16, 0},
        {"ext",     40, 16, 0},
        {"ntfs",    56, 16, 0},
        {"btrfs",   72, 16, 0},
        {"overlap",  8,  8, 0},
    };
    for (part_t& p : parts) {
        check(bdev_register_window(&fd.d, p.start, p.nr, p.name, &p.rdev) == 0,
              "fixture: register partition window");
    }
    check(fd.d.window_count() == 0,
          "fixture: /dev registrations do not write gendisk claims");

    /* 填充各分区首 4096B 签名。 */
    craft_linux_swap(fd.data, parts[0].start * kPage, parts[0].nr * kPage);
    craft_ravenfs(fd.data, parts[1].start * kPage);
    craft_ext(fd.data, parts[2].start * kPage);
    craft_ntfs(fd.data, parts[3].start * kPage);
    std::memset(fd.data.data() + parts[4].start * kPage, 0, kPage); /* btrfs 首页无 swap magic */
    craft_linux_swap(fd.data, parts[5].start * kPage, parts[5].nr * kPage);

    check(vfs_mkdir(view, nullptr, "/dev", 0755u) == 0, "fixture: mkdir /dev");
    for (part_t& p : parts) {
        check(make_node(view, p.name, p.rdev), "fixture: mknod partition node");
    }
    check(make_node(view, "unreg", 0),
          "fixture: mknod unregistered block node");
    file_t* plain = nullptr;
    check(vfs_open(view, {nullptr, "/dev/plain"},
                   {O_CREAT | O_RDWR, 0644}, &plain) == 0 && plain != nullptr,
          "fixture: create tmpfs regular file");
    if (plain) vfs_file_put(plain);

    /* ── 0. vfs_swapoff 路径解析/防呆（与 swapon 对称）── */
    check_i64(vfs_swapoff(view, {nullptr, "/dev/plain"}, 0),
              -static_cast<int>(EOPNOTSUPP),
              "swapoff: tmpfs regular -EOPNOTSUPP");
    check_i64(vfs_swapoff(view, {nullptr, "/dev"}, 0),
              -static_cast<int>(EOPNOTSUPP),
              "swapoff: directory -EOPNOTSUPP");
    check_i64(vfs_swapoff(view, {nullptr, "/dev/missing"}, 0),
              -static_cast<int>(ENOENT),
              "swapoff: missing path -ENOENT");
    check_i64(vfs_swapoff(view, {nullptr, "/dev/swap_ok"}, 1),
              -static_cast<int>(EINVAL),
              "swapoff: nonzero flags -EINVAL");
    check_i64(vfs_swapoff(view, {nullptr, "/dev/swap_ok"}, 0),
              -static_cast<int>(EINVAL),
              "swapoff: not-enabled bdev -EINVAL");
    check_i64(vfs_swapoff(view, {nullptr, "/dev/unreg"}, 0),
              -static_cast<int>(ENODEV),
              "swapoff: unregistered rdev -ENODEV");

    /* ── 1. 防呆：非 Linux swap 一律 -EINVAL，无残留 ── */
    check_i64(vfs_swapon(view, {nullptr, "/dev/raven"}, 0),
              -static_cast<int>(EINVAL), "swapon: reject RavenFS v2.0");
    check_i64(vfs_swapon(view, {nullptr, "/dev/ext"}, 0),
              -static_cast<int>(EINVAL), "swapon: reject ext");
    check_i64(vfs_swapon(view, {nullptr, "/dev/ntfs"}, 0),
              -static_cast<int>(EINVAL), "swapon: reject ntfs");
    check_i64(vfs_swapon(view, {nullptr, "/dev/btrfs"}, 0),
              -static_cast<int>(EINVAL), "swapon: reject btrfs/non-swap");
    check_u64(active_storage_count(), 0, "swapon: rejects leave global empty");
    check(fd.d.window_count() == 0, "swapon: rejects leave gendisk claims empty");

    check_i64(vfs_swapon(view, {nullptr, "/dev/plain"}, 0),
              -static_cast<int>(EOPNOTSUPP), "swapon: tmpfs regular -EOPNOTSUPP");
    check_i64(vfs_swapon(view, {nullptr, "/dev"}, 0),
              -static_cast<int>(EOPNOTSUPP), "swapon: directory -EOPNOTSUPP");
    check_i64(vfs_swapon(view, {nullptr, "/dev/missing"}, 0),
              -static_cast<int>(ENOENT), "swapon: missing path -ENOENT");
    check_i64(vfs_swapon(view, {nullptr, "/dev/swap_ok"}, 1),
              -static_cast<int>(EINVAL), "swapon: nonzero flags -EINVAL");

    /* ── 2. 合法 Linux swap：启用 storage + 写 8B 引擎头 + 登记 claim ── */
    const uint8_t ver_before = fd.data[parts[0].start * kPage + 1024];
    const uint8_t magic_before = fd.data[parts[0].start * kPage + 4086];
    check_i64(vfs_swapon(view, {nullptr, "/dev/swap_ok"}, 0), 0,
              "swapon: accept Linux swap partition");
    check_u64(active_storage_count(), 1, "swapon: one active storage");
    swap_storage_t* stg = global_swap_storages[0];
    check(stg != nullptr, "swapon: published at area 0");
    if (stg != nullptr) {
        check(stg->is_active(), "swapon: storage active");
        check_u64(stg->total_slots(), 16, "swapon: total_slots 16");
        check_u64(stg->free_slots(), 15, "swapon: slot0 header reserved");
        check_u64(stg->swapped_chunks(), 0, "swapon: swapped_chunks 0");
    }
    check(fd.d.window_count() == 1, "swapon: one gendisk claim registered");
    check(ummu::swap_detail::header_valid(
              fd.data.data() + parts[0].start * kPage),
          "swapon: 8B engine header written at bootbits");
    check(fd.data[parts[0].start * kPage + 1024] == ver_before &&
              fd.data[parts[0].start * kPage + 4086] == magic_before,
          "swapon: Linux swap header fields untouched");

    swap_storage_status_t sts[SWAP_MAX_STORAGES];
    uint32_t sn = 0;
    check(swap_global_status_snapshot(sts, SWAP_MAX_STORAGES, &sn) == 0 &&
              sn == 1,
          "swapstat: snapshot returns one active area");
    if (sn == 1) {
        check_u64(sts[0].area_id, 0, "swapstat: area_id 0");
        check(sts[0].active, "swapstat: active=1");
        check_u64(sts[0].total_slots, 16, "swapstat: total_slots 16");
        check_u64(sts[0].free_slots, 15, "swapstat: free_slots 15");
        check_u64(sts[0].swapped_chunks, 0, "swapstat: swapped_chunks 0");
    }

    /* ── 3. 重叠/重复 swapon 被拒且回滚，原 storage/窗口不变 ── */
    check_i64(vfs_swapon(view, {nullptr, "/dev/overlap"}, 0),
              -static_cast<int>(EBUSY),
              "swapon: overlapping partition -EBUSY");
    check_u64(active_storage_count(), 1, "swapon: overlap keeps one storage");
    check(fd.d.window_count() == 1, "swapon: overlap keeps one claim");
    check(global_swap_storages[0] == stg, "swapon: original storage unchanged");

    check_i64(vfs_swapon(view, {nullptr, "/dev/swap_ok"}, 0),
              -static_cast<int>(EEXIST),
              "swapon: duplicate exact window -EEXIST");
    check_u64(active_storage_count(), 1, "swapon: duplicate keeps one storage");
    check(fd.d.window_count() == 1, "swapon: duplicate keeps one claim");

    /* ── 4. claim 保护 bdev 生命周期：重叠 entry 撤销 -EBUSY，非重叠可撤 ── */
    check_i64(bdev_unregister(parts[0].rdev),
              -static_cast<int>(EBUSY),
              "unregister: claimed swap partition -EBUSY");
    check_i64(bdev_unregister(whole_rdev),
              -static_cast<int>(EBUSY),
              "unregister: whole disk overlapping claim -EBUSY");
    check_i64(bdev_unregister(parts[1].rdev), 0,
              "unregister: non-overlapping partition succeeds");

    /* ── 5. 运行期路径 swapoff：非空排干 + 失败回滚可重试 + 对象释放 ── */
    {
        content_host_t* h = nullptr;
        check(ummu_host_zero_create(kPage, &h) == 0 && h != nullptr,
              "swapoff-path: create pure host");
        chunk* c = nullptr;
        if (h != nullptr) {
            check(h->ops->chunk_load_or_found(h, 0, &c) == 0 && c != nullptr,
                  "swapoff-path: load resident chunk");
        }
        if (h != nullptr && c != nullptr) {
            uint8_t* p = reinterpret_cast<uint8_t*>(
                static_cast<uintptr_t>(PHYACC_VA(c->real_address)));
            for (uint64_t i = 0; i < kPage; ++i)
                p[i] = static_cast<uint8_t>(0x6C ^ (i & 0xFFu) ^
                                            static_cast<uint8_t>(i >> 8));
            ummu_chunk_put(h, c, 0);

            swap_bio b{};
            b.c = c; b.host = h; b.dir = swap_bio_dir::out;
            b.order = 0; b.page_state = h->page_state;
            check(stg != nullptr && stg->swapout_async(&b) == 0 &&
                      stg->swapout_wait(&b) == 0,
                  "swapoff-path: swapout chunk to disk");
            const uint64_t slot_enc = c->real_address;
            check(c->state() == ummu::chunk_state::swapped &&
                      stg != nullptr && stg->free_slots() == 14 &&
                      stg->swapped_chunks() == 1,
                  "swapoff-path: chunk SWAPPED occupies 1 slot");

            /* 失败注入：FPA 首帧分配 -ENOMEM → 入口回滚，entry 保留可重试。 */
            check(g_host_fpa_fail_at == 0, "swapoff-path: FPA injection clear");
            g_host_fpa_fail_at =
                static_cast<int>(g_host_fpa_alloc_calls + 1);
            g_host_fpa_fail_rc = -static_cast<int>(ENOMEM);
            g_host_fpa_fail_repeat = 0;
            const int frc = vfs_swapoff(view, {nullptr, "/dev/swap_ok"}, 0);
            g_host_fpa_fail_at = 0;
            g_host_fpa_fail_rc = -static_cast<int>(ENOMEM);
            check_i64(frc, -static_cast<int>(ENOMEM),
                      "swapoff-path: FPA fail returns -ENOMEM");
            check(stg != nullptr && stg->is_active() &&
                      stg->swapped_chunks() == 1 &&
                      stg->free_slots() == 14 &&
                      c->state() == ummu::chunk_state::swapped &&
                      c->real_address == slot_enc &&
                      !c->has_flag(ummu::chunk_flags::kOnDma) &&
                      c->pin_count == 0,
                  "swapoff-path: failed swapoff leaves storage/chunk intact");
            check(active_storage_count() == 1 &&
                      global_swap_storages[0] == stg &&
                      fd.d.window_count() == 1,
                  "swapoff-path: failed swapoff keeps global/window");
            inode_t* bino = nullptr;
            check(bdev_lookup_inode(parts[0].rdev, &bino) == 0 &&
                      bino != nullptr,
                  "swapoff-path: lookup bdev inode for entry check");
            if (bino != nullptr) {
                bdev_entry_t* be = bdev_i(bino)->entry;
                check(be != nullptr && be->swap_storage == stg &&
                          !be->swapoff_busy,
                      "swapoff-path: failed swapoff keeps entry pointer, clears busy");
                vfs_inode_put(bino);
            }
            check_i64(bdev_unregister(parts[0].rdev),
                      -static_cast<int>(EBUSY),
                      "swapoff-path: unregister still -EBUSY after failure");

            /* 清除注入后重试成功：全量换入、清 entry、释放 storage。 */
            check_i64(vfs_swapoff(view, {nullptr, "/dev/swap_ok"}, 0), 0,
                      "swapoff-path: retry succeeds non-empty drain");
            check_u64(active_storage_count(), 0,
                      "swapoff-path: global table empty after path swapoff");
            check(fd.d.window_count() == 0,
                      "swapoff-path: gendisk claims removed after path swapoff");
            check(c->state() == ummu::chunk_state::resident &&
                      c->real_address != slot_enc &&
                      !c->has_flag(ummu::chunk_flags::kOnDma) &&
                      c->pin_count == 0,
                  "swapoff-path: chunk restored RESIDENT with new paddr");
            bool data_ok = true;
            const uint8_t* q = reinterpret_cast<const uint8_t*>(
                static_cast<uintptr_t>(PHYACC_VA(c->real_address)));
            for (uint64_t i = 0; i < kPage; ++i) {
                const uint8_t want = static_cast<uint8_t>(
                    0x6C ^ (i & 0xFFu) ^ static_cast<uint8_t>(i >> 8));
                if (q[i] != want) { data_ok = false; break; }
            }
            check(data_ok, "swapoff-path: swapin data matches pattern");
            inode_t* bino2 = nullptr;
            check(bdev_lookup_inode(parts[0].rdev, &bino2) == 0 &&
                      bino2 != nullptr,
                  "swapoff-path: lookup bdev inode after success");
            if (bino2 != nullptr) {
                bdev_entry_t* be = bdev_i(bino2)->entry;
                check(be != nullptr && be->swap_storage == nullptr &&
                          !be->swapoff_busy,
                      "swapoff-path: entry pointer cleared, no dangling storage");
                vfs_inode_put(bino2);
            }
            check_i64(vfs_swapoff(view, {nullptr, "/dev/swap_ok"}, 0),
                      -static_cast<int>(EINVAL),
                      "swapoff-path: repeat swapoff -EINVAL");
            stg = nullptr;
        }
        if (h != nullptr) check(ummu_host_put(h) == 0, "swapoff-path: release host");
        check_u64(g_host_fpa_bad_frees, 0, "swapoff-path: no bad frees");
    }
    check_u64(active_storage_count(), 0, "cleanup: global table empty");
    check(fd.d.window_count() == 0, "cleanup: gendisk claims removed");

    check_i64(bdev_unregister(parts[0].rdev), 0,
              "cleanup: claimed partition unregister after swapoff");
    check_i64(bdev_unregister(parts[2].rdev), 0, "cleanup: ext partition");
    check_i64(bdev_unregister(parts[3].rdev), 0, "cleanup: ntfs partition");
    check_i64(bdev_unregister(parts[4].rdev), 0, "cleanup: btrfs partition");
    check_i64(bdev_unregister(parts[5].rdev), 0, "cleanup: overlap partition");
    check_i64(bdev_unregister(whole_rdev), 0, "cleanup: whole disk");

    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(base_frames), "cleanup: no FPA frame leak");

    vfs_view_put(view);
}

/* OFF-E-02/03 并发面：bdev swapoff_busy 认领 + 重复 swapoff -EBUSY +
 * unregister busy + gated 非空排干成功，验证 entry 不残留悬空指针。 */
void test_swapoff_entry_concurrent_busy()
{
    const int base_frames = g_host_fpa_frames_outstanding;
    vfsmount_t* mnt = nullptr;
    vfs_view_t* view = make_view(&mnt);
    if (!view || !mnt) return;

    std::vector<uint8_t> gback(2048 * 512, 0);
    kblk_test::gated_fake_disk gd;
    gd.cap = 2048;
    gd.lim = kblk::limits{};
    gd.lim.logical_block_size = 512;
    gd.lim.max_hw_bytes = 8192;
    gd.lim.dma_alignment = 4096;
    gd.lim.max_inflight = 16;
    gd.backing = gback.data();
    gd.backing_bytes = gback.size();
    gd.open_gate();
    gd.reset_stats();

    const uint64_t pages = 16;
    const uint64_t nr_lbas = pages * 8; /* 16 x 4K @ lbs512 */
    craft_linux_swap(gback, 0, pages * kPage);
    uint32_t rdev = 0;
    check(bdev_register_window(&gd, 0, nr_lbas, "gate", &rdev) == 0 &&
              rdev != 0,
          "entry-busy: register gated swap window");
    check(vfs_mkdir(view, nullptr, "/dev", 0755u) == 0,
          "entry-busy: mkdir /dev");
    check(make_node(view, "gate", rdev), "entry-busy: mknod /dev/gate");

    check_i64(vfs_swapon(view, {nullptr, "/dev/gate"}, 0), 0,
              "entry-busy: swapon gated window");
    swap_storage_t* stg = global_swap_storages[0];
    check(stg != nullptr && stg->area_id() == 0 && gd.window_count() == 1,
          "entry-busy: storage active area0 + claim");

    content_host_t* h = nullptr;
    check(ummu_host_zero_create(kPage, &h) == 0 && h != nullptr,
          "entry-busy: host create");
    chunk* c = nullptr;
    if (h != nullptr) {
        check(h->ops->chunk_load_or_found(h, 0, &c) == 0 && c != nullptr,
              "entry-busy: chunk load");
    }
    if (h != nullptr && c != nullptr && stg != nullptr) {
        uint8_t* p = reinterpret_cast<uint8_t*>(
            static_cast<uintptr_t>(PHYACC_VA(c->real_address)));
        for (uint64_t i = 0; i < kPage; ++i)
            p[i] = static_cast<uint8_t>(0x5E ^ (i & 0xFFu) ^
                                        static_cast<uint8_t>(i >> 8));
        ummu_chunk_put(h, c, 0);
        swap_bio b{};
        b.c = c; b.host = h; b.dir = swap_bio_dir::out; b.order = 0;
        b.page_state = h->page_state;
        check(stg->swapout_async(&b) == 0 && stg->swapout_wait(&b) == 0,
              "entry-busy: swapout chunk");
        const uint64_t slot = c->real_address;

        /* 直接 inode_ops 面：flags!=0 -> -EINVAL，无状态改动。 */
        inode_t* bino = nullptr;
        check(bdev_lookup_inode(rdev, &bino) == 0 && bino != nullptr &&
                  bino->i_op != nullptr && bino->i_op->swapoff != nullptr,
              "entry-busy: lookup bdev inode_ops::swapoff");
        if (bino != nullptr) {
            check_i64(bino->i_op->swapoff(bino, 1),
                      -static_cast<int>(EINVAL),
                      "entry-busy: inode_ops flags!=0 -EINVAL");
            check(stg->is_active() && c->state() == ummu::chunk_state::swapped &&
                      c->real_address == slot,
                  "entry-busy: flags reject leaves state unchanged");
            vfs_inode_put(bino);
        }

        gd.reset_stats();
        gd.close_gate();
        int rc_first = -999;
        std::thread ta([&] {
            rc_first = vfs_swapoff(view, {nullptr, "/dev/gate"}, 0);
        });
        check(gd.wait_for_issued_at_least(1, 5000),
              "entry-busy: first vfs_swapoff in gated I/O");
        check_i64(vfs_swapoff(view, {nullptr, "/dev/gate"}, 0),
                  -static_cast<int>(EBUSY),
                  "entry-busy: concurrent vfs_swapoff -EBUSY");
        check_i64(bdev_unregister(rdev), -static_cast<int>(EBUSY),
                  "entry-busy: unregister -EBUSY while busy");
        inode_t* bino2 = nullptr;
        check(bdev_lookup_inode(rdev, &bino2) == 0 && bino2 != nullptr,
              "entry-busy: lookup during busy");
        if (bino2 != nullptr) {
            bdev_entry_t* be = bdev_i(bino2)->entry;
            check(be != nullptr && be->swapoff_busy &&
                      be->swap_storage == stg,
                  "entry-busy: entry swapoff_busy=true, pointer intact");
            vfs_inode_put(bino2);
        }
        check(c->state() == ummu::chunk_state::swapped &&
                  c->real_address == slot &&
                  c->has_flag(ummu::chunk_flags::kOnDma),
              "entry-busy: gated swapoff deferred commit");

        gd.open_gate();
        ta.join();
        check_i64(rc_first, 0, "entry-busy: first vfs_swapoff succeeds");
        check(active_storage_count() == 0 && gd.window_count() == 0,
              "entry-busy: global/window cleared");
        check(c->state() == ummu::chunk_state::resident,
              "entry-busy: chunk resident after commit");
        bool data_ok = true;
        const uint8_t* q = reinterpret_cast<const uint8_t*>(
            static_cast<uintptr_t>(PHYACC_VA(c->real_address)));
        for (uint64_t i = 0; i < kPage; ++i) {
            const uint8_t want = static_cast<uint8_t>(
                0x5E ^ (i & 0xFFu) ^ static_cast<uint8_t>(i >> 8));
            if (q[i] != want) { data_ok = false; break; }
        }
        check(data_ok, "entry-busy: data matches pattern");
        inode_t* bino3 = nullptr;
        check(bdev_lookup_inode(rdev, &bino3) == 0 && bino3 != nullptr,
              "entry-busy: lookup after success");
        if (bino3 != nullptr) {
            bdev_entry_t* be = bdev_i(bino3)->entry;
            check(be != nullptr && be->swap_storage == nullptr &&
                      !be->swapoff_busy,
                  "entry-busy: entry cleared after success");
            vfs_inode_put(bino3);
        }
        check_i64(vfs_swapoff(view, {nullptr, "/dev/gate"}, 0),
                  -static_cast<int>(EINVAL),
                  "entry-busy: repeat swapoff -EINVAL");
        check_i64(bdev_unregister(rdev), 0,
                  "entry-busy: unregister succeeds after swapoff");
    }
    if (h != nullptr) (void)ummu_host_put(h);
    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(base_frames),
              "entry-busy: FPA balanced");
    vfs_view_put(view);
}

/* C-OFF-04 / tmpfs truncate busy 等待：swapoff Phase1 latch SWAPPED chunk 期间
 * vfs_truncate 必须在锁外 page_wait 等落地后删页，不残留 RESIDENT 页/不漏帧。 */
void test_tmpfs_truncate_waits_for_swapoff()
{
    const int base_frames = g_host_fpa_frames_outstanding;
    vfsmount_t* mnt = nullptr;
    vfs_view_t* view = make_view(&mnt);
    if (!view || !mnt) return;

    std::vector<uint8_t> gback(2048 * 512, 0);
    kblk_test::gated_fake_disk gd;
    gd.cap = 2048;
    gd.lim = kblk::limits{};
    gd.lim.logical_block_size = 512;
    gd.lim.max_hw_bytes = 8192;
    gd.lim.dma_alignment = 4096;
    gd.lim.max_inflight = 16;
    gd.backing = gback.data();
    gd.backing_bytes = gback.size();
    gd.open_gate();
    gd.reset_stats();

    const uint64_t pages = 16;
    craft_linux_swap(gback, 0, pages * kPage);
    uint32_t rdev = 0;
    check(bdev_register_window(&gd, 0, pages * 8, "tg", &rdev) == 0 &&
              rdev != 0,
          "tmpfs-off: register gated swap window");
    check(vfs_mkdir(view, nullptr, "/dev", 0755u) == 0,
          "tmpfs-off: mkdir /dev");
    check(make_node(view, "tg", rdev), "tmpfs-off: mknod /dev/tg");
    check_i64(vfs_swapon(view, {nullptr, "/dev/tg"}, 0), 0,
              "tmpfs-off: swapon");

    file_t* f = nullptr;
    check(vfs_open(view, {nullptr, "/trunc"},
                   {O_CREAT | O_RDWR, 0644}, &f) == 0 && f != nullptr,
          "tmpfs-off: create /trunc");
    inode_t* ino = f ? f->f_inode : nullptr;
    bool ok = (ino != nullptr);
    if (ok) {
        uint8_t wbuf[4096];
        for (uint64_t i = 0; i < sizeof wbuf; ++i)
            wbuf[i] = static_cast<uint8_t>(0x2D ^ (i & 0xFFu) ^
                                           static_cast<uint8_t>(i >> 8));
        ok = (tmpfs_pages_write(ino, 0, wbuf, sizeof wbuf) == 4096);
    }
    chunk* c = nullptr;
    if (ok) {
        spinlock_interrupt_about_guard g(ino->host.lock);
        c = content_host_tree(&ino->host)->pages.find(0);
        if (c != nullptr) chunk_clear_accessed(c);
    }
    content_mem_wiring_result wr{};
    ok = ok && c != nullptr && ino->host.ops->mem_wiring != nullptr &&
         ino->host.ops->mem_wiring(&ino->host, 1, &wr) == 0 &&
         wr.reclaimed_pages == 1 &&
         c->state() == ummu::chunk_state::swapped;
    check(ok, "tmpfs-off: tmpfs page swapped out");
    check(global_swap_storages[0] != nullptr &&
              global_swap_storages[0]->swapped_chunks() == 1,
          "tmpfs-off: storage sees 1 swapped chunk");
    if (!ok || c == nullptr) {
        if (f) vfs_file_put(f);
        vfs_view_put(view);
        return;
    }

    g_host_block_if_equal_blocking = true;
    g_host_block_if_equal_sleep_entries = 0;
    g_host_block_if_equal_timeouts = 0;
    const uint64_t bq0 = g_host_bq_pop_all_calls;
    gd.reset_stats();
    gd.close_gate();
    int rc_off = -999;
    std::thread toff([&] {
        rc_off = vfs_swapoff(view, {nullptr, "/dev/tg"}, 0);
    });
    check(gd.wait_for_issued_at_least(1, 5000),
          "tmpfs-off: swapoff reached gated Phase4 I/O");
    check(c->state() == ummu::chunk_state::swapped &&
              c->has_flag(ummu::chunk_flags::kOnDma) &&
              c->pin_count == 1,
          "tmpfs-off: chunk latched by swapoff");

    int rc_trunc = -999;
    std::thread ttr([&] {
        rc_trunc = vfs_truncate(view, nullptr, "/trunc", 0);
    });
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::seconds(5);
    bool slept = false;
    while (std::chrono::steady_clock::now() < deadline) {
        if (__atomic_load_n(&g_host_block_if_equal_sleep_entries,
                            __ATOMIC_ACQUIRE) >= 1) {
            slept = true;
            break;
        }
        std::this_thread::yield();
    }
    check(slept, "tmpfs-off: truncate waits on page_wait for busy SWAPPED");
    check(c->state() == ummu::chunk_state::swapped &&
              c->has_flag(ummu::chunk_flags::kOnDma),
          "tmpfs-off: truncate did not skip/erase latched record");
    gd.open_gate();
    toff.join();
    ttr.join();
    check_i64(rc_off, 0, "tmpfs-off: swapoff succeeds");
    check_i64(rc_trunc, 0, "tmpfs-off: truncate succeeds after wake");
    check_u64(g_host_block_if_equal_timeouts, 0,
              "tmpfs-off: no page_wait timeout");
    check(g_host_bq_pop_all_calls > bq0,
          "tmpfs-off: swapoff wake_page_wait fired");
    bool gone = false;
    {
        spinlock_interrupt_about_guard g(ino->host.lock);
        gone = (content_host_tree(&ino->host)->pages.find(0) == nullptr &&
                content_host_tree(&ino->host)->pages.nr_entries() == 0);
    }
    check(gone, "tmpfs-off: truncate removed swapped-in page (no residue)");
    check(active_storage_count() == 0 && gd.window_count() == 0,
          "tmpfs-off: swapoff deactivated clean");
    check_u64(static_cast<uint64_t>(g_host_fpa_frames_outstanding),
              static_cast<uint64_t>(base_frames),
              "tmpfs-off: FPA balanced after truncate wake");

    g_host_block_if_equal_blocking = false;
    vfs_file_put(f);
    check(vfs_unlink(view, nullptr, "/trunc") == 0, "tmpfs-off: unlink");
    check_i64(bdev_unregister(rdev), 0, "tmpfs-off: unregister");
    vfs_view_put(view);
}

} // namespace

int main()
{
    check(ummu_init() == 0, "init: ummu_init");
    check(ummu_tree_registry_init(64) == 0, "init: tree registry");
    inode_hash_init(64);
    ummu_anon_max_order_set(0);
    host_fake_as_reset();
    g_host_fpa_total_pages = 2048;
    g_host_fpa_free_pages = 1024;
    g_host_fpa_fail_at = 0;
    g_host_fpa_fail_repeat = 0;
    g_host_fpa_fail_rc = -static_cast<int>(ENOMEM);

    test_swapon_entry();
    test_swapoff_entry_concurrent_busy();
    test_tmpfs_truncate_waits_for_swapoff();

    std::printf("##PHASE4_SWAPON_HOST_RESULT## pass=%d fail=%d\n", g_pass,
                g_fail);
    return g_fail == 0 ? 0 : 1;
}
