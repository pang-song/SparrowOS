// cpu_mask_util_test.cpp — 创建期 CPU 掩码 / kshell 参数语法宿主验收
//
// 被测（与 kernel.elf 同一份头）：
//   · ../include/user/cpu_mask.h      mask_valid / pick_cpu / pick_thread_launch_cpu
//   · ../include/user/cmd_arg_util.h   parse_hex_mask / token_equals
//
// 只依赖纯头文件，不链任何内核目标代码。

#include "user/cpu_mask.h"
#include "user/cmd_arg_util.h"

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
    check_u64(pick_run_cpu(0, 5, valid8), 5, "run mask=0 -> cur");

    /* 当前核在掩码内 → 当前核 */
    check_u64(pick_cpu(0x3full, 2, valid8), 2, "pick_cpu cur in mask");
    check_u64(pick_thread_launch_cpu(0x3full, 2, valid8), 2,
              "thread cur in mask");
    check_u64(pick_run_cpu(0x3full, 2, valid8), 2, "run cur in mask");

    /* 当前核不在掩码内 → 最低置位核 */
    check_u64(pick_cpu(0xc0ull, 2, valid8), 6, "pick_cpu cur out -> ctz");
    check_u64(pick_thread_launch_cpu(0x81ull, 0, valid8), 0,
              "thread cur=0 out? bit0 set -> 0");
    check_u64(pick_thread_launch_cpu(0x80ull, 0, valid8), 7,
              "thread 0x80 cur=0 -> CPU7");
    check_u64(pick_run_cpu(0x81ull, 3, valid8), 0, "run 0x81 cur=3 -> CPU0");
    check_u64(pick_run_cpu(1ull << 63, 1, ~0ull), 63, "64-cpu valid bit63");
}

static void test_hex()
{
    using namespace usys_cmd;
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

int main()
{
    test_mask();
    test_hex();

    if (g_fail == 0) {
        std::printf("pass=%d fail=0\n", g_pass);
        std::printf("##CPU_MASK_PASS##\n");
        return 0;
    }
    std::printf("pass=%d fail=%d\n", g_pass, g_fail);
    std::printf("##CPU_MASK_FAIL## %d check(s) failed\n", g_fail);
    return 1;
}
