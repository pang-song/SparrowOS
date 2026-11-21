// ════════════════════════════════════════════════════════════════
// kshell_v2_ci.cpp — kshell_v2「魔法断点 + gdb」前端实现（宿主 CI / LLM 自动测试）
//
// 见 include/util/kshell_v2_ci.h 的协议说明。本 TU 只做三件事：
//   · 共享信箱实例（.bss）+ 地址导出；
//   · 魔法断点锚点（host 下断点的符号）；
//   · 前端三回调：get_line（含断点同步）/ emit_one_run（整片序列化）。
//
// 依赖：exec_log_slice（for_each 只读遍历）、kshell_v2_frontend（ABI）。
// 无锁、无 STL、无 I/O。
// ════════════════════════════════════════════════════════════════
#include "shell/kshell_v2_ci.h"
#include "log/exec_log_slice.h"   // exec_log_slice / exec_log_record / klog::level
#include "arch/x86_64/port_io.h"  // outb（端口 I/O，自带 "memory" clobber）

// ── 共享信箱实例（.bss；零初始化）──
extern "C" {
kshell_v2_ci_mailbox g_kshell_v2_ci_mailbox = {};
}

extern "C" const void* kshell_v2_ci_mailbox_addr(void)
{
    return &g_kshell_v2_ci_mailbox;
}

// 魔法断点：outb(0xDB,0x80) → 打过补丁的 QEMU vm_stop；host 在此读输出 / 写请求。
static inline void ci_halt()
{
    outb(KSHELL_CI_MAGIC_BYTE, KSHELL_CI_MAGIC_PORT);
}

// ════════════════════════════════════════════════════════════════
// 输入端口：取一行（含魔法断点同步）
// ════════════════════════════════════════════════════════════════
static int ci_get_line(void* ctx, char* buf, size_t cap)
{
    (void)ctx;
    kshell_v2_ci_mailbox* mb = &g_kshell_v2_ci_mailbox;

    mb->req_kind = KSHELL_CI_REQ_INPUT;   // 告诉 host：这次要的是普通命令行
    ci_halt();                            // ← 断点：host 读输出 / 写命令

    if (mb->in_abort) { mb->in_abort = 0; return -1; }   // 请求终止会话
    if (!mb->in_ready) return 0;                          // host 未给输入（应避免空转停点）

    size_t n = 0;
    while (n + 1 < cap && mb->in_line[n]) { buf[n] = mb->in_line[n]; ++n; }
    buf[n] = '\0';
    mb->in_ready = 0;
    return (int)n;
}

// ════════════════════════════════════════════════════════════════
// 危险命令确认：req_kind=CONFIRM 让 host 明确知道"这是 yes/no 问询"，而不是下一条命令。
//   host 把 "yes"/"no" 写进 in_line；此处判首词是否为 yes。
// ════════════════════════════════════════════════════════════════
static bool ci_confirm(void* ctx, const char* cmd_name)
{
    (void)ctx;
    (void)cmd_name;   // 提问文案已由核心 emit 入档
    kshell_v2_ci_mailbox* mb = &g_kshell_v2_ci_mailbox;

    mb->req_kind = KSHELL_CI_REQ_CONFIRM;
    ci_halt();

    if (mb->in_abort) { mb->in_abort = 0; return false; }
    if (!mb->in_ready) return false;   // 无回答 → 视为拒绝

    const char* s = mb->in_line;
    mb->in_ready = 0;
    return (s[0] == 'y' || s[0] == 'Y') && (s[1] == 'e' || s[1] == 'E')
        && (s[2] == 's' || s[2] == 'S');
}

// ════════════════════════════════════════════════════════════════
// 输出端口：把一次命令运行的整片切片序列化进 out_area（文本行，AI 友好）
//   格式：每条记录一行 —— "[LEVEL] body\n"；out_count/out_bytes 给 host 定界。
// ════════════════════════════════════════════════════════════════
namespace
{
struct ser_ctx { char* dst; size_t cap; size_t off; };
inline void ser_put(ser_ctx* c, char ch) { if (c->off + 1 < c->cap) c->dst[c->off++] = ch; }

const char* level_tag(uint8_t lv)
{
    switch (lv)
    {
        case klog::level::NOTICE:  return "NOTICE";
        case klog::level::WARNING: return "WARN";
        case klog::level::ERROR:   return "ERROR";
        case klog::level::FATAL:   return "FATAL";
        default:                   return "INFO";
    }
}

void ser_visit(const exec_log_record* rec, void* ud)
{
    ser_ctx* c = static_cast<ser_ctx*>(ud);
    const char* tag = level_tag(rec->level);
    ser_put(c, '[');
    for (const char* p = tag; *p; ++p) ser_put(c, *p);
    ser_put(c, ']'); ser_put(c, ' ');
    for (uint16_t i = 0; i < rec->len; ++i) ser_put(c, rec->body[i]);
    ser_put(c, '\n');
}
}  // namespace

static void ci_emit_one_run(void* ctx, const exec_log_slice* run)
{
    (void)ctx;
    kshell_v2_ci_mailbox* mb = &g_kshell_v2_ci_mailbox;

    mb->out_ready = 0;                                    // 先失效，防 host 读到半截
    ser_ctx sc{ mb->out_area, sizeof(mb->out_area), 0 };
    run->for_each(ser_visit, &sc);

    mb->out_bytes = (uint32_t)sc.off;
    mb->out_count = (uint32_t)run->record_count();
    mb->out_ready = 1;                                    // 就绪：host 在【下次断点】读走
}

// ════════════════════════════════════════════════════════════════
// 前端工厂
// ════════════════════════════════════════════════════════════════
const kshell_v2_frontend* kshell_v2_ci_frontend(void)
{
    static const kshell_v2_frontend fe = {
        /* in_ctx       */ nullptr,
        /* get_line     */ &ci_get_line,
        /* confirm      */ &ci_confirm,
        /* out_ctx      */ nullptr,
        /* emit_one_run */ &ci_emit_one_run,
        /* name         */ "ci-magicbp-gdb",
    };
    return &fe;
}
