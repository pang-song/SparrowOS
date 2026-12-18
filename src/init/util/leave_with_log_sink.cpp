/**
 * leave_with_log_sink.cpp — init_leave_with_log_sink 的正式实现（W7 / M1）
 *
 * 唯一正式路径（W1–W6 的分段探针是开发脚手架，已从生产路径移除；完整演进
 * 历史在 git log 里，不进生产代码）：
 *
 *   ① ravenfs_entity_t 挂载（SB 三连验 → 几何 → 位图自检 → inode 数据面 →
 *      root inode）；失败打印并返回 -res；
 *   ② 先 scan 一遍环定**落盘形态**（能渲染成文本 → 文本；否则二进制兜底）；
 *   ③ **选日志名**（盐化 + 冲突重试，见下）→ open（不存在则由 dentry 层创建
 *      REGULAR）→ truncate(0)（丢掉同名空文件里的残留，正常是 no-op）；
 *   ④ 写内容（两种形态二选一）：
 *      · 文本：`ringtext::render` 流式渲染（2KiB 缓冲 → pwrite），正文是
 *        `[ts] [seq] [LEVEL  ] body` 一行一条，开头 `#` 信息块；
 *      · 二进制：88B 头 + payload **有效前缀**（inline → direct，卷碎片化时
 *        数据面自行走 extent；这一步不感知形态）；
 *   ⑤ close（inode 唯一提交点）→ sync（位图 → fr → SB → flush）；
 *   ⑥ **全量回读校验**：按选中的名字重新 open 读 inode，按 64KiB 分块 pread，
 *      逐字节比对全文；文本形态是**用同一段渲染代码重放**再比对（等于同时
 *      验证渲染确定性），二进制形态比对「88B 头 ‖ payload」。任何一处不一致
 *      都打印 `ravenfs sink: verify mismatch at off=<字节偏移>` 并返回负值。
 *   ⑦ 校验通过后才打印固定格式行并返回 0：
 *      `ravenfs sink: log persisted name=<名字> size=<字节数> xxh64=<16位hex>`
 *
 * 为什么落盘件直接是文本（2026-11-02 设计方决策「一步到位」）：
 *   原形态是二进制环（17B 头 + body），宿主必须跑 dev_tools/logtext/logtext.py 才
 *   看得懂。现在 sink 内直接渲染成人可读文本 → 宿主 `cat` 即可，且不再需要
 *   一次「拖出来再转换」的手工步骤。渲染规则与 logtext.py 逐条一致（同一份
 *   环、两套实现、宿主对拍逐行相同），宿主工具因此退化为「读旧 .txt 原始件 /
 *   读 .bin 兜底件」。
 *   代价是盘上不再有二进制原件：所以**渲染不出记录时退回二进制**（decoded==0，
 *   例如环被写坏、或调用方给了 hdr == nullptr 的老路径），后缀 .bin，保证
 *   证据不丢。
 *
 * 为什么只写有效前缀（2026-11-02，设计方：2MiB 文件 97.9% 是零填充）：
 *   调用方给的是**整个环缓冲**（buffSize）+ 里程快照；环语义是
 *   `valid = min(mileage, buffSize)`，其后的字节从没被写过，全是零。原实现整块
 *   落盘，于是 init 日志一次 ~360 条记录却占 2MiB（实测 19 份样本 mileage
 *   仅 21–44KiB）。现在只写 payload[0 .. min(mileage, buffSize))：
 *   · mileage ≤ buffSize（未回绕）→ 有效历史恰好是缓冲前缀，无需搬环；
 *   · mileage > buffSize（已回绕）→ 整块都有效，照写全量；
 *   · header 的 payload_bytes / total_bytes 同步改写为实际字节数，落盘文件
 *     自洽（宿主 logtext.py 对「payload 被截断」早有分支，读法不变）。
 *   磁盘收益 2MiB → 约 30KiB；代价是 header 里的 payload_bytes 不再等于
 *   buff_size —— 后者仍是环的几何真值，两者语义从此分开。
 *
 * 日志名（设计方 2026-10-28 要求：**每次重启不同**，不再硬编码 /init.log）：
 *   名字 = `init_log_<16 位小写 hex><扩展名>`，扩展名恒 4 字符（`.log` 文本 /
 *   `.bin` 二进制兜底 / `.txt` 2026-11-02 之前的旧构件），总长 29B ≤ 40B 内联名
 *   上限，无长名数据面。
 *
 * 日志目录（设计方 2026-11-02 第 3 跳）：落在卷内 `/sparrowOS_logs/`，宿主挂载
 *   该卷就是 `/mnt/huge_data/sparrowOS_logs/`。目录不存在时 sink 自己
 *   mkdir（`ravenfs_entity_t::mkdir`，幂等）；**mkdir 失败就退回卷根** ——
 *   日志的使命是留下来，不因为目录整洁而丢日志。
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
 * hash 定义：XXH64(seed = 0) over 文件全文，与宿主
 *   `tests/host/ravenfs_readback_verify.cpp` 对读回全文算的值同算法同口径，可直接
 *   比对（M1：宿主按串口给出的 name 读回，逐字节一致）。两种形态一致：文本是
 *   渲染输出现算，二进制是「88B 头 ‖ payload」两段累加。
 *
 * hash 为什么必须流式：整份内容在内存里没有连续副本（88B 头在栈上、payload 是
 *   ring_log 的 2MiB 缓冲、文本由渲染器分块吐出）；init 堆只有 2MiB 且 draft §5.4
 *   禁止整文件入内存，所以用 rfs::xxh64_state 流式 update —— 与 rfs::xxh64_seed0
 *   逐位等价（宿主 tests/host/xxh64_stream_test.cpp 对拍），不是另起一套哈希。
 *
 * 回读缓冲为什么是静态 64KiB：init 栈已被多处 4KiB 级缓冲依赖，不再往上叠
 *   64KiB；BSS 里的 64KiB 校验 scratch 单线程独享（本世界无并发），不占堆、不占栈。
 *
 * M1 口径：返回 0 =「日志已成为卷上某个 init_log_<salt><ext> 的持久内容，并且刚被
 *   本函数全量读回比对通过」。失败一律负值，绝不谎报（W3–W6 的 sink 返回 -1 正是
 *   这个纪律）。内核侧 AP/sched iret 帧竞态（Docs/Debug/BUG_ap_bringup_iret_race.md）
 *   与本层无关：验收按「多轮取 KSHELL 且校验通过」的口径，见 Docs §6 W7 记录。
 *
 * 弱符号：panic.elf / 未来完整写路径的同名强符号可覆盖本实现。
 */
#include "init/util/leave_with_log.h"
#include "init/util/ring_log_text.h"
#include "util/fullmemdump.h"
#include "memory/memory_base.h"
#include "init/trimmed_ravenfs_driver.hpp"
#include "init/ravenfs/rfs_dentry.h"
#include "init/ravenfs/rfs_platform.h"
#include "init/util/boot_salt.h"        // 启动盐（init 冻结，撞名 +1）

#include <ravenfs/rc.hpp>

/* 本世界（init.elf）的环境装配表：定义在 src/init/ravenfs/rfs_platform_init.cpp。 */
namespace rfs {
const rfs_env_t* env();
}

namespace {

/// 落盘头长度：leave_with_log_header 恒 88B（static_assert 在 leave_with_log.h）
constexpr uint64_t sink_header_bytes = 88;

/// 回读分块：64KiB（BSS 常驻，避免在 init 栈上再叠一层大缓冲）
constexpr uint64_t verify_chunk_bytes = 64 * 1024;
uint8_t g_verify_buf[verify_chunk_bytes];

/// 名字上限："init_log_" + 20 Base32 + ".txt" = 33B（+1 结尾）；
/// ≤ 40B 内联名上限。撞名重试时盐只 +1，长度不变。
constexpr uint32_t log_name_chars  = 33;
constexpr uint32_t log_name_max    = log_name_chars + 1;
constexpr uint32_t log_name_attempts = 8;   ///< 冲突重试上限（见文件头）

/// 日志目录（卷内一级子目录；不存在时 sink 会自己 mkdir，失败则退回卷根）
constexpr const char log_dir[] = "/sparrowOS_logs";

/// 完整路径缓冲："/sparrowOS_logs/" (16) + 29 + NUL → 64 足够
constexpr uint32_t log_path_max = 64;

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

/// 日志名 = init_log_<salt><ext>；salt 是 20 字符 Base32（启动盐 + attempt）。
/// ext 恒 4 字符（".txt" / ".log" / ".bin"）—— 名字总长 ≤ 33B，落在
/// ≤40B 内联名上限内，不触发名字数据面。
void make_log_name(const char* salt_text, const char ext[5], char out[log_name_max])
{
    static const char prefix[] = "init_log_";
    uint32_t n = 0;
    while (prefix[n] != '\0') { out[n] = prefix[n]; ++n; }
    for (uint32_t i = 0; salt_text[i] != '\0' && n + 1 < log_name_max; ++i)
        out[n++] = salt_text[i];
    for (uint32_t i = 0; i < 4 && n + 1 < log_name_max; ++i)
        out[n++] = ext[i];
    out[n] = '\0';
}

/// 完整路径 = <dir> + "/" + init_log_<salt><ext>；dir 为空串 = 卷根
void make_log_path(const char* dir, const char* salt_text, const char ext[5],
                   char out[log_path_max])
{
    char name[log_name_max];
    make_log_name(salt_text, ext, name);

    uint32_t n = 0;
    if (dir != nullptr) {
        while (dir[n] != '\0' && n + 1 < log_path_max) { out[n] = dir[n]; ++n; }
        if (n != 0) out[n++] = '/';
    }
    for (uint32_t i = 0; name[i] != '\0' && n + 1 < log_path_max; ++i) out[n++] = name[i];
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
int verify_readback(ravenfs_entity_t& fs, const char* path,
                    const uint8_t hdr_bytes[sink_header_bytes],
                    const void* payload, uint64_t payload_bytes)
{
    const uint64_t total = sink_header_bytes + payload_bytes;

    living_file_t r = fs.open(path);
    if (!r.valid()) {
        rfs::platform_log("ravenfs sink: verify open(%s) failed err=%d", path, r.err);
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

/**
 * 文本落盘的写入端：渲染器每凑满一段就 pwrite 到文件尾，同时把同一段喂给
 * 流式 XXH64 —— 因此成功行里的 hash 就是「盘上文本全文」的 hash。
 */
struct text_writer {
    ravenfs_entity_t* fs;
    living_file_t     f;
    uint64_t          off;   ///< 已写字节数（= 下一个写入偏移）
    int               rc;    ///< 非 0 = 写失败，渲染器据此中止
    rfs::xxh64_state  hs;
};

int text_emit(void* ctx, const char* p, uint64_t n)
{
    text_writer* w = static_cast<text_writer*>(ctx);
    if (w->rc != 0) return -1;

    const int64_t got = w->fs->pwrite(w->f, p, n, w->off);
    if (got != (int64_t)n) {
        rfs::platform_log("ravenfs sink: text write 失败 off=%lu got=%ld want=%lu",
                          (unsigned long)w->off, (long)got, (unsigned long)n);
        w->rc = -RC_ERR_IO;
        return -1;
    }
    rfs::xxh64_update(&w->hs, p, n);
    w->off += n;
    return 0;
}

/**
 * 文本回读校验端：按 64KiB 块 pread，然后**重新跑同一段渲染代码**，逐字节
 * 比对。比「比对内存里的文本副本」更强：渲染不确定（比如读到了被改写的环）
 * 也会被抓出来；而且不用为整份文本留一块内存。
 */
struct text_verifier {
    ravenfs_entity_t* fs;
    living_file_t     f;
    uint64_t          total;      ///< 期望文件大小
    uint64_t          pos;        ///< 已比对的偏移
    uint64_t          chunk_base; ///< g_verify_buf 覆盖的起始偏移
    uint64_t          chunk_len;
    int               rc;
};

int verify_emit(void* ctx, const char* p, uint64_t n)
{
    text_verifier* v = static_cast<text_verifier*>(ctx);
    uint64_t i = 0;
    while (i < n) {
        if (v->pos < v->chunk_base || v->pos >= v->chunk_base + v->chunk_len) {
            v->chunk_base = v->pos;
            uint64_t want = v->total - v->chunk_base;
            if (want > verify_chunk_bytes) want = verify_chunk_bytes;
            if (want == 0) {
                rfs::platform_log("ravenfs sink: verify 越界（重放比文件长）off=%lu",
                                  (unsigned long)v->pos);
                v->rc = -RC_ERR_STATE;
                return -1;
            }
            const int64_t got = v->fs->pread(v->f, g_verify_buf, want, v->chunk_base);
            if (got != (int64_t)want) {
                rfs::platform_log("ravenfs sink: verify short read off=%lu got=%ld want=%lu",
                                  (unsigned long)v->chunk_base, (long)got,
                                  (unsigned long)want);
                v->rc = (got < 0) ? (int)got : -RC_ERR_IO;
                return -1;
            }
            v->chunk_len = want;
        }

        const uint64_t in_chunk = v->pos - v->chunk_base;
        uint64_t take = n - i;
        const uint64_t avail = v->chunk_len - in_chunk;
        if (take > avail) take = avail;

        if (!block_matches(g_verify_buf + in_chunk,
                           reinterpret_cast<const uint8_t*>(p) + i, take, v->pos)) {
            v->rc = -RC_ERR_STATE;
            return -1;
        }
        v->pos += take;
        i += take;
    }
    return 0;
}

/**
 * 文本落盘的回读校验：重新 open（从盘读 inode）→ 核 size → 用同一段渲染
 * 重放并对读回字节逐字节比对 → 重放必须刚好停在 total（不能多也不能少）。
 */
int verify_text(ravenfs_entity_t& fs, const char* path,
                const leave_with_log_header* hdr, const void* ring,
                uint64_t ring_bytes, uint64_t total)
{
    living_file_t r = fs.open(path);
    if (!r.valid()) {
        rfs::platform_log("ravenfs sink: verify open(%s) failed err=%d", path, r.err);
        return (r.err < 0) ? r.err : -RC_ERR_STATE;
    }

    int rc = 0;
    const int64_t fsize = fs.lseek(r, 0, ravenfs_entity_t::seek_end);
    if (fsize != (int64_t)total) {
        rfs::platform_log("ravenfs sink: verify size=%ld want=%lu",
                          (long)fsize, (unsigned long)total);
        rc = -RC_ERR_STATE;
    }

    if (rc == 0) {
        text_verifier v{&fs, r, total, 0, 0, 0, 0};
        ringtext::stats st2{};
        const int rr = ringtext::render(hdr, ring, ring_bytes, verify_emit, &v, &st2);
        if (rr != 0 || v.rc != 0) {
            rc = (v.rc != 0) ? v.rc : -RC_ERR_STATE;
        } else if (v.pos != total) {
            rfs::platform_log("ravenfs sink: verify 重放长度=%lu 与文件 %lu 不符",
                              (unsigned long)v.pos, (unsigned long)total);
            rc = -RC_ERR_STATE;
        }
    }

    const int crc = fs.close(r);   /* 纯读句柄：close 写回的 inode 未被改动 */
    if (rc == 0 && crc != 0) {
        rfs::platform_log("ravenfs sink: verify close failed rc=%d", crc);
        rc = (crc < 0) ? crc : -RC_ERR_IO;
    }
    return rc;
}

/**
 * ② 选名字（盐化）+ 打开/创建 + truncate(0)。
 *
 * 撞上旧日志（size > 0）就换 attempt 重算名字；size == 0（新建或空文件）⇒ 采用。
 * 8 次仍冲突返回 -RC_ERR_EXIST：绝不覆盖旧日志、绝不谎报成功。
 * 成功后 `out` 是已打开、已清空的句柄，调用方负责 close。
 *
 * @param dir 目标目录前缀（"" = 卷根；"/sparrowOS_logs" = 子目录）
 * @param ext 4 字符扩展名（".txt" / ".log" / ".bin"），决定落盘形态
 * @param path 输出：真正传给文件系统的完整路径（dir + "/" + name）
 *
 * 名字（盐）与路径分开维护：冲突重试只改名字，目录前缀不动；日志里打完整
 * 路径，回读校验也用完整路径重新 open。
 */
int open_soaked(ravenfs_entity_t& fs, const leave_with_log_header* hdr,
                uint64_t payload_bytes, const char* dir, const char ext[5],
                char path[log_path_max], living_file_t& out)
{
    bool adopted = false;
    const boot_salt_t* bs = boot_salt_current();
    const bool have_boot_salt = boot_salt_is_usable(bs);
    for (uint32_t attempt = 0; attempt < log_name_attempts; ++attempt) {
        char salt_text[BOOT_SALT_TEXT_CAP];
        if (have_boot_salt) {
            boot_salt_b32_plus(bs->text, attempt, salt_text);   /* 撞名 +1 */
        } else {
            /* 兜底（未 publish / 老 init）：旧 xxh64 over ring 统计，转 hex */
            u64_hex16(sink_salt(hdr, payload_bytes, attempt), salt_text);
            salt_text[16] = '\0';
        }
        make_log_path(dir, salt_text, ext, path);

        out = fs.open(path);
        if (!out.valid()) {
            rfs::platform_log("ravenfs sink: open(%s) 失败 err=%d", path, out.err);
            return (out.err < 0) ? out.err : -RC_ERR_STATE;
        }

        const int64_t size = fs.lseek(out, 0, ravenfs_entity_t::seek_end);
        if (size < 0) {
            rfs::platform_log("ravenfs sink: lseek(%s) 失败 rc=%ld", path, (long)size);
            (void)fs.close(out);
            return (int)size;
        }
        if (size == 0) {
            adopted = true;
            break;
        }

        /* 撞上历史日志：关掉句柄（纯读，不改盘），换 attempt 重算名字 */
        const int crc = fs.close(out);
        if (crc != 0) {
            rfs::platform_log("ravenfs sink: close(%s) 失败 rc=%d", path, crc);
            return (crc < 0) ? crc : -RC_ERR_IO;
        }
        rfs::platform_log("ravenfs sink: 名字冲突 path=%s size=%ld（第 %u/%u 次重试）",
                          path, (long)size, attempt + 1, log_name_attempts);
    }
    if (!adopted) {
        rfs::platform_log("ravenfs sink: %u 次仍撞上旧日志，放弃（不覆盖旧日志）",
                          log_name_attempts);
        return -RC_ERR_EXIST;
    }

    /* ③ 清空残留（新建 = size 0，等价 no-op；落在空文件上也是 no-op） */
    const int rc = fs.truncate(out, 0);
    if (rc != 0) {
        rfs::platform_log("ravenfs sink: truncate(0) 失败 path=%s rc=%d", path, rc);
        (void)fs.close(out);
        return (rc < 0) ? rc : -RC_ERR_STATE;
    }
    return 0;
}

} // namespace

/**
 * sink 收尾守卫：把 FS 专用堆的物理页还给 page_allocator_v2。
 *
 * 必须是 RAII：本函数有十余条早退路径（挂载失败 / open 失败 / 写失败 /
 * 校验失败），逐条手写 teardown 必漏。声明顺序保证 `ravenfs_entity_t fs`
 * 先析构（还清堆内分配），本守卫后跑（返还页）——顺序反了就是把活页交给
 * page_allocator，见 rfs_platform.h 的 fs_heap_teardown 契约。
 */
namespace {
struct fs_heap_release_guard {
    ~fs_heap_release_guard() { rfs::fs_heap_teardown(); }
};
} // namespace

extern "C" __attribute__((weak))
int init_leave_with_log_sink(const leave_with_log_header* hdr,
                             const void* payload,
                             uint64_t payload_bytes,
                             const char* target_uuid,
                             blk::device* target)
{
    const fs_heap_release_guard heap_guard{};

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

    /* ── 落盘口径 = 环的有效前缀（见文件头「为什么只写有效前缀」）──
     * mileage 是累计里程：min(mileage, buffSize) 之后从未被写过。未回绕时
     * 有效历史就是 payload 的前 mileage 字节，回绕后整块有效。 */
    uint64_t payload_out = payload_bytes;
    if (hdr != nullptr && hdr->mileage < payload_out) {
        payload_out = hdr->mileage;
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

    /* 头里的长度字段必须描述**盘上真实内容**：payload_bytes 是「本次落盘
     * 的环字节数」，与 buff_size（环的几何真值）从此语义分开。截断只发生在
     * hdr 路径（未知里程时不敢猜，保持全量写入）。 */
    if (payload_out != payload_bytes) {
        leave_with_log_header patched;
        __builtin_memcpy(&patched, hdr_bytes, sizeof(patched));
        patched.payload_bytes = payload_out;
        patched.total_bytes   = sink_header_bytes + payload_out;
        __builtin_memcpy(hdr_bytes, &patched, sizeof(patched));
    }

    /* ① 挂载 */
    int eres = RC_ERR_STATE;
    ravenfs_entity_t fs(target, &eres, rfs::env());
    if (eres != RC_OK) {
        if (eres == 0) eres = RC_ERR_STATE;   /* 防御：失败绝不翻译成 0 */
        rfs::platform_log("ravenfs sink: 挂载失败 res=%d（uuid=%s）", eres,
                          (target_uuid != nullptr) ? target_uuid : "");
        return -eres;
    }

    /* ② 先走一遍链定形态：能渲染成文本就落 .log，否则退回 .bin（不丢证据）。
     *    形态必须在 open 之前定 —— 卷上不覆盖旧日志、也不留半成品空文件。 */
    ringtext::stats st{};
    bool as_text = (hdr != nullptr) && (payload != nullptr) &&
                   (ringtext::scan(hdr, payload, payload_bytes, &st) == 0) &&
                   (st.decoded != 0);
    if (!as_text) {
        rfs::platform_log("ravenfs sink: 环不可渲染成文本（decoded=%lu），"
                          "退回二进制落盘", (unsigned long)st.decoded);
    }

    char path[log_path_max];
    living_file_t f{};

    /* 目标目录：卷内 sparrowOS_logs/。缺了就建（换盘 / 重新 mkfs 后都没有）；
     * 建不出来就退回卷根 —— 日志比目录整洁重要，绝不因为目录问题丢掉日志。 */
    const char* dir = log_dir;
    {
        const int drc = fs.mkdir(log_dir);
        if (drc != 0) {
            rfs::platform_log("ravenfs sink: mkdir(%s) 失败 rc=%d，退回卷根",
                              log_dir, drc);
            dir = "";
        }
    }

    int rc = open_soaked(fs, hdr, payload_bytes, dir, as_text ? ".log" : ".bin",
                         path, f);
    if (rc != 0 && dir[0] != '\0') {
        /* 子目录里落不下去（例如该目录带名字数据面，trimmed 读不了长名）→
         * 退回卷根再试一次：宁可落错位置，也不要这一次启动没有日志。 */
        rfs::platform_log("ravenfs sink: 在 %s 下落盘失败 rc=%d，退回卷根", log_dir, rc);
        dir = "";
        rc = open_soaked(fs, hdr, payload_bytes, dir, as_text ? ".log" : ".bin",
                         path, f);
    }
    if (rc != 0) return rc;

    /* ④ 落盘：文本形态走渲染器（4KiB 缓冲流式 pwrite）；二进制形态写
     *    88B 头 + payload 有效前缀。两种形态都在写的同时算 XXH64。 */
    uint64_t written = 0;
    rfs::xxh64_state hs;
    rfs::xxh64_reset(&hs);

    if (as_text) {
        text_writer w{&fs, f, 0, 0, 0};
        w.hs = hs;
        if (ringtext::render(hdr, payload, payload_bytes, text_emit, &w, &st) != 0 ||
            w.rc != 0) {
            rfs::platform_log("ravenfs sink: 文本渲染/写入失败 off=%lu rc=%d",
                              (unsigned long)w.off, w.rc);
            (void)fs.close(f);
            return -RC_ERR_IO;
        }
        written = w.off;
        hs = w.hs;
    } else {
        const int64_t w1 = fs.pwrite(f, hdr_bytes, sink_header_bytes, 0);
        int64_t w2 = 0;
        if (w1 == (int64_t)sink_header_bytes && payload_out != 0)
            w2 = fs.pwrite(f, payload, payload_out, sink_header_bytes);

        if (w1 != (int64_t)sink_header_bytes || w2 != (int64_t)payload_out) {
            rfs::platform_log("ravenfs sink: write 失败 w1=%ld w2=%ld payload=%lu",
                              (long)w1, (long)w2, (unsigned long)payload_out);
            (void)fs.close(f);
            return -RC_ERR_IO;
        }
        rfs::xxh64_update(&hs, hdr_bytes, sink_header_bytes);
        if (payload_out != 0) rfs::xxh64_update(&hs, payload, payload_out);
        written = sink_header_bytes + payload_out;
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

    /* ⑥ 全量回读校验（失败由校验路径打印具体偏移/原因）：
     *    文本 → 用同一段渲染代码重放，逐字节比对（等于同时验证渲染确定性）；
     *    二进制 → 按 88B 头 ‖ payload 前缀逐字节比对。 */
    rc = as_text ? verify_text(fs, path, hdr, payload, payload_bytes, written)
                 : verify_readback(fs, path, hdr_bytes, payload, payload_out);
    if (rc != 0) return (rc < 0) ? rc : -RC_ERR_STATE;

    /* ⑦ 成功行（hash 是文件全文的 XXH64，seed=0） */
    const uint64_t digest = rfs::xxh64_digest(&hs);

    rfs::platform_log("ravenfs sink: log persisted path=%s size=%lu xxh64=%016lx",
                      path, (unsigned long)written, (unsigned long)digest);
    return 0;
}
