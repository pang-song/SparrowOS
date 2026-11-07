/**
 * rfs_trimmed_kshell.cpp — kshell `rfs_trimmed` 顶层命令（M1：list/vol/mount/umount）。
 *
 * 契约：Docs/ravenfs/kshell_rfs_trimmed_commands_draft.md（v2.1）与
 *       Docs/ravenfs/kshell_rfs_trimmed_execution_plan.md §3（稳定输出）。
 *
 * 顶层登记 SAFE + need_confirm=false；两个会改状态/写盘的动词（mount/umount）
 * 在 handler 内先走 kshell_v2::confirm_subcommand()，拒绝时零副作用。
 * 全部输出走 exec_log_slice::print（一次命令 = 一个原子输出块）。
 */
#include "shell/kshell_v2.h"
#include "shell/kshell_commands.h"
#include "log/exec_log_slice.h"
#include "util/OS_utils.h"
#include "block_device.hpp"
#include "gpt.h"                                  // kblk::gpt
#include "arch/x86_64/core_hardwares/NVMe/NVMe_surface.h"
#include "rfs_trimmed_state.h"

namespace {

using namespace rfs_trimmed;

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
                  "handles=%u state=%s\n",
                  s.letter, s.win_name, s.label, s.uuid,
                  (unsigned)s.open_handles, vol_state_name(s.state));
    }
}

// ── mount ──────────────────────────────────────────────────────────────
bool parse_letter_token(const token_t& t, char* out)
{
    if (t.len != 2 || t.str[1] != ':') return false;
    char c = t.str[0];
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    if (c < 'A' || c > 'Z') return false;
    *out = c;
    return true;
}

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

// ── umount ─────────────────────────────────────────────────────────────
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
        out.print(klog::level::ERROR, "rfs_trimmed umount: %s: %s\n",
                  shown, r.reason);
        return KURD_t{};
    }
    out.print(klog::level::INFO, "rfs_trimmed umount: ok letter=%c win=%s\n",
              r.letter, r.win_name);
    return KURD_t{};
}

KURD_t cmd_rfs_trimmed(const line_t* line, exec_log_slice& out)
{
    if (line->token_count < 2) {
        out.print(klog::level::ERROR,
                  "Usage: rfs_trimmed <list|vol|mount|umount> ...\n"
                  "        rfs_trimmed list\n"
                  "        rfs_trimmed vol\n"
                  "        rfs_trimmed mount <gendisk>|<gendisk>p<N> [as X:]\n"
                  "        rfs_trimmed umount <X:> [--force]\n");
        return KURD_t{};
    }
    if (tok_is(line->tokens[1], "list")) {
        cmd_list(out);
    } else if (tok_is(line->tokens[1], "vol")) {
        cmd_vol(out);
    } else if (tok_is(line->tokens[1], "mount")) {
        return cmd_mount(line, out);
    } else if (tok_is(line->tokens[1], "umount")) {
        return cmd_umount(line, out);
    } else {
        out.print(klog::level::ERROR,
                  "rfs_trimmed: unknown subcommand\n");
    }
    return KURD_t{};
}

const kshell_v2_cmd_t g_rfs_trimmed_v2_command_table[] = {
    {"rfs_trimmed",
     "RavenFS test scaffold <list|vol|mount|umount> (mount/umount need confirm)",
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
