/*
 * userland/0.0/apps/stack_probe/stack_probe.cpp —— 验收件一号
 *
 * 验收目标（Docs/SparrowOS_user_call/kshell_archipelago_multiproc_draft.md
 * §10.5 / §11.4）：
 *   读取内核交付的 Linux x86_64 初始栈，打印 argc / argv / envp / rsp%16
 *   以及核心 auxv 项（AT_PHDR/AT_PHENT/AT_PHNUM/AT_PAGESZ/AT_ENTRY/
 *   AT_RANDOM/AT_EXECFN/AT_PLATFORM），供 TCG 串口判读。
 *
 * 输入来自 runtime.cpp 在 _start 对齐栈之前保存的 `uabi_initial_rsp`。
 * 输出通道：write(1, ...) 写入本进程的 /stdout.<tid>.txt，由 kshell
 * `wait` / `logs` dump 到串口。
 *
 * 退出码：0 = 全部必需项存在且 rsp%16==0；1 = 写 stdout 失败；
 *         2 = 初始栈契约缺项 / rsp 未 16 对齐。
 */

#include "user_runtime.h"

using u64 = unsigned long;

enum : int
{
    EXIT_OK      = 0,
    EXIT_WRITE   = 1,
    EXIT_BADSTACK = 2,
};

namespace {

char   g_buf[512];
unsigned g_len = 0;
bool   g_write_ok = true;

bool flush_buf()
{
    if (!g_write_ok) { g_len = 0; return false; }
    unsigned sent = 0;
    while (sent < g_len) {
        const long n = user_write(1, g_buf + sent, (unsigned long)(g_len - sent));
        if (n <= 0) { g_write_ok = false; break; }
        sent += (unsigned)n;
    }
    g_len = 0;
    return g_write_ok;
}

void putc(char c)
{
    if (g_len + 1 >= sizeof(g_buf)) flush_buf();
    g_buf[g_len++] = c;
}

void puts(const char* s)
{
    if (s == nullptr) return;
    while (*s != '\0') putc(*s++);
}

void put_dec(u64 v)
{
    if (v == 0) { putc('0'); return; }
    char tmp[24];
    unsigned n = 0;
    while (v != 0 && n < sizeof(tmp)) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n > 0) putc(tmp[--n]);
}

void put_hex(u64 v)
{
    static const char digits[] = "0123456789abcdef";
    puts("0x");
    if (v == 0) { putc('0'); return; }
    char tmp[20];
    unsigned n = 0;
    while (v != 0 && n < sizeof(tmp)) {
        tmp[n++] = digits[v & 0xFu];
        v >>= 4;
    }
    while (n > 0) putc(tmp[--n]);
}

void put_aux_hex(const char* name, bool found, u64 v)
{
    puts(name);
    putc('=');
    if (found) put_hex(v);
    else puts("MISSING");
}

void put_aux_dec(const char* name, bool found, u64 v)
{
    puts(name);
    putc('=');
    if (found) put_dec(v);
    else puts("MISSING");
}

}  // namespace

extern "C" void user_main()
{
    const u64 rsp = uabi_initial_rsp;
    const u64* words = (const u64*)rsp;
    const u64 argc = words[0];
    const char* const* argv = (const char* const*)(words + 1);
    const char* const* envp = argv + argc + 1;

    const char* const* ep = envp;
    while (*ep != nullptr) ++ep;
    const u64* aux = (const u64*)(ep + 1);

    bool have_phdr = false, have_phent = false, have_phnum = false;
    bool have_pagesz = false, have_entry = false, have_random = false;
    bool have_execfn = false, have_platform = false;
    u64 phdr = 0, phent = 0, phnum = 0, pagesz = 0, entry = 0;
    u64 random = 0, execfn = 0, platform = 0;

    for (const u64* a = aux; a[0] != 0; a += 2) {
        switch (a[0]) {
        case 3:  have_phdr = true; phdr = a[1]; break;          /* AT_PHDR */
        case 4:  have_phent = true; phent = a[1]; break;        /* AT_PHENT */
        case 5:  have_phnum = true; phnum = a[1]; break;        /* AT_PHNUM */
        case 6:  have_pagesz = true; pagesz = a[1]; break;      /* AT_PAGESZ */
        case 9:  have_entry = true; entry = a[1]; break;        /* AT_ENTRY */
        case 15: have_platform = true; platform = a[1]; break;  /* AT_PLATFORM */
        case 25: have_random = true; random = a[1]; break;      /* AT_RANDOM */
        case 31: have_execfn = true; execfn = a[1]; break;      /* AT_EXECFN */
        default: break;
        }
    }

    puts("argc=");
    put_dec(argc);
    puts(" argv=[");
    for (u64 i = 0; i < argc; ++i) {
        if (i != 0) putc(' ');
        puts(argv[i]);
    }
    puts("] envp=[");
    bool first_env = true;
    for (const char* const* e = envp; *e != nullptr; ++e) {
        if (!first_env) putc(' ');
        first_env = false;
        puts(*e);
    }
    puts("] rsp16=");
    put_dec(rsp & 15u);
    puts(" auxv[");
    put_aux_hex("AT_PHDR", have_phdr, phdr);
    putc(' ');
    put_aux_dec("AT_PHENT", have_phent, phent);
    putc(' ');
    put_aux_dec("AT_PHNUM", have_phnum, phnum);
    putc(' ');
    put_aux_dec("AT_PAGESZ", have_pagesz, pagesz);
    putc(' ');
    put_aux_hex("AT_ENTRY", have_entry, entry);
    putc(' ');
    put_aux_hex("AT_RANDOM", have_random, random);
    putc(' ');
    put_aux_hex("AT_EXECFN", have_execfn, execfn);
    putc(' ');
    put_aux_hex("AT_PLATFORM", have_platform, platform);
    puts("]\n");
    flush_buf();

    if (!g_write_ok) user_exit(EXIT_WRITE);
    const bool ok = (rsp & 15u) == 0 && have_phdr && have_phent &&
                    have_phnum && have_pagesz && have_entry && have_random &&
                    have_execfn && have_platform;
    user_exit(ok ? EXIT_OK : EXIT_BADSTACK);
}
