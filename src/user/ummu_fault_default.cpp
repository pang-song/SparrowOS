/* ════════════════════════════════════════════════════════════════════════
 * user/ummu_fault_default.cpp — 默认 interval handler（#PF 上呼的默认策略）
 *
 * 定位：interval->fault 的缺省实现。raw #PF body 已完成现场归档
 * （vaddr / errcode / 归属链进 ummu_fault_ctx_t），本文件只做一件事：
 *   find_binding → host.ops->fault（产 chunk） → 单页 enable → resume / kill。
 *
 * 契约（ummu/fault.h）：本函数 [[noreturn]]，没有返回帧；成功与失败都靠
 * terminal helper 表达：
 *   · 映射已建立 → ummu_fault_resume_user()（单条 iretq 回 ring3 重试）；
 *   · 任何一步失败 → ummu_fault_kill_current()（按 fault 语义收割当前进程）。
 *
 * 纪律：
 *   · 只在「命中绑定」的那一页上按需补页；不整窗预取。
 *   · fault 只产 chunk，不装 PTE；PTE 的 cache 属性最终由 interval->prot
 *     决定 —— 映射时用 ctx->interval->prot。
 *   · 不碰 uctx 的 RIP：单页映射只让故障指令重试，不搬指令流。
 *   · 单页映射：npages=1，不跨 PTE 页边界、不受大页同余约束。
 * ════════════════════════════════════════════════════════════════════════ */

#include "ummu/fault.h"

#include <stdint.h>

#include "memory/AddresSpace.h"          /* AddressSpace / vm_interval / pgaccess */
#include "memory/main_phyaddr_access_window.h"   /* PHYACC_VA（文件尾前缀拷贝） */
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

/* ── 测试专用故障注入：见 ummu/fault.h ── */
namespace {
int32_t g_ummu_inject_page = -1;   // -1 = 关；>=0 = 该 VMA 页序号命中时失败
}

void ummu_fault_inject_set(int32_t page_index)
{
    __atomic_store_n(&g_ummu_inject_page, page_index, __ATOMIC_RELEASE);
}

int32_t ummu_fault_inject_get()
{
    return __atomic_load_n(&g_ummu_inject_page, __ATOMIC_ACQUIRE);
}

[[noreturn]] void ummu_fault_default(const ummu_fault_ctx_t* ctx)
{
    /* ── 1. 找本次故障地址命中的绑定；没有绑定 = 该 VMA 不可缺页 → EFAULT ── */
    proxy_node_t* b = ctx->interval->find_binding(ctx->vaddr);
    if (b == nullptr) {
        ummu_fault_kill_current(ctx, fault_efault_kurd());
    }

    /* ── 1b. 测试注入：按 VMA 内页序号命中时强制判失败（默认关）──
     * 放在绑定判定之后：只有真实可补页的路径才会被注入，语义就是「取页失败」。 */
    const int32_t inj = ummu_fault_inject_get();
    if (inj >= 0 &&
        ((ctx->vaddr - ctx->interval->vbase) >> 12) == (uint64_t)inj) {
        ummu_fault_kill_current(ctx, fault_efault_kurd());
    }

    /* ── 2. 故障地址 → proxy 窗口内偏移（按页下取整）──
     * CR2 是页内任意字节地址，不是页基址；fetch_page 的契约要求 4K 对齐，
     * 这里必须 & ~0xFFF。vpn 映射本来就用 vaddr>>12，所以两者一致。 */
    const uint64_t off =
        (ctx->vaddr - b->vbase + b->proxy_off) & ~0xFFFull;

    /* ── 3. 按需取页：走 host.ops->fault 产出 chunk（H1-b）。
     * anon 未命中的 4K 页由 fault 内部 FPA exact 分配 + 挂 chunk；
     * 文件尾私有页的 copy 前缀也已搬进 fault（语义不变）。 */
    chunk c{};
    KURD_t k = b->proxy->host.ops->fault(&b->proxy->host, off, &c);
    if (error_kurd(k)) {
        ummu_fault_kill_current(ctx, k);
    }

    /* ── 4. 只补这一页：cache 属性取 interval->prot（不是 fetch 的 cache）── */
    vm_interval mi{};
    mi.vpn    = ctx->vaddr >> 12;
    mi.ppn    = c.real_address >> 12;
    mi.npages = 1;
    mi.access = ctx->interval->prot;

    KURD_t mk = ctx->as->enable_low_half_vm_interval(mi);
    if (error_kurd(mk)) {
        ummu_fault_kill_current(ctx, mk);
    }

    /* ── 6. 映射已建立：回用户态重试故障指令（不返回）── */
    ummu_fault_resume_user(ctx);
}
