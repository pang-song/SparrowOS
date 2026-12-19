// ════════════════════════════════════════════════════════════════════════
// fpu_switch.cpp — 每任务 xstate 的切换 / #NM 懒分配 / 退出回收
//                  （0.1.0 WP2 + WP3 + WP4 的落地实现）
//
// 依据：
//   Docs/SparrowOS_user_call/fpu_0_1_0_roadmap_draft.md §2.2 / §2.3 / §5
//   Docs/SparrowOS_user_call/fpu_xstate_storage_draft.md §5.2–§5.6
//
// 分配策略：只在 #NM（nm_restore）里 kalloc，64 B 对齐；从没碰过 FPU 的任务
// 0 字节。`xsave_area != nullptr` 是「用过 FPU」的唯一判据，不额外存标志。
//
// 切换策略（storage draft §5.3）：保存急切、恢复按需、分配懒。
//   · switch_out：CR0.TS==0 且任务有区 → 保存 → 无条件 TS=1（I3 绊线）；
//   · switch_in ：有区 → XRSTOR → TS=0；无区 → TS=1；
//   · 全文件 GPR-only；xsave/xrstor 的操作数是内存区，不是向量寄存器。
// ════════════════════════════════════════════════════════════════════════

#include "Scheduler/fpu_switch.h"

#include "arch/x86_64/core_hardwares/fpu_xstate.h"   // g_fpu / area_flush_to_template
#include "Scheduler/task.h"                          // task / u_ctx_t
#include "memory/kpoolmemmgr.h"                      // kalloc / kfree
#include "log/printk.h"                              // pr_info / pr_err
#include "boot/panic_v2.h"                           // panic_v2（状态错误，不返回）

namespace fpu {

namespace {

// ── CR0.TS（Task Switched）与 FPU 族指令的薄封装（GPR-only）─────────────
constexpr uint64_t CR0_TS_BIT = 1ull << 3;

inline uint64_t read_cr0()
{
    uint64_t v;
    asm volatile("mov %%cr0, %0" : "=r"(v));
    return v;
}

inline bool ts_set()
{
    return (read_cr0() & CR0_TS_BIT) != 0;
}

// 读-改-写：只动 TS 位，保留 CR0 其余位（WP/AM/MP/NE...）。
inline void set_ts(bool on)
{
    uint64_t cr0 = read_cr0();
    if (on) cr0 |=  CR0_TS_BIT;
    else    cr0 &= ~CR0_TS_BIT;
    asm volatile("mov %0, %%cr0" : : "r"(cr0) : "memory");
}

// RFBM = 当前 XCR0（IA32_XSS 恒 0，见 WP1 boot_probe_bsp）。传 0 会什么都不存。
inline void insn_xsave(void* area, uint64_t mask)
{
    asm volatile("xsave (%0)"
                 : : "r"(area), "a"((uint32_t)mask), "d"((uint32_t)(mask >> 32))
                 : "memory");
}

inline void insn_xsaveopt(void* area, uint64_t mask)
{
    asm volatile("xsaveopt (%0)"
                 : : "r"(area), "a"((uint32_t)mask), "d"((uint32_t)(mask >> 32))
                 : "memory");
}

inline void insn_xsaves(void* area, uint64_t mask)
{
    asm volatile("xsaves (%0)"
                 : : "r"(area), "a"((uint32_t)mask), "d"((uint32_t)(mask >> 32))
                 : "memory");
}

// XRSTOR 按 XCOMP_BV[63] 自动识别标准 / 压缩格式（SDM Vol.1 §13.4.3）：
// XSAVES 写出的压缩镜像可以直接用 XRSTOR 恢复，不需要 XRSTORS。
inline void insn_xrstor(void* area, uint64_t mask)
{
    asm volatile("xrstor (%0)"
                 : : "r"(area), "a"((uint32_t)mask), "d"((uint32_t)(mask >> 32))
                 : "memory");
}

// 保存到任务区：按 boot 选定的方式（XSAVES > XSAVEOPT > XSAVE）。
inline void save_task_area(void* area)
{
    const uint64_t mask = g_fpu.xcr0;
    switch (static_cast<save_kind>(g_fpu.save_kind)) {
    case save_kind::XSAVES:   insn_xsaves(area, mask);   break;
    case save_kind::XSAVEOPT: insn_xsaveopt(area, mask); break;
    case save_kind::XSAVE:    insn_xsave(area, mask);    break;
    }
}

[[noreturn]] void fatal_not_ready(const char* who)
{
    panic_v2(nullptr, "[fpu] %s: g_fpu.ready == 0（模板未发布就碰 FPU 状态）", who);
}

} // namespace

// ── 切出：用过就存（迁移安全），然后无条件上绊线 ────────────────────────
void switch_out(task* prev)
{
    void* area = (prev != nullptr && prev->uctx != nullptr)
                     ? prev->uctx->xsave_area : nullptr;

    if (area != nullptr && !ts_set()) {
        // 只有「本片里 FPU 真被用过」（TS=0）才需要保存。TS=1 表示用户从没
        // 执行过 FPU 指令，寄存器里没有属于该任务的状态。
        if (__atomic_load_n(&g_fpu.ready, __ATOMIC_ACQUIRE) == 0)
            fatal_not_ready("switch_out");
        save_task_area(area);
    }
    // I3：无论存没存，切出即上绊线。TS 同时是「内核不许碰 FPU」的绊线。
    set_ts(true);
}

// ── 切入：有区就装，没区等 #NM ──────────────────────────────────────────
void switch_in(task* next)
{
    void* area = (next != nullptr && next->uctx != nullptr)
                     ? next->uctx->xsave_area : nullptr;

    if (area == nullptr) {
        // 从未用过 FPU：0 字节 0 周期，首条 FPU 指令触发 #NM 懒分配。
        set_ts(true);
        return;
    }

    if (!ts_set()) {
        // 有区却 TS==0：说明状态可能已在寄存器里（重复恢复），或上次切出漏了
        // TS=1。0.1.0 这是 bug，不静默——否则会掩盖「谁的 XSAVES 没写回」。
        panic_v2(nullptr,
                 "[fpu] switch_in: area present but TS already clear "
                 "(double restore / missing switch_out) tid=%llu",
                 (unsigned long long)next->get_tid());
    }

    if (__atomic_load_n(&g_fpu.ready, __ATOMIC_ACQUIRE) == 0)
        fatal_not_ready("switch_in");

    // XRSTOR 自身受 CR0.TS 约束：TS=1 时执行 XRSTOR 会再触发 #NM
    //（2026-12-09 KVM 实测 ring0 #NM，RIP 正好落在 xrstor；TCG 不报 = 放水）。
    // 必须先清 TS，再 XRSTOR。
    set_ts(false);
    insn_xrstor(area, g_fpu.xcr0);
}

// ── #NM：懒分配 + 模板重灌 + XRSTOR + 清 TS ────────────────────────────
bool nm_restore(task* t)
{
    if (__atomic_load_n(&g_fpu.ready, __ATOMIC_ACQUIRE) == 0)
        fatal_not_ready("nm_restore");
    if (t == nullptr || t->uctx == nullptr)
        return false;   // 调用方（#NM ring3）已做归属链自证；防御性返回

    void* area = t->uctx->xsave_area;
    if (area == nullptr) {
        // 只有这里分配。size class = 全局档位（XSAVES=cmp_size，否则 std_size）。
        // 64 B 对齐：kpool 的 addr = vbase + (bit_idx+1)*8；align_log2=6 时
        // 它把 (bit_idx+1) 对齐到 8 的倍数（align_shift = 6-3 = 3），
        // 且 vbase 是页对齐堆基址 ⇒ 用户指针天然 64 B 对齐。
        result_t alloc_out{};
        const alloc_flags_t flags = {
            .is_when_realloc_force_new_addr   = false,
            .align_require_log2               = 6,
        };
        void* p = kpoolmemmgr_t::kalloc(g_fpu.area_size, alloc_out.kernel_result, flags);
        // kalloc 的失败契约（kpoolmemmgr.cpp::kalloc 全部失败出口）：
        // 一律 no_succes_report = 失败结果且返回 nullptr；成功出口只可能
        // 在 success_all(contain) 时返回非空。所以 nullptr 已足够判失败，
        // 再并上 result 字段检查是防御性双判据。失败时不要 kfree（未分配）。
        if (p == nullptr || alloc_out.kernel_result.result >= result_code::FAIL) {
            pr_err("[fpu] lazy alloc failed tid=%llu size=%u result=%u reason=%u\n",
                   (unsigned long long)t->get_tid(),
                   (unsigned)g_fpu.area_size,
                   (unsigned)alloc_out.kernel_result.result,
                   (unsigned)alloc_out.kernel_result.reason);
            return false;    // #NM 侧走斩杀，不 panic 整机（R6）
        }
        if (((uint64_t)p & 63ull) != 0) {
            // 对齐假设被破坏 = 分配器语义变了或 size class 越界，不能继续。
            kpoolmemmgr_t::kfree(p);
            panic_v2(nullptr,
                     "[fpu] lazy alloc not 64B aligned: p=0x%llx tid=%llu",
                     (unsigned long long)(uint64_t)p,
                     (unsigned long long)t->get_tid());
        }

        // 重灌模板：新任务从「初始 xstate」开始，不信任旧区内容。
        area_flush_to_template(p);
        t->uctx->xsave_area = p;
        t->uctx->xsave_size = g_fpu.area_size;
        // 局部 area 必须同步到新指针：下面的 XRSTOR 用它作操作数，保持
        // nullptr 会从 0 地址恢复 → #GP/#PF（首次 #NM 必踩）。
        area = p;

        // 可查询账本：异常上下文的 pr_* 不进 kshell 的 exec_log_slice，
        // 测试用它判「恰好一次懒分配」。累加用 relaxed 即可（单写者路径，
        // 读端只做诊断）。
        __atomic_add_fetch(&g_fpu.lazy_allocs, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_fpu.lazy_bytes, g_fpu.area_size, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_fpu.live_areas, 1, __ATOMIC_RELAXED);

        // 每个任务恰好一条：area 非空时不再走这里（复用已有区）。
        pr_notice("[fpu] lazy alloc tid=%llu size=%u\n",
                (unsigned long long)t->get_tid(), (unsigned)g_fpu.area_size);
    }

    // 装入后清 TS，iret 重试被中断的那条 FPU 指令。
    // 顺序不能反：XRSTOR 自身受 CR0.TS 约束，TS=1 时执行会再 #NM
    //（KVM 实测；TCG 不报）。先清 TS，再 XRSTOR。
    set_ts(false);
    insn_xrstor(area, g_fpu.xcr0);
    return true;
}

// ── 退出：整区清零（裸字节区）→ 回 slab → 置空 ──────────────────────────
void free_task_area(task* t)
{
    if (t == nullptr || t->uctx == nullptr) return;
    void* area = t->uctx->xsave_area;
    if (area == nullptr) return;

    // 清零挡的是「残留 state 被调试/转储捞走」（storage draft §5.6）；
    // 这是裸字节区（xstate 镜像），不是对象，允许 __builtin_memset。
    __builtin_memset(area, 0, t->uctx->xsave_size);
    kpoolmemmgr_t::kfree(area);
    t->uctx->xsave_area = nullptr;
    t->uctx->xsave_size = 0;
    __atomic_sub_fetch(&g_fpu.live_areas, 1, __ATOMIC_RELAXED);
}

} // namespace fpu
