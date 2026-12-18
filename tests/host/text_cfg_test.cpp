// text_cfg_test.cpp — 纯文本键值配置解析的宿主验收
//
// 被测：../boot_cfg_parser/text_cfg.cpp（与 init.elf / kernel.elf 同一份源）
// 目标：语法边界、错误码、行号、二分查找自洽、随机输入不越界。
#include "util/text_cfg.h"

#include <cstdio>
#include <cstring>
#include <cstdint>

static int g_fail = 0;
static int g_pass = 0;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (cond) { ++g_pass; }                                            \
        else {                                                             \
            ++g_fail;                                                      \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);    \
        }                                                                  \
    } while (0)

static uint32_t slen(const char* s) { return (uint32_t)std::strlen(s); }

static void test_basic()
{
    const char* src =
        "# 头注释\n"
        "\n"
        "log.uart = 1\n"
        "\tlog.gop=0\t\n"
        "kshell.frontend=1   # 行尾注释\n"
        "init.log.gop = 0\r\n";

    text_cfg_view v{};
    auto r = text_cfg_parse(src, slen(src), &v, false);
    CHECK(r.status == text_cfg_status::ok);
    CHECK(v.count == 4);

    const text_cfg_entry* e = text_cfg_find(&v, "log.uart", 8);
    CHECK(e != nullptr);
    CHECK(e && e->val_len == 1 && e->val[0] == '1');

    e = text_cfg_find(&v, "log.gop", 7);
    CHECK(e != nullptr);
    CHECK(e && e->val_len == 1 && e->val[0] == '0');

    e = text_cfg_find(&v, "kshell.frontend", 15);
    CHECK(e != nullptr);
    CHECK(e && e->val_len == 1 && e->val[0] == '1');

    // CRLF 的 '\r' 必须被剥掉
    e = text_cfg_find(&v, "init.log.gop", 12);
    CHECK(e != nullptr);
    CHECK(e && e->val_len == 1 && e->val[0] == '0');

    CHECK(text_cfg_find(&v, "nope", 4) == nullptr);
}

static void test_empty_and_comments()
{
    const char* src = "\n# only comments\n   \n\t\n";
    text_cfg_view v{};
    auto r = text_cfg_parse(src, slen(src), &v, false);
    CHECK(r.status == text_cfg_status::empty);
    CHECK(v.count == 0);

    r = text_cfg_parse("", 0, &v, false);
    CHECK(r.status == text_cfg_status::empty);

    r = text_cfg_parse(nullptr, 0, &v, false);
    CHECK(r.status == text_cfg_status::empty);
}

static void test_value_shapes()
{
    // 值里可以再出现 '='；空值合法（语义交给消费端）
    const char* src = "a=b=c\nempty=\nx=-\n";
    text_cfg_view v{};
    auto r = text_cfg_parse(src, slen(src), &v, false);
    CHECK(r.status == text_cfg_status::ok);
    CHECK(v.count == 3);

    const text_cfg_entry* e = text_cfg_find(&v, "a", 1);
    CHECK(e && e->val_len == 3 && e->val[0] == 'b' && e->val[2] == 'c');
    CHECK(text_cfg_find(&v, "empty", 5) && text_cfg_find(&v, "empty", 5)->val_len == 0);
    CHECK(text_cfg_find(&v, "x", 1) && text_cfg_find(&v, "x", 1)->val[0] == '-');
}

static void test_errors()
{
    text_cfg_view v{};

    auto r = text_cfg_parse("no_equal_line\n", slen("no_equal_line\n"), &v, false);
    CHECK(r.status == text_cfg_status::err_no_equal);
    CHECK(r.line == 1);

    r = text_cfg_parse("a=1\nb=2\nbad line\n", slen("a=1\nb=2\nbad line\n"), &v, false);
    CHECK(r.status == text_cfg_status::err_no_equal);
    CHECK(r.line == 3);

    r = text_cfg_parse("=1\n", 3, &v, false);
    CHECK(r.status == text_cfg_status::err_key_len);

    r = text_cfg_parse(" bad key = 1\n", 13, &v, false);   // key 含空格
    CHECK(r.status == text_cfg_status::err_charset);

    r = text_cfg_parse("k=1\nk=2\n", 8, &v, false);        // 重复键
    CHECK(r.status == text_cfg_status::err_dup);
    CHECK(r.line == 2);

    r = text_cfg_parse("b=2\na=1\n", 8, &v, true);         // 未排序
    CHECK(r.status == text_cfg_status::err_unsorted);
    CHECK(r.line == 2);

    r = text_cfg_parse("b=2\na=1\n", 8, &v, false);        // 源形态允许乱序
    CHECK(r.status == text_cfg_status::ok);
    CHECK(v.count == 2);

    // 值为非 ASCII（0xE4）
    const char bad[] = { 'k', '=', (char)0xE4, '\n' };
    r = text_cfg_parse(bad, sizeof(bad), &v, false);
    CHECK(r.status == text_cfg_status::err_charset);

    // key 超长
    {
        char buf[TEXT_CFG_MAX_KEY + 8];
        std::memset(buf, 'k', sizeof(buf));
        buf[TEXT_CFG_MAX_KEY + 1] = '=';
        buf[TEXT_CFG_MAX_KEY + 2] = '1';
        buf[TEXT_CFG_MAX_KEY + 3] = '\n';
        r = text_cfg_parse(buf, TEXT_CFG_MAX_KEY + 4, &v, false);
        CHECK(r.status == text_cfg_status::err_key_len);
    }

    // value 超长
    {
        static char buf[16 + TEXT_CFG_MAX_VAL + 8];
        std::memset(buf, 'v', sizeof(buf));
        buf[1] = '=';
        buf[TEXT_CFG_MAX_VAL + 3] = '\n';
        r = text_cfg_parse(buf, TEXT_CFG_MAX_VAL + 4, &v, false);
        CHECK(r.status == text_cfg_status::err_val_len);
    }

    // 文件超限
    {
        static char buf[TEXT_CFG_MAX_BYTES + 1];
        std::memset(buf, '#', sizeof(buf));
        r = text_cfg_parse(buf, sizeof(buf), &v, false);
        CHECK(r.status == text_cfg_status::err_too_large);
    }

    // 条目超限
    {
        static char buf[TEXT_CFG_MAX_ENTRIES * 8];
        uint32_t n = 0;
        for (uint32_t i = 0; i < TEXT_CFG_MAX_ENTRIES + 1; ++i) {
            const char name[4] = { 'k', (char)('a' + i / 26), (char)('a' + i % 26), '\n' };
            buf[n++] = name[0];
            buf[n++] = name[1];
            buf[n++] = name[2];
            buf[n++] = '=';
            buf[n++] = '1';
            buf[n++] = '\n';
        }
        r = text_cfg_parse(buf, n, &v, false);
        CHECK(r.status == text_cfg_status::err_too_many);
    }
}

static void test_types()
{
    const char* src = "u=18446744073709551615\nover=18446744073709551616\n"
                      "neg=-1\nb0=0\nb1=1\nb2=2\nsp= 1 \n";
    text_cfg_view v{};
    auto r = text_cfg_parse(src, slen(src), &v, false);
    CHECK(r.status == text_cfg_status::ok);

    uint64_t u = 0;
    CHECK(text_cfg_u64(text_cfg_find(&v, "u", 1), &u) && u == 0xFFFFFFFFFFFFFFFFull);
    CHECK(!text_cfg_u64(text_cfg_find(&v, "over", 4), &u));
    CHECK(!text_cfg_u64(text_cfg_find(&v, "neg", 3), &u));

    bool b = true;
    CHECK(text_cfg_bool01(text_cfg_find(&v, "b0", 2), &b) && b == false);
    CHECK(text_cfg_bool01(text_cfg_find(&v, "b1", 2), &b) && b == true);
    CHECK(!text_cfg_bool01(text_cfg_find(&v, "b2", 2), &b));
    CHECK(text_cfg_bool01(text_cfg_find(&v, "sp", 2), &b) && b == true);  // 首尾空白已剥
}

static void test_sorted_find()
{
    // 打包形态样例（升序）
    const char* src =
        "init.leave_with_log=1\n"
        "init.log.gop=0\n"
        "kshell.frontend=1\n"
        "log.gop=1\n"
        "log.uart=1\n";
    text_cfg_view v{};
    auto r = text_cfg_parse(src, slen(src), &v, true);
    CHECK(r.status == text_cfg_status::ok);
    CHECK(v.count == 5);

    static const char* keys[] = {
        "init.leave_with_log", "init.log.gop", "kshell.frontend",
        "log.gop", "log.uart",
    };
    for (const char* k : keys) {
        CHECK(text_cfg_find(&v, k, slen(k)) != nullptr);
    }
    CHECK(text_cfg_find(&v, "log.gopx", 8) == nullptr);
    CHECK(text_cfg_find(&v, "log.go", 6) == nullptr);
    CHECK(text_cfg_find(&v, "log", 3) == nullptr);
}

// 随机变异：只要求"不越界、不自相矛盾"。
//   1) 任何 status 下，count 都不得超过上限；
//   2) ok + require_sorted 时，每条记录都必须能被二分查回自己；
//   3) 记录指针必须落在输入缓冲区内。
static void test_mutation()
{
    char base[] = "alpha=1\nbeta=22\ncharlie=333\ndelta=4444\n";
    const uint32_t base_n = (uint32_t)std::strlen(base);
    uint32_t state = 0x12345678u;

    for (uint32_t iter = 0; iter < 30000; ++iter) {
        char buf[64];
        std::memcpy(buf, base, base_n);
        uint32_t n = base_n;

        state ^= state << 13; state ^= state >> 17; state ^= state << 5;
        const uint32_t muts = state % 4;
        for (uint32_t m = 0; m < muts; ++m) {
            state ^= state << 13; state ^= state >> 17; state ^= state << 5;
            const uint32_t at = state % n;
            const char c = (char)(state >> 8);
            switch (state % 3) {
                case 0: buf[at] = c; break;
                case 1: buf[at] = '='; break;
                default: buf[at] = '\n'; break;
            }
        }
        state ^= state << 13; state ^= state >> 17; state ^= state << 5;
        n = 1 + (state % n);

        text_cfg_view v{};
        auto r = text_cfg_parse(buf, n, &v, true);
        CHECK(v.count <= TEXT_CFG_MAX_ENTRIES);
        if (r.status != text_cfg_status::ok && r.status != text_cfg_status::empty) {
            continue;
        }
        for (uint16_t i = 0; i < v.count; ++i) {
            const text_cfg_entry& e = v.entries[i];
            CHECK(e.key >= buf && e.key + e.key_len <= buf + n);
            CHECK(e.val >= buf && e.val + e.val_len <= buf + n);
            const text_cfg_entry* hit = text_cfg_find(&v, e.key, e.key_len);
            CHECK(hit == &e);
        }
    }
}

int main()
{
    test_basic();
    test_empty_and_comments();
    test_value_shapes();
    test_errors();
    test_types();
    test_sorted_find();
    test_mutation();

    std::printf("text_cfg_test: pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
