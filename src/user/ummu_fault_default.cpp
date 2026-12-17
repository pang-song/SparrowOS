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
#include "ummu/ensure.h"                  /* ummu_faultin_page（可返回补页核心） */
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

/* S3b：present 写 fault 放行后的 handler 验证（draft §3.5）。
 * 只接受 CONTENT_PRIVATE_FILE 绑定下：
 *   · 合法 BORROWED alias（源仍 RESIDENT order=0）→ 进入 CoW；
 *   · 或合法 RESIDENT owned（同一页的并发 CoW 已由别的线程提交，复用胜者；
 *     handler 随后走 chunk_cow_break 的 owned 快路径并写回可写 PTE）。
 * 其它状态（无记录/坏 alias/非 private host）返回 false → 原 kill 口径。 */
bool present_write_target_valid(content_host_t* h, uint64_t off)
{
    if (h == nullptr || h->klass != CONTENT_PRIVATE_FILE) return false;
    spinlock_interrupt_about_guard g(h->lock);
    chunk* c = content_host_tree(h)->pages.find(off);
    if (c == nullptr) return false;
    if (c->state() == ummu::chunk_state::borrowed) {
        chunk* s = chunk_borrow_source(*c);
        return s != nullptr && s->state() == ummu::chunk_state::resident &&
               s->real_address != 0 && s->order() == 0 &&
               c->real_address != 0;
    }
    if (c->state() == ummu::chunk_state::resident) return c->real_address != 0;
    return false;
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

    /* ── 2. 快照 binding / interval 的值，交给可返回的补页核心 ──
     * 核心完成 chunk_load_or_found / chunk_cow_break → 几何裁剪 →
     * ummu_chunk_map；#PF 侧只负责把结果翻译成 terminal（resume / kill）。
     * 输入全是快照值，核心不解引用 interval / binding 裸指针。 */
    const bool write_fault = ummu_pf_is_write(ctx->errcode);
    if (ummu_pf_is_present(ctx->errcode) && write_fault) {
        /* S3b present 写 fault（PF-cow 放行）：验证确为私有文件借用 alias
         * （或并发 CoW 胜者 owned），失败按原 kill 口径。 */
        const uint64_t off =
            (ctx->vaddr - b->vbase + b->host_off) & ~0xFFFull;
        if (!present_write_target_valid(b->host, off)) {
            ummu_fault_kill_current(ctx, fault_efault_kurd());
        }
    }

    ummu_faultin_req req{};
    req.as          = ctx->as;
    req.host        = b->host;
    req.vbase       = b->vbase;
    req.bytes       = b->bytes;
    req.host_off    = b->host_off;
    req.vend        = ctx->interval->vend;
    req.vaddr       = ctx->vaddr;
    req.prot        = ctx->interval->prot;
    req.write_fault = write_fault;

    ummu_chunk_map_result res{};
    KURD_t mk = ummu_faultin_page(&req, &res);
    if (error_kurd(mk)) {
        ummu_fault_kill_current(ctx, mk);
    }

    /* ── 3. 映射已建立：回用户态重试故障指令（不返回）── */
    ummu_fault_resume_user(ctx);
}
