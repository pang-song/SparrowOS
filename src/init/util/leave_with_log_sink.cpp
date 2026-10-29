/**
 * leave_with_log_sink.cpp — init_leave_with_log_sink 的正式实现（W7 / M1）
 *
 * 唯一正式路径（W1–W6 的分段探针是开发脚手架，已从生产路径移除；完整演进
 * 历史在 git log 里，不进生产代码）：
 *
 *   ① ravenfs_entity_t 挂载（SB 三连验 → 几何 → 位图自检 → inode 数据面 →
 *      root inode）；失败打印并返回 -res；
 *   ② **选日志名**（盐化 + 冲突重试，见下）→ open（不存在则由 dentry 层创建
 *      REGULAR）；失败返回 -err；
 *   ③ truncate(file, 0) —— 丢掉同名空文件里的残留（正常是 no-op）；
 *   ④ pwrite 88B 头 → pwrite 全部 payload（inline → direct，卷碎片化时数据面
 *      自行走 extent；这一步不感知形态）；
 *   ⑤ close（inode 唯一提交点）→ sync（位图 → fr → SB → flush）；
 *   ⑥ **全量回读校验**：按选中的名字重新 open 读 inode，按 64KiB 分块 pread，
 *      对「88B 头 ‖ payload」逐字节比对；任何一处不一致都打印
 *      `ravenfs sink: verify mismatch at off=<字节偏移>` 并返回负值。
 *   ⑦ 校验通过后才打印固定格式行并返回 0：
 *      `ravenfs sink: log persisted name=<名字> size=<88+payload_bytes> xxh64=<16位hex>`
 *
 * 日志名（设计方 2026-10-28 要求：**每次重启不同**，不再硬编码 /init.log）：
 *   名字 = `init_log_<16 位小写 hex>.txt`（29B ≤ 40B 内联名上限，无长名数据面）。
 *   salt = XXH64(seed=0) over {rdtsc, hdr->mileage, hdr->record_count,
 *                              payload_bytes, attempt}；
 *   · rdtsc 保证每次启动（以及同一进程内连续两次调用）不同；
 *   · mileage / record_count / payload_bytes 让"同一 TSC 量级"的两次运行也分开；
 *   · attempt 只在**撞上旧日志**时递增。
 *   冲突判定：open 成功（不存在则创建）后查 size——size > 0 ⇒ 撞上历史日志 →
 *   close 并换 attempt 重算名字，最多 8 次；size == 0（新建或空文件）⇒ 采用。
 *   8 次仍冲突返回 -RC_ERR_EXIST：**绝不覆盖旧日志、绝不谎报成功**。
 *   （单线程、无 unlink、无并发，size 是唯一的冲突信号；老日志自然堆积留档。）
 *
 * hash 定义：XXH64(seed = 0) over 文件全文（88B 头在前、payload 紧随），与宿主
 *   `src/tests/ravenfs_readback_verify.cpp` 对读回全文算的值同算法同口径，可直接
 *   比对（M1：宿主按串口给出的 name 读回，逐字节一致）。
 *
 * hash 为什么必须流式：88B 头在栈上、payload 是 ring_log 的 2MiB 缓冲，两者内存
 *   不连续；init 堆只有 2MiB 且 draft §5.4 禁止整文件入内存，所以用
 *   rfs::xxh64_state 两段 update —— 与 rfs::xxh64_seed0 逐位等价（宿主
 *   src/tests/xxh64_stream_test.cpp 对拍），不是另起一套哈希。
 *
 * 回读缓冲为什么是静态 64KiB：init 栈已被多处 4KiB 级缓冲依赖，不再往上叠
 *   64KiB；BSS 里的 64KiB 校验 scratch 单线程独享（本世界无并发），不占堆、不占栈。
 *
 * M1 口径：返回 0 =「日志已成为卷上某个 init_log_<salt>.txt 的持久内容，并且刚被
 *   本函数全量读回比对通过」。失败一律负值，绝不谎报（W3–W6 的 sink 返回 -1 正是
 *   这个纪律）。内核侧 AP/sched iret 帧竞态（Docs/Debug/BUG_ap_bringup_iret_race.md）
 *   与本层无关：验收按「多轮取 KSHELL 且校验通过」的口径，见 Docs §6 W7 记录。
 *
 * 弱符号：panic.elf / 未来完整写路径的同名强符号可覆盖本实现。
 */
#include "init/util/leave_with_log.h"
#include "init/util/fullmemdump.h"
#include "memory/memory_base.h"
#include "init/trimmed_ravenfs_driver.hpp"
#include "init/ravenfs/rfs_dentry.h"
#include "init/ravenfs/rfs_platform.h"

#include <ravenfs/rc.hpp>

namespace {

/// 落盘头长度：leave_with_log_header 恒 88B（static_assert 在 leave_with_log.h）
constexpr uint64_t sink_header_bytes = 88;

/// 回读分块：64KiB（BSS 常驻，避免在 init 栈上再叠一层大缓冲）
constexpr uint64_t verify_chunk_bytes = 64 * 1024;
uint8_t g_verify_buf[verify_chunk_bytes];

/// 名字上限："init_log_" + 16 hex + ".txt" = 29B（+1 结尾）；≤ 40B 内联名上限
constexpr uint32_t log_name_chars  = 29;
constexpr uint32_t log_name_max    = log_name_chars + 1;
constexpr uint32_t log_name_attempts = 8;   ///< 冲突重试上限（见文件头）

/// 一次性读 TSC；非 x86 宿主（只有自测会碰到）退化为 0（靠其它盐项区分）。
inline uint64_t sink_rdtsc()
{
#if defined(__x86_64__) || defined(__i386__)
    return (uint64_t)__builtin_ia32_rdtsc();
#else
    return 0;
#endif
}

/// 64 位值 → 16 位小写 hex（freestanding：init.elf 无 snprintf/libc）
void u64_hex16(uint64_t v, char out[16])
{
    static const char digits[17] = "0123456789abcdef";
    for (uint32_t i = 0; i < 16; ++i) out[15 - i] = digits[(v >> (i * 4)) & 0xF];
}

/// 日志名 = init_log_<16 hex>.txt（29B，NUL 结尾占 30B）
void make_log_name(uint64_t salt, char out[log_name_max])
{
    static const char prefix[] = "init_log_";
    uint32_t n = 0;
    while (prefix[n] != '\0') { out[n] = prefix[n]; ++n; }
    char hex[16];
    u64_hex16(salt, hex);
    for (uint32_t i = 0; i < 16; ++i) out[n + i] = hex[i];
    n += 16;
    static const char suffix[] = ".txt";
    for (uint32_t i = 0; i < 4; ++i) out[n + i] = suffix[i];
    n += 4;
    out[n] = '\0';
}

/// 盐 = XXH64(seed=0) over {tsc, mileage, record_count, payload_bytes, attempt}
struct salt_mix {
    uint64_t tsc;
    uint64_t mileage;
    uint64_t record_count;
    uint64_t payload_bytes;
    uint64_t attempt;
};

uint64_t sink_salt(const leave_with_log_header* hdr, uint64_t payload_bytes, uint32_t attempt)
{
    salt_mix mix{};
    mix.tsc           = sink_rdtsc();
    mix.mileage       = (hdr != nullptr) ? hdr->mileage : 0;
    mix.record_count  = (hdr != nullptr) ? hdr->record_count : 0;
    mix.payload_bytes = payload_bytes;
    mix.attempt       = attempt;
    return rfs::xxh64_seed0(&mix, sizeof(mix));
}

/**
 * 逐字节比对一块；不一致时打印**文件内绝对偏移**并返回 false。
 * @param base_off got[0] 在文件中的偏移
 */
bool block_matches(const uint8_t* got, const uint8_t* want, uint64_t n, uint64_t base_off)
{
    for (uint64_t i = 0; i < n; ++i) {
        if (got[i] != want[i]) {
            rfs::platform_log("ravenfs sink: verify mismatch at off=%lu",
                              (unsigned long)(base_off + i));
            return false;
        }
    }
    return true;
}

/**
 * 重挂载读回路径：按**选中的名字**重新 open（从盘上读 inode）→ 分块 pread →
 * 逐字节比对。
 *
 * 为什么要重新 open 而不是复用写句柄：close 已把 inode 提交，重新 open 走的
 * dentry_lookup + inode_read 才是「盘上真的能读回这个文件」的证据。
 *
 * @return 0 = 全文一致；负数 = -RC_ERR_*
 */
int verify_readback(ravenfs_entity_t& fs, const char* name,
                    const uint8_t hdr_bytes[sink_header_bytes],
                    const void* payload, uint64_t payload_bytes)
{
    const uint64_t total = sink_header_bytes + payload_bytes;

    living_file_t r = fs.open(name);
    if (!r.valid()) {
        rfs::platform_log("ravenfs sink: verify open(%s) failed err=%d", name, r.err);
        return (r.err < 0) ? r.err : -RC_ERR_STATE;
    }

    int rc = 0;

    /* size 也核一遍：pwrite 成功但 inode size 没提交，是最容易漏的错 */
    const int64_t fsize = fs.lseek(r, 0, ravenfs_entity_t::seek_end);
    if (fsize != (int64_t)total) {
        rfs::platform_log("ravenfs sink: verify size=%ld want=%lu",
                          (long)fsize, (unsigned long)total);
        rc = -RC_ERR_STATE;
    }

    const uint8_t* pl = static_cast<const uint8_t*>(payload);

    uint64_t off = 0;
    while (rc == 0 && off < total) {
        uint64_t n = total - off;
        if (n > verify_chunk_bytes) n = verify_chunk_bytes;

        const int64_t got = fs.pread(r, g_verify_buf, n, off);
        if (got != (int64_t)n) {
            rfs::platform_log("ravenfs sink: verify short read off=%lu got=%ld want=%lu",
                              (unsigned long)off, (long)got, (unsigned long)n);
            rc = (got < 0) ? (int)got : -RC_ERR_IO;
            break;
        }

        uint64_t done = 0;
        if (off < sink_header_bytes) {
            const uint64_t h = (n < sink_header_bytes - off) ? n
                                                             : (sink_header_bytes - off);
            if (!block_matches(g_verify_buf, hdr_bytes + off, h, off)) {
                rc = -RC_ERR_STATE;
                break;
            }
            done = h;
        }
        if (done < n) {
            /* 越过 88B 头之后全是 payload；这里 done < n ⇒ payload_bytes > 0 */
            const uint64_t poff = off + done - sink_header_bytes;
            if (!block_matches(g_verify_buf + done, pl + poff, n - done, off + done)) {
                rc = -RC_ERR_STATE;
                break;
            }
        }
        off += n;
    }

    const int crc = fs.close(r);   /* 纯读句柄：close 写回的 inode 未被改动 */
    if (rc == 0 && crc != 0) {
        rfs::platform_log("ravenfs sink: verify close failed rc=%d", crc);
        rc = (crc < 0) ? crc : -RC_ERR_IO;
    }
    return rc;
}

} // namespace

extern "C" __attribute__((weak))
int init_leave_with_log_sink(const leave_with_log_header* hdr,
                             const void* payload,
                             uint64_t payload_bytes,
                             const char* target_uuid,
                             blk::device* target)
{
    if (target == nullptr) {
        rfs::platform_log("ravenfs sink: 目标设备为空，无法挂载（uuid=%s）",
                          (target_uuid != nullptr) ? target_uuid : "");
        return -RC_ERR_STATE;
    }
    if (payload == nullptr && payload_bytes != 0) {
        rfs::platform_log("ravenfs sink: payload 为空但长度=%lu",
                          (unsigned long)payload_bytes);
        return -RC_ERR_STATE;
    }
    /* 文件尺寸要落 inode.size（64 位但接口全程 int64_t 返回），先挡溢出 */
    if (payload_bytes > (uint64_t)INT64_MAX - sink_header_bytes) {
        rfs::platform_log("ravenfs sink: payload 过大 %lu", (unsigned long)payload_bytes);
        return -RC_ERR_STATE;
    }

    /* 头来源：优先 hdr 结构体前 88B；为空时退化为 payload 前 88B（并注明）。
     * 两条路径下「落盘内容」都是 hdr_bytes ‖ payload，hash 也按这个定义算。 */
    uint8_t hdr_bytes[sink_header_bytes];
    if (hdr != nullptr) {
        __builtin_memcpy(hdr_bytes, hdr, sink_header_bytes);
    } else if (payload != nullptr && payload_bytes >= sink_header_bytes) {
        __builtin_memcpy(hdr_bytes, payload, sink_header_bytes);
        rfs::platform_log("ravenfs sink: hdr 为空，头取 payload 前 88B");
    } else {
        rfs::platform_log("ravenfs sink: 头来源不可用（hdr=NULL 且 payload<%luB）",
                          (unsigned long)sink_header_bytes);
        return -RC_ERR_STATE;
    }

    /* ① 挂载 */
    int eres = RC_ERR_STATE;
    ravenfs_entity_t fs(target, &eres);
    if (eres != RC_OK) {
        if (eres == 0) eres = RC_ERR_STATE;   /* 防御：失败绝不翻译成 0 */
        rfs::platform_log("ravenfs sink: 挂载失败 res=%d（uuid=%s）", eres,
                          (target_uuid != nullptr) ? target_uuid : "");
        return -eres;
    }

    /* ② 选名字（盐化）+ 打开/创建；撞上旧日志（size > 0）就换盐重试。
     *    size == 0 ⇒ 新建或空文件，采用。8 次仍冲突 → 负值（不覆盖旧日志）。 */
    char name[log_name_max];
    living_file_t f{};
    uint64_t salt = 0;
    bool adopted = false;
    for (uint32_t attempt = 0; attempt < log_name_attempts; ++attempt) {
        salt = sink_salt(hdr, payload_bytes, attempt);
        make_log_name(salt, name);

        f = fs.open(name);
        if (!f.valid()) {
            rfs::platform_log("ravenfs sink: open(%s) 失败 err=%d", name, f.err);
            return (f.err < 0) ? f.err : -RC_ERR_STATE;
        }

        const int64_t size = fs.lseek(f, 0, ravenfs_entity_t::seek_end);
        if (size < 0) {
            rfs::platform_log("ravenfs sink: lseek(%s) 失败 rc=%ld", name, (long)size);
            (void)fs.close(f);
            return (int)size;
        }
        if (size == 0) {
            adopted = true;
            break;
        }

        /* 撞上历史日志：关掉句柄（纯读，不改盘），换 attempt 重算名字 */
        const int crc = fs.close(f);
        if (crc != 0) {
            rfs::platform_log("ravenfs sink: close(%s) 失败 rc=%d", name, crc);
            return (crc < 0) ? crc : -RC_ERR_IO;
        }
        rfs::platform_log("ravenfs sink: 名字冲突 name=%s size=%ld（第 %u/%u 次重试）",
                          name, (long)size, attempt + 1, log_name_attempts);
    }
    if (!adopted) {
        rfs::platform_log("ravenfs sink: %u 次仍撞上旧日志，放弃（不覆盖旧日志）",
                          log_name_attempts);
        return -RC_ERR_EXIST;
    }

    /* ③ 清空残留（新建 = size 0，等价 no-op；落在空文件上也是 no-op） */
    int rc = fs.truncate(f, 0);
    if (rc != 0) {
        rfs::platform_log("ravenfs sink: truncate(0) 失败 rc=%d", rc);
        (void)fs.close(f);
        return (rc < 0) ? rc : -RC_ERR_STATE;
    }

    /* ④ 写头 + 写全部 payload（数据面自行分片 / 选形态） */
    const int64_t w1 = fs.pwrite(f, hdr_bytes, sink_header_bytes, 0);
    int64_t w2 = 0;
    if (w1 == (int64_t)sink_header_bytes && payload_bytes != 0)
        w2 = fs.pwrite(f, payload, payload_bytes, sink_header_bytes);

    if (w1 != (int64_t)sink_header_bytes || w2 != (int64_t)payload_bytes) {
        rfs::platform_log("ravenfs sink: write 失败 w1=%ld w2=%ld payload=%lu",
                          (long)w1, (long)w2, (unsigned long)payload_bytes);
        (void)fs.close(f);
        return -RC_ERR_IO;
    }

    /* ⑤ 提交：close = inode 唯一提交点；sync = 位图 → fr → SB → flush */
    rc = fs.close(f);
    if (rc != 0) {
        rfs::platform_log("ravenfs sink: close 失败 rc=%d", rc);
        return (rc < 0) ? rc : -RC_ERR_IO;
    }
    rc = fs.sync();
    if (rc != 0) {
        rfs::platform_log("ravenfs sink: sync 失败 rc=%d", rc);
        return (rc < 0) ? rc : -RC_ERR_IO;
    }

    /* ⑥ 全量回读校验（失败由 verify_readback 打印具体偏移/原因） */
    rc = verify_readback(fs, name, hdr_bytes, payload, payload_bytes);
    if (rc != 0) return (rc < 0) ? rc : -RC_ERR_STATE;

    /* ⑦ hash（与 xxh64_seed0 等价的两段流式累加）+ 固定成功行 */
    rfs::xxh64_state hs;
    rfs::xxh64_reset(&hs);
    rfs::xxh64_update(&hs, hdr_bytes, sink_header_bytes);
    if (payload_bytes != 0) rfs::xxh64_update(&hs, payload, payload_bytes);
    const uint64_t digest = rfs::xxh64_digest(&hs);

    rfs::platform_log("ravenfs sink: log persisted name=%s size=%lu xxh64=%016lx",
                      name, (unsigned long)(sink_header_bytes + payload_bytes),
                      (unsigned long)digest);
    return 0;
}
/* ════════════════════════════════════════════════════════════════════
 * fullmemdump —— 整机物理 DRAM → 与 QEMU `.vmcore` 同构的 ELF core
 *
 * 契约来源：`Tools/tcg-trace/qmp-dump-vmcore.py` 抓到的官方 vmcore
 *   （QMP `dump-guest-memory`，`format=elf`，`paging=false`）。下游工具链
 *   只认这一套：
 *     · `vmcore-mkcore.py` 按 PT_LOAD 建物理段表，再走 `kspace_up_half`
 *       重建虚拟视角 `.core`；
 *     · `gdb kernel.elf <tag>.vmcore` 直接看到物理地址视图；
 *     · `ring-dump.py` / `Tools/wraith/stackcheck.sh` 吃 mkcore 的产物。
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
constexpr uint32_t fmd_note_desc_bytes = sizeof(SparrowOS_note_struct_t);   ///< 176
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
    switch (t) {
    case freeSystemRam:
    case EFI_LOADER_CODE:
    case EFI_LOADER_DATA:
    case EFI_BOOT_SERVICES_CODE:
    case EFI_BOOT_SERVICES_DATA:
    case EFI_RUNTIME_SERVICES_CODE:
    case EFI_RUNTIME_SERVICES_DATA:
    case EFI_ACPI_RECLAIM_MEMORY:
    case EFI_ACPI_MEMORY_NVS:
    case OS_KERNEL_DATA:
    case OS_KERNEL_CODE:
    case OS_KERNEL_STACK:
    case OS_ALLOCATABLE_MEMORY:
    case OS_PGTB_SEGS:
    case OS_RESERVED_MEMORY:
        return true;
    default:
        return false;   ///< 含 MMIO / IO_PORT / HOLE / 设备 framebuffer / UNACCEPTED
    }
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
    mix.tsc        = sink_rdtsc();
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
uint32_t fmd_name_hex_digits(const char* prefix)
{
    const uint32_t plen = fmd_strlen(prefix);
    constexpr uint32_t suffix_len = 7;   /* ".vmcore" */
    constexpr uint32_t min_hex    = 8;
    if (plen + 1 + min_hex + suffix_len > fmd_name_cap) return 0;
    uint32_t hex = fmd_name_cap - plen - 1 - suffix_len;
    if (hex > 16) hex = 16;
    return hex;
}

void fmd_make_name(uint64_t salt, const char* prefix, uint32_t hex_digits,
                   char out[fmd_name_cap + 1])
{
    static const char suffix[] = ".vmcore";
    uint32_t n = 0;
    while (prefix[n] != '\0') { out[n] = prefix[n]; ++n; }
    out[n++] = '_';

    char hex[16];
    u64_hex16(salt, hex);
    const uint32_t skip = 16 - hex_digits;   /* 取低 hex_digits 位（盐的熵在低位） */
    for (uint32_t i = 0; i < hex_digits; ++i) out[n + i] = hex[skip + i];
    n += hex_digits;

    for (uint32_t i = 0; i < 7; ++i) out[n + i] = suffix[i];
    n += 7;
    out[n] = '\0';
}

bool fmd_pwrite(ravenfs_entity_t* fs, living_file_t f,
                const void* buf, uint64_t len, uint64_t off)
{
    if (len == 0) return true;
    return fs->pwrite(f, buf, len, off) == (int64_t)len;
}


} // namespace

int fullmemdump(fullmemdump_info_t* pkt)
{
    if (pkt == nullptr || pkt->fs == nullptr || pkt->pure_view == nullptr ||
        pkt->segs_count == 0) {
        rfs::platform_log("fullmemdump: 参数非法");
        return -RC_ERR_STATE;
    }
    if (pkt->notes == nullptr && pkt->notes_bytes != 0) {
        rfs::platform_log("fullmemdump: notes 为空但长度=%lu",
                          (unsigned long)pkt->notes_bytes);
        return -RC_ERR_STATE;
    }
    if (pkt->dir_path != nullptr && pkt->dir_path[0] != '\0') {
        const char* d = pkt->dir_path;
        if (!(d[0] == '/' && d[1] == '\0')) {
            rfs::platform_log("fullmemdump: dir_path=%s 不支持（trimmed 只有根目录）", d);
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
            rfs::platform_log("fullmemdump: seg[%lu] 地址溢出", (unsigned long)i);
            return -RC_ERR_STATE;
        }
        if (data_bytes > ~0ULL - s.size) {
            rfs::platform_log("fullmemdump: 总字节溢出");
            return -RC_ERR_STATE;
        }
        const uint64_t end = s.start + s.size;
        ++nsegs;
        data_bytes += s.size;
        if (end > top) top = end;
    }
    if (nsegs == 0) {
        rfs::platform_log("fullmemdump: 没有可 dump 的 RAM 段");
        return -RC_ERR_STATE;
    }
    if ((uint64_t)nsegs + 1 > 0xFFFF) {
        rfs::platform_log("fullmemdump: 段数 %u 超过 e_phnum 上限", (unsigned)nsegs);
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
        rfs::platform_log("fullmemdump: dump 超过 INT64_MAX");
        return -RC_ERR_STATE;
    }
    const uint64_t total_bytes = data_off + data_bytes;

    /* ── 3. 选名 + 建文件（自动名撞旧文件换盐重试）── */
    const bool caller_named = (pkt->name != nullptr && pkt->name[0] != '\0');
    char* name = caller_named ? pkt->name : g_fmd_name;
    const char* prefix = (pkt->name_prefix != nullptr && pkt->name_prefix[0] != '\0')
                             ? pkt->name_prefix : "memdump";
    uint32_t name_hex = 0;
    if (!caller_named) {
        name_hex = fmd_name_hex_digits(prefix);
        if (name_hex == 0) {
            rfs::platform_log("fullmemdump: 名字前缀太长 prefix=%s", prefix);
            return -RC_ERR_NAME_LEN;
        }
    }
    if (caller_named) {
        uint32_t n = 0;
        while (name[n] != '\0') ++n;
        if (n > fmd_name_cap) {
            rfs::platform_log("fullmemdump: 指定名超过 %uB", (unsigned)fmd_name_cap);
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
        if (!caller_named)
            fmd_make_name(fmd_salt(nsegs, data_bytes, top, attempt),
                          prefix, name_hex, g_fmd_name);

        f = pkt->fs->open(name);
        if (!f.valid()) {
            rfs::platform_log("fullmemdump: open(%s) 失败 err=%d", name, f.err);
            return (f.err < 0) ? f.err : -RC_ERR_STATE;
        }
        const int64_t sz = pkt->fs->lseek(f, 0, ravenfs_entity_t::seek_end);
        if (sz < 0) {
            rfs::platform_log("fullmemdump: lseek(%s) 失败 rc=%ld", name, (long)sz);
            (void)pkt->fs->close(f);
            return (int)sz;
        }
        if (sz == 0) { adopted = true; break; }

        const int crc = pkt->fs->close(f);
        if (crc != 0) {
            rfs::platform_log("fullmemdump: close(%s) 失败 rc=%d", name, crc);
            return (crc < 0) ? crc : -RC_ERR_IO;
        }
        if (caller_named) {
            rfs::platform_log("fullmemdump: 指定名已存在 name=%s size=%ld",
                              name, (long)sz);
            return -RC_ERR_EXIST;
        }
        rfs::platform_log("fullmemdump: 名字冲突 name=%s size=%ld（%u/%u）",
                          name, (long)sz, attempt + 1, fmd_name_attempts);
    }
    if (!adopted) {
        rfs::platform_log("fullmemdump: %u 次仍撞上旧文件，放弃", fmd_name_attempts);
        return -RC_ERR_EXIST;
    }
    if (!caller_named) pkt->name = g_fmd_name;   /* 回填选中名，便于调用方打日志 */

    int rc = pkt->fs->truncate(f, 0);
    if (rc != 0) {
        rfs::platform_log("fullmemdump: truncate(0) 失败 rc=%d", rc);
        (void)pkt->fs->close(f);
        return (rc < 0) ? rc : -RC_ERR_STATE;
    }

    auto close_fail = [&](int code, const char* what) -> int {
        (void)pkt->fs->close(f);
        rfs::platform_log("fullmemdump: %s 失败 code=%d（文件保留，note 未写=不算完成）",
                          what, code);
        return code;
    };

    rfs::platform_log("fullmemdump: begin name=%s keep=%u skip=%lu data=%lu MiB "
                      "top=0x%lx phnum=%u",
                      name, (unsigned)nsegs, (unsigned long)skipped,
                      (unsigned long)(data_bytes >> 20), (unsigned long)top,
                      (unsigned)phnum);
    {
        uint32_t k = 0;
        for (uint64_t i = 0; i < pkt->segs_count; ++i) {
            const phymem_segment& s = pkt->pure_view[i];
            if (!fmd_ram_type(s.type) || s.size == 0) continue;
            rfs::platform_log("fullmemdump: seg[%u] pa=0x%lx len=0x%lx type=%s",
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
            uint64_t chunk = s.size - done;
            if (chunk > fmd_chunk_bytes) chunk = fmd_chunk_bytes;

            if (!fmd_pwrite(pkt->fs, f, src + done, chunk, off + done)) {
                rfs::platform_log("fullmemdump: 段 pa=0x%lx 写失败 off=0x%lx",
                                  (unsigned long)s.start,
                                  (unsigned long)(off + done));
                return close_fail(-RC_ERR_IO, "写段数据");
            }
            done += chunk;
            done_total += chunk;
            if (done_total >= next_log || done_total == data_bytes) {
                rfs::platform_log("fullmemdump: progress %lu/%lu MiB",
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
     * desc 的静态部分由调用方预填（CPU 拓扑 / GS 复合体基址 / 内核四段），
     * 时间窗口与 all_dump_bytes_count 在这里回填；写完才 close/sync。 */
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
    }

    /* ── 8. 提交：close = inode 唯一提交点；sync = 位图 → fr → SB ── */
    rc = pkt->fs->close(f);
    if (rc != 0) {
        rfs::platform_log("fullmemdump: close 失败 rc=%d", rc);
        return (rc < 0) ? rc : -RC_ERR_IO;
    }
    rc = pkt->fs->sync();
    if (rc != 0) {
        rfs::platform_log("fullmemdump: sync 失败 rc=%d", rc);
        return (rc < 0) ? rc : -RC_ERR_IO;
    }

    rfs::platform_log("fullmemdump: persisted name=%s size=%lu segs=%u top=0x%lx "
                      "dump_start_s=%lu start_ns=%lu end_ns=%lu dump_end_s=%lu",
                      name, (unsigned long)total_bytes, (unsigned)nsegs,
                      (unsigned long)top,
                      (unsigned long)t0.posix_s, (unsigned long)t0.nanoseconds,
                      (unsigned long)t1.nanoseconds, (unsigned long)t1.posix_s);
    return 0;
}
