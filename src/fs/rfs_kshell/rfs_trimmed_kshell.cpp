/**
 * rfs_trimmed_kshell.cpp — kshell `rfs_trimmed` 顶层命令（M2：句柄 + 读写动词）。
 *
 * 契约：Docs/ravenfs/kshell_rfs_trimmed_commands_draft.md（v2.1）与
 *       Docs/ravenfs/kshell_rfs_trimmed_execution_plan.md §3/§5（稳定输出）。
 *
 * 顶层登记 SAFE + need_confirm=false；每个改状态/写盘的动词在 handler 内先做
 * 参数校验，再走 kshell_v2::confirm_subcommand()，拒绝时零副作用。
 * 全部输出走 exec_log_slice::print（一次命令 = 一个原子输出块）。
 *
 * 句柄表 / 64 KiB 静态 I/O 缓冲都在本模块（命令级配额，无锁，只有 kshell 线程）；
 * 文件句柄只是一个 u64：(generation << 10) | slot。
 */
#include "shell/kshell_v2.h"
#include "shell/kshell_commands.h"
#include "log/exec_log_slice.h"
#include "util/OS_utils.h"
#include "block_device.hpp"
#include "gpt.h"                                  // kblk::gpt
#include "arch/x86_64/core_hardwares/NVMe/NVMe_surface.h"
#include "rfs_trimmed_handles.h"
#include "rfs_trimmed_state.h"
#include "rfs_trimmed_dump.h"

namespace {

using namespace rfs_trimmed;

/// 单次动词的读写上限（BSS 静态缓冲，不占栈、不堆）。草案 §6.5 / TR-14。
constexpr uint32_t kIoBytes   = 65536;
/// `read`/`pread` 的 hexdump 上限（草案 §14 P7）。
constexpr uint32_t kDumpBytes = 4096;
/// `umount` 拒绝时最多列出几个未关闭句柄。
constexpr uint32_t kListHandles = 4;

alignas(16) unsigned char g_io[kIoBytes];

bool tok_is(const token_t& t, const char* s)
{
    const size_t n = strlen_in_kernel(s);
    return t.len == n && strcmp_in_kernel(t.str, s, (uint32_t)n) == 0;
}

/// token 不是 NUL 结尾；拷进调用方缓冲并补 NUL。
bool copy_token(const token_t& t, char* dst, uint32_t cap)
{
    if (dst == nullptr || cap == 0) return false;
    if (t.len >= cap) return false;
    for (size_t i = 0; i < t.len; ++i) dst[i] = t.str[i];
    dst[t.len] = '\0';
    return true;
}

/// 显示用：超长 token 截断后补 NUL，保证错误行总能打出来。
void token_text(const token_t& t, char* dst, uint32_t cap)
{
    if (dst == nullptr || cap == 0) return;
    uint32_t n = 0;
    while (n + 1 < cap && n < t.len) {
        dst[n] = t.str[n];
        ++n;
    }
    dst[n] = '\0';
}

/// 数字 token；负数（num_value < 0）按解析失败处理，避免 cast 成巨大 u64。
bool token_num(const token_t& t, uint64_t* out)
{
    if (t.type != TOKEN_TYPE_NUM_BIN && t.type != TOKEN_TYPE_NUM_HEX &&
        t.type != TOKEN_TYPE_NUM_DEC) {
        return false;
    }
    if (t.num_value < 0) return false;
    return token_to_uint64(t, out);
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

void print_error(exec_log_slice& out, const char* verb, const char* sel,
                 const char* reason, const char* detail = nullptr)
{
    if (detail != nullptr && detail[0] != '\0') {
        out.print(klog::level::ERROR, "rfs_trimmed %s: %s: %s (%s)\n",
                  verb, sel, reason, detail);
    } else {
        out.print(klog::level::ERROR, "rfs_trimmed %s: %s: %s\n",
                  verb, sel, reason);
    }
}

void print_rc_error(exec_log_slice& out, const char* verb, const char* sel, int rc)
{
    const int code = rc < 0 ? -rc : rc;
    out.print(klog::level::ERROR, "rfs_trimmed %s: %s: rc_%s\n",
              verb, sel, rc_name(code));
}

void print_usage(exec_log_slice& out, const char* verb, const char* usage)
{
    out.print(klog::level::ERROR, "rfs_trimmed %s: usage: %s\n", verb, usage);
}

// ── 句柄解析（查表 + 卷存在性 + dead 复查）────────────────────────────────
enum class resolve_result : uint8_t {
    ok = 0,
    bad_handle,
    stale_handle,
    dead_volume,
    volume_gone,
    volume_busy,
};

resolve_result resolve_handle(uint64_t h, handle_slot** out_hs,
                              volume_slot** out_vs)
{
    handle_slot* hs = nullptr;
    const handle_state st = handle_lookup(h, &hs);
    if (st == handle_state::bad)   return resolve_result::bad_handle;
    if (st != handle_state::ok)    return resolve_result::stale_handle;

    volume_slot* vs = volume_by_index(hs->vol);
    if (vs == nullptr || vs->state == vol_state::free) {
        return resolve_result::volume_gone;
    }
    /* dead 复查在碰 FS/块对象之前；失败即把卷置 dead（草案 TR-11）。 */
    if (!volume_check_alive(vs)) return resolve_result::dead_volume;

    /* dump 线程独占本卷：entity 是单线程契约，任何句柄动词都不许进。 */
    if (dump_busy_letter() != 0 && dump_busy_letter() == vs->letter)
        return resolve_result::volume_busy;

    *out_hs = hs;
    *out_vs = vs;
    return resolve_result::ok;
}

/// 解析并打印错误。成功返回 true。
bool fetch_handle(exec_log_slice& out, const char* verb, const char* sel,
                  uint64_t h, handle_slot** hs, volume_slot** vs)
{
    switch (resolve_handle(h, hs, vs)) {
    case resolve_result::ok:
        return true;
    case resolve_result::bad_handle:
        print_error(out, verb, sel, "bad_handle");
        return false;
    case resolve_result::stale_handle:
        print_error(out, verb, sel, "stale_handle");
        return false;
    case resolve_result::dead_volume:
        print_error(out, verb, sel, "dead_volume");
        return false;
    case resolve_result::volume_gone:
        print_error(out, verb, sel, "volume_gone");
        return false;
    case resolve_result::volume_busy:
        print_error(out, verb, sel, "volume_busy",
                    "rfs_trimmed dump is running on this volume");
        return false;
    }
    return false;
}

/// 盘符 → 已挂载且存活的卷；否则打印 volume_gone / dead_volume / volume_busy。
bool fetch_volume(exec_log_slice& out, const char* verb, const char* sel,
                  char letter, volume_slot** vs)
{
    if (!volume_by_letter(letter, vs)) {
        print_error(out, verb, sel, "volume_gone");
        return false;
    }
    if (!volume_check_alive(*vs)) {
        print_error(out, verb, sel, "dead_volume");
        return false;
    }
    if (dump_busy_letter() != 0 && dump_busy_letter() == (*vs)->letter) {
        print_error(out, verb, sel, "volume_busy",
                    "rfs_trimmed dump is running on this volume");
        return false;
    }
    return true;
}

// ── 参数解析 ───────────────────────────────────────────────────────────
bool parse_letter_token(const token_t& t, char* out)
{
    if (t.len != 2 || t.str[1] != ':') return false;
    char c = t.str[0];
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    if (c < 'A' || c > 'Z') return false;
    *out = c;
    return true;
}

/// `<X:path>`：盘符 + 卷内绝对路径（必须以 '/' 开头，原样交给 entity）。
bool parse_vol_path(const token_t& t, char* letter, char* path, uint32_t cap)
{
    if (t.len < 3 || t.str[1] != ':' || t.str[2] != '/') return false;
    char c = t.str[0];
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    if (c < 'A' || c > 'Z') return false;
    if (t.len - 2 >= cap) return false;
    for (size_t i = 2; i < t.len; ++i) path[i - 2] = t.str[i];
    path[t.len - 2] = '\0';
    *letter = c;
    return true;
}

/// 命令层路径缓冲上限（kHandlePathMax 含 NUL）。拼法合法但超长时给
/// path_too_long，而不是笼统的 bad_device_spec。
bool path_token_too_long(const token_t& t)
{
    return t.len >= 3 && t.str[1] == ':' && (t.len - 2) >= kHandlePathMax;
}

// ── 小工具 ─────────────────────────────────────────────────────────────
/// entity 没有 stat 接口：size = lseek(cur) → lseek(end) → lseek(set, cur)。
/// 失败时尽量把游标还原；调用方负责把 error 翻译成 rc_<NAME>。
bool file_size(living_file_t f, int64_t* size_out)
{
    const int64_t cur = f.fs->lseek(f, 0, ravenfs_entity_t::seek_cur);
    if (cur < 0) return false;
    const int64_t end = f.fs->lseek(f, 0, ravenfs_entity_t::seek_end);
    if (end < 0) {
        f.fs->lseek(f, cur, ravenfs_entity_t::seek_set);
        return false;
    }
    if (f.fs->lseek(f, cur, ravenfs_entity_t::seek_set) < 0) return false;
    *size_out = end;
    return true;
}

void dump_hex(exec_log_slice& out, const unsigned char* p, uint64_t n)
{
    char line[128];
    for (uint64_t off = 0; off < n; off += 16) {
        uint32_t pos = 0;
        const uint64_t chunk = (n - off < 16) ? (n - off) : 16;

        /* 偏移前缀 */
        const char* hexd = "0123456789abcdef";
        line[pos++] = '0';
        line[pos++] = 'x';
        for (int shift = 28; shift >= 0; shift -= 4) {
            line[pos++] = hexd[(off >> shift) & 0xF];
        }
        line[pos++] = ':';
        line[pos++] = ' ';

        for (uint64_t i = 0; i < 16; ++i) {
            if (i < chunk) {
                const unsigned char b = p[off + i];
                line[pos++] = hexd[(b >> 4) & 0xF];
                line[pos++] = hexd[b & 0xF];
            } else {
                line[pos++] = ' ';
                line[pos++] = ' ';
            }
            line[pos++] = ' ';
        }
        line[pos++] = '|';
        for (uint64_t i = 0; i < chunk; ++i) {
            const unsigned char b = p[off + i];
            line[pos++] = (b >= 0x20 && b < 0x7F) ? (char)b : '.';
        }
        line[pos++] = '|';
        line[pos] = '\0';
        out.print(klog::level::INFO, "  %s\n", line);
    }
}

// ── list：控制器 → gendisk → 窗口（整盘 / GPT 分区）──────────────────────
void cmd_list(exec_log_slice& out)
{
    if (NVMe_Controller::node_array == nullptr ||
        NVMe_Controller::controllers_count == 0) {
        out.print(klog::level::INFO, "rfs_trimmed list: no controller\n");
        return;
    }

    for (uint32_t i = 0; i < NVMe_Controller::controllers_count; ++i) {
        const NVMe_Controller::node& n = NVMe_Controller::node_array[i];
        NVMe_Controller* c = n.controller;
        if (c == nullptr) {
            out.print(klog::level::WARNING,
                      "rfs_trimmed list: ctrl=%u detached\n", (unsigned)i);
            continue;
        }
        out.print(klog::level::INFO,
                  "rfs_trimmed list: ctrl=%u bdf=%04x:%02x:%02x.%x "
                  "state=%s pin=%u ns=%u\n",
                  (unsigned)i, (unsigned)n.pcie_seg, (unsigned)n.pcie_bus,
                  (unsigned)n.pcie_dev, (unsigned)n.pcie_func,
                  ctrl_state_name(c->get_state()),
                  (unsigned)c->get_fs_pin_count(), (unsigned)c->get_ns_count());

        for (uint32_t j = 0; j < c->get_ns_count(); ++j) {
            kblk::gendisk* d = c->get_gendisk(j);
            if (d == nullptr) {
                out.print(klog::level::WARNING,
                          "  ns[%u] gendisk=null\n", (unsigned)j);
                continue;
            }
            const kblk::limits& lim = d->get_limits();
            const uint64_t cap = d->capacity_lbas();
            const char whole_letter = mounted_letter_for(d->name(), 0, cap);
            const NVMe::ctrl_state_t cst = c->get_state();

            out.print(klog::level::INFO,
                      "  win=%s whole lbs=%u lbas=%llu mounted=%c\n",
                      d->name(), (unsigned)lim.logical_block_size,
                      (unsigned long long)cap,
                      whole_letter != 0 ? whole_letter : '-');

            if (lim.logical_block_size == 0 || cap == 0) {
                out.print(klog::level::WARNING,
                          "  win=%s gpt=unavailable (device not ready)\n",
                          d->name());
                continue;
            }
            // 只有 READY 才允许发 I/O。SHUTDOWN 会保留 gendisk 但已封队列；
            // 在这里 probe GPT 会拿到 rejected，误报成 "no GPT"。
            if (cst != NVMe::CTRL_READY) {
                out.print(klog::level::WARNING,
                          "  win=%s gpt=unavailable (state=%s)\n",
                          d->name(), ctrl_state_name(cst));
                continue;
            }

            kblk::block_device whole = d->whole();
            kblk::gpt::table table{};
            kblk::status st = kblk::status::ok;
            if (!kblk::gpt::parse(whole, table, st)) {
                out.print(klog::level::INFO,
                          "  win=%s gpt=none (%s)\n", d->name(),
                          table.why != nullptr ? table.why
                                               : kblk::status_name(st));
                continue;
            }
            for (uint32_t k = 0; k < table.count; ++k) {
                const kblk::gpt::entry& e = table.entries[k];
                if (e.last_lba < e.first_lba) continue;
                const uint64_t nr = e.last_lba - e.first_lba + 1;
                const char letter =
                    mounted_letter_for(d->name(), e.first_lba, nr);
                out.print(klog::level::INFO,
                          "  win=%sp%u start=%llu lbas=%llu mounted=%c\n",
                          d->name(), (unsigned)e.index,
                          (unsigned long long)e.first_lba,
                          (unsigned long long)nr,
                          letter != 0 ? letter : '-');
            }
        }
    }
}

// ── vol：已挂载卷表 ────────────────────────────────────────────────────
void cmd_vol(exec_log_slice& out)
{
    out.print(klog::level::INFO, "rfs_trimmed vol: mounts=%u\n",
              (unsigned)mounted_count());

    const volume_slot* slots = slot_table();
    for (uint32_t i = 0; i < kSlotCount; ++i) {
        const volume_slot& s = slots[i];
        if (s.state == vol_state::free) continue;
        out.print(klog::level::INFO,
                  "rfs_trimmed vol: %c win=%s label=%s uuid=%s "
                  "handles=%u hold=%s state=%s\n",
                  s.letter, s.win_name, s.label, s.uuid,
                  (unsigned)s.open_handles, hold_owner_name(s.hold),
                  vol_state_name(s.state));
    }
}

// ── mount ──────────────────────────────────────────────────────────────
KURD_t cmd_mount(const line_t* line, exec_log_slice& out)
{
    if (line->token_count < 3) {
        out.print(klog::level::ERROR,
                  "rfs_trimmed mount: usage: rfs_trimmed mount <dev> "
                  "[as X:]\n");
        return KURD_t{};
    }

    char dev[64];
    if (!copy_token(line->tokens[2], dev, sizeof(dev))) {
        out.print(klog::level::ERROR,
                  "rfs_trimmed mount: %.32s: bad_device_spec\n",
                  line->tokens[2].str);
        return KURD_t{};
    }

    char letter = 0;
    if (line->token_count >= 4) {
        if (!tok_is(line->tokens[3], "as") || line->token_count < 5) {
            out.print(klog::level::ERROR,
                      "rfs_trimmed mount: usage: rfs_trimmed mount "
                      "<dev> [as X:]\n");
            return KURD_t{};
        }
        if (!parse_letter_token(line->tokens[4], &letter)) {
            out.print(klog::level::ERROR,
                      "rfs_trimmed mount: %.8s: bad_device_spec "
                      "(want letter X:)\n",
                      line->tokens[4].str);
            return KURD_t{};
        }
        if (line->token_count > 5) {
            out.print(klog::level::ERROR,
                      "rfs_trimmed mount: usage: rfs_trimmed mount "
                      "<dev> [as X:]\n");
            return KURD_t{};
        }
    }

    // 参数先在本地校验完，再问确认：非法拼法不该弹危险命令确认。
    if (!kshell_v2::confirm_subcommand("rfs_trimmed mount")) {
        return KURD_t{};
    }

    mount_result r = mount_volume(dev, letter);
    if (!r.ok) {
        if (r.detail[0] != '\0') {
            out.print(klog::level::ERROR,
                      "rfs_trimmed mount: %s: %s (%s)\n",
                      dev, r.reason, r.detail);
        } else {
            out.print(klog::level::ERROR,
                      "rfs_trimmed mount: %s: %s\n", dev, r.reason);
        }
        return KURD_t{};
    }

    const volume_slot* s = slot_for_letter(r.letter);
    if (s == nullptr) {
        out.print(klog::level::ERROR,
                  "rfs_trimmed mount: %s: volume_gone\n", dev);
        return KURD_t{};
    }
    out.print(klog::level::INFO,
              "rfs_trimmed mount: ok letter=%c win=%s label=%s uuid=%s "
              "lbs=%u lbas=%llu\n",
              s->letter, s->win_name, s->label, s->uuid,
              (unsigned)s->lbs, (unsigned long long)s->capacity_lbas);
    return KURD_t{};
}

// ── mount_uuid：按 UUID 挂载（S1 诊断动词，供日志层上线前验证 D14）────────
KURD_t cmd_mount_uuid(const line_t* line, exec_log_slice& out)
{
    if (line->token_count < 3) {
        out.print(klog::level::ERROR,
                  "rfs_trimmed mount_uuid: usage: rfs_trimmed mount_uuid "
                  "<uuid> [as X:]\n");
        return KURD_t{};
    }

    char uuid_text[64];
    if (!copy_token(line->tokens[2], uuid_text, sizeof(uuid_text))) {
        out.print(klog::level::ERROR,
                  "rfs_trimmed mount_uuid: %.40s: bad_uuid\n",
                  line->tokens[2].str);
        return KURD_t{};
    }

    char letter = 0;
    if (line->token_count >= 4) {
        if (!tok_is(line->tokens[3], "as") || line->token_count < 5) {
            out.print(klog::level::ERROR,
                      "rfs_trimmed mount_uuid: usage: rfs_trimmed mount_uuid "
                      "<uuid> [as X:]\n");
            return KURD_t{};
        }
        if (!parse_letter_token(line->tokens[4], &letter)) {
            out.print(klog::level::ERROR,
                      "rfs_trimmed mount_uuid: %.8s: bad_device_spec "
                      "(want letter X:)\n",
                      line->tokens[4].str);
            return KURD_t{};
        }
        if (line->token_count > 5) {
            out.print(klog::level::ERROR,
                      "rfs_trimmed mount_uuid: usage: rfs_trimmed mount_uuid "
                      "<uuid> [as X:]\n");
            return KURD_t{};
        }
    }

    if (!kshell_v2::confirm_subcommand("rfs_trimmed mount_uuid")) {
        return KURD_t{};
    }

    mount_result r = mount_volume_by_uuid(uuid_text, letter);
    if (!r.ok) {
        if (r.detail[0] != '\0') {
            out.print(klog::level::ERROR,
                      "rfs_trimmed mount_uuid: %s: %s (%s)\n",
                      uuid_text, r.reason, r.detail);
        } else {
            out.print(klog::level::ERROR,
                      "rfs_trimmed mount_uuid: %s: %s\n",
                      uuid_text, r.reason);
        }
        return KURD_t{};
    }

    const volume_slot* s = slot_for_letter(r.letter);
    if (s == nullptr) {
        out.print(klog::level::ERROR,
                  "rfs_trimmed mount_uuid: %s: volume_gone\n", uuid_text);
        return KURD_t{};
    }
    out.print(klog::level::INFO,
              "rfs_trimmed mount_uuid: ok letter=%c win=%s label=%s uuid=%s "
              "lbs=%u lbas=%llu\n",
              s->letter, s->win_name, s->label, s->uuid,
              (unsigned)s->lbs, (unsigned long long)s->capacity_lbas);
    return KURD_t{};
}

// ── umount ─────────────────────────────────────────────────────────────
/// 拒绝卸载时把未关闭的句柄列出来（最多 kListHandles 条，给操作者看）。
void list_volume_handles(exec_log_slice& out, uint32_t vol_index)
{
    uint32_t shown = 0;
    uint32_t total = 0;
    for (uint32_t i = 0; i < kHandleSlotCount; ++i) {
        const handle_slot* hs = handle_slot_at(i);
        if (hs == nullptr || !hs->in_use || hs->vol != (uint8_t)vol_index) continue;
        ++total;
        if (shown >= kListHandles) continue;
        out.print(klog::level::INFO,
                  "rfs_trimmed umount: open handle=%llu vol=%c path=%s\n",
                  (unsigned long long)handle_number(i, hs->generation),
                  (char)('A' + hs->vol), hs->path);
        ++shown;
    }
    if (total > shown) {
        out.print(klog::level::INFO,
                  "rfs_trimmed umount: open ... (%u more)\n",
                  (unsigned)(total - shown));
    }
}

KURD_t cmd_umount(const line_t* line, exec_log_slice& out)
{
    if (line->token_count < 3) {
        out.print(klog::level::ERROR,
                  "rfs_trimmed umount: usage: rfs_trimmed umount "
                  "<X:> [--force]\n");
        return KURD_t{};
    }

    char letter = 0;
    char shown[8];
    if (!copy_token(line->tokens[2], shown, sizeof(shown)) ||
        !parse_letter_token(line->tokens[2], &letter)) {
        out.print(klog::level::ERROR,
                  "rfs_trimmed umount: %.16s: bad_device_spec "
                  "(want letter X:)\n",
                  line->tokens[2].str);
        return KURD_t{};
    }

    bool force = false;
    if (line->token_count >= 4) {
        if (!tok_is(line->tokens[3], "--force")) {
            out.print(klog::level::ERROR,
                      "rfs_trimmed umount: usage: rfs_trimmed umount "
                      "<X:> [--force]\n");
            return KURD_t{};
        }
        force = true;
        if (line->token_count > 4) {
            out.print(klog::level::ERROR,
                      "rfs_trimmed umount: usage: rfs_trimmed umount "
                      "<X:> [--force]\n");
            return KURD_t{};
        }
    }

    // 参数校验在确认之前（同 mount）。
    if (!kshell_v2::confirm_subcommand("rfs_trimmed umount")) {
        return KURD_t{};
    }

    umount_result r = umount_letter(letter, force);
    if (!r.ok) {
        print_error(out, "umount", shown, r.reason, r.detail);
        if (strcmp_in_kernel(r.reason, "handles_open") == 0) {
            list_volume_handles(out, (uint32_t)(letter - 'A'));
        }
        return KURD_t{};
    }
    out.print(klog::level::INFO, "rfs_trimmed umount: ok letter=%c win=%s\n",
              r.letter, r.win_name);
    // --force 的 close 结果不能吞掉：entity 析构会兜底提交，但调用方有权
    // 知道有几条是正常 close 成功、几条只能靠兜底。
    if (force && (r.closed_handles != 0 || r.failed_closes != 0)) {
        out.print(klog::level::INFO,
                  "rfs_trimmed umount: force closed=%u failed=%u\n",
                  (unsigned)r.closed_handles, (unsigned)r.failed_closes);
    }
    return KURD_t{};
}

// ── open / close / handles ─────────────────────────────────────────────
KURD_t cmd_open(const line_t* line, exec_log_slice& out)
{
    if (line->token_count != 3) {
        print_usage(out, "open", "rfs_trimmed open <X:path>");
        return KURD_t{};
    }

    char sel[224];
    token_text(line->tokens[2], sel, sizeof(sel));

    char letter = 0;
    char path[kHandlePathMax];
    if (path_token_too_long(line->tokens[2])) {
        print_error(out, "open", sel, "path_too_long",
                    "limit=191 bytes after X:");
        return KURD_t{};
    }
    if (!parse_vol_path(line->tokens[2], &letter, path, sizeof(path))) {
        print_error(out, "open", sel, "bad_device_spec",
                    "want X:/absolute/path");
        return KURD_t{};
    }

    volume_slot* vs = nullptr;
    if (!fetch_volume(out, "open", sel, letter, &vs)) return KURD_t{};
    if (vs->fs == nullptr) {
        print_error(out, "open", sel, "volume_gone");
        return KURD_t{};
    }

    // open 可能创建文件 → 写盘动词，参数校验完再问确认。
    if (!kshell_v2::confirm_subcommand("rfs_trimmed open")) return KURD_t{};

    living_file_t f = vs->fs->open(path);
    if (f.err < 0) {
        print_rc_error(out, "open", sel, f.err);
        return KURD_t{};
    }

    uint32_t slot_index = 0;
    if (!handle_find_free_slot(&slot_index)) {
        // 表满：刚打开的句柄必须立刻关掉，否则 entity 里留下孤儿。
        f.fs->close(f);
        print_error(out, "open", sel, "handle_table_full");
        return KURD_t{};
    }

    uint64_t handle = 0;
    if (handle_alloc(slot_index, (uint32_t)(letter - 'A'), f, path,
                     &handle) != handle_state::ok) {
        f.fs->close(f);
        print_error(out, "open", sel, "handle_table_full");
        return KURD_t{};
    }
    ++vs->open_handles;

    int64_t size = -1;
    if (!file_size(f, &size)) size = -1;

    out.print(klog::level::INFO,
              "rfs_trimmed open: ok handle=%llu vol=%c win=%s d_ino=%llu "
              "path=%s size=%lld\n",
              (unsigned long long)handle, letter, vs->win_name,
              (unsigned long long)f.d_ino, path, (long long)size);
    return KURD_t{};
}

KURD_t cmd_close(const line_t* line, exec_log_slice& out)
{
    if (line->token_count != 3) {
        print_usage(out, "close", "rfs_trimmed close <h>");
        return KURD_t{};
    }

    char sel[32];
    token_text(line->tokens[2], sel, sizeof(sel));

    uint64_t h = 0;
    if (!token_num(line->tokens[2], &h)) {
        print_error(out, "close", sel, "bad_handle");
        return KURD_t{};
    }

    handle_slot* hs = nullptr;
    volume_slot* vs = nullptr;
    if (!fetch_handle(out, "close", sel, h, &hs, &vs)) return KURD_t{};

    /* 外部钉住的句柄只能由持有者解钉后再 close（v2.2 D13）。 */
    if (hs->hold != hold_owner::none) {
        out.print(klog::level::ERROR,
                  "rfs_trimmed close: %s: handle_held (owner=%s)\n",
                  sel, hold_owner_name(hs->hold));
        return KURD_t{};
    }

    const int rc = vs->fs->close(hs->file);
    if (rc < 0) {
        print_rc_error(out, "close", sel, rc);
        return KURD_t{};
    }

    handle_free(h);
    if (vs->open_handles > 0) --vs->open_handles;

    out.print(klog::level::INFO, "rfs_trimmed close: ok handle=%llu\n",
              (unsigned long long)h);
    return KURD_t{};
}

void cmd_handles(exec_log_slice& out)
{
    out.print(klog::level::INFO, "rfs_trimmed handles: open=%u\n",
              (unsigned)handle_total());
    for (uint32_t i = 0; i < kHandleSlotCount; ++i) {
        const handle_slot* hs = handle_slot_at(i);
        if (hs == nullptr || !hs->in_use) continue;
        out.print(klog::level::INFO,
                  "rfs_trimmed handles: handle=%llu vol=%c hold=%s path=%s\n",
                  (unsigned long long)handle_number(i, hs->generation),
                  (char)('A' + hs->vol), hold_owner_name(hs->hold), hs->path);
    }
}

// ── stat ───────────────────────────────────────────────────────────────
KURD_t cmd_stat(const line_t* line, exec_log_slice& out)
{
    if (line->token_count != 3) {
        print_usage(out, "stat", "rfs_trimmed stat <h>");
        return KURD_t{};
    }

    char sel[32];
    token_text(line->tokens[2], sel, sizeof(sel));

    uint64_t h = 0;
    if (!token_num(line->tokens[2], &h)) {
        print_error(out, "stat", sel, "bad_handle");
        return KURD_t{};
    }

    handle_slot* hs = nullptr;
    volume_slot* vs = nullptr;
    if (!fetch_handle(out, "stat", sel, h, &hs, &vs)) return KURD_t{};

    /* entity 没有 stat：size 由 lseek(cur) → lseek(end) → lseek(set) 换算，
     * 期间会短暂移动游标，最后必须还原到进入时的位置。 */
    const living_file_t f = hs->file;
    const int64_t cur = f.fs->lseek(f, 0, ravenfs_entity_t::seek_cur);
    if (cur < 0) {
        print_rc_error(out, "stat", sel, (int)cur);
        return KURD_t{};
    }
    const int64_t end = f.fs->lseek(f, 0, ravenfs_entity_t::seek_end);
    if (end < 0) {
        f.fs->lseek(f, cur, ravenfs_entity_t::seek_set);  // 尽力还原
        print_rc_error(out, "stat", sel, (int)end);
        return KURD_t{};
    }
    if (f.fs->lseek(f, cur, ravenfs_entity_t::seek_set) < 0) {
        print_rc_error(out, "stat", sel, -(int)RC_ERR_STATE);
        return KURD_t{};
    }

    out.print(klog::level::INFO,
              "rfs_trimmed stat: handle=%llu vol=%c path=%s d_ino=%llu "
              "size=%lld cursor=%lld state=%s\n",
              (unsigned long long)h, vs->letter, hs->path,
              (unsigned long long)f.d_ino, (long long)end, (long long)cur,
              vol_state_name(vs->state));
    return KURD_t{};
}

// ── read / pread / write / pwrite ──────────────────────────────────────
KURD_t cmd_read(const line_t* line, exec_log_slice& out)
{
    if (line->token_count != 4) {
        print_usage(out, "read", "rfs_trimmed read <h> <len>");
        return KURD_t{};
    }

    char sel[32];
    token_text(line->tokens[2], sel, sizeof(sel));

    uint64_t h = 0;
    uint64_t len = 0;
    if (!token_num(line->tokens[2], &h)) {
        print_error(out, "read", sel, "bad_handle");
        return KURD_t{};
    }
    if (!token_num(line->tokens[3], &len)) {
        print_error(out, "read", sel, "bad_len");
        return KURD_t{};
    }
    if (len > kIoBytes) {
        print_error(out, "read", sel, "too_large", "limit=65536");
        return KURD_t{};
    }

    handle_slot* hs = nullptr;
    volume_slot* vs = nullptr;
    if (!fetch_handle(out, "read", sel, h, &hs, &vs)) return KURD_t{};

    const int64_t n = vs->fs->read(hs->file, g_io, len);
    if (n < 0) {
        print_rc_error(out, "read", sel, (int)n);
        return KURD_t{};
    }
    out.print(klog::level::INFO, "rfs_trimmed read: ok handle=%llu bytes=%lld\n",
              (unsigned long long)h, (long long)n);
    dump_hex(out, g_io, (uint64_t)n < kDumpBytes ? (uint64_t)n : kDumpBytes);
    return KURD_t{};
}

KURD_t cmd_pread(const line_t* line, exec_log_slice& out)
{
    if (line->token_count != 5) {
        print_usage(out, "pread", "rfs_trimmed pread <h> <off> <len>");
        return KURD_t{};
    }

    char sel[32];
    token_text(line->tokens[2], sel, sizeof(sel));

    uint64_t h = 0;
    uint64_t off = 0;
    uint64_t len = 0;
    if (!token_num(line->tokens[2], &h)) {
        print_error(out, "pread", sel, "bad_handle");
        return KURD_t{};
    }
    if (!token_num(line->tokens[3], &off)) {
        print_error(out, "pread", sel, "bad_offset");
        return KURD_t{};
    }
    if (!token_num(line->tokens[4], &len)) {
        print_error(out, "pread", sel, "bad_len");
        return KURD_t{};
    }
    if (len > kIoBytes) {
        print_error(out, "pread", sel, "too_large", "limit=65536");
        return KURD_t{};
    }

    handle_slot* hs = nullptr;
    volume_slot* vs = nullptr;
    if (!fetch_handle(out, "pread", sel, h, &hs, &vs)) return KURD_t{};

    const int64_t n = vs->fs->pread(hs->file, g_io, len, off);
    if (n < 0) {
        print_rc_error(out, "pread", sel, (int)n);
        return KURD_t{};
    }
    out.print(klog::level::INFO,
              "rfs_trimmed pread: ok handle=%llu bytes=%lld\n",
              (unsigned long long)h, (long long)n);
    dump_hex(out, g_io, (uint64_t)n < kDumpBytes ? (uint64_t)n : kDumpBytes);
    return KURD_t{};
}

/// write/pwrite 的确定性图案：默认 0x5A，byte 参数 1..255 循环填充。
bool parse_pattern(const line_t* line, size_t index, unsigned char* out)
{
    *out = 0x5A;
    if (line->token_count <= index) return true;
    uint64_t v = 0;
    if (!token_num(line->tokens[index], &v)) return false;
    if (v < 1 || v > 255) return false;
    *out = (unsigned char)v;
    return true;
}

void fill_pattern(unsigned char* buf, uint64_t len, unsigned char byte)
{
    for (uint64_t i = 0; i < len; ++i) buf[i] = byte;
}

KURD_t cmd_write(const line_t* line, exec_log_slice& out)
{
    if (line->token_count < 4 || line->token_count > 5) {
        print_usage(out, "write", "rfs_trimmed write <h> <len> [byte]");
        return KURD_t{};
    }

    char sel[32];
    token_text(line->tokens[2], sel, sizeof(sel));

    uint64_t h = 0;
    uint64_t len = 0;
    unsigned char pattern = 0x5A;
    if (!token_num(line->tokens[2], &h)) {
        print_error(out, "write", sel, "bad_handle");
        return KURD_t{};
    }
    if (!token_num(line->tokens[3], &len)) {
        print_error(out, "write", sel, "bad_len");
        return KURD_t{};
    }
    if (!parse_pattern(line, 4, &pattern)) {
        print_error(out, "write", sel, "bad_len", "byte in 1..255");
        return KURD_t{};
    }
    if (len > kIoBytes) {
        print_error(out, "write", sel, "too_large", "limit=65536");
        return KURD_t{};
    }

    handle_slot* hs = nullptr;
    volume_slot* vs = nullptr;
    if (!fetch_handle(out, "write", sel, h, &hs, &vs)) return KURD_t{};

    if (!kshell_v2::confirm_subcommand("rfs_trimmed write")) return KURD_t{};

    fill_pattern(g_io, len, pattern);
    const int64_t n = vs->fs->write(hs->file, g_io, len);
    if (n < 0) {
        print_rc_error(out, "write", sel, (int)n);
        return KURD_t{};
    }
    out.print(klog::level::INFO, "rfs_trimmed write: ok handle=%llu bytes=%lld\n",
              (unsigned long long)h, (long long)n);
    return KURD_t{};
}

KURD_t cmd_pwrite(const line_t* line, exec_log_slice& out)
{
    if (line->token_count < 5 || line->token_count > 6) {
        print_usage(out, "pwrite",
                    "rfs_trimmed pwrite <h> <off> <len> [byte]");
        return KURD_t{};
    }

    char sel[32];
    token_text(line->tokens[2], sel, sizeof(sel));

    uint64_t h = 0;
    uint64_t off = 0;
    uint64_t len = 0;
    unsigned char pattern = 0x5A;
    if (!token_num(line->tokens[2], &h)) {
        print_error(out, "pwrite", sel, "bad_handle");
        return KURD_t{};
    }
    if (!token_num(line->tokens[3], &off)) {
        print_error(out, "pwrite", sel, "bad_offset");
        return KURD_t{};
    }
    if (!token_num(line->tokens[4], &len)) {
        print_error(out, "pwrite", sel, "bad_len");
        return KURD_t{};
    }
    if (!parse_pattern(line, 5, &pattern)) {
        print_error(out, "pwrite", sel, "bad_len", "byte in 1..255");
        return KURD_t{};
    }
    if (len > kIoBytes) {
        print_error(out, "pwrite", sel, "too_large", "limit=65536");
        return KURD_t{};
    }

    handle_slot* hs = nullptr;
    volume_slot* vs = nullptr;
    if (!fetch_handle(out, "pwrite", sel, h, &hs, &vs)) return KURD_t{};

    if (!kshell_v2::confirm_subcommand("rfs_trimmed pwrite")) return KURD_t{};

    fill_pattern(g_io, len, pattern);
    const int64_t n = vs->fs->pwrite(hs->file, g_io, len, off);
    if (n < 0) {
        print_rc_error(out, "pwrite", sel, (int)n);
        return KURD_t{};
    }
    out.print(klog::level::INFO,
              "rfs_trimmed pwrite: ok handle=%llu bytes=%lld\n",
              (unsigned long long)h, (long long)n);
    return KURD_t{};
}

// ── seek / trunc / punch ───────────────────────────────────────────────
KURD_t cmd_seek(const line_t* line, exec_log_slice& out)
{
    if (line->token_count < 4 || line->token_count > 5) {
        print_usage(out, "seek", "rfs_trimmed seek <h> <off> [set|cur|end]");
        return KURD_t{};
    }

    char sel[32];
    token_text(line->tokens[2], sel, sizeof(sel));

    uint64_t h = 0;
    uint64_t uoff = 0;
    if (!token_num(line->tokens[2], &h)) {
        print_error(out, "seek", sel, "bad_handle");
        return KURD_t{};
    }
    if (!token_num(line->tokens[3], &uoff) || uoff > 0x7FFFFFFFFFFFFFFFull) {
        print_error(out, "seek", sel, "bad_offset");
        return KURD_t{};
    }

    int whence = ravenfs_entity_t::seek_set;
    if (line->token_count == 5) {
        if (tok_is(line->tokens[4], "set")) {
            whence = ravenfs_entity_t::seek_set;
        } else if (tok_is(line->tokens[4], "cur")) {
            whence = ravenfs_entity_t::seek_cur;
        } else if (tok_is(line->tokens[4], "end")) {
            whence = ravenfs_entity_t::seek_end;
        } else {
            print_error(out, "seek", sel, "bad_offset",
                        "whence is set|cur|end");
            return KURD_t{};
        }
    }

    handle_slot* hs = nullptr;
    volume_slot* vs = nullptr;
    if (!fetch_handle(out, "seek", sel, h, &hs, &vs)) return KURD_t{};

    const int64_t cur = vs->fs->lseek(hs->file, (int64_t)uoff, whence);
    if (cur < 0) {
        print_rc_error(out, "seek", sel, (int)cur);
        return KURD_t{};
    }
    out.print(klog::level::INFO,
              "rfs_trimmed seek: ok handle=%llu cursor=%lld\n",
              (unsigned long long)h, (long long)cur);
    return KURD_t{};
}

KURD_t cmd_trunc(const line_t* line, exec_log_slice& out)
{
    if (line->token_count != 4) {
        print_usage(out, "trunc", "rfs_trimmed trunc <h> <size>");
        return KURD_t{};
    }

    char sel[32];
    token_text(line->tokens[2], sel, sizeof(sel));

    uint64_t h = 0;
    uint64_t size = 0;
    if (!token_num(line->tokens[2], &h)) {
        print_error(out, "trunc", sel, "bad_handle");
        return KURD_t{};
    }
    if (!token_num(line->tokens[3], &size)) {
        print_error(out, "trunc", sel, "bad_len");
        return KURD_t{};
    }

    handle_slot* hs = nullptr;
    volume_slot* vs = nullptr;
    if (!fetch_handle(out, "trunc", sel, h, &hs, &vs)) return KURD_t{};

    if (!kshell_v2::confirm_subcommand("rfs_trimmed trunc")) return KURD_t{};

    const int rc = vs->fs->truncate(hs->file, size);
    if (rc < 0) {
        print_rc_error(out, "trunc", sel, rc);
        return KURD_t{};
    }
    out.print(klog::level::INFO,
              "rfs_trimmed trunc: ok handle=%llu size=%lld\n",
              (unsigned long long)h, (long long)size);
    return KURD_t{};
}

KURD_t cmd_punch(const line_t* line, exec_log_slice& out)
{
    if (line->token_count != 5) {
        print_usage(out, "punch", "rfs_trimmed punch <h> <off> <len>");
        return KURD_t{};
    }

    char sel[32];
    token_text(line->tokens[2], sel, sizeof(sel));

    uint64_t h = 0;
    uint64_t off = 0;
    uint64_t len = 0;
    if (!token_num(line->tokens[2], &h)) {
        print_error(out, "punch", sel, "bad_handle");
        return KURD_t{};
    }
    if (!token_num(line->tokens[3], &off)) {
        print_error(out, "punch", sel, "bad_offset");
        return KURD_t{};
    }
    if (!token_num(line->tokens[4], &len)) {
        print_error(out, "punch", sel, "bad_len");
        return KURD_t{};
    }

    handle_slot* hs = nullptr;
    volume_slot* vs = nullptr;
    if (!fetch_handle(out, "punch", sel, h, &hs, &vs)) return KURD_t{};

    if (!kshell_v2::confirm_subcommand("rfs_trimmed punch")) return KURD_t{};

    const int rc = vs->fs->punch_hole(hs->file, off, len);
    if (rc < 0) {
        print_rc_error(out, "punch", sel, rc);
        return KURD_t{};
    }
    out.print(klog::level::INFO,
              "rfs_trimmed punch: ok handle=%llu off=%llu len=%llu\n",
              (unsigned long long)h, (unsigned long long)off,
              (unsigned long long)len);
    return KURD_t{};
}

// ── mkdir / sync ───────────────────────────────────────────────────────
KURD_t cmd_mkdir(const line_t* line, exec_log_slice& out)
{
    if (line->token_count != 3) {
        print_usage(out, "mkdir", "rfs_trimmed mkdir <X:path>");
        return KURD_t{};
    }

    char sel[224];
    token_text(line->tokens[2], sel, sizeof(sel));

    char letter = 0;
    char path[kHandlePathMax];
    if (path_token_too_long(line->tokens[2])) {
        print_error(out, "mkdir", sel, "path_too_long",
                    "limit=191 bytes after X:");
        return KURD_t{};
    }
    if (!parse_vol_path(line->tokens[2], &letter, path, sizeof(path))) {
        print_error(out, "mkdir", sel, "bad_device_spec",
                    "want X:/absolute/path");
        return KURD_t{};
    }

    volume_slot* vs = nullptr;
    if (!fetch_volume(out, "mkdir", sel, letter, &vs)) return KURD_t{};
    if (vs->fs == nullptr) {
        print_error(out, "mkdir", sel, "volume_gone");
        return KURD_t{};
    }

    // 幂等、不删数据 → 无需确认（草案 §6.2）。
    const int rc = vs->fs->mkdir(path);
    if (rc < 0) {
        print_rc_error(out, "mkdir", sel, rc);
        return KURD_t{};
    }
    out.print(klog::level::INFO, "rfs_trimmed mkdir: ok win=%s path=%s\n",
              vs->win_name, path);
    return KURD_t{};
}

KURD_t cmd_sync(const line_t* line, exec_log_slice& out)
{
    if (line->token_count != 3) {
        print_usage(out, "sync", "rfs_trimmed sync <X:>");
        return KURD_t{};
    }

    char sel[16];
    token_text(line->tokens[2], sel, sizeof(sel));

    char letter = 0;
    if (!parse_letter_token(line->tokens[2], &letter)) {
        print_error(out, "sync", sel, "bad_device_spec", "want letter X:");
        return KURD_t{};
    }

    volume_slot* vs = nullptr;
    if (!fetch_volume(out, "sync", sel, letter, &vs)) return KURD_t{};
    if (vs->fs == nullptr) {
        print_error(out, "sync", sel, "volume_gone");
        return KURD_t{};
    }

    const int rc = vs->fs->sync();
    if (rc < 0) {
        print_rc_error(out, "sync", sel, rc);
        return KURD_t{};
    }
    out.print(klog::level::INFO, "rfs_trimmed sync: ok win=%s\n",
              vs->win_name);
    return KURD_t{};
}

// ── dump：整卷转储（独立线程；kshell 只负责生成/观察/收尸）─────────────
/// `D` / `D:` 都收（dump 是唯一允许省略冒号的形式，命令要短）。
bool parse_dump_letter(const token_t& t, char* out)
{
    if (t.len == 2 && t.str[1] == ':') {
        char c = t.str[0];
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        if (c < 'A' || c > 'Z') return false;
        *out = c;
        return true;
    }
    if (t.len == 1) {
        char c = t.str[0];
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        if (c < 'A' || c > 'Z') return false;
        *out = c;
        return true;
    }
    return false;
}

struct dump_log_ctx {
    exec_log_slice* out;
};

void dump_log_line(void* ctx, const char* line)
{
    dump_log_ctx* c = static_cast<dump_log_ctx*>(ctx);
    if (c != nullptr && c->out != nullptr)
        c->out->print(klog::level::INFO, "dump| %s\n", line);
}

KURD_t cmd_dump(const line_t* line, exec_log_slice& out)
{
    /* 每个 dump 子命令都先尝试收尸：死线程 + 卷租约 + busy 一起清。 */
    const bool reaped = dump_reap_if_finished();
    (void)reaped;

    if (line->token_count == 3 && tok_is(line->tokens[2], "stats")) {
        dump_stats_view sv{};
        dump_stats(&sv);
        if (sv.phase == dump_phase::idle && !sv.active) {
            out.print(klog::level::INFO, "rfs_trimmed dump stats: idle (no dump)\n");
            return KURD_t{};
        }
        out.print(klog::level::INFO,
                  "rfs_trimmed dump stats: state=%s tid=%llu letter=%c "
                  "done=%llu/%lluMiB age=%llums rc=%d\n",
                  dump_phase_name(sv.phase), (unsigned long long)sv.tid,
                  sv.letter != 0 ? sv.letter : '-',
                  (unsigned long long)(sv.done_bytes >> 20),
                  (unsigned long long)(sv.total_bytes >> 20),
                  (unsigned long long)sv.age_ms, sv.rc);
        out.print(klog::level::INFO,
                  "rfs_trimmed dump stats: name=%s segs=%llu "
                  "free_before=%lluMiB free_after=%lluMiB\n",
                  sv.name[0] != '\0' ? sv.name : "-",
                  (unsigned long long)sv.segs,
                  (unsigned long long)(sv.free_before >> 8),
                  (unsigned long long)(sv.free_after >> 8));
        out.print(klog::level::INFO,
                  "rfs_trimmed dump stats: nvme submit=%llu processed=%llu irq=%llu "
                  "(delta sub=%llu proc=%llu irq=%llu)\n",
                  (unsigned long long)sv.nvme_submit,
                  (unsigned long long)sv.nvme_processed,
                  (unsigned long long)sv.nvme_irq,
                  (unsigned long long)(sv.nvme_submit - sv.nvme_submit_base),
                  (unsigned long long)(sv.nvme_processed - sv.nvme_processed_base),
                  (unsigned long long)(sv.nvme_irq - sv.nvme_irq_base));
        if (sv.active && sv.phase == dump_phase::running && sv.age_ms > 5000) {
            out.print(klog::level::WARNING,
                      "rfs_trimmed dump stats: STALL age=%llums "
                      "（看 nvme 三项是否还在动；不动=完成路径卡住）\n",
                      (unsigned long long)sv.age_ms);
        }
        return KURD_t{};
    }

    if (line->token_count == 3 && tok_is(line->tokens[2], "log")) {
        dump_log_ctx ctx{&out};
        uint32_t skipped = 0;
        const uint32_t n = dump_log_drain(&dump_log_line, &ctx, &skipped);
        if (skipped != 0)
            out.print(klog::level::WARNING,
                      "rfs_trimmed dump log: ring overwrote %u lines\n",
                      (unsigned)skipped);
        out.print(klog::level::INFO,
                  "rfs_trimmed dump log: %u lines (oldest first)\n", (unsigned)n);
        /* 最后一条 dump 子命令顺手收尸（若线程已死）。 */
        if (dump_reap_if_finished())
            out.print(klog::level::INFO,
                      "rfs_trimmed dump log: thread reaped, volume released\n");
        return KURD_t{};
    }

    if (line->token_count == 3 && tok_is(line->tokens[2], "stop")) {
        char reason[112] = {};
        if (dump_stop(reason, sizeof(reason))) {
            dump_stats_view sv{};
            dump_stats(&sv);
            out.print(klog::level::INFO,
                      "rfs_trimmed dump stop: ok (phase=%s, volume released)\n",
                      dump_phase_name(sv.phase));
        } else {
            out.print(klog::level::ERROR,
                      "rfs_trimmed dump stop: %s\n", reason);
        }
        return KURD_t{};
    }

    if (line->token_count != 3) {
        print_usage(out, "dump",
                    "rfs_trimmed dump <X:> | dump stats | dump log | dump stop");
        return KURD_t{};
    }

    char sel[16];
    token_text(line->tokens[2], sel, sizeof(sel));
    char letter = 0;
    if (!parse_dump_letter(line->tokens[2], &letter)) {
        print_error(out, "dump", sel, "bad_device_spec", "want letter X: or X");
        return KURD_t{};
    }

    /* 不弹 confirm：文件名带盐（永不覆盖旧文件）、空间闸门在 open 之前，
     * 且这条命令本身就是明确意图。保持「一条命令触发」的体感。 */
    dump_start_result r{};
    if (!dump_start(letter, &r)) {
        print_error(out, "dump", sel, "refused", r.reason);
        return KURD_t{};
    }
    out.print(klog::level::INFO,
              "rfs_trimmed dump: spawned tid=%llu letter=%c free=%lluMiB "
              "need=%lluMiB segs=%u\n"
              "  progress: rfs_trimmed dump stats | log | stop\n",
              (unsigned long long)r.tid, letter,
              (unsigned long long)(r.free_blocks >> 8),
              (unsigned long long)(r.need_blocks >> 8), (unsigned)r.segs);
    return KURD_t{};
}

// ── 分派 ───────────────────────────────────────────────────────────────
void print_usage_all(exec_log_slice& out)
{
    out.print(klog::level::ERROR,
              "Usage: rfs_trimmed <verb> ...\n"
              "  list | vol\n"
              "  mount <gendisk>|<gendisk>p<N> [as X:] | umount <X:> [--force]\n"
              "  mount_uuid <uuid> [as X:]   (S1 diagnostic)\n"
              "  open <X:path> | close <h> | handles | stat <h>\n"
              "  read <h> <len> | pread <h> <off> <len>\n"
              "  write <h> <len> [byte] | pwrite <h> <off> <len> [byte]\n"
              "  seek <h> <off> [set|cur|end]\n"
              "  trunc <h> <size> | punch <h> <off> <len>\n"
              "  mkdir <X:path> | sync <X:>\n"
              "  dump <X:> | dump stats | dump log | dump stop\n");
}

KURD_t cmd_rfs_trimmed(const line_t* line, exec_log_slice& out)
{
    /* 任意 rfs_trimmed 命令都顺手收尸：dump 线程已死就释放栈 + 卷租约 +
     * busy 标记，避免忘记跑 `dump log/stop` 时卷永远不可用。 */
    (void)dump_reap_if_finished();

    if (line->token_count < 2) {
        print_usage_all(out);
        return KURD_t{};
    }
    if (tok_is(line->tokens[1], "list")) {
        cmd_list(out);
    } else if (tok_is(line->tokens[1], "vol")) {
        cmd_vol(out);
    } else if (tok_is(line->tokens[1], "mount")) {
        return cmd_mount(line, out);
    } else if (tok_is(line->tokens[1], "mount_uuid")) {
        return cmd_mount_uuid(line, out);
    } else if (tok_is(line->tokens[1], "umount")) {
        return cmd_umount(line, out);
    } else if (tok_is(line->tokens[1], "open")) {
        return cmd_open(line, out);
    } else if (tok_is(line->tokens[1], "close")) {
        return cmd_close(line, out);
    } else if (tok_is(line->tokens[1], "handles")) {
        cmd_handles(out);
    } else if (tok_is(line->tokens[1], "stat")) {
        return cmd_stat(line, out);
    } else if (tok_is(line->tokens[1], "read")) {
        return cmd_read(line, out);
    } else if (tok_is(line->tokens[1], "pread")) {
        return cmd_pread(line, out);
    } else if (tok_is(line->tokens[1], "write")) {
        return cmd_write(line, out);
    } else if (tok_is(line->tokens[1], "pwrite")) {
        return cmd_pwrite(line, out);
    } else if (tok_is(line->tokens[1], "seek")) {
        return cmd_seek(line, out);
    } else if (tok_is(line->tokens[1], "trunc")) {
        return cmd_trunc(line, out);
    } else if (tok_is(line->tokens[1], "punch")) {
        return cmd_punch(line, out);
    } else if (tok_is(line->tokens[1], "mkdir")) {
        return cmd_mkdir(line, out);
    } else if (tok_is(line->tokens[1], "sync")) {
        return cmd_sync(line, out);
    } else if (tok_is(line->tokens[1], "dump")) {
        return cmd_dump(line, out);
    } else {
        out.print(klog::level::ERROR,
                  "rfs_trimmed: unknown subcommand\n");
    }
    return KURD_t{};
}

const kshell_v2_cmd_t g_rfs_trimmed_v2_command_table[] = {
    {"rfs_trimmed",
     "RavenFS test scaffold <list|vol|mount|mount_uuid|umount|open|close|"
     "handles|stat|read|pread|write|pwrite|seek|trunc|punch|mkdir|sync|"
     "dump>",
     cmd_rfs_trimmed, command_risk_level_t::SAFE, false},
};

} // namespace

void register_rfs_trimmed_kshell_v2_commands()
{
    kshell_v2::command_register_table(
        g_rfs_trimmed_v2_command_table,
        sizeof(g_rfs_trimmed_v2_command_table) /
            sizeof(g_rfs_trimmed_v2_command_table[0]));
}
