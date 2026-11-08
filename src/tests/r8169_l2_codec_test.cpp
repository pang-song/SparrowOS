/**
 * r8169_l2_codec_test.cpp —— L2 纯解码的宿主验收
 *
 * 被测：../include/arch/x86_64/core_hardwares/r8169/kernel/r8169_l2_codec.h
 *       （与 kernel.elf 同一份实现；纯函数，无内核依赖）
 *
 * 为什么值得单测：EtherType 字节序、VLAN 内层偏移、FNV-1a 的初值/质数、
 * 帧尾测试头的 8 B 布局——这四处错一位都不会当场炸，而是“分类错了 /
 * hash 对不上 / 对账键全空”这种事后才发作的形态。
 */
#include "arch/x86_64/core_hardwares/r8169/kernel/r8169_l2_codec.h"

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

void test_fnv()
{
    std::printf("[fnv1a32]\n");
    expect(l2_fnv1a32(nullptr, 0) == 0x811c9dc5u, "empty = offset basis");
    expect(l2_fnv1a32((const uint8_t*)"a", 1) == 0xe40c292cu, "'a'");
    expect(l2_fnv1a32((const uint8_t*)"hello", 5) == 0x4f9f2cabu, "'hello'");
}

void test_classify()
{
    std::printf("[classify]\n");
    uint8_t f[64] = {};
    // dst/src 随便填，EtherType 在 12..13 大端。
    auto set_type = [&](uint16_t t) {
        f[12] = (uint8_t)(t >> 8);
        f[13] = (uint8_t)t;
    };

    set_type(kEtherTypeIPv4);
    expect(l2_decode_frame(f, 60).cls == rx_l2_class::ipv4, "0x0800 -> ipv4");
    set_type(kEtherTypeIPv6);
    expect(l2_decode_frame(f, 60).cls == rx_l2_class::ipv6, "0x86DD -> ipv6");
    set_type(kEtherTypeARP);
    expect(l2_decode_frame(f, 60).cls == rx_l2_class::arp, "0x0806 -> arp");
    set_type(kEtherTypeSpDB);
    expect(l2_decode_frame(f, 60).cls == rx_l2_class::spdb, "0x88B5 -> spdb");
    set_type(0x1234);
    expect(l2_decode_frame(f, 60).cls == rx_l2_class::other, "0x1234 -> other");

    // 一层 VLAN：外层 0x8100 + TCI，内层 0x0800。
    f[12] = 0x81; f[13] = 0x00;
    f[14] = 0x00; f[15] = 0x64;   // TCI = 100
    f[16] = 0x08; f[17] = 0x00;
    const l2_decode v = l2_decode_frame(f, 64);
    expect(v.ethertype == kEtherTypeIPv4, "vlan inner ethertype");
    expect(v.vlan_tci == 0x0064, "vlan tci");
    expect(v.cls == rx_l2_class::ipv4, "vlan -> ipv4");

    // 长度不足 18：不读内层，按外层 0x8100 归 other。
    expect(l2_decode_frame(f, 14).cls == rx_l2_class::other,
           "short vlan frame stays other");

    // QinQ 只剥一层：0x88A8 -> 内层仍是 0x8100 -> other。
    f[12] = 0x88; f[13] = 0xA8;
    f[16] = 0x81; f[17] = 0x00;
    expect(l2_decode_frame(f, 64).cls == rx_l2_class::other,
           "qinq one layer -> other");
}

void test_test_tag()
{
    std::printf("[test_tag]\n");
    uint8_t f[64] = {};
    for (uint32_t i = 0; i < sizeof(f); ++i) f[i] = (uint8_t)i;

    // 尾部 8 B：RXT1 + run(LE 0x1234) + ordinal(LE 0x5678)
    f[56] = 'R'; f[57] = 'X'; f[58] = 'T'; f[59] = '1';
    f[60] = 0x34; f[61] = 0x12;
    f[62] = 0x78; f[63] = 0x56;

    l2_test_tag t = l2_parse_test_tag(f, 64);
    expect(t.present, "magic present");
    expect(t.run == 0x1234, "run little-endian");
    expect(t.ordinal == 0x5678, "ordinal little-endian");

    // 没有 magic
    f[56] = 'X';
    expect(!l2_parse_test_tag(f, 64).present, "wrong magic absent");

    // 太短（len < 22）不读
    f[10] = 'R'; f[11] = 'X'; f[12] = 'T'; f[13] = '1';
    expect(!l2_parse_test_tag(f, 21).present, "short frame absent");
}

}  // namespace

int main()
{
    test_fnv();
    test_classify();
    test_test_tag();

    if (g_fail == 0) {
        std::printf("PASS\n");
        return 0;
    }
    std::printf("FAIL: %d\n", g_fail);
    return 1;
}
