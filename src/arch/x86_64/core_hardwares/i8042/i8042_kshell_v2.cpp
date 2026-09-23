/**
 * @file i8042_kshell_v2.cpp
 * @brief i8042 键盘诊断命令（kshell_v2 版）
 *
 * 重挂自旧 kshell 的 i8042 命令子集（旧 i8042_kshell.cpp 保留给老前端）。
 * 输出改走 exec_log_slice（out.print），与 mem/intr/x86 重挂同法。
 *
 * 命令：
 *   i8042regs   控制器 STATUS/CTR 寄存器（验证初始化结果：XLATE/KBIE/KBDDIS）
 *   kbdstatus   键盘系统计数（present / 事件环 / 字符环 / LED 计数）
 *   kbdmon [n]  最近 n 条按键事件（默认 16）——观察扫描码归一化结果
 *   kbdchars [n] 最近 n 条字符事件（默认 16）——观察字符映射结果
 *   kbdled ...  请求 LED 状态（caps/num/scroll on|off|toggle | <0..7>）
 *
 * 全部 SAFE；kbdled 仅动键盘灯，无系统副作用。
 */
#include "shell/kshell_v2.h"
#include "log/exec_log_slice.h"
#include "shell/kshell_commands.h"
#include "util/OS_utils.h"
#include "arch/x86_64/core_hardwares/i8042.h"
#include <sys/io.h>

// ── 修饰键位（与 i8042.cpp 同步）──
static constexpr uint8_t MOD_SHIFT  = 1 << 0;
static constexpr uint8_t MOD_CTRL   = 1 << 1;
static constexpr uint8_t MOD_ALT    = 1 << 2;
static constexpr uint8_t MOD_CAPS   = 1 << 3;
static constexpr uint8_t MOD_NUM    = 1 << 4;
static constexpr uint8_t MOD_SCROLL = 1 << 5;

static KURD_t make_ok() {
    return {result_code::SUCCESS, 0, module_code::INFRA, 0, 0,
            level_code::INFO, err_domain::CORE_MODULE};
}
static bool tok_eq(const token_t& t, const char* s) {
    size_t n = strlen_in_kernel(s);
    return (t.len == n) && (strcmp_in_kernel(t.str, s, n) == 0);
}
static const char* action_str(uint8_t a) {
    if (a == (uint8_t)ps2_key_action::make)   return "MAKE";
    if (a == (uint8_t)ps2_key_action::break_) return "BREAK";
    if (a == (uint8_t)ps2_key_action::repeat) return "REPEAT";
    return "ERROR";
}

// ── i8042regs ────────────────────────────────────────────────
KURD_t cmd_i8042regs(const line_t* line, exec_log_slice& out) {
    (void)line;
    KURD_t ok = make_ok();

    uint8_t status = inb(0x64);
    out.print(klog::level::INFO, "=== i8042 STATUS (0x64) = 0x%02x ===\n", status);
    out.print(klog::level::INFO,
              "  OBF=%d IBF=%d SYS=%d A2=%d INH=%d TOUT=%d ERR=%d PERR=%d\n",
              (status >> 0) & 1, (status >> 1) & 1, (status >> 2) & 1, (status >> 3) & 1,
              (status >> 4) & 1, (status >> 5) & 1, (status >> 6) & 1, (status >> 7) & 1);

    // 读控制寄存器（命令 0x20）
    for (int i = 0; i < 200000 && (inb(0x64) & 0x02); i++) {}
    outb(0x20, 0x64);
    bool got = false; uint8_t ctr = 0;
    for (int i = 0; i < 200000; i++) {
        if (inb(0x64) & 0x01) { ctr = inb(0x60); got = true; break; }
    }
    if (got) {
        out.print(klog::level::INFO, "=== i8042 CTR = 0x%02x ===\n", ctr);
        out.print(klog::level::INFO,
                  "  KBIE=%d MIE=%d SYS=%d ZERO=%d KBDDIS=%d AUXDIS=%d XLATE=%d RES=%d\n",
                  (ctr >> 0) & 1, (ctr >> 1) & 1, (ctr >> 2) & 1, (ctr >> 3) & 1,
                  (ctr >> 4) & 1, (ctr >> 5) & 1, (ctr >> 6) & 1, (ctr >> 7) & 1);
    } else {
        out.print(klog::level::ERROR, "=== i8042 CTR read FAILED ===\n");
    }
    out.print(klog::level::INFO, "  present=%d\n", (int)i8042_present);
    return ok;
}

// ── kbdstatus ────────────────────────────────────────────────
KURD_t cmd_kbdstatus(const line_t* line, exec_log_slice& out) {
    (void)line;
    KURD_t ok = make_ok();
    out.print(klog::level::INFO, "=== Keyboard System Status ===\n");
    out.print(klog::level::INFO, "  present:         %d\n", (int)i8042_present);
    out.print(klog::level::INFO, "  evt published:   %llu\n",
              (unsigned long long)i8042_event_publish_seq.load(atomic_memory_order::relaxed));
    out.print(klog::level::INFO, "  evt overflow:    %llu\n",
              (unsigned long long)i8042_ring_overflow_count.load(atomic_memory_order::relaxed));
    out.print(klog::level::INFO, "  parser errors:   %llu\n",
              (unsigned long long)i8042_parser_error_count.load(atomic_memory_order::relaxed));
    out.print(klog::level::INFO, "  evt generated:   %llu\n",
              (unsigned long long)i8042_event_generated_count.load(atomic_memory_order::relaxed));
    out.print(klog::level::INFO, "  char published:  %llu\n",
              (unsigned long long)i8042_char_publish_seq.load(atomic_memory_order::relaxed));
    out.print(klog::level::INFO, "  char drops:      %llu\n",
              (unsigned long long)i8042_char_drop_count.load(atomic_memory_order::relaxed));
    out.print(klog::level::INFO, "  LED ok/fail:     %llu / %llu  (current mask=0x%02x)\n",
              (unsigned long long)i8042_led_ok_count.load(atomic_memory_order::relaxed),
              (unsigned long long)i8042_led_fail_count.load(atomic_memory_order::relaxed),
              i8042_led_current);
    return ok;
}

// ── kbdmon [n] ───────────────────────────────────────────────
KURD_t cmd_kbdmon(const line_t* line, exec_log_slice& out) {
    KURD_t ok = make_ok();
    uint64_t n = 16;
    if (line->token_count >= 2) { uint64_t v; if (token_to_uint64(line->tokens[1], &v)) n = v; }
    uint64_t pub = i8042_get_publish_seq();
    uint64_t start = (pub > n) ? pub - n : 0;
    out.print(klog::level::INFO, "=== last %llu events (pub=%llu) ===\n",
              (unsigned long long)n, (unsigned long long)pub);
    for (uint64_t s = start; s < pub; s++) {
        ps_2_keyboard_event ev;
        if (!i8042_read_event_by_seq(s, &ev)) continue;
        out.print(klog::level::INFO, "  #%llu key=0x%02x %-6s flags=0x%04x mod=0x%02x\n",
                  (unsigned long long)s, ev.key_code, action_str(ev.action),
                  ev.flags, ev.modifiers);
    }
    return ok;
}

// ── kbdchars [n] ─────────────────────────────────────────────
KURD_t cmd_kbdchars(const line_t* line, exec_log_slice& out) {
    KURD_t ok = make_ok();
    uint64_t n = 16;
    if (line->token_count >= 2) { uint64_t v; if (token_to_uint64(line->tokens[1], &v)) n = v; }
    uint64_t pub = i8042_char_get_publish_seq();
    uint64_t start = (pub > n) ? pub - n : 0;
    out.print(klog::level::INFO, "=== last %llu chars (pub=%llu) ===\n",
              (unsigned long long)n, (unsigned long long)pub);
    for (uint64_t s = start; s < pub; s++) {
        kbd_char_event ev;
        if (!i8042_char_read_event_by_seq(s, &ev)) continue;
        char c = ev.ch;
        out.print(klog::level::INFO, "  #%llu ch=", (unsigned long long)s);
        if (c >= 0x20 && c < 0x7f) out.print(klog::level::INFO, "'%c'", c);
        else if (c == '\n')        out.print(klog::level::INFO, "\\n");
        else if (c == '\t')        out.print(klog::level::INFO, "\\t");
        else if (c == '\b')        out.print(klog::level::INFO, "\\b");
        else                       out.print(klog::level::INFO, "0x%02x", (unsigned)(uint8_t)c);
        out.print(klog::level::INFO, " src=0x%02x flags=0x%04x\n", ev.source_key, ev.flags);
    }
    return ok;
}

// ── kbdled ───────────────────────────────────────────────────
KURD_t cmd_kbdled(const line_t* line, exec_log_slice& out) {
    KURD_t ok = make_ok();

    // 当前掩码（由最新事件的修饰键推导）
    uint8_t mod = 0;
    uint64_t last = i8042_get_publish_seq();
    if (last > 0) { ps_2_keyboard_event ev; if (i8042_read_event_by_seq(last - 1, &ev)) mod = ev.modifiers; }
    uint8_t mask = 0;
    if (mod & MOD_SCROLL) mask |= 0x01;
    if (mod & MOD_NUM)    mask |= 0x02;
    if (mod & MOD_CAPS)   mask |= 0x04;

    if (line->token_count < 2) {
        out.print(klog::level::INFO, "LED mask=0x%02x caps=%d num=%d scroll=%d\n",
                  mask, (mask >> 2) & 1, (mask >> 1) & 1, mask & 1);
        out.print(klog::level::INFO, "usage: kbdled <caps|num|scroll> <on|off|toggle> | kbdled <0..7>\n");
        return ok;
    }
    if (line->token_count == 2) {
        uint64_t v;
        if (token_to_uint64(line->tokens[1], &v) && v <= 7) {
            i8042_request_led((uint8_t)v);
            const bool led_ok = i8042_set_leds((uint8_t)v);   // 同步直下发（确定性验证）
            out.print(klog::level::INFO, "set_leds(0x%02x) -> %s ; ok=%llu fail=%llu current=0x%02x\n",
                      (unsigned)(uint8_t)v, led_ok ? "OK" : "FAIL",
                      (unsigned long long)i8042_led_ok_count.load(atomic_memory_order::relaxed),
                      (unsigned long long)i8042_led_fail_count.load(atomic_memory_order::relaxed),
                      i8042_led_current);
            return ok;
        }
    }
    if (line->token_count >= 3) {
        uint8_t bit = 0xFF;
        if (tok_eq(line->tokens[1], "caps"))        bit = 0x04;
        else if (tok_eq(line->tokens[1], "num"))    bit = 0x02;
        else if (tok_eq(line->tokens[1], "scroll")) bit = 0x01;
        if (bit == 0xFF) { out.print(klog::level::ERROR, "unknown led key (caps/num/scroll)\n"); return ok; }
        if (tok_eq(line->tokens[2], "on"))          mask |= bit;
        else if (tok_eq(line->tokens[2], "off"))    mask &= ~bit;
        else if (tok_eq(line->tokens[2], "toggle")) mask ^= bit;
        else { out.print(klog::level::ERROR, "expected on/off/toggle\n"); return ok; }
        i8042_request_led(mask);
        const bool led_ok = i8042_set_leds(mask);   // 同步直下发（确定性验证）
        out.print(klog::level::INFO, "set_leds(0x%02x) -> %s ; ok=%llu fail=%llu current=0x%02x\n",
                  mask, led_ok ? "OK" : "FAIL",
                  (unsigned long long)i8042_led_ok_count.load(atomic_memory_order::relaxed),
                  (unsigned long long)i8042_led_fail_count.load(atomic_memory_order::relaxed),
                  i8042_led_current);
        return ok;
    }
    out.print(klog::level::ERROR, "bad args\n");
    return ok;
}

// ════════════════════════════════════════════════════════════════
// kshell_v2 命令表 + 登记函数
// ════════════════════════════════════════════════════════════════
static const kshell_v2_cmd_t g_i8042_v2_command_table[] = {
    {"i8042regs", "i8042 controller STATUS/CTR registers",
        cmd_i8042regs, command_risk_level_t::SAFE, false},
    {"kbdstatus", "Keyboard system counters (present/events/chars/LED)",
        cmd_kbdstatus, command_risk_level_t::SAFE, false},
    {"kbdmon",    "Show last N key events (default 16)",
        cmd_kbdmon,    command_risk_level_t::SAFE, false},
    {"kbdchars",  "Show last N char events (default 16)",
        cmd_kbdchars,  command_risk_level_t::SAFE, false},
    {"kbdled",    "Request LED state: <caps|num|scroll> <on|off|toggle> | <0..7>",
        cmd_kbdled,    command_risk_level_t::SAFE, false},
};

static constexpr size_t I8042_V2_CMD_COUNT =
    sizeof(g_i8042_v2_command_table) / sizeof(g_i8042_v2_command_table[0]);

void register_i8042_kshell_v2_commands() {
    kshell_v2::command_register_table(g_i8042_v2_command_table, I8042_V2_CMD_COUNT);
}
