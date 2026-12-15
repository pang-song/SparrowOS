#include "arch/x86_64/Interrupt_system/loacl_processor.h"
#include "arch/x86_64/Interrupt_system/AP_Init_error_observing_protocol.h"
#include "log/printk.h"
#include "firmware/ACPI_APIC.h"
#include "arch/x86_64/core_hardwares/lapic.h"
#include "ktime.h"
#include "arch/x86_64/cpuid_intel.h"
#include "console/textConsole.h"
#include "arch/x86_64/core_hardwares/primitive_gop.h"
#include "arch/x86_64/abi/GS_complex.h"
#include "arch/x86_64/abi/GS_Slots_index_definitions.h"
#include "arch/x86_64/abi/msr_offsets_definitions.h"   // IA32_TSC_AUX
#include "log/init_printk.h"
#include "boot/panic_v2.h"         // g_panic_aps_launched（panic 世界分界线）

/* ── 全局：x2APIC ID → gs_complex_t 映射表 ──────────────────────
 * 由 ap_init_one_by_one 的第一遍扫描分配，第二遍填值。
 * AP 查表：g_gs_by_apicid[query_x2apicid()] → 自己的 gs_complex_t */
gs_complex_t** g_gs_by_apicid = nullptr;
// 映射表长度（x2APIC ID 上界 + 1）：供 panic 槽索引做边界检查，
// 避免 panic 路径拿着未校验的 x2APIC ID 去索引映射表。
uint32_t g_gs_by_apicid_count = 0;
extern vm_interval conjucnt_GSs;
/* 辅助：遍历 MADT 处理器链表 */
static void walk_processors(void (*cb)(const APICtb_analyzed_structures::processor_x64_lapic_struct&, void*), void* ctx) {
    for (auto it = gAnalyzer->processor_x64_list->begin();
         it != gAnalyzer->processor_x64_list->end(); ++it)
        cb(*it, ctx);
}

/* ── IA32_TSC_AUX：把逻辑 CPU 号写入每核 TSC_AUX，供用户态 RDPID/RDTSCP
 *    直接读当前核（thread_cpu_mask_getcpu_draft.md §4）。
 *
 * 能力门：写不存在的 MSR（或未暴露 TSC_AUX 的虚拟 CPU）会 #GP，所以只在
 *   CPUID 明确支持 RDPID（CPUID.7.0:ECX[22]）或 RDTSCP
 *   （CPUID.80000001H:EDX[27]）之一时写；两者都无 → 跳过写，日志标 none。
 * 调用点：BSP 在 ap_init_one_by_one 第二遍扫描设 pid=0 处；
 *         AP 在 ap_bootstrap_init GS_BASE/GS 槽就绪之后、checkpoint 之前。 */
namespace {

uint32_t tsc_aux_probe_mode()
{
    uint32_t max_basic = 0;
    {
        uint32_t a = 0, b = 0, c = 0, d = 0;
        cpuid(&a, &b, &c, &d);
        max_basic = a;
    }
    bool rdpid = false;
    if (max_basic >= 7u) {
        uint32_t a = 7, b = 0, c = 0, d = 0;
        cpuid(&a, &b, &c, &d);
        rdpid = (c & (1u << 22)) != 0;
    }

    uint32_t max_ext = 0;
    {
        uint32_t a = 0x80000000u, b = 0, c = 0, d = 0;
        cpuid(&a, &b, &c, &d);
        max_ext = a;
    }
    bool rdtscp = false;
    if (max_ext >= 0x80000001u) {
        uint32_t a = 0x80000001u, b = 0, c = 0, d = 0;
        cpuid(&a, &b, &c, &d);
        rdtscp = (d & (1u << 27)) != 0;
    }

    if (rdpid) return 1;
    if (rdtscp) return 2;
    return 0;
}

}  // namespace

extern "C" void tsc_aux_init_this_cpu(uint32_t cpu)
{
    const uint32_t mode = tsc_aux_probe_mode();
    const char* name = (mode == 1) ? "rdpid" : ((mode == 2) ? "rdtscp" : "none");
    if (mode != 0) {
        wrmsr_func(msr::syscall::IA32_TSC_AUX, (uint64_t)cpu);
    }
    init_printk("[cpu] tsc_aux=%s cpu=%u", name, (unsigned)cpu);
}

constexpr uint32_t error_code_bitmap = 0
    | (1 << 8)   // #DF
    | (1 << 10)  // #TS
    | (1 << 11)  // #NP
    | (1 << 12)  // #SS
    | (1 << 13)  // #GP
    | (1 << 14)  // #PF
    | (1 << 17)  // #AC
    | (1 << 21); // #CP

/* ── AP 启动：按图索骥唤醒 ──────────────────────────────────────────
 *
 * 遍历 gAnalyzer->processor_x64_list，对每个非 BSP 处理器发送 INIT + SIPI，
 * 通过 4 个 checkpoint 观测 AP 启动进度：
 *   realmode_enter → pemode_enter → longmode_enter → init_finished
 *
 * 失败处置（2026-11-04 设计方定）：任何前置检查 / checkpoint 失败**第一时间**
 * 走 kernel.elf 的失败停机手续（panic_v2），不再返回 KURD 让调用方硬撑——
 * 旧行为是 return fatal + kinit 打印后继续跑，形成「半 SMP」，再由
 * create_first_kthread 对未到岗的 pid 发 runaway IPI 超时，二次伤害成
 * 更难懂的 panic（见 Docs/Debug/BUG_ap_bringup_checkpoint_budget.md）。
 * 因此：本函数正常返回 == 全部 AP 已到岗。
 */
extern "C" KURD_t ap_init_one_by_one()
{
    /* ── KURD 模板（只剩成功）──────────────────────────────────────
     * 失败路径一律 panic_v2（不返回），故不再有 fail/fatal 模板。 */
    auto succ_k   = []->KURD_t{ return KURD_t(result_code::SUCCESS, 0, module_code::INTERRUPT,
                    INTERRUPT_SUB_MODULES_LOCATIONS::loc_processor, 0,
                    level_code::INFO, err_domain::CORE_MODULE); };

    KURD_t succ  = succ_k();
    succ.event_code   = INTERRUPT_SUB_MODULES_LOCATIONS::PROCESSORS_EVENT_CODE::EVENT_CODE_APS_INIT;

    /* ── 前置检查 ─────────────────────────────────────────────────── */
    if ((uint64_t)&AP_realmode_start % 4096) {
        /* 引导段地址不合法 = bring-up 不可能成功 → 立即停机 */
        panic_v2(nullptr,
                 "APs_bringup: AP_realmode_start not 4K aligned (addr=0x%llx)"
                 " — AP bring-up cannot proceed",
                 (unsigned long long)(uint64_t)&AP_realmode_start);
    }
    if (gAnalyzer == nullptr) {
        panic_v2(nullptr,
                 "APs_bringup: gAnalyzer is null — ACPI/APIC analyzer not "
                 "initialized; AP bring-up cannot proceed");
    }

    x2apicid_t self_x2apicid = query_x2apicid();
    phyaddr_t  AP_realmode_start_addr = (phyaddr_t)&AP_realmode_start;

    /* ══════════════════════════════════════════════════════════════════
     * 第一遍：扫描 x2APIC ID 空间，定位最大值
     * ══════════════════════════════════════════════════════════════════ */
    uint32_t max_apicid = 0;
    {
        struct FirstPassCtx { uint32_t* max; };
        FirstPassCtx fp{&max_apicid};
        walk_processors(
            [](const APICtb_analyzed_structures::processor_x64_lapic_struct& p, void* ctx) {
                auto* fp = static_cast<FirstPassCtx*>(ctx);
                if (p.apicid > *fp->max) *fp->max = p.apicid;
            },
            &fp);
        /* Ensure BSP is covered even if MADT omits it (shouldn't, but be safe) */
        if (self_x2apicid > max_apicid) max_apicid = self_x2apicid;
    }

    /* ── 分配映射表 ───────────────────────────────────────────────── */
    uint32_t gs_array_size = max_apicid + 1;
    g_gs_by_apicid = new gs_complex_t*[gs_array_size]();
    g_gs_by_apicid_count = gs_array_size;
    init_printk("APs_bringup: g_gs_by_apicid[%u], max_apicid=0x%lx",
                (unsigned)gs_array_size, (unsigned long)max_apicid);

    /* ══════════════════════════════════════════════════════════════════
     * 第二遍：分配 processor_id，填 gs_complex_t* + slot 中的处理器 ID
     * ══════════════════════════════════════════════════════════════════
     * BSP = 0，AP 按 MADT 遍历顺序从 1 开始分配。
     */
    vaddr_t gs_vbase = conjucnt_GSs.vbase();

    /* BSP: processor_id = 0, slot[1] = 0 */
    {
        gs_complex_t* bsp_cx = (gs_complex_t*)(gs_vbase + 0 * GS_COMPLEX_STRIDE);
        g_gs_by_apicid[self_x2apicid] = bsp_cx;
        bsp_cx->slots[PROCESSOR_ID_GS_INDEX] = (uint64_t)self_x2apicid << 32 | 0;
        /* BSP 的 TSC_AUX = 0：必须早于任何用户任务可能被调度。 */
        tsc_aux_init_this_cpu(0u);
    }

    /* APs: 遍历 MADT，processor_id 从 1 递增 */
    uint32_t ap_count = 0;
    for (auto it = gAnalyzer->processor_x64_list->begin();
         it != gAnalyzer->processor_x64_list->end(); ++it)
    {
        if ((*it).apicid == self_x2apicid) continue;   // BSP 已处理

        uint32_t pid = ap_count + 1;
        gs_complex_t* cx = (gs_complex_t*)(gs_vbase + pid * GS_COMPLEX_STRIDE);
        g_gs_by_apicid[(*it).apicid] = cx;
        cx->slots[PROCESSOR_ID_GS_INDEX] = (uint64_t)(*it).apicid << 32 | pid;

        init_printk("APs_bringup: APIC 0x%lx -> proc_id=%u",
                    (unsigned long)(*it).apicid, (unsigned)pid);
        ap_count++;
    }
    init_printk("APs_bringup: %u APs (ids 1..%u)", (unsigned)ap_count, (unsigned)ap_count);

    /* ── SIPI ICR 模板（逐 AP 覆盖 destination） ──────────────────── */
    x2apic::x2apic_icr_t icr_sipi = {
        .param = {
            .vector               = (uint8_t)(AP_realmode_start_addr / 4096),
            .delivery_mode        = 6,
            .destination_mode     = LAPIC_PARAMS_ENUM::DESTINATION_T::PHYSICAL,
            .reserved1            = 0,
            .level                = 1,
            .trigger_mode         = 0,
            .reserved2            = 0,
            .destination_shorthand = LAPIC_PARAMS_ENUM::DESTINATION_SHORTHAND_T::NO_SHORTHAND,
            .reserved3            = 0,
            .destination          = {.raw = 0}
        }
    };

    /* ── INIT IPI（ALL_EXCLUDING_SELF，断言） ──────────────────────── */
    {
        x2apic::x2apic_icr_t icr_init = {
            .param = {
                .vector               = 0,
                .delivery_mode        = 5,
                .destination_mode     = LAPIC_PARAMS_ENUM::DESTINATION_T::PHYSICAL,
                .reserved1            = 0,
                .level                = 1,
                .trigger_mode         = 0,
                .reserved2            = 0,
                .destination_shorthand = LAPIC_PARAMS_ENUM::DESTINATION_SHORTHAND_T::ALL_EXCLUDING_SELF,
                .reserved3            = 0,
                .destination          = {.raw = 0}
            }
        };
        init_printk("APs_bringup: INIT IPI all-excluding-self");
        x2apic::x2apic_driver::raw_send_ipi(icr_init);
        init_printk("APs_bringup: INIT done");
        ktime::microsecond_polling(20000);
    }

    /* ── INIT de-assert IPI（ALL_INCLUDING_SELF） ──────────────────── */
    {
        x2apic::x2apic_icr_t icr_init_de_assert = {
            .param = {
                .vector               = 0,
                .delivery_mode        = 5,
                .destination_mode     = LAPIC_PARAMS_ENUM::DESTINATION_T::PHYSICAL,
                .reserved1            = 0,
                .level                = 0,
                .trigger_mode         = 1,
                .reserved2            = 0,
                .destination_shorthand = LAPIC_PARAMS_ENUM::DESTINATION_SHORTHAND_T::ALL_INCLUDING_SELF,
                .reserved3            = 0,
                .destination          = {.raw = 0}
            }
        };
        init_printk("APs_bringup: INIT de-assert");
        x2apic::x2apic_driver::raw_send_ipi(icr_init_de_assert);
        init_printk("APs_bringup: INIT de-assert done");
        ktime::microsecond_polling(1000);
    }

    /* ── 每阶段 checkpoint 预算（全环境统一，2026-11-04 设计方定） ──────
     * 原值 1ms 是裸机量级。TCG 下 AP 从 SIPI 到 longmode_enter 实测就压在
     * 1ms 边界上：BSP 报超时的同一瞬间 success_word 已等于期望值（got ==
     * want），属「刚到」被误判成「没到」；误判即 abort 全部 bring-up。
     * 设计方裁定：宽限**不做环境分叉**，所有环境统一 100ms。理由：
     *   · 健康 AP 各阶段到岗是 µs 量级，放宽只影响「失败判定延迟」，不影响
     *     正常启动耗时；
     *   · 裸机冷启动（固件慢、SMT 兄弟核争抢）同样不该被 1ms 误判；
     *   · 环境分叉会产生「TCG 绿、裸机红」这类难以复现的差异。
     * init_finish 仍用 2s（覆盖 AP 全部初始化，与阶段预算量纲不同）。 */
    constexpr uint32_t stage_budget_us = 100000;   // 100ms，所有环境

    /* ── Checkpoint 观察器枚举 ────────────────────────────────────── */
    enum ap_observe_once_result_t : uint8_t {
        WAIT_THAT_TIME,
        SUCCESS_THAT_TIME,
        FAIL_THAT_TIME,
    };
    enum ap_observe_result_t : uint8_t {
        CHECKPOINT_SUCCESS,
        CHECKPOINT_FAIL,
        CHECKPOINT_TIMEOUT,
    };

    /* ── 观察器 lambda ────────────────────────────────────────────── */
    auto observe_realmode = [](uint32_t word) -> ap_observe_once_result_t {
        if (realmode_enter_checkpoint.success_word == word) return SUCCESS_THAT_TIME;
        return WAIT_THAT_TIME;
    };
    auto observe_pemode = [](uint32_t word) -> ap_observe_once_result_t {
        if (pemode_enter_checkpoint.success_word == word)  return SUCCESS_THAT_TIME;
        if (realmode_enter_checkpoint.failure_flags & 1)   return FAIL_THAT_TIME;
        return WAIT_THAT_TIME;
    };
    auto observe_longmode = [](uint32_t word) -> ap_observe_once_result_t {
        if (longmode_enter_checkpoint.success_word == word) return SUCCESS_THAT_TIME;
        if (pemode_enter_checkpoint.failure_flags & 1)     return FAIL_THAT_TIME;
        return WAIT_THAT_TIME;
    };
    auto observe_finish = [](uint32_t word) -> ap_observe_once_result_t {
        if (init_finish_checkpoint.success_word == word)   return SUCCESS_THAT_TIME;
        if (longmode_enter_checkpoint.failure_flags & 1)   return FAIL_THAT_TIME;
        return WAIT_THAT_TIME;
    };

    /* ── 通用到期轮巡 ──────────────────────────────────────────────── */
    auto wait_for_checkpoint = [](
        uint64_t delay_us,
        ap_observe_once_result_t (*observe)(uint32_t),
        void (*failer_dealing)(),
        uint32_t success_word) -> ap_observe_result_t
    {
        uint64_t deadline = ktime::get_microsecond_stamp() + delay_us;
        while (ktime::get_microsecond_stamp() < deadline) {
            auto r = observe(success_word);
            if (r == SUCCESS_THAT_TIME) return CHECKPOINT_SUCCESS;
            if (r == FAIL_THAT_TIME) { failer_dealing(); return CHECKPOINT_FAIL; }
        }
        /* 迟到重检（与 ipi_wait_lo 的 R6「迟到消费重检」同款）：
         * deadline 到期与 AP 写 checkpoint 可能只差几条指令。2026-11-04 TCG 取证
         * 里出现「判定超时时 success_word 已经等于期望值」（got == want），
         * 于是把健康的 AP 误判成失败、abort 掉全部 AP bring-up。到期后再观察一次。 */
        auto r = observe(success_word);
        if (r == SUCCESS_THAT_TIME) return CHECKPOINT_SUCCESS;
        if (r == FAIL_THAT_TIME) { failer_dealing(); return CHECKPOINT_FAIL; }
        return CHECKPOINT_TIMEOUT;
    };

    /* ── 失败诊断 ─────────────────────────────────────────────────── */

    auto fail_dealing = []() {
        init_printk("APs_bringup: realmode enter fail");
        uint8_t vec = realmode_enter_checkpoint.failure_caused_excption_num;
        init_printk("APs_bringup: realmode exception #%u", (unsigned)vec);
        using namespace AP_Init_error_observing_protocol;
    };
    auto pemode_fail_dealing = []() {
        init_printk("APs_bringup: pemode enter fail, flags=0x%lx",
                    (unsigned long)pemode_enter_checkpoint.failure_flags);
        if (!(pemode_enter_checkpoint.failure_flags & 2)) return;
        uint8_t vec = pemode_enter_checkpoint.failure_caused_excption_num;
        init_printk("APs_bringup: pemode exception #%u", (unsigned)vec);

        using namespace AP_Init_error_observing_protocol;
        if ((1ULL << vec) & error_code_bitmap) {
            auto* f = (pemode_final_stack_frame_with_errcode*)(uint64_t)pemode_enter_checkpoint.failure_final_stack_top;
            if (f->magic != PE_FINAL_STACK_WITH_ERRCODE_TOP_MAGIC) return;
            init_printk("[Pemode Exception Frame with Error Code]");
            init_printk("  Magic: 0x%lx", (unsigned long)f->magic);
            init_printk("  EFER: 0x%lx", (unsigned long)f->IA32_EFER);
            init_printk("  CR4: 0x%lx", (unsigned long)f->cr4);
            init_printk("  CR3: 0x%lx", (unsigned long)f->cr3);
            init_printk("  CR2: 0x%lx", (unsigned long)f->cr2);
            init_printk("  CR0: 0x%lx", (unsigned long)f->cr0);
            init_printk("  GS: 0x%lx", (unsigned long)f->gs);
            init_printk("  FS: 0x%lx", (unsigned long)f->fs);
            init_printk("  SS: 0x%lx", (unsigned long)f->ss);
            init_printk("  DS: 0x%lx", (unsigned long)f->ds);
            init_printk("  ES: 0x%lx", (unsigned long)f->es);
            init_printk("  EDI: 0x%lx", (unsigned long)f->edi);
            init_printk("  ESI: 0x%lx", (unsigned long)f->esi);
            init_printk("  EBP: 0x%lx", (unsigned long)f->ebp);
            init_printk("  ESP: 0x%lx", (unsigned long)f->esp);
            init_printk("  EDX: 0x%lx", (unsigned long)f->edx);
            init_printk("  ECX: 0x%lx", (unsigned long)f->ecx);
            init_printk("  EBX: 0x%lx", (unsigned long)f->ebx);
            init_printk("  EAX: 0x%lx", (unsigned long)f->eax);
            init_printk("  ErrCode: 0x%lx", (unsigned long)f->errcode);
            init_printk("  CS: 0x%lx", (unsigned long)f->cs);
            init_printk("  EIP: 0x%lx", (unsigned long)f->eip);
            init_printk("  EFLAGS: 0x%lx", (unsigned long)f->eflags);
        } else {
            auto* f = (pemode_final_stack_frame*)(uint64_t)pemode_enter_checkpoint.failure_final_stack_top;
            if (f->magic != PE_FINAL_STACK_NO_ERRCODE_TOP_MAGIC) return;
            init_printk("[Pemode Exception Frame without Error Code]");
            init_printk("  Magic: 0x%lx", (unsigned long)f->magic);
            init_printk("  EFER: 0x%lx", (unsigned long)f->IA32_EFER);
            init_printk("  CR4: 0x%lx", (unsigned long)f->cr4);
            init_printk("  CR3: 0x%lx", (unsigned long)f->cr3);
            init_printk("  CR2: 0x%lx", (unsigned long)f->cr2);
            init_printk("  CR0: 0x%lx", (unsigned long)f->cr0);
            init_printk("  GS: 0x%lx", (unsigned long)f->gs);
            init_printk("  FS: 0x%lx", (unsigned long)f->fs);
            init_printk("  SS: 0x%lx", (unsigned long)f->ss);
            init_printk("  DS: 0x%lx", (unsigned long)f->ds);
            init_printk("  ES: 0x%lx", (unsigned long)f->es);
            init_printk("  EDI: 0x%lx", (unsigned long)f->edi);
            init_printk("  ESI: 0x%lx", (unsigned long)f->esi);
            init_printk("  EBP: 0x%lx", (unsigned long)f->ebp);
            init_printk("  ESP: 0x%lx", (unsigned long)f->esp);
            init_printk("  EDX: 0x%lx", (unsigned long)f->edx);
            init_printk("  ECX: 0x%lx", (unsigned long)f->ecx);
            init_printk("  EBX: 0x%lx", (unsigned long)f->ebx);
            init_printk("  EAX: 0x%lx", (unsigned long)f->eax);
            init_printk("  CS: 0x%lx", (unsigned long)f->cs);
            init_printk("  EIP: 0x%lx", (unsigned long)f->eip);
            init_printk("  EFLAGS: 0x%lx", (unsigned long)f->eflags);
        }
    };

    /* ── panic 世界分界线：从这里起，别的核可能开始执行内核代码 ──
     * 首个 SIPI 之前置位。反过来，置位之前 panic 一律只停 BSP、不广播：
     * 此刻 AP 还停在固件里等 SIPI，固件 IDT 未必有映射，一条 NMI 就能把它们
     * 打成 #PF→#DF→三重故障，整机复位会把 BSP 的跳转掐死在蹦床之前。
     * 顺序纪律：先置位、sfence、再发 SIPI —— 保证任何被唤醒的 AP 看到的状态
     * 一定已经是「SMP 已放出去」，不会用单核策略去停一个已经在跑的核。 */
    g_panic_aps_launched = true;
    asm volatile("sfence" ::: "memory");

    /* ── 逐 AP 唤醒循环 ─────────────────────────────────────────────
     * 每个 AP 的 processor_id 已在第二遍扫描时从 gs_complex_t slot 读回。
     * 任一阶段失败 = bring-up 失败 → panic_v2 立即停机（不回 KURD）。 */

    for (auto it = gAnalyzer->processor_x64_list->begin();
         it != gAnalyzer->processor_x64_list->end(); ++it)
    {
        const auto& proc = *it;
        if (proc.apicid == self_x2apicid) continue;   // 跳过 BSP

        /* 从映射表查 processor_id（由第二遍扫描写入 slot） */
        gs_complex_t* ap_cx = g_gs_by_apicid[proc.apicid];
        uint32_t pid = ap_cx->slots[PROCESSOR_ID_GS_INDEX];

        icr_sipi.param.destination.raw = proc.apicid;
        assigned_processor_id = pid;
        asm volatile("sfence");

        init_printk("APs_bringup: SIPI to APIC %u (id=%u)", (unsigned)proc.apicid, (unsigned)pid);

        x2apic::x2apic_driver::raw_send_ipi(icr_sipi);

        /* realmode enter — SIPI 未送达 = bring-up 失败，立即停机 */
        {
            auto st = wait_for_checkpoint(stage_budget_us, observe_realmode, fail_dealing, pid);
            if (st == CHECKPOINT_TIMEOUT) {
                panic_v2(nullptr,
                         "APs_bringup: realmode timeout for APIC %u (pid %u, "
                         "want=0x%x got=0x%x) — AP never started; halting",
                         (unsigned)proc.apicid, (unsigned)pid,
                         (unsigned)pid,
                         (unsigned)realmode_enter_checkpoint.success_word);
            }
        }

        /* pemode enter */
        {
            auto st = wait_for_checkpoint(stage_budget_us, observe_pemode, pemode_fail_dealing, proc.apicid);
            if (st == CHECKPOINT_FAIL  || st == CHECKPOINT_TIMEOUT) {
                init_printk("APs_bringup: pemode %s for APIC %u (want=0x%lx got=0x%lx flags=0x%lx)",
                            st == CHECKPOINT_FAIL ? "fail" : "timeout",
                            (unsigned)proc.apicid,
                            (unsigned long)proc.apicid,
                            (unsigned long)pemode_enter_checkpoint.success_word,
                            (unsigned long)pemode_enter_checkpoint.failure_flags);
                panic_v2(nullptr,
                         "APs_bringup: pemode %s for APIC %u (want=0x%x got=0x%x "
                         "flags=0x%x) — halting",
                         st == CHECKPOINT_FAIL ? "fail" : "timeout",
                         (unsigned)proc.apicid,
                         (unsigned)proc.apicid,
                         (unsigned)pemode_enter_checkpoint.success_word,
                         (unsigned)pemode_enter_checkpoint.failure_flags);
            }
        }

        /* longmode enter */
        {
            auto st = wait_for_checkpoint(stage_budget_us, observe_longmode, fail_dealing, ~pid);
            if (st == CHECKPOINT_FAIL  || st == CHECKPOINT_TIMEOUT) {
                init_printk("APs_bringup: longmode %s for pid %u (want=0x%lx got=0x%lx flags=0x%lx)",
                            st == CHECKPOINT_FAIL ? "fail" : "timeout",
                            (unsigned)pid,
                            (unsigned long)(uint32_t)~pid,
                            (unsigned long)longmode_enter_checkpoint.success_word,
                            (unsigned long)longmode_enter_checkpoint.failure_flags);
                panic_v2(nullptr,
                         "APs_bringup: longmode %s for pid %u (want=0x%x got=0x%x "
                         "flags=0x%x) — halting",
                         st == CHECKPOINT_FAIL ? "fail" : "timeout",
                         (unsigned)pid,
                         (unsigned)(uint32_t)~pid,
                         (unsigned)longmode_enter_checkpoint.success_word,
                         (unsigned)longmode_enter_checkpoint.failure_flags);
            }
        }

        /* init finish (2s) */
        {
            auto st = wait_for_checkpoint(2000000, observe_finish, fail_dealing, ~proc.apicid);
            if (st == CHECKPOINT_FAIL  || st == CHECKPOINT_TIMEOUT) {
                init_printk("APs_bringup: init_finish %s for APIC %u (want=0x%lx got=0x%lx flags=0x%lx)",
                            st == CHECKPOINT_FAIL ? "fail" : "timeout",
                            (unsigned)proc.apicid,
                            (unsigned long)(uint32_t)~proc.apicid,
                            (unsigned long)init_finish_checkpoint.success_word,
                            (unsigned long)init_finish_checkpoint.failure_flags);
                panic_v2(nullptr,
                         "APs_bringup: init_finish %s for APIC %u (want=0x%x "
                         "got=0x%x flags=0x%x) — halting",
                         st == CHECKPOINT_FAIL ? "fail" : "timeout",
                         (unsigned)proc.apicid,
                         (unsigned)(uint32_t)~proc.apicid,
                         (unsigned)init_finish_checkpoint.success_word,
                         (unsigned)init_finish_checkpoint.failure_flags);
            }
        }
    }

    /* 走到这里 == 每个 AP 的四个 checkpoint 全部到岗（中途任何失败都已
     * panic 停机），不再有 PARTIAL_SUCCESS / 「跳过这个 AP」路径。 */
    return succ;
}
