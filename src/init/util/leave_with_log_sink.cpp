/**
 * leave_with_log_sink.cpp — init_leave_with_log_sink 的 W4 实现（挂载 + dentry 探针
 *                            + entity 生命周期探针）
 *
 * W1 起这里就是「探针」：把目标卷真的挂一遍，验证 SB/几何/位图/root inode
 * 全链路在真机上站得住。W3 追加一步**只读**探针：在 fresh 卷上查根目录
 * `/init.log`，期望 RC_ERR_NOT_FOUND——证明 XXH64 路由 + 根叶解析 + 名字比较
 * 在真机盘面上走得通。
 *
 * W4 追加**实体生命周期**探针（业务舞台）：用 ravenfs_entity_t 在同一个卷上
 * open("/init.log")（不存在则创建）→ close（inode 提交点）→ sync（位图→fr→SB→
 * flush），再构造**另一个 entity**（= 重挂载）open 同一路径，必须命中。命中即
 * 证明 entity 的 open/close/sync 不是内存里自说自话，dentry + inode 真的落了盘。
 *
 * W5 追加**文件数据面**探针：truncate(0) → pwrite 88B 头（inline）→ pwrite 全部
 * payload（触发 inline→direct 迁出 + 大块 direct 写）→ close + sync →
 * **重挂载新 entity** 后抽样 pread（头 88B / 首 4K / 末 4K / 中间 4K）逐字节比对。
 * 这证明 W5 的数据块、data_root、size 真的落盘且读回一致。
 *
 * 仍**故意返回 -1**：W5/W6 数据面已接线，但 M1 的最终验收（rc=0 + 宿主全量读回
 * 比对）在 W7；此刻返回 0 会被上层当成“日志已完整持久化”，按纪律不谎报。
 *
 * 挂载生命周期纪律：W3 的 rfs::mount 先 shutdown，W4 再用 entity 的全新挂载
 * 生命周期；两者不并存（同一卷不允许两个写者，位图窗口 / fr 内存态会互相打脸）。
 *
 * 弱符号：将来 panic.elf / 完整写路径的同名强符号可覆盖本实现。
 */
#include "init/util/leave_with_log.h"
#include "init/trimmed_ravenfs_driver.hpp"
#include "init/ravenfs/rfs_internal.h"
#include "init/ravenfs/rfs_dentry.h"
#include "init/ravenfs/rfs_file.h"
#include "init/ravenfs/rfs_platform.h"
#include "init/util/printk.h"

namespace {

bool bytes_equal(const void* a, const void* b, uint64_t n)
{
    const uint8_t* x = static_cast<const uint8_t*>(a);
    const uint8_t* y = static_cast<const uint8_t*>(b);
    for (uint64_t i = 0; i < n; ++i)
        if (x[i] != y[i]) return false;
    return true;
}

} // namespace

extern "C" __attribute__((weak))
int init_leave_with_log_sink(const leave_with_log_header* hdr,
                             const void* payload,
                             uint64_t payload_bytes,
                             const char* target_uuid,
                             blk::device* target)
{
    (void)hdr;
    (void)payload;

    if (target == nullptr) {
        rfs::platform_log("ravenfs sink: 目标设备为空，无法挂载（uuid=%s）",
                          (target_uuid != nullptr) ? target_uuid : "");
        return -RC_ERR_STATE;
    }

    rfs::mount mnt;
    int res = RC_ERR_STATE;
    if (!mnt.boot(target, &res)) {
        rfs::platform_log("ravenfs sink: 挂载失败 res=%d（uuid=%s）", res,
                          (target_uuid != nullptr) ? target_uuid : "");
        return -res;
    }

    rfs::platform_log("ravenfs: mounted, payload=%lu bytes", (unsigned long)payload_bytes);

    /* ── W3 系统测试探针：fresh 卷上根目录不应有 /init.log ──
     * 固定标记行供串口断言；只读，不改盘。 */
    uint64_t ino = 0;
    const int lookup_rc = rfs::dentry_lookup(mnt, "/init.log", &ino);
    if (lookup_rc == RC_ERR_NOT_FOUND) {
        rfs::platform_log("ravenfs sink: W3 dentry probe ok (lookup NOT_FOUND)");
    } else if (lookup_rc == RC_OK) {
        /* W4 起本 sink 会真的创建 /init.log 并落盘；同一测试卷重复跑时这里必然
         * 命中。W3 的“NOT_FOUND”断言只在 fresh 卷上成立——命中不是失败。 */
        rfs::platform_log("ravenfs sink: W3 dentry probe: /init.log 已存在"
                          "（前次 W4 运行残留，属预期）");
    } else {
        rfs::platform_log("ravenfs sink: W3 dentry probe FAILED rc=%d", lookup_rc);
    }

    mnt.shutdown();

    /* ══ W4 系统测试探针：entity 生命周期 ══
     * ① entity#1：open(create) → close → sync       （inode / fr / 位图落盘）
     * ② entity#2：重挂载 → open 命中 → close          （盘面状态真持久）
     * 两个 entity 顺序构造，挂载期不重叠。 */
    bool w4_ok = true;
    uint64_t w4_ino = living_file_t::invalid_ino;

    {
        int eres = RC_ERR_STATE;
        ravenfs_entity_t fs(target, &eres);
        if (eres != RC_OK) {
            rfs::platform_log("ravenfs sink: W4 entity mount#1 failed res=%d", eres);
            w4_ok = false;
        } else {
            living_file_t f = fs.open("/init.log");
            if (!f.valid()) {
                rfs::platform_log("ravenfs sink: W4 open(create) failed err=%d", f.err);
                w4_ok = false;
            } else {
                w4_ino = f.d_ino;
                /* close = 正常路径下 inode 的唯一提交点 */
                const int crc = fs.close(f);
                if (crc != 0) {
                    rfs::platform_log("ravenfs sink: W4 close failed rc=%d", crc);
                    w4_ok = false;
                }
            }
            const int src = fs.sync();
            if (src != 0) {
                rfs::platform_log("ravenfs sink: W4 sync failed rc=%d", src);
                w4_ok = false;
            }
        }
    }   /* ~ravenfs_entity_t：兜底提交（此时表已空）+ sync + 拆 mount */

    /* ② 重挂载（新 entity）：dentry 与 inode 必须已在盘上，且是同一个 inode */
    if (w4_ok) {
        int eres = RC_ERR_STATE;
        ravenfs_entity_t fs(target, &eres);
        if (eres != RC_OK) {
            rfs::platform_log("ravenfs sink: W4 entity mount#2 failed res=%d", eres);
            w4_ok = false;
        } else {
            living_file_t f = fs.open("/init.log");
            if (!f.valid() || f.d_ino != w4_ino) {
                rfs::platform_log("ravenfs sink: W4 remount open failed err=%d ino=%lu",
                                  f.err, (unsigned long)f.d_ino);
                w4_ok = false;
            } else if (fs.close(f) != 0) {
                rfs::platform_log("ravenfs sink: W4 remount close failed");
                w4_ok = false;
            }
        }
    }

    if (w4_ok) {
        rfs::platform_log("ravenfs sink: W4 entity probe ok (create+close+remount hit)");
    }

    /* ══ W5 系统测试探针：inline + direct 文件数据面 ══
     * ① entity#1：truncate(0) → pwrite 88B 头（inline 态）→ pwrite 全部 payload
     *    （inline→direct 迁出 + direct 大块写）→ close（inode 提交）→ sync；
     * ② entity#2：重挂载 → open → 抽样 pread（头/首 4K/末 4K/中间 4K）逐字节比对。 */
    bool w5_ok = true;
    uint8_t hdr_bytes[88];
    /* 头取法：优先 hdr 结构体前 88B（sizeof(leave_with_log_header)==88）；
     * hdr 为空时退化为 payload 前 88B（任务允许两种取法，探针只需稳定参照）。 */
    if (hdr != nullptr) {
        __builtin_memcpy(hdr_bytes, hdr, 88);
    } else if (payload != nullptr && payload_bytes >= 88) {
        __builtin_memcpy(hdr_bytes, payload, 88);
    } else {
        rfs::platform_log("ravenfs sink: W5 header source unavailable");
        w5_ok = false;
    }

    if (w5_ok) {
        int eres = RC_ERR_STATE;
        ravenfs_entity_t fs(target, &eres);
        if (eres != RC_OK) {
            rfs::platform_log("ravenfs sink: W5 entity mount#1 failed res=%d", eres);
            w5_ok = false;
        } else {
            living_file_t f = fs.open("/init.log");
            if (!f.valid()) {
                rfs::platform_log("ravenfs sink: W5 open failed err=%d", f.err);
                w5_ok = false;
            } else {
                const int trc = fs.truncate(f, 0);       /* 前次运行残留 → 空文件 */
                const int64_t w1 = (trc == 0) ? fs.pwrite(f, hdr_bytes, 88, 0) : -1;
                const int64_t w2 =
                    (w1 == 88 && payload_bytes > 0 && payload != nullptr)
                        ? fs.pwrite(f, payload, payload_bytes, 88)
                        : 0;
                const int crc = fs.close(f);             /* inode 提交点 */
                const int src = fs.sync();               /* 位图 → fr → SB → flush */
                bool hw = (trc == 0) && (w1 == 88) && (crc == 0) && (src == 0);
                if (payload_bytes > 0)
                    hw = hw && (payload != nullptr) &&
                         (w2 == (int64_t)payload_bytes);
                if (!hw) {
                    rfs::platform_log("ravenfs sink: W5 write failed trc=%d w1=%ld w2=%ld "
                                      "close=%d sync=%d",
                                      trc, (long)w1, (long)w2, crc, src);
                    w5_ok = false;
                }
            }
        }
    }

    if (w5_ok) {
        int eres = RC_ERR_STATE;
        ravenfs_entity_t fs(target, &eres);
        if (eres != RC_OK) {
            rfs::platform_log("ravenfs sink: W5 entity mount#2 failed res=%d", eres);
            w5_ok = false;
        } else {
            living_file_t f = fs.open("/init.log");
            if (!f.valid()) {
                rfs::platform_log("ravenfs sink: W5 remount open failed err=%d", f.err);
                w5_ok = false;
            } else {
                uint8_t sample[4096];
                bool hw = true;
                const int64_t fsize = fs.lseek(f, 0, ravenfs_entity_t::seek_end);
                if (fsize != (int64_t)(88 + payload_bytes)) {
                    rfs::platform_log("ravenfs sink: W5 size mismatch got=%ld want=%lu",
                                      (long)fsize, (unsigned long)(88 + payload_bytes));
                    hw = false;
                }
                /* 头 88B */
                if (hw) {
                    if (fs.pread(f, sample, 88, 0) != 88 ||
                        !bytes_equal(sample, hdr_bytes, 88))
                        hw = false;
                }
                /* 首 4K（payload 起点 = 文件偏移 88） */
                uint64_t n1 = (payload_bytes < 4096) ? payload_bytes : 4096;
                if (hw && n1 > 0) {
                    if (fs.pread(f, sample, n1, 88) != (int64_t)n1 ||
                        !bytes_equal(sample, payload, n1))
                        hw = false;
                }
                /* 末 4K */
                if (hw && payload_bytes > 0) {
                    const uint64_t st = (payload_bytes > 4096) ? payload_bytes - 4096 : 0;
                    const uint64_t n2 = payload_bytes - st;
                    if (fs.pread(f, sample, n2, 88 + st) != (int64_t)n2 ||
                        !bytes_equal(sample,
                                     static_cast<const uint8_t*>(payload) + st, n2))
                        hw = false;
                }
                /* 中间 4K（对齐采样） */
                if (hw && payload_bytes > 8192) {
                    uint64_t mid = (payload_bytes / 2) & ~(uint64_t)4095;
                    if (mid + 4096 > payload_bytes) mid -= 4096;
                    if (fs.pread(f, sample, 4096, 88 + mid) != 4096 ||
                        !bytes_equal(sample,
                                     static_cast<const uint8_t*>(payload) + mid, 4096))
                        hw = false;
                }
                const int crc = fs.close(f);
                if (crc != 0) hw = false;
                if (!hw) {
                    rfs::platform_log("ravenfs sink: W5 readback mismatch");
                    w5_ok = false;
                }
            }
        }
    }

    if (w5_ok) {
        rfs::platform_log("ravenfs sink: W5 file probe ok (inline+direct, readback match)");
    }

    /* ══ W6 系统测试探针：碎片化卷 → extent 回退 → 重挂载回读 / punch / truncate ══
     * ① 先把数据区打碎：每 512 块占 1 块（2MiB = 512 块，全卷再无 512 块连续段）；
     * ② entity 写 88B 头 + 全部 payload（2MiB）→ direct 分配必失败 → extent 回退；
     * ③ 原始挂载读 inode：direct 位必须为 0、data_root 必须有效（真的是树）；
     * ④ 重挂载 entity：抽样回读 → punch 中段 4K（读零）→ truncate 缩到 1MiB 再读；
     * ⑤ 固定标记行；仍返回 -1（W7 才 rc=0，此时日志尚未被 W7 全量读回校验）。 */
    bool w6_ok = true;
    if (!w5_ok) {
        w6_ok = false;
    } else {
        /* ① 碎片化 */
        {
            rfs::mount fm;
            int fres = RC_ERR_STATE;
            if (!fm.boot(target, &fres)) {
                rfs::platform_log("ravenfs sink: W6 fragment mount failed res=%d", fres);
                w6_ok = false;
            } else {
                const uint64_t ds = fm.blk_alloc_.data_start();
                const uint64_t de = fm.blk_alloc_.data_end();
                unsigned marked = 0;
                for (uint64_t b = ds + 511; b < de; b += 512) {
                    uint64_t got = 0;
                    const int rc = fm.blk_alloc_.occupy_tail(b - 1, 1, &got);
                    if (rc == RC_OK && got == 1) ++marked;
                    else if (rc == RC_ERR_IO || rc == RC_ERR_STATE) { w6_ok = false; break; }
                }
                if (fm.blk_alloc_.sync() != RC_OK) w6_ok = false;
                fm.shutdown();
                rfs::platform_log("ravenfs sink: W6 fragmented volume (marked=%u blocks)",
                                  marked);
            }
        }

        /* ② entity 写（碎片卷 → extent 回退） */
        uint64_t w6_ino = living_file_t::invalid_ino;
        if (w6_ok && payload_bytes > 8192 && payload != nullptr) {
            int eres = RC_ERR_STATE;
            ravenfs_entity_t fs(target, &eres);
            if (eres != RC_OK) {
                rfs::platform_log("ravenfs sink: W6 entity mount#1 failed res=%d", eres);
                w6_ok = false;
            } else {
                living_file_t f = fs.open("/init.log");
                if (!f.valid()) {
                    rfs::platform_log("ravenfs sink: W6 open failed err=%d", f.err);
                    w6_ok = false;
                } else {
                    w6_ino = f.d_ino;
                    const int trc = fs.truncate(f, 0);
                    const int64_t w1 = (trc == 0) ? fs.pwrite(f, hdr_bytes, 88, 0) : -1;
                    const int64_t w2 = (w1 == 88) ? fs.pwrite(f, payload, payload_bytes, 88)
                                                  : -1;
                    const int crc = fs.close(f);
                    const int src = fs.sync();
                    if (!(trc == 0 && w1 == 88 && w2 == (int64_t)payload_bytes &&
                          crc == 0 && src == 0)) {
                        rfs::platform_log("ravenfs sink: W6 write failed trc=%d w1=%ld "
                                          "w2=%ld close=%d sync=%d",
                                          trc, (long)w1, (long)w2, crc, src);
                        w6_ok = false;
                    }
                }
            }
        } else if (w6_ok) {
            rfs::platform_log("ravenfs sink: W6 payload too small (%lu bytes)",
                              (unsigned long)payload_bytes);
            w6_ok = false;
        }

        /* ③ 形态核对：盘上 inode 必须是 extent（direct 位 0 / root 有效） */
        if (w6_ok && w6_ino != living_file_t::invalid_ino) {
            rfs::mount rm;
            int rres = RC_ERR_STATE;
            raven_Inode_t in{};
            if (!rm.boot(target, &rres) || !rfs::inode_read(rm, w6_ino, &in)) {
                rfs::platform_log("ravenfs sink: W6 shape mount failed res=%d", rres);
                w6_ok = false;
            } else if (rfs::file_shape_of(in) != rfs::file_shape::extent ||
                       in.data_root == PTR_INVALID) {
                rfs::platform_log("ravenfs sink: W6 not extent (direct=%u size=%lu)",
                                  (unsigned)RFS_INO1_GET_DIRECT(in.word1),
                                  (unsigned long)in.size);
                w6_ok = false;
            } else {
                rfs::platform_log("ravenfs sink: W6 extent shape ok (size=%lu root=%lu)",
                                  (unsigned long)in.size, (unsigned long)in.data_root);
            }
            rm.shutdown();
        }

        /* ④ 重挂载：抽样回读 → punch 中段 4K → truncate 缩到 1MiB → 再读 */
        if (w6_ok) {
            int eres = RC_ERR_STATE;
            ravenfs_entity_t fs(target, &eres);
            if (eres != RC_OK) {
                rfs::platform_log("ravenfs sink: W6 entity mount#2 failed res=%d", eres);
                w6_ok = false;
            } else {
                living_file_t f = fs.open("/init.log");
                if (!f.valid()) {
                    rfs::platform_log("ravenfs sink: W6 remount open failed err=%d", f.err);
                    w6_ok = false;
                } else {
                    uint8_t sample[4096];
                    /* 头 88B */
                    if (fs.pread(f, sample, 88, 0) != 88 ||
                        !bytes_equal(sample, hdr_bytes, 88))
                        w6_ok = false;
                    /* 中段 4K（payload 中点，按 4K 对齐） */
                    uint64_t mid = (payload_bytes / 2) & ~(uint64_t)4095;
                    if (mid + 4096 > payload_bytes && mid >= 4096) mid -= 4096;
                    if (w6_ok && fs.pread(f, sample, 4096, 88 + mid) != 4096)
                        w6_ok = false;
                    if (w6_ok && !bytes_equal(sample,
                                              static_cast<const uint8_t*>(payload) + mid,
                                              4096))
                        w6_ok = false;
                    /* punch 中段 4K（KEEP_SIZE）→ 读零；size 不变 */
                    const uint64_t hole_off = 88 + mid;
                    const int prc = fs.punch_hole(f, hole_off, 4096);
                    if (prc != 0) {
                        rfs::platform_log("ravenfs sink: W6 punch failed rc=%d", prc);
                        w6_ok = false;
                    } else if (fs.pread(f, sample, 4096, hole_off) != 4096) {
                        w6_ok = false;
                    } else {
                        /* 单缓冲复用：init 栈深度已有多处 4K 依赖，不再叠加 4K */
                        bool all_zero = true;
                        for (uint64_t i = 0; i < 4096; ++i)
                            if (sample[i] != 0) { all_zero = false; break; }
                        if (!all_zero) w6_ok = false;
                    }
                    if (w6_ok &&
                        fs.lseek(f, 0, ravenfs_entity_t::seek_end) !=
                            (int64_t)(88 + payload_bytes))
                        w6_ok = false;

                    /* truncate 缩到 1MiB（payload 不足 2MiB 时取半程）：尾部块归还；
                     * 再读保留段末尾 4K 判据。 */
                    uint64_t keep = 1ull << 20;
                    if (keep >= 88 + payload_bytes)
                        keep = ((88 + payload_bytes) / 2) & ~(uint64_t)4095;
                    const int trc = fs.truncate(f, keep);
                    if (trc != 0) {
                        rfs::platform_log("ravenfs sink: W6 truncate failed rc=%d", trc);
                        w6_ok = false;
                    } else if (fs.lseek(f, 0, ravenfs_entity_t::seek_end) !=
                               (int64_t)keep) {
                        w6_ok = false;
                    } else if (fs.pread(f, sample, 4096, keep - 4096) != 4096) {
                        w6_ok = false;
                    } else if (!bytes_equal(sample,
                                            static_cast<const uint8_t*>(payload) +
                                                (keep - 4096 - 88),
                                            4096)) {
                        /* keep-4096-88 落在 payload 内（keep >> 88） */
                        w6_ok = false;
                    }
                    const int crc = fs.close(f);
                    const int src = fs.sync();
                    if (crc != 0 || src != 0) w6_ok = false;
                }
            }
        }
    }

    if (w6_ok) {
        rfs::platform_log("ravenfs sink: W6 extent probe ok "
                          "(fragmented volume, readback/punch/truncate match)");
    } else {
        rfs::platform_log("ravenfs sink: W6 extent probe FAILED");
    }

    /* W5/W6：数据面已接线，但 M1 的 rc=0 + 宿主全量读回比对是 W7 —— 仍不谎报成功 */
    return -1;
}
