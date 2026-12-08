/* ════════════════════════════════════════════════════════════════════════
 * user/ummu_fault_default.cpp — 默认 interval handler（#PF 上呼的默认策略）
 *
 * 定位：interval->fault 的缺省实现。raw #PF body 已完成现场归档
 * （vaddr / errcode / 归属链进 ummu_fault_ctx_t），本文件只做一件事：
 *   find_binding → ummu_proxy_fetch_page → 单页 enable → resume / kill。
 *
 * 契约（ummu/fault.h）：本函数 [[noreturn]]，没有返回帧；成功与失败都靠
 * terminal helper 表达：
 *   · 映射已建立 → ummu_fault_resume_user()（单条 iretq 回 ring3 重试）；
 *   · 任何一步失败 → ummu_fault_kill_current()（按 fault 语义收割当前进程）。
 *
 * 纪律：
 *   · 只在「命中绑定」的那一页上按需补页；不整窗预取。
 *   · fetch 的 out_cache 只是「默认提示」（anon 恒 WB），PTE 的 cache 属性
 *     最终由 interval->prot 决定 —— 所以映射时用 ctx->interval->prot，
 *     不用 fetch 返回的 cache。
 *   · 不碰 uctx 的 RIP：单页映射只让故障指令重试，不搬指令流。
 *   · 单页映射：npages=1，不跨 PTE 页边界、不受大页同余约束。
 * ════════════════════════════════════════════════════════════════════════ */

#include "ummu/fault.h"

#include <stdint.h>

#include "memory/AddresSpace.h"          /* AddressSpace / vm_interval / pgaccess */
#include "ummu/ummu.h"                    /* interval / proxy / fetch_page */
#include "abi/os_error_definitions.h"     /* KURD_t / module_code / result_code */

namespace {

/* ── 「命中 VMA 却无绑定」的 EFAULT 类 KURD（草案，待设计方编入 UMMU 事件表）──
 * module / location 与 src/ummu/ummu.cpp 的 UMMU 拓扑一致（VMM + 34）；
 * event 8 是 fault 路径自用码，reason 直接取 errno EFAULT(14)，
 * 只用于 kill 时留证（ummu_fault_kill_current 只打印 kurd_get_raw）。 */
constexpr uint8_t  UMMU_LOCATION_CODE = 34;
constexpr uint8_t  UMMU_EVENT_FAULT   = 8;
constexpr uint16_t ERRNO_EFAULT       = 14;

KURD_t fault_efault_kurd()
{
    /* 7 参构造：result, reason, module_code, mod_loc, event, level, domain */
    return KURD_t(result_code::FAIL, ERRNO_EFAULT, module_code::VMM,
                  UMMU_LOCATION_CODE, UMMU_EVENT_FAULT,
                  level_code::ERROR, err_domain::USER);
}

} // namespace

[[noreturn]] void ummu_fault_default(const ummu_fault_ctx_t* ctx)
{
    /* ── 1. 找本次故障地址命中的绑定；没有绑定 = 该 VMA 不可缺页 → EFAULT ── */
    proxy_node_t* b = ctx->interval->find_binding(ctx->vaddr);
    if (b == nullptr) {
        ummu_fault_kill_current(ctx, fault_efault_kurd());
    }

    /* ── 2. 故障地址 → proxy 窗口内偏移（按页下取整）──
     * CR2 是页内任意字节地址，不是页基址；fetch_page 的契约要求 4K 对齐，
     * 这里必须 & ~0xFFF。vpn 映射本来就用 vaddr>>12，所以两者一致。 */
    const uint64_t off =
        (ctx->vaddr - b->vbase + b->proxy_off) & ~0xFFFull;

    /* ── 3. 按需取页（anon：未命中的 4K 页在此 FPA exact 分配 + 挂 chunk）── */
    uint64_t paddr = 0;
    cache_strategy_t cache = WB;   /* 仅 out 提示，不参与 PTE 权限/属性 */
    KURD_t k = ummu_proxy_fetch_page(b->proxy, off,
                                     ummu_pf_is_write(ctx->errcode),
                                     &paddr, &cache);
    if (error_kurd(k)) {
        ummu_fault_kill_current(ctx, k);
    }

    /* ── 4. 只补这一页：cache 属性取 interval->prot（不是 fetch 的 cache）── */
    vm_interval mi{};
    mi.vpn    = ctx->vaddr >> 12;
    mi.ppn    = paddr >> 12;
    mi.npages = 1;
    mi.access = ctx->interval->prot;

    KURD_t mk = ctx->as->enable_low_half_vm_interval(mi);
    if (error_kurd(mk)) {
        ummu_fault_kill_current(ctx, mk);
    }

    /* ── 5. 映射已建立：回用户态重试故障指令（不返回）── */
    ummu_fault_resume_user(ctx);
}
