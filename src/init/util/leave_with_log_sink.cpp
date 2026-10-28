/**
 * leave_with_log_sink.cpp — init_leave_with_log_sink 的正式实现（W7 / M1）
 *
 * 唯一正式路径（W1–W6 的分段探针是开发脚手架，已从生产路径移除；完整演进
 * 历史在 git log 里，不进生产代码）：
 *
 *   ① ravenfs_entity_t 挂载（SB 三连验 → 几何 → 位图自检 → inode 数据面 →
 *      root inode）；失败打印并返回 -res；
 *   ② open("/init.log")（不存在则由 dentry 层创建 REGULAR）；失败返回 -err；
 *   ③ truncate(file, 0) —— 丢弃上一次运行残留（形态回落到 inline）；
 *   ④ pwrite 88B 头 → pwrite 全部 payload（inline → direct，卷碎片化时数据面
 *      自行走 extent；这一步不感知形态）；
 *   ⑤ close（inode 唯一提交点）→ sync（位图 → fr → SB → flush）；
 *   ⑥ **全量回读校验**：重新 open 读 inode，按 64KiB 分块 pread，对「88B 头 ‖
 *      payload」逐字节比对；任何一处不一致都打印
 *      `ravenfs sink: verify mismatch at off=<字节偏移>` 并返回负值。
 *   ⑦ 校验通过后才打印固定格式行并返回 0：
 *      `ravenfs sink: log persisted size=<88+payload_bytes> xxh64=<16位hex>`
 *
 * hash 定义：XXH64(seed = 0) over 文件全文（88B 头在前、payload 紧随），与宿主
 *   `src/tests/ravenfs_readback_verify.cpp` 对读回全文算的值同算法同口径，可直接
 *   比对（M1：宿主读回逐字节一致）。
 *
 * hash 为什么必须流式：88B 头在栈上、payload 是 ring_log 的 2MiB 缓冲，两者内存
 *   不连续；init 堆只有 2MiB 且 draft §5.4 禁止整文件入内存，所以用
 *   rfs::xxh64_state 两段 update —— 与 rfs::xxh64_seed0 逐位等价（宿主
 *   src/tests/xxh64_stream_test.cpp 对拍），不是另起一套哈希。
 *
 * 回读缓冲为什么是静态 64KiB：init 栈已被多处 4KiB 级缓冲依赖，不再往上叠
 *   64KiB；BSS 里的 64KiB 校验 scratch 单线程独享（本世界无并发），不占堆、不占栈。
 *
 * M1 口径：返回 0 =「日志已成为卷上 /init.log 的持久内容，并且刚被本函数全量
 *   读回比对通过」。失败一律负值，绝不谎报（W3–W6 的 sink 返回 -1 正是这个纪律）。
 *   内核侧 AP/sched iret 帧竞态（Docs/Debug/BUG_ap_bringup_iret_race.md）与本层
 *   无关：验收按「多轮取 KSHELL 且校验通过」的口径，见 Docs §6 W7 记录。
 *
 * 弱符号：panic.elf / 未来完整写路径的同名强符号可覆盖本实现。
 */
#include "init/util/leave_with_log.h"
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
 * 重挂载读回路径：重新 open（从盘上读 inode）→ 分块 pread → 逐字节比对。
 *
 * 为什么要重新 open 而不是复用写句柄：close 已把 inode 提交，重新 open 走的
 * dentry_lookup + inode_read 才是「盘上真的能读回这个文件」的证据。
 *
 * @return 0 = 全文一致；负数 = -RC_ERR_*
 */
int verify_readback(ravenfs_entity_t& fs, const uint8_t hdr_bytes[sink_header_bytes],
                    const void* payload, uint64_t payload_bytes)
{
    const uint64_t total = sink_header_bytes + payload_bytes;

    living_file_t r = fs.open("/init.log");
    if (!r.valid()) {
        rfs::platform_log("ravenfs sink: verify open failed err=%d", r.err);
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

    /* ② 打开或创建 */
    living_file_t f = fs.open("/init.log");
    if (!f.valid()) {
        rfs::platform_log("ravenfs sink: open(/init.log) 失败 err=%d", f.err);
        return (f.err < 0) ? f.err : -RC_ERR_STATE;
    }

    /* ③ 清空上次残留（不存在 = size 0，等价 no-op） */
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
    rc = verify_readback(fs, hdr_bytes, payload, payload_bytes);
    if (rc != 0) return (rc < 0) ? rc : -RC_ERR_STATE;

    /* ⑦ hash（与 xxh64_seed0 等价的两段流式累加）+ 固定成功行 */
    rfs::xxh64_state hs;
    rfs::xxh64_reset(&hs);
    rfs::xxh64_update(&hs, hdr_bytes, sink_header_bytes);
    if (payload_bytes != 0) rfs::xxh64_update(&hs, payload, payload_bytes);
    const uint64_t digest = rfs::xxh64_digest(&hs);

    rfs::platform_log("ravenfs sink: log persisted size=%lu xxh64=%016lx",
                      (unsigned long)(sink_header_bytes + payload_bytes),
                      (unsigned long)digest);
    return 0;
}
