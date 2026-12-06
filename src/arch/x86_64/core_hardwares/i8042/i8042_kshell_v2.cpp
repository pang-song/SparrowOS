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
#include "arch/x86_64/port_io.h"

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
// kbdcons —— char 订阅队列的测试消费者（句柄系统退役第 2 跳，CI 专用）
// ════════════════════════════════════════════════════════════════
// 为什么需要它（设计方 2026-11-06 拍板「加」）：
//   CI 是 magic-port/kshell 驱动，宿主 sendkey 进不了 guest（九月实测
//   Docs/i8042_kshell_ci_tests.md §4 T2 BLOCKED）；而 char 队列的等待侧
//   本来就没有任何生产调用者（i8042_blockable_keyboard_listening 零调用），
//   只迁代码不造消费者 = 等待侧永远踩不到。
// 配套注入手段（不碰宿主 sendkey）：kshell 两条 outb 即可造出**真 IRQ1**：
//   outb 0x64 0xd2   # QEMU i8042 命令 WRITE_OBUF：挂起 write_cmd
//   outb 0x60 <code> # 字节被 kbd_queue() → ps2_queue() → ps2_raise_irq()
//                     # → IRQ1 → i8042_cpp_enter → publish_event（真中断上下文）
// （QEMU 源码 hw/input/pckbd.c：0xD2 用后 write_cmd 自动清零，不污染驱动自己的
//   0x60 写；LED ok 计数已证 IRQ1 在 CI 里活着——ACK 全靠中断捕获。）
// 打穿的链：IRQ 唤醒 analyzed（订阅线程）→ 翻译发布 → 唤醒 char 队列 →
//           本消费者被 block_if_equal 唤醒、drain 字符。
//
// ⚠ 只有 start / status，**没有 stop**：消费者被唤醒后由监听函数内部的
//   while(true) 自持，stop 标志与「判谓词→入队」之间存在丢唤醒窗口（无超时
//   兜底 = 卡死风险），不值得为测试命令引入。消费者阻塞驻留零成本，CI VM
//   跑完即弃。
static volatile bool g_kbdcons_alive = false;   // start 成功置真（无 stop ⇒ 恒真）
static u64ka g_kbdcons_rounds;                  // listening 返回次数 = 被唤醒次数
static u64ka g_kbdcons_chars;                   // 累计消费字符数

static void* kbdcons_main(void* not_use)
{
    (void)not_use;
    // 直接用 i8042_char_wait_event + read_event_by_seq 组最小消费者：
    // 不走 i8042_blockable_keyboard_listening —— 那里有 kptrace 栈帧门槛
    // （只允许「栈上能找到 allkthread_true_enter」的上下文阻塞），对测试线程
    // 是否命中依赖调用路径，实测会静默早返回成忙循环（第 2 跳首轮 CI 现象）。
    // 本消费者要测的正是 block_if_equal 指针版本身，越薄越好。
    uint64_t seen = i8042_char_get_publish_seq();
    while (true) {                               // 永久消费者（见上：无 stop）
        const uint64_t pub = i8042_char_get_publish_seq();
        if (pub == seen) {
            i8042_char_wait_event(seen);          // 阻塞在 char 队列（指针版 wait_other）
            continue;
        }
        g_kbdcons_rounds.add_ka(1, atomic_memory_order::relaxed);
        while (seen < pub) {
            kbd_char_event ev{};
            if (i8042_char_read_event_by_seq(seen, &ev)) {
                g_kbdcons_chars.add_ka(1, atomic_memory_order::relaxed);
            }
            seen++;
        }
    }
    return nullptr;
}

KURD_t cmd_kbdcons(const line_t* line, exec_log_slice& out) {
    KURD_t ok = make_ok();

    const bool want_start = (line->token_count >= 2) && tok_eq(line->tokens[1], "start");
    const bool want_wait  = (line->token_count >= 2) && tok_eq(line->tokens[1], "wait");
    const bool want_status = (line->token_count < 2) || tok_eq(line->tokens[1], "status");

    if (want_start) {
        if (!i8042_present || i8042_char_buffer_subscriber_queue == nullptr) {
            // 队列不存在就 start → listening 会因 wait 空转而烧 CPU，直接拒
            out.print(klog::level::ERROR,
                      "kbdcons: no char queue (i8042_present=%d queue=%p)\n",
                      (int)i8042_present, i8042_char_buffer_subscriber_queue);
            return ok;
        }
        if (g_kbdcons_alive) {
            out.print(klog::level::INFO, "kbdcons: already running, q_depth=%llu\n",
                      (unsigned long long)i8042_char_buffer_subscriber_queue->inner.size());
            return ok;
        }
        kthread_creating_package pkg = {};
        pkg.func_raw = (uint64_t)kbdcons_main;
        pkg.args[0]  = (uint64_t)nullptr;
        pkg.launch_pid = 0;
        pkg.name = "kbdcons";
        KURD_t kurd{};
        const uint64_t tid = creat_kthread(&pkg, &kurd);
        if (error_kurd(kurd) || tid == INVALID_TID) {
            out.print(klog::level::ERROR, "kbdcons: creat_kthread failed\n");
            return ok;
        }
        g_kbdcons_alive = true;
        // 在 guest 内等消费者真正驻留（进 char 队列）再返回：
        // CI 是 magic-port 驱动，宿主侧 sleep 时 target 仍是 stopped，
        // 只有 guest 自己让出 CPU（kthread_sleep）别的线程才会跑。
        // 实测不等的后果：kbdinject 先于消费者入队，seq 首对齐把已发布字符跳过。
        uint64_t depth = 0;
        for (int i = 0; i < 500; ++i) {           // 上限 5s
            depth = i8042_char_buffer_subscriber_queue->inner.size();
            if (depth > 0) break;
            kthread_sleep(10000);                 // 10ms，让调度器放消费者上 CPU
        }
        out.print(klog::level::INFO, "kbdcons: started tid=0x%llx %s q_depth=%llu\n",
                  (unsigned long long)tid,
                  depth > 0 ? "(resident)" : "(WARN: not resident, 5s timeout)",
                  (unsigned long long)depth);
        return ok;
    }

    if (want_wait) {
        uint64_t budget_ms = 3000;
        if (line->token_count >= 3) {
            uint64_t v = 0;
            if (token_to_uint64(line->tokens[2], &v) && v > 0 && v <= 60000) budget_ms = v;
        }
        const uint64_t base_rounds = g_kbdcons_rounds.load(atomic_memory_order::relaxed);
        const uint64_t base_chars  = g_kbdcons_chars.load(atomic_memory_order::relaxed);
        uint64_t rounds = base_rounds, chars = base_chars;
        const uint64_t iters = budget_ms / 10;
        for (uint64_t i = 0; i < iters; ++i) {
            rounds = g_kbdcons_rounds.load(atomic_memory_order::relaxed);
            chars  = g_kbdcons_chars.load(atomic_memory_order::relaxed);
            if (rounds != base_rounds) break;
            kthread_sleep(10000);                 // guest 内让出 CPU，链路才能推进
        }
        out.print(klog::level::INFO,
                  "kbdcons wait: %s rounds %llu->%llu chars %llu->%llu (budget %llums)\n",
                  rounds != base_rounds ? "WOKEN" : "TIMEOUT(no wake)",
                  (unsigned long long)base_rounds, (unsigned long long)rounds,
                  (unsigned long long)base_chars, (unsigned long long)chars,
                  (unsigned long long)budget_ms);
        return ok;
    }

    if (want_status) {
        const uint64_t depth = i8042_char_buffer_subscriber_queue
            ? (uint64_t)i8042_char_buffer_subscriber_queue->inner.size() : 0;
        out.print(klog::level::INFO, "=== kbdcons ===\n");
        out.print(klog::level::INFO, "  alive:   %d\n", (int)g_kbdcons_alive);
        out.print(klog::level::INFO, "  rounds:  %llu   (listening 返回/被唤醒次数)\n",
                  (unsigned long long)g_kbdcons_rounds.load(atomic_memory_order::relaxed));
        out.print(klog::level::INFO, "  chars:   %llu   (累计消费字符)\n",
                  (unsigned long long)g_kbdcons_chars.load(atomic_memory_order::relaxed));
        out.print(klog::level::INFO, "  q_depth: %llu   (char 队列驻留等待者)\n",
                  (unsigned long long)depth);
        out.print(klog::level::INFO, "  char_pub_seq: %llu\n",
                  (unsigned long long)i8042_char_get_publish_seq());
        return ok;
    }

    out.print(klog::level::ERROR, "Usage: kbdcons [start|status]\n");
    return ok;
}

// ── kbdinject —— guest 内合成扫描码（真 IRQ1），第 2 跳 CI 注入器 ──
// 为什么做成一条命令而不是两条 outb：0xD2 的「挂起 write_cmd → 写数据口」必须
// 紧邻完成。分两条 kshell 命令会跨 magic-port STOP 窗口，实测偶发挂起被抹掉
// （2026-11-06 第 2 跳首跑成功、次跑 evt_pub 恒 0 即此故）。合成一条命令后
// 两写在同一 guest 指令流内，无窗口。
// QEMU 侧（hw/input/pckbd.c）：写 0x64=0xD2 记 write_cmd；写 0x60=<byte> 走
// KBD_CCMD_WRITE_OBUF → kbd_queue → ps2_queue → ps2_raise_irq → 真 IRQ1；
// write_cmd 用后自动清零，不污染驱动自己的 0x60 写。
// 注：本命令只造「输出缓冲有字节」的硬件事象，不校验 SYS/IBF 等状态位；
//     status 回读仅作在环证据（handler 可能已抢先取走 → OBF 已清）。
KURD_t cmd_kbdinject(const line_t* line, exec_log_slice& out) {
    KURD_t ok = make_ok();
    uint64_t sc = 0;
    if (line->token_count < 2 || !token_to_uint64(line->tokens[1], &sc) || sc > 0xFF) {
        out.print(klog::level::ERROR, "Usage: kbdinject <scancode 0x00..0xFF>\n");
        return ok;
    }
    outb(0xD2, 0x64);                 // QEMU: WRITE_OBUF —— 挂起 write_cmd
    outb((uint8_t)sc, 0x60);          // 字节入输出缓冲 → 抬 IRQ1
    const uint8_t st = inb(0x64);
    out.print(klog::level::INFO,
              "kbdinject 0x%02x: status=0x%02x OBF=%d (IRQ 投递后 handler 可能已取走)\n",
              (unsigned)(uint8_t)sc, st, (st & 0x01) ? 1 : 0);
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
    {"kbdcons",   "Char-queue test consumer [start|status]",
        cmd_kbdcons,   command_risk_level_t::SAFE, false},
    {"kbdinject", "Inject scan code in-guest (real IRQ1): <0x00..0xFF>",
        cmd_kbdinject, command_risk_level_t::SAFE, false},
};

static constexpr size_t I8042_V2_CMD_COUNT =
    sizeof(g_i8042_v2_command_table) / sizeof(g_i8042_v2_command_table[0]);

void register_i8042_kshell_v2_commands() {
    kshell_v2::command_register_table(g_i8042_v2_command_table, I8042_V2_CMD_COUNT);
}
