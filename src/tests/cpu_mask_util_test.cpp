// cpu_mask_util_test.cpp — 创建期 CPU 掩码 / uexec 参数语法宿主验收
//
// 被测（与 kernel.elf 同一份头）：
//   · ../include/user/cpu_mask.h      mask_valid / pick_cpu / pick_thread_launch_cpu
//   · ../include/user/uexec_args.h    parse_hex_mask / parse_args
//
// 只依赖纯头文件，不链任何内核目标代码。

#include "user/cpu_mask.h"
#include "user/uexec_args.h"

#include <cstdio>

static int g_fail = 0;
static int g_pass = 0;

static void check(bool ok, const char* what)
{
    if (ok) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("##CPU_MASK_FAIL## %s\n", what);
    }
}

static void check_u64(uint64_t got, uint64_t want, const char* what)
{
    if (got == want) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("##CPU_MASK_FAIL## %s: got=0x%llx want=0x%llx\n", what,
                    (unsigned long long)got, (unsigned long long)want);
    }
}

static void test_mask()
{
    using namespace usys_aff;
    const uint64_t valid8 = 0xffull;

    check(mask_valid(0, valid8), "mask_valid(0)");
    check(mask_valid(0x3full, valid8), "mask_valid(0x3f)");
    check(!mask_valid(0x100ull, valid8), "mask_valid rejects bit 8");
    check(!mask_valid(1ull << 63, valid8), "mask_valid rejects bit 63");
    check(mask_valid(~0ull, ~0ull), "mask_valid all when 64 cpus");

    /* mask=0：pick_cpu 沿用 cur；thread 落点固定 CPU0 */
    check_u64(pick_cpu(0, 5, valid8), 5, "pick_cpu mask=0 -> cur");
    check_u64(pick_thread_launch_cpu(0, 5, valid8), 0,
              "thread mask=0 -> CPU0 (legacy)");
    check_u64(pick_uexec_cpu(0, 5, valid8), 5, "uexec mask=0 -> cur");

    /* 当前核在掩码内 → 当前核 */
    check_u64(pick_cpu(0x3full, 2, valid8), 2, "pick_cpu cur in mask");
    check_u64(pick_thread_launch_cpu(0x3full, 2, valid8), 2,
              "thread cur in mask");
    check_u64(pick_uexec_cpu(0x3full, 2, valid8), 2, "uexec cur in mask");

    /* 当前核不在掩码内 → 最低置位核 */
    check_u64(pick_cpu(0xc0ull, 2, valid8), 6, "pick_cpu cur out -> ctz");
    check_u64(pick_thread_launch_cpu(0x81ull, 0, valid8), 0,
              "thread cur=0 out? bit0 set -> 0");
    check_u64(pick_thread_launch_cpu(0x80ull, 0, valid8), 7,
              "thread 0x80 cur=0 -> CPU7");
    check_u64(pick_uexec_cpu(0x81ull, 3, valid8), 0, "uexec 0x81 cur=3 -> CPU0");
    check_u64(pick_uexec_cpu(1ull << 63, 1, ~0ull), 63, "64-cpu valid bit63");
}

static void test_hex()
{
    using namespace usys_uexec;
    uint64_t v = 0;

    check(parse_hex_mask("0x3f", 4, &v) && v == 0x3full, "parse 0x3f");
    check(parse_hex_mask("0X3F", 4, &v) && v == 0x3full, "parse 0X3F");
    check(parse_hex_mask("0x0", 3, &v) && v == 0, "parse 0x0");
    check(parse_hex_mask("0xffffffffffffffff", 18, &v) && v == ~0ull,
          "parse 64-bit max");
    check(parse_hex_mask("0x0000000000000001", 18, &v) && v == 1,
          "parse 16 digits with leading zeros");

    check(!parse_hex_mask("3f", 2, &v), "reject bare 3f");
    check(!parse_hex_mask("0x", 2, &v), "reject 0x empty");
    check(!parse_hex_mask("0x1g", 4, &v), "reject invalid digit");
    check(!parse_hex_mask(" 0x1", 4, &v), "reject leading space");
    check(!parse_hex_mask("0x10000000000000000", 19, &v), "reject >64 bits");
    check(!parse_hex_mask(nullptr, 0, &v), "reject null");
    check(!parse_hex_mask("0", 1, &v), "reject single 0");
}

static void test_uexec_args()
{
    using namespace usys_uexec;
    auto tv = [](const char* s) -> token_view {
        size_t n = 0;
        while (s[n] != '\0') ++n;
        return token_view{s, n};
    };
    parsed_args p{};

    // 旧形式：path timeout
    {
        const token_view a[] = { tv("/tests/x"), tv("5000") };
        check(parse_args(a, 2, &p), "args legacy ok");
        check(p.path_index == 0 && p.timeout_index == 1 && p.mt_cpu_mask == 0,
              "args legacy fields");
    }
    // 后置 flag
    {
        const token_view a[] = { tv("/tests/x"), tv("5000"),
                                 tv("--mt_cpu_mask"), tv("0x3f") };
        check(parse_args(a, 4, &p), "args trailing flag ok");
        check(p.path_index == 0 && p.timeout_index == 1 &&
              p.mt_cpu_mask == 0x3full, "args trailing fields");
    }
    // 前置 flag
    {
        const token_view a[] = { tv("--mt_cpu_mask"), tv("0X81"),
                                 tv("/tests/x"), tv("5000") };
        check(parse_args(a, 4, &p), "args leading flag ok");
        check(p.path_index == 2 && p.timeout_index == 3 &&
              p.mt_cpu_mask == 0x81ull, "args leading fields");
    }
    // 中间 flag
    {
        const token_view a[] = { tv("/tests/x"), tv("--mt_cpu_mask"), tv("0x0"),
                                 tv("5000") };
        check(parse_args(a, 4, &p), "args middle flag ok");
        check(p.mt_cpu_mask == 0 && p.path_index == 0 && p.timeout_index == 3,
              "args middle fields");
    }
    // 负例
    {
        const token_view a[] = { tv("/tests/x"), tv("5000"),
                                 tv("--mt_cpu_mask"), tv("3f") };
        check(!parse_args(a, 4, &p), "args reject bare hex");
    }
    {
        const token_view a[] = { tv("/tests/x"), tv("5000"),
                                 tv("--mt_cpu_mask"), tv("0x1"),
                                 tv("--mt_cpu_mask"), tv("0x2") };
        check(!parse_args(a, 6, &p), "args reject duplicate flag");
    }
    {
        const token_view a[] = { tv("/tests/x"), tv("5000"), tv("--bogus") };
        check(!parse_args(a, 3, &p), "args reject unknown --");
    }
    {
        const token_view a[] = { tv("/tests/x"), tv("5000"),
                                 tv("--mt_cpu_mask") };
        check(!parse_args(a, 3, &p), "args reject missing mask value");
    }
    {
        const token_view a[] = { tv("/tests/x"), tv("5000"), tv("6000") };
        check(!parse_args(a, 3, &p), "args reject extra positional");
    }
    {
        const token_view a[] = { tv("/tests/x") };
        check(!parse_args(a, 1, &p), "args reject missing timeout");
    }
    {
        const token_view a[] = { tv("/tests/x"), tv("5000"), tv("--") };
        check(!parse_args(a, 3, &p), "args reject bare --");
    }
}

int main()
{
    test_mask();
    test_hex();
    test_uexec_args();

    if (g_fail == 0) {
        std::printf("pass=%d fail=0\n", g_pass);
        std::printf("##CPU_MASK_PASS##\n");
        return 0;
    }
    std::printf("pass=%d fail=%d\n", g_pass, g_fail);
    std::printf("##CPU_MASK_FAIL## %d check(s) failed\n", g_fail);
    return 1;
}
