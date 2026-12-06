#include "arch/x86_64/core_hardwares/lapic.h"
#include "arch/x86_64/core_hardwares/tsc.h"
#include "arch/x86_64/Interrupt_system/x86_vecs_deliver_mgr.h"
#include "util/OS_utils.h"
#include "arch/x86_64/cpuid_intel.h"
#include "arch/x86_64/abi/msr_offsets_definitions.h"
#include "arch/x86_64/abi/GS_Slots_index_definitions.h"
#include "arch/x86_64/Interrupt_system/Interrupt.h"
#include "firmware/gSTResloveAPIs.h"
#include "memory/all_pages_arr.h"
#include "memory/AddresSpace.h"
#include "log/printk.h"
#include "ktime.h"
#include "panic.h"
#include "boot/panic_v2.h"
void x2apic::x2apic_driver::raw_config_timer(timer_lvt_entry entry)
{
    wrmsr_func(msr::apic::IA32_X2APIC_LVT_TIMER,entry.raw);
}

void x2apic::x2apic_driver::raw_config_timer_init_count(initcout_reg_t count)
{
    wrmsr_func(msr::apic::IA32_X2APIC_TIMER_INITIAL_COUNT,(uint64_t)count);
}

void x2apic::x2apic_driver::raw_config_timer_divider(devide_reg_t reg)
{
    wrmsr_func(msr::apic::IA32_X2APIC_TIMER_DIVIDE_CONFIG,reg.raw);
}

x2apic::current_reg_t x2apic::x2apic_driver::get_timer_current_count()
{
    return current_reg_t(rdmsr(msr::apic::IA32_X2APIC_TIMER_CURRENT_COUNT));
}


void x2apic::x2apic_driver::raw_send_ipi(x2apic_icr_t icr)
{
    wrmsr_func(msr::apic::IA32_X2APIC_ICR,icr.raw);
}

void x2apic::x2apic_driver::raw_error_lvt_config(lvt_error_entry entry)
{
    wrmsr_func(msr::apic::IA32_X2APIC_LVT_ERROR, entry.raw);
}

void x2apic::x2apic_driver::raw_lint0_lvt_config(lvt_lint_entry entry)
{
    wrmsr_func(msr::apic::IA32_X2APIC_LVT_LINT0, entry.raw);
}

void x2apic::x2apic_driver::raw_lint1_lvt_config(lvt_lint_entry entry)
{
    wrmsr_func(msr::apic::IA32_X2APIC_LVT_LINT1, entry.raw);
}

void x2apic::x2apic_driver::raw_perf_lvt_config(lvt_general_entry entry)
{
    wrmsr_func(msr::apic::IA32_X2APIC_LVT_PMI, entry.raw);
}

void x2apic::x2apic_driver::raw_thermal_lvt_config(lvt_general_entry entry)
{
    wrmsr_func(msr::apic::IA32_X2APIC_LVT_THERMAL, entry.raw);
}

void x2apic::x2apic_driver::raw_cmci_lvt_config(lvt_general_entry entry)
{
    wrmsr_func(msr::apic::IA32_X2APIC_LVT_CMCI, entry.raw);
}
void x2apic::x2apic_driver::write_eoi()
{
    wrmsr_func(msr::apic::IA32_X2APIC_EOI,0);
}
extern "C" uint64_t lapic_timer_stub_enter(interrupt_token_t* token){
    (void)token;
    /* 到点了：摘到期项 → 跑回调 → 重新武装。返回值决定要不要 resched。
     * 具体语义见 ktime::timer_tick()（Docs/Sched/per_cpu_timer_draft.md §六）。 */
    return ktime::timer_tick();
}

void x2apic::lapic_timer_one_shot::processor_regist()
{
    KURD_t kurd;
    interrupt_token_t token = { 0, 0, lapic_timer_stub_enter };
    uint8_t vec = out_interrupt_vec_alloc(&token, fast_get_processor_id(), &kurd);
    if (vec == 0xff||error_kurd(kurd)) {
        //panic
    }
    timer_lvt_entry timer_config={
        .param{
        .vector =vec,// 此处暂不写具体动作
        .reserved1 = 0,
        .deliver_status = LAPIC_PARAMS_ENUM::DELIVERY_STATUS_T::IDLE,
        .reserved2 = 0,
        .masked = LAPIC_PARAMS_ENUM::MASK_T::NO,
        .timermode = LAPIC_PARAMS_ENUM::TIMER_MODE_T::ONE_SHOT,        
        .reserved3 = 0,
        .reserved4 = 0,
        .reserved5 = 0
        }
    };
    devide_reg_t devide_config={
        .param{
            .param_low2bit=3,
            .reserved1=0,
            .param_high1bit=1,
            .reserved2=0,
            .reserved3=0
        }
    };
    x2apic_driver::raw_config_timer(timer_config);
    x2apic_driver::raw_config_timer_divider(devide_config);
    x2apic_driver::raw_config_timer_init_count(0xFFFFFFFF);
    ktime::microsecond_polling(10000);//这里是刻意假设不会把~0跑光
    uint64_t current=x2apic_driver::get_timer_current_count();
    time_complex*complex=(time_complex*)read_gs_u64(TIME_COMPLEX_GS_INDEX);
    if(complex==nullptr){
        complex=new time_complex;
        gs_u64_write(TIME_COMPLEX_GS_INDEX,(uint64_t)complex);
    }
    complex->lapic_fs_per_cycle=(__uint128_t)(10000*(__uint128_t)FS_per_mius)/(0xFFFFFFFF-current);
    x2apic_driver::raw_config_timer_init_count(0);
    gs_u64_write(TIME_COMPLEX_GS_INDEX,(uint64_t)complex);
}
void x2apic::lapic_timer_tsc_ddline::processor_regist()
{
    KURD_t kurd;
    interrupt_token_t token = { 0, 0, lapic_timer_stub_enter };
    uint8_t vec = out_interrupt_vec_alloc(&token, fast_get_processor_id(), &kurd);
    if (vec == 0xff||error_kurd(kurd)) {
        panic_v2(nullptr,
                 "lapic_timer_tsc_ddline::processor_regist: vec alloc failed kurd=0x%llx",
                 (unsigned long long)kurd_get_raw(kurd));
    }
    timer_lvt_entry ddl=ddline_timer;
    ddl.param.vector=vec;
    x2apic_driver::raw_config_timer(ddl);
}

uint64_t x2apic::lapic_error_handler::handler(interrupt_token_t* token)
{
    (void)token;
    uint32_t processor_id = fast_get_processor_id();
    /* dummy read to latch ESR, then real read */
    rdmsr(msr::apic::IA32_X2APIC_ESR);
    uint32_t esr = (uint32_t)rdmsr(msr::apic::IA32_X2APIC_ESR);
    char esr_flags[128];
    uint32_t esr_flags_len = 0;
    auto append_esr_flag = [&](const char* s) {
        while (*s && esr_flags_len + 1 < sizeof(esr_flags))
            esr_flags[esr_flags_len++] = *s++;
    };
    if (esr & ESR_MASKS::SEND_CHECKSUM_ERROR)    append_esr_flag(" SEND_CHECKSUM");
    if (esr & ESR_MASKS::RECEIVE_CHECKSUM_ERROR) append_esr_flag(" RECEIVE_CHECKSUM");
    if (esr & ESR_MASKS::SEND_ACCEPT_ERROR)      append_esr_flag(" SEND_ACCEPT");
    if (esr & ESR_MASKS::RECEIVE_ACCEPT_ERROR)   append_esr_flag(" RECEIVE_ACCEPT");
    if (esr & ESR_MASKS::REDIRECTABLE_IPI)       append_esr_flag(" REDIRECTABLE_IPI");
    if (esr & ESR_MASKS::SEND_ILLEGAL_VECTOR)    append_esr_flag(" SEND_ILLEGAL_VEC");
    if (esr & ESR_MASKS::RECEIVE_ILLEGAL_VECTOR) append_esr_flag(" RECEIVE_ILLEGAL_VEC");
    if (esr & ESR_MASKS::ILLEGAL_REGISTER_ADDR)  append_esr_flag(" ILLEGAL_REG_ADDR");
    esr_flags[esr_flags_len] = '\0';
    pr_err("[LAPIC_ERR] processor %u ESR=0x%x%s\n",
           (uint32_t)processor_id, (uint32_t)esr, esr_flags);
    return 0;
}

void x2apic::lapic_error_handler::processor_regist()
{
    KURD_t kurd;
    interrupt_token_t token = { 0, 0, lapic_error_handler::handler };
    uint8_t vec = out_interrupt_vec_alloc(&token,
                                          fast_get_processor_id(), &kurd);
    if (vec == 0xff||error_kurd(kurd)) {
        panic_v2(nullptr,
                 "lapic_error_handler::processor_regist: vec alloc failed kurd=0x%llx",
                 (unsigned long long)kurd_get_raw(kurd));
    }
    lvt_error_entry entry;
    entry.raw = 0;
    entry.param.vector = vec;
    entry.param.masked = LAPIC_PARAMS_ENUM::MASK_T::NO;
    x2apic_driver::raw_error_lvt_config(entry);
}

void x2apic::lapic_timer_one_shot::set_clock_by_stamp(uint64_t stamp_mius)
{
    miusecond_time_stamp_t current=ktime::get_microsecond_stamp();
    miusecond_time_stamp_t offset=stamp_mius-current;
    return set_clock_by_offset(offset);
}
void x2apic::lapic_timer_one_shot::set_clock_by_offset(uint64_t offset_mius)
{
    time_complex*complex=(time_complex*)read_gs_u64(TIME_COMPLEX_GS_INDEX);
    uint32_t lapic_fs_per_cycle=complex->lapic_fs_per_cycle;
    uint64_t init_count=(__uint128_t)offset_mius*FS_per_mius/lapic_fs_per_cycle;
    /* 计数器是 32 位：0xFFFFFFFF 是上限，0 = 解除武装。
     *   · 下限 1：绝不让「近到不足一个 tick」的请求变成「解除武装」；
     *   · 上限 0xFFFFFFFE：超长 deadline 先按上限武装，到点后由 timer_tick()
     *     按队首续一次（自纠），避免静默截断导致提前唤醒。 */
    if (init_count == 0)            init_count = 1;
    if (init_count > 0xFFFFFFFEull) init_count = 0xFFFFFFFEull;
    x2apic_driver::raw_config_timer_init_count(init_count);
}
uint32_t x2apic::lapic_timer_one_shot::get_current_clock()
{
    return x2apic_driver::get_timer_current_count();
}
void x2apic::lapic_timer_one_shot::cancel_clock()
{
    x2apic_driver::raw_config_timer_init_count(0);
}
bool x2apic::lapic_timer_one_shot::is_alarm_valid()
{
    return (get_current_clock()==0)||rdmsr(msr::apic::IA32_X2APIC_TIMER_INITIAL_COUNT);
}
void x2apic::lapic_timer_tsc_ddline::set_clock_by_offset(uint64_t offset_mius)
{
    uint64_t target_tsc=rdtsc()+(__uint128_t)offset_mius*FS_per_mius/tsc_fs_per_cycle;
    wrmsr_func(msr::timer::IA32_TSC_DEADLINE,target_tsc);
}
void x2apic::lapic_timer_tsc_ddline::set_clock_by_stamp(uint64_t stamp_mius)
{
    miusecond_time_stamp_t current=ktime::get_microsecond_stamp();
    miusecond_time_stamp_t offset=stamp_mius-current;
    return set_clock_by_offset(offset);
}
void x2apic::lapic_timer_tsc_ddline::cancel_clock()
{
    wrmsr_func(msr::timer::IA32_TSC_DEADLINE,0);
}
bool x2apic::lapic_timer_tsc_ddline::is_alarm_valid()
{
    return !rdmsr(msr::timer::IA32_TSC_DEADLINE);
}
