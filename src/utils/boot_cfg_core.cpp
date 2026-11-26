// ════════════════════════════════════════════════════════════════
// boot_cfg_core.cpp — /boot.cfg.blob 的共享解析与落地核心
//
// 三端（init.elf / kernel.elf / panic.elf）共用这一份实现：
//   · 输入只有「一段完整连续加载的 boot_cfg_blob + 长度」，不关心从哪来；
//   · 完整性 / 语法 = boot_blob_praser（头 / 校验和 / 记录不变量）；
//   · 键表 / 类型 / 归属 = boot/boot_cfg.h 的 BOOT_CFG_SCHEMA；
//   · 落地 = 本文件唯一一份 apply_entry（新增键只改这里，不再三端各写一份）。
//
// 纪律：
//   · 无平台依赖：不含资产表 / 输出后端 / 页分配 / 堆 / 异常；
//   · 摸黑可用：解析与落地全程静默，统计交给调用方在输出就绪后补打；
//   · fail-safe：整份坏 / 单键坏都只回默认或丢该键，绝不 halt。
//   · owner_mask 决定本映像消费哪些键：命中才落地并计入 applied，
//     未命中计 foreign（schema 有、但属于别的映像）。
// ════════════════════════════════════════════════════════════════
#include "boot/boot_cfg.h"

#include "boot_blob_praser.hpp"
#include "util/text_cfg.h"   // bool01 / u64 / key_is（对 blob 切片的类型解释）

namespace {

// 有界拷贝文本值。调用方已保证 val_len <= 目标容量。
void copy_text(char* dst, const text_cfg_entry* e)
{
    uint32_t n = e->val_len;
    if (n > BOOT_CFG_UUID_STR_MAX) n = BOOT_CFG_UUID_STR_MAX;
    for (uint32_t i = 0; i < n; ++i) dst[i] = e->val[i];
    dst[n] = '\0';
}

// 有界、ASCII 大小写不敏感地比较切片与字面量（token 解析专用）。
// 字面量必须是大写：比较时把输入字节折叠成大写再比。
bool token_is(const text_cfg_entry* e, const char* lit)
{
    uint16_t i = 0;
    for (; i < e->val_len; ++i) {
        char c = lit[i];
        if (c == '\0') return false;                 // 输入更长
        char v = e->val[i];
        if (v >= 'a' && v <= 'z') v = (char)(v - 'a' + 'A');
        if (v != c) return false;
    }
    return lit[i] == '\0';                           // 输入更短也不行
}

// 路径键的有界拷贝：不套 copy_text() 的 36 字符 UUID 上限。
bool copy_path(char* dst, const text_cfg_entry* e)
{
    if (e->val_len > BOOT_CFG_PATH_STR_MAX) return false;
    for (uint32_t i = 0; i < e->val_len; ++i) dst[i] = e->val[i];
    dst[e->val_len] = '\0';
    return true;
}

// kshell.script.echo / review 的端口 token → 枚举。
// 未知 token 返回 false：调用方保持编译期默认（NONE）并计 invalid。
bool parse_sink(const text_cfg_entry* e, kshell_script_sink_t* out)
{
    if (token_is(e, "NONE"))   { *out = kshell_script_sink_t::NONE;   return true; }
    if (token_is(e, "UART"))   { *out = kshell_script_sink_t::UART;   return true; }
    if (token_is(e, "SCREEN")) { *out = kshell_script_sink_t::SCREEN; return true; }
    if (token_is(e, "DBGCON")) { *out = kshell_script_sink_t::DBGCON; return true; }
    return false;
}

// 单键落地。返回 true = 已消费且值合法；false = 类型错/越界（调用方计 invalid）。
// 只有 owner 命中本映像的键会走到这里（调度在 boot_cfg_apply_blob 里）。
bool apply_entry(const text_cfg_entry* e, boot_cfg_t* out)
{
    bool     b = false;
    uint64_t u = 0;

    // ── kernel 世界：日志文本后端（相互独立；环 ring_log 恒开，不在此列）──
    if (text_cfg_key_is(e, "log.uart")) {
        if (!text_cfg_bool01(e, &b)) return false;
        out->log_uart = b;
        return true;
    }
    if (text_cfg_key_is(e, "log.gop")) {
        if (!text_cfg_bool01(e, &b)) return false;
        out->log_gop = b;
        return true;
    }

    // ── kernel 世界：世界选择 / shell 前端 ──
    if (text_cfg_key_is(e, "ymir.mode")) {
        if (!text_cfg_u64(e, &u) || u > (uint64_t)ymir_mode_t::TEST_SYNC) return false;
        out->ymir = (ymir_mode_t)u;
        return true;
    }
    if (text_cfg_key_is(e, "kshell.frontend")) {
        if (!text_cfg_u64(e, &u) || u > 4) return false;   // 0=none 1=screen 2=spdb_net 3=ci_magicbp 4=script
        out->kshell_frontend = (uint8_t)u;
        return true;
    }

    // ── kernel 世界：kshell_v2 SCRIPT 前端 ──
    // 端口 token = 显式字符串、单选。未知 token 一律返回 false → 保持编译期默认
    // （echo/review 的默认是 NONE、finish 的默认是 RESET）并计 invalid。
    // `finish` 落 RESET 是刻意的：只有 reset 会走 fs 卸载，保证日志平稳落地。
    if (text_cfg_key_is(e, "kshell.script.path")) {
        return copy_path(out->kshell_script_path, e);
    }
    if (text_cfg_key_is(e, "kshell.script.echo")) {
        return parse_sink(e, &out->kshell_script_echo);
    }
    if (text_cfg_key_is(e, "kshell.script.review")) {
        return parse_sink(e, &out->kshell_script_review);
    }
    if (text_cfg_key_is(e, "kshell.script.review_wait_ms")) {
        // 上限 600000 ms = 10 分钟：审查是"知情"，不是"挂死在这里"。
        if (!text_cfg_u64(e, &u) || u > 600000) return false;
        out->kshell_script_review_wait_ms = (uint32_t)u;
        return true;
    }
    if (text_cfg_key_is(e, "kshell.script.job_wait_ms")) {
        // 上限 600000 ms 与 review_wait_ms 同口径：这是"有界等待"，不是"允许挂死"。
        if (!text_cfg_u64(e, &u) || u > 600000) return false;
        out->kshell_script_job_wait_ms = (uint32_t)u;
        return true;
    }
    if (text_cfg_key_is(e, "kshell.script.finish")) {
        if (token_is(e, "RESET")) { out->kshell_script_finish = kshell_script_finish_t::RESET; return true; }
        if (token_is(e, "NONE"))  { out->kshell_script_finish = kshell_script_finish_t::NONE;  return true; }
        return false;   // 未知 token → 保持默认 RESET，计 invalid
    }

    // ── kernel 世界：B 段硬性启动要求 ──
    if (text_cfg_key_is(e, "require.i8042")) {
        if (!text_cfg_bool01(e, &b)) return false;
        out->require_i8042 = b;
        return true;
    }

    // ── kernel 世界：panic.elf 冒烟场景 ──
    if (text_cfg_key_is(e, "panic.mvp")) {
        if (!text_cfg_u64(e, &u) || u > 4) return false;
        out->panic_mvp = (uint8_t)u;
        return true;
    }

    // ── kernel 世界：Intel PT 环大小：128 KiB << value，上限 16（8 GiB/核）
    //    只挡移位溢出；「太大」的实际把关是 bring-up 的 FPA 分配 + 75% 水位线。 ──
    if (text_cfg_key_is(e, "pt.ring_shift")) {
        if (!text_cfg_u64(e, &u) || u > 16) return false;
        out->pt_ring_shift = (uint8_t)u;
        return true;
    }

    // ── init 世界：日志落盘总闸 / 目标卷 ──
    if (text_cfg_key_is(e, "init.leave_with_log")) {
        if (!text_cfg_bool01(e, &b)) return false;
        out->leave_with_log = b;
        return true;
    }
    if (text_cfg_key_is(e, "init.leave_with_log.target_partition_uuid")) {
        if (e->val_len > BOOT_CFG_UUID_STR_MAX) return false;
        copy_text(out->leave_with_log_target_uuid, e);
        return true;
    }
    if (text_cfg_key_is(e, "init.leave_with_log.dump_full_ram")) {
        if (!text_cfg_bool01(e, &b)) return false;
        out->leave_with_log_dump_full_ram = b;
        return true;
    }
    if (text_cfg_key_is(e, "init.leave_with_log.row_hammer_attackt_reasearch")) {
        if (!text_cfg_bool01(e, &b)) return false;
        out->leave_with_log_row_hammer = b;
        return true;
    }

    // ── init 世界：r8169 实验开关 ──
    if (text_cfg_key_is(e, "init.leave_with_log.r8169_probe")) {
        if (!text_cfg_bool01(e, &b)) return false;
        out->leave_with_log_r8169_probe = b;
        return true;
    }
    if (text_cfg_key_is(e, "init.leave_with_log.r8169_reset_experiment")) {
        if (!text_cfg_bool01(e, &b)) return false;
        out->leave_with_log_r8169_reset_experiment = b;
        return true;
    }
    if (text_cfg_key_is(e, "init.leave_with_log.r8169_tx_hello")) {
        if (!text_cfg_bool01(e, &b)) return false;
        out->leave_with_log_r8169_tx_hello = b;
        return true;
    }
    if (text_cfg_key_is(e, "init.leave_with_log.r8169_clock_ruler")) {
        if (!text_cfg_bool01(e, &b)) return false;
        out->leave_with_log_r8169_clock_ruler = b;
        return true;
    }
    if (text_cfg_key_is(e, "init.leave_with_log.r8169_tx_timeline")) {
        if (!text_cfg_bool01(e, &b)) return false;
        out->leave_with_log_r8169_tx_timeline = b;
        return true;
    }
    if (text_cfg_key_is(e, "init.leave_with_log.r8169_fwd_window")) {
        if (!text_cfg_bool01(e, &b)) return false;
        out->leave_with_log_r8169_fwd_window = b;
        return true;
    }
    if (text_cfg_key_is(e, "init.leave_with_log.r8169_rx_window")) {
        if (!text_cfg_bool01(e, &b)) return false;
        out->leave_with_log_r8169_rx_window = b;
        return true;
    }
    if (text_cfg_key_is(e, "init.leave_with_log.r8169_rx_reset")) {
        if (!text_cfg_bool01(e, &b)) return false;
        out->leave_with_log_r8169_rx_reset = b;
        return true;
    }
    if (text_cfg_key_is(e, "init.leave_with_log.r8169_jumbo")) {
        if (!text_cfg_bool01(e, &b)) return false;
        out->leave_with_log_r8169_jumbo = b;
        return true;
    }
    if (text_cfg_key_is(e, "init.leave_with_log.r8169_rx_variant")) {
        // 变体名比 UUID 短，同样走有界拷贝；空值 = "base"。
        if (e->val_len > BOOT_CFG_PATH_STR_MAX) return false;
        for (uint32_t i = 0; i < e->val_len; ++i) {
            out->leave_with_log_r8169_rx_variant[i] = e->val[i];
        }
        out->leave_with_log_r8169_rx_variant[e->val_len] = '\0';
        return true;
    }
    if (text_cfg_key_is(e, "init.leave_with_log.r8169_phy_firmware")) {
        // 路径比 UUID 长：单独一份有界拷贝（不套 UUID 的 36 字符上限）。
        if (e->val_len > BOOT_CFG_PATH_STR_MAX) return false;
        for (uint32_t i = 0; i < e->val_len; ++i) {
            out->leave_with_log_r8169_phy_fw[i] = e->val[i];
        }
        out->leave_with_log_r8169_phy_fw[e->val_len] = '\0';
        return true;
    }

    // ── init 世界：init_printk 的文本后端（与 kernel 侧 log.* 独立）──
    if (text_cfg_key_is(e, "init.uart")) {
        if (!text_cfg_bool01(e, &b)) return false;
        out->init_log_uart = b;
        return true;
    }
    if (text_cfg_key_is(e, "init.log.gop")) {
        if (!text_cfg_bool01(e, &b)) return false;
        out->init_log_gop = b;
        return true;
    }

    // ── panic 世界：转储行为总闸 ──
    // 目前只有 0（不转储）/ 1（全量转储）两档；>1 是预留档位，尚未定义语义，
    // 按非法值丢弃（保持默认 0 = 不转储），不猜用户意图。
    if (text_cfg_key_is(e, "panic.dump")) {
        if (!text_cfg_u64(e, &u) || u > 1) return false;
        out->panic_dump_mode = (uint8_t)u;
        return true;
    }

    // ── panic 世界：全量转储目标卷（panic 自己从同一份文本解析）──
    if (text_cfg_key_is(e, "panic.dump.target_volume_uuid")) {
        if (e->val_len > BOOT_CFG_UUID_STR_MAX) return false;
        copy_text(out->panic_dump_target_uuid, e);
        return true;
    }

    return false;   // schema 有、apply 没有 = schema/落地漂移（计 invalid）
}

}  // namespace

const char* boot_cfg_status_name(uint8_t status)
{
    return blob_praser::status_name(static_cast<int>(status));
}

uint32_t boot_cfg_apply_blob(const uint8_t* blob, uint32_t size,
                             uint8_t owner_mask,
                             boot_cfg_t* out, boot_cfg_stat* stat)
{
    if (out == nullptr || stat == nullptr) return 0;

    // 幂等：先归默认；任何失败都停在这个状态。
    *out  = BOOT_CFG_DEFAULT;
    *stat = boot_cfg_stat{};
    stat->status = 0;   // prase_status::ok

    if (blob == nullptr || size < sizeof(boot_cfg_blob_header)) {
        stat->status = static_cast<uint8_t>(blob_praser::prase_status::err_argument);
        return 0;
    }

    const auto* hdr = reinterpret_cast<const boot_cfg_blob_header*>(blob);
    if (hdr->file_bytes < sizeof(boot_cfg_blob_header) ||
        hdr->file_bytes > size) {
        // 调用方只保证 [blob, blob+size)；头部声明的长度越界即不可信，
        // 不能交给解析器去读（那会踩到区间之外）。
        stat->status = static_cast<uint8_t>(blob_praser::prase_status::err_file_size);
        return 0;
    }

    // 构造期已完成：整文件读一遍（趟雷 #PF）、两个 FNV-1a 64、
    // 偏移表对齐、逐条 `key=value\n` 语法与 key 升序。
    int rc = 0;
    blob_praser cfg(const_cast<boot_cfg_blob_header*>(hdr), &rc);
    stat->status = static_cast<uint8_t>(rc);
    if (!cfg.ok()) return 0;                       // 整份坏 → 默认

    // 按 schema 逐条落地：blob 是按键升序的，遍历顺序即文件顺序。
    const uint32_t n = cfg.count();
    for (uint32_t i = 0; i < n; ++i) {
        const char* key = nullptr;
        const char* val = nullptr;
        uint32_t klen = 0, vlen = 0;
        if (!cfg.entry_at(i, &key, &klen, &val, &vlen)) {
            ++stat->invalid;                       // 构造期已保证不会发生
            continue;
        }

        // 复用 text_cfg 的“切片 → 类型”助手：它们只读指针 + 长度，
        // 不要求 NUL 结尾，因此 blob 的 value 切片可以直接喂。
        const text_cfg_entry ent{ key, val,
                                  static_cast<uint16_t>(klen),
                                  static_cast<uint16_t>(vlen), 0 };

        const boot_cfg_key_spec* spec = boot_cfg_spec_find(ent.key, ent.key_len);
        if (!spec) {                       // schema 里根本没有：多半是笔误
            ++stat->unknown;
            continue;
        }
        if ((spec->owner & owner_mask) == 0) {
            ++stat->foreign;               // 别的映像的键
            continue;
        }
        if (apply_entry(&ent, out)) ++stat->applied;
        else                   ++stat->invalid;
    }

    return stat->applied;
}
