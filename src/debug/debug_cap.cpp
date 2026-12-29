// ════════════════════════════════════════════════════════════════
// debug_cap.cpp — 调试桥能力探测实现（只读能力端口 0x0F8，32-bit 位图）
//
// 见 include/arch/x86_64/abi/debug_cap.h。
// 只读端口、无副作用；结果缓存，任意上下文可调（不取锁 —— 单次缓存探测）。
// ════════════════════════════════════════════════════════════════
#include "abi/base_types.h"
#include "arch/x86_64/abi/debug_cap.h"
#include "arch/x86_64/port_io.h"   // inl（本树自带，带 "memory" clobber）

namespace
{
debug_cap_t g_cap    = { false, 0 };
bool        g_probed = false;
}

const debug_cap_t& debug_cap_probe()
{
    if (!g_probed)
    {
        const u32 v = (u32)inl(DEBUG_CAP_PORT);   // 无设备 → 0xFFFFFFFF（全 1）

        g_cap.raw = v;
        // 有效 ⟺ bit0 == 0（≙ 非全 1）。全 1 = 无设备。
        g_cap.present = ((v & DEBUG_CAP_PRESENT_BIT) == 0) && (v != DEBUG_CAP_ABSENT);

        g_probed = true;
    }
    return g_cap;
}

bool debug_cap_magicbp_supported()
{
    const debug_cap_t& c = debug_cap_probe();
    return c.present && ((c.raw & DEBUG_CAP_F_MAGICBP) != 0);
}
