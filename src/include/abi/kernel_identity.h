#pragma once
#include <stdint.h>
#include <stddef.h>

// ════════════════════════════════════════════════════════════════
// kernel_identity_t — 「这次跑起来的 kernel.elf 到底是哪一份」的交接体
//
// 定位：**盘上/资产双用**的 ABI 结构。生产者 = init.elf（Phase 3a，手里
// 有 /kernel.elf 的短命借用缓冲）；消费者 = kernel.elf（自检 + kshell）、
// panic.elf（写进 SPARROW note，让离线工具能给 dump 认祖归宗）。
//
// ── 为什么必须有它 ──────────────────────────────────────────────
// 离线工具拿到一份 8 GiB 转储，第一件事是"给它配一个 kernel.elf 才能符号化"。
// 配错 = 每个地址都解成一个像模像样的错函数，比没有结论更有害。
// 而 kernel.elf 里唯一能当身份证的东西是链接器打的 NT_GNU_BUILD_ID ——
// 它位于 PT_NOTE 段，**不是 PT_LOAD**，所以 init 只搬 4 个内核段的话，
// 那 20 字节永远不会进 DRAM，也就永远不在转储里。
//
// ── 为什么不能指望借用缓冲/旧 kimg ──────────────────────────────
// 历史 kimg（init 从 initramfs 解包出来的 kernel.elf 完整文件映像）页状态是
// `kernel_file_property`，panic_pmem 回收优先级表里有它；vfs 0.2.1 A1 起
// /kernel.elf 只做 Phase 3a 内的短命借用，函数结束前就 pages_set(free) 归还，
// 更不可能作为持久载体。所以身份必须在 init 活着的时候抄一份出来，存进
// **不会被动**的地方（kernel_persisit 页）。
//
// ── 两种指纹各管一件事（别合并成一个布尔）─────────────────────
//   build_id   ：这份 ELF **文件**是不是同一个（链接器 sha1，20 B）
//   seg_fnv64  ：init 真的把**这些字节**搬进了内存吗
//                （对"重编一次只改了调试信息"不会误杀）
// 组合判读见 Docs/Panic/postmortem_automation_draft.md 的 2×2 表。
//
// ⚠ 尺寸契约：资产全名是 "kernel_build_id_struct blob 0x70"，其中 0x70
//   必须等于 sizeof(kernel_identity_t)。改字段 = 同时改 asset_names.h 的
//   名字串和这里的 static_assert，否则 info_fill 会按错尺寸序列化。
// ════════════════════════════════════════════════════════════════

inline constexpr uint32_t KERNEL_IDENTITY_LAYOUT_VERSION = 1;

/// NT_GNU_BUILD_ID 的长度上限（sha1 = 20 B；未来若换 sha256 需同步改 0x70）
inline constexpr uint32_t KERNEL_BUILD_ID_MAX = 20;

/// seg_fnv64[] / seg_bytes[] 的下标契约 = abi/sparrowos_vmcore.h 的
/// SPARROWOS_KSEG_*（TEXT/DATA/RODATA/BSS）。这里不重复 include 那个头，
/// 是为了让宿主工具也能只带这一份头编译。
inline constexpr uint32_t KERNEL_IDENTITY_SEG_COUNT = 4;

/// seg_hash_mask 的位：i 置位 = seg_fnv64[i] 有效。
/// .bss 是 SHT_NOBITS（文件里没有字节），对它算 FNV 没有意义 → 位保持 0。
inline constexpr uint32_t KERNEL_IDENTITY_HASH_VALID(uint32_t i) { return 1u << i; }

struct kernel_identity_t {
    uint32_t struct_bytes;                  ///< = sizeof(kernel_identity_t)，自描述
    uint32_t layout_version;                ///< KERNEL_IDENTITY_LAYOUT_VERSION
    uint32_t build_id_len;                  ///< 0 = 该 ELF 没打 build-id
    uint8_t  build_id[KERNEL_BUILD_ID_MAX]; ///< NT_GNU_BUILD_ID 原样（非 hex 文本）
    uint32_t seg_hash_mask;                 ///< KERNEL_IDENTITY_HASH_VALID(i)
    uint32_t reserved0;                     ///< 写 0；保持 image_bytes 8 字节对齐

    uint64_t image_bytes;                   ///< kernel.elf 文件长度（initramfs 里那份的 size）
    uint64_t seg_fnv64[KERNEL_IDENTITY_SEG_COUNT]; ///< 段**源字节**的 FNV-1a 64
    uint64_t seg_bytes[KERNEL_IDENTITY_SEG_COUNT]; ///< 段 sh_size（原始大小，非页对齐）
};

// ── 布局锁：宿主工具与三端共用，改一处两边编译期炸 ──────────────
static_assert(sizeof(kernel_identity_t) == 0x70,
              "kernel_identity_t 必须 0x70 字节（asset name 里写死了 blob 0x70）");
static_assert(offsetof(kernel_identity_t, struct_bytes)     == 0,  "布局漂移");
static_assert(offsetof(kernel_identity_t, layout_version)   == 4,  "布局漂移");
static_assert(offsetof(kernel_identity_t, build_id_len)     == 8,  "布局漂移");
static_assert(offsetof(kernel_identity_t, build_id)         == 12, "布局漂移");
static_assert(offsetof(kernel_identity_t, seg_hash_mask)    == 32, "布局漂移");
static_assert(offsetof(kernel_identity_t, image_bytes)      == 40, "布局漂移");
static_assert(offsetof(kernel_identity_t, seg_fnv64)        == 48, "布局漂移");
static_assert(offsetof(kernel_identity_t, seg_bytes)        == 80, "布局漂移");

/// 结构版本闸：读到的东西必须先过这一关，再用里面的字段。
inline bool kernel_identity_is_usable(const kernel_identity_t* id)
{
    return id != nullptr &&
           id->struct_bytes   == sizeof(kernel_identity_t) &&
           id->layout_version == KERNEL_IDENTITY_LAYOUT_VERSION &&
           id->build_id_len   <= KERNEL_BUILD_ID_MAX;
}

/// FNV-1a 64 —— 与 init 侧 phase_4 台账 CRC 同一算法，宿主工具照抄即可。
/// 选 FNV 而不是 sha：这条链上只要能"发现不同"，不需要抗碰撞；而且它
/// 在 freestanding 下是十行循环，没有库依赖。
inline uint64_t kernel_identity_fnv1a64(const void* data, uint64_t bytes)
{
    constexpr uint64_t kOffset = 0xcbf29ce484222325ULL;
    constexpr uint64_t kPrime  = 0x100000001b3ULL;
    const uint8_t* p = static_cast<const uint8_t*>(data);
    uint64_t h = kOffset;
    for (uint64_t i = 0; i < bytes; ++i) {
        h ^= p[i];
        h *= kPrime;
    }
    return h;
}
