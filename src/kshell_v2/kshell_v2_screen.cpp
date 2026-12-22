// ════════════════════════════════════════════════════════════════
// kshell_v2_screen.cpp — kshell_v2 的 SCREEN（键鼠 + 屏幕）前端
//
// 规格权威：Docs/kshell_v2/SCREEN_FRONTEND_SPEC.md（先改文档再改代码）。
// 分层：站在 ShellScreen 之上，不越层碰 RawFB。
// 打印：kout 特意绕过（等着被架空）——画面输出只上 ShellScreen。
//       §2.2 另有 0xE9（isa-debugcon）字节级镜像：上屏同一串字符逐字节 outb 一份，
//       不经 kout、不是第二个画者；供 human 巡检脚本实时抓取。
//
// 结构（对应规格章节）：
//   §3 输入层：直取 i8042 原始事件环（read_seq 存 ctx），翻译表本前端自造；
//      make/repeat 当按键、break 忽略、modifiers 每事件自带不维护状态；
//      溢出/断层 → 头部报错 + 跳 publish，不死不阻塞（A-1）。
//   §4 定时  ：轮询 + kthread_sleep_hres 小步长，500ms 翻转光标（方案 a，不加调度 API）。
//   §5 布局  ：head=5 行只放错误；body=会话逐字稿；提示符是普通体段行。
//   §6 行编辑：buf 核心给、编辑态进 ctx；定点重绘（scroll=false + clear_to_eol）。
//   §7 confirm：重打命令名 ×3、精确匹配、Backspace、必回显、无光标块无闪烁。
//   §8 emit  ：整片倾倒，<seq> <ts_us> <LVL> 前缀 + 级别配色，直接滚。
// ════════════════════════════════════════════════════════════════
#include "shell/kshell_v2_screen.h"
#include "shell/kshell_cwd.h"                              // 会话 cwd（路径 Tab 补全）
#include "arch/x86_64/port_io.h"                           // outb（§2.2 0xE9 镜像）

#include "abi/usercall_abi.h"                              // DT_* / S_IF* / dirent64
#include "vfs/file.h"                                     // vfs_file_put
#include "vfs/kshell_view.h"                               // vfs_kshell_view_borrow
#include "vfs/namei.h"                                     // vfs_path_walk
#include "vfs/open.h"                                      // vfs_open / vfs_stat
#include "vfs/path.h"                                      // VFS_PATH_MAX / path_t / path_put
#include "vfs/readdir.h"                                   // vfs_getdents
#include "vfs/view.h"                                      // vfs_view_t
#include "vfs/superblock.h"                                // superblock_t（s_vfs_lock）
#include "Scheduler/sleep_sync.h"                          // krwlock_shared_guard

#include "shell/shell_screen.h"                            // ShellScreen（四层之三）
#include "log/exec_log_slice.h"                            // exec_log_slice / exec_log_record
#include "log/printk.h"                                    // pr_err（screen 构造失败兜底）
#include "arch/x86_64/core_hardwares/primitive_gop.h"      // RawFB_t / UEFI_inherited_gop_fb
#include "arch/x86_64/core_hardwares/i8042.h"              // 原始事件环（i8042.h 自带 OS_utils）
#include "arch/x86_64/Interrupt_system/x86_vecs_deliver_mgr.h" // broadcast_halt()
#include "Scheduler/kthread_abi.h"                         // kthread_sleep_hres（µs）
#include "unifont_embed.h"                                 // unifont_plane0/width（唯一嵌入点在 unifont_embed.cpp）

// ── SCREEN 前端常量（全部来自规格；改这里前先改文档）──
namespace screen_fe_cfg
{
constexpr char     PROMPT[]       = "kshell> ";   // §5 提示符（硬编码，黑底白字）
constexpr uint32_t FG             = 0xFFFFFFFF;   // 白
constexpr uint32_t BG             = 0xFF000000;   // 黑
constexpr uint32_t ERR_FG         = 0xFFFF7070;   // 头部错误行（红）
constexpr int      HEAD_ROWS      = 5;            // §5 head_line_idx
// §5 头部 5 行布局（HUD）：0 错误 / 1 greeting / 2 计数 / 3 状态 / 4 分隔线+build戳
constexpr int      HEAD_ERR_ROW   = 0;
constexpr int      HEAD_GREET_ROW = 1;
constexpr int      HEAD_STATS_ROW = 2;
constexpr int      HEAD_STATE_ROW = 3;
constexpr int      HEAD_SEP_ROW   = 4;
constexpr uint32_t C_STATS        = 0xFFD0D0D0;    // 计数行：浅灰（同 INFO）
constexpr uint32_t C_STATE        = 0xFF60D0D0;    // 状态行：青（同 NOTICE）
constexpr uint32_t C_SEP          = 0xFF606060;    // 分隔线：暗灰
constexpr uint32_t POLL_US        = 10000;        // §4 轮询步长 10ms
constexpr uint32_t BLINK_TICKS    = 50;           // §6.4 on/off 各 500ms（50×10ms）
constexpr int      HIST_MAX       = 128;          // §6.5 历史上限
constexpr int      CONFIRM_TRIES  = 3;            // §7 重试 3 次
}  // namespace screen_fe_cfg

namespace {

// ════════════════════════════════════════════════════════════════
// §2.2 0xE9 镜像（isa-debugcon）：逐字节 outb，'\n' → "\r\n"
//   硬编码端口、不开旋钮（真机上 0xE9 是保留口，写了无副作用）。
//   这是上屏同一串字符的旁路副本：不经 kout、不经 ShellScreen、不改屏幕行为。
// ════════════════════════════════════════════════════════════════
constexpr uint16_t DBGCON_PORT = 0xE9;

void dbgcon_puts(const char* s, size_t n)
{
    if (s == nullptr || n == 0) return;
    for (size_t i = 0; i < n; ++i)
    {
        const char ch = s[i];
        if (ch == '\r' && i + 1 < n && s[i + 1] == '\n') continue;   // 已是 CRLF，不重复补 \r
        if (ch == '\n') outb((uint8_t)'\r', DBGCON_PORT);
        outb((uint8_t)ch, DBGCON_PORT);
    }
}

void dbgcon_puts_z(const char* s)
{
    if (s == nullptr) return;
    dbgcon_puts(s, (size_t)strlen_in_kernel(s));
}

// get_line 提交行：`kshell> ` + 整行 + 换行（§2.2：逐键回显不镜像）
void dbgcon_echo_line(const char* text, size_t n)
{
    dbgcon_puts(screen_fe_cfg::PROMPT, sizeof(screen_fe_cfg::PROMPT) - 1);
    dbgcon_puts(text, n);
    dbgcon_puts("\n", 1);
}

// ════════════════════════════════════════════════════════════════
// 单 io_ctx（§0）：in_ctx == out_ctx 指向同一份 —— confirm 只收 in_ctx 却要
// 边读键边画挑战，且 get_line/confirm/emit 必须共享同一 read_seq 与主游标
// （老 kshell 各持 static 互抢事件的坑，不重踩）。静态生命周期。
// ════════════════════════════════════════════════════════════════
struct screen_ctx
{
    shell_screen_t* screen;
    uint64_t        read_seq;    // 事件环订阅游标（单条推进）
    Vec2i           body;        // 主游标：emit / 提示符起点（print 返回值链式衔接）

    // get_line 行编辑态（§6.1：编辑态进 ctx，buf 归核心）
    Vec2i edit_start;            // 提示符之后的编辑行起点
    int   edit_cap;              // 本行可用列（折行后余量；再留 1 列给行尾光标块）
    int   len;
    int   cur;
    int   blink_ticks;
    bool  cursor_on;

    // 历史记录条目（§6.5：动态数组、128 上限、连续去重、会话内持久）
    char**    hist;
    uint32_t  hist_count;
    int       hist_pos;          // [0,count) = 浏览条目；== count = 活行
    char      live_stash[kshell_v2_cfg::LINE_MAX];   // 进入浏览前的活行存根
    int       live_len;

    // Tab 候选列表（§6.2.1）：同一编辑位置连按第二次 Tab 才打印
    bool      tab_armed;
    int       tab_len;
    int       tab_cur;

    // 未知命令反馈（§6.2.2）：get_line 提交时登记，emit_one_run 倾倒后补打红字
    bool      pending_unknown;
    char      unknown_cmd[64];
};

screen_ctx   g_ctx            = {};
shell_screen_t* g_screen      = nullptr;
kshell_v2_frontend g_frontend = {};
int          g_factory_state  = 0;   // 0=未造 1=就绪 2=失败（缓存，不再重试）

// ── 字节工具（wheels.asm 已提供 GPR-only memcpy/memmove；行内编辑是重叠搬移）──
int u64_to_dec(char* p, uint64_t v)                // 无 printf 依赖的十进制
{
    char t[20];
    int  n = 0;
    do { t[n++] = (char)('0' + (int)(v % 10)); v /= 10; } while (v);
    for (int i = 0; i < n; ++i) p[i] = t[n - 1 - i];
    return n;
}

// ── §5 头部错误行：行 0 只放错误反馈，不放滚动正文 ──
void head_error(const char* msg)
{
    if (!g_screen) return;
    const Vec2i p{0, screen_fe_cfg::HEAD_ERR_ROW};
    g_screen->clear_to_eol(p, screen_fe_cfg::BG);
    g_screen->print(p, msg, (size_t)strlen_in_kernel(msg),
                    screen_fe_cfg::ERR_FG, screen_fe_cfg::BG, false);
}

// 上一输出行未换行（如核心中立提示无 \n）→ 先补行，提示符/挑战恒起新行
void fresh_line(screen_ctx* c)
{
    if (c->body.x != 0)
        c->body = c->screen->print(c->body, "\n", 1,
                                   screen_fe_cfg::FG, screen_fe_cfg::BG, true);
}

// ── §5 头部 HUD ──
// 前端状态机（三态对齐用户语义：待输入命令 / 认证 / 打印日志 + 初始 BOOT）；
// 刷新落点 = main_loop 串行三步的回调入口，无并发无定时器。
enum class fe_state : uint8_t { boot, input, confirm, log };
const char* state_tag(fe_state s)
{
    switch (s)
    {
        case fe_state::boot:    return "BOOT";
        case fe_state::input:   return "INPUT";
        case fe_state::confirm: return "CONFIRM";
        case fe_state::log:     return "LOG";
    }
    return "?";
}
int put_str(char* d, const char* s)
{
    int n = 0;
    while (s[n]) { d[n] = s[n]; ++n; }
    return n;
}

// 行 1 greeting + 行 4 分隔线/build戳：工厂 init 一次（静态）
void draw_head_static(screen_ctx* c)
{
    shell_screen_t& S = *c->screen;

    // 行 1：中文/全角渲染自检（只用 BMP；4 字节 emoji 不支持）
    const char* greet = "屏幕前端就绪 · SparrowOS kshell_v2 SCREEN · 中文/全角自检 OK";
    const Vec2i r1{0, screen_fe_cfg::HEAD_GREET_ROW};
    S.clear_to_eol(r1, screen_fe_cfg::BG);
    S.print(r1, greet, (size_t)strlen_in_kernel(greet),
            screen_fe_cfg::FG, screen_fe_cfg::BG, false);

    // 行 4：build 戳（多轮迭代一眼辨镜像）+ 暗灰分隔线填满剩余列
    char b[64];
    int  n = put_str(b, " build ");
    n += put_str(b + n, __DATE__);
    b[n++] = ' ';
    n += put_str(b + n, __TIME__);
    const Vec2i r4{0, screen_fe_cfg::HEAD_SEP_ROW};
    S.clear_to_eol(r4, screen_fe_cfg::BG);
    Vec2i p = S.print(r4, b, (size_t)n,
                      screen_fe_cfg::C_SEP, screen_fe_cfg::BG, false);
    const int cols = (int)S.get_cell_width() - p.x - 1;
    if (cols > 0)
        S.fill_cells({p.x + 1, screen_fe_cfg::HEAD_SEP_ROW}, cols,
                     (uint32_t)'-', screen_fe_cfg::C_SEP, screen_fe_cfg::BG);
}

// 行 2 计数 + 行 3 状态：每个回调入口刷（不碰行 0 错误）
void draw_head_live(screen_ctx* c, fe_state st)
{
    shell_screen_t& S = *c->screen;
    char b[200];

    // 行 2：kshell_v2 计数快照
    const kshell_v2_stats s = kshell_v2::stats();
    int n = 0;
    n += put_str(b + n, "ln=");      n += u64_to_dec(b + n, s.lines_in);
    n += put_str(b + n, " cmd=");     n += u64_to_dec(b + n, s.commands_run);
    n += put_str(b + n, " fail=");    n += u64_to_dec(b + n, s.commands_failed);
    n += put_str(b + n, " unk=");     n += u64_to_dec(b + n, s.unknown_commands);
    n += put_str(b + n, " parse=");   n += u64_to_dec(b + n, s.parse_errors);
    n += put_str(b + n, " deny=");    n += u64_to_dec(b + n, s.denied);
    n += put_str(b + n, " runs=");    n += u64_to_dec(b + n, s.runs_emitted);
    n += put_str(b + n, " rec=");     n += u64_to_dec(b + n, s.records_persisted);
    const Vec2i r2{0, screen_fe_cfg::HEAD_STATS_ROW};
    S.clear_to_eol(r2, screen_fe_cfg::BG);
    S.print(r2, b, (size_t)n, screen_fe_cfg::C_STATS, screen_fe_cfg::BG, false);

    // 行 3：前端状态 + 键盘环观测（A-1 溢出的可观测面）
    int m = 0;
    m += put_str(b + m, "[state ");
    m += put_str(b + m, state_tag(st));
    m += put_str(b + m, "] kbd pub=");
    m += u64_to_dec(b + m, i8042_get_publish_seq());
    m += put_str(b + m, " ovf=");
    m += u64_to_dec(b + m, i8042_ring_overflow_count.load(atomic_memory_order::relaxed));
    m += put_str(b + m, " perr=");
    m += u64_to_dec(b + m, i8042_parser_error_count.load(atomic_memory_order::relaxed));
    const Vec2i r3{0, screen_fe_cfg::HEAD_STATE_ROW};
    S.clear_to_eol(r3, screen_fe_cfg::BG);
    S.print(r3, b, (size_t)m, screen_fe_cfg::C_STATE, screen_fe_cfg::BG, false);
}

// ════════════════════════════════════════════════════════════════
// §3.1 翻译表（原 i8042_text_input_subscriber 的活，前端自造）
//   set1 扫描码；输出为内部动作（kact）+ 可选 ASCII 字符。
// ════════════════════════════════════════════════════════════════
enum class kact : uint8_t
{
    none, ch, enter, backspace, del, left, right, home, endkey, up, down, esc, ins, tab
};
struct key_t
{
    kact  a;
    char  c;
};

// 字母表（Caps/Shift 互斥异或；QWERTY set1 键位）
bool map_letter(uint8_t kc, bool upper, char& out)
{
    char base = 0;
    switch (kc)
    {
        case 0x10: base = 'q'; break; case 0x11: base = 'w'; break;
        case 0x12: base = 'e'; break; case 0x13: base = 'r'; break;
        case 0x14: base = 't'; break; case 0x15: base = 'y'; break;
        case 0x16: base = 'u'; break; case 0x17: base = 'i'; break;
        case 0x18: base = 'o'; break; case 0x19: base = 'p'; break;
        case 0x1E: base = 'a'; break; case 0x1F: base = 's'; break;
        case 0x20: base = 'd'; break; case 0x21: base = 'f'; break;
        case 0x22: base = 'g'; break; case 0x23: base = 'h'; break;
        case 0x24: base = 'j'; break; case 0x25: base = 'k'; break;
        case 0x26: base = 'l'; break; case 0x2C: base = 'z'; break;
        case 0x2D: base = 'x'; break; case 0x2E: base = 'c'; break;
        case 0x2F: base = 'v'; break; case 0x30: base = 'b'; break;
        case 0x31: base = 'n'; break; case 0x32: base = 'm'; break;
        default:   return false;
    }
    out = upper ? (char)(base - ('a' - 'A')) : base;
    return true;
}

// 符号表（数字行 + 标点 + 空格；Shift 上档）
bool map_symbol(uint8_t kc, bool shift, char& out)
{
    switch (kc)
    {
        case 0x02: out = shift ? '!' : '1'; return true;
        case 0x03: out = shift ? '@' : '2'; return true;
        case 0x04: out = shift ? '#' : '3'; return true;
        case 0x05: out = shift ? '$' : '4'; return true;
        case 0x06: out = shift ? '%' : '5'; return true;
        case 0x07: out = shift ? '^' : '6'; return true;
        case 0x08: out = shift ? '&' : '7'; return true;
        case 0x09: out = shift ? '*' : '8'; return true;
        case 0x0A: out = shift ? '(' : '9'; return true;
        case 0x0B: out = shift ? ')' : '0'; return true;
        case 0x0C: out = shift ? '_' : '-'; return true;
        case 0x0D: out = shift ? '+' : '='; return true;
        case 0x1A: out = shift ? '{' : '['; return true;
        case 0x1B: out = shift ? '}' : ']'; return true;
        case 0x27: out = shift ? ':' : ';'; return true;
        case 0x28: out = shift ? '"' : '\''; return true;
        case 0x29: out = shift ? '~' : '`'; return true;
        case 0x2B: out = shift ? '|' : '\\'; return true;
        case 0x33: out = shift ? '<' : ','; return true;
        case 0x34: out = shift ? '>' : '.'; return true;
        case 0x35: out = shift ? '?' : '/'; return true;
        case 0x39: out = ' '; return true;
        default:   return false;
    }
}

key_t translate(const ps_2_keyboard_event& ev)
{
    key_t r{kact::none, 0};
    const bool     ext  = (ev.flags & ps2_event_flag_extended_e0) != 0;
    const uint8_t  kc   = ev.key_code;
    const uint8_t  mod  = ev.modifiers;
    const bool     shift = (mod & (1u << 0)) != 0;   // §3.2 modifiers 每事件自带
    const bool     caps  = (mod & (1u << 3)) != 0;
    const bool     num   = (mod & (1u << 4)) != 0;

    if (ext)
    {   // E0 扩展：方向/Home/End/Del/Ins/小键盘回车/小键盘除号；PgUp/PgDn 不受理
        switch (kc)
        {
            case 0x1C: r.a = kact::enter;  return r;   // 小键盘回车
            case 0x35: r.a = kact::ch; r.c = '/'; return r;   // 小键盘 /
            case 0x4A: r.a = kact::ch; r.c = '/'; return r;   // （容错：个别控制器变体）
            case 0x4B: r.a = kact::left;   return r;
            case 0x4D: r.a = kact::right;  return r;
            case 0x47: r.a = kact::home;   return r;
            case 0x4F: r.a = kact::endkey; return r;
            case 0x48: r.a = kact::up;     return r;
            case 0x50: r.a = kact::down;   return r;
            case 0x53: r.a = kact::del;    return r;
            case 0x52: r.a = kact::ins;    return r;
            default:   return r;
        }
    }

    // 非扩展 · 控制键
    switch (kc)
    {
        case 0x01: r.a = kact::esc;       return r;   // §6.2 Esc 丢弃整行
        case 0x0E: r.a = kact::backspace; return r;
        case 0x0F: r.a = kact::tab;       return r;   // §6.2 Tab 命令名补全
        case 0x1C: r.a = kact::enter;     return r;
        default:   break;
    }

    // 非扩展 · 字母 / 符号
    char c = 0;
    if (map_letter(kc, shift ^ caps, c)) { r.a = kact::ch; r.c = c; return r; }
    if (map_symbol(kc, shift, c))        { r.a = kact::ch; r.c = c; return r; }

    // 非扩展 · 小键盘运算符（NumLock 无关，物理键恒定）
    switch (kc)
    {
        case 0x4A: r.a = kact::ch; r.c = '-'; return r;
        case 0x4E: r.a = kact::ch; r.c = '+'; return r;
        case 0x37: r.a = kact::ch; r.c = '*'; return r;
        default:   break;
    }

    // 非扩展 · 小键盘数字区（§3.3 A-2：两态都要）
    if (kc >= 0x47 && kc <= 0x53)
    {
        if (num)
        {   // Num-on → 数字 / 小数点
            switch (kc)
            {
                case 0x52: c = '0'; break; case 0x4F: c = '1'; break;
                case 0x50: c = '2'; break; case 0x51: c = '3'; break;
                case 0x4B: c = '4'; break; case 0x4C: c = '5'; break;
                case 0x4D: c = '6'; break; case 0x47: c = '7'; break;
                case 0x48: c = '8'; break; case 0x49: c = '9'; break;
                case 0x53: c = '.'; break;
                default:   c = 0;   break;
            }
            if (c) { r.a = kact::ch; r.c = c; }
            return r;
        }
        // Num-off → 方向 / Home / End（E0 扩展语义）；PgUp(0x49)/中心(0x4C)/PgDn(0x51) 忽略
        switch (kc)
        {
            case 0x47: r.a = kact::home;   break;
            case 0x48: r.a = kact::up;     break;
            case 0x4B: r.a = kact::left;   break;
            case 0x4D: r.a = kact::right;  break;
            case 0x4F: r.a = kact::endkey; break;
            case 0x50: r.a = kact::down;   break;
            case 0x52: r.a = kact::ins;    break;
            case 0x53: r.a = kact::del;    break;
            default:   break;
        }
    }
    return r;
}

// ════════════════════════════════════════════════════════════════
// §6 行编辑器
// ════════════════════════════════════════════════════════════════
void redraw_edit(screen_ctx* c, const char* buf)
{
    shell_screen_t& S = *c->screen;
    S.clear_to_eol(c->edit_start, screen_fe_cfg::BG);            // 擦尾巴
    if (c->len > 0)
        S.print(c->edit_start, buf, (size_t)c->len,              // 定点重绘（scroll=false）
                screen_fe_cfg::FG, screen_fe_cfg::BG, false);
    if (c->cursor_on)
    {   // §6.4 反色块盖住待插入位；行尾闪空格块
        const Vec2i p{c->edit_start.x + c->cur, c->edit_start.y};
        const char  ch = (c->cur < c->len) ? buf[c->cur] : ' ';
        S.print(p, &ch, 1, screen_fe_cfg::BG, screen_fe_cfg::FG, false);
    }
}

// §6.5 历史：动态数组 + 连续重复去重 + 上限 128（满则丢最老）
void push_history(screen_ctx* c, const char* s, size_t n)
{
    if (!c->hist)
    {
        c->hist = new char*[screen_fe_cfg::HIST_MAX];
        if (!c->hist) return;
        c->hist_count = 0;
    }
    if (c->hist_count > 0)
    {
        const char* last = c->hist[c->hist_count - 1];
        size_t i = 0;
        while (i < n && last[i] && last[i] == s[i]) ++i;
        if (i == n && last[i] == '\0') return;                   // 与最近一条相同 → 不入库
    }
    if (c->hist_count >= (uint32_t)screen_fe_cfg::HIST_MAX)
    {
        delete[] c->hist[0];
        for (uint32_t i = 1; i < (uint32_t)screen_fe_cfg::HIST_MAX; ++i)
            c->hist[i - 1] = c->hist[i];
        --c->hist_count;
    }
    char* e = new char[n + 1];
    if (!e) return;
    __builtin_memcpy(e, s, n);
    e[n] = '\0';
    c->hist[c->hist_count++] = e;
    c->hist_pos = (int)c->hist_count;                            // 入库后恒回活行
}

// §6.5 ↑/↓：边界夹紧（§10.1 已拍板默认）；存根保证活行可回
void history_move(screen_ctx* c, char* buf, size_t cap, int dir)
{
    if (c->hist_count == 0) return;
    if (dir < 0)
    {   // ↑ 上一条：活行先进存根；到最早一条再按 → 夹紧
        if (c->hist_pos >= (int)c->hist_count)
        {
            int n = c->len;
            if (n > (int)kshell_v2_cfg::LINE_MAX - 1) n = (int)kshell_v2_cfg::LINE_MAX - 1;
            __builtin_memcpy(c->live_stash, buf, (size_t)n);
            c->live_stash[n] = '\0';
            c->live_len = n;
            c->hist_pos = (int)c->hist_count - 1;
        }
        else if (c->hist_pos > 0) --c->hist_pos;
    }
    else
    {   // ↓ 下一条：回活行（还原存根）后再按 → 夹紧
        if (c->hist_pos < (int)c->hist_count - 1) ++c->hist_pos;
        else if (c->hist_pos == (int)c->hist_count - 1) c->hist_pos = (int)c->hist_count;
        else return;
    }

    if (c->hist_pos == (int)c->hist_count)
    {
        int n = c->live_len;
        if ((size_t)n >= cap) n = (int)cap - 1;
        __builtin_memcpy(buf, c->live_stash, (size_t)n);
        buf[n] = '\0';
        c->len = c->cur = n;
        return;
    }
    const char* e = c->hist[c->hist_pos];
    int n = 0;
    while (e[n] && (size_t)n < cap - 1) ++n;                     // 条目本就 ≤ edit_cap；防御钳制
    __builtin_memcpy(buf, e, (size_t)n);
    buf[n] = '\0';
    c->len = c->cur = n;                                         // 光标默认行尾
}

// ── §6.2 Tab 命令名补全（仅首词；exit 是主循环特判，不在命令树里，单独补）──
struct complete_probe
{
    const char* prefix;
    int         plen;
    int         count;
    char        first[64];
    int         first_len;
    char        lcp[64];
    int         lcp_len;
};

void complete_consider(const char* name, complete_probe* p)
{
    if (!name) return;
    int n = 0;
    while (name[n]) ++n;
    if (n <= 0 || n >= (int)sizeof(p->first)) return;
    if (n < p->plen) return;
    for (int i = 0; i < p->plen; ++i)
        if (name[i] != p->prefix[i]) return;

    if (p->count == 0)
    {
        for (int i = 0; i <= n; ++i) { p->first[i] = name[i]; p->lcp[i] = name[i]; }
        p->first_len = n;
        p->lcp_len   = n;
    }
    else
    {
        int k = 0;
        while (k < p->lcp_len && k < n && p->lcp[k] == name[k]) ++k;
        p->lcp_len = k;
        p->lcp[k]  = '\0';
    }
    ++p->count;
}

void complete_visit(const kshell_v2_cmd_t* cmd, void* ud)
{
    complete_consider(cmd ? cmd->name : nullptr, static_cast<complete_probe*>(ud));
}

// 候选列表打印：同一前缀的所有匹配按字典序排在一行（可折行）
struct list_ctx
{
    shell_screen_t* S;
    Vec2i           pos;
    const char*     prefix;
    int             plen;
    int             printed;
};

void list_consider(const char* name, list_ctx* l)
{
    if (!name) return;
    int n = 0;
    while (name[n]) ++n;
    if (n < l->plen) return;
    for (int i = 0; i < l->plen; ++i)
        if (name[i] != l->prefix[i]) return;
    if (l->printed > 0)
        l->pos = l->S->print(l->pos, "  ", 2,
                             screen_fe_cfg::FG, screen_fe_cfg::BG, true);
    l->pos = l->S->print(l->pos, name, (size_t)n,
                         screen_fe_cfg::FG, screen_fe_cfg::BG, true);
    ++l->printed;
}

void list_visit(const kshell_v2_cmd_t* cmd, void* ud)
{
    list_consider(cmd ? cmd->name : nullptr, static_cast<list_ctx*>(ud));
}

bool is_exit_token(const char* name)
{
    return name[0] == 'e' && name[1] == 'x' && name[2] == 'i' &&
           name[3] == 't' && name[4] == '\0';
}

// 把全部匹配打印在编辑行下一行，随后在新行重画提示符并继续编辑原 buffer
void print_completion_list(screen_ctx* c, const char* buf,
                           const char* prefix, int plen)
{
    shell_screen_t& S = *c->screen;
    // 原编辑行降为普通逐字稿行（去掉光标反色块，擦掉行尾旧残影）
    S.clear_to_eol(c->edit_start, screen_fe_cfg::BG);
    if (c->len > 0)
        S.print(c->edit_start, buf, (size_t)c->len,
                screen_fe_cfg::FG, screen_fe_cfg::BG, false);

    list_ctx l = {};
    l.S       = &S;
    l.pos     = Vec2i{0, c->edit_start.y + 1};
    l.prefix  = prefix;
    l.plen    = plen;
    l.printed = 0;
    kshell_v2::command_enumerate(list_visit, &l);
    list_consider("exit", &l);

    l.pos = S.print(l.pos, "\n", 1,
                    screen_fe_cfg::FG, screen_fe_cfg::BG, true);
    Vec2i p = S.print(l.pos, screen_fe_cfg::PROMPT,
                      sizeof(screen_fe_cfg::PROMPT) - 1,
                      screen_fe_cfg::FG, screen_fe_cfg::BG, true);
    c->edit_start = p;
    c->body       = p;
    c->edit_cap   = (int)S.get_cell_width() - c->edit_start.x - 1;
    if (c->edit_cap < 1) c->edit_cap = 0;
}

// ── §6.2.1 路径参数 Tab 补全（非首词，按会话 cwd / 路径前缀列 dentry）──
// 候选名字缓冲覆盖后端最大名字（tmpfs 255 / RavenFS 552）+ NUL。
constexpr int PATH_CAND_CAP = 600;

struct path_complete_probe
{
    const char* base_prefix;
    int         base_plen;
    int         count;
    char        first[PATH_CAND_CAP];
    int         first_len;
    char        lcp[PATH_CAND_CAP];
    int         lcp_len;
};

bool path_name_match(const char* name, int nlen, const char* prefix, int plen)
{
    if (nlen <= 0 || nlen >= PATH_CAND_CAP) return false;
    if (nlen == 1 && name[0] == '.') return false;
    if (nlen == 2 && name[0] == '.' && name[1] == '.') return false;
    if (nlen < plen) return false;
    for (int i = 0; i < plen; ++i)
        if (name[i] != prefix[i]) return false;
    if (name[0] == '.' && (plen == 0 || prefix[0] != '.')) return false;
    return true;
}

uint32_t path_mode_from_dtype(uint8_t dt)
{
    switch (dt)
    {
        case DT_DIR: return S_IFDIR;
        case DT_LNK: return S_IFLNK;
        case DT_FIFO: return S_IFIFO;
        case DT_SOCK: return S_IFSOCK;
        case DT_CHR: return S_IFCHR;
        case DT_BLK: return S_IFBLK;
        default: return S_IFREG;
    }
}

uint32_t path_color_for_mode(uint32_t mode)
{
    const uint32_t type = mode & S_IFMT;
    if (type == S_IFDIR) return 0xFF90B0FF;                       // 亮蓝
    if (type == S_IFLNK) return 0xFF90E8E8;                       // 亮青
    if (type == S_IFIFO) return 0xFFFFD040;                       // 黄
    if (type == S_IFSOCK) return 0xFFF090F0;                      // 品红
    if (type == S_IFCHR || type == S_IFBLK) return 0xFFFFFF70;    // 亮黄
    if (type == S_IFREG && (mode & 0111u) != 0) return 0xFF90F090; // 亮绿
    return 0xFFD0D0D0;                                            // 普通文件：浅灰
}

using path_entry_visitor = void (*)(void* ud, const char* name, int nlen, uint8_t dtype);

bool path_scan_entries(file_t* f, void* ud, path_entry_visitor visit)
{
    const int chunk = 4096;
    char* scratch = new char[static_cast<size_t>(chunk) * 2u];
    if (scratch == nullptr) return false;
    char* const dbuf = scratch;
    char* const name = scratch + chunk;
    const uint32_t hdr = static_cast<uint32_t>(
        SPARROW_ABI_OFFSETOF(sparrow_linux_dirent64, d_name));

    bool ok = true;
    for (;;)
    {
        const int n = vfs_getdents(f, dbuf, chunk);
        if (n < 0) { ok = false; break; }
        if (n == 0) break;
        int off = 0;
        while (off + static_cast<int>(hdr) <= n)
        {
            const sparrow_linux_dirent64* de =
                reinterpret_cast<const sparrow_linux_dirent64*>(dbuf + off);
            const uint16_t reclen = de->d_reclen;
            if (reclen == 0 || off + static_cast<int>(reclen) > n) break;
            const uint32_t maxlen = static_cast<uint32_t>(reclen) - hdr;
            int nlen = 0;
            while (static_cast<uint32_t>(nlen) < maxlen && de->d_name[nlen] != '\0')
                ++nlen;
            if (nlen > 0 && nlen < chunk) {
                for (int i = 0; i < nlen; ++i) name[i] = de->d_name[i];
                name[nlen] = '\0';
                visit(ud, name, nlen, de->d_type);
            }
            off += static_cast<int>(reclen);
        }
    }
    delete[] scratch;
    return ok;
}

/* 与 open_target_sb 同口径的 sb 选择（绝对/无 base → view 根；相对 → base）。 */
superblock_t* screen_walk_sb(vfs_view_t* view, const path_t* base,
                             const char* path)
{
    if (path[0] == '/' || base == nullptr) {
        if (!view->root) return nullptr;
        return view->root->mnt_sb;
    }
    if (!base->mnt) return nullptr;
    return base->mnt->mnt_sb;
}

bool path_open_dir(vfs_view_t* view, const path_t* base, const char* dir_path,
                   path_t* dirpath, file_t** out_f)
{
    file_t* f = nullptr;
    const int rc = vfs_open(view, {base, dir_path}, {O_RDONLY | O_DIRECTORY, 0}, &f);
    if (rc != 0) return false;
    int wrc = 0;
    superblock_t* sb = screen_walk_sb(view, base, dir_path);
    if (sb == nullptr) {
        wrc = -ENOENT;
    } else {
        /* walk 单独持 s_vfs_lock(shared)；出 guard 后才进入 readdir/stat 循环
         * （循环内 vfs_getdents/vfs_stat 各自取 shared，不递归嵌套同锁）。 */
        krwlock_shared_guard g(sb->s_vfs_lock);
        wrc = vfs_path_walk(view, {base, dir_path}, 0, dirpath);
    }
    if (wrc != 0) { vfs_file_put(f); return false; }
    *out_f = f;
    return true;
}

void path_probe_visit(void* ud, const char* name, int nlen, uint8_t)
{
    path_complete_probe* p = static_cast<path_complete_probe*>(ud);
    if (!path_name_match(name, nlen, p->base_prefix, p->base_plen)) return;
    if (p->count == 0)
    {
        for (int i = 0; i <= nlen; ++i) { p->first[i] = name[i]; p->lcp[i] = name[i]; }
        p->first_len = nlen;
        p->lcp_len   = nlen;
    }
    else
    {
        int k = 0;
        while (k < p->lcp_len && k < nlen && p->lcp[k] == name[k]) ++k;
        p->lcp_len = k;
        p->lcp[k]  = '\0';
    }
    ++p->count;
}

struct path_list_ctx
{
    shell_screen_t* S;
    Vec2i           pos;
    vfs_view_t*     view;
    path_t*         dirpath;
    const char*     base_prefix;
    int             base_plen;
    int             printed;
};

void path_list_visit(void* ud, const char* name, int nlen, uint8_t dtype)
{
    path_list_ctx* l = static_cast<path_list_ctx*>(ud);
    if (!path_name_match(name, nlen, l->base_prefix, l->base_plen)) return;
    sparrow_stat st{};
    const uint32_t mode =
        (vfs_stat(l->view, {l->dirpath, name}, AT_SYMLINK_NOFOLLOW, &st) == 0)
            ? st.st_mode : path_mode_from_dtype(dtype);
    if (l->printed > 0)
        l->pos = l->S->print(l->pos, "  ", 2,
                             screen_fe_cfg::FG, screen_fe_cfg::BG, true);
    l->pos = l->S->print(l->pos, name, static_cast<size_t>(nlen),
                         path_color_for_mode(mode), screen_fe_cfg::BG, true);
    ++l->printed;
}

void print_path_completion_list(screen_ctx* c, const char* buf,
                                const char* dir_path, const char* base_prefix,
                                int base_plen)
{
    shell_screen_t& S = *c->screen;
    S.clear_to_eol(c->edit_start, screen_fe_cfg::BG);
    if (c->len > 0)
        S.print(c->edit_start, buf, static_cast<size_t>(c->len),
                screen_fe_cfg::FG, screen_fe_cfg::BG, false);

    Vec2i p = Vec2i{0, c->edit_start.y + 1};
    vfs_view_t* view = vfs_kshell_view_borrow();
    const path_t* cwd = kshell_cwd::borrow();
    if (view != nullptr && view->root != nullptr && cwd != nullptr)
    {
        path_t dirpath{nullptr, nullptr};
        file_t* f = nullptr;
        if (path_open_dir(view, cwd, dir_path, &dirpath, &f))
        {
            path_list_ctx l = {};
            l.S           = &S;
            l.pos         = p;
            l.view        = view;
            l.dirpath     = &dirpath;
            l.base_prefix = base_prefix;
            l.base_plen   = base_plen;
            l.printed     = 0;
            path_scan_entries(f, &l, path_list_visit);
            p = l.pos;
            vfs_file_put(f);
            path_put(dirpath);
        }
    }

    p = S.print(p, "\n", 1, screen_fe_cfg::FG, screen_fe_cfg::BG, true);
    p = S.print(p, screen_fe_cfg::PROMPT,
                sizeof(screen_fe_cfg::PROMPT) - 1,
                screen_fe_cfg::FG, screen_fe_cfg::BG, true);
    c->edit_start = p;
    c->body       = p;
    c->edit_cap   = (int)S.get_cell_width() - c->edit_start.x - 1;
    if (c->edit_cap < 1) c->edit_cap = 0;
}

void complete_path(screen_ctx* c, char* buf, size_t cap,
                   int tok_start, int tok_end)
{
    const int plen = c->cur - tok_start;
    int slash = -1;
    for (int i = 0; i < plen; ++i)
        if (buf[tok_start + i] == '/') slash = i;
    const int dir_len  = slash + 1;
    const int base_plen = plen - dir_len;

    vfs_view_t* view = vfs_kshell_view_borrow();
    const path_t* cwd = kshell_cwd::borrow();
    if (view == nullptr || view->root == nullptr || cwd == nullptr)
    {
        c->tab_armed = false;
        return;
    }

    char* dir_path = new char[VFS_PATH_MAX];
    if (dir_path == nullptr) { c->tab_armed = false; return; }
    if (dir_len == 0)
    {
        dir_path[0] = '.';
        dir_path[1] = '\0';
    }
    else
    {
        if (dir_len >= static_cast<int>(VFS_PATH_MAX))
        {
            delete[] dir_path;
            c->tab_armed = false;
            return;
        }
        __builtin_memcpy(dir_path, buf + tok_start, static_cast<size_t>(dir_len));
        dir_path[dir_len] = '\0';
    }

    path_t dirpath{nullptr, nullptr};
    file_t* f = nullptr;
    if (!path_open_dir(view, cwd, dir_path, &dirpath, &f))
    {
        delete[] dir_path;
        c->tab_armed = false;
        return;
    }

    path_complete_probe p = {};
    p.base_prefix = buf + tok_start + dir_len;
    p.base_plen   = base_plen;
    const bool scanned = path_scan_entries(f, &p, path_probe_visit);
    vfs_file_put(f);
    if (!scanned)
    {
        path_put(dirpath);
        delete[] dir_path;
        c->tab_armed = false;
        return;
    }

    const bool list_now = c->tab_armed &&
                          c->tab_len == c->len && c->tab_cur == c->cur;
    if (list_now && p.count > 1)
    {
        print_path_completion_list(c, buf, dir_path, p.base_prefix, p.base_plen);
        path_put(dirpath);
        delete[] dir_path;
        c->tab_armed = false;
        return;
    }
    if (p.count == 0)
    {
        path_put(dirpath);
        delete[] dir_path;
        c->tab_armed = false;
        return;
    }

    char* repl = new char[VFS_PATH_MAX];
    if (repl == nullptr)
    {
        path_put(dirpath);
        delete[] dir_path;
        c->tab_armed = false;
        return;
    }
    int rlen = 0;
    char suffix = '\0';

    if (p.count == 1)
    {
        bool is_dir = false;
        sparrow_stat st{};
        if (vfs_stat(view, {&dirpath, p.first}, AT_SYMLINK_NOFOLLOW, &st) == 0)
        {
            is_dir = SPARROW_S_ISDIR(st.st_mode);
            if (SPARROW_S_ISLNK(st.st_mode) &&
                vfs_stat(view, {&dirpath, p.first}, 0, &st) == 0 &&
                SPARROW_S_ISDIR(st.st_mode))
                is_dir = true;
        }
        if (dir_len + p.first_len >= static_cast<int>(VFS_PATH_MAX))
        {
            delete[] repl; path_put(dirpath); delete[] dir_path;
            c->tab_armed = false;
            return;
        }
        __builtin_memcpy(repl, buf + tok_start, static_cast<size_t>(dir_len));
        __builtin_memcpy(repl + dir_len, p.first, static_cast<size_t>(p.first_len));
        rlen = dir_len + p.first_len;
        if (is_dir) suffix = '/';
        else if (tok_end >= c->len) suffix = ' ';
    }
    else
    {
        if (p.lcp_len <= base_plen)
        {
            delete[] repl; path_put(dirpath); delete[] dir_path;
            c->tab_armed = true;
            c->tab_len   = c->len;
            c->tab_cur   = c->cur;
            return;
        }
        if (dir_len + p.lcp_len >= static_cast<int>(VFS_PATH_MAX))
        {
            delete[] repl; path_put(dirpath); delete[] dir_path;
            c->tab_armed = false;
            return;
        }
        __builtin_memcpy(repl, buf + tok_start, static_cast<size_t>(dir_len));
        __builtin_memcpy(repl + dir_len, p.lcp, static_cast<size_t>(p.lcp_len));
        rlen = dir_len + p.lcp_len;
    }

    const int tail_len    = c->len - tok_end;
    const int new_tok_end = tok_start + rlen;
    const int suffix_len  = (suffix != '\0') ? 1 : 0;
    const int tail_dest   = new_tok_end + suffix_len;
    const int new_len     = tail_dest + tail_len;
    if (new_len > c->edit_cap || static_cast<size_t>(new_len) >= cap)
    {
        head_error("input rejected: line full (no wrap, no h-scroll)");
        delete[] repl; path_put(dirpath); delete[] dir_path;
        c->tab_armed = false;
        return;
    }

    __builtin_memmove(buf + tail_dest, buf + tok_end, static_cast<size_t>(tail_len));
    for (int i = 0; i < rlen; ++i) buf[tok_start + i] = repl[i];
    if (suffix != '\0') buf[new_tok_end] = suffix;
    c->len = new_len;
    buf[c->len] = '\0';
    c->cur = tail_dest;
    if (p.count > 1)
    {
        c->tab_armed = true;
        c->tab_len   = c->len;
        c->tab_cur   = c->cur;
    }
    else
    {
        c->tab_armed = false;
    }

    delete[] repl;
    path_put(dirpath);
    delete[] dir_path;
}

bool locate_cursor_token(const char* buf, int len, int cur,
                         int& tok_start, int& tok_end, int& token_idx)
{
    int i = 0;
    int idx = 0;
    while (i < len)
    {
        while (i < len && (buf[i] == ' ' || buf[i] == '\t')) ++i;
        if (i >= len) break;
        const int s = i;
        while (i < len && buf[i] != ' ' && buf[i] != '\t') ++i;
        const int e = i;
        if (cur >= s && cur <= e)
        {
            tok_start = s;
            tok_end   = e;
            token_idx = idx;
            return true;
        }
        if (cur < s) return false;
        ++idx;
    }
    if (cur == len && (len == 0 || buf[len - 1] == ' ' || buf[len - 1] == '\t'))
    {
        tok_start = tok_end = cur;
        token_idx = idx;
        return true;
    }
    return false;
}

void complete_command(screen_ctx* c, char* buf, size_t cap)
{
    if (c->len <= 0 || c->edit_cap <= 0)
    {
        c->tab_armed = false;
        return;
    }

    // 定位光标所在 token：首词补命令名，其余词补会话 cwd/路径前缀的 dentry
    int tok_start = 0, tok_end = 0, token_idx = 0;
    if (!locate_cursor_token(buf, c->len, c->cur,
                             tok_start, tok_end, token_idx))
    {
        c->tab_armed = false;
        return;
    }
    if (token_idx > 0)
    {
        complete_path(c, buf, cap, tok_start, tok_end);
        return;
    }
    if (tok_start >= c->len) { c->tab_armed = false; return; }
    if (buf[tok_start] == '\t') { c->tab_armed = false; return; }

    const int plen = c->cur - tok_start;
    complete_probe p = {};
    p.prefix = buf + tok_start;
    p.plen   = plen;
    kshell_v2::command_enumerate(complete_visit, &p);
    complete_consider("exit", &p);

    const bool list_now = c->tab_armed &&
                          c->tab_len == c->len && c->tab_cur == c->cur;
    if (list_now && p.count > 1)
    {
        print_completion_list(c, buf, buf + tok_start, plen);
        c->tab_armed = false;
        return;
    }
    if (p.count == 0) { c->tab_armed = false; return; }

    char repl[64];
    int  rlen = 0;
    bool add_space = false;
    if (p.count == 1)
    {
        rlen = p.first_len;
        for (int i = 0; i < rlen; ++i) repl[i] = p.first[i];
        add_space = (tok_end >= c->len);            // 单匹配补全成功 → 末尾补空格
    }
    else
    {
        // 有歧义：第一次只补到最长公共前缀；无法再延长则保持不动并待列候选
        if (p.lcp_len <= plen)
        {
            c->tab_armed = true;
            c->tab_len   = c->len;
            c->tab_cur   = c->cur;
            return;
        }
        rlen = p.lcp_len;
        for (int i = 0; i < rlen; ++i) repl[i] = p.lcp[i];
    }

    const int tail_len    = c->len - tok_end;
    const int new_tok_end = tok_start + rlen;
    const int tail_dest   = new_tok_end + (add_space ? 1 : 0);
    const int new_len     = tail_dest + tail_len;
    if (new_len > c->edit_cap || (size_t)new_len >= cap)
    {
        head_error("input rejected: line full (no wrap, no h-scroll)");
        c->tab_armed = false;
        return;
    }

    __builtin_memmove(buf + tail_dest, buf + tok_end, (size_t)tail_len);
    for (int i = 0; i < rlen; ++i) buf[tok_start + i] = repl[i];
    if (add_space) buf[new_tok_end] = ' ';
    c->len = new_len;
    buf[c->len] = '\0';
    c->cur = tail_dest;
    if (p.count > 1)
    {
        c->tab_armed = true;
        c->tab_len   = c->len;
        c->tab_cur   = c->cur;
    }
    else
    {
        c->tab_armed = false;
    }
}

// ── §6.2.2 未知命令反馈：Levenshtein 相似命令（最多 3 个，按距离排序）──
char fold_ascii(char ch)
{
    return (ch >= 'A' && ch <= 'Z') ? (char)(ch + ('a' - 'A')) : ch;
}

int edit_distance_ci(const char* a, int alen, const char* b, int blen)
{
    if (alen <= 0) return blen;
    if (blen <= 0) return alen;
    constexpr int MAXN = 65;
    if (alen >= MAXN) alen = MAXN - 1;
    if (blen >= MAXN) blen = MAXN - 1;
    int prev[MAXN];
    int cur[MAXN];
    for (int j = 0; j <= blen; ++j) prev[j] = j;
    for (int i = 1; i <= alen; ++i)
    {
        cur[0] = i;
        const char ca = fold_ascii(a[i - 1]);
        for (int j = 1; j <= blen; ++j)
        {
            const int cost = (ca == fold_ascii(b[j - 1])) ? 0 : 1;
            const int del  = prev[j] + 1;
            const int ins  = cur[j - 1] + 1;
            const int sub  = prev[j - 1] + cost;
            int m = del < ins ? del : ins;
            cur[j] = sub < m ? sub : m;
        }
        for (int j = 0; j <= blen; ++j) prev[j] = cur[j];
    }
    return prev[blen];
}

struct suggest_ctx
{
    const char* input;
    int         ilen;
    int         threshold;
    int         count;
    struct { int dist; char name[64]; } best[3];
};

void suggest_consider(const char* name, suggest_ctx* s)
{
    if (!name) return;
    int n = 0;
    while (name[n]) ++n;
    if (n <= 0 || n >= (int)sizeof(s->best[0].name)) return;
    const int d = edit_distance_ci(s->input, s->ilen, name, n);
    if (d > s->threshold) return;

    if (s->count < 3)
    {
        int pos = s->count;
        while (pos > 0 && d < s->best[pos - 1].dist)
        {
            s->best[pos] = s->best[pos - 1];
            --pos;
        }
        s->best[pos].dist = d;
        for (int i = 0; i <= n; ++i) s->best[pos].name[i] = name[i];
        ++s->count;
        return;
    }
    if (d >= s->best[2].dist) return;               // 同距保留字典序靠前者
    int pos = 2;
    while (pos > 0 && d < s->best[pos - 1].dist)
    {
        s->best[pos] = s->best[pos - 1];
        --pos;
    }
    s->best[pos].dist = d;
    for (int i = 0; i <= n; ++i) s->best[pos].name[i] = name[i];
}

void suggest_visit(const kshell_v2_cmd_t* cmd, void* ud)
{
    suggest_consider(cmd ? cmd->name : nullptr, static_cast<suggest_ctx*>(ud));
}

void append_bounded(char* dst, int& n, int max, const char* src)
{
    if (!src) return;
    while (*src && n + 1 < max) dst[n++] = *src++;
    dst[n] = '\0';
}

void emit_line_mirrored(screen_ctx* c, const char* s, size_t n, uint32_t fg)
{
    c->body = c->screen->print(c->body, s, n, fg, screen_fe_cfg::BG, true);
    dbgcon_puts(s, n);
    c->body = c->screen->print(c->body, "\n", 1, fg, screen_fe_cfg::BG, true);
    dbgcon_puts("\n", 1);
}

void emit_unknown_feedback(screen_ctx* c)
{
    fresh_line(c);

    const char* name = c->unknown_cmd;
    int n = 0;
    while (name[n]) ++n;
    const int name_len = n < 40 ? n : 40;

    char line[256];
    int  ln = 0;
    append_bounded(line, ln, sizeof(line), "未知命令: ");
    for (int k = 0; k < name_len && ln + 1 < (int)sizeof(line); ++k)
    {
        line[ln++] = name[k];
        line[ln] = '\0';
    }
    append_bounded(line, ln, sizeof(line), " —— 该命令不存在（输入 help 查看全部命令）");
    emit_line_mirrored(c, line, (size_t)ln, screen_fe_cfg::ERR_FG);

    suggest_ctx s = {};
    s.input = name;
    s.ilen  = name_len;
    s.threshold = name_len / 3;
    if (s.threshold < 2) s.threshold = 2;
    if (s.threshold > 4) s.threshold = 4;
    kshell_v2::command_enumerate(suggest_visit, &s);
    suggest_consider("exit", &s);
    if (s.count > 0)
    {
        ln = 0;
        append_bounded(line, ln, sizeof(line), "猜你想打: ");
        for (int i = 0; i < s.count; ++i)
        {
            if (i > 0) append_bounded(line, ln, sizeof(line), " / ");
            append_bounded(line, ln, sizeof(line), s.best[i].name);
        }
        emit_line_mirrored(c, line, (size_t)ln, screen_fe_cfg::ERR_FG);
    }
}

// 一次按键 → 编辑状态机。返回 ≥0 = 提交（0=空行 / >0=行长），-1 = 继续。
int edit_key(screen_ctx* c, char* buf, size_t cap, const key_t& k)
{
    shell_screen_t& S = *c->screen;
    auto activity    = [&]() { c->cursor_on = true; c->blink_ticks = 0; };   // 按键后光标恒亮
    auto exited_browse = [&]() {
        if (c->hist_pos != (int)c->hist_count)
            c->hist_pos = (int)c->hist_count;                    // §6.5 任意编辑退出浏览态（buf 即正式 buffer）
    };

    if (k.a != kact::tab) c->tab_armed = false;                  // 非 Tab 键打断“再按一次列候选”

    switch (k.a)
    {
        case kact::enter:
        {
            buf[c->len] = '\0';
            if (c->len > 0) push_history(c, buf, (size_t)c->len);
            const Vec2i end{c->edit_start.x + c->len, c->edit_start.y};
            c->body = S.print(end, "\n", 1, screen_fe_cfg::FG, screen_fe_cfg::BG, true);
            return c->len;                                       // 0 = 空行语义（核心 continue）
        }
        case kact::esc:                                          // §6.2 丢弃整行、清行、不入历史
            c->len = 0; c->cur = 0; buf[0] = '\0';
            c->hist_pos = (int)c->hist_count;
            activity(); redraw_edit(c, buf);
            return -1;

        case kact::backspace:
            if (c->cur > 0)
            {
                __builtin_memmove(buf + (c->cur - 1), buf + c->cur, (size_t)(c->len - c->cur));
                --c->cur; --c->len; buf[c->len] = '\0';
                exited_browse(); activity(); redraw_edit(c, buf);
            }
            return -1;

        case kact::del:
            if (c->cur < c->len)
            {
                __builtin_memmove(buf + c->cur, buf + c->cur + 1, (size_t)(c->len - c->cur - 1));
                --c->len; buf[c->len] = '\0';
                exited_browse(); activity(); redraw_edit(c, buf);
            }
            return -1;

        case kact::left:   if (c->cur > 0)      { --c->cur; activity(); redraw_edit(c, buf); } return -1;
        case kact::right:  if (c->cur < c->len) { ++c->cur; activity(); redraw_edit(c, buf); } return -1;
        case kact::home:   c->cur = 0;        activity(); redraw_edit(c, buf); return -1;
        case kact::endkey: c->cur = c->len;   activity(); redraw_edit(c, buf); return -1;
        case kact::ins:    return -1;                             // §6.2 no-op（不做 overwrite）

        case kact::tab:                                           // §6.2 Tab 命令名补全
            complete_command(c, buf, cap);
            exited_browse(); activity(); redraw_edit(c, buf);
            return -1;

        case kact::up:                                                 // §6.2 ↑/↓ 历史
        case kact::down:
            history_move(c, buf, cap, (k.a == kact::up) ? -1 : +1);
            activity(); redraw_edit(c, buf);
            return -1;

        case kact::ch:
        {
            if (k.c < 0x20 || k.c >= 0x7F) return -1;             // §3.4 只收 ASCII
            if (c->len >= c->edit_cap)
            {   // §6.3 超宽拒绝：不折行不横滚，错误进头部
                head_error("input rejected: line full (no wrap, no h-scroll)");
                activity();
                return -1;
            }
            if (c->cur < c->len)
                __builtin_memmove(buf + c->cur + 1, buf + c->cur, (size_t)(c->len - c->cur));
            buf[c->cur] = k.c;
            ++c->cur; ++c->len;
            exited_browse(); activity(); redraw_edit(c, buf);      // 只有 insert 模式
            return -1;
        }

        case kact::none:
        default:
            return -1;
    }
}

// 事件环排空：消费到 publish；溢出/断层 → 头部报错 + 跳 publish（§3.5 A-1）。
// 返回 true = 有按键动作产生（edit 回调决定是否提交）。
template <typename Fn>
void drain_events(screen_ctx* c, Fn&& on_key)
{
    ps_2_keyboard_event ev;
    while (i8042_read_event_by_seq(c->read_seq, &ev))
    {
        ++c->read_seq;
        if (ev.flags & ps2_event_flag_overflow_drop)
        {
            // 兼容残留标志位（生产者自 2026-09-24 起不再置位：publish 是单调游标，非环下标）。
            // 真实溢出走下方"断层"分支（消费者自测），不依赖此标志。
            head_error("kbd ring overflow: stale events dropped");  // ② 头部报错
            continue;
        }
        if (ev.action == (uint8_t)ps2_key_action::break_ ||
            ev.action == (uint8_t)ps2_key_action::error)
            continue;                                              // 松键不产生行为
        // make 与 repeat 长按重复 → 一律当普通按键（§3.2）
        const key_t k = translate(ev);
        if (k.a != kact::none) on_key(k);
    }
    // 断层：游标落后 publish 超过环容量（read 必失败）→ 跳到 publish 继续跑（③ 不死不阻塞）
    const uint64_t pub = i8042_get_publish_seq();
    if (pub > c->read_seq && (pub - c->read_seq) > i8042_buffer_max_size)
    {
        head_error("kbd ring gap: skipped to latest");
        c->read_seq = pub;
    }
}

// ── §6 get_line：提示符 → 就地编辑 → 提交 ──
int get_line_impl(void* in_ctx, char* buf, size_t cap)
{
    screen_ctx* c = static_cast<screen_ctx*>(in_ctx);
    if (!c || !c->screen || !buf || cap == 0) return -1;           // 退路：请求终止会话
    shell_screen_t& S = *c->screen;
    if (cap > kshell_v2_cfg::LINE_MAX) cap = kshell_v2_cfg::LINE_MAX;

    draw_head_live(c, fe_state::input);                            // §5：状态=待输入 + 计数刷新
    fresh_line(c);
    c->body      = S.print(c->body, screen_fe_cfg::PROMPT,
                           sizeof(screen_fe_cfg::PROMPT) - 1,
                           screen_fe_cfg::FG, screen_fe_cfg::BG, true);   // 每次 get_line 打一次
    c->edit_start = c->body;
    c->edit_cap   = (int)S.get_cell_width() - c->edit_start.x - 1; // 留 1 列给行尾光标块
    if (c->edit_cap < 1) c->edit_cap = 0;

    c->len = 0; c->cur = 0; buf[0] = '\0';
    c->hist_pos   = (int)c->hist_count;                            // 起点 = 活行
    c->cursor_on  = true; c->blink_ticks = 0;
    c->pending_unknown = false;
    c->unknown_cmd[0]  = '\0';
    c->tab_armed = false;
    redraw_edit(c, buf);

    int ticks = 0;
    while (true)
    {
        int submitted = -1;
        drain_events(c, [&](const key_t& k) {
            if (submitted >= 0) return;                            // 本轮已提交，余键留到下次
            const int r = edit_key(c, buf, cap, k);
            if (r >= 0) submitted = r;
        });
        if (submitted >= 0)
        {
            // §6.2.2：提交非空行时检查首词是否已注册（exit 主循环特判，视作已知）
            if (submitted > 0)
            {
                int i = 0;
                while (i < submitted && (buf[i] == ' ' || buf[i] == '\t')) ++i;
                int j = i;
                while (j < submitted && buf[j] != ' ' && buf[j] != '\t') ++j;
                if (j > i)
                {
                    int k = 0;
                    while (i + k < j && k + 1 < (int)sizeof(c->unknown_cmd))
                    {
                        c->unknown_cmd[k] = buf[i + k];
                        ++k;
                    }
                    c->unknown_cmd[k] = '\0';
                    if (!is_exit_token(c->unknown_cmd) &&
                        !kshell_v2::command_exists(c->unknown_cmd))
                        c->pending_unknown = true;
                }
            }
            // §2.2：仅提交非空行才镜像（空行 0 / 终止 <0 不写）
            if (submitted > 0) dbgcon_echo_line(buf, (size_t)submitted);
            return submitted;
        }

        if (++ticks >= (int)screen_fe_cfg::BLINK_TICKS)            // §4 光标 1s 周期闪烁
        {
            ticks = 0;
            c->cursor_on = !c->cursor_on;
            redraw_edit(c, buf);
        }
        kthread_sleep_hres(screen_fe_cfg::POLL_US);                     // 方案 a：轮询，不加调度 API
    }
}

// ── §7 confirm：重打命令名，精确匹配，3 次，Backspace，无闪烁 ──
bool confirm_impl(void* in_ctx, const char* cmd_name)
{
    screen_ctx* c = static_cast<screen_ctx*>(in_ctx);
    if (!c || !c->screen || !cmd_name) return false;               // 无通道 → 拒绝
    shell_screen_t& S = *c->screen;
    draw_head_live(c, fe_state::confirm);                          // §5：状态=认证
    fresh_line(c);                                                 // 中立提示可能无 \n → 先补行

    char buf[512];
    int  len  = 0;
    int  tries = 0;
    Vec2i start{0, 0};
    int  cap  = 1;

    auto draw_challenge = [&]() {
        // §7：挑战文案由本前端自画（核心只发中立提示）
        const char* pre  = "retype '";
        const char* post = "' to confirm: ";
        c->body = S.print(c->body, pre,  (size_t)strlen_in_kernel(pre),
                          screen_fe_cfg::FG, screen_fe_cfg::BG, true);
        c->body = S.print(c->body, cmd_name, (size_t)strlen_in_kernel(cmd_name),
                          screen_fe_cfg::FG, screen_fe_cfg::BG, true);
        c->body = S.print(c->body, post, (size_t)strlen_in_kernel(post),
                          screen_fe_cfg::FG, screen_fe_cfg::BG, true);
        // §2.2：挑战行镜像（不带换行，与屏幕同文）
        dbgcon_puts_z(pre);
        dbgcon_puts_z(cmd_name);
        dbgcon_puts_z(post);
        start = c->body;
        cap   = (int)S.get_cell_width() - start.x;
        if (cap < 1) cap = 1;
        len = 0; buf[0] = '\0';
    };
    auto redraw = [&]() {                                          // 必回显；光标恒在尾巴、无闪烁
        S.clear_to_eol(start, screen_fe_cfg::BG);
        if (len > 0) S.print(start, buf, (size_t)len,
                             screen_fe_cfg::FG, screen_fe_cfg::BG, false);
    };
    auto newline = [&](uint32_t fg) {
        const Vec2i e{start.x + len, start.y};
        c->body = S.print(e, "\n", 1, fg, screen_fe_cfg::BG, true);
    };

    draw_challenge();

    while (true)
    {
        int verdict = 0;   // 0=继续 1=通过 -1=拒绝
        drain_events(c, [&](const key_t& k) {
            if (verdict != 0) return;
            switch (k.a)
            {
                case kact::enter:                                 // Enter = 一次校验结束的标志
                {
                    ++tries;
                    // §2.2：应答串 + 换行（逐键回显不镜像）
                    dbgcon_puts(buf, (size_t)len);
                    dbgcon_puts("\n", 1);
                    const size_t nn = (size_t)strlen_in_kernel(cmd_name);
                    bool ok = ((size_t)len == nn);
                    for (size_t i = 0; ok && i < nn; ++i) ok = (buf[i] == cmd_name[i]);
                    if (ok) { verdict = 1; return; }
                    if (tries >= screen_fe_cfg::CONFIRM_TRIES) { verdict = -1; return; }
                    newline(screen_fe_cfg::ERR_FG);               // 补行 → 在新行首画报错，再重画挑战
                    const char* m1 = "mismatch (";
                    const char* m2 = "/3)";
                    Vec2i p = S.print(c->body, m1, (size_t)strlen_in_kernel(m1),
                                      screen_fe_cfg::ERR_FG, screen_fe_cfg::BG, false);
                    const char digit = (char)('0' + tries);
                    p = S.print(p, &digit, 1,
                                screen_fe_cfg::ERR_FG, screen_fe_cfg::BG, false);
                    p = S.print(p, m2, (size_t)strlen_in_kernel(m2),
                                screen_fe_cfg::ERR_FG, screen_fe_cfg::BG, false);
                    c->body = S.print(p, "\n", 1,
                                      screen_fe_cfg::ERR_FG, screen_fe_cfg::BG, true);
                    // §2.2：mismatch (n/3) 镜像
                    dbgcon_puts_z(m1);
                    dbgcon_puts(&digit, 1);
                    dbgcon_puts_z(m2);
                    dbgcon_puts("\n", 1);
                    draw_challenge();
                    redraw();
                    return;
                }
                case kact::backspace:
                    if (len > 0) { --len; buf[len] = '\0'; redraw(); }
                    return;
                case kact::ch:
                    if (k.c < 0x20 || k.c >= 0x7F) return;        // ASCII only
                    if (len < (int)sizeof(buf) - 1 && len < cap)
                    { buf[len++] = k.c; buf[len] = '\0'; redraw(); }
                    else
                    {
                        head_error("confirm input too long");
                        dbgcon_puts_z("confirm input too long");            // §2.2
                        dbgcon_puts("\n", 1);
                    }
                    return;
                default:
                    return;                                        // 确认态不受理其余键（§7 不复用行编辑器）
            }
        });

        if (verdict == 1)
        {
            newline(screen_fe_cfg::FG);
            return true;
        }
        if (verdict == -1)
        {
            newline(screen_fe_cfg::ERR_FG);
            head_error("confirm failed: 3 mismatches, denied");
            dbgcon_puts_z("confirm failed: 3 mismatches, denied");       // §2.2
            dbgcon_puts("\n", 1);
            return false;
        }
        kthread_sleep_hres(screen_fe_cfg::POLL_US);                     // 无闪烁 → 纯轮询
    }
}

// ════════════════════════════════════════════════════════════════
// §8 emit_one_run：整片倾倒（<seq> <ts_us> <LVL> + 级别配色，直接滚）
// ════════════════════════════════════════════════════════════════
uint32_t level_color(uint8_t lvl)
{
    switch (lvl)
    {
        case klog::level::FATAL:   return 0xFFFF4040;               // 亮红
        case klog::level::ERROR:   return 0xFFFF7070;               // 红
        case klog::level::WARNING: return 0xFFFFD040;               // 黄
        case klog::level::NOTICE:  return 0xFF60D0D0;               // 青
        case klog::level::INFO:    return 0xFFD0D0D0;               // 浅灰
        default:                  return 0xFFFFFFFF;               // 未知 → 白
    }
}
const char* level_tag(uint8_t lvl)
{
    switch (lvl)
    {
        case klog::level::FATAL:   return "FATAL";
        case klog::level::ERROR:   return "ERROR";
        case klog::level::WARNING: return "WARN";
        case klog::level::NOTICE:  return "NOTICE";
        case klog::level::INFO:    return "INFO";
        default:                  return "INV";
    }
}
int build_prefix(char* p, uint32_t seq, uint64_t ts_us, uint8_t lvl)
{
    int n = 0;
    p[n++] = '<'; n += u64_to_dec(p + n, seq);  p[n++] = '>'; p[n++] = ' ';
    n += u64_to_dec(p + n, ts_us);              p[n++] = ' ';
    p[n++] = '<';
    const char* t = level_tag(lvl);
    while (*t) p[n++] = *t++;
    p[n++] = '>'; p[n++] = ' ';
    return n;
}

// ── §8 body 内的 SGR（CSI ... m）解释：屏幕按色输出，0xE9 原样镜像
//   命令正文用最小 ANSI SGR 标记条目类型（如 ls 的目录/软链接/可执行）。
//   解释仅发生在 SCREEN 渲染路径；0xE9 字节镜像保留原始序列，方便宿主
//   日志终端复现颜色。解析失败/未知参数回落到记录级别色，不绘制 ESC 字符。
constexpr uint32_t SGR_NORMAL[8] = {
    0xFF606060, 0xFFFF7070, 0xFF70E070, 0xFFFFD040,
    0xFF7090FF, 0xFFD070D0, 0xFF60D0D0, 0xFFD0D0D0,
};
constexpr uint32_t SGR_BRIGHT[8] = {
    0xFFA0A0A0, 0xFFFF9090, 0xFF90F090, 0xFFFFFF70,
    0xFF90B0FF, 0xFFF090F0, 0xFF90E8E8, 0xFFFFFFFF,
};

void sgr_apply_one(int code, uint32_t& cur, uint32_t base, bool& bold)
{
    if (code == 0) { cur = base; bold = false; return; }
    if (code == 1) { bold = true; return; }
    if (code == 22) { bold = false; return; }
    if (code == 39) { cur = base; return; }
    if (code >= 30 && code <= 37) {
        const int idx = code - 30;
        cur = bold ? SGR_BRIGHT[idx] : SGR_NORMAL[idx];
        return;
    }
    if (code >= 90 && code <= 97) {
        cur = SGR_BRIGHT[code - 90];
        return;
    }
    // 背景色 / 其它 SGR 不影响前景色 → 忽略
}

uint32_t sgr_apply(const char* p, int len, uint32_t cur, uint32_t base, bool& bold)
{
    int i = 0;
    while (i <= len) {
        int v = 0;
        bool has = false;
        while (i < len && p[i] >= '0' && p[i] <= '9') {
            v = v * 10 + (p[i] - '0');
            has = true;
            ++i;
        }
        if (i == len) {
            sgr_apply_one(has ? v : 0, cur, base, bold);
            break;
        }
        if (p[i] == ';') {
            sgr_apply_one(has ? v : 0, cur, base, bold);
            ++i;
            if (i == len) { sgr_apply_one(0, cur, base, bold); break; }
            continue;
        }
        break;  // 非法字符：放弃本序列剩余部分
    }
    return cur;
}

void emit_visit(const exec_log_record* rec, void* ud)
{
    screen_ctx*     c   = static_cast<screen_ctx*>(ud);
    shell_screen_t& S   = *c->screen;
    const uint32_t  col = level_color(rec->level);

    char pfx[80];
    const int n = build_prefix(pfx, rec->seq, rec->ts_us, rec->level);
    // 记录不成行 → 补行，保证下一记录/提示符起新行（屏幕与 0xE9 共用同一判据）
    const bool need_nl = (rec->len == 0 || rec->body[rec->len - 1] != '\n');
    c->body = S.print(c->body, pfx, (size_t)n, col, screen_fe_cfg::BG, true);
    if (rec->len && rec->body)
    {
        const char* body = rec->body;
        uint32_t cur = col;
        bool bold = false;
        uint16_t i = 0;
        uint16_t seg = 0;
        while (i < rec->len)
        {
            if (body[i] == '\x1b' && i + 1 < rec->len && body[i + 1] == '[')
            {
                uint16_t j = static_cast<uint16_t>(i + 2);
                while (j < rec->len && body[j] != 'm' &&
                       body[j] >= 0x20 && body[j] <= 0x3f)
                    ++j;
                if (j < rec->len && body[j] == 'm')
                {
                    if (i > seg)
                        c->body = S.print(c->body, body + seg, i - seg,
                                          cur, screen_fe_cfg::BG, true);
                    cur = sgr_apply(body + i + 2, j - i - 2, cur, col, bold);
                    i = static_cast<uint16_t>(j + 1);
                    seg = i;
                    continue;
                }
            }
            ++i;
        }
        if (seg < rec->len)
            c->body = S.print(c->body, body + seg, rec->len - seg,
                              cur, screen_fe_cfg::BG, true);
    }
    if (need_nl)
    {
        const char nl = '\n';
        c->body = S.print(c->body, &nl, 1, col, screen_fe_cfg::BG, true);
    }
    // §2.2 0xE9 镜像：前缀 + body 逐字节 out（与屏幕同序同文，\n → \r\n）
    // 注意这里保留 body 原始字节（含 SGR 序列），供宿主终端还原颜色。
    dbgcon_puts(pfx, (size_t)n);
    if (rec->len && rec->body) dbgcon_puts(rec->body, rec->len);
    if (need_nl) dbgcon_puts("\n", 1);
}

void emit_impl(void* out_ctx, const exec_log_slice* run)
{
    screen_ctx* c = static_cast<screen_ctx*>(out_ctx);
    if (!c || !c->screen || !run) return;
    draw_head_live(c, fe_state::log);                              // §5：状态=打印日志
    run->for_each(emit_visit, c);                                  // 大 run 直接滚，没有任何迟疑
    if (c->pending_unknown)                                        // §6.2.2 未知命令红字反馈
    {
        c->pending_unknown = false;
        emit_unknown_feedback(c);
    }
}

}  // namespace

// ════════════════════════════════════════════════════════════════
// 前端工厂（§2：填 frontends.cpp 的 SCREEN=1 分支）——组装自包含：
//   ShellScreen 构造（主 FB）→ head=5 → read_seq 对齐 publish → 静态前端填充。
// 幂等：就绪返同指针；失败缓存 nullptr（能力不会在运行期凭空出现）。
// ════════════════════════════════════════════════════════════════
const kshell_v2_frontend* kshell_v2_screen_frontend(void)
{
    if (g_factory_state == 1) return &g_frontend;
    if (g_factory_state == 2) return nullptr;

    // 能力检查：主 FB + 键盘（§2 工厂失败 → 选择链自动降级）
    if (UEFI_inherited_gop_fb == nullptr || !i8042_present)
    {
        g_factory_state = 2;
        return nullptr;
    }

    unicode_codepoint_idx_bitmaps_font_t fnt = {};
    fnt.height                    = UNIFONT_CELL_H;                // 与 blob 契约一致（H=16，半角 8px）
    fnt.plane_choose              = 0;                             // §10.3：恒 0（4 字节 UTF-8 前）
    fnt.font_bitmaps              = (void*)unifont_plane0;
    fnt.full_or_half_width_bitmap = (void*)unifont_width;

    shell_screen_cfg_t scfg = {};
    scfg.front_end    = UEFI_inherited_gop_fb;                      // §2 落点：主屏（textConsole 已退场）
    scfg.plane0_fonts = fnt;

    shell_screen_t* s = new shell_screen_t(scfg, screen_fe_cfg::FG, screen_fe_cfg::BG);
    if (s->get_cell_width() == 0 || s->get_cell_height() == 0)      // 几何装不下一个字 → 放弃
    {
        delete s;
        g_factory_state = 2;
        return nullptr;
    }
    s->head_line_idx_update(screen_fe_cfg::HEAD_ROWS,              // §5 头部 5 行（此刻无内容可损）
                            screen_fe_cfg::FG, screen_fe_cfg::BG);
    g_screen = s;
    // §2 进会话前整屏清零：先把整块显存清干净，再开始打印任何东西。
    //   不信任任何残留——固件文本 / 上游 kout（textConsole）/ 热重启没清的 VRAM，
    //   一律在打印 kshell 之前被全幅 FillRect 抹掉（含 cell 网格外的余量）。
    s->clear_screen(screen_fe_cfg::BG);

    g_ctx                 = screen_ctx{};
    g_ctx.screen          = s;
    g_ctx.read_seq        = i8042_get_publish_seq();                // §3.5 对齐：不回放陈旧事件
    g_ctx.body            = Vec2i{0, screen_fe_cfg::HEAD_ROWS};
    g_ctx.hist_pos        = 0;                                      // count==0 时 pos==count==活行语义成立

    draw_head_static(&g_ctx);                                       // §5：行1 greeting + 行4 分隔线/build戳
    draw_head_live(&g_ctx, fe_state::boot);                         // §5：行2 计数 + 行3 初始状态

    g_frontend.in_ctx       = &g_ctx;                               // §0 单 io_ctx：in == out
    g_frontend.get_line     = get_line_impl;
    g_frontend.confirm      = confirm_impl;
    g_frontend.out_ctx      = &g_ctx;
    g_frontend.emit_one_run = emit_impl;
    g_frontend.name         = "screen";

    g_factory_state = 1;
    return &g_frontend;
}

// ════════════════════════════════════════════════════════════════
// 原始文本通道：给 SCRIPT 前端的收尾审查用（见头文件）
//   · 不吃 exec_log_slice，直接按主游标写文本；'\n' 由 ShellScreen 正常处理；
//   · 未就绪（g_factory_state != 1）→ false，调用方降级为不打印；
//   · 只碰主游标 body，不刷新 HUD 计数 —— 审查是收尾行为，不是会话输入。
// ════════════════════════════════════════════════════════════════
bool kshell_v2_screen_puts(const char* text, uint32_t len)
{
    if (g_factory_state != 1 || g_screen == nullptr || text == nullptr) return false;
    fresh_line(&g_ctx);
    g_ctx.body = g_screen->print(g_ctx.body, text, (size_t)len,
                                 screen_fe_cfg::FG, screen_fe_cfg::BG, true);
    return true;
}

// ════════════════════════════════════════════════════════════════
// 实体机缺 i8042：霸屏提示并停机（§6.4）
//   · 不经过 kshell_v2_screen_frontend()：该工厂的 !i8042_present 门会直接失败，
//     而这里要的正是「没有键盘也要把话说清楚」；
//   · 直接组装 shell_screen_t（字体/几何与工厂同源），清屏后打中英双语；
//   · 打印完释放局部 screen（像素已写进 FB），停其它 CPU，BSP cli; hlt。
//   · 屏幕构造失败时退化为 pr_err 英文日志，仍然停机，不再继续降级。
// ════════════════════════════════════════════════════════════════
namespace {
constexpr char NO_KEYBOARD_NOTICE[] =
    "未检测到 i8042 键盘，kshell 无法启动。\n"
    "请长按电源键关机，并在下次启动前准备好 PS/2 键盘。\n"
    "\n"
    "No i8042 keyboard detected. kshell cannot start.\n"
    "Please hold the power button to power off, then connect a PS/2 keyboard\n"
    "before the next boot.\n";
}  // namespace

[[noreturn]] void kshell_v2_screen_no_keyboard_halt(void)
{
    bool printed = false;
    if (UEFI_inherited_gop_fb != nullptr)
    {
        unicode_codepoint_idx_bitmaps_font_t fnt = {};
        fnt.height                    = UNIFONT_CELL_H;
        fnt.plane_choose              = 0;
        fnt.font_bitmaps              = (void*)unifont_plane0;
        fnt.full_or_half_width_bitmap = (void*)unifont_width;

        shell_screen_cfg_t scfg = {};
        scfg.front_end    = UEFI_inherited_gop_fb;
        scfg.plane0_fonts = fnt;

        shell_screen_t* s = new shell_screen_t(scfg, screen_fe_cfg::FG, screen_fe_cfg::BG);
        if (s != nullptr && s->get_cell_width() != 0 && s->get_cell_height() != 0)
        {
            s->clear_screen(screen_fe_cfg::BG);
            Vec2i p{0, 0};
            p = s->print(p, NO_KEYBOARD_NOTICE,
                         strlen_in_kernel(NO_KEYBOARD_NOTICE),
                         screen_fe_cfg::FG, screen_fe_cfg::BG, true);
            (void)p;
            printed = true;
        }
        delete s;
    }

    if (!printed)
        pr_err("[i8042] no keyboard; kshell cannot start (hold power to off)\n");

    asm volatile("cli" ::: "memory");
    broadcast_halt();
    for (;;)
        asm volatile("hlt" ::: "memory");
}
