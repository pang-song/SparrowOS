// ════════════════════════════════════════════════════════════════
// kshell_v2_script.cpp — kshell_v2 的 SCRIPT（顺序脚本）前端
//
// 规格权威：Docs/kshell_v2/SCRIPT_FRONTEND_DRAFT.md（草案；先改文档再改代码）。
// 本文件按草案章节组织：
//   §4 游标 + 行读取          （script_ctx / script_get_line）
//   §5 内存日志仓             （script_log_store：runs 环 + offsets 环 + arena 字节环）
//   §6 可见性：单端口镜像 + 收尾审查
//   §7 收尾：DONE → review → log flush → finish==RESET 才 reset
//   §8 工厂（boot_cfg + VFS 读取/内核缓冲拷贝，幂等）
//
// 纪律：
//   · 脚本文件不保证 NUL 结尾 → 全程 [cur,end) 有界读，禁止 strlen/strchr；
//   · 所有状态都在一个会话 ctx 里（300 KiB 量级），不往 kshell 线程 16 KiB 栈上放；
//     ctx 在工厂确认脚本可用后才 FPA exact 分配，未选中 SCRIPT 前端不占内存；
//   · 只在 kshell 会话线程内访问（与切片同纪律，无锁）。
// ════════════════════════════════════════════════════════════════
#include "shell/kshell_v2_script.h"

#include "log/exec_log_slice.h"                       // exec_log_record / exec_log_slice
#include "log/printk.h"                               // klog::level
#include "boot/boot_cfg.h"                            // kshell_script_* 枚举 / BOOT_CFG_PATH_STR_MAX
#include "boot/boot_cfg_view.h"                       // knob_text / knob_int / knob_token
#include "exec_env_detect.h"                          // g_env（真机 NONE → RESET）
#include "vfs/kshell_view.h"                          // vfs_kshell_view_acquire
#include "vfs/view.h"                                 // vfs_view_t / vfs_view_put
#include "vfs/open.h"                                 // vfs_open / vfs_read / vfs_fstat
#include "vfs/file.h"                                 // file_t / vfs_file_put
#include "abi/usercall_abi.h"                         // O_RDONLY / sparrow_stat / SPARROW_S_ISREG
#include "memory/main_phyaddr_access_window.h"        // PHYACC_VA
#include "memory/FreePagesAllocator.h"                // FPA exact 分配（ctx / 脚本缓冲）
#include "memory/memory_base.h"                       // BUDDY_ALLOC_EXACT / page_state_t
#include "shell/kshell_v2_screen.h"                    // 借用 SCREEN 的 emit_one_run / screen_puts
#include "Scheduler/kthread_abi.h"                     // kthread_sleep_hres（审查窗口）
#include "util/OS_utils.h"                             // strlen_in_kernel
#include "arch/x86_64/core_hardwares/serial_port.h"    // polling_puts（##SCRIPT_*## 直写串口）
#include "arch/x86_64/port_io.h"                       // outb（DBGCON = 0xE9）

extern "C" uint64_t now_ts_us();

namespace
{

// ════════════════════════════════════════════════════════════════
// §5 内存日志仓（script_log_store）
//
// 结构 = 三块定长存储（SoA），不是"一个命令节点挂一串日志"：
//   runs[]     命令头环：slot = run_seq % MAX_RUNS
//   offsets[]  记录定位表：slot = record_seq % MAX_RECORDS → arena 线性位置
//   arena[]    正文字节环：rec_header + body 紧凑顺序摆放
//
// 为什么不用 Ktemplats::RBTree：
//   · 时间戳不是唯一键（同微秒两条命令 → Compare==0 → insert 静默失败丢记录）；
//   · RBTree::size() 是 O(n) 全树遍历，判容量每次追加都 O(n)；
//   · insert(const T) 按值传参 + Node 再拷一次，装不下变长尾。
// 环的追加 / 淘汰 / 遍历全是两端操作，O(1) 完成；run_seq 单调 → 取模即 O(1) 定位。
//
// arena 用"线性位置 + 取模"的字节环：记录绝不跨环尾，放不下就跳到下一圈起点
// （尾部空洞在淘汰推进 arena_head 时自然回收）。任一 ≤MAX_BYTES 的活跃窗口内
// 至多出现一次跳圈，浪费上界 ≈ 一条记录（≤ LOG_LINE_MAX + 头）。
// ════════════════════════════════════════════════════════════════
namespace script_log_cfg
{
constexpr uint32_t MAX_RUNS    = 1024;
constexpr uint32_t MAX_RECORDS = 4096;
constexpr uint32_t MAX_BYTES   = 256 * 1024;
}  // namespace script_log_cfg

struct run_header
{
    uint64_t ts_us;        // 数据（开始时间），不是键
    uint64_t arena_pos;    // 本 run 第一条记录的 arena 线性位置
    uint32_t run_seq;      // 键：会话内单调
    uint32_t script_id;    // 工厂分配（同一路径只有一份）
    uint32_t line_no;      // 脚本物理行
    uint32_t rec_first;    // 本 run 第一条记录的 record_seq
    uint32_t rec_count;    // 本 run 实收记录数
    uint32_t rec_dropped;  // 本 run 因超限被丢的记录数
    uint8_t  status;       // run_status_t
    uint8_t  risk;
    uint16_t flags;        // bit0 = truncated_tail
};

struct rec_header
{
    uint64_t ts_us;
    uint32_t seq;          // = 写入时的 record_seq
    uint32_t run_seq;
    uint16_t len;
    uint8_t  level;        // klog::level_t
    uint8_t  flags;        // bit0 = 合成的"命令行"记录
};

enum : uint8_t { RUN_FLAG_TRUNCATED = 1u << 0 };
enum : uint8_t { REC_FLAG_COMMAND   = 1u << 0 };

enum class run_status_t : uint8_t { OK = 0, FAIL = 1, UNKNOWN = 2 };

struct run_desc
{
    uint32_t    script_id;
    uint32_t    line_no;
    const char* cmd;        // 该行原文（ctx.line_buf 内，emit 期有效）
    uint16_t    cmd_len;
    uint8_t     status;
    uint8_t     risk;
};

struct rec_view
{
    uint32_t    seq;
    uint64_t    ts_us;
    uint16_t    len;
    uint8_t     level;
    uint8_t     flags;
    const char* body;       // arena 内，遍历期有效
};

typedef void (*rec_visit_fn)(const rec_view&, void* ud);

struct log_counters
{
    uint64_t runs_appended;
    uint64_t records_appended;
    uint64_t runs_evicted;
    uint64_t records_evicted;
    uint64_t bytes_evicted;
    uint64_t records_dropped;   // 单 run 超限 / 单条超限
};

struct script_log_store
{
    run_header runs[script_log_cfg::MAX_RUNS];
    uint64_t   offsets[script_log_cfg::MAX_RECORDS];
    uint8_t    arena[script_log_cfg::MAX_BYTES];

    uint64_t arena_head;        // 最老活跃记录的线性位置
    uint64_t arena_next;        // 下一条记录的线性位置
    uint32_t run_oldest;        // 最老活跃 run_seq
    uint32_t run_next;          // 下一个 run_seq
    uint32_t rec_oldest;        // 最老活跃 record_seq
    uint32_t rec_next;          // 下一个 record_seq
    uint32_t run_count;
    uint32_t rec_count;
    log_counters cnt;
};

// ── 内部小工具 ──
void copy_bytes(char* dst, const char* src, uint32_t n)
{
    for (uint32_t i = 0; i < n; ++i) dst[i] = src[i];
}

uint64_t live_bytes(const script_log_store& s)
{
    return s.arena_next - s.arena_head;
}

// 淘汰最老 run（整段）。调用方保证 run_count > 0。
void evict_oldest_run(script_log_store& s)
{
    const run_header& h = s.runs[s.run_oldest % script_log_cfg::MAX_RUNS];
    s.rec_count     -= h.rec_count;
    s.cnt.records_evicted += h.rec_count;
    s.run_count     -= 1;
    s.cnt.runs_evicted    += 1;

    uint64_t new_head = s.arena_next;                 // 仓将空 → 头追上尾
    if (s.run_count > 0)
    {
        const run_header& nh = s.runs[(s.run_oldest + 1) % script_log_cfg::MAX_RUNS];
        new_head = nh.arena_pos;
        s.rec_oldest = nh.rec_first;
    }
    else
    {
        s.rec_oldest = s.rec_next;
    }
    s.cnt.bytes_evicted += new_head - s.arena_head;
    s.arena_head = new_head;
    s.run_oldest += 1;
}

// 追加一条记录；放不下返回 false（调用方据此打 truncated_tail）。
bool write_record(script_log_store& s, uint32_t run_seq, uint64_t ts_us,
                  uint16_t len, uint8_t level, uint8_t flags, const char* body)
{
    const uint64_t need = sizeof(rec_header) + (uint64_t)len;
    if (need > script_log_cfg::MAX_BYTES) return false;   // 单条比整个仓还大
    if (s.rec_count >= script_log_cfg::MAX_RECORDS) return false;   // 记录定位表会绕圈

    // 记录绝不跨环尾：放不下就跳到下一圈，尾部空洞由淘汰回收。
    const uint32_t idx0 = (uint32_t)(s.arena_next % script_log_cfg::MAX_BYTES);
    if ((uint64_t)idx0 + need > script_log_cfg::MAX_BYTES)
        s.arena_next += script_log_cfg::MAX_BYTES - idx0;

    if (live_bytes(s) + need > script_log_cfg::MAX_BYTES) return false;

    const uint32_t idx = (uint32_t)(s.arena_next % script_log_cfg::MAX_BYTES);
    auto* h = reinterpret_cast<rec_header*>(&s.arena[idx]);
    h->ts_us   = ts_us;
    h->seq     = s.rec_next;
    h->run_seq = run_seq;
    h->len     = len;
    h->level   = level;
    h->flags   = flags;
    copy_bytes(reinterpret_cast<char*>(&s.arena[idx + sizeof(rec_header)]), body, len);

    s.offsets[s.rec_next % script_log_cfg::MAX_RECORDS] = s.arena_next;
    s.arena_next += need;
    ++s.rec_next;
    ++s.rec_count;
    ++s.cnt.records_appended;
    return true;
}

struct measure_ctx { uint64_t bytes; };
void measure_visit(const exec_log_record* r, void* ud)
{
    static_cast<measure_ctx*>(ud)->bytes += sizeof(rec_header) + r->len;
}

struct copy_ctx
{
    script_log_store* s;
    uint32_t          run_seq;
    bool              truncated;
    uint32_t          dropped;
};
void copy_visit(const exec_log_record* r, void* ud)
{
    copy_ctx* c = static_cast<copy_ctx*>(ud);
    if (c->truncated) { ++c->dropped; return; }   // 已打标：只统计被丢的
    if (!write_record(*c->s, c->run_seq, r->ts_us, r->len, r->level, 0, r->body))
    {
        c->truncated = true;
        ++c->dropped;
    }
}

// 追加一整条命令运行。淘汰一律以 run 为单位整段进行。
void append_run(script_log_store& s, const exec_log_slice& run, const run_desc& d)
{
    const uint32_t body_records = (uint32_t)run.record_count();

    // 第一遍：量出这条 run 需要的字节数（含合成的命令行记录）。
    measure_ctx m{ sizeof(rec_header) + (uint64_t)d.cmd_len };
    run.for_each(measure_visit, &m);

    // 淘汰最老 run，直到三套上限都放得下（或仓已空 —— 单条命令比整个仓还大）。
    while (s.run_count > 0)
    {
        const bool over_runs  = (s.run_count + 1) > script_log_cfg::MAX_RUNS;
        const bool over_recs  = (s.rec_count + body_records + 1) > script_log_cfg::MAX_RECORDS;
        const bool over_bytes = (live_bytes(s) + m.bytes) > script_log_cfg::MAX_BYTES;
        if (!over_runs && !over_recs && !over_bytes) break;
        evict_oldest_run(s);
    }

    // 建命令头。
    const uint32_t seq = s.run_next;
    run_header& h = s.runs[seq % script_log_cfg::MAX_RUNS];
    h.ts_us       = now_ts_us();
    h.arena_pos   = s.arena_next;
    h.run_seq     = seq;
    h.script_id   = d.script_id;
    h.line_no     = d.line_no;
    h.rec_first   = s.rec_next;
    h.rec_count   = 0;
    h.rec_dropped = 0;
    h.status      = d.status;
    h.risk        = d.risk;
    h.flags       = 0;
    ++s.run_next;
    ++s.run_count;
    ++s.cnt.runs_appended;

    // 第 0 条记录 = "完全渲染的命令行"（将来变量展开后换成核心给的展开文本）。
    const bool truncated = !write_record(s, seq, h.ts_us, d.cmd_len,
                                         (uint8_t)klog::level::NOTICE,
                                         REC_FLAG_COMMAND, d.cmd);

    copy_ctx c{ &s, seq, truncated, truncated ? 1u : 0u };
    run.for_each(copy_visit, &c);

    run_header& hh = s.runs[seq % script_log_cfg::MAX_RUNS];
    hh.rec_count   = s.rec_next - hh.rec_first;
    hh.rec_dropped = c.dropped;
    if (c.truncated) hh.flags |= RUN_FLAG_TRUNCATED;
    s.cnt.records_dropped += c.dropped;
}

void for_each_record(const script_log_store& s, rec_visit_fn cb, void* ud)
{
    for (uint32_t seq = s.rec_oldest; seq != s.rec_next; ++seq)
    {
        const uint64_t pos = s.offsets[seq % script_log_cfg::MAX_RECORDS];
        const auto* h = reinterpret_cast<const rec_header*>(
            &s.arena[pos % script_log_cfg::MAX_BYTES]);
        rec_view v;
        v.seq   = h->seq;
        v.ts_us = h->ts_us;
        v.len   = h->len;
        v.level = h->level;
        v.flags = h->flags;
        v.body  = reinterpret_cast<const char*>(h + 1);
        cb(v, ud);
    }
}

// ════════════════════════════════════════════════════════════════
// §4 脚本游标（"程序指针"）
// ════════════════════════════════════════════════════════════════
constexpr uint32_t SCRIPT_LINE_MAX = kshell_v2_cfg::LINE_MAX;   // 复用 4096

struct script_ctx
{
    const char*    path;        // boot_cfg 里的路径（静态生命周期）
    const uint8_t* base;        // VFS 读入的内核脚本缓冲首字节
    const uint8_t* end;         // base + size（不含）
    const uint8_t* cur;         // 下一行起点
    uint32_t       line_no;     // 最近一次交付的物理行号（1 起）
    bool           started;     // ##SCRIPT_BEGIN## 是否已打
    bool           eof;         // 游标耗尽
    bool           fatal;       // 不可继续（行长超限等）
    bool           in_epilogue; // on_end 期间为 true（position 返回 nullptr）
    uint32_t       script_id;

    char           line_buf[SCRIPT_LINE_MAX];   // 当前行原文（emit 时作为第 0 条记录）
    uint16_t       line_len;
    char           pos_buf[BOOT_CFG_PATH_STR_MAX + 16];   // "<path>:<line>"

    uint64_t       snap_failed;    // 上一条 run 之后的计数快照
    uint64_t       snap_unknown;

    kshell_script_sink_t   echo;
    kshell_script_sink_t   review;
    kshell_script_finish_t finish;
    uint32_t               review_wait_ms;
    uint32_t               job_wait_ms;      // 每行命令前等待后台作业的上限（ms）
    const kshell_v2_frontend* screen;   // 借用 SCREEN 的 emit_one_run（可为 nullptr）

    script_log_store store;
};

// 前端实例：只有 boot_cfg 选中 SCRIPT 且脚本已从 VFS 读入并校验通过之后才 FPA exact 分配
// （约 340 KiB；未选中该前端就完全不占内存）。分配后活到本次 boot 结束：
// finish=RESET 直接复位、shutdown 亦不回收，故不做 free。
script_ctx* g_ctx = nullptr;

// ── 十进制 / 字符串小工具（无 printf 依赖）──
struct text_buf
{
    char     b[512];
    uint32_t n;
};

void tb_put(text_buf& t, char c)
{
    if (t.n + 1 < sizeof(t.b)) t.b[t.n++] = c;
}
void tb_puts(text_buf& t, const char* s)
{
    if (!s) return;
    for (uint32_t i = 0; s[i] != '\0'; ++i) tb_put(t, s[i]);
}
void tb_dec(text_buf& t, uint64_t v)
{
    char tmp[20];
    uint32_t n = 0;
    do { tmp[n++] = (char)('0' + (int)(v % 10)); v /= 10; } while (v != 0);
    while (n > 0) tb_put(t, tmp[--n]);
}
void tb_finish(text_buf& t) { t.b[t.n] = '\0'; }

const char* level_tag(uint8_t lvl)
{
    switch (lvl)
    {
        case level_code::FATAL:   return "FATAL";
        case level_code::ERROR:   return "ERROR";
        case level_code::WARNING: return "WARN";
        case level_code::NOTICE:  return "NOTICE";
        case level_code::INFO:    return "INFO";
        default:                  return "INV";
    }
}

// ── 单端口输出（§6）──
void sink_put(kshell_script_sink_t sink, const char* p, uint32_t n)
{
    if (p == nullptr || n == 0) return;
    switch (sink)
    {
        case kshell_script_sink_t::UART:
            polling_puts(p, n);
            break;
        case kshell_script_sink_t::DBGCON:
            for (uint32_t i = 0; i < n; ++i) outb((uint8_t)p[i], 0xE9);
            break;
        case kshell_script_sink_t::SCREEN:
            // 屏幕工厂没起来 → 降级为不打印（不自动改投串口）。
            (void)kshell_v2_screen_puts(p, n);
            break;
        default:
            break;
    }
}

// 串口 / 调试口需要 \r\n；屏幕自己处理 \n。
void sink_newline(kshell_script_sink_t sink)
{
    if (sink == kshell_script_sink_t::UART || sink == kshell_script_sink_t::DBGCON)
        sink_put(sink, "\r\n", 2);
    else
        sink_put(sink, "\n", 1);
}

void sink_puts(kshell_script_sink_t sink, const char* s)
{
    sink_put(sink, s, (uint32_t)strlen_in_kernel(s));
}

void sink_puts_nl(kshell_script_sink_t sink, const char* s)
{
    sink_puts(sink, s);
    sink_newline(sink);
}

// 记录正文：`[LEVEL] body`，body 自带的换行保留，没有则在端口补一个。
void sink_record_body(kshell_script_sink_t sink, uint8_t level,
                      const char* body, uint16_t len)
{
    char pre[16];
    uint32_t n = 0;
    pre[n++] = '[';
    const char* tag = level_tag(level);
    for (uint32_t i = 0; tag[i] != '\0' && n + 2 < sizeof(pre); ++i) pre[n++] = tag[i];
    pre[n++] = ']';
    pre[n++] = ' ';
    sink_put(sink, pre, n);
    sink_put(sink, body, len);
    if (len == 0 || body[len - 1] != '\n') sink_newline(sink);
}

// ── §4.2 插桩文本：<path>:<line> ──
const char* build_position()
{
    if (!g_ctx->started || g_ctx->in_epilogue || g_ctx->line_no == 0) return nullptr;

    text_buf t{};
    t.n = 0;
    tb_puts(t, g_ctx->path ? g_ctx->path : "?");
    tb_put(t, ':');
    tb_dec(t, g_ctx->line_no);
    tb_finish(t);

    if (t.n >= sizeof(g_ctx->pos_buf)) t.n = sizeof(g_ctx->pos_buf) - 1;
    for (uint32_t i = 0; i < t.n; ++i) g_ctx->pos_buf[i] = t.b[i];
    g_ctx->pos_buf[t.n] = '\0';
    return g_ctx->pos_buf;
}

// ════════════════════════════════════════════════════════════════
// 前端回调
// ════════════════════════════════════════════════════════════════

// 读一行：从 [cur,end) 取到 '\n'，剥尾部 '\r'，去首尾空白；空行 / '#' 注释 →
// 返回 0（核心继续下一轮）；行长超限 → fatal + -1（静默截断会截掉参数再执行）。
int script_get_line(void* in_ctx, char* buf, size_t cap)
{
    (void)in_ctx;
    if (g_ctx->fatal) return -1;

    // ── H1.5：每行命令前的后台作业有界等待 ──
    //   · 没有注册作业 / 没有 pending → 开销为 0（只读几个 bool）；
    //   · 有 pending → 先 `log flush`，再以 10 ms 步长轮询到完成或超时；
    //   · 超时只记一次（状态在 kshell_v2 的作业表里），打一行后继续执行。
    //   放在取行之前（含 EOF 前那一次）：脚本最后一条命令起的作业也能在宣告
    //   EOF 前被等到；等不到也不卡收尾（timed_out 只记一次，不会每行再等）。
    {
        // 等待里的 `log flush` 会自己 emit 一条 run；把上一行的命令原文清掉，
        // 免得那条 run 冒领上一行（下一段解析会重新填 line_buf）。
        g_ctx->line_len    = 0;
        g_ctx->line_buf[0] = '\0';

        const char* job_name    = nullptr;
        bool        job_timeout = false;
        (void)kshell_v2_jobs_wait(g_ctx->job_wait_ms,
                                 &job_name, &job_timeout);
        if (job_timeout)
        {
            text_buf t{};
            t.n = 0;
            tb_puts(t, "[script] job wait: name=");
            tb_puts(t, job_name != nullptr ? job_name : "?");
            tb_puts(t, " timeout ");
            tb_dec(t, g_ctx->job_wait_ms);
            tb_puts(t, "ms (continue)");
            tb_finish(t);
            sink_puts_nl(kshell_script_sink_t::UART, t.b);
            // 持久环一份：真机只认 `log flush` 后的日志卷，串口未必有人看。
            klog::printk(klog::level::WARNING, "%s\n", t.b);
        }
    }

    if (g_ctx->cur == nullptr || g_ctx->cur >= g_ctx->end)
    {
        g_ctx->eof = true;
        return -1;
    }

    if (!g_ctx->started)
    {
        g_ctx->started = true;
        text_buf t{};
        t.n = 0;
        tb_puts(t, "##SCRIPT_BEGIN## path=");
        tb_puts(t, g_ctx->path ? g_ctx->path : "?");
        tb_finish(t);
        sink_puts_nl(kshell_script_sink_t::UART, t.b);
    }

    const uint8_t* start = g_ctx->cur;
    const uint8_t* p = start;
    while (p < g_ctx->end && *p != '\n') ++p;

    uint32_t n = (uint32_t)(p - start);
    g_ctx->cur = (p < g_ctx->end) ? (p + 1) : p;
    ++g_ctx->line_no;

    if (n > 0 && start[n - 1] == '\r') --n;          // CRLF 兼容

    if ((size_t)n + 1 > cap)
    {
        g_ctx->fatal = true;
        return -1;
    }

    for (uint32_t i = 0; i < n; ++i) g_ctx->line_buf[i] = (char)start[i];
    g_ctx->line_buf[n] = '\0';

    // 去首尾空白（行号已按物理行计过，空行/注释不改变这一点）。
    uint32_t s = 0, e = n;
    while (s < e && (g_ctx->line_buf[s] == ' ' || g_ctx->line_buf[s] == '\t')) ++s;
    while (e > s && (g_ctx->line_buf[e - 1] == ' ' || g_ctx->line_buf[e - 1] == '\t')) --e;
    if (e == s) { g_ctx->line_len = 0; return 0; }         // 空行
    if (g_ctx->line_buf[s] == '#') { g_ctx->line_len = 0; return 0; }   // 整行注释

    const uint32_t m = e - s;
    for (uint32_t i = 0; i < m; ++i)
    {
        g_ctx->line_buf[i] = g_ctx->line_buf[s + i];
        buf[i] = g_ctx->line_buf[i];
    }
    g_ctx->line_buf[m] = '\0';
    buf[m] = '\0';
    g_ctx->line_len = (uint16_t)m;
    return (int)m;
}

// 危险命令确认：脚本是构建期打包的可信输入，恒 true（设计方拍板）。
bool script_confirm(void* in_ctx, const char* cmd_name)
{
    (void)in_ctx;
    (void)cmd_name;
    return true;
}

// 切片整片倒到单端口（echo 用；UART / DBGCON）。
struct slice_dump_ctx { kshell_script_sink_t sink; };
void slice_dump_visit(const exec_log_record* r, void* ud)
{
    sink_record_body(static_cast<slice_dump_ctx*>(ud)->sink, r->level, r->body, r->len);
}

// 每条命令运行结束后：入仓（永不丢弃）+ 按 echo 镜像到一个端口。
void script_emit(void* out_ctx, const exec_log_slice* run)
{
    (void)out_ctx;
    const kshell_v2_stats st = kshell_v2::stats();

    // status 不改前端 ABI：用 stats 差分判 OK / FAIL / UNKNOWN。
    uint8_t status = (uint8_t)run_status_t::OK;
    if (st.unknown_commands > g_ctx->snap_unknown)
        status = (uint8_t)run_status_t::UNKNOWN;
    else if (st.commands_failed > g_ctx->snap_failed)
        status = (uint8_t)run_status_t::FAIL;

    run_desc d{};
    d.script_id = g_ctx->script_id;
    d.line_no   = g_ctx->line_no;
    d.cmd       = g_ctx->line_buf;
    d.cmd_len   = g_ctx->line_len;
    d.status    = status;
    d.risk      = 0;
    append_run(g_ctx->store, *run, d);

    switch (g_ctx->echo)
    {
        case kshell_script_sink_t::UART:
        case kshell_script_sink_t::DBGCON:
        {
            slice_dump_ctx c{ g_ctx->echo };
            run->for_each(slice_dump_visit, &c);
            break;
        }
        case kshell_script_sink_t::SCREEN:
            if (g_ctx->screen && g_ctx->screen->emit_one_run)
                g_ctx->screen->emit_one_run(g_ctx->screen->out_ctx, run);
            break;
        default:
            break;
    }

    g_ctx->snap_failed  = st.commands_failed;
    g_ctx->snap_unknown = st.unknown_commands;
}

// 插桩回调（核心在每轮 execute 之前调用一次）。
const char* script_position(void* in_ctx)
{
    (void)in_ctx;
    return build_position();
}

// ── §6.2 收尾审查 ──
struct review_ctx { kshell_script_sink_t sink; };
void review_visit(const rec_view& v, void* ud)
{
    sink_record_body(static_cast<review_ctx*>(ud)->sink, v.level, v.body, v.len);
}

// ── §7 收尾：DONE → review → log flush → finish==RESET 才 reset ──
void script_on_end(void* in_ctx)
{
    (void)in_ctx;
    g_ctx->in_epilogue = true;

    const kshell_v2_stats st = kshell_v2::stats();
    const log_counters& c = g_ctx->store.cnt;

    // ① ##SCRIPT_DONE##：CI 判据锚点，无条件走串口（不受 echo/review 旋钮影响）。
    {
        text_buf t{};
        t.n = 0;
        tb_puts(t, "##SCRIPT_DONE## path=");
        tb_puts(t, g_ctx->path ? g_ctx->path : "?");
        tb_puts(t, " status=");
        tb_puts(t, g_ctx->fatal ? "ABORT" : "OK");
        tb_puts(t, " lines=");      tb_dec(t, g_ctx->line_no);
        tb_puts(t, " cmds=");       tb_dec(t, st.commands_run);
        tb_puts(t, " failed=");     tb_dec(t, st.commands_failed);
        tb_puts(t, " unknown=");    tb_dec(t, st.unknown_commands);
        tb_puts(t, " parse_err=");  tb_dec(t, st.parse_errors);
        tb_puts(t, " out_records=");tb_dec(t, c.records_appended);
        tb_puts(t, " out_bytes=");  tb_dec(t, live_bytes(g_ctx->store));
        tb_puts(t, " evicted=");    tb_dec(t, c.runs_evicted);
        tb_finish(t);
        sink_puts_nl(kshell_script_sink_t::UART, t.b);
    }

    // ② 审查窗口（可选）：把内存仓整体倒到一个端口，再等一会儿。
    //    审查输出不重新入仓、不经过 echo 端口（避免二次污染）。
    const kshell_script_sink_t review = g_ctx->review;
    if (review != kshell_script_sink_t::NONE)
    {
        text_buf t{};
        t.n = 0;
        tb_puts(t, "=== script review: ");
        tb_puts(t, g_ctx->path ? g_ctx->path : "?");
        tb_puts(t, " lines=");   tb_dec(t, g_ctx->line_no);
        tb_puts(t, " records="); tb_dec(t, g_ctx->store.rec_count);
        tb_puts(t, " bytes=");   tb_dec(t, live_bytes(g_ctx->store));
        tb_puts(t, " evicted="); tb_dec(t, c.runs_evicted);
        tb_puts(t, " ===");
        tb_finish(t);
        sink_puts_nl(review, t.b);

        review_ctx rc{ review };
        for_each_record(g_ctx->store, review_visit, &rc);

        t.n = 0;
        tb_puts(t, "=== review end: finish in ");
        tb_dec(t, g_ctx->review_wait_ms);
        tb_puts(t, " ms ===");
        tb_finish(t);
        sink_puts_nl(review, t.b);

        if (g_ctx->review_wait_ms > 0)
            kthread_sleep_hres((miusecond_time_stamp_t)g_ctx->review_wait_ms * 1000);
    }

    // ③ 公共步骤：两种终局都先 log flush —— 最核心的是让日志落盘。
    //    （run_line 会走完整 execute → commit → emit，于是它自己也成为一条 run；
    //      这条 run 在审查之后才入仓，故不出现在上面的 review 里。）
    (void)kshell_v2::run_line("log flush");

    // ④ finish 只决定 flush 之后干什么。真机不允许 NONE（日志优先 → 强制 RESET）。
    kshell_script_finish_t fin = g_ctx->finish;
    if (fin == kshell_script_finish_t::NONE && g_env == ENV_BARE_METAL)
    {
        fin = kshell_script_finish_t::RESET;
        sink_puts_nl(kshell_script_sink_t::UART,
                     "[script] finish=NONE coerced to RESET (bare metal)");
    }
    if (fin == kshell_script_finish_t::RESET)
        (void)kshell_v2::run_line("reset");     // 永不返回（drain+commit+umount+复位）
}

// 空脚本判定：文件里是否存在"有效行"（去掉空白后非空、且不以 '#' 开头）。
// 设计方拍板（§8.1 第二步 B）：空脚本 = 这次启动不跑脚本，不是"跑一个零命令
// 脚本"。若按后者处理，真机会在 EOF 后 RESET → 重启循环。
bool script_has_effective_line(const uint8_t* p, const uint8_t* end)
{
    while (p < end)
    {
        const uint8_t* e = p;
        while (e < end && *e != '\n') ++e;

        const uint8_t* s = p;
        while (s < e && (*s == ' ' || *s == '\t' || *s == '\r')) ++s;
        if (s < e && *s != '#') return true;

        p = (e < end) ? (e + 1) : e;
    }
    return false;
}

// ════════════════════════════════════════════════════════════════
// §8 工厂
// ════════════════════════════════════════════════════════════════
}  // namespace

const kshell_v2_frontend* kshell_v2_script_frontend(void)
{
    static kshell_v2_frontend fe{};
    static int state = 0;        // 0=未造 1=就绪 2=失败（缓存，不再重试）
    if (state == 1) return &fe;
    if (state == 2) return nullptr;

    // ① 配置：路径为空 = 该前端不可用。默认 /scripts/boot.txt，有键则覆盖。
    //    路径要活到本次 boot 结束（g_ctx->path 持有），因此放模块私有静态缓冲
    //    （§4.4：模块私有缓存，不是中心化）。
    static char s_path[BOOT_CFG_PATH_STR_MAX + 1];
    {
        const char k_default[] = "/scripts/boot.txt";
        uint32_t i = 0;
        for (; k_default[i] != '\0' && i < BOOT_CFG_PATH_STR_MAX; ++i)
            s_path[i] = k_default[i];
        s_path[i] = '\0';
        knob_text(boot_cfg_view(), "kshell.script.path", s_path, sizeof(s_path));
    }
    const char* path = s_path;
    if (path[0] == '\0') { state = 2; return nullptr; }

    // ② B5.1：脚本从 VFS 根读取（B3 已把 initramfs 溶解进 tmpfs；不再访问
    //    原始 initramfs 资产，B4 才能安全归还镜像页）。
    vfs_view_t* view = vfs_kshell_view_acquire();
    if (view == nullptr) { state = 2; return nullptr; }

    file_t* f = nullptr;
    const int oret = vfs_open(view, nullptr, path, O_RDONLY, 0, &f);
    if (oret != 0 || f == nullptr)
    {
        if (f != nullptr) vfs_file_put(f);
        vfs_view_put(view);
        state = 2;
        return nullptr;
    }

    // ③ 只接受普通文件；大小取 inode 快照（vfs_fstat 内 i_lock 一次拷完）。
    //    空文件沿用旧语义：直接判不可用。
    sparrow_stat st{};
    if (vfs_fstat(f, &st) != 0 || !SPARROW_S_ISREG(st.st_mode) || st.st_size <= 0)
    {
        vfs_file_put(f);
        vfs_view_put(view);
        state = 2;
        return nullptr;
    }
    const uint64_t size = static_cast<uint64_t>(st.st_size);

    // ③b 脚本必须复制到内核拥有的 boot 生命周期缓冲（不能继续指向 VFS 页或
    //    initramfs；B4 会释放原镜像）。按 4 KiB 对齐走 FPA exact，
    //    page_state_t::kernel_pinned；成功路径活到本次 boot 结束，不释放。
    const uint64_t buf_bytes = align_up(size, 4096);
    phyaddr_t buf_pa = 0;
    {
        KURD_t kurd{};
        buf_pa = FreePagesAllocator::alloc(
            buf_bytes, BUDDY_ALLOC_EXACT, page_state_t::kernel_pinned, kurd);
        if (buf_pa == 0 || buf_pa == FreePagesAllocator::INVALID_ALLOC_BASE ||
            error_kurd(kurd))
        {
            vfs_file_put(f);
            vfs_view_put(view);
            state = 2;
            sink_puts_nl(kshell_script_sink_t::UART,
                         "[script] buffer alloc failed; SCRIPT frontend disabled (fallback: screen)");
            return nullptr;
        }
    }
    auto* script = reinterpret_cast<uint8_t*>(
        static_cast<uintptr_t>(PHYACC_VA(buf_pa)));
    uint64_t got = 0;
    while (got < size)
    {
        const int64_t n = vfs_read(f, script + got, size - got);
        if (n <= 0)
        {
            (void)FreePagesAllocator::free(buf_pa, buf_bytes, true);
            vfs_file_put(f);
            vfs_view_put(view);
            state = 2;
            return nullptr;
        }
        got += static_cast<uint64_t>(n);
    }
    vfs_file_put(f);
    vfs_view_put(view);

    // ③c 空脚本（只有注释 / 空行）= "本次启动不跑脚本"。工厂判不可用，让选择链
    //    落到 SCREEN —— 否则真机会跑完零条命令直接 RESET，变成重启循环。
    const auto* script_end = script + size;
    if (!script_has_effective_line(script, script_end))
    {
        (void)FreePagesAllocator::free(buf_pa, buf_bytes, true);
        state = 2;
        text_buf t{};
        t.n = 0;
        tb_puts(t, "[script] empty script ");
        tb_puts(t, path);
        tb_puts(t, "; SCRIPT frontend disabled (fallback: screen)");
        tb_finish(t);
        sink_puts_nl(kshell_script_sink_t::UART, t.b);
        return nullptr;
    }

    // ④ 脚本确认可用 → 才为本次会话分配唯一实例（约 340 KiB）。
    //    未选中该前端时一个字节都不占。分配点只在工厂首次成功路径上
    //    （state 缓存保证 state==1/2 都会短路，不会重复分配）。
    //    生命周期到本次 boot 结束：finish=RESET 直接复位，无回收窗口，不做 free。
    {
        KURD_t kurd{};
        const phyaddr_t pa = FreePagesAllocator::alloc(
            sizeof(script_ctx), BUDDY_ALLOC_EXACT, page_state_t::kernel_pinned, kurd);
        if (pa == 0 || pa == FreePagesAllocator::INVALID_ALLOC_BASE || error_kurd(kurd))
        {
            (void)FreePagesAllocator::free(buf_pa, buf_bytes, true);
            state = 2;
            sink_puts_nl(kshell_script_sink_t::UART,
                         "[script] ctx alloc failed; SCRIPT frontend disabled (fallback: screen)");
            return nullptr;
        }
        g_ctx = reinterpret_cast<script_ctx*>(
            static_cast<uintptr_t>(PHYACC_VA(pa)));
    }

    // 实例是标准布局 POD（数组 + 标量 + 裸指针，无构造函数/vptr），整块清零合法；
    // 不是"清零代替构造"。
    __builtin_memset(g_ctx, 0, sizeof(script_ctx));

    g_ctx->path          = path;
    g_ctx->base          = script;
    g_ctx->end           = g_ctx->base + size;
    g_ctx->cur           = g_ctx->base;
    g_ctx->line_no       = 0;
    g_ctx->started       = false;
    g_ctx->eof           = false;
    g_ctx->fatal         = false;
    g_ctx->in_epilogue   = false;
    // 同一路径在一个会话内只有一份实例：script_id 固定 1（boot 内唯一脚本）。
    g_ctx->script_id     = 1;
    g_ctx->line_len      = 0;
    g_ctx->snap_failed   = 0;
    g_ctx->snap_unknown  = 0;
    // 配置就地取值：默认 NONE/NONE/RESET，10 s 审查窗口，30 s 作业等待。
    // 一次工厂构造解析完即固化进 g_ctx；运行期每行命令只读 g_ctx，不再查 blob。
    {
        const blob_praser* const cfg = boot_cfg_view();
        static const char* const k_sinks[]  = { "NONE", "UART", "SCREEN", "DBGCON" };
        static const char* const k_finish[] = { "RESET", "NONE" };
        uint32_t sink = 0;       // 默认 NONE
        uint32_t fin  = 0;       // 默认 RESET
        int      rw   = 10000;   // 默认 10 s
        int      jw   = 30000;   // 默认 30 s

        (void)knob_token(cfg, "kshell.script.echo", k_sinks, 4, &sink);
        g_ctx->echo = (kshell_script_sink_t)sink;
        sink = 0;
        (void)knob_token(cfg, "kshell.script.review", k_sinks, 4, &sink);
        g_ctx->review = (kshell_script_sink_t)sink;
        (void)knob_token(cfg, "kshell.script.finish", k_finish, 2, &fin);
        g_ctx->finish = (kshell_script_finish_t)fin;
        (void)knob_int(cfg, "kshell.script.review_wait_ms", 0, 600000, &rw);
        g_ctx->review_wait_ms = (uint32_t)rw;
        (void)knob_int(cfg, "kshell.script.job_wait_ms", 0, 600000, &jw);
        g_ctx->job_wait_ms = (uint32_t)jw;
    }
    g_ctx->screen        = nullptr;

    // ⑤ 需要屏幕的端口：借 SCREEN 工厂（幂等；能力不济 → 该端口降级为不打印）。
    if (g_ctx->echo == kshell_script_sink_t::SCREEN ||
        g_ctx->review == kshell_script_sink_t::SCREEN)
    {
        g_ctx->screen = kshell_v2_screen_frontend();
        if (g_ctx->screen == nullptr)
        {
            if (g_ctx->echo == kshell_script_sink_t::SCREEN)
                g_ctx->echo = kshell_script_sink_t::NONE;
            if (g_ctx->review == kshell_script_sink_t::SCREEN)
                g_ctx->review = kshell_script_sink_t::NONE;
            sink_puts_nl(kshell_script_sink_t::UART,
                         "[script] screen frontend unavailable; SCREEN sink degraded to NONE");
        }
    }

    // ⑥ 组装（追加的两个可选回调也在末尾）。
    fe.in_ctx       = g_ctx;
    fe.get_line     = script_get_line;
    fe.confirm      = script_confirm;
    fe.out_ctx      = g_ctx;
    fe.emit_one_run = script_emit;
    fe.name         = "script";
    fe.position     = script_position;
    fe.on_end       = script_on_end;

    state = 1;
    return &fe;
}
