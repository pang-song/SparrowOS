// ════════════════════════════════════════════════════════════════════════
// fpu_xstate.cpp — FPU 解禁的 boot 地基（0.1.0 / WP1）
//
// 依据：Docs/SparrowOS_user_call/fpu_xstate_storage_draft.md §5.0/§5.1/§5.8
//       Docs/SparrowOS_user_call/fpu_0_1_0_roadmap_draft.md §2.1
//
// 三件事：
//   ① CPUID 硬门槛（kernel 侧再断言 init 已查过的位）；
//   ② XCR0 剪枝 + XSETBV + 自检；
//   ③ 用「与热路径同族」的保存指令生成初始模板，发布 g_fpu。
//
// 本文件全程 GPR-only：fninit / ldmxcsr[mem] / xsave(s)[mem] 都不带向量
// 寄存器操作数，`-mgeneral-regs-only` 之外还有 CI 的反汇编门禁兜底。
// 每任务分配 / 切换 / #NM 不在本文件（WP2-WP4）。
// ════════════════════════════════════════════════════════════════════════

#include "arch/x86_64/core_hardwares/fpu_xstate.h"

#include "arch/x86_64/cpuid_intel.h"                  // fast_get_processor_id
#include "log/init_printk.h"                          // 启动期日志（AP 可调用）
#include "init/init_fatal.h"                          // boot 阶段收尸
#include "abi/src_loc.h"                              // SRC_LOC()
#include "Scheduler/task.h"                           // area_is_used 的 task 定义

namespace fpu {

// g_fpu 放 .bss：不依赖 C++ 全局构造（宪法 §3.4）。BSP 唯一写者。
global_t g_fpu;

namespace {

// ── 常量 ────────────────────────────────────────────────────────────────
// IA32_XSS 未收进 msr:: 命名空间（目前只有这里用，避免为单点扩共享头）。
// 语义：监督态组件列表；0.1.0 一律置 0（PT/CET/UINTR 不进用户任务区）。
constexpr uint32_t IA32_XSS_MSR = 0xDA0;

// XCR0 用户组件位的全集（本代允许的比特）：x87/SSE/AVX + AVX-512 三件套。
constexpr uint64_t XCR0_CORE_BITS  = (1ull << 0) | (1ull << 1) | (1ull << 2);
constexpr uint64_t XCR0_AVX512_BITS = (1ull << 5) | (1ull << 6) | (1ull << 7);

// 标准格式 legacy 区（512 B FXSAVE 区 + 64 B XSAVE header）。压缩格式同样
// 以此为起点累加各组件大小（SDM XSAVES Operation：NEXT_FEATURE_OFFSET := 576）。
constexpr uint32_t XSAVE_LEGACY_BYTES = 576;

// 模板区容量。P3（AVX-512）标准格式 2688 B 是当前上限；AMX 未开，不会更大。
// 这里取 4 KiB 整，留出下一代的余量，同时不浪费太多 .bss。
constexpr uint32_t TEMPLATE_CAPACITY = 4096;

// 模板本体：64 B 对齐（XSAVE 区硬要求，未对齐 #GP），.bss 静态分配。
//
// 为什么用 .bss 而不是 FPA 页：
//   · 它生命周期 = 内核，大小固定且可静态断言，没有"分配失败怎么办"的路径；
//   · 不依赖 FPA/PHYACC 就绪，boot_probe_bsp 的插入位置更自由；
//   · 4 KiB 的 .bss 对内核镜像可忽略，换来一条更短的失败面。
alignas(64) uint8_t g_template_area[TEMPLATE_CAPACITY];

// MXCSR 初始值：0x1F80 = 所有异常屏蔽 + 默认舍入 + FTZ/DAZ 关（SDM 复位值）。
constexpr uint32_t MXCSR_INIT = 0x1F80u;
const uint32_t g_mxcsr_init = MXCSR_INIT;

// ── CPUID / 控制寄存器薄封装（GPR-only）────────────────────────────────
inline void cpuid_raw(uint32_t leaf, uint32_t sub,
                      uint32_t& a, uint32_t& b, uint32_t& c, uint32_t& d)
{
    a = leaf;
    c = sub;
    asm volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
}

inline uint64_t read_cr0()
{
    uint64_t v;
    asm volatile("mov %%cr0, %0" : "=r"(v));
    return v;
}

inline void write_cr0(uint64_t v)
{
    asm volatile("mov %0, %%cr0" : : "r"(v) : "memory");
}

inline uint64_t read_cr4()
{
    uint64_t v;
    asm volatile("mov %%cr4, %0" : "=r"(v));
    return v;
}

inline uint64_t read_xcr0()
{
    uint32_t lo, hi;
    asm volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
    return ((uint64_t)hi << 32) | lo;
}

inline void write_xcr0(uint64_t v)
{
    asm volatile("xsetbv"
                 : : "c"(0), "a"((uint32_t)v), "d"((uint32_t)(v >> 32))
                 : "memory");
}

// 模板生成用的保存指令。mask 必须是 RFBM = XCR0（IA32_XSS=0）。
// XSAVES 的 RFBM = (XCR0|IA32_XSS) AND EDX:EAX，传 0 会什么都不存。
inline void insn_xsave(void* area, uint64_t mask)
{
    asm volatile("xsave (%0)"
                 : : "r"(area), "a"((uint32_t)mask), "d"((uint32_t)(mask >> 32))
                 : "memory");
}

inline void insn_xsaves(void* area, uint64_t mask)
{
    asm volatile("xsaves (%0)"
                 : : "r"(area), "a"((uint32_t)mask), "d"((uint32_t)(mask >> 32))
                 : "memory");
}

// ── 失败收尸：打印一句人话，再 halt ────────────────────────────────────
[[noreturn]] void fatal(const char* what)
{
    init_printk("[fpu] FATAL: %s", what);
    init_fatal::halt(SRC_LOC());
}

const char* save_kind_name(uint32_t k)
{
    switch (static_cast<save_kind>(k)) {
    case save_kind::XSAVES:   return "XSAVES";
    case save_kind::XSAVEOPT: return "XSAVEOPT";
    case save_kind::XSAVE:    return "XSAVE";
    }
    return "?";
}

uint64_t align_up_64(uint64_t v) { return (v + 63ull) & ~63ull; }

// 由 CPUID.0D.0:EAX（用户态支持位）推出本代的 XCR0 剪枝掩码。
//
// AVX-512 三位（opmask / ZMM_Hi256 / Hi16_ZMM）必须**同时**满足：
//   · CPUID.0D.0:EAX 报 bits 5/6/7 全支持（不可只开一半）；
//   · CPUID.7.0:EBX[16]（AVX512F）为 1。
// 设计方口径（roadmap §5.0）：AVX-512 是「有就三个一起开、没有就停在 P2」的
// 动态档，不是门槛；所以 EBX[16]=0 时不允许开这三位。若 0D.0:EAX 报了它们
// 却没有 AVX512F，属于 CPUID 自相矛盾 → 由 *inconsistent 报告，调用方 fatal。
uint64_t prune_xcr0(uint32_t supported_low, bool avx512f, bool* inconsistent)
{
    uint64_t m = XCR0_CORE_BITS;
    uint64_t avx512 = (uint64_t)supported_low & XCR0_AVX512_BITS;
    const bool all_three = (avx512 == XCR0_AVX512_BITS);
    const bool enable    = all_three && avx512f;
    if (inconsistent) *inconsistent = (avx512 != 0) && !enable;
    if (enable) m |= XCR0_AVX512_BITS;
    return m;
}

// 按剪枝掩码逐组件累加压缩格式容量（SDM：不能拿标准偏移当压缩偏移）。
uint32_t compute_cmp_size(uint64_t xcr0)
{
    uint64_t cmp = XSAVE_LEGACY_BYTES;
    for (uint32_t i = 2; i < 64; ++i) {
        if (((xcr0 >> i) & 1ull) == 0) continue;
        uint32_t a, b, c, d;
        cpuid_raw(0x0D, i, a, b, c, d);   // EAX=size, EBX=标准偏移, ECX[1]=64B 对齐
        uint64_t sz = a;
        if (c & (1u << 1)) cmp = align_up_64(cmp);
        cmp += sz;
    }
    return (uint32_t)cmp;
}

// 由组件标准偏移/大小推算标准格式总量，用于自检 CPUID.0D.0:EBX。
// 只算 i>=2；legacy 区（含 header）固定 576 B。
uint64_t compute_std_size(uint64_t xcr0)
{
    uint64_t std = XSAVE_LEGACY_BYTES;
    for (uint32_t i = 2; i < 64; ++i) {
        if (((xcr0 >> i) & 1ull) == 0) continue;
        uint32_t a, b, c, d;
        cpuid_raw(0x0D, i, a, b, c, d);   // EBX = 标准格式偏移
        uint64_t end = (uint64_t)b + a;
        if (end > std) std = end;
    }
    return std;
}

} // namespace

// ── BSP：探测 + 剪枝 + XSETBV + 模板 + 发布 ────────────────────────────
void boot_probe_bsp()
{
    // 1. 硬门槛 —— kernel 侧再断言一次（不能假设 init 已经查过）─────────
    uint32_t a1, b1, c1, d1;
    cpuid_raw(0x01, 0, a1, b1, c1, d1);
    if ((d1 & (1u << 24)) == 0) fatal("FXSR absent (CPUID.1:EDX[24])");
    if ((d1 & (1u << 26)) == 0) fatal("SSE2 absent (CPUID.1:EDX[26])");
    if ((c1 & (1u << 26)) == 0) fatal("XSAVE absent (CPUID.1:ECX[26])");
    if ((c1 & (1u << 28)) == 0) fatal("AVX absent (CPUID.1:ECX[28])");

    uint32_t a7, b7, c7, d7;
    cpuid_raw(0x07, 0, a7, b7, c7, d7);
    if ((b7 & (1u << 5)) == 0)  fatal("AVX2 absent (CPUID.7.0:EBX[5])");
    if ((b7 & (1u << 7)) == 0)  fatal("SMEP absent (CPUID.7.0:EBX[7])");
    if ((b7 & (1u << 20)) == 0) fatal("SMAP absent (CPUID.7.0:EBX[20])");

    if ((read_cr0() & (1ull << 2)) != 0) fatal("CR0.EM set — FPU disabled");
    if ((read_cr4() & (1ull << 18)) == 0) fatal("CR4.OSXSAVE clear — baseline missing");
    if ((read_cr4() & (1ull << 22)) != 0) fatal("CR4.PKE set — PKRU should be pruned");

    // 2. XCR0 剪枝 ──────────────────────────────────────────────────────
    uint32_t a0d, b0d, c0d, d0d;
    cpuid_raw(0x0D, 0, a0d, b0d, c0d, d0d);
    if ((a0d & (uint32_t)XCR0_CORE_BITS) != (uint32_t)XCR0_CORE_BITS)
        fatal("CPUID.0D.0:EAX lacks x87/SSE/AVX supported bits");
    bool avx512_inconsistent = false;
    const bool avx512f = (b7 & (1u << 16)) != 0;   // CPUID.7.0:EBX[16] = AVX512F
    uint64_t xcr0 = prune_xcr0(a0d, avx512f, &avx512_inconsistent);
    if (avx512_inconsistent)
        fatal("AVX-512 XCR0 bits 5/6/7 without AVX512F, or only partially reported");

    // 3. IA32_XSS = 0（仅当 XSAVES 存在时该 MSR 影响保存格式）──────────────
    uint32_t a0d1, b0d1, c0d1, d0d1;
    cpuid_raw(0x0D, 1, a0d1, b0d1, c0d1, d0d1);
    const bool has_xsaves   = (a0d1 & (1u << 3)) != 0;
    const bool has_xsaveopt = (a0d1 & (1u << 0)) != 0;
    if (has_xsaves && (c0d1 | d0d1) != 0) {
        wrmsr_func(IA32_XSS_MSR, 0);
        if (rdmsr(IA32_XSS_MSR) != 0) fatal("IA32_XSS != 0 after write");
    }

    // 4. XSETBV + 断言 ──────────────────────────────────────────────────
    write_xcr0(xcr0);
    if (read_xcr0() != xcr0) fatal("XGETBV(0) != XSETBV value");

    // 5. 尺寸：std_size 必须在 XSETBV 之后读（CPUID.0D.0:EBX 反映当前 XCR0）─
    cpuid_raw(0x0D, 0, a0d, b0d, c0d, d0d);
    uint32_t std_size = b0d;
    uint32_t cmp_size = compute_cmp_size(xcr0);
    uint64_t expect_std = compute_std_size(xcr0);
    if ((uint64_t)std_size != expect_std) {
        init_printk("[fpu] std_size mismatch: cpuid=%u expected=%lu xcr0=0x%llx",
                    std_size, (unsigned long)expect_std,
                    (unsigned long long)xcr0);
        fatal("CPUID.0D.0:EBX inconsistent with component offsets");
    }

    // 6. 选保存方式：XSAVES > XSAVEOPT > XSAVE（不存在 FXSAVE 分支）────────
    save_kind kind = save_kind::XSAVE;
    if (has_xsaves)        kind = save_kind::XSAVES;
    else if (has_xsaveopt) kind = save_kind::XSAVEOPT;

    uint32_t area_size = (kind == save_kind::XSAVES) ? cmp_size : std_size;
    if (area_size > TEMPLATE_CAPACITY) {
        init_printk("[fpu] area_size=%u exceeds template capacity %u",
                    area_size, TEMPLATE_CAPACITY);
        fatal("xstate area too large for static template");
    }

    // 7. 生成模板 ───────────────────────────────────────────────────────
    //   先清 TS（单线程、boot 窗口内），FNINIT + LDMXCSR(0x1F80)，再用与
    //   热路径同族的指令写出；XSAVEOPT 依赖 modified 状态，不用于模板。
    uint64_t cr0 = read_cr0();
    write_cr0(cr0 & ~(1ull << 3));            // CR0.TS = 0
    asm volatile("fninit" : : : "memory");
    asm volatile("ldmxcsr %0" : : "m"(g_mxcsr_init) : "memory");
    if (kind == save_kind::XSAVES)
        insn_xsaves(g_template_area, xcr0);
    else
        insn_xsave(g_template_area, xcr0);
    write_cr0(cr0 | (1ull << 3));             // CR0.TS = 1（交回切换逻辑）

    // 7b. 扩展区清零：让模板对 AVX / AVX-512 也是「初始配置」，不依赖固件
    //     启动前是否污染过 YMM/ZMM，也不依赖 XSTATE_BV 的 XINUSE 判定。
    //     依据：XSAVE 区布局（SDM Vol.1 §13.4）——legacy x87/SSE 固定在
    //     0..511，header 512..575，扩展区从 576 起；标准与压缩格式此边界相同。
    //     XSAVES 的「init optimization」（§13.6，XINUSE=0 的组件不写）会让
    //     未初始化组件的字节保持原样，所以扩展区必须先清零再拷给新任务，
    //     否则模板里会残留旧寄存器内容（正确性 + 防残留）。
    //     这是裸字节区，用 __builtin_memset（宪法 §3.4.1）。
    if (area_size > XSAVE_LEGACY_BYTES) {
        __builtin_memset(g_template_area + XSAVE_LEGACY_BYTES, 0,
                         area_size - XSAVE_LEGACY_BYTES);
    }

    // 8. 发布 g_fpu（release）───────────────────────────────────────────
    // 每核快照：BSP 只写自己的槽（AP 各自写自己的，见 boot_load_ap）。
    {
        uint32_t self = fast_get_processor_id();
        if (self < 64) g_fpu.cpu_xcr0[self] = xcr0;
    }
    g_fpu.xcr0          = xcr0;
    g_fpu.area_size     = area_size;
    g_fpu.std_size      = std_size;
    g_fpu.cmp_size      = cmp_size;
    g_fpu.save_kind     = static_cast<uint32_t>(kind);
    g_fpu.template_area = g_template_area;
    // xcr0 也用原子写，避免「plain store / atomic load」混用；
    // 真正的发布闸门是 ready 的 release store。
    __atomic_store_n(&g_fpu.xcr0, xcr0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_fpu.ready, (uint8_t)1, __ATOMIC_RELEASE);

    init_printk("[fpu] xcr0=0x%llx area=%u std=%u cmp=%u save=%s xstate=on",
                (unsigned long long)xcr0, area_size, std_size, cmp_size,
                save_kind_name(g_fpu.save_kind));
}

// ── AP：读 BSP 的 xcr0 → XSETBV → 双重断言 ────────────────────────────
void boot_load_ap()
{
    if (__atomic_load_n(&g_fpu.ready, __ATOMIC_ACQUIRE) == 0)
        fatal("AP: fpu template not published by BSP");
    uint64_t want = __atomic_load_n(&g_fpu.xcr0, __ATOMIC_ACQUIRE);
    if (want == 0) fatal("AP: published xcr0 == 0");

    if ((read_cr4() & (1ull << 18)) == 0) fatal("AP: CR4.OSXSAVE clear");

    write_xcr0(want);
    if (read_xcr0() != want) fatal("AP: XGETBV(0) != BSP xcr0");

    // 同型号异构核的掩护：本核 CPUID 剪枝后必须与 BSP 相等。
    // AVX-512 的取舍规则与 BSP 完全一致（0D.0:EAX bits 5/6/7 + 7.0:EBX[16]）。
    uint32_t a0d, b0d, c0d, d0d;
    cpuid_raw(0x0D, 0, a0d, b0d, c0d, d0d);
    uint32_t a7, b7, c7, d7;
    cpuid_raw(0x07, 0, a7, b7, c7, d7);
    bool avx512_inconsistent = false;
    uint64_t mask = prune_xcr0(a0d, (b7 & (1u << 16)) != 0, &avx512_inconsistent);
    if (avx512_inconsistent)
        fatal("AP: AVX-512 XCR0 bits reported without AVX512F");
    if (((uint64_t)a0d & mask) != want) {
        init_printk("[fpu] AP: xcr0 mismatch cpuid&mask=0x%llx bsp=0x%llx",
                    (unsigned long long)((uint64_t)a0d & mask),
                    (unsigned long long)want);
        fatal("AP: CPUID mask inconsistent with BSP");
    }

    // 收回内核绊线：AP 起的是内核线程，CR0.TS=1 是 I3 不变量（内核任何时刻
    // 不得静默碰 FPU，除非正在运行一个已装入状态的用户任务）。BSP 在模板
    // 生成后已置 1，AP 不能漏；首个 switch_in 会按任务状态重新设定 TS。
    uint64_t cr0 = read_cr0();
    write_cr0(cr0 | (1ull << 3));     // CR0.TS = 1（读-改-写，保留其他位）

    // 每核快照：只写自己的槽，供 kshell `fpu` 命令事后核对（只读）。
    {
        uint32_t self = fast_get_processor_id();
        if (self < 64) g_fpu.cpu_xcr0[self] = read_xcr0();
    }

    init_printk("[fpu] ap cpu=%u xcr0 ok", fast_get_processor_id());
}

// ── 重灌：模板 → 任务区（纯 memcpy）──────────────────────────────────
void area_flush_to_template(void* dst)
{
    if (dst == nullptr) return;
    __builtin_memcpy(dst, g_template_area, g_fpu.area_size);
}

bool area_is_used(const task* t)
{
    return t != nullptr && t->uctx != nullptr && t->uctx->xsave_area != nullptr;
}

} // namespace fpu
