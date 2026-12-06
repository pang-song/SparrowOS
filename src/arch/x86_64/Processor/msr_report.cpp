// ════════════════════════════════════════════════════════════════════
// msr_report.cpp — 每逻辑核的电源类 MSR 快照（boot.cfg 旋钮控制）
//
// 背景与用法见 include/arch/x86_64/msr_report.h 的头注释。
// 这里只强调三条实现纪律：
//   ① 一条 MSR 一行：读未实现的 MSR = #GP = panic，最后一行就是证据；
//   ② 只读 CPUID 明确存在的 MSR（门禁不满足打印 gate=off）；
//   ③ 不做任何写 —— 这份代码的定位是"取证"，改行为必须另立一笔。
// ════════════════════════════════════════════════════════════════════
#include "arch/x86_64/msr_report.h"

#include <stdint.h>
#include "arch/x86_64/cpuid_intel.h"     // cpuid / rdmsr / fast_get_processor_id
#include "log/init_printk.h"             // init_printk（环 + UART，AP 可调用）

namespace
{

// 门禁位：来自 SDM 的 CPUID 枚举，不是猜的。
//   CPUID.06H:ECX[3] = ENERGY_PERF_BIAS 支持 ⇒ 1B0H 存在
//   CPUID.06H:EAX[7] = HWP 基线 ⇒ 770H / 774H 存在
enum : uint8_t {
    GATE_NONE = 0,
    GATE_HWP  = 1,   // 需要 CPUID.06H:EAX[7]
    GATE_EPB  = 2,   // 需要 CPUID.06H:ECX[3]
};

struct msr_probe
{
    uint16_t    addr;
    const char* name;
    uint8_t     gate;
};

// 顺序刻意固定：崩溃时"最后一个成功打印的 addr"就是定位依据，
// 所以新增项一律追加在末尾，不插队、不重排。
constexpr msr_probe kProbes[] = {
    // 排序原则：**最可能炸的放最后**。0x1FC / 0x1B0 已在本机验证可读；
    // 0x198/0x199 是 Table 2-2 的建筑级 MSR；0x770/0x774 有 CPUID 门禁；
    // 0x0E2 是型号相关且无法用 CPUID 枚举 —— 万一它 #GP，前面几行已经把
    // "这是哪个核、已经读到哪" 留在环里了。
    { 0x1FC, "MSR_POWER_CTL",          GATE_NONE },
    { 0x198, "IA32_PERF_STATUS",       GATE_NONE },
    { 0x199, "IA32_PERF_CTL",          GATE_NONE },
    { 0x1B0, "IA32_ENERGY_PERF_BIAS",  GATE_EPB  },
    { 0x770, "IA32_PM_ENABLE",         GATE_HWP  },
    { 0x774, "IA32_HWP_REQUEST",       GATE_HWP  },
    { 0x0E2, "PKG_CST_CONFIG_CONTROL", GATE_NONE },
};
constexpr uint32_t kProbeCount = sizeof(kProbes) / sizeof(kProbes[0]);

} // namespace

void msr_report_emit(const char* role)
{
    // CPUID.06H 一次取全：EAX[7] = HWP，ECX[3] = EPB。
    uint32_t eax = 6, ebx = 0, ecx = 0, edx = 0;
    cpuid(&eax, &ebx, &ecx, &edx);
    const bool has_hwp = (eax & (1u << 7)) != 0;
    const bool has_epb = (ecx & (1u << 3)) != 0;

    const uint32_t cpu    = fast_get_processor_id();
    const uint32_t apicid = fast_get_x2apic_id();

    // 核头一行：即使第一条 MSR 就炸，也知道是谁、在什么角色下炸的。
    init_printk("[msr] ---- cpu=%u apic=0x%x role=%s ----",
                (unsigned)cpu, (unsigned)apicid, role ? role : "?");

    // HWP 的两级门禁（2026-12-07 实机教训，见文件头）：
    //   · CPUID.06H:EAX[7] 只说明"这颗硅片有 HWP 这套机制"；
    //   · IA32_HWP_REQUEST(774H) 的存在还要求**本核的 HWP 已经被打开**
    //     （IA32_PM_ENABLE[0]=1）。本机实测：CPUID 说有、PM_ENABLE=0，
    //     此时读 774H 直接 #GP —— 只查 CPUID 是不够的。
    //   Linux 的判据同构：intel_pstate_hwp_is_enabled() = rdmsr(MSR_PM_ENABLE) & 1。
    bool hwp_on = false;

    for (uint32_t i = 0; i < kProbeCount; ++i) {
        const msr_probe& p = kProbes[i];

        if (p.gate == GATE_HWP && !has_hwp) {
            init_printk("[msr] cpu=%u %03x=gate_off (%s, cpuid_hwp=0)",
                        (unsigned)cpu, (unsigned)p.addr, p.name);
            continue;
        }
        if (p.gate == GATE_EPB && !has_epb) {
            init_printk("[msr] cpu=%u %03x=gate_off (%s, cpuid_epb=0)",
                        (unsigned)cpu, (unsigned)p.addr, p.name);
            continue;
        }
        // 774H 必须排在 770H 之后（表里就是这么排的），hwp_on 由 770H 的
        // 实读值给出 —— 不靠 CPUID 猜"打开没打开"。
        if (p.addr == 0x774 && !hwp_on) {
            init_printk("[msr] cpu=%u %03x=gate_off (%s, hwp_disabled)",
                        (unsigned)cpu, (unsigned)p.addr, p.name);
            continue;
        }

        const uint64_t v = rdmsr(p.addr);
        if (p.addr == 0x770) hwp_on = (v & 1ULL) != 0;
        init_printk("[msr] cpu=%u %03x=0x%016llx (%s)",
                    (unsigned)cpu, (unsigned)p.addr,
                    (unsigned long long)v, p.name);
    }
}
