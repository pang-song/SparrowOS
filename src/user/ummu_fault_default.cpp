/* ════════════════════════════════════════════════════════════════════════
 * user/ummu_fault_default.cpp — 默认 interval handler（#PF 上呼的默认策略）
 *
 * 定位：interval->fault 的缺省实现。raw #PF body 已完成现场归档
 * （vaddr / errcode / 归属链进 ummu_fault_ctx_t），本文件只做一件事：
 *   find_binding → chunk_load_or_found（产 pin 的 chunk）
 *                → ummu_chunk_map（写页表 + 记账 + 解 pin）→ resume / kill。
 *
 * 契约（ummu/fault.h）：本函数 [[noreturn]]，没有返回帧；成功与失败都靠
 * terminal helper 表达：
 *   · 映射已建立 → ummu_fault_resume_user()（单条 iretq 回 ring3 重试）；
 *   · 任何一步失败 → ummu_fault_kill_current()（按 fault 语义收割当前进程）。
 *
 * 纪律：
 *   · 只在「命中绑定」的那一页上按需补页；不整窗预取。
 *   · chunk_load_or_found 只产 chunk，不装 PTE；PTE 的 cache 属性由
 *     interval->prot 决定 —— 映射时用 ctx->interval->prot。
 *   · 不碰 uctx 的 RIP：映射只让故障指令重试，不搬指令流。
 *   · 取页是 **get-or-fill + pin**：已有 RESIDENT chunk 时对真身 pin_count++
 *     后返回指针（不拷贝、不重复分配）。pin 的消费统一走 ummu_chunk_map；
 *     只有映射前置检查失败（还没写页表）才手工 ummu_chunk_put(..., 0)。
 *   · 映射粒度跟随 chunk->order：2^order 页。从 chunk 基址起算，按 binding
 *     与 interval->vend 裁剪后整块提交；PD/512 项分段由 AddressSpace 内部
 *     处理，不在本文件手写循环。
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
    binding_t* b = ctx->interval->find_binding(ctx->vaddr);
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
     * CR2 是页内任意字节地址，不是页基址；chunk_load_or_found 的契约要求
     * 4K 对齐，这里必须 & ~0xFFF。vpn 映射本来就用 vaddr>>12，所以两者一致。 */
    const uint64_t off =
        (ctx->vaddr - b->vbase + b->host_off) & ~0xFFFull;

    /* ── 3. 按需取页：走 host.ops->chunk_load_or_found 产出 chunk（H1-b）。
     * 语义是 get-or-fill + pin：成功返回已 pin 的真身，失败返回 nullptr 并
     * 在 k 里给出 KURD；命中已有 RESIDENT chunk 时不拷贝、不重复分配。 */
    chunk* c = nullptr;
    KURD_t k{};
    c = b->host->ops->chunk_load_or_found(b->host, off, &k);
    if (c == nullptr) {
        ummu_fault_kill_current(ctx, k);
    }

    /* ── 4. 映射粒度跟随 chunk->order ──
     * 从 chunk 基址起算（不能从故障页起算：order>0 时故障页可能是块中段）。
     *
     * 裁剪按**页粒度**，不能按 binding 的字节端点：PT_LOAD 末段 / 小 BSS 的
     * binding.bytes 常常不足一页（例如 0x18），按字节交集会算出 npages=0。
     * 上界取三个东西的最小值：
     *   · chunk 覆盖 [coff, coff+2^(12+order))；
     *   · binding 的结束页（字节端点向上取整到 4K）；
     *   · interval 的 vend（VMA 页边界，不能映出本 VMA）。
     * 下界取 chunk 基址与 binding 起点页的较大者。 */
    /* 防御：order 由分配器给出，超出页表最大粒度就视为坏 chunk（避免移位 UB）。 */
    if (c->order > 18) {
        ummu_chunk_put(b->host, c, 0);
        ummu_fault_kill_current(ctx, fault_efault_kurd());
    }
    const uint64_t cbytes = 1ull << (12 + c->order);
    const uint64_t coff   = off & ~(cbytes - 1);
    const uint64_t cphys  = c->real_address & ~(cbytes - 1);

    /* binding 的 host 起点必须页对齐（ummu_bind 已校验），这里按页取整计算。 */
    const uint64_t b_lo = b->host_off;
    const uint64_t b_hi = (b->host_off + b->bytes + 0xFFFull) & ~0xFFFull;

    uint64_t lo = coff > b_lo ? coff : b_lo;
    uint64_t hi = coff + cbytes;
    if (hi > b_hi) hi = b_hi;

    uint64_t cvirt = b->vbase + (lo - b->host_off);
    if (hi > lo && cvirt + (hi - lo) > ctx->interval->vend) {
        hi = lo + (ctx->interval->vend - cvirt);
    }
    if (hi <= lo) {
        /* 不该发生：故障页本身就在 binding 内。按内核 bug 处理，别静默恢复。 */
        ummu_chunk_put(b->host, c, 0);
        ummu_fault_kill_current(ctx, fault_efault_kurd());
    }
    uint64_t ppn = (cphys + (lo - coff)) >> 12;

    /* 整块一次提交：AddressSpace 内部按 4K/2M/1G 与 512 项边界自行分段，
     * ummu_chunk_map 在同一次调用里完成「写页表 → 记账 → 解除 pin」。
     * 失败也可能已经写入部分页表，所以之后不能再 put。 */
    ummu_chunk_map_req req{};
    req.as        = ctx->as;
    req.host      = b->host;
    req.c         = c;
    req.vbase     = cvirt;
    req.phys_base = ppn << 12;
    req.npages    = (hi - lo) >> 12;
    req.prot      = ctx->interval->prot;

    ummu_chunk_map_result res{};
    KURD_t mk = ummu_chunk_map(&req, &res);
    if (error_kurd(mk)) {
        ummu_fault_kill_current(ctx, mk);
    }

    /* ── 5. 映射已建立：回用户态重试故障指令（不返回）── */
    ummu_fault_resume_user(ctx);
}
