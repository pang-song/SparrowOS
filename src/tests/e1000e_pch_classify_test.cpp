/**
 * e1000e_pch_classify_test.cpp — 宿主单测：PCH 家族判定 + 关键契约常量
 *
 * 为什么值得单独测：
 *   device id → `pch_generation` 的映射决定 init/shutdown 走哪条生命周期。
 *   把 0x550b 误判成 generic，真机就只会做“软静默”，什么问题都看不出来；
 *   把 82574L 误判成 pch，QEMU TCG 会去碰不存在的 PHY。这条映射必须在
 *   宿主上就能钉死，而不是等真机冒烟才发现。
 *
 * 编译：不依赖 init.elf 的 mmu/HPET；只链 controller 与 pch_bringup 两个 TU。
 */
#include <cstdio>

#include "init/core_hardwares/e1000e/e1000e_controller.h"

namespace {

struct case_t {
    uint16_t       id;
    e1000e::pch_generation want;
    const char*    name;
};

} // namespace

int main()
{
    using e1000e::pch_generation;

    const case_t cases[] = {
        {0x153A, pch_generation::lpt, "PCH_LPT_I217_LM"},
        {0x155A, pch_generation::lpt, "PCH_LPTLP_I218_LM"},
        {0x15BD, pch_generation::cnp, "PCH_CNP_I219_LM6"},
        {0x15DF, pch_generation::cnp, "PCH_ICP_I219_LM8"},
        {0x0D53, pch_generation::spt, "PCH_CMP_I219_LM12"},
        {0x15FB, pch_generation::tgp, "PCH_TGP_I219_LM13"},
        {0x1A1E, pch_generation::adp, "PCH_ADP_I219_LM16"},
        {0x0DC7, pch_generation::adp, "PCH_RPL_I219_LM22"},
        {0x550B, pch_generation::mtp, "PCH_MTP_I219_V18 (PSLaptop)"},
        {0x550E, pch_generation::mtp, "PCH_LNP_I219_LM20"},
        {0x57A0, pch_generation::mtp, "PCH_ARL_I219_LM24"},
        {0x57B3, pch_generation::ptp, "PCH_PTP_I219_LM25"},
        // non-PCH e1000e：必须落到 generic（最小路径）
        {0x105E, pch_generation::none, "82571EB_COPPER"},
        {0x10D3, pch_generation::none, "82574L (QEMU e1000e)"},
        {0x150C, pch_generation::none, "82583V"},
        {0x10BA, pch_generation::none, "80003ES2LAN_COPPER_SPT"},
    };

    int failed = 0;
    for (const case_t& c : cases) {
        const pch_generation got = e1000e::classify_pch_generation(c.id);
        if (got != c.want) {
            std::printf("FAIL %-32s id=0x%04x got=%u want=%u\n",
                        c.name, c.id,
                        static_cast<unsigned>(got),
                        static_cast<unsigned>(c.want));
            ++failed;
        } else {
            std::printf("ok   %-32s id=0x%04x gen=%u\n",
                        c.name, c.id, static_cast<unsigned>(got));
        }
    }

    // 契约常量抽检：任何一条偏移/位被改错，这里先炸，不等到真机。
    static_assert(e1000e::defs::MII_BMCR == 0x00, "MII_BMCR");
    static_assert(e1000e::defs::MII_ADVERTISE == 0x04, "MII_ADVERTISE");
    static_assert(e1000e::defs::BMCR_ANENABLE == 0x1000, "BMCR_ANENABLE");
    static_assert(e1000e::defs::BMSR_LSTATUS == 0x0004, "BMSR_LSTATUS");
    static_assert(e1000e::defs::ADVERTISE_10HALF == 0x0020, "ADVERTISE_10HALF");
    static_assert(e1000e::defs::ADVERTISE_1000FULL == 0x0200, "ADVERTISE_1000FULL");
    static_assert(e1000e::defs::HV_OEM_BITS == e1000e::defs::PHY_REG(768, 25),
                  "HV_OEM_BITS page/reg encoding");
    static_assert(e1000e::defs::FWSM_ULP_CFG_DONE == 0x00000400, "ULP_CFG_DONE");
    static_assert(e1000e::defs::ICH_FWSM_RSPCIPHY == 0x00000040, "RSPCIPHY");
    static_assert(e1000e::defs::FEXTNVM12_PHYPD_CTRL_P1 == 0x00800000, "K1 P1");

    if (failed != 0) {
        std::printf("e1000e pch classify: FAIL (%d cases)\n", failed);
        return 1;
    }
    std::printf("e1000e pch classify: PASS (%zu cases + static_asserts)\n",
                sizeof(cases) / sizeof(cases[0]));
    return 0;
}
