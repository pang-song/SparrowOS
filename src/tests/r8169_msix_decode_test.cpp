/**
 * r8169_msix_decode_test.cpp —— MSI-X cap 解码的宿主验收
 *
 * 被测：../arch/x86_64/core_hardwares/r8169/kernel/r8169_msix_decode.cpp
 *       （与 kernel.elf 同一份源码；纯函数，无内核依赖）
 *
 * 为什么值得单测：`table_offset` 低 3 位是 BIR、`table_size` 是 N-1、
 * `next` 要 `& 0xFC` —— 这三处错一位都不会当场炸，而是"表映射到错的 BAR"
 * 这种后来才发作的形态。
 *
 * 真机真值不在这里（CONSTITUTION §7.8）：需要时传一个 `lspci -xxx` 风格的
 * 文件路径作 argv[1]，例如
 *   ./r8169_msix_decode_test \
 *     ../../../real_mechain_test/data/r8169_msix_cfgspace_lpvice_0000-03-00.0.txt
 */
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_msix_decode.h"

#include <cstdio>
#include <cstring>

using namespace r8169::kernel;

namespace {

int g_fail = 0;

void expect(bool cond, const char* what)
{
    if (!cond) {
        std::printf("  FAIL: %s\n", what);
        ++g_fail;
    }
}

struct cfg256 {
    uint8_t b[256]{};

    void put8(uint16_t off, uint8_t v) { b[off] = v; }
    void put16(uint16_t off, uint16_t v)
    {
        b[off] = (uint8_t)v;
        b[off + 1] = (uint8_t)(v >> 8);
    }
    void put32(uint16_t off, uint32_t v)
    {
        b[off] = (uint8_t)v;
        b[off + 1] = (uint8_t)(v >> 8);
        b[off + 2] = (uint8_t)(v >> 16);
        b[off + 3] = (uint8_t)(v >> 24);
    }

    /// Status.CapList 置位 + CapPtr 指向 first_cap
    void with_caplist(uint8_t first_cap)
    {
        put16(0x06, 0x0010);
        put8(0x34, first_cap);
    }

    /// 在 off 处放一个 MSI-X cap，next 指向 next_cap
    void put_msix(uint16_t off, uint16_t ctrl, uint32_t table, uint32_t pba,
                  uint8_t next_cap)
    {
        put8((uint16_t)off, kPciCapIdMsix);
        put8((uint16_t)(off + 1), next_cap);
        put16((uint16_t)(off + 2), ctrl);
        put32((uint16_t)(off + 4), table);
        put32((uint16_t)(off + 8), pba);
    }
};

void test_basic_layout()
{
    std::printf("basic layout (4 vectors, BIR4/off0 + PBA off 0x800)\n");
    cfg256 c;
    c.with_caplist(0x40);
    c.put8(0x40, 0x01);              // PM cap
    c.put8(0x41, 0x50);
    c.put_msix(0x50, 0x8003, 0x00000004, 0x00000804, 0x00);

    msix_layout L{};
    expect(msix_decode(c.b, sizeof(c.b), &L) == msix_decode_status::ok, "status ok");
    expect(L.present, "present");
    expect(L.cap_offset == 0x50, "cap_offset");
    expect(L.vectors == 4, "vectors == table_size+1");
    expect(L.enabled, "enable bit");
    expect(!L.function_masked, "function mask clear");
    expect(L.table_bir == 4, "table BIR");
    expect(L.table_offset == 0, "table offset");
    expect(L.pba_bir == 4, "pba BIR");
    expect(L.pba_offset == 0x800, "pba offset");
    expect(L.hops == 2, "hops");
}

void test_low_bits_are_bir_not_offset()
{
    std::printf("table offset 0x...F: low 3 bits must be BIR, not offset\n");
    cfg256 c;
    c.with_caplist(0x40);
    c.put_msix(0x40, 0x8000, 0x0000000F, 0x0000080F, 0x00);

    msix_layout L{};
    expect(msix_decode(c.b, sizeof(c.b), &L) == msix_decode_status::ok, "status ok");
    expect(L.table_bir == 7, "BIR = 0b111");
    expect(L.table_offset == 0x8, "offset = value & ~7");
    expect(L.pba_bir == 7, "pba BIR");
    expect(L.pba_offset == 0x808, "pba offset");
}

void test_single_vector()
{
    std::printf("table_size=0 -> exactly 1 vector\n");
    cfg256 c;
    c.with_caplist(0x40);
    c.put_msix(0x40, 0x8000, 0x20, 0x820, 0x00);

    msix_layout L{};
    expect(msix_decode(c.b, sizeof(c.b), &L) == msix_decode_status::ok, "status ok");
    expect(L.vectors == 1, "vectors == 1");
    expect(L.table_offset == 0x20, "table offset");
    expect(L.pba_offset == 0x820, "pba offset");
}

void test_no_cap_list()
{
    std::printf("Status.CapList=0 -> no_cap_list\n");
    cfg256 c;
    c.put16(0x06, 0x0000);
    c.put8(0x34, 0x40);
    c.put_msix(0x40, 0x8000, 0, 0, 0x00);

    msix_layout L{};
    expect(msix_decode(c.b, sizeof(c.b), &L) == msix_decode_status::no_cap_list,
           "status no_cap_list");
    expect(!L.present, "not present");
}

void test_not_found()
{
    std::printf("chain without MSI-X -> not_found\n");
    cfg256 c;
    c.with_caplist(0x40);
    c.put8(0x40, 0x05);              // MSI
    c.put8(0x41, 0x50);
    c.put8(0x50, 0x01);              // PM
    c.put8(0x51, 0x00);

    msix_layout L{};
    expect(msix_decode(c.b, sizeof(c.b), &L) == msix_decode_status::not_found,
           "status not_found");
    expect(!L.present, "not present");
}

void test_cap_pointer_low_bits_reserved()
{
    std::printf("CapPtr = 0x42: low 2 bits are reserved -> masked to 0x40\n");
    cfg256 c;
    c.put16(0x06, 0x0010);
    c.put8(0x34, 0x42);
    c.put_msix(0x40, 0x8000, 0, 0, 0x00);

    msix_layout L{};
    expect(msix_decode(c.b, sizeof(c.b), &L) == msix_decode_status::ok, "status ok");
    expect(L.present, "present at 0x40 after masking");
    expect(L.cap_offset == 0x40, "cap_offset == 0x40");
}

void test_cap_below_header()
{
    std::printf("CapPtr = 0x30 (< 0x40) -> bad_chain\n");
    cfg256 c;
    c.put16(0x06, 0x0010);
    c.put8(0x34, 0x30);
    c.b[0x30] = kPciCapIdMsix;

    msix_layout L{};
    expect(msix_decode(c.b, sizeof(c.b), &L) == msix_decode_status::bad_chain,
           "status bad_chain");
}

void test_cap_cycle()
{
    std::printf("cap pointing at itself -> bad_chain (no infinite loop)\n");
    cfg256 c;
    c.with_caplist(0x40);
    c.put8(0x40, 0x01);
    c.put8(0x41, 0x40);              // next == self

    msix_layout L{};
    expect(msix_decode(c.b, sizeof(c.b), &L) == msix_decode_status::bad_chain,
           "status bad_chain");
}

void test_truncated_cap_body()
{
    std::printf("MSI-X cap body past len -> bad_chain\n");
    cfg256 c;
    c.with_caplist(0x40);
    c.put8(0x40, kPciCapIdMsix);
    c.put8(0x41, 0x00);
    c.put16(0x42, 0x8000);

    msix_layout L{};
    // 只给到 0x48：cap 需要 12 字节（0x40..0x4b）
    expect(msix_decode(c.b, 0x48, &L) == msix_decode_status::bad_chain,
           "status bad_chain");
}

void test_null_and_short()
{
    std::printf("nullptr / short buffer -> empty_input\n");
    msix_layout L{};
    expect(msix_decode(nullptr, 256, &L) == msix_decode_status::empty_input,
           "nullptr");
    cfg256 c;
    expect(msix_decode(c.b, 0x20, &L) == msix_decode_status::empty_input,
           "len < 0x40");
}

/// 可选：解析 `lspci -xxx` 风格的真机配置空间文件（`#` 注释、行首偏移）。
void test_real_dump(const char* path)
{
    std::printf("real dump: %s\n", path);
    std::FILE* f = std::fopen(path, "rb");
    if (f == nullptr) {
        std::printf("  FAIL: cannot open\n");
        ++g_fail;
        return;
    }

    uint8_t buf[256];
    std::memset(buf, 0, sizeof(buf));
    char line[512];
    uint32_t seen = 0;
    while (std::fgets(line, sizeof(line), f) != nullptr) {
        if (line[0] == '#' || line[0] == '\n') continue;
        unsigned off = 0;
        if (std::sscanf(line, "%x:", &off) != 1) continue;
        if (off >= 256) continue;

        const char* p = std::strchr(line, ':');
        if (p == nullptr) continue;
        ++p;
        for (int i = 0; i < 16; ++i) {
            unsigned byte = 0;
            while (*p == ' ' || *p == '\t') ++p;
            if (*p == '\0' || *p == '\n') break;
            if (std::sscanf(p, "%x", &byte) != 1) break;
            if (off + (unsigned)i < 256) buf[off + i] = (uint8_t)byte;
            ++seen;
            while (*p != '\0' && *p != '\n' && *p != ' ' && *p != '\t') ++p;
        }
    }
    std::fclose(f);

    if (seen < 256) {
        std::printf("  FAIL: parsed only %u bytes\n", seen);
        ++g_fail;
        return;
    }

    msix_layout L{};
    expect(msix_decode(buf, sizeof(buf), &L) == msix_decode_status::ok, "status ok");
    expect(L.present, "present");
    std::printf("  cap=0x%02x ctrl=0x%04x vectors=%u enable=%u fmask=%u "
                "table(bir=%u,off=0x%x) pba(bir=%u,off=0x%x)\n",
                (unsigned)L.cap_offset, (unsigned)L.ctrl, (unsigned)L.vectors,
                L.enabled ? 1u : 0u, L.function_masked ? 1u : 0u,
                (unsigned)L.table_bir, (unsigned)L.table_offset,
                (unsigned)L.pba_bir, (unsigned)L.pba_offset);
    // 这颗芯片的形态（BAR4 / off 0 / PBA 0x800）是硬件事实，不是编出来的。
    expect(L.table_offset == 0, "real: table offset 0");
    expect(L.pba_offset == 0x800, "real: pba offset 0x800");
    expect(L.vectors == 4, "real: 4 vectors");
}

}  // namespace

int main(int argc, char** argv)
{
    test_basic_layout();
    test_low_bits_are_bir_not_offset();
    test_single_vector();
    test_no_cap_list();
    test_not_found();
    test_cap_pointer_low_bits_reserved();
    test_cap_below_header();
    test_cap_cycle();
    test_truncated_cap_body();
    test_null_and_short();

    if (argc > 1)
        test_real_dump(argv[1]);
    else
        std::printf("(no dump path given — skipped real-dump case)\n");

    if (g_fail != 0) {
        std::printf("r8169_msix_decode_test: FAIL (%d)\n", g_fail);
        return 1;
    }
    std::printf("r8169_msix_decode_test: PASS\n");
    return 0;
}
