/**
 * rfs_trimmed_state.cpp — 卷表 / mount / umount 的实现（M1：无句柄面）。
 *
 * 关键顺序（草案 §7 / §8 + 执行计划 §4.1）：
 *   mount：解析选择器 → 找 gendisk → 控制器 READY → GPT → 几何 → 窗口重叠 →
 *          盘符/容量 → try_pin_fs() → 只读 probe SB → placement new entity。
 *   pin 之后的任何失败都必须 unpin，且槽清零（零副作用）。
 *   umount：析构 entity（它负责提交 + sync）→ unpin_fs() → 清槽。
 *
 * 单线程：只有 kshell 线程调用，无锁（草案 §9）。
 */
#include <cerrno>
#include "rfs_trimmed_state.h"

#include <new>

#include "arch/x86_64/core_hardwares/NVMe/NVMe_surface.h"
#include "gpt.h"                              // kblk::gpt（src/block，非 include 根）
#include "init/ravenfs/rfs_platform.h"
#include "rfs_trimmed_handles.h"
#include "util/OS_utils.h"                    // strlen_in_kernel / strcmp_in_kernel / ksetmem_8
#include "util/uuid.h"
#include "log/vprintkv2.h"
#include "ravenfs/disk_struct_v2.0.h"

/* 本世界（kernel.elf）的环境装配表：定义在 src/fs/rfs_kshell/rfs_platform_kernel.cpp。 */
namespace rfs {
const rfs_env_t* env();
}

namespace rfs_trimmed {

using rfs_kshell::kfs_blkdev;

namespace {

constinit volume_slot g_slots[kSlotCount];

void copy_str(char* dst, uint32_t cap, const char* src)
{
    if (dst == nullptr || cap == 0) return;
    uint32_t n = 0;
    if (src != nullptr) {
        while (src[n] != '\0' && n + 1 < cap) {
            dst[n] = src[n];
            ++n;
        }
    }
    dst[n] = '\0';
}

void set_text(char* dst, uint32_t cap, const char* fmt, ...)
    __attribute__((format(printf, 3, 4)));

void set_text(char* dst, uint32_t cap, const char* fmt, ...)
{
    if (dst == nullptr || cap == 0) return;
    dst[0] = '\0';
    if (fmt == nullptr) return;

    va_list ap;
    va_start(ap, fmt);
    const uint64_t packed = klog::vprintkv2(fmt, ap, dst, cap);
    va_end(ap);

    uint32_t n = (uint32_t)(packed & 0xFFFFFFFFull);
    if (n >= cap) n = cap - 1;
    dst[n] = '\0';
}

void set_reason(char* dst, uint32_t cap, const char* reason)
{
    copy_str(dst, cap, reason);
}

mount_result fail(const char* reason)
{
    mount_result r{};
    set_reason(r.reason, sizeof(r.reason), reason);
    return r;
}

mount_result fail_detail(const char* reason, const char* fmt, ...)
    __attribute__((format(printf, 2, 3)));

mount_result fail_detail(const char* reason, const char* fmt, ...)
{
    mount_result r{};
    set_reason(r.reason, sizeof(r.reason), reason);
    if (fmt != nullptr) {
        va_list ap;
        va_start(ap, fmt);
        const uint64_t packed =
            klog::vprintkv2(fmt, ap, r.detail, (uint32_t)sizeof(r.detail));
        va_end(ap);
        uint32_t n = (uint32_t)(packed & 0xFFFFFFFFull);
        if (n >= sizeof(r.detail)) n = (uint32_t)sizeof(r.detail) - 1;
        r.detail[n] = '\0';
    }
    return r;
}

hold_result hold_fail(const char* reason)
{
    hold_result r{};
    set_reason(r.reason, sizeof(r.reason), reason);
    return r;
}

hold_result hold_fail_detail(const char* reason, const char* fmt, ...)
    __attribute__((format(printf, 2, 3)));

hold_result hold_fail_detail(const char* reason, const char* fmt, ...)
{
    hold_result r{};
    set_reason(r.reason, sizeof(r.reason), reason);
    if (fmt != nullptr) {
        va_list ap;
        va_start(ap, fmt);
        const uint64_t packed =
            klog::vprintkv2(fmt, ap, r.detail, (uint32_t)sizeof(r.detail));
        va_end(ap);
        uint32_t n = (uint32_t)(packed & 0xFFFFFFFFull);
        if (n >= sizeof(r.detail)) n = (uint32_t)sizeof(r.detail) - 1;
        r.detail[n] = '\0';
    }
    return r;
}

const char* ctrl_state_name(NVMe::ctrl_state_t s)
{
    switch (s) {
    case NVMe::CTRL_UNINIT:        return "UNINIT";
    case NVMe::CTRL_ENABLING:      return "ENABLING";
    case NVMe::CTRL_READY:         return "READY";
    case NVMe::CTRL_OFFLINING:     return "OFFLINING";
    case NVMe::CTRL_SHUTTING_DOWN: return "SHUTTING_DOWN";
    case NVMe::CTRL_SHUTDOWN:      return "SHUTDOWN";
    case NVMe::CTRL_FAULT:         return "FAULT";
    default:                       return "?";
    }
}

bool is_digit(char c)
{
    return c >= '0' && c <= '9';
}

/// "nvme<digits>n<digits>" —— 只用于分区选择器的前缀合法性；整盘选择器
/// 不靠字形判定（例如 `nosuchdisk` 要落到 no_such_disk 而不是 bad_device_spec）。
bool looks_like_gendisk(const char* s, size_t n)
{
    if (n < 6) return false;
    if (s[0] != 'n' || s[1] != 'v' || s[2] != 'm' || s[3] != 'e') return false;
    size_t i = 4;
    bool any = false;
    while (i < n && is_digit(s[i])) { any = true; ++i; }
    if (!any || i >= n || s[i] != 'n') return false;
    ++i;
    any = false;
    while (i < n && is_digit(s[i])) { any = true; ++i; }
    return any && i == n;
}

/// 选择器：`<gendisk>` 或 `<gendisk>p<N>`（N 从 1 起）。返回 false = 非法拼法。
/// disk_out 始终得到整盘名（分区选择器去掉 "p<N>" 后缀）。
bool parse_selector(const char* spec, bool* is_part, uint64_t* part_no,
                    char* disk_out, uint32_t disk_cap)
{
    if (spec == nullptr || spec[0] == '\0') return false;
    const size_t len = strlen_in_kernel(spec);
    for (size_t i = 0; i < len; ++i) {
        const char c = spec[i];
        if (c == ':' || c == '@' || c == ' ' || c == '\t') return false;
    }

    size_t p = len;
    for (size_t i = len; i > 0; --i) {
        if (spec[i - 1] == 'p') { p = i - 1; break; }
    }
    if (p == len) {
        // 合法整盘名从不含 'P'；大小写混写（nvme5n1P1）按非法拼法处理，
        // 不能悄悄落到 no_such_disk。
        for (size_t i = 0; i < len; ++i)
            if (spec[i] == 'P') return false;
        *is_part = false;
        *part_no = 0;
        copy_str(disk_out, disk_cap, spec);
        return true;
    }
    if (p == 0 || p + 1 >= len) return false;
    if (!looks_like_gendisk(spec, p)) return false;

    uint64_t v = 0;
    for (size_t i = p + 1; i < len; ++i) {
        if (!is_digit(spec[i])) return false;
        v = v * 10 + (uint64_t)(spec[i] - '0');
        if (v > 0xFFFFFFFFull) return false;
    }
    if (v == 0) return false;

    char prefix[24];
    if (p >= sizeof(prefix)) return false;
    for (size_t i = 0; i < p; ++i) prefix[i] = spec[i];
    prefix[p] = '\0';
    copy_str(disk_out, disk_cap, prefix);

    *is_part = true;
    *part_no = v;
    return true;
}

struct located_disk {
    kblk::gendisk*    disk = nullptr;
    NVMe_Controller*  ctrl = nullptr;
    uint32_t          ctrl_idx = 0;
    const NVMe_Controller::node* node = nullptr;
};

bool find_gendisk(const char* name, located_disk* out)
{
    *out = located_disk{};
    if (NVMe_Controller::node_array == nullptr ||
        NVMe_Controller::controllers_count == 0) {
        return false;
    }
    for (uint32_t i = 0; i < NVMe_Controller::controllers_count; ++i) {
        const NVMe_Controller::node& n = NVMe_Controller::node_array[i];
        NVMe_Controller* c = n.controller;
        if (c == nullptr) continue;
        for (uint32_t j = 0; j < c->get_ns_count(); ++j) {
            kblk::gendisk* d = c->get_gendisk(j);
            if (d == nullptr) continue;
            if (strcmp_in_kernel(d->name(), name) != 0) continue;
            out->disk = d;
            out->ctrl = c;
            out->ctrl_idx = i;
            out->node = &n;
            return true;
        }
    }
    return false;
}

/// 从 `nvme<digits>n<digits>` 只取控制器下标。**只用于诊断**：控制器 offline
/// 后 gendisk 被拆掉，枚举里找不到盘，但控制器对象还在（UNINIT）。这时报
/// `ctrl_not_ready` 比 `no_such_disk` 更接近事实，也符合草案 §7.2 的语义。
/// 它不参与选择器合法性判定（`nosuchdisk` 仍然走 no_such_disk）。
bool ctrl_index_from_name(const char* s, uint32_t* out)
{
    if (s == nullptr || out == nullptr) return false;
    if (!(s[0] == 'n' && s[1] == 'v' && s[2] == 'm' && s[3] == 'e')) return false;
    size_t i = 4;
    uint64_t v = 0;
    bool any = false;
    while (is_digit(s[i])) {
        any = true;
        v = v * 10 + (uint64_t)(s[i] - '0');
        if (v > 0xFFFFull) return false;
        ++i;
    }
    if (!any || s[i] != 'n') return false;
    *out = (uint32_t)v;
    return true;
}

// ── 按 UUID 找卷：只读 probe 一个窗口（v2.2 D14）──────────────────────
enum class uuid_probe : uint8_t {
    match,
    no_match,
    not_rfs,     ///< magic / version / world_base 不符：不是可挂的 RavenFS 窗口
    io_error,    ///< DMA 分配失败或底层读失败
};

uuid_probe probe_window_uuid(kblk::gendisk* disk, uint64_t start, uint64_t nr,
                             const char* win_name, const uint8_t want[16])
{
    if (disk == nullptr) return uuid_probe::io_error;
    const kblk::limits& lim = disk->get_limits();
    const uint32_t lbs = lim.logical_block_size;
    if (lbs == 0 || (4096u % lbs) != 0) return uuid_probe::not_rfs;

    kblk::block_device win;
    if (disk->open_window(win, start, nr, win_name) != kblk::status::ok) {
        return uuid_probe::io_error;
    }

    uint32_t align = lim.dma_alignment;
    if (align < 4096) align = 4096;
    rfs::dma_mem mem{};
    if (!rfs::platform_dma_alloc(4096, align, &mem)) {
        return uuid_probe::io_error;
    }

    const uint64_t sb_lbas = 4096u / lbs;
    const kblk::status ps = win.read(0, sb_lbas, kblk::pbuf_t{mem.pa, 4096});
    uuid_probe res = uuid_probe::io_error;
    if (ps == kblk::status::ok) {
        const auto* sb = static_cast<const RavenSuperblock*>(mem.va);
        if (sb->magic[0] != RFS_SB_MAGIC_W0 || sb->version != RAVENFS_VERSION ||
            sb->world_base_lba * (uint64_t)lbs != 4096u) {
            res = uuid_probe::not_rfs;
        } else {
            res = uuid::equal(sb->uuid, want) ? uuid_probe::match
                                              : uuid_probe::no_match;
        }
    }
    rfs::platform_dma_free(mem);
    return res;
}

/// 按枚举序扫描全部窗口，命中时把 mount_volume 可吃下的 spec 写进 out。
/// io_err 非空时，任何窗口的 I/O 失败都会置 true（用来区分 no_such_uuid
/// 与 probe_io）。
bool scan_for_uuid(const uint8_t want[16], char* spec, uint32_t spec_cap,
                   bool* io_err, uint32_t* candidates)
{
    if (io_err != nullptr) *io_err = false;
    if (candidates != nullptr) *candidates = 0;
    if (NVMe_Controller::node_array == nullptr ||
        NVMe_Controller::controllers_count == 0) {
        return false;
    }

    for (uint32_t i = 0; i < NVMe_Controller::controllers_count; ++i) {
        NVMe_Controller* c = NVMe_Controller::node_array[i].controller;
        if (c == nullptr) continue;
        for (uint32_t j = 0; j < c->get_ns_count(); ++j) {
            kblk::gendisk* d = c->get_gendisk(j);
            if (d == nullptr) continue;

            char win_name[32];
            copy_str(win_name, sizeof(win_name), d->name());

            // 整盘窗口
            if (candidates != nullptr) ++*candidates;
            switch (probe_window_uuid(d, 0, d->capacity_lbas(), win_name, want)) {
            case uuid_probe::match:
                copy_str(spec, spec_cap, d->name());
                return true;
            case uuid_probe::io_error:
                if (io_err != nullptr) *io_err = true;
                break;
            default:
                break;
            }

            // GPT 分区窗口
            kblk::block_device whole = d->whole();
            kblk::gpt::table table{};
            kblk::status gst = kblk::status::ok;
            if (!kblk::gpt::parse(whole, table, gst)) continue;
            for (uint32_t k = 0; k < table.count; ++k) {
                const kblk::gpt::entry& e = table.entries[k];
                if (e.last_lba < e.first_lba) continue;
                const uint64_t nr = e.last_lba - e.first_lba + 1;
                set_text(win_name, sizeof(win_name), "%sp%u", d->name(),
                         (unsigned)e.index);
                if (candidates != nullptr) ++*candidates;
                switch (probe_window_uuid(d, e.first_lba, nr, win_name, want)) {
                case uuid_probe::match:
                    set_text(spec, spec_cap, "%sp%u", d->name(),
                             (unsigned)e.index);
                    return true;
                case uuid_probe::io_error:
                    if (io_err != nullptr) *io_err = true;
                    break;
                default:
                    break;
                }
            }
        }
    }
    return false;
}

} // namespace

const char* rc_name(int rc)
{
    switch (rc) {
    case RC_OK:               return "OK";
    case RC_ERR_OPEN:         return "OPEN";
    case RC_ERR_MAGIC:        return "MAGIC";
    case RC_ERR_VERSION:      return "VERSION";
    case RC_ERR_CRC:          return "CRC";
    case RC_ERR_BITMAP_SELF:  return "BITMAP_SELF";
    case RC_ERR_EXIST:        return "EXIST";
    case RC_ERR_NOT_FOUND:    return "NOT_FOUND";
    case RC_ERR_NO_BLOCK:     return "NO_BLOCK";
    case RC_ERR_NO_INODE:     return "NO_INODE";
    case RC_ERR_NAME_LEN:     return "NAME_LEN";
    case RC_ERR_IO:           return "IO";
    case RC_ERR_STATE:        return "STATE";
    case RC_ERR_NOT_EMPTY:    return "NOT_EMPTY";
    case RC_ERR_NOT_SUPPORTED:return "NOT_SUPPORTED";
    case RC_ERR_OVERLAP:      return "OVERLAP";
    case RC_ERR_IS_DIR:       return "IS_DIR";
    case RC_ERR_XATTR:        return "XATTR";
    case RC_ERR_BUSY:         return "BUSY";
    case RC_ERR_NAME_INVALID: return "NAME_INVALID";
    default:                  return "UNKNOWN";
    }
}

namespace {

/// 清槽 = 重新值初始化整个槽（对已析构 fs/dev 的槽调用）。
/// 不能用 memset：volume_slot 含非平凡成员，清零会跳过它们的构造。
void zero_slot(volume_slot* s)
{
    new (s) volume_slot();
}

/// pin 之后的统一回滚：先析构已构造对象（没构造的指针为 null），再 unpin，
/// 最后清槽。顺序与 umount 相同：使用者先走，钉再放。
void rollback_after_pin(volume_slot* s, NVMe_Controller* ctrl)
{
    if (s->fs != nullptr) {
        s->fs->~ravenfs_entity_t();
        s->fs = nullptr;
    }
    if (s->dev != nullptr) {
        s->dev->~kfs_blkdev();
        s->dev = nullptr;
    }
    if (ctrl != nullptr) ctrl->unpin_fs();
    zero_slot(s);
}

} // namespace

const volume_slot* slot_table()
{
    return g_slots;
}

uint32_t mounted_count()
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < kSlotCount; ++i) {
        if (g_slots[i].state != vol_state::free) ++n;
    }
    return n;
}

const volume_slot* slot_for_letter(char letter)
{
    if (letter < 'A' || letter > 'Z') return nullptr;
    return &g_slots[(uint32_t)(letter - 'A')];
}

bool volume_by_letter(char letter, volume_slot** out)
{
    if (out == nullptr) return false;
    *out = nullptr;
    if (letter < 'A' || letter > 'Z') return false;
    volume_slot* s = &g_slots[(uint32_t)(letter - 'A')];
    if (s->state == vol_state::free) return false;
    *out = s;
    return true;
}

volume_slot* volume_by_index(uint32_t index)
{
    if (index >= kSlotCount) return nullptr;
    return &g_slots[index];
}

hold_owner volume_hold_owner(const volume_slot* slot)
{
    return (slot == nullptr) ? hold_owner::none : slot->hold;
}

hold_result volume_hold(char letter, hold_owner who)
{
    if (who == hold_owner::none) return hold_fail("bad_owner");

    volume_slot* slot = nullptr;
    if (!volume_by_letter(letter, &slot)) return hold_fail("volume_gone");
    if (slot->hold == who) {                       // 幂等
        hold_result r{}; r.ok = true; return r;
    }
    if (slot->hold != hold_owner::none) {
        return hold_fail_detail("volume_held", "owner=%s",
                                hold_owner_name(slot->hold));
    }
    if (!volume_check_alive(slot)) return hold_fail("dead_volume");

    slot->hold = who;
    hold_result r{}; r.ok = true; return r;
}

hold_result volume_release(char letter, hold_owner who)
{
    if (who == hold_owner::none) return hold_fail("bad_owner");

    volume_slot* slot = nullptr;
    if (!volume_by_letter(letter, &slot)) return hold_fail("volume_gone");
    if (slot->hold == hold_owner::none) {           // 幂等
        hold_result r{}; r.ok = true; return r;
    }
    if (slot->hold != who) {
        return hold_fail_detail("volume_held", "owner=%s",
                                hold_owner_name(slot->hold));
    }
    slot->hold = hold_owner::none;
    hold_result r{}; r.ok = true; return r;
}

bool volume_check_alive(volume_slot* slot)
{
    if (slot == nullptr || slot->state == vol_state::free) return false;
    if (slot->state == vol_state::dead) return false;
    NVMe_Controller* c = slot->ctrl;
    if (c == nullptr || c->get_state() != NVMe::CTRL_READY) {
        /* 控制器掉线（shutdown/FAULT/被拆）：卷置 dead，后续动词一律拒绝。
         * 这里只读控制器状态，不碰 FS/块对象（它们脚下的队列可能已经失效）。 */
        slot->state = vol_state::dead;
        return false;
    }
    return true;
}

char mounted_letter_for(const char* disk_name, uint64_t start_lba,
                        uint64_t nr_lbas)
{
    if (disk_name == nullptr) return 0;
    for (uint32_t i = 0; i < kSlotCount; ++i) {
        const volume_slot& s = g_slots[i];
        if (s.state == vol_state::free) continue;
        if (strcmp_in_kernel(s.disk_name, disk_name) != 0) continue;
        if (s.win.start_lba() == start_lba && s.win.nr_lbas() == nr_lbas) {
            return s.letter;
        }
    }
    return 0;
}

const char* vol_state_name(vol_state s)
{
    switch (s) {
    case vol_state::free:    return "free";
    case vol_state::mounted: return "mounted";
    case vol_state::dead:    return "dead";
    }
    return "?";
}

const char* hold_owner_name(hold_owner who)
{
    switch (who) {
    case hold_owner::none:       return "none";
    case hold_owner::kshell_log: return "kshell_log";
    case hold_owner::kshell_dump:return "kshell_dump";
    }
    return "?";
}

/* dump 的整卷独占标记：静态单字，只在命令/ymir 上下文读写（单线程）。 */
static char g_dump_busy_letter = 0;

char dump_busy_letter()
{
    return g_dump_busy_letter;
}

void dump_busy_set(char letter)
{
    g_dump_busy_letter = letter;
}

void dump_busy_clear()
{
    g_dump_busy_letter = 0;
}

mount_result mount_volume(const char* spec, char want_letter)
{
    if (spec == nullptr || spec[0] == '\0') return fail("bad_device_spec");

    // ── 1) 选择器：只接受 <gendisk> / <gendisk>p<N> ─────────────────────
    bool is_part = false;
    uint64_t part_no = 0;
    char disk_name[24];
    if (!parse_selector(spec, &is_part, &part_no, disk_name, sizeof(disk_name))) {
        return fail_detail("bad_device_spec",
                           "want <gendisk> or <gendisk>p<N>");
    }

    // ── 2) 回查当前枚举，不信任“名字看起来对” ───────────────────────────
    if (NVMe_Controller::node_array == nullptr ||
        NVMe_Controller::controllers_count == 0) {
        return fail("no_ctrl");
    }
    located_disk loc{};
    if (!find_gendisk(disk_name, &loc)) {
        // gendisk 不在枚举里：最常见的外部原因是控制器被 `nvme offline`
        // 拆过（gendisk 随队列一起释放）。按名字里的控制器下标回查一次，
        // 只为给出更准确的 reason；控制器仍是 READY 时才落到 no_such_disk。
        uint32_t ci = 0;
        if (ctrl_index_from_name(disk_name, &ci) &&
            ci < NVMe_Controller::controllers_count &&
            NVMe_Controller::node_array[ci].controller != nullptr) {
            const NVMe::ctrl_state_t s2 =
                NVMe_Controller::node_array[ci].controller->get_state();
            if (s2 != NVMe::CTRL_READY)
                return fail_detail("ctrl_not_ready", "state=%s",
                                   ctrl_state_name(s2));
        }
        return fail("no_such_disk");
    }

    // ── 3) 控制器状态 ───────────────────────────────────────────────────
    const NVMe::ctrl_state_t st = loc.ctrl->get_state();
    if (st != NVMe::CTRL_READY) {
        return fail_detail("ctrl_not_ready", "state=%s", ctrl_state_name(st));
    }

    // ── 4) 窗口几何：整盘 or GPT 项 ─────────────────────────────────────
    uint64_t start = 0;
    uint64_t nr = 0;
    if (is_part) {
        kblk::block_device whole = loc.disk->whole();
        kblk::gpt::table table{};
        kblk::status gst = kblk::status::ok;
        if (!kblk::gpt::parse(whole, table, gst)) {
            // 不把一切失败都塞进 bad_gpt：scratch 耗尽 / 设备未就绪是不同域。
            const char* reason = "bad_gpt";
            if (gst == kblk::status::not_ready)      reason = "disk_not_ready";
            else if (gst == kblk::status::no_resource) reason = "probe_io";
            return fail_detail(reason, "%s (%s)", kblk::status_name(gst),
                               table.why != nullptr ? table.why : "-");
        }
        const kblk::gpt::entry* hit = nullptr;
        for (uint32_t i = 0; i < table.count; ++i) {
            if (table.entries[i].index == (uint32_t)part_no) {
                hit = &table.entries[i];
                break;
            }
        }
        if (hit == nullptr) {
            return fail_detail("no_such_part", "p%llu not in GPT",
                               (unsigned long long)part_no);
        }
        if (hit->last_lba < hit->first_lba) {
            return fail_detail("bad_gpt", "entry p%u has reversed range",
                               (unsigned)hit->index);
        }
        start = hit->first_lba;
        nr = hit->last_lba - hit->first_lba + 1;
    } else {
        start = 0;
        nr = loc.disk->capacity_lbas();
    }

    // ── 5) 廉价几何闸门（真正的 world_base×lbs 契约留给 probe）─────────
    const kblk::limits& lim = loc.disk->get_limits();
    const uint32_t lbs = lim.logical_block_size;
    const uint64_t cap = loc.disk->capacity_lbas();
    if (lbs == 0 || cap == 0 || lim.max_hw_bytes == 0) {
        return fail_detail("disk_not_ready", "lbs=%u cap=%llu max_hw=%llu",
                           (unsigned)lbs, (unsigned long long)cap,
                           (unsigned long long)lim.max_hw_bytes);
    }
    if (nr == 0 || start >= cap || nr > cap - start) {
        return fail_detail("disk_not_ready",
                           "window [%llu,%llu) outside capacity %llu",
                           (unsigned long long)start,
                           (unsigned long long)(start + nr),
                           (unsigned long long)cap);
    }
    if ((4096u % lbs) != 0) {
        return fail_detail("unsupported_lbs", "lbs=%u does not divide 4096",
                           (unsigned)lbs);
    }

    // ── 6) 同窗口 / 同盘区间冲突 ────────────────────────────────────────
    const char* whole_name = loc.disk->name();
    for (uint32_t i = 0; i < kSlotCount; ++i) {
        const volume_slot& s = g_slots[i];
        if (s.state == vol_state::free) continue;
        if (strcmp_in_kernel(s.disk_name, whole_name) != 0) continue;
        if (s.win.start_lba() == start && s.win.nr_lbas() == nr) {
            return fail_detail("already_mounted", "letter=%c win=%s",
                               s.letter, s.win_name);
        }
        const uint64_t a_end = start + nr;
        const uint64_t b_start = s.win.start_lba();
        const uint64_t b_end = b_start + s.win.nr_lbas();
        if (start < b_end && b_start < a_end) {
            return fail_detail("window_overlap", "letter=%c win=%s",
                               s.letter, s.win_name);
        }
    }

    // ── 7) 盘符选择（显式冲突优先报 letter_busy）────────────────────────
    int idx = -1;
    if (want_letter != 0) {
        if (want_letter < 'A' || want_letter > 'Z') return fail("bad_device_spec");
        const uint32_t k = (uint32_t)(want_letter - 'A');
        if (g_slots[k].state != vol_state::free) {
            return fail_detail("letter_busy", "letter=%c", want_letter);
        }
        idx = (int)k;
    } else {
        for (uint32_t i = 0; i < kSlotCount; ++i) {
            if (g_slots[i].state == vol_state::free) { idx = (int)i; break; }
        }
    }
    if (idx < 0) return fail("too_many_volumes");

    // ── 8) 并发卷上限 ───────────────────────────────────────────────────
    if (mounted_count() >= kMaxMountedVolumes) {
        return fail_detail("too_many_volumes", "limit=%u",
                           (unsigned)kMaxMountedVolumes);
    }

    // ── 9) pin 控制器：从这里起任何失败都必须 unpin ─────────────────────
    if (!loc.ctrl->try_pin_fs()) {
        const NVMe::ctrl_state_t now = loc.ctrl->get_state();
        if (now != NVMe::CTRL_READY) {
            return fail_detail("ctrl_not_ready", "state=%s", ctrl_state_name(now));
        }
        return fail("pin_failed");
    }

    volume_slot* slot = &g_slots[idx];
    copy_str(slot->win_name, sizeof(slot->win_name), spec);
    copy_str(slot->disk_name, sizeof(slot->disk_name), whole_name);
    slot->part_index = is_part ? (int32_t)part_no : -1;
    slot->ctrl_idx = loc.ctrl_idx;
    slot->pcie_seg = loc.node->pcie_seg;
    slot->pcie_bus = loc.node->pcie_bus;
    slot->pcie_dev = loc.node->pcie_dev;
    slot->pcie_func = loc.node->pcie_func;

    // ── 10) 打开窗口（值类型；名字指针 = 槽内 win_name，生命周期覆盖使用）──
    kblk::block_device win;
    const kblk::status ws = loc.disk->open_window(win, start, nr, slot->win_name);
    if (ws != kblk::status::ok) {
        rollback_after_pin(slot, loc.ctrl);
        return fail_detail("disk_not_ready", "open_window: %s",
                           kblk::status_name(ws));
    }

    // ── 11) 只读 probe：窗口字节 0 读一个 4K FS_block ────────────────────
    uint32_t align = lim.dma_alignment;
    if (align < 4096) align = 4096;

    rfs::dma_mem mem{};
    if (!rfs::platform_dma_alloc(4096, align, &mem)) {
        rollback_after_pin(slot, loc.ctrl);
        return fail_detail("probe_io", "dma alloc failed");
    }

    const uint64_t sb_lbas = 4096u / lbs;
    const kblk::status ps = win.read(0, sb_lbas, kblk::pbuf_t{mem.pa, 4096});
    if (ps != kblk::status::ok) {
        rfs::platform_dma_free(mem);
        rollback_after_pin(slot, loc.ctrl);
        return fail_detail("probe_io", "read: %s", kblk::status_name(ps));
    }

    const auto* sb = static_cast<const RavenSuperblock*>(mem.va);
    const uint64_t magic0 = sb->magic[0];
    const uint32_t version = sb->version;
    const uint64_t world_base = sb->world_base_lba;

    if (magic0 != RFS_SB_MAGIC_W0) {
        rfs::platform_dma_free(mem);
        rollback_after_pin(slot, loc.ctrl);
        return fail_detail("probe_magic", "magic0=0x%llx", 
                           (unsigned long long)magic0);
    }
    if (version != RAVENFS_VERSION) {
        rfs::platform_dma_free(mem);
        rollback_after_pin(slot, loc.ctrl);
        return fail_detail("probe_version", "read=%u expect=%u",
                           (unsigned)version, (unsigned)RAVENFS_VERSION);
    }
    if (world_base * (uint64_t)lbs != 4096u) {
        rfs::platform_dma_free(mem);
        rollback_after_pin(slot, loc.ctrl);
        return fail_detail("unsupported_lbs", "world_base_lba=%llu lbs=%u",
                           (unsigned long long)world_base, (unsigned)lbs);
    }

    /* 先抄展示字段，再归还 probe 缓冲（sb 指向 mem.va）。 */
    copy_str(slot->label, sizeof(slot->label),
             reinterpret_cast<const char*>(sb->volume_name));
    uuid::format_text(sb->uuid, slot->uuid);
    slot->fs_version = version;
    rfs::platform_dma_free(mem);

    // ── 12) 构造适配器 + entity（placement new 到槽内存储）───────────────
    slot->dev = new (slot->dev_storage) rfs_kshell::kfs_blkdev(win);
    int res = RC_ERR_STATE;
    slot->fs = new (slot->fs_storage) ravenfs_entity_t(slot->dev, &res, rfs::env());
    if (res != RC_OK) {
        const char* name = rc_name(res);
        rollback_after_pin(slot, loc.ctrl);
        char reason[40];
        set_text(reason, sizeof(reason), "mount_rc_%s", name);
        mount_result r{};
        set_reason(r.reason, sizeof(r.reason), reason);
        set_text(r.detail, sizeof(r.detail), "rc=%d", res);
        return r;
    }

    /* ── 12b) 脏卷恢复：按 dentry 可达集重建 inode 空闲集 ───────────────
     * 触发条件 = SB 生命周期判定上次会话非正常结束（entity 内部判）。inode
     * 写穿、fr 只在 meta_sync 落盘，掉电后直接挂载会把活 inode 再发一次
     * （实测会覆盖 sparrowOS_logs/ 目录本身）。恢复失败 = 拒绝挂载，绝不在
     * 未修复的 fr 上继续 create/mkdir。 */
    {
        const int rec = slot->fs->recover_dirty_inode_free_set();
        if (rec < 0) {
            const char* name = rc_name(-rec);
            rollback_after_pin(slot, loc.ctrl);
            return fail_detail("dirty_recover", "rc=%s", name);
        }
    }

    // ── 13) 提交槽 ──────────────────────────────────────────────────────
    slot->win = win;
    slot->ctrl = loc.ctrl;
    slot->capacity_lbas = nr;
    slot->lbs = lbs;
    slot->open_handles = 0;
    slot->hold = hold_owner::none;
    slot->letter = (char)('A' + idx);
    slot->state = vol_state::mounted;

    mount_result ok{};
    ok.ok = true;
    ok.letter = slot->letter;
    return ok;
}

mount_result mount_volume_by_uuid(const char* uuid_text, char want_letter)
{
    uint8_t want[16];
    if (uuid_text == nullptr || uuid_text[0] == '\0' ||
        !uuid::parse_text(uuid_text, want) || uuid::is_zero(want)) {
        return fail_detail("bad_uuid", "want canonical 8-4-4-4-12");
    }
    if (NVMe_Controller::node_array == nullptr ||
        NVMe_Controller::controllers_count == 0) {
        return fail("no_ctrl");
    }

    char spec[40];
    bool io_err = false;
    uint32_t candidates = 0;
    if (!scan_for_uuid(want, spec, sizeof(spec), &io_err, &candidates)) {
        mount_result r = io_err
                             ? fail_detail("probe_io", "uuid scan read failed")
                             : fail_detail("no_such_uuid", "%s", uuid_text);
        r.candidates = candidates;
        return r;
    }

    // 命中之后复用完整挂载顺序（几何 → 重叠 → 字母 → 容量 → pin → probe → entity）。
    // 这里会再读一次 SB；只读、无副作用，换取的是一份挂载逻辑而不是两份。
    mount_result r = mount_volume(spec, want_letter);
    r.candidates = candidates;
    return r;
}

umount_result umount_letter(char letter, bool force)
{
    umount_result r{};
    volume_slot* slot = nullptr;
    if (!volume_by_letter(letter, &slot)) {
        set_reason(r.reason, sizeof(r.reason), "volume_gone");
        return r;
    }

    r.letter = slot->letter;
    copy_str(r.win_name, sizeof(r.win_name), slot->win_name);

    /* 外部租约：普通卸载与 --force 都拒绝（v2.2 D13）。即使卷已 dead，
     * 也要先由持有者 release，否则清场会把日志侧正在用的对象拆掉。 */
    if (slot->hold != hold_owner::none) {
        set_reason(r.reason, sizeof(r.reason), "volume_held");
        set_text(r.detail, sizeof(r.detail), "owner=%s",
                 hold_owner_name(slot->hold));
        return r;
    }

    /* 控制器掉线：卷已不可 I/O；只允许 --force 清场（草案 §4.2 第 6 条）。 */
    const bool alive = volume_check_alive(slot);
    if (!alive && !force) {
        set_reason(r.reason, sizeof(r.reason), "dead_volume");
        return r;
    }

    const uint32_t vol_index = (uint32_t)(letter - 'A');

    /* ① 句柄门禁：普通卸载看到打开句柄就拒绝；--force 逐个 close 后清场。 */
    if (!alive || slot->open_handles > 0 || handle_count_for_vol(vol_index) > 0) {
        const uint32_t n = handle_count_for_vol(vol_index);
        if (!force && n > 0) {
            set_reason(r.reason, sizeof(r.reason), "handles_open");
            set_text(r.detail, sizeof(r.detail), "count=%u", (unsigned)n);
            return r;
        }
        if (force) {
            uint32_t closed = 0;
            uint32_t failed = 0;
            handles_close_vol(vol_index, &closed, &failed);
            r.closed_handles = closed;
            r.failed_closes = failed;
        }
    }
    slot->open_handles = 0;

    /* ② entity 析构（提交未 close 的 inode + sync）——必须早于 unpin； */
    if (slot->fs != nullptr) {
        slot->fs->~ravenfs_entity_t();
        slot->fs = nullptr;
    }
    /* ③ 适配器析构；④ 放钉（按挂载时钉住的那个控制器实例）；⑤ 清槽。 */
    if (slot->dev != nullptr) {
        slot->dev->~kfs_blkdev();
        slot->dev = nullptr;
    }
    if (slot->ctrl != nullptr) slot->ctrl->unpin_fs();
    zero_slot(slot);

    r.ok = true;
    return r;
}

} // namespace rfs_trimmed
