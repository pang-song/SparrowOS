/*
 * userland/0.1/apps/ustring_selftest/main.cpp —— 字符串/内存原语用户态自检
 *
 * 设计依据：Docs/SparrowOS_user_call/userland_runtime_wheels_draft.md §5.1。
 * 判绿：输出 USTRING_SELFTEST_OK 且 exit=0；失败打印前若干条并 exit=1。
 */

#include "user_runtime.h"
#include "user_string.h"
#include "user_printf.h"

namespace {

int g_fail = 0;
int g_printed = 0;

void fail(const char* what, int line)
{
    ++g_fail;
    if (g_printed < 20) {
        ++g_printed;
        ueprintf("[ustring_selftest] FAIL %s (line %d)\n", what, line);
    }
}

#define CHECK(cond) do { if (!(cond)) fail(#cond, __LINE__); } while (0)

int cmp_int(const void* a, const void* b)
{
    int x = 0, y = 0;
    memcpy(&x, a, sizeof(int));
    memcpy(&y, b, sizeof(int));
    return (x > y) - (x < y);
}

int cmp_str(const void* a, const void* b)
{
    const char* const* pa = (const char* const*)a;
    const char* const* pb = (const char* const*)b;
    return strcmp(*pa, *pb);
}

void test_mem()
{
    unsigned char a[32], b[32];
    for (unsigned long i = 0; i < sizeof(a); ++i)
        a[i] = (unsigned char)(i + 1);
    memset(b, 0xAA, sizeof(b));
    CHECK(memset(b, 0x5A, 0) == b);
    CHECK(b[0] == 0xAA);
    CHECK(memcpy(b, a, 16) == b);
    CHECK(memcmp(b, a, 16) == 0);
    CHECK(b[16] == 0xAA);
    CHECK(memcmp(a, b, 17) != 0);
    CHECK(memchr(a, 7, 32) == a + 6);
    CHECK(memchr(a, 0x55, 32) == nullptr);
    CHECK(memchr(a, 1, 0) == nullptr);

    /* 重叠 memmove：后向与前向。 */
    unsigned char m[16];
    for (unsigned long i = 0; i < 16; ++i)
        m[i] = (unsigned char)i;
    CHECK(memmove(m + 4, m, 8) == m + 4);
    for (unsigned long i = 0; i < 8; ++i)
        CHECK(m[4 + i] == i);
    for (unsigned long i = 0; i < 16; ++i)
        m[i] = (unsigned char)(15 - i);
    CHECK(memmove(m, m + 4, 8) == m);
    for (unsigned long i = 0; i < 8; ++i)
        CHECK(m[i] == (unsigned char)(15 - (4 + i)));

    /* 未对齐访问。 */
    memcpy(b + 1, a + 3, 9);
    CHECK(memcmp(b + 1, a + 3, 9) == 0);
}

void test_str()
{
    char buf[64];
    CHECK(strlen("") == 0);
    CHECK(strlen("hello") == 5);
    CHECK(strnlen("hello", 3) == 3);
    CHECK(strnlen("hello", 10) == 5);
    CHECK(strcmp("abc", "abc") == 0);
    CHECK(strcmp("abc", "abd") < 0);
    CHECK(strcmp("abd", "abc") > 0);
    CHECK(strncmp("abcdef", "abcxyz", 3) == 0);
    CHECK(strncmp("abcdef", "abcxyz", 4) < 0);
    CHECK(strncmp("abc", "abc", 0) == 0);

    CHECK(strcpy(buf, "hello") == buf);
    CHECK(strcmp(buf, "hello") == 0);
    CHECK(strncpy(buf, "xy", 5) == buf);
    CHECK(buf[0] == 'x' && buf[1] == 'y' && buf[2] == 0 && buf[3] == 0 && buf[4] == 0);
    CHECK(strcpy(buf, "ab") == buf);
    CHECK(strcat(buf, "cd") == buf);
    CHECK(strcmp(buf, "abcd") == 0);
    CHECK(strncat(buf, "efgh", 2) == buf);
    CHECK(strcmp(buf, "abcdef") == 0);

    CHECK(strchr("abcabc", 'b') != nullptr && *strchr("abcabc", 'b') == 'b');
    CHECK(strchr("abc", 'z') == nullptr);
    CHECK(strchr("abc", '\0') != nullptr && *strchr("abc", '\0') == '\0');
    CHECK(strrchr("abcabc", 'b') != nullptr && *strrchr("abcabc", 'b') == 'b');
    {
        const char* s = "abcabc";
        const char* r = strrchr(s, 'b');
        CHECK(r == s + 4);
    }
    CHECK(strstr("hello world", "world") != nullptr);
    CHECK(*strstr("hello world", "world") == 'w');
    CHECK(strstr("hello", "xyz") == nullptr);
    CHECK(strstr("hello", "") != nullptr && *strstr("hello", "") == 'h');
    CHECK(strspn("aaabbc", "ab") == 5);
    CHECK(strcspn("hello,world", ",") == 5);
}

void test_num()
{
    char* end = nullptr;
    CHECK(strtol("  -42xyz", &end, 10) == -42);
    CHECK(end != nullptr && strcmp(end, "xyz") == 0);
    CHECK(strtol("0x1f", nullptr, 0) == 31);
    CHECK(strtol("077", nullptr, 0) == 63);
    CHECK(strtol("101", nullptr, 2) == 5);
    CHECK(strtol("Z", nullptr, 36) == 35);
    CHECK(strtol("nope", &end, 10) == 0);
    CHECK(end != nullptr && strcmp(end, "nope") == 0);
    CHECK(strtol("", &end, 10) == 0);
    CHECK(strtol("9223372036854775807", nullptr, 10) == 0x7fffffffffffffffL);
    CHECK(strtol("-9223372036854775808", nullptr, 10) == -0x7fffffffffffffffL - 1);
    CHECK(strtol("9223372036854775808", nullptr, 10) == 0x7fffffffffffffffL);
    CHECK(strtol("-9223372036854775809", nullptr, 10) == -0x7fffffffffffffffL - 1);
    CHECK(strtol("999999999999999999999999999999", nullptr, 10) == 0x7fffffffffffffffL);

    CHECK(strtoul("4294967295", nullptr, 10) == 4294967295UL);
    CHECK(strtoul("-1", nullptr, 10) == ~0UL);
    CHECK(strtoul("999999999999999999999999999999", nullptr, 10) == ~0UL);
    CHECK(strtoull("18446744073709551615", nullptr, 10) == 18446744073709551615ULL);
    CHECK(strtoull("18446744073709551616", nullptr, 10) == ~0ULL);
    CHECK(atoi("-123") == -123);
    CHECK(atoi("  +45") == 45);
    CHECK(atoi("junk") == 0);
}

void test_sort()
{
    int a[] = {5, -1, 3, 3, 9, 0, 7, 2, 8, 4, 6, 1};
    const unsigned long n = sizeof(a) / sizeof(a[0]);
    qsort(a, n, sizeof(int), cmp_int);
    for (unsigned long i = 0; i + 1 < n; ++i)
        CHECK(a[i] <= a[i + 1]);
    CHECK(a[0] == -1 && a[n - 1] == 9);
    int key = 7;
    int* f = (int*)bsearch(&key, a, n, sizeof(int), cmp_int);
    CHECK(f != nullptr && *f == 7);
    key = 99;
    CHECK(bsearch(&key, a, n, sizeof(int), cmp_int) == nullptr);

    const char* s[] = { "pear", "apple", "banana", "cherry", "apple" };
    qsort(s, 5, sizeof(char*), cmp_str);
    CHECK(strcmp(s[0], "apple") == 0);
    CHECK(strcmp(s[1], "apple") == 0);
    CHECK(strcmp(s[2], "banana") == 0);
    CHECK(strcmp(s[3], "cherry") == 0);
    CHECK(strcmp(s[4], "pear") == 0);
    const char* skey = "cherry";
    const char** sf = (const char**)bsearch(&skey, s, 5, sizeof(char*), cmp_str);
    CHECK(sf != nullptr && strcmp(*sf, "cherry") == 0);

    /* qsort 边界：0/1 个元素不崩。 */
    qsort(a, 0, sizeof(int), cmp_int);
    qsort(a, 1, sizeof(int), cmp_int);
}

}  // namespace

int main(int, char**)
{
    test_mem();
    test_str();
    test_num();
    test_sort();
    if (g_fail != 0) {
        ueprintf("[ustring_selftest] FAILED failures=%d\n", g_fail);
        user_exit(1);
    }
    uprintf("[ustring_selftest] USTRING_SELFTEST_OK\n");
    user_exit(0);
}
