#pragma once
#include "Interrupt.h"
#include "arch/x86_64/abi/pt_regs.h"
class vec_demux{
    public:
    static void early_init();
    static void real_init();
    /*
     * 语义：在内核 token 表为目标 CPU 分配一个空闲硬件中断向量（32..255），
     *       并把调用方准备好的 token 写入该槽位。
     * 返回：
     *   成功     向量号（32..255，非负）
     *   -EINVAL  token / token->func 为空，token->func 不是内核地址，
     *            或 processor_id 越界
     *   -ENOENT  token->func 不在内核符号表中（拒绝挂到查不到出处的入口）
     *   -ENOSPC  该核 32..255 已无空闲向量
     * 失败副作用：无（不修改 token 表）。
     */
    static int alloc_vec(interrupt_token_t* token,uint32_t processor_id);
    /*
     * 语义：同 alloc_vec，但调用方给的是目标 CPU 的 x2APIC ID。
     * 返回：同 alloc_vec；-EINVAL 另含 x2APIC ID 无对应 gs_complex 的情形。
     * 失败副作用：无。
     */
    static int alloc_vec_by_apicid(interrupt_token_t* token,uint32_t x2_apicid);
    /*
     * 语义：释放目标 CPU 上指定向量并清零表项。
     * 返回：
     *   0        成功
     *   -EINVAL  vec 不在 32..255 或 processor_id 越界
     *   -ENOENT  该向量槽位当前未分配
     * 失败副作用：无。
     */
    static int free_vec(uint8_t vec,uint32_t processor_id);
    /*
     * 语义：读取目标 CPU 上指定向量的表项地址。
     * 返回：
     *   0        成功，*out 指向表项（受 tokens_lock 保护，不可长期持有）
     *   -EFAULT  out 为空
     *   -EINVAL  vec 不在 32..255 或 processor_id 越界
     *   -ENOENT  该向量槽位当前未分配
     * 失败副作用：无。
     */
    static int get_vec(uint8_t vec,uint32_t processor_id,interrupt_token_t** out);
};

constexpr uint8_t INVALID_INTERRUPT_VEC=0xFF;

// IDT 向量解复用入口 — asm vec_demux_common 调用此处
extern "C" void idt_vec_demux_entry(x64_standard_context_v2* frame);
struct ipi_package_t{
    void*arg;
    uint64_t func;//函数指针刻意转成整数以避免类型系统干预
    uint32_t id;
    bool is_apicid;
    bool is_returnable;
};
// 统一外部接口 (IDT/FRED 共用)
extern "C" int out_interrupt_vec_alloc(interrupt_token_t* token,uint32_t processor_id);
extern "C" int out_interrupt_vec_alloc_by_apicid(interrupt_token_t* token,uint32_t x2_apicid);
extern "C" int out_interrupt_vec_free(uint8_t vec,uint32_t processor_id);
extern "C" int out_interrupt_vec_get(uint8_t vec,uint32_t processor_id,interrupt_token_t** out);
extern "C" void broadcast_halt();//广播所有处理器的停机IPI
extern "C" void halt_on(uint32_t id, bool is_apicid);//is_apicid==true则id是apicid, 否则是processor_id
// 抢占式ipi结果码定义：1为成功 2为抢占失败 3为超时 4为目标不存在 
extern "C" uint64_t fly_ipi_send(ipi_package_t*package);//返回ipi结果码
extern "C" __uint128_t returnable_ipi_send(ipi_package_t*package);//高64bit是函数返回值，低64bit是ipi结果码

/* ── WP9B-2 诊断观测（只读计数，不改 RPC 语义）──
 * 只统计 returnable_ipi_send 的非成功/超时/清槽 CAS 重试分支（成功与超时
 * 路径的 slot 读写均经 cmpxchg16b 原子快照，避免 128-bit 撕裂读）；全为
 * relaxed 原子，无锁、无锁序边。
 * 消费方：AddresSpace.cpp tlb_invalidate_execute 在 deadline panic 时快照。 */
struct returnable_ipi_diag_t {
    uint64_t arm_busy;            /* 抢占 slot 失败（lo=2 BUSY）次数 */
    uint64_t timeout_total;       /* 进入 100ms 超时分支次数 */
    uint64_t timeout_late_ack;    /* 超时重检 (a) 见 lo==1 并按成功收尾次数 */
    uint64_t timeout_cleared;     /* 超时重检 (b) 确认仍是本请求并清槽次数 */
    uint64_t timeout_unexpected;  /* 超时重检非预期非零态次数（已记录并 CAS 清槽） */
    uint64_t release_cas_fail;    /* 清槽 CAS 失败重试次数（循环重读重试，不再残留） */
    uint64_t last_unexpected_lo;  /* 最近一次非预期/清槽失败时 slot 低 64 位 */
    uint64_t last_unexpected_hi;  /* 最近一次非预期/清槽失败时 slot 高 64 位 */
    uint32_t last_unexpected_id;  /* 最近一次非预期/清槽失败时目标 id */
    uint32_t last_unexpected_apic;/* 最近一次目标 id 是否 apicid */
};
extern "C" void returnable_ipi_diag_snapshot(returnable_ipi_diag_t* out);
extern "C" void returnable_ipi_diag_reset();
// 定向 resched IPI（不等待）：把 processor_id 的调度器踢一次。
// 跨核唤醒后使用；可在中断上下文调用。重复投递幂等。
extern "C" void send_resched_ipi(uint32_t processor_id);
// FRED 分发器声明 (实现在 x86_vecs_dispatch.cpp)
void fred_vec_demux_hw_dispatch(x64_standard_context_v2* frame, uint8_t vec);
void fred_vec_demux_soft_dispatch(x64_standard_context_v2* frame, uint8_t vec);
extern bool fred_support_catch_bit;