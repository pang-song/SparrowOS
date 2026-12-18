#pragma once
/**
 * sparrowos_vmcore.h — SparrowOS 全量内存转储（ELF64 CORE）的 note ABI
 *
 * 定位：**盘上格式**，写入方（init.elf / kernel.elf / panic.elf 共用的
 *       fullmemdump()）与读取方（宿主用户态工具 dev_tools/vmcore-inspect/）
 *       共享的唯一布局定义。放 abi/ 而不是 init/util/ 的理由就是这个：
 *       读取方不得被迫复制一份结构体，改字段必须在两侧同时炸编译期。
 *
 * 盘上形态（一段 note，位于 ELF 的 PT_NOTE 段内）：
 *
 *     Elf64_Nhdr{ namesz = 8, descsz = 288, type = 0x53504D44 }   // "SPMD"
 *     name = "SPARROW\0"
 *     desc = SparrowOS_note_struct_t（本文件，288 B；v1 = 176 B）
 *
 * 识别顺序（外部工具照此判断"是不是 SparrowOS 的全量内存转储"）：
 *     1. ELF 层：ET_CORE / EM_X86_64 / PT_LOAD 的 p_vaddr == p_paddr；
 *     2. note 层：owner name == "SPARROW" 且 type == 0x53504D44；
 *     3. desc 层：descsz ∈ { 176, 288 }，把它当 SparrowOS_note_struct_t 读。
 *
 * descsz 就是**版本号**（没有独立的 version 字段，避免两份真相）：
 *   176 = v1（无身份字段，2026-11 之前的转储都能读到）
 *   288 = v2（尾部追加 kernel_identity_t）
 * 读到 v1 时，本结构体在调用方是零初始化的 → `kernel_id` 全零 →
 * `kernel_identity_is_usable()` 为假 → 判"身份未知"。降级路径不需要特判。
 *
 * 语义：这不是完整性凭证，是 **"找根导航图"**。外部工具拿到一份 8 GiB 的
 * core，先靠本 note 判断"是不是我们的转储"，再靠 desc 里的时间窗口 / CPU
 * 拓扑 / GS 复合体基址 / 内核四段物理区间，在不读全量数据的前提下定位
 * "从哪开始解析"（内核映像、kernel 栈、per-CPU panic 上下文的入口）。
 *
 * ── 为什么没有 magic / version / flags / digest ──────────────────────
 *   · 身份：owner name + type 已经足够唯一，desc 里再放 magic 是重复；
 *   · 完整性：dump 的写路径本身跑在被 dump 的 DRAM 里（NVMe 的 SQ/CQ、
 *     PRP 缓冲、驱动栈帧全部位于被转储的内存），自举污染是必然的——
 *     不存在"未被篡改的快照"，对移动靶算哈希没有意义；
 *   · 完成语义靠**写入顺序**而不是标志位：note 在全部段数据落盘之后才写，
 *     写前该区域先清零。所以
 *         note 有效（dump_end_posix_s != 0） ⟺ dump 完成；
 *         中途掉电 → note 全零（dump_end_posix_s == 0）；
 *         文件截断 → 由 phdr 的 p_filesz 与文件实际尺寸直接判定。
 *     这与 ELF/QEMU 的既有惯例一致，外部工具不需要信任何自报标志。
 *
 * ── 与 bootinfo_vm_interval_t 的关系 ────────────────────────────────
 *   本 note 直接落 vm_interval（C++ 类型，含 pgaccess 位域），不落
 *   bootinfo_vm_interval_t（那个是 loader↔init 共享包的 C 镜像、禁位域）。
 *   note 的读写两端都是"同项目、同编译器、同头文件"，不需要 C 镜像。
 */
#include <stdint.h>
#include <stddef.h>
#include "memory/memory_base.h"   // vm_interval / phyaddr_t / pgaccess
#include "abi/kernel_identity.h"  // kernel_identity_t（note v2 的身份字段）

/* ── note 帧常量（写入方与解析方共用，改一处即可） ── */

/// note owner 名（Nhdr.namesz 含结尾 NUL，故为 8 字节）
inline constexpr char     SPARROWOS_VMCORE_NOTE_OWNER[]     = "SPARROW";
inline constexpr uint32_t SPARROWOS_VMCORE_NOTE_OWNER_BYTES = sizeof(SPARROWOS_VMCORE_NOTE_OWNER);

/**
 * 厂商私有 note type = "SPMD"。
 *
 * ⚠ 不能写 1：ELF core 的 note type=1 是 NT_PRSTATUS，gdb 会按寄存器结构解析
 *   并因为 desc 形状不对而拒绝整个 core。私有 type 让 gdb 直接忽略这段 note。
 */
inline constexpr uint32_t SPARROWOS_VMCORE_NOTE_TYPE = 0x53504D44u;

/// note desc（SparrowOS_note_struct_t）的盘上字节数 —— 同时是版本号。
/// v1（176 B，无身份字段）仍可解析；见文件头"descsz 就是版本号"。
inline constexpr uint32_t SPARROWOS_VMCORE_NOTE_DESC_BYTES    = 288;   ///< v2（当前）
inline constexpr uint32_t SPARROWOS_VMCORE_NOTE_DESC_BYTES_V1 = 176;   ///< v1（历史）

/**
 * kintervals[] 的下标契约 —— 顺序是 ABI 的一部分，**不得调换**。
 * 与 init 的 phase_3a 登记顺序一致；外部工具按下标取段。
 */
enum sparrowos_kernel_segment_index : uint32_t {
    SPARROWOS_KSEG_TEXT   = 0,   ///< kernel.elf 的 .text（RX）
    SPARROWOS_KSEG_DATA   = 1,   ///< .data（RW）
    SPARROWOS_KSEG_RODATA = 2,   ///< .rodata（RO）
    SPARROWOS_KSEG_BSS    = 3,   ///< .bss（RW，全零初值区）
};
inline constexpr uint32_t SPARROWOS_KSEG_COUNT = 4;

/**
 * SPARROW note 的 desc（盘上 288 B；v1 = 176 B）。
 *
 * 写入方：静态部分（CPU 拓扑 / GS 复合体基址 / 内核四段 / 镜像身份）由调用方
 *         预填，时间窗口与 all_dump_bytes_count 由 fullmemdump() 在数据段落盘
 *         前后回填；整条 desc 在最后一步随 note 一次性写盘。
 * 读取方：按本类型 reinterpret（descsz ∈ {176, 288}），
 *         kintervals 就是 vm_interval（含 pgaccess 位域，同头解析）。
 *
 * 字段语义：
 *   dump_start_posix_s / start_dump_ns   数据段开写前的瞬间（同一时钟一次取）
 *   dump_end_posix_s   / end_dump_ns     最后一段落盘后的瞬间
 *   all_dump_bytes_count                 Σ PT_LOAD p_filesz，供与 phdr 对账
 *   logical_processor_count              CPU 拓扑（loader 报的逻辑处理器数）
 *   executor_x2apic_id                   执行本次 dump 的处理器
 *   GS_complex_base                      GS 复合体物理基址 —— AP bringup 之后
 *                                        每个处理器的 panic 上下文挂在里面，
 *                                        是"从 core 里找回各 CPU 现场"的入口
 *   kintervals[4]                        内核四段物理安置（下标见上面枚举）
 *   kernel_id                            v2：这次跑的到底是哪份 kernel.elf
 *                                        （build_id + 四段源字节 FNV-1a）。
 *                                        全零 = 身份未知（v1 老 dump / init 没交接）。
 *
 * 为什么身份必须进 note（而不是只留在 `.bss` 的 `g_kernel_identity`）：
 *   读 `.bss` 要先知道符号地址 → 先要一份 kernel.elf → 而"这份 elf 对不对"
 *   正是要回答的问题。循环依赖。身份进 note 之后，离线工具**不依赖任何符号**
 *   就能拿到 build_id，再用它去校验候选 elf —— 闭环从这里闭合。
 */
struct SparrowOS_note_struct_t {
    uint64_t dump_start_posix_s;    ///< t0：POSIX epoch 秒（数据段开写前）
    uint32_t start_dump_ns;         ///< t0：秒内纳秒 [0, 1e9)
    uint32_t end_dump_ns;           ///< t1：秒内纳秒 [0, 1e9)
    uint64_t dump_end_posix_s;      ///< t1：POSIX epoch 秒（最后一段落盘后）
    uint64_t all_dump_bytes_count;  ///< Σ PT_LOAD p_filesz（与 phdr 对账）
    uint32_t logical_processor_count;
    uint32_t executor_x2apic_id;    ///< 执行本次 dump 的处理器
    phyaddr_t GS_complex_base;      ///< GS 复合体物理基址
    vm_interval kintervals[SPARROWOS_KSEG_COUNT]; ///< 内核四段（顺序见枚举）
    kernel_identity_t kernel_id;    ///< v2：镜像身份（全零 = 未知）
};

/* ── 布局锁：任何一侧改字段，另一侧编译期即炸 ─────────────────────── */

static_assert(sizeof(vm_interval) == 32,
              "vm_interval 必须 32B（note 的 kintervals 依赖此尺寸）");

static_assert(offsetof(SparrowOS_note_struct_t, dump_start_posix_s) == 0,   "note 布局漂移");
static_assert(offsetof(SparrowOS_note_struct_t, start_dump_ns)      == 8,   "note 布局漂移");
static_assert(offsetof(SparrowOS_note_struct_t, end_dump_ns)        == 12,  "note 布局漂移");
static_assert(offsetof(SparrowOS_note_struct_t, dump_end_posix_s)   == 16,  "note 布局漂移");
static_assert(offsetof(SparrowOS_note_struct_t, all_dump_bytes_count)== 24, "note 布局漂移");
static_assert(offsetof(SparrowOS_note_struct_t, logical_processor_count) == 32, "note 布局漂移");
static_assert(offsetof(SparrowOS_note_struct_t, executor_x2apic_id) == 36,  "note 布局漂移");
static_assert(offsetof(SparrowOS_note_struct_t, GS_complex_base)    == 40,  "note 布局漂移");
static_assert(offsetof(SparrowOS_note_struct_t, kintervals)         == 48,  "note 布局漂移");
static_assert(offsetof(SparrowOS_note_struct_t, kernel_id)          == 176, "note v2 身份字段必须紧接 v1 尾部");
static_assert(sizeof(SparrowOS_note_struct_t) == SPARROWOS_VMCORE_NOTE_DESC_BYTES,
              "SparrowOS_note_struct_t 盘上布局变化需同步宿主解析工具与 note descsz");
static_assert(SPARROWOS_VMCORE_NOTE_DESC_BYTES_V1 == 176,
              "v1 尺寸是历史事实，不许跟着 v2 一起改");
