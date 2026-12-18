/**
 * fullmemdump.cpp — 整机物理 DRAM → 与 QEMU `.vmcore` 同构的 ELF core
 *
 * 为什么单独成 TU（2026-10-31 从 leave_with_log_sink.cpp 里摘出来）：
 *   这是**三世界共用**的执行体（init.elf 的 boot 期转储、panic.elf 的崩溃
 *   现场转储、以后的 kernel 侧按需转储走同一份源码）。它原先和 init 的
 *   ring-log sink 挤在同一个 TU 里：panic.elf 既不需要 sink 也不该链接
 *   leave_with_log 那一整套 init 资产依赖。摘成独立 TU 后，谁要转储就只
 *   链这一份 + RavenFS 核心，语义一字未改（纯搬家）。
 *
 * 边界（与头文件契约一致，这里只重述最容易踩的两条）：
 *   · PA→VA 一律 `phyaddr_access_window_base + pa`，由调用方给窗口基址；
 *     本文件不引用 PHYACC_VA / g_phy_window_vbase，不假设任何世界。
 *   · 平台日志/时间/块设备全部经 rfs::platform_* 与调用方回调，本文件不含
 *     任何 init-only 的符号。
 *
 * 两个本地原语（fmd_rdtsc / fmd_hex16）：它们是"给自动名算盐"和"把盐写成
 * hex"的命名细节，不是跨模块共享语义；sink 那边有自己的同形实现（日志名
 * 用），两份都只服务于各自的名字格式。
 */
#include "util/fullmemdump.h"

#include "memory/memory_base.h"                  // phymem_segment / mem_type_is_dumpable_ram
#include "abi/boot_salt.h"                       // 启动盐文本名（Panic_<salt>.vmcore）
#include "init/ravenfs/rfs_dentry.h"             // DENTRY_INLINE_NAME_MAX / xxh64_seed0
#include "init/ravenfs/rfs_platform.h"           // rfs::platform_log
#include "init/trimmed_ravenfs_driver.hpp"       // ravenfs_entity_t（借入）

#include <ravenfs/rc.hpp>

#include "log/vprintkv2.h"   // 调用方给了 log_line 时，行格式化在本文件完成

#include <stdarg.h>

/* ════════════════════════════════════════════════════════════════════
 * fullmemdump —— 整机物理 DRAM → 与 QEMU `.vmcore` 同构的 ELF core
 *
 * 契约来源：`dev_tools/tcg-trace/qmp-dump-vmcore.py` 抓到的官方 vmcore
 *   （QMP `dump-guest-memory`，`format=elf`，`paging=false`）。下游工具链
 *   只认这一套：
 *     · `vmcore-mkcore.py` 按 PT_LOAD 建物理段表，再走 `kspace_up_half`
 *       重建虚拟视角 `.core`；
 *     · `gdb kernel.elf <tag>.vmcore` 直接看到物理地址视图；
 *     · `ring-dump.py` / `dev_tools/wraith/stackcheck.sh` 吃 mkcore 的产物。
 *   所以本函数不发明格式，只复刻该 ELF 的核心契约（字段级见下）。
 *
 * ── 文件布局（非 paging vmcore；QEMU 实抓样本逐字段核对）──────────
 *
 *   [0, 64)                  Elf64_Ehdr
 *   [64, 64 + phnum*56)      Elf64_Phdr[phnum]
 *   [note_off, data_off)     PT_NOTE = 调用方 notes（可选）‖ SPARROW note
 *   [data_off, total)        PT_LOAD × N（物理地址升序，段间无洞、无填充）
 *
 *   e_ident   = 7f 'E' 'L' 'F' 02 01 01 00 + 8×0（ELF64 / LSB / SYSV）
 *   e_type    = ET_CORE(4)      e_machine = EM_X86_64(62)   e_version = 1
 *   e_entry   = 0               e_flags   = 0
 *   e_phoff   = 64              e_phentsize = 56            e_phnum = 1 + N
 *   e_ehsize  = 64              e_shoff = 0
 *   e_shentsize = 0             e_shnum = 0                 e_shstrndx = 0
 *   （QEMU 实抓样本把 e_ehsize 写成 8，并带 2 个空 section header——那是
 *     写端的历史怪癖，readelf/gdb/mkcore 都不依赖；这里写规范值、无 section
 *     表。除这两处外与样本逐字段一致。）
 *
 *   每个 PT_LOAD（paging=false 语义，逐字段对齐 QEMU）：
 *     p_type   = PT_LOAD(1)     p_flags = 0       p_align = 0
 *     p_offset = data_off + Σ(前面段大小)          ← 连续、无对齐填充
 *     p_vaddr  = p_paddr = 段物理基址
 *     p_filesz = p_memsz = 段字节数
 *   ⇒ 宿主 `gdb` 的物理视图与 QEMU vmcore 完全同构；`vmcore-mkcore.py`
 *     不用改一行就能吃。
 *
 * ── 段选择（为什么不是 pure_view 全抄）────────────────────────────
 *   pure_view 是 EFI 内存描述符的逐条拷贝，里面混着 MMIO、空洞、未接受页。
 *   对 MMIO **读一下都可能有副作用**（清中断 / 弹 FIFO / 改 BAR 状态），
 *   所以必须白名单，而不是黑名单：
 *     收：freeSystemRam / loader / boot-services / runtime-services /
 *         ACPI_RECLAIM / ACPI_NVS / OS_KERNEL_{DATA,CODE,STACK} /
 *         OS_ALLOCATABLE / OS_PGTB_SEGS / OS_RESERVED
 *     弃：MEMORY_MAPPED_IO / IO_PORT_SPACE / UNACCEPTED / PAL /
 *         PERSISTENT（可能在窗口外）/ EFI_RESERVED（可能含 ROM/BIOS）/
 *         OS_MEMSEG_HOLE / OS_HARDWARE_GRAPHIC_BUFFER（设备 framebuffer）
 *   低 1MB 在本项目里是 OS_RESERVED（pages_set({0,1MB})），会作为一段落盘：
 *   它仍是"可读的物理内存"（IVT/BDA/EBDA/VGA 窗口），不是 MMIO。
 *
 * ── 数据源（三世界统一）──────────────────────────────────────────
 *   PA→VA 一律 `phyaddr_access_window_base + pa`，由调用方在
 *   fullmemdump_info_t 里给：init.elf / kernel.elf / panic.elf 各自的主窗口
 *   基址不同，但概念相同（[0,dram_top) 恒等窗口）。本文件不绑定任何世界，
 *   也不引用 PHYACC_VA / g_phy_window_vbase。
 *   不额外拷贝：每 1MiB 一个 pwrite，buffer 直接是窗口内指针。
 *
 * ── note 语义（无哈希、不校验内容）────────────────────────────────
 *   SPARROW note（PT_NOTE 内，永远存在）只做"找根导航"：
 *     · 时间窗口：dump_start/end（POSIX 秒 + 秒内纳秒，time_fn 一次一取）；
 *     · all_dump_bytes_count：Σ PT_LOAD p_filesz，供外部对账，不做防篡改；
 *     · CPU 拓扑：logical_processor_count / executor_x2apic_id；
 *     · GS 复合体物理基址：per-CPU panic 上下文入口；
 *     · 内核四段物理区间（.text/.data/.rodata/.bss，vm_interval 原样）。
 *   为什么没有 digest：dump 要把 DRAM 写进文件系统，写路径本身就在被 dump
 *   的内存里跑（NVMe SQ/CQ / PRP / 驱动栈帧全在其中）——自举污染必然存在，
 *   不存在"未被篡改的快照"，对移动靶算哈希没有意义。
 *
 *   完成语义靠写入顺序而不是摘要：SPARROW note 在**全部段数据落盘之后**才写；
 *   写前 note 区先清零，所以中途掉电 = note 全零（dump_end=0）；截断则由
 *   phdr 的 p_filesz 与文件实际尺寸直接判定。绝不需要 unlink。
 *
 *   note 位置在文件里是提前算好的固定偏移（phnum 已知），数据写完后
 *   pwrite 回填即可，不额外挪动任何段。
 *
 * ── 命名与边界 ───────────────────────────────────────────────────
 *   · pkt->name 为空 → 合成 `<name_prefix>_<salt-hex>.vmcore`（前缀默认
 *     "memdump"；hex 宽度按 40B 内联名上限动态取，`sparrowOS_full_mem` 为
 *     14 hex / 40B）。salt = XXH64{rdtsc, segs, data_bytes, top, attempt}，
 *     撞上旧文件（size>0）换盐重试 8 次；调用方给了名字就**不改名**（冲突
 *     直接 -RC_ERR_EXIST）。
 *   · trimmed 只有根目录：dir_path 只接受 NULL / "" / "/"，其它值
 *     -RC_ERR_NOT_SUPPORTED。
 *   · notes 是调用方已拼好的 ELF note 字节流（可为空）；寄存器快照由
 *     panic/kernel 侧提供，本函数不猜。
 *   · 段数 ≤ 65534（e_phnum 是 16 位）；total ≤ INT64_MAX（entity lseek 的
 *     返回类型）。
 *   · 前提：调用方保证 [0, 段表最大 end) 都在本世界主窗口内（三个世界的主
 *     窗口都是 [0,dram_top)）；本函数不做窗口边界检查，只做地址溢出检查。
 *   · 自动名写在模块静态缓冲（g_fmd_name），pkt->name 只是回填指针；跨调用
 *     要保存请自行复制。
 *   · **PT_NOTE 的 p_filesz 必须恰好等于所有 note 的长度和**：尾部多一个
 *     4B 零填充会被 BFD/gdb 判成半个 nhdr → "not a core dump"（宿主实测）。
 *     因此 data_off 只保证 4B 对齐，不强制 8B（ELF 只要求 note 按 4B 对齐，
 *     p_align=0 时 p_offset 无额外约束）。
 * ════════════════════════════════════════════════════════════════════ */

namespace {

/// 一次性读 TSC；非 x86 宿主（只有自测会碰到）退化为 0（靠其它盐项区分）。
inline uint64_t fmd_rdtsc()
{
#if defined(__x86_64__) || defined(__i386__)
    return (uint64_t)__builtin_ia32_rdtsc();
#else
    return 0;
#endif
}

/// 64 位值 → 16 位小写 hex（freestanding：没有 snprintf）
void fmd_hex16(uint64_t v, char out[16])
{
    static const char digits[17] = "0123456789abcdef";
    for (uint32_t i = 0; i < 16; ++i) out[15 - i] = digits[(v >> (i * 4)) & 0xF];
}

/* ── ELF 常量与盘上结构（x86_64 / LSB） ── */
constexpr uint16_t fmd_et_core   = 4;    ///< ET_CORE
constexpr uint16_t fmd_em_x86_64 = 62;   ///< EM_X86_64
constexpr uint32_t fmd_pt_load   = 1;    ///< PT_LOAD
constexpr uint32_t fmd_pt_note   = 4;    ///< PT_NOTE

constexpr uint32_t fmd_ehdr_bytes = 64;
constexpr uint32_t fmd_phdr_bytes = 56;
constexpr uint32_t fmd_nhdr_bytes = 12;
/* note 的 owner / desc 尺寸 / type 全部来自 abi/sparrowos_vmcore.h —— 宿主
 * 解析工具读同一份常量，本地不再出现第二处字面量。 */
constexpr uint32_t fmd_note_name_bytes = SPARROWOS_VMCORE_NOTE_OWNER_BYTES;   ///< "SPARROW\0" = 8
constexpr uint32_t fmd_note_desc_bytes = sizeof(SparrowOS_note_struct_t);   ///< 288（v2）
constexpr uint32_t fmd_note_raw_bytes  = fmd_nhdr_bytes + fmd_note_name_bytes +
                                         fmd_note_desc_bytes;   ///< 196（天然 4B 对齐）

constexpr uint64_t fmd_chunk_bytes    = 1ULL << 20;    ///< 单次 pwrite 1MiB
constexpr uint64_t fmd_progress_bytes = 256ULL << 20;  ///< 进度日志步长

constexpr uint32_t fmd_name_cap      = DENTRY_INLINE_NAME_MAX;  ///< 40
constexpr uint32_t fmd_name_attempts = 8;

/* 私有 note type（abi 常量，与宿主解析工具同源）。不能写 1——ELF 的
 * note type=1 在 CORE 命名空间是 NT_PRSTATUS，gdb 会按寄存器结构解析并
 * 因为 desc 形状不对而拒绝整个 core。 */
constexpr uint32_t fmd_note_type    = SPARROWOS_VMCORE_NOTE_TYPE;  ///< "SPMD"

struct fmd_ehdr {
    uint8_t  ident[16];
    uint16_t type;
    uint16_t machine;
    uint32_t version;
    uint64_t entry;
    uint64_t phoff;
    uint64_t shoff;
    uint32_t flags;
    uint16_t ehsize;
    uint16_t phentsize;
    uint16_t phnum;
    uint16_t shentsize;
    uint16_t shnum;
    uint16_t shstrndx;
};
static_assert(sizeof(fmd_ehdr) == 64, "fmd_ehdr 必须 64B");

struct fmd_phdr {
    uint32_t type;
    uint32_t flags;
    uint64_t offset;
    uint64_t vaddr;
    uint64_t paddr;
    uint64_t filesz;
    uint64_t memsz;
    uint64_t align;
};
static_assert(sizeof(fmd_phdr) == 56, "fmd_phdr 必须 56B");

struct fmd_nhdr {
    uint32_t namesz;
    uint32_t descsz;
    uint32_t type;
};
static_assert(sizeof(fmd_nhdr) == 12, "fmd_nhdr 必须 12B");

/* note desc 类型 = SparrowOS_note_struct_t，定义在 fullmemdump.h（调用方与
 * 盘上解析共用同一份布局；尺寸 static_assert 在那里）。本文件只负责把
 * nhdr ‖ "SPARROW\0" ‖ desc 拼成 ELF note 字节流。 */

inline uint64_t fmd_align_up(uint64_t v, uint64_t a)
{
    return (v + (a - 1)) & ~(a - 1);
}

/**
 * 哪些 PHY_MEM_TYPE 可以安全地整段物理读。
 * 只放"真实 RAM / 固件 RAM / 内核 RAM"，MMIO 与设备窗口一律不进：
 * 对设备地址做 read 可能清中断、弹 FIFO，dump 不能有副作用。
 */
bool fmd_ram_type(PHY_MEM_TYPE t)
{
    // 判据与 init 铺 panic 恒等窗共用 memory_base.h 的同一份实现：
    // 两处一旦分叉，dump 会踩到未映射段（panic-in-panic）。
    return mem_type_is_dumpable_ram(t);
}

const char* fmd_type_name(PHY_MEM_TYPE t)
{
    switch (t) {
    case freeSystemRam:              return "free";
    case EFI_LOADER_CODE:            return "loader_code";
    case EFI_LOADER_DATA:            return "loader_data";
    case EFI_BOOT_SERVICES_CODE:     return "boot_code";
    case EFI_BOOT_SERVICES_DATA:     return "boot_data";
    case EFI_RUNTIME_SERVICES_CODE:  return "rt_code";
    case EFI_RUNTIME_SERVICES_DATA:  return "rt_data";
    case EFI_ACPI_RECLAIM_MEMORY:    return "acpi_reclaim";
    case EFI_ACPI_MEMORY_NVS:        return "acpi_nvs";
    case OS_KERNEL_DATA:             return "os_data";
    case OS_KERNEL_CODE:             return "os_code";
    case OS_KERNEL_STACK:            return "os_stack";
    case OS_ALLOCATABLE_MEMORY:      return "os_alloc";
    case OS_PGTB_SEGS:               return "os_pgtb";
    case OS_RESERVED_MEMORY:         return "os_reserved";
    default:                         return "skip";
    }
}

/// PA → 本世界主窗口里的 CPU VA。base 由调用方给（三世界各自不同）。
inline const uint8_t* fmd_pa_ptr(vaddr_t base, uint64_t pa)
{
    return reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(base + pa));
}

char g_fmd_name[fmd_name_cap + 1];   ///< 自动名缓冲（单线程世界，静态足够）

/**
 * 唯一日志出口：调用方给了 log_line 就交给它（独立线程自带文本环），
 * 否则维持旧行为走平台日志。行在本文件格式化一次，下游只搬运。
 */
void fmd_log(fullmemdump_info_t* pkt, const char* fmt, ...)
{
    if (pkt != nullptr && pkt->log_line != nullptr) {
        char line[192];
        va_list ap;
        va_start(ap, fmt);
        const uint64_t packed = klog::vprintkv2(fmt, ap, line, sizeof(line));
        va_end(ap);
        uint32_t n = (uint32_t)(packed & 0xFFFFFFFFull);
        if (n >= sizeof(line)) n = (uint32_t)sizeof(line) - 1;
        line[n] = '\0';
        pkt->log_line(pkt->log_ctx, line);
        return;
    }

    va_list ap;
    va_start(ap, fmt);
    /* platform_log 自己的格式串是可变参数入口：这里用 vprintkv2 先落成一行，
     * 再交给平台，避免把 va_list 继续往下传（平台钩子只有 printf 形态）。 */
    char line[192];
    const uint64_t packed = klog::vprintkv2(fmt, ap, line, sizeof(line));
    va_end(ap);
    uint32_t n = (uint32_t)(packed & 0xFFFFFFFFull);
    if (n >= sizeof(line)) n = (uint32_t)sizeof(line) - 1;
    line[n] = '\0';
    rfs::platform_log("%s", line);
}

struct fmd_salt_mix {
    uint64_t tsc;
    uint64_t segs;
    uint64_t data_bytes;
    uint64_t top;
    uint64_t attempt;
};

uint64_t fmd_salt(uint64_t segs, uint64_t data_bytes, uint64_t top, uint32_t attempt)
{
    fmd_salt_mix mix{};
    mix.tsc        = fmd_rdtsc();
    mix.segs       = segs;
    mix.data_bytes = data_bytes;
    mix.top        = top;
    mix.attempt    = attempt;
    return rfs::xxh64_seed0(&mix, sizeof(mix));
}

uint32_t fmd_strlen(const char* s)
{
    uint32_t n = 0;
    while (s[n] != '\0') ++n;
    return n;
}


/**
 * 自动名 = `<prefix>_<hex>.vmcore`，总长必须 ≤ fmd_name_cap(40)（内联名上限，
 * 写路径只造 ≤40B 名字）。hex 宽度按前缀长度动态取（至少 8 位，最多 16 位）：
 *   "memdump"（7）→ 16 hex → 31B
 *   "sparrowOS_full_mem"（18）→ 14 hex → 40B
 * @return 0 = 前缀太长（放不下 8 位盐 + 后缀）
 */
uint32_t fmd_name_hex_digits(const char* prefix, const char* suffix)
{
    const uint32_t plen = fmd_strlen(prefix);
    const uint32_t slen = fmd_strlen(suffix);
    constexpr uint32_t min_hex    = 8;
    if (plen + 1 + min_hex + slen > fmd_name_cap) return 0;
    uint32_t hex = fmd_name_cap - plen - 1 - slen;
    if (hex > 16) hex = 16;
    return hex;
}

void fmd_make_name(uint64_t salt, const char* prefix, uint32_t hex_digits,
                   const char* suffix, char out[fmd_name_cap + 1])
{
    uint32_t n = 0;
    while (prefix[n] != '\0') { out[n] = prefix[n]; ++n; }
    out[n++] = '_';

    char hex[16];
    fmd_hex16(salt, hex);
    const uint32_t skip = 16 - hex_digits;   /* 取低 hex_digits 位（盐的熵在低位） */
    for (uint32_t i = 0; i < hex_digits; ++i) out[n + i] = hex[skip + i];
    n += hex_digits;

    const uint32_t slen = fmd_strlen(suffix);
    for (uint32_t i = 0; i < slen; ++i) out[n + i] = suffix[i];
    n += slen;
    out[n] = '\0';
}

/**
 * 文本盐版自动名：`<prefix>_<salt><suffix>`（salt 为启动盐，20 字符 Base32）。
 * 总长超 40B → 返回 0（调用方报 RC_ERR_NAME_LEN）。
 * 与 fmd_make_name 的区别：盐由调用方给定（boot_salt_t::text），不内部算 hash、
 * 不定宽 hex；撞名的 +1 由调用方在传入前用 boot_salt_b32_plus 做过。
 */
uint32_t fmd_make_name_text(const char* prefix, const char* salt,
                            const char* suffix, char out[fmd_name_cap + 1])
{
    const uint32_t plen = fmd_strlen(prefix);
    const uint32_t slen = fmd_strlen(salt);
    const uint32_t xlen = fmd_strlen(suffix);
    if (plen + 1 + slen + xlen > fmd_name_cap) return 0;

    uint32_t n = 0;
    for (uint32_t i = 0; i < plen; ++i) out[n++] = prefix[i];
    out[n++] = '_';
    for (uint32_t i = 0; i < slen; ++i) out[n++] = salt[i];
    for (uint32_t i = 0; i < xlen; ++i) out[n++] = suffix[i];
    out[n] = '\0';
    return n;
}

bool fmd_pwrite(ravenfs_entity_t* fs, living_file_t f,
                const void* buf, uint64_t len, uint64_t off)
{
    if (len == 0) return true;
    return fs->pwrite(f, buf, len, off) == (int64_t)len;
}


} // namespace

void fullmemdump_measure(const phymem_segment* view, uint64_t count,
                         fullmemdump_measure_t* out)
{
    if (out == nullptr) return;
    *out = fullmemdump_measure_t{};
    if (view == nullptr) return;

    for (uint64_t i = 0; i < count; ++i) {
        const phymem_segment& s = view[i];
        if (!fmd_ram_type(s.type) || s.size == 0) { ++out->skipped; continue; }
        if (s.start > ~0ULL - s.size || out->data_bytes > ~0ULL - s.size) {
            /* 溢出：与 fullmemdump 内部同一判据 —— 交给调用方拒绝，不在这里猜。 */
            ++out->skipped;
            continue;
        }
        ++out->segs;
        out->data_bytes += s.size;
        const uint64_t end = s.start + s.size;
        if (end > out->top) out->top = end;
    }
}

int fullmemdump(fullmemdump_info_t* pkt)
{
    if (pkt == nullptr || pkt->fs == nullptr || pkt->pure_view == nullptr ||
        pkt->segs_count == 0) {
        fmd_log(pkt, "fullmemdump: 参数非法");
        return -RC_ERR_STATE;
    }
    if (pkt->notes == nullptr && pkt->notes_bytes != 0) {
        fmd_log(pkt, "fullmemdump: notes 为空但长度=%lu",
                          (unsigned long)pkt->notes_bytes);
        return -RC_ERR_STATE;
    }
    if (pkt->dir_path != nullptr && pkt->dir_path[0] != '\0') {
        const char* d = pkt->dir_path;
        if (!(d[0] == '/' && d[1] == '\0')) {
            fmd_log(pkt, "fullmemdump: dir_path=%s 不支持（trimmed 只有根目录）", d);
            return -RC_ERR_NOT_SUPPORTED;
        }
    }

    /* ── 1. 段选择：白名单 + 溢出/段数防御 ── */
    uint32_t nsegs = 0;
    uint64_t data_bytes = 0;
    uint64_t top = 0;
    uint64_t skipped = 0;
    for (uint64_t i = 0; i < pkt->segs_count; ++i) {
        const phymem_segment& s = pkt->pure_view[i];
        if (!fmd_ram_type(s.type) || s.size == 0) { ++skipped; continue; }
        if (s.start > ~0ULL - s.size) {
            fmd_log(pkt, "fullmemdump: seg[%lu] 地址溢出", (unsigned long)i);
            return -RC_ERR_STATE;
        }
        if (data_bytes > ~0ULL - s.size) {
            fmd_log(pkt, "fullmemdump: 总字节溢出");
            return -RC_ERR_STATE;
        }
        const uint64_t end = s.start + s.size;
        ++nsegs;
        data_bytes += s.size;
        if (end > top) top = end;
    }
    if (nsegs == 0) {
        fmd_log(pkt, "fullmemdump: 没有可 dump 的 RAM 段");
        return -RC_ERR_STATE;
    }
    if ((uint64_t)nsegs + 1 > 0xFFFF) {
        fmd_log(pkt, "fullmemdump: 段数 %u 超过 e_phnum 上限", (unsigned)nsegs);
        return -RC_ERR_STATE;
    }

    /* ── 2. ELF 布局 ── */
    const uint32_t phnum = nsegs + 1;                 /* PT_NOTE + N×PT_LOAD */
    const uint64_t note_off = fmd_ehdr_bytes + (uint64_t)phnum * fmd_phdr_bytes;
    /* 注意：notes 之间只能按 4B 对齐，且 **PT_NOTE 的 p_filesz 必须恰好等于
     * 所有 note 的长度和**——尾部再塞 4B 零填充会让 BFD/gdb 把残留的 4B 当成
     * 半个 nhdr，直接判 "not a core dump"（宿主实测）。data_off 因此只保证
     * 4B 对齐（ELF 不要求 p_offset 8B 对齐；p_align=0）。 */
    const uint64_t caller_pad = fmd_align_up(pkt->notes_bytes, 4);
    const uint64_t our_note_off = note_off + caller_pad;
    const uint64_t note_total = caller_pad + fmd_note_raw_bytes;
    const uint64_t data_off = note_off + note_total;
    if (data_bytes > (uint64_t)INT64_MAX - data_off) {
        fmd_log(pkt, "fullmemdump: dump 超过 INT64_MAX");
        return -RC_ERR_STATE;
    }
    const uint64_t total_bytes = data_off + data_bytes;

    /* ── 3. 选名 + 建文件（自动名撞旧文件换盐重试）── */
    const bool caller_named = (pkt->name != nullptr && pkt->name[0] != '\0');
    char* name = caller_named ? pkt->name : g_fmd_name;
    const char* prefix = (pkt->name_prefix != nullptr && pkt->name_prefix[0] != '\0')
                             ? pkt->name_prefix : "memdump";
    const char* suffix = (pkt->name_suffix != nullptr && pkt->name_suffix[0] != '\0')
                             ? pkt->name_suffix : ".vmcore";
    uint32_t name_hex = 0;
    const bool use_text_salt = (!caller_named &&
                                pkt->salt_text != nullptr && pkt->salt_text[0] != '\0');
    if (!caller_named && !use_text_salt) {
        name_hex = fmd_name_hex_digits(prefix, suffix);
        if (name_hex == 0) {
            fmd_log(pkt, "fullmemdump: 名字前缀+后缀太长 prefix=%s suffix=%s",
                    prefix, suffix);
            return -RC_ERR_NAME_LEN;
        }
    }
    if (caller_named) {
        uint32_t n = 0;
        while (name[n] != '\0') ++n;
        if (n > fmd_name_cap) {
            fmd_log(pkt, "fullmemdump: 指定名超过 %uB", (unsigned)fmd_name_cap);
            return -RC_ERR_NAME_LEN;
        }
        const uint32_t p = (name[0] == '/') ? 1u : 0u;
        if (name[p] == '\0') return -RC_ERR_NAME_INVALID;
        for (uint32_t i = p; i < n; ++i) {
            if (name[i] == '/') return -RC_ERR_NAME_INVALID;
        }
    }

    living_file_t f{};
    bool adopted = false;
    const uint32_t attempts = caller_named ? 1u : fmd_name_attempts;
    for (uint32_t attempt = 0; attempt < attempts; ++attempt) {
        if (!caller_named) {
            if (use_text_salt) {
                /* 启动盐：Panic_<salt+attempt>.vmcore —— 撞名只动盐，长度不变。 */
                char salted[BOOT_SALT_TEXT_CAP];
                boot_salt_b32_plus(pkt->salt_text, attempt, salted);
                if (fmd_make_name_text(prefix, salted, suffix, g_fmd_name) == 0) {
                    fmd_log(pkt, "fullmemdump: 名字过长 prefix=%s salt=%s suffix=%s",
                            prefix, salted, suffix);
                    return -RC_ERR_NAME_LEN;
                }
            } else {
                fmd_make_name(fmd_salt(nsegs, data_bytes, top, attempt),
                              prefix, name_hex, suffix, g_fmd_name);
            }
        }

        f = pkt->fs->open(name);
        if (!f.valid()) {
            fmd_log(pkt, "fullmemdump: open(%s) 失败 err=%d", name, f.err);
            return (f.err < 0) ? f.err : -RC_ERR_STATE;
        }
        const int64_t sz = pkt->fs->lseek(f, 0, ravenfs_entity_t::seek_end);
        if (sz < 0) {
            fmd_log(pkt, "fullmemdump: lseek(%s) 失败 rc=%ld", name, (long)sz);
            (void)pkt->fs->close(f);
            return (int)sz;
        }
        if (sz == 0) { adopted = true; break; }

        const int crc = pkt->fs->close(f);
        if (crc != 0) {
            fmd_log(pkt, "fullmemdump: close(%s) 失败 rc=%d", name, crc);
            return (crc < 0) ? crc : -RC_ERR_IO;
        }
        if (caller_named) {
            fmd_log(pkt, "fullmemdump: 指定名已存在 name=%s size=%ld",
                              name, (long)sz);
            return -RC_ERR_EXIST;
        }
        fmd_log(pkt, "fullmemdump: 名字冲突 name=%s size=%ld（%u/%u）",
                          name, (long)sz, attempt + 1, fmd_name_attempts);
    }
    if (!adopted) {
        fmd_log(pkt, "fullmemdump: %u 次仍撞上旧文件，放弃", fmd_name_attempts);
        return -RC_ERR_EXIST;
    }
    if (!caller_named) pkt->name = g_fmd_name;   /* 回填选中名，便于调用方打日志 */

    int rc = pkt->fs->truncate(f, 0);
    if (rc != 0) {
        fmd_log(pkt, "fullmemdump: truncate(0) 失败 rc=%d", rc);
        (void)pkt->fs->close(f);
        return (rc < 0) ? rc : -RC_ERR_STATE;
    }

    auto close_fail = [&](int code, const char* what) -> int {
        (void)pkt->fs->close(f);
        fmd_log(pkt, "fullmemdump: %s 失败 code=%d（文件保留，note 未写=不算完成）",
                          what, code);
        return code;
    };

    fmd_log(pkt, "fullmemdump: begin name=%s keep=%u skip=%lu data=%lu MiB "
                      "top=0x%lx phnum=%u",
                      name, (unsigned)nsegs, (unsigned long)skipped,
                      (unsigned long)(data_bytes >> 20), (unsigned long)top,
                      (unsigned)phnum);
    {
        uint32_t k = 0;
        for (uint64_t i = 0; i < pkt->segs_count; ++i) {
            const phymem_segment& s = pkt->pure_view[i];
            if (!fmd_ram_type(s.type) || s.size == 0) continue;
            fmd_log(pkt, "fullmemdump: seg[%u] pa=0x%lx len=0x%lx type=%s",
                              (unsigned)k, (unsigned long)s.start,
                              (unsigned long)s.size, fmd_type_name(s.type));
            ++k;
        }
    }

    /* ── 4. ELF 头 + 程序头 ── */
    fmd_ehdr eh{};
    static const uint8_t ident[16] = {0x7f, 'E', 'L', 'F', 2, 1, 1, 0,
                                      0, 0, 0, 0, 0, 0, 0, 0};
    __builtin_memcpy(eh.ident, ident, sizeof(ident));
    eh.type      = fmd_et_core;
    eh.machine   = fmd_em_x86_64;
    eh.version   = 1;
    eh.entry     = 0;
    eh.phoff     = fmd_ehdr_bytes;
    eh.shoff     = 0;
    eh.flags     = 0;
    eh.ehsize    = fmd_ehdr_bytes;
    eh.phentsize = fmd_phdr_bytes;
    eh.phnum     = (uint16_t)phnum;
    eh.shentsize = 0;
    eh.shnum     = 0;
    eh.shstrndx  = 0;

    if (!fmd_pwrite(pkt->fs, f, &eh, sizeof(eh), 0))
        return close_fail(-RC_ERR_IO, "写 ELF 头");

    uint64_t ph_off = fmd_ehdr_bytes;
    fmd_phdr ph{};
    ph.type   = fmd_pt_note;
    ph.flags  = 0;
    ph.offset = note_off;
    ph.vaddr  = 0;
    ph.paddr  = 0;
    ph.filesz = note_total;
    ph.memsz  = note_total;
    ph.align  = 0;
    if (!fmd_pwrite(pkt->fs, f, &ph, sizeof(ph), ph_off))
        return close_fail(-RC_ERR_IO, "写 NOTE phdr");
    ph_off += sizeof(ph);

    uint64_t cursor = data_off;
    for (uint64_t i = 0; i < pkt->segs_count; ++i) {
        const phymem_segment& s = pkt->pure_view[i];
        if (!fmd_ram_type(s.type) || s.size == 0) continue;

        fmd_phdr lp{};
        lp.type   = fmd_pt_load;
        lp.flags  = 0;                    /* 与 QEMU 非 paging 样本一致 */
        lp.offset = cursor;
        lp.vaddr  = s.start;              /* 非 paging：vaddr = paddr = 物理 */
        lp.paddr  = s.start;
        lp.filesz = s.size;
        lp.memsz  = s.size;
        lp.align  = 0;
        if (!fmd_pwrite(pkt->fs, f, &lp, sizeof(lp), ph_off))
            return close_fail(-RC_ERR_IO, "写 LOAD phdr");
        ph_off += sizeof(lp);
        cursor += s.size;
    }

    /* ── 5. PT_NOTE：调用方 notes（可选）；本函数的 note 区先清零 ──
     * SPARROW note 在全部段数据落盘之后才写（见步骤 7），中途掉电时这段
     * 保持全零 —— 外部工具看到"无有效 note"，不会被上一份文件的残影骗到
     * （trimmed 没有 unlink，文件是 truncate 复用的）。 */
    if (pkt->notes_bytes != 0) {
        if (!fmd_pwrite(pkt->fs, f, pkt->notes, pkt->notes_bytes, note_off))
            return close_fail(-RC_ERR_IO, "写调用方 notes");
    }
    if (caller_pad != pkt->notes_bytes) {
        static const uint8_t zeros[8] = {};
        const uint64_t pad = caller_pad - pkt->notes_bytes;
        if (!fmd_pwrite(pkt->fs, f, zeros, pad, note_off + pkt->notes_bytes))
            return close_fail(-RC_ERR_IO, "写 notes 对齐");
    }
    {
        static const uint8_t zeros[64] = {};
        uint64_t left = fmd_note_raw_bytes;
        uint64_t at   = our_note_off;
        while (left != 0) {
            const uint64_t n = (left < sizeof(zeros)) ? left : sizeof(zeros);
            if (!fmd_pwrite(pkt->fs, f, zeros, n, at))
                return close_fail(-RC_ERR_IO, "清零 note 区");
            at   += n;
            left -= n;
        }
    }

    /* ── 6. 段数据：窗口指针直读 → 1MiB pwrite（不额外拷贝）──
     * t0 卡在数据段开写前、t1 卡在最后一段落盘后：两点夹住的正是 dump
     * 写路径自己污染 DRAM（NVMe SQ/CQ / PRP / 驱动栈）的时间窗口。 */
    fmd_time_point_t t0{};
    if (pkt->time_fn != nullptr) pkt->time_fn(&t0);

    uint64_t off = data_off;
    uint64_t done_total = 0;
    uint64_t next_log = fmd_progress_bytes;
    for (uint64_t i = 0; i < pkt->segs_count; ++i) {
        const phymem_segment& s = pkt->pure_view[i];
        if (!fmd_ram_type(s.type) || s.size == 0) continue;

        const uint8_t* src = fmd_pa_ptr(pkt->phyaddr_access_window_base, s.start);
        uint64_t done = 0;
        while (done < s.size) {
            /* 独立线程的停止点：1 MiB 粒度足够（一次 pwrite 的实耗）。 */
            if (pkt->stop != nullptr &&
                __atomic_load_n(const_cast<uint64_t*>(pkt->stop),
                                __ATOMIC_RELAXED) != 0) {
                fmd_log(pkt, "fullmemdump: stop requested after %lu MiB"
                             "（文件保留，note 未写=不算完成）",
                        (unsigned long)(done_total >> 20));
                (void)pkt->fs->close(f);
                (void)pkt->fs->sync();
                return -RC_ERR_STATE;
            }

            uint64_t chunk = s.size - done;
            if (chunk > fmd_chunk_bytes) chunk = fmd_chunk_bytes;

            if (!fmd_pwrite(pkt->fs, f, src + done, chunk, off + done)) {
                fmd_log(pkt, "fullmemdump: 段 pa=0x%lx 写失败 off=0x%lx",
                                  (unsigned long)s.start,
                                  (unsigned long)(off + done));
                return close_fail(-RC_ERR_IO, "写段数据");
            }
            done += chunk;
            done_total += chunk;
            if (pkt->progress != nullptr)
                pkt->progress(pkt->progress_ctx, done_total, data_bytes);
            if (done_total >= next_log || done_total == data_bytes) {
                fmd_log(pkt, "fullmemdump: progress %lu/%lu MiB",
                                  (unsigned long)(done_total >> 20),
                                  (unsigned long)(data_bytes >> 20));
                next_log += fmd_progress_bytes;
            }
        }
        off += s.size;
    }
    if (off != data_off + data_bytes)
        return close_fail(-RC_ERR_STATE, "段长度对账");

    fmd_time_point_t t1{};
    if (pkt->time_fn != nullptr) pkt->time_fn(&t1);

    /* ── 7. SPARROW note：全部段落盘后才写（有效 note = 完成印章）──
     * desc 的静态部分由调用方预填（CPU 拓扑 / GS 复合体基址 / 内核四段 /
     * 镜像身份），时间窗口与 all_dump_bytes_count 在这里回填；写完才 close/sync。 */
    {
        SparrowOS_note_struct_t nd{};
        if (pkt->os_note != nullptr) nd = *pkt->os_note;

        nd.dump_start_posix_s   = t0.posix_s;
        nd.start_dump_ns        = t0.nanoseconds;
        nd.end_dump_ns          = t1.nanoseconds;
        nd.dump_end_posix_s     = t1.posix_s;
        nd.all_dump_bytes_count = data_bytes;

        if (pkt->os_note != nullptr) *pkt->os_note = nd;   /* 回填给调用方打日志 */

        uint8_t note[fmd_note_raw_bytes];
        __builtin_memset(note, 0, sizeof(note));
        fmd_nhdr nh{};
        nh.namesz = fmd_note_name_bytes;
        nh.descsz = fmd_note_desc_bytes;
        nh.type   = fmd_note_type;
        __builtin_memcpy(note, &nh, sizeof(nh));
        __builtin_memcpy(note + fmd_nhdr_bytes, SPARROWOS_VMCORE_NOTE_OWNER,
                         fmd_note_name_bytes);
        __builtin_memcpy(note + fmd_nhdr_bytes + fmd_note_name_bytes,
                         &nd, sizeof(nd));
        if (!fmd_pwrite(pkt->fs, f, note, sizeof(note), our_note_off))
            return close_fail(-RC_ERR_IO, "写 SPARROW note");

        // note 写成功 = 身份字段真的进了盘。把这行打进日志：不必等离线工具，
        // 现场就能确认"这次转储带了 build_id"（前日志时代唯一可读的旁证）。
        {
            char hex[2 * KERNEL_BUILD_ID_MAX + 1];
            char* p = hex;
            const uint32_t n = (nd.kernel_id.build_id_len > KERNEL_BUILD_ID_MAX)
                                   ? KERNEL_BUILD_ID_MAX
                                   : nd.kernel_id.build_id_len;
            static const char k_digits[] = "0123456789abcdef";
            for (uint32_t i = 0; i < n; ++i) {
                *p++ = k_digits[(nd.kernel_id.build_id[i] >> 4) & 0xF];
                *p++ = k_digits[nd.kernel_id.build_id[i] & 0xF];
            }
            *p = '\0';
            fmd_log(pkt, "fullmemdump: note v2 descsz=%u build_id=%s segs=%u/4 usable=%s",
                              (unsigned)fmd_note_desc_bytes,
                              (n != 0) ? hex : "(none)",
                              (unsigned)__builtin_popcount(nd.kernel_id.seg_hash_mask),
                              kernel_identity_is_usable(&nd.kernel_id) ? "yes" : "NO");
        }
    }

    /* ── 8. 提交：close = inode 唯一提交点；sync = 位图 → fr → SB ── */
    rc = pkt->fs->close(f);
    if (rc != 0) {
        fmd_log(pkt, "fullmemdump: close 失败 rc=%d", rc);
        return (rc < 0) ? rc : -RC_ERR_IO;
    }
    rc = pkt->fs->sync();
    if (rc != 0) {
        fmd_log(pkt, "fullmemdump: sync 失败 rc=%d", rc);
        return (rc < 0) ? rc : -RC_ERR_IO;
    }

    fmd_log(pkt, "fullmemdump: persisted name=%s size=%lu segs=%u top=0x%lx "
                      "dump_start_s=%lu start_ns=%lu end_ns=%lu dump_end_s=%lu",
                      name, (unsigned long)total_bytes, (unsigned)nsegs,
                      (unsigned long)top,
                      (unsigned long)t0.posix_s, (unsigned long)t0.nanoseconds,
                      (unsigned long)t1.nanoseconds, (unsigned long)t1.posix_s);
    return 0;
}
