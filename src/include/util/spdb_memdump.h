#pragma once

/**
 * spdb_memdump.h — SpDB 流 04（memdump）的发送引擎
 *
 * 定位：**三个世界共用**（init.elf / kernel.elf / panic.elf），单线程、
 *       无锁、无堆分配；只通过 `spdb_md_platform` 回调碰平台的
 *       TX/RX/时间/日志。
 *
 * 阶段（设计方骨架，见 Docs/ravenfs/spdb_memdump_draft.md）：
 *
 *   probe  ── PROBE（提议帧尺寸 + burst），5 s 内收到 PROBE_ACK 才继续；
 *             尺寸以**对端接受值**为准，之后所有帧长从这里派生
 *   meta   ── note(176B) + 物理区间表 memseg[] + 内核四段 kseg[4]
 *   data   ── 每帧自描述 PA/len/seq；每 burst 帧一次 CHECKPOINT/ACK；
 *             缺帧按 seq 重发（重读同一 PA，不缓存 payload）
 *   finish ── END / DONE
 *
 * 单线程 + panic 兼容的硬约束：
 *   · 不用锁、不分配、不 spawn 线程、不依赖中断；
 *   · TX 分 `tx_post`（非阻塞提交）与 `tx_wait`（等完成）两步 —— 数据
 *     必须流水：先提交整个 burst，再按序等完成，否则每帧多 18 µs 的
 *     完成延迟会把 1 Gbps 的空转率抬到 ~20%（见草案 §5.1）；
 *   · RX 只收 ≤64 B 的控制帧（`ack/done/...`），由平台从 L2 事件快照
 *     或轮询环里取。
 */
#include <stdint.h>

#include "abi/sparrowos_vmcore.h"   // SparrowOS_note_struct_t（元数据静态部分）
#include "abi/spdb_memdump.h"       // 线上 ABI
#include "memory/memory_base.h"     // phymem_segment / vaddr_t

enum class spdb_md_phase : uint64_t {
    idle   = 0,
    probe  = 1,
    meta   = 2,
    data   = 3,
    finish = 4,
    done   = 5,
    failed = 6,
};

/// 调用方提供的输入（全部只读；引擎不持有任何指针的生命周期保证责任）。
struct spdb_md_request {
    const phymem_segment*         segs = nullptr;   ///< 纯物理视图
    uint64_t                      segs_count = 0;
    const SparrowOS_note_struct_t* note = nullptr;  ///< 静态部分（时间字段忽略）
    vaddr_t                       window_vbase = 0; ///< PA→VA：window_vbase + pa
    uint64_t                      window_bytes = 0; ///< 0 = 不检查；否则 PA 必须落在窗内
    uint8_t                       dst_mac[6] = {};
    uint8_t                       src_mac[6] = {};
    uint32_t                      session = 0;      ///< 0 = 引擎用 now_us 生成
    uint32_t                      burst = 0;        ///< 0 = spdb_md_window
    uint64_t                      limit_bytes = 0;  ///< 0 = 全部可 dump RAM
    /**
     * 提议的数据帧 L2 载荷（不含 14 B 以太头），**必填**。
     *
     * 引擎不许有默认值：实际帧长只能由 probe/probe_ack 协商出来
     * （对端能力不同，且硬编码 9K 在 r8169 上损坏率高）。合法区间
     * `[md::kMinL2Payload, md::kMaxL2Payload]`，越界直接 `bad_state`。
     * 最终用了多大看 `prog->l2_payload` / `prog->data_payload`。
     * panic 世界移植时这个值由调用方定死（那边没有反复实验的余地）。
     */
    uint32_t                      l2_propose = 0;
    volatile uint64_t*            stop = nullptr;   ///< 非 0 = 尽快退出
};

/// 进度（原子读；kshell 线程只看这里，不做失败判定）。
struct spdb_md_progress {
    volatile uint64_t phase = 0;          ///< spdb_md_phase
    volatile uint64_t seq = 0;            ///< 已发出的最后一个 seq
    volatile uint64_t acked = 0;          ///< 接收端 cum_seq
    volatile uint64_t frames = 0;         ///< 已发送帧数（含重传）
    volatile uint64_t bytes = 0;          ///< 唯一载荷字节数（不含重传）
    volatile uint64_t retrans = 0;        ///< 重传帧数
    volatile uint64_t last_err = 0;       ///< spdb::md::status
    volatile uint64_t last_update_us = 0; ///< 最近一次进度刷新
    volatile uint64_t session = 0;        ///< 本次会话号（接收端日志对账用）
    volatile uint64_t l2_payload = 0;     ///< 协商后的帧 L2 载荷（0 = 未协商）
    volatile uint64_t data_payload = 0;   ///< 协商后每帧数据载荷（64 对齐）
};

/**
 * 平台抽象。全部回调都在**引擎线程**里同步调用。
 *
 * `tx_post(slot)` / `tx_wait(slot)`：slot ∈ [0, 16]；0..15 是数据窗口，
 * 16 留给控制帧（probe/meta/checkpoint/end）。平台按 slot 存自己的完成凭据。
 */
struct spdb_md_platform {
    void* ctx = nullptr;
    int  (*tx_post)(void* ctx, const void* frame, uint32_t len, uint32_t slot) = nullptr;
    int  (*tx_wait)(void* ctx, uint32_t slot, uint32_t timeout_us) = nullptr;
    int  (*rx_poll)(void* ctx, uint8_t* buf, uint32_t cap,
                    uint32_t timeout_us, uint32_t* out_len) = nullptr;
    uint64_t (*now_us)(void* ctx) = nullptr;
    void (*log)(void* ctx, const char* fmt, ...) = nullptr;
};

/// 引擎占用的帧缓冲：N 个数据窗口 + 1 个控制帧。由引擎静态持有（BSS）。
///
/// 为什么是 64：SACK 只有 64 位（`sack_base + 63` 是协议能表态的最远一帧，
/// 见 `resend_missing()` 的夹取），窗口超过 64 之后"补洞"和"对账"就落不到
/// 同一个范围里 —— 64 是这套协议不改线上 ABI 的前提下的**上限**。
/// 2026-11-10 由 16 提到 64：4K 分片下 burst 16 每批只带 64 KiB，而每批要
/// 停一次等 checkpoint/ACK；实机 4K 轮被压在 0.1–1.2 MB/s，瓶颈不在链路。
constexpr uint32_t spdb_md_window = 64;
constexpr uint32_t spdb_md_ctrl_slot = spdb_md_window;

/**
 * 跑一轮完整的内存转储。
 *
 * @return 0 = 接收端确认完成；非 0 = `spdb::md::status` 的整数值。
 *         失败时 `prog->last_err` 同样记录该值。
 */
int spdb_memdump_run(const spdb_md_platform* plat,
                     const spdb_md_request* req,
                     spdb_md_progress* prog);
