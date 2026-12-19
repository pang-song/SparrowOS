#include "arch/x86_64/intel_processor_trace.h"
#include "util/OS_utils.h"            // rdmsr, wrmsr_func
#include "arch/x86_64/cpuid_intel.h"  // fast_get_processor_id
#include "arch/x86_64/mem_init.h"     // logical_processor_count
#include "exec_env_detect.h"          // g_env, ENV_TCG
#include "abi/os_error_definitions.h"
#include "memory/memory_base.h"
#include "memory/all_pages_arr.h"
#include "memory/FreePagesAllocator.h" // get_total_budget_bytes / get_free_bytes
#include "memory/AddresSpace.h"
#include "boot/boot_cfg.h"            // knob_int / boot_cfg_view
#include "boot/boot_cfg_view.h"
#include "log/init_printk.h"          // 启动期日志（单 BSP 窗口）
#include "init/init_fatal.h"          // boot 阶段收尸
#include "abi/src_loc.h"              // SRC_LOC()

// ─────────────────────────────────────────────────────────────────────
// 所有函数只操作全局数组中当前 CPU 自己的槽位, 不跨核, 不加锁.
//
// 分工（为什么不在这里做「逐核探测」）：
//   CPUID.07H/14H 描述的是「处理器能力」，同一封装内不会出现「有的核完全没
//   有 PT」——本机实测 22 个逻辑核全部报告 PT，唯一差异是 14H.00H:ECX[31]
//   （P 核 RIP / E 核 LIP），而 64 位下 CS base 恒 0，两者数值不可分辨。
//   所以由 BSP 一次探测、落成一个位，代表全体处理器；逐核探测省不出任何
//   东西，却要在 AP bring-up 高峰期额外读一次 CPUID。
// ─────────────────────────────────────────────────────────────────────

pt_blackbox* global_pt_blackboxes;
uint32_t     g_pt_blackbox_count;
uint8_t      g_pt_capable;

namespace {

// BSP 探测结果里我们真正要用的那几个子能力。
struct pt_caps_t {
    bool     cfg_psb    = false;  // 14H.00H:EBX[1]：PSBFreq / CYCEn 可写
    bool     mtc        = false;  // 14H.00H:EBX[3]：MTCEn / MTCFreq 可写
    uint32_t mtc_bitmap = 0;      // 14H.01H:EAX[31:16]
    uint32_t psb_bitmap = 0;      // 14H.01H:EBX[31:16]
};
pt_caps_t g_caps;

inline void cpuid_raw(uint32_t leaf, uint32_t sub,
                      uint32_t& a, uint32_t& b, uint32_t& c, uint32_t& d)
{
    a = leaf;
    c = sub;
    asm volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
}

// 频率类字段是「编码位图」而不是数值区间：先取首选编码，不支持则退到最低
// 支持的那一档。写不支持的编码是 #GP（Table 36-12 的 Behavior 列）。
uint8_t pick_encoding(uint32_t bitmap16, uint8_t preferred)
{
    if (bitmap16 & (1u << preferred)) return preferred;
    for (uint8_t i = 0; i < 16; ++i)
        if (bitmap16 & (1u << i)) return i;
    return 0;
}

uint8_t log2_of(uint32_t v)
{
    uint8_t n = 0;
    while ((1u << n) < v) ++n;
    return n;
}

}  // namespace

// ── 能力探测（BSP，一次）────────────────────────────────────────────
bool pt_probe_bsp_capability()
{
    g_pt_capable = 0;

    // 虚拟化层可以只暴露 CPUID.14H 而不实现 RTIT MSR —— 本项目的 KVM 档用
    // `-cpu host`，正是这种形态：CPUID 说有 PT，WRMSR 却 #GP（不是静默失败）。
    // PT 的价值在真机竞态取证，虚拟档位一律不启用；要开也只改这一行。
    if (g_env != ENV_BARE_METAL) return false;

    uint32_t a = 0, b = 0, c = 0, d = 0;

    cpuid_raw(0, 0, a, b, c, d);
    const uint32_t max_leaf = a;
    if (max_leaf < 0x14) return false;

    // §36.3.1：PT 存在性 = CPUID.07H.00H:EBX[25]
    cpuid_raw(7, 0, a, b, c, d);
    if (((b >> 25) & 1u) == 0) return false;

    cpuid_raw(0x14, 0, a, b, c, d);
    const uint32_t max_sl = a;
    const uint32_t ebx0   = b;
    const uint32_t ecx0   = c;
    if (max_sl < 1) return false;   // 没有 14H.01H 就没有频率位图

    // 至少要能输出到内存：ToPA 或 单区间，二者必须有一个。
    if (((ecx0 >> 0) & 1u) == 0 && ((ecx0 >> 2) & 1u) == 0) return false;

    g_caps.cfg_psb = ((ebx0 >> 1) & 1u) != 0;
    g_caps.mtc     = ((ebx0 >> 3) & 1u) != 0;

    cpuid_raw(0x14, 1, a, b, c, d);
    g_caps.mtc_bitmap = (a >> 16) & 0xFFFFu;
    g_caps.psb_bitmap = (b >> 16) & 0xFFFFu;

    g_pt_capable = 1;
    return true;
}

// ── 单槽：准备（分配环形缓冲）────────────────────────────────────────
KURD_t prepare_blackbox(pt_blackbox* bb, uint32_t ring_bytes)
{
    if (!bb || ring_bytes < PT_RING_BASE_BYTES)
        return set_result_fail_and_error_level(empty_kurd);

    // 幂等: 已经 prepared 或 running 都是"已就绪"
    if (bb->state != pt_blackbox_state::not_prepared)
        return KURD_t(result_code::SUCCESS, 0,
                      module_code::HARDWARE_DEBUG, 0, 0,
                      level_code::INFO, err_domain::ARCH);

    // 单区间输出要求「大小 2 的幂 + 基址按大小对齐」（§36.2.7.1）。
    // __wrapped_pgs_valloc 的 alignment_log2 保证物理连续且按 2^align 对齐。
    const uint32_t pages      = ring_bytes >> 12;
    const uint8_t  align_log2 = log2_of(ring_bytes);

    void* va = nullptr;
    int alloc_rc = __wrapped_pgs_valloc(&va, pages,
                                        page_state_t::kernel_pinned, align_log2,
                                        "pt_blackbox");
    if (alloc_rc < 0 || va == nullptr) {
        int rc = alloc_rc < 0 ? alloc_rc : -ENOMEM;
        return KURD_t(result_code::FAIL, static_cast<uint16_t>(-rc),
                      module_code::HARDWARE_DEBUG, 0, 0,
                      level_code::ERROR, err_domain::ARCH);
    }

    phyaddr_t pa = 0;
    int trans_rc = KspacePageTable::v_to_phyaddrtraslation(
        reinterpret_cast<vaddr_t>(va), pa);
    if (trans_rc < 0) {
        return KURD_t(result_code::FAIL, static_cast<uint16_t>(-trans_rc),
                      module_code::HARDWARE_DEBUG, 0, 0,
                      level_code::ERROR, err_domain::ARCH);
    }

    bb->ring_interval.vpn    = reinterpret_cast<vaddr_t>(va) >> 12;
    bb->ring_interval.ppn    = pa >> 12;
    bb->ring_interval.npages = pages;
    bb->ring_interval.access = {};  // 默认权限

    bb->ctl           = 0;
    bb->tail_offset   = 0;
    bb->verify_status = 0;
    bb->state         = pt_blackbox_state::prepared;

    return KURD_t(result_code::SUCCESS, 0,
                  module_code::HARDWARE_DEBUG, 0, 0,
                  level_code::INFO, err_domain::ARCH);
}

// ── 单槽：回收 ───────────────────────────────────────────────────────
KURD_t recycle_blackbox(pt_blackbox* bb)
{
    if (!bb)
        return set_result_fail_and_error_level(empty_kurd);

    if (bb->state == pt_blackbox_state::not_prepared)
        return KURD_t(result_code::SUCCESS, 0,
                      module_code::HARDWARE_DEBUG, 0, 0,
                      level_code::INFO, err_domain::ARCH);

    if (bb->state == pt_blackbox_state::running)
        return set_result_fail_and_error_level(empty_kurd);

    uint64_t npages = bb->ring_interval.npages;
    void* vbase = reinterpret_cast<void*>(bb->ring_interval.vbase());

    int fr = __wrapped_pgs_vfree(vbase, npages);
    if (fr < 0) {
        return KURD_t(result_code::FAIL, static_cast<uint16_t>(-fr),
                      module_code::HARDWARE_DEBUG, 0, 0,
                      level_code::ERROR, err_domain::ARCH);
    }

    bb->ring_interval = {};
    bb->ctl           = 0;
    bb->tail_offset   = 0;
    bb->verify_status = 0;
    bb->state         = pt_blackbox_state::not_prepared;

    return KURD_t(result_code::SUCCESS, 0,
                  module_code::HARDWARE_DEBUG, 0, 0,
                  level_code::INFO, err_domain::ARCH);
}

// ── 单槽：使能 ───────────────────────────────────────────────────────
void enable_blackbox(pt_blackbox* bb)
{
    if (!bb || !pt_capable() || bb->state != pt_blackbox_state::prepared)
        return;

    const uint32_t buf_size = bb->ring_interval.byte_cnt();
    const uint64_t pbase    = bb->ring_interval.pbase();
    const uint32_t mask     = pt_output_mask_from_size(buf_size);

    wrmsr_func(pt_msr::OUTPUT_BASE, pbase);
    wrmsr_func(pt_msr::OUTPUT_MASK_PTRS, static_cast<uint64_t>(mask));

    // TraceEn | OS(只看 CPL0) | BranchEn | TSCEn；ToPA=0（单区间）、
    // User=0、CR3Filter=0（所有 CR3 都记，靠 PIP 还原进程归属）。
    uint64_t ctl = pt_ctl::TraceEn | pt_ctl::OS | pt_ctl::BranchEn | pt_ctl::TSCEn;

    if (g_caps.mtc)
        ctl |= pt_ctl::MTCEn |
               (uint64_t)pick_encoding(g_caps.mtc_bitmap, 3) << 14;
    if (g_caps.cfg_psb)
        ctl |= (uint64_t)pick_encoding(g_caps.psb_bitmap, 5) << 24;

    bb->ctl = ctl;
    wrmsr_func(pt_msr::CTL, ctl);

    // 回读自证：配错了是静默失效（operational error 只会清 TriggerEn），
    // 所以把 STATUS[7:0] 存进槽里，panic 转储后一读就知道当时有没有真的跑起来。
    const uint64_t st = rdmsr(pt_msr::STATUS);
    bb->verify_status = static_cast<uint8_t>(st & 0xFF);
    bb->tail_offset   = 0;

    if ((st & pt_status::TriggerEn) != 0 && (st & pt_status::Error) == 0)
        bb->state = pt_blackbox_state::running;
    else
        bb->state = pt_blackbox_state::prepared;   // 没开起来，保留证据
}

// ── 单槽：停机（panic 冻结也走这里）──────────────────────────────────
void disable_blackbox(pt_blackbox* bb)
{
    if (!bb || bb->state != pt_blackbox_state::running)
        return;

    // 只清 TraceEn、其余配置位原样写回：TraceEn=0 时写任意合法值都不 #GP，
    // 而「配置保留」让停下来的那一刻 OUTPUT_* MSR 立刻变成可信值
    // （TraceEn=1 时这两个 MSR 是异步更新的，读出来可能是陈的）。
    wrmsr_func(pt_msr::CTL, bb->ctl & ~pt_ctl::TraceEn);

    const uint64_t mask_ptrs = rdmsr(pt_msr::OUTPUT_MASK_PTRS);
    bb->tail_offset   = static_cast<uint32_t>(mask_ptrs >> 32);
    bb->verify_status = static_cast<uint8_t>(rdmsr(pt_msr::STATUS) & 0xFF);
    bb->state         = pt_blackbox_state::prepared;
}

// ── 单槽：偏移钳位（不改变状态）──────────────────────────────────────
void calibrate_offset(pt_blackbox* bb)
{
    if (!bb || bb->state != pt_blackbox_state::prepared)
        return;

    // 仅合法性钳位; 环形缓冲区 wrap 由离线解码器处理
    const auto buf_size = bb->ring_interval.byte_cnt();
    if (bb->tail_offset > buf_size)
        bb->tail_offset = buf_size;
}

// ── BSP bring-up（kernel_start、APs_bringup 之前）────────────────────
void pt_bringup_at_kernel_start()
{
    if (global_pt_blackboxes != nullptr) return;   // 幂等

    if (!pt_probe_bsp_capability()) {
        init_printk("[pt] blackbox disabled (env=%u, no usable Intel PT)",
                    (unsigned)g_env);
        return;
    }

    // pt.ring_shift：现场取值，默认 0（128 KiB/核），上限 16 防移位溢出。
    int shift_i = 0;
    (void)knob_int(boot_cfg_view(), "pt.ring_shift", 0, 16, &shift_i);
    const uint8_t  shift      = (uint8_t)shift_i;
    const uint32_t ring_bytes = pt_ring_bytes_from_shift(shift);
    const uint32_t ncpu       = logical_processor_count;
    const uint64_t need       = (uint64_t)ring_bytes * ncpu;

    global_pt_blackboxes = new pt_blackbox[ncpu]();
    if (global_pt_blackboxes == nullptr) {
        init_printk("[FATAL] pt: slot array alloc failed (ncpu=%u)", ncpu);
        init_fatal::halt(SRC_LOC());
    }
    g_pt_blackbox_count = ncpu;

    for (uint32_t i = 0; i < ncpu; ++i) {
        KURD_t kurd = prepare_blackbox(&global_pt_blackboxes[i], ring_bytes);
        if (error_kurd(kurd)) {
            init_printk("[FATAL] pt: ring alloc failed at cpu=%u "
                        "(per_cpu=%lu bytes, total=%lu) kurd=0x%lx",
                        i, (unsigned long)ring_bytes, (unsigned long)need,
                        (unsigned long)kurd_get_raw(kurd));
            init_fatal::halt(SRC_LOC());
        }
    }

    // 水位线：环不许把空闲内存压到总预算 25% 以下。
    // 这一条是「幸运成功」的兜底 —— FPA 可能在我们几乎吃光内存时仍然返回成功。
    const uint64_t total  = FreePagesAllocator::get_total_budget_bytes();
    const uint64_t free_b = FreePagesAllocator::get_free_bytes();
    if (total != 0 && (free_b * 4) < total) {
        init_printk("[FATAL] pt: rings eat too much memory: free=%lu total=%lu "
                    "(need >= 25%%), per_cpu=%lu bytes x %u",
                    (unsigned long)free_b, (unsigned long)total,
                    (unsigned long)ring_bytes, ncpu);
        init_fatal::halt(SRC_LOC());
    }

    init_printk("[pt] blackbox online: %u ring(s) x %lu bytes (128KiB<<%u), "
                "free=%lu total=%lu",
                ncpu, (unsigned long)ring_bytes, (unsigned)shift,
                (unsigned long)free_b, (unsigned long)total);

    pt_blackbox_enable_self();   // BSP 自己那颗

    // BSP 自证：state/status 是本核 PT 到底跑没跑起来的唯一现场记录。
    // status bit2 = TriggerEn（应为 1），bit4 = Error（应为 0）。
    const uint32_t self = fast_get_processor_id();
    if (self < g_pt_blackbox_count) {
        const pt_blackbox& bb = global_pt_blackboxes[self];
        init_printk("[pt] bsp: state=%u status=0x%02x ctl=0x%lx ring_pa=0x%lx size=%lu",
                    (unsigned)bb.state, (unsigned)bb.verify_status,
                    (unsigned long)bb.ctl,
                    (unsigned long)bb.ring_interval.pbase(),
                    (unsigned long)bb.ring_interval.byte_cnt());
    }
}

// ── 各核自己开自己那颗 ───────────────────────────────────────────────
void pt_blackbox_enable_self()
{
    if (!pt_capable() || global_pt_blackboxes == nullptr) return;

    const uint32_t pid = fast_get_processor_id();
    if (pid >= g_pt_blackbox_count) return;

    enable_blackbox(&global_pt_blackboxes[pid]);
}

// ── panic 冻结：按 pid（不读 GS）─────────────────────────────────────
void pt_blackbox_disable_pid(uint32_t pid)
{
    if (global_pt_blackboxes == nullptr) return;
    if (pid >= g_pt_blackbox_count) return;

    disable_blackbox(&global_pt_blackboxes[pid]);
}

// ── 普通路径：按 GS 取 pid ───────────────────────────────────────────
void pt_blackbox_disable_self()
{
    if (global_pt_blackboxes == nullptr) return;

    const uint32_t pid = fast_get_processor_id();
    if (pid >= g_pt_blackbox_count) return;

    disable_blackbox(&global_pt_blackboxes[pid]);
}
