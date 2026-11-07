/**
 * rfs_log_backend.cpp — 日志卷状态机实现（M2）
 *
 * 顺序契约（草案 §2.7 / §7.1）：
 *   ① 读 blob（失败 → DISABLED，不碰设备）
 *   ② 三 UUID 守卫（命中 → REFUSED_SHARED_VOLUME，**零设备 I/O**）
 *   ③ mount_volume_by_uuid()（唯一一份按 UUID 找卷实现，KR-23）
 *   ④ 实际 SB UUID 复查（第二道闸，防配置与盘面漂移）
 *   ⑤ 建 /sparrowOS_logs/（失败退卷根 + dir_fallback）
 *   ⑥ volume_hold(kshell_log)（KR-20：shutdown 之前 umount 一律被拒）
 *
 * 任何一步失败都只落具名状态 + 一行屏幕提示，不 panic、不回滚成"没配"。
 * 本文件不做文件 / 环 / drain —— 那些属 M3（§4.1 / §5）。
 */
#include "rfs_log_backend.h"

#include <stdarg.h>

#include "abi/boot_cfg_blob.h"                  // BOOT_CFG_BLOB_MAX_BYTES
#include "abi/panic_v2.h"                       // panic_bbs_t
#include "boot/panic_v2.h"                      // panic_v2_bbs()
#include "boot_blob_praser.hpp"                 // find_by_key / get_uuid
#include "log/printk.h"                         // klog::printk
#include "log/vprintkv2.h"                      // klog::vprintkv2
#include "memory/main_phyaddr_access_window.h"  // PHYACC_VA
#include "util/OS_utils.h"                      // strcmp_in_kernel
#include "util/uuid.h"

namespace rfs_log {

using namespace rfs_trimmed;

namespace {

constexpr const char* kTargetKey = "kshell_log.target_uuid";
constexpr const char* kInitKey   = "init.leave_with_log.target_partition_uuid";
constexpr const char* kPanicKey  = "panic.dump.target_volume_uuid";
constexpr const char* kLogDir    = "/sparrowOS_logs";

status_view g_status;          // 零初始化（禁全局构造函数，宪法 §3.4）
bool        g_cfg_loaded = false;
bool        g_probed     = false;
uint8_t     g_init_uuid[16];
uint8_t     g_panic_uuid[16];
uint8_t     g_target_uuid[16];

void copy_str(char* dst, uint32_t cap, const char* src)
{
    if (dst == nullptr || cap == 0) return;
    uint32_t i = 0;
    if (src != nullptr) {
        while (i + 1 < cap && src[i] != '\0') {
            dst[i] = src[i];
            ++i;
        }
    }
    dst[i] = '\0';
}

/// 具名前缀判断（例如全部 `mount_rc_*` 收口到 sb_corrupt）。
bool has_prefix(const char* s, const char* prefix)
{
    const uint32_t n = (uint32_t)strlen_in_kernel(prefix);
    return strncmp_in_kernel(s, prefix, n) == 0;
}

void set_text(char* dst, uint32_t cap, const char* fmt, ...)
{
    if (dst == nullptr || cap == 0) return;
    va_list ap;
    va_start(ap, fmt);
    const uint64_t packed =
        klog::vprintkv2(fmt, ap, dst, cap);
    va_end(ap);
    uint32_t n = (uint32_t)(packed & 0xFFFFFFFFull);
    if (n >= cap) n = cap - 1;
    dst[n] = '\0';
}

/// 清掉一次探测可能留下的运行期字段（配置与 probed 保留）。
void reset_runtime()
{
    g_status.conflict[0] = '\0';
    g_status.reason[0]   = '\0';
    g_status.detail[0]   = '\0';
    g_status.letter      = 0;
    g_status.win_name[0] = '\0';
    g_status.label[0]    = '\0';
    g_status.uuid[0]     = '\0';
    g_status.dir[0]      = '\0';
    g_status.dir_fallback = false;
    g_status.hold        = hold_owner::none;
    g_status.candidates  = 0;
}

/// 一个键：absent 看 find_by_key，invalid 看 get_uuid（§2.7 第 2 条）。
/// 成功时把 16 字节写进 out，文本（规范大小写）写进 text_out（可空）。
cfg_key read_uuid_key(blob_praser& cfg, const char* key,
                      uint8_t out[16], char* text_out, uint32_t text_cap)
{
    if (text_out != nullptr && text_cap != 0) text_out[0] = '\0';
    if (cfg.find_by_key(key) == nullptr) return cfg_key::absent;

    blob_uuid u{};
    if (!blob_praser::get_uuid(cfg, key, &u)) return cfg_key::invalid;
    if (uuid::is_zero(u.bytes)) return cfg_key::invalid;  // 全零 = 未配置

    for (uint32_t i = 0; i < 16; ++i) out[i] = u.bytes[i];
    if (text_out != nullptr && text_cap != 0) {
        char text[37];
        uuid::format_text(out, text);
        copy_str(text_out, text_cap, text);
    }
    return cfg_key::ok;
}

/// 读 `/boot.cfg.blob`（与 boot_cfg_load 同一段 PA，不复制字节）。
void load_config()
{
    if (g_cfg_loaded) return;
    g_cfg_loaded = true;

    g_status.cfg = config_view{};
    g_status.cfg.blob_status = (int)blob_praser::prase_status::err_argument;

    const panic_bbs_t* bbs = panic_v2_bbs();
    if (bbs == nullptr) return;

    const uint64_t pa = bbs->boot_cfg_pa;
    const uint32_t sz = bbs->boot_cfg_size;
    if (pa == 0 || sz == 0 || sz > BOOT_CFG_BLOB_MAX_BYTES) return;
    const uint64_t end = pa + sz;
    if (end < pa || end > bbs->dram_top) return;   // 不在本世界物理窗口内

    int rc = 0;
    blob_praser cfg(
        reinterpret_cast<boot_cfg_blob_header*>(PHYACC_VA(pa)), &rc);
    g_status.cfg.blob_status = rc;
    if (!cfg.ok()) return;                           // 键一律 absent

    g_status.cfg.target = read_uuid_key(
        cfg, kTargetKey, g_target_uuid,
        g_status.cfg.target_text, sizeof(g_status.cfg.target_text));
    g_status.cfg.init = read_uuid_key(
        cfg, kInitKey, g_init_uuid, nullptr, 0);
    g_status.cfg.panic = read_uuid_key(
        cfg, kPanicKey, g_panic_uuid, nullptr, 0);
}

/// 守卫：目标 UUID 与 init / panic 逐一比较（16 字节，不看开关，§2.7 第 3 条）。
/// 命中时写 conflict 并返回 true。
bool guard_hit(const uint8_t target[16], const char* where)
{
    const bool hit_init  = (g_status.cfg.init == cfg_key::ok) &&
                           uuid::equal(target, g_init_uuid);
    const bool hit_panic = (g_status.cfg.panic == cfg_key::ok) &&
                           uuid::equal(target, g_panic_uuid);
    if (!hit_init && !hit_panic) return false;

    if (hit_init && hit_panic) copy_str(g_status.conflict,
                                        sizeof(g_status.conflict), "both");
    else if (hit_init)         copy_str(g_status.conflict,
                                        sizeof(g_status.conflict), "init");
    else                       copy_str(g_status.conflict,
                                        sizeof(g_status.conflict), "panic");
    if (where != nullptr) copy_str(g_status.detail,
                                   sizeof(g_status.detail), where);
    return true;
}

/// 挂载成功后的公共收尾：字段快照 + 第二道闸 + 目录 + 卷租约。
void finish_mount(const volume_slot& slot, bool we_mounted)
{
    copy_str(g_status.win_name, sizeof(g_status.win_name), slot.win_name);
    copy_str(g_status.label, sizeof(g_status.label), slot.label);
    copy_str(g_status.uuid, sizeof(g_status.uuid), slot.uuid);
    g_status.letter = slot.letter;

    // 第二道闸：以实际 SB UUID 复查 init / panic（§2.7 第 5 条）。
    uint8_t actual[16];
    if (!uuid::parse_text(slot.uuid, actual)) {
        g_status.state = log_state::mount_failed;
        copy_str(g_status.reason, sizeof(g_status.reason), "sb_corrupt");
        copy_str(g_status.detail, sizeof(g_status.detail), "sb_uuid_text");
        if (we_mounted) umount_letter(slot.letter, false);
        return;
    }
    if (guard_hit(actual, "post_mount")) {
        g_status.state = log_state::refused_shared_volume;
        copy_str(g_status.reason, sizeof(g_status.reason), "guard_conflict");
        if (we_mounted) umount_letter(slot.letter, false);
        return;
    }

    // 目录：失败只退卷根，不把 READY 降级（§2.5）。
    const int mrc = slot.fs->mkdir(kLogDir);
    if (mrc == 0) {
        copy_str(g_status.dir, sizeof(g_status.dir), kLogDir);
        g_status.dir_fallback = false;
    } else {
        copy_str(g_status.dir, sizeof(g_status.dir), "/");
        g_status.dir_fallback = true;
    }

    // 卷租约（KR-20）。失败必须回滚本次挂载（若是我们挂的）。
    const hold_result h = volume_hold(slot.letter, hold_owner::kshell_log);
    if (!h.ok) {
        g_status.state = log_state::mount_failed;
        copy_str(g_status.reason, sizeof(g_status.reason), h.reason);
        copy_str(g_status.detail, sizeof(g_status.detail), h.detail);
        if (we_mounted) umount_letter(slot.letter, false);
        return;
    }

    g_status.hold  = hold_owner::kshell_log;
    g_status.state = log_state::ready;
}

/// 从"已挂载卷表"里按 UUID 认领一个槽（`mount_uuid` 报 already_mounted 时）。
/// 只读扫描，不复制设备枚举逻辑（KR-23）。
const volume_slot* adopt_by_uuid(const uint8_t want[16])
{
    const volume_slot* table = slot_table();
    for (uint32_t i = 0; i < kSlotCount; ++i) {
        const volume_slot& s = table[i];
        if (s.state != vol_state::mounted || s.fs == nullptr) continue;
        uint8_t raw[16];
        if (!uuid::parse_text(s.uuid, raw)) continue;
        if (uuid::equal(raw, want)) return &s;
    }
    return nullptr;
}

void probe_once()
{
    reset_runtime();

    if (g_status.cfg.blob_status != 0) {
        g_status.state = log_state::disabled;
        copy_str(g_status.reason, sizeof(g_status.reason), "blob_invalid");
        copy_str(g_status.detail, sizeof(g_status.detail),
                 blob_praser::status_name(g_status.cfg.blob_status));
        return;
    }
    if (g_status.cfg.target != cfg_key::ok) {
        g_status.state = log_state::disabled;
        copy_str(g_status.reason, sizeof(g_status.reason),
                 g_status.cfg.target == cfg_key::absent ? "config_absent"
                                                        : "config_invalid");
        return;
    }

    // 第一道闸：配置层比较，命中则连枚举都不做（§2.3 第 5 条）。
    if (guard_hit(g_target_uuid, nullptr)) {
        g_status.state = log_state::refused_shared_volume;
        copy_str(g_status.reason, sizeof(g_status.reason), "guard_conflict");
        copy_str(g_status.detail, sizeof(g_status.detail), "config");
        return;
    }

    mount_result r = mount_volume_by_uuid(g_status.cfg.target_text);
    g_status.candidates = r.candidates;

    bool we_mounted = r.ok;
    if (!r.ok && strcmp_in_kernel(r.reason, "already_mounted") == 0) {
        const volume_slot* adopted = adopt_by_uuid(g_target_uuid);
        if (adopted != nullptr) {
            r.ok = true;
            r.letter = adopted->letter;
            we_mounted = false;
        }
    }

    if (!r.ok) {
        if (strcmp_in_kernel(r.reason, "no_such_uuid") == 0 ||
            strcmp_in_kernel(r.reason, "no_ctrl") == 0 ||
            strcmp_in_kernel(r.reason, "ctrl_not_ready") == 0 ||
            strcmp_in_kernel(r.reason, "no_such_disk") == 0) {
            g_status.state = log_state::no_device;
            copy_str(g_status.reason, sizeof(g_status.reason), r.reason);
        } else if (strcmp_in_kernel(r.reason, "bad_uuid") == 0) {
            g_status.state = log_state::disabled;
            copy_str(g_status.reason, sizeof(g_status.reason), "config_invalid");
        } else if (strcmp_in_kernel(r.reason, "probe_io") == 0) {
            g_status.state = log_state::mount_failed;
            copy_str(g_status.reason, sizeof(g_status.reason), "blk_error");
        } else if (strcmp_in_kernel(r.reason, "probe_magic") == 0 ||
                   strcmp_in_kernel(r.reason, "probe_version") == 0) {
            g_status.state = log_state::mount_failed;
            copy_str(g_status.reason, sizeof(g_status.reason), "not_ravenfs");
        } else if (strcmp_in_kernel(r.reason, "unsupported_lbs") == 0) {
            g_status.state = log_state::mount_failed;
            copy_str(g_status.reason, sizeof(g_status.reason),
                     "unsupported_ctrl");
        } else if (has_prefix(r.reason, "mount_rc_")) {
            g_status.state = log_state::mount_failed;
            copy_str(g_status.reason, sizeof(g_status.reason), "sb_corrupt");
        } else {
            g_status.state = log_state::mount_failed;
            copy_str(g_status.reason, sizeof(g_status.reason), r.reason);
        }
        copy_str(g_status.detail, sizeof(g_status.detail), r.detail);
        return;
    }

    const volume_slot* slot = slot_for_letter(r.letter);
    if (slot == nullptr || slot->state != vol_state::mounted ||
        slot->fs == nullptr) {
        g_status.state = log_state::mount_failed;
        copy_str(g_status.reason, sizeof(g_status.reason), "volume_gone");
        if (we_mounted) umount_letter(r.letter, false);
        return;
    }

    finish_mount(*slot, we_mounted);
}

/// 启动 / 失败重试共用的一行提示（§2.4：状态 + 屏幕一行 + KURD 至少一路）。
void banner()
{
    switch (g_status.state) {
    case log_state::ready:
        klog::printk(klog::level::INFO,
                     "kshell_log: state=READY letter=%c win=%s uuid=%s dir=%s "
                     "hold=%s\n",
                     g_status.letter, g_status.win_name, g_status.uuid,
                     g_status.dir, hold_owner_name(g_status.hold));
        break;
    case log_state::disabled:
        if (g_status.cfg.target == cfg_key::absent &&
            g_status.cfg.blob_status == 0) {
            break;                    // 正常默认关，不刷屏
        }
        klog::printk(klog::level::WARNING,
                     "kshell_log: state=DISABLED reason=%s detail=%s\n",
                     g_status.reason, g_status.detail);
        break;
    case log_state::refused_shared_volume:
        klog::printk(klog::level::ERROR,
                     "kshell_log: state=REFUSED_SHARED_VOLUME conflict=%s "
                     "target=%s\n",
                     g_status.conflict, g_status.cfg.target_text);
        break;
    case log_state::no_device:
        klog::printk(klog::level::WARNING,
                     "kshell_log: state=NO_DEVICE target=%s reason=%s\n",
                     g_status.cfg.target_text, g_status.reason);
        break;
    case log_state::mount_failed:
        klog::printk(klog::level::ERROR,
                     "kshell_log: state=MOUNT_FAILED reason=%s detail=%s\n",
                     g_status.reason, g_status.detail);
        break;
    case log_state::io_error:
        klog::printk(klog::level::ERROR,
                     "kshell_log: state=IO_ERROR reason=%s detail=%s\n",
                     g_status.reason, g_status.detail);
        break;
    }
}

} // namespace

const char* state_name(log_state s)
{
    switch (s) {
    case log_state::disabled:               return "DISABLED";
    case log_state::no_device:              return "NO_DEVICE";
    case log_state::refused_shared_volume:  return "REFUSED_SHARED_VOLUME";
    case log_state::mount_failed:           return "MOUNT_FAILED";
    case log_state::ready:                  return "READY";
    case log_state::io_error:               return "IO_ERROR";
    }
    return "?";
}

const char* cfg_key_name(cfg_key k)
{
    switch (k) {
    case cfg_key::absent:  return "absent";
    case cfg_key::invalid: return "invalid";
    case cfg_key::ok:      return "ok";
    }
    return "?";
}

void boot_probe()
{
    if (g_probed) return;
    g_probed = true;
    g_status.probed = true;

    load_config();
    probe_once();
    banner();
}

void mount_now()
{
    if (!g_probed) {
        boot_probe();
        return;
    }
    // READY 幂等；DISABLED / REFUSED 是配置层终态，重试不会改变结果（§2.2）。
    if (g_status.state == log_state::ready ||
        g_status.state == log_state::disabled ||
        g_status.state == log_state::refused_shared_volume) {
        return;
    }

    load_config();
    probe_once();
    banner();
}

const status_view& status()
{
    return g_status;
}

} // namespace rfs_log

void rfs_log_boot_probe()
{
    rfs_log::boot_probe();
}
