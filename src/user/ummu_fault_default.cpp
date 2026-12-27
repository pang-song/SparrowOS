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
#include <cerrno>

#include "memory/AddresSpace.h"          /* AddressSpace / vm_interval / pgaccess */
#include "memory/main_phyaddr_access_window.h"   /* PHYACC_VA（文件尾前缀拷贝） */
#include "ummu/ummu.h"                    /* interval / proxy / fetch_page */
#include "ummu/ensure.h"                  /* ummu_faultin_page（可返回补页核心） */
#include "boot/boot_cfg.h"                /* boot_cfg_view() */
#include "boot/boot_cfg_view.h"           /* knob_bool */
#include "boot/panic_v2.h"                /* panic_v2（dev-mode swap-in I/O 失败） */

namespace {

/* S3b：present 写 fault 放行后的 handler 验证（draft §3.5）。
 * 只接受 CONTENT_PRIVATE_FILE 绑定下：
 *   · 合法 BORROWED alias（源仍 RESIDENT order=0）→ 进入 CoW；
 *   · 或合法 RESIDENT owned（同一页的并发 CoW 已由别的线程提交，复用胜者；
 *     handler 随后走 chunk_cow_break 的 owned 快路径并写回可写 PTE）。
 * 其它状态（无记录/坏 alias/非 private host）返回 false → 原 kill 口径。 */
/* 开发期策略（swap_design_draft §14 / swap_engine.md §5）：#PF 侧收到 swap-in
 * I/O 失败（-EIO 且 chunk 仍 SWAPPED）时，可在配置 vm.swap.fault_panic=1 下
 * 直接 panic 自爆（不杀进程、不退化零页）。默认关闭（0）；缺省/非法均不 panic。 */
bool swap_fault_panic_configured()
{
    bool v = false;
    if (knob_bool(boot_cfg_view(), "vm.swap.fault_panic", &v)) return v;
    return false;
}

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

[[noreturn]] void ummu_fault_default(const ummu_fault_ctx_t* ctx)
{
    if (ctx == nullptr) {
        ummu_fault_kill_current(ctx, -EFAULT);
    }

    /* raw #PF body 取得的 interval 只用作生命周期租约；进入 priv shadow
     * 后重新查找当前 VA，避免 split / munmap 后继续解引用旧 binding。当前
     * interval 若与 raw 快照相同就复用原租约，否则为新 interval 取租约。 */
    ummu_interval_t* original =
        (ctx->interval_held ? ctx->interval : nullptr);
    ummu_interval_t* held_iv = nullptr;
    content_host_t* host = nullptr;
    uint64_t host_off = 0;
    uint64_t bytes = 0;
    uint64_t vbase = 0;
    uint64_t vend = 0;
    pgaccess prot{};

    if (ctx->vm == nullptr || ctx->as == nullptr) {
        if (original != nullptr) ummu_interval_put(original);
        ummu_fault_ctx_t work = *ctx;
        work.interval = nullptr;
        work.interval_held = false;
        ummu_fault_kill_current(&work, -EFAULT);
    }

    {
        spinrwlock_interrupt_about_read_guard g(ctx->vm->lock);
        ummu_interval_t* iv = ctx->vm->find_by_vaddr(ctx->vaddr);
        if (iv != nullptr && iv->fault != nullptr) {
            if (iv == original) {
                held_iv = iv;
            } else if (ummu_interval_try_hold(iv)) {
                held_iv = iv;
            }
        }
        if (held_iv != nullptr) {
            binding_t* b = held_iv->find_binding(ctx->vaddr);
            if (b == nullptr || b->host == nullptr ||
                ummu_host_get(b->host) < 0) {
                ummu_interval_put(held_iv);
                held_iv = nullptr;
            } else {
                host     = b->host;
                host_off = b->host_off;
                bytes    = b->bytes;
                vbase    = b->vbase;
                vend     = held_iv->vend;
                prot     = held_iv->prot;
            }
        }
    }
    if (original != nullptr && original != held_iv)
        ummu_interval_put(original);
    if (held_iv == nullptr || host == nullptr) {
        ummu_fault_ctx_t work = *ctx;
        work.interval = nullptr;
        work.interval_held = false;
        ummu_fault_kill_current(&work, -EFAULT);
    }

    ummu_fault_ctx_t work = *ctx;
    work.interval = held_iv;
    work.interval_held = true;

    /* ── 1. 快照 binding / interval 的值，交给可返回的补页核心 ──
     * 核心完成 chunk_load_or_found / chunk_cow_break → 几何裁剪 →
     * ummu_chunk_map；#PF 侧只负责把结果翻译成 terminal（resume / kill）。
     * 输入全是快照值，核心不解引用 interval / binding 裸指针。 */
    const bool write_fault = ummu_pf_is_write(work.errcode);
    if (ummu_pf_is_present(ctx->errcode) && write_fault) {
        /* S3b present 写 fault（PF-cow 放行）：验证确为私有文件借用 alias
         * （或并发 CoW 胜者 owned），失败按原 kill 口径。 */
        const uint64_t off =
            (work.vaddr - vbase + host_off) & ~0xFFFull;
        if (!present_write_target_valid(host, off)) {
            (void)ummu_host_put(host);
            ummu_interval_put(held_iv);
            work.interval = nullptr;
            work.interval_held = false;
            ummu_fault_kill_current(&work, -EFAULT);
        }
    }

    ummu_faultin_req req{};
    req.as          = work.as;
    req.host        = host;
    req.vbase       = vbase;
    req.bytes       = bytes;
    req.host_off    = host_off;
    req.vend        = vend;
    req.vaddr       = work.vaddr;
    req.prot        = prot;
    req.write_fault = write_fault;

    ummu_chunk_map_result res{};
    const int mk = ummu_faultin_page(&req, &res);
    if (mk < 0) {
        if (mk == -EIO && swap_fault_panic_configured()) {
            const uint64_t off =
                (work.vaddr - vbase + host_off) & ~0xFFFull;
            bool swap_failed = false;
            if (host != nullptr) {
                spinlock_interrupt_about_guard g(host->lock);
                chunk* c = content_host_tree(host)->pages.find(off);
                swap_failed = (c != nullptr &&
                               c->state() == ummu::chunk_state::swapped &&
                               !c->has_flag(ummu::chunk_flags::kOnDma));
            }
            if (swap_failed) {
                panic_v2(nullptr,
                         "ummu fault: swap-in I/O failure off=0x%llx rc=-EIO",
                         static_cast<unsigned long long>(off));
            }
        }
        (void)ummu_host_put(host);
        ummu_interval_put(held_iv);
        work.interval = nullptr;
        work.interval_held = false;
        ummu_fault_kill_current(&work, mk);
    }

    (void)ummu_host_put(host);
    ummu_interval_put(held_iv);
    work.interval = nullptr;
    work.interval_held = false;

    /* ── 3. 映射已建立：回用户态重试故障指令（不返回）── */
    ummu_fault_resume_user(&work);
}
