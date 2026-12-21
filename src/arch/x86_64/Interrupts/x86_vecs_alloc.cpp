#include "arch/x86_64/Interrupt_system/x86_vecs_deliver_mgr.h"
#include "arch/x86_64/Interrupt_system/loacl_processor.h"
#include "arch/x86_64/Interrupt_system/fixed_interrupt_vectors.h"
#include "debug/kptrace.h"
#include "arch/x86_64/abi/GS_Slots_index_definitions.h"
#include "arch/x86_64/abi/GS_complex.h"
#include "memory/all_pages_arr.h"
#include "util/lock.h"

#include <cerrno>
extern soft_interrupt_func_t soft_interrupt_functions[256];
extern bool fred_support_catch_bit;
extern uint32_t logical_processor_count;
extern vm_interval conjucnt_GSs;

/* ===================================================================
 * alloc_vec
 * =================================================================== */
int vec_demux::alloc_vec(interrupt_token_t* token,
                         uint32_t processor_id)
{
    if (!token || !token->func)
        return -EINVAL;
    if (!is_addr_kernel_address((void *)token->func))
        return -EINVAL;
    {   // 入口必须精确命中某个符号：符号表缺失/错位时宁可拒绝注册，
        // 也不让 IRQ 挂到一个查不到出处的函数上。
        if (!ksymmanager::name_at((vaddr_t)token->func))
            return -ENOENT;
    }
    if (processor_id >= logical_processor_count)
        return -EINVAL;

    gs_complex_t* cx = (gs_complex_t*)(conjucnt_GSs.vbase() + processor_id * GS_COMPLEX_STRIDE);
    interrupt_token_t* slice = cx->tokens;
    uint16_t vec = 32;
    {
        spinlock_interrupt_about_guard l(cx->tokens_lock);
        
        for (; vec <= 255; vec++) {
            if(!fred_support_catch_bit)if (soft_interrupt_functions[vec] != nullptr) continue;
            if (vec >= ipi_vecs::IPI_RESCHED && vec <= SUPRIOUS_INTERRUPT) continue;
            if (slice[vec].func == nullptr) break;
        }
        if (vec > 255)
            return -ENOSPC;
        slice[vec] = *token;
    }

    return vec;
}

/* ===================================================================
 * free_vec
 * =================================================================== */
int vec_demux::free_vec(uint8_t vec, uint32_t processor_id)
{
    if (vec < 32 || vec > 255)
        return -EINVAL;
    if (processor_id >= logical_processor_count)
        return -EINVAL;

    gs_complex_t* cx = (gs_complex_t*)(conjucnt_GSs.vbase() + processor_id * GS_COMPLEX_STRIDE);
    interrupt_token_t* slice = cx->tokens;

    {
        spinlock_interrupt_about_guard l(cx->tokens_lock);
        if (slice[vec].func == nullptr)
            return -ENOENT;
        __builtin_memset(slice + vec, 0, sizeof(interrupt_token_t));
    }
    return 0;
}

/* ===================================================================
 * get_vec
 * =================================================================== */
int vec_demux::get_vec(uint8_t vec,
                       uint32_t processor_id,
                       interrupt_token_t** out)
{
    if (!out)
        return -EFAULT;
    if (vec < 32 || vec > 255)
        return -EINVAL;
    if (processor_id >= logical_processor_count)
        return -EINVAL;

    gs_complex_t* cx = (gs_complex_t*)(conjucnt_GSs.vbase() + processor_id * GS_COMPLEX_STRIDE);
    interrupt_token_t *entry;

    {
        spinlock_interrupt_about_guard l(cx->tokens_lock);
        entry = &cx->tokens[vec];
        if (entry->func == nullptr)
            return -ENOENT;
    }
    *out = entry;
    return 0;
}

/* ===================================================================
 * alloc_vec_by_apicid
 * =================================================================== */
int vec_demux::alloc_vec_by_apicid(interrupt_token_t *token, uint32_t x2_apicid)
{
    if (!token || !token->func)
        return -EINVAL;
    if (!is_addr_kernel_address((void *)token->func))
        return -EINVAL;
    {   // 入口必须精确命中某个符号：符号表缺失/错位时宁可拒绝注册，
        // 也不让 IRQ 挂到一个查不到出处的函数上。
        if (!ksymmanager::name_at((vaddr_t)token->func))
            return -ENOENT;
    }
    gs_complex_t* cx = g_gs_by_apicid[x2_apicid];
    if (!cx)
        return -EINVAL;

    interrupt_token_t* slice = cx->tokens;
    uint16_t vec = 32;
    {
        spinlock_interrupt_about_guard l(cx->tokens_lock);
        
    for (;vec <= 255; vec++){
        if(!fred_support_catch_bit)if (soft_interrupt_functions[vec] != nullptr) continue;
        if (vec >= ipi_vecs::IPI_RESCHED && vec <= SUPRIOUS_INTERRUPT) continue;
        if (slice[vec].func == nullptr) break;
    }
    if (vec > 255)
        return -ENOSPC;
        slice[vec] = *token;
    }

    return vec;
}

/* ===================================================================
 * 统一外部接口 (IDT/FRED 切换点)
 * =================================================================== */
extern "C" int out_interrupt_vec_alloc(interrupt_token_t* token,
                                       uint32_t processor_id)
{
    return vec_demux::alloc_vec(token, processor_id);
}
extern "C" int out_interrupt_vec_alloc_by_apicid(interrupt_token_t* token,
                                                 uint32_t x2_apicid)
{
    return vec_demux::alloc_vec_by_apicid(token, x2_apicid);
}
extern "C" int out_interrupt_vec_free(uint8_t vec, uint32_t processor_id)
{
    return vec_demux::free_vec(vec, processor_id);
}
extern "C" int out_interrupt_vec_get(uint8_t vec,
                                     uint32_t processor_id,
                                     interrupt_token_t** out)
{
    return vec_demux::get_vec(vec, processor_id, out);
}
