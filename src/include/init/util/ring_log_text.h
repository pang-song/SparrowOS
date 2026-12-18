#pragma once
/**
 * ring_log_text.h — 把 DmesgRingBuffer_v2 的原始环渲染成可读文本
 *
 * 为什么在 init 里做（2026-11-02 设计方决策）：
 *   sink 原本把整个 2MiB 环原样倒到卷上，宿主再跑 `dev_tools/logtext/logtext.py`
 *   才看得懂。设计方要求「一步到位」：落盘件本身就是人能读的文本，宿主 `cat`
 *   即可。代价是盘上不再有二进制原件，因此渲染必须与 logtext.py 的走链规则
 *   逐条一致（同一套 8B 对齐 / magic 同步 / seq 单调），否则会出现「同一份环
 *   两种解读」。渲染不出来时 sink 退回二进制落盘（.bin），不丢证据。
 *
 * 输出形态（与 logtext.py 的 stdout 同构，只是没有 `# ── <路径> ──` 那一行）：
 *
 *   # leave_with_log: magic=LWL1 version=1 header_bytes=88 payload=… records=…
 *   # ring: buff_size=… valid_bytes=… start_mileage=… wrap=…
 *   # decoded=N records (seq a..b) sync_skipped=…
 *   # ⚠ …（只在头部快照不符 / 走链断开 / 尾部截断时出现）
 *   [<ts_us>] [<seq>] [<LEVEL  >] <body>
 *
 * 渲染器不认识文件系统：所有输出都走 emit 回调，由调用方决定是写盘、比较校验
 * 还是丢弃。这样「写」和「回读逐字节比对」跑的是同一段渲染代码——校验通过即
 * 证明盘上文本就是这段逻辑的确定性输出。
 */
#include <stdint.h>
#include "init/util/leave_with_log.h"

namespace ringtext {

/// 往外写一段字节：返回 0 = 接受；非 0 = 中止（原样向上传播）
typedef int (*emit_fn)(void* ctx, const char* p, uint64_t n);

/// 走链统计；也是「头部块」里那几个数字的来源
struct stats {
    uint64_t decoded;        ///< 渲染出的记录条数
    uint64_t first_seq;      ///< 第一条的 seq（decoded == 0 时为 0）
    uint64_t last_seq;       ///< 最后一条的 seq
    uint64_t sync_skipped;   ///< 同步阶段跳过的 8B 槽数
    uint64_t truncated;      ///< 尾部被 mileage 截断（内容不完整）的条数
    uint64_t valid_bytes;    ///< min(mileage, buff_size)
    uint64_t start_mileage;  ///< mileage - valid_bytes
    uint64_t wrap;           ///< mileage / buff_size（绕圈次数）
    bool     seq_regressed;  ///< 走链断开原因是 seq 未递增
    bool     broken;         ///< 走链中途断开
    uint64_t broken_at;      ///< 断开的里程
};

/// 一条记录（body 可能跨环尾，所以是两段）
struct record {
    uint64_t seq;
    uint64_t ts;
    uint8_t  level;          ///< 0 INVALID / 1 INFO / 2 NOTICE / 3 WARNING / 4 ERROR / 5 FATAL
    bool     truncated;      ///< body 被 mileage 截断
    const uint8_t* b1;       ///< body 第一段
    uint32_t n1;
    const uint8_t* b2;       ///< body 第二段（跨环尾时非空，否则 n2 == 0）
    uint32_t n2;
};

/**
 * 走链：从最老的有效位置起，按里程线性走，每条记录回调一次。
 *
 * @param hdr       落盘头（mileage / buff_size 是走链的唯一依据）
 * @param ring      环缓冲，只读
 * @param ring_bytes 调用方实际持有的字节数（< buff_size 时按实际长度解析）
 * @param visit     记录回调；nullptr = 只统计不输出（scan）
 * @param ctx       visit 的上下文
 * @param out       统计输出（可空）
 * @return 0 = 走完（可能 0 条）；-1 = 参数不合法
 */
int walk(const leave_with_log_header* hdr, const void* ring, uint64_t ring_bytes,
         void (*visit)(void* ctx, const record& r), void* ctx, stats* out);

/// 只走一遍链拿统计（render 内部也用它）
int scan(const leave_with_log_header* hdr, const void* ring, uint64_t ring_bytes,
         stats* out);

/**
 * 渲染成文本：先 `#` 信息块，再逐条 `[ts] [seq] [LEVEL  ] body`。
 * 内部先 scan 一遍（信息块里的 decoded / seq 区间要先知道），再走一遍输出。
 *
 * @return 0 = 渲染完成；负数 = emit 中止（原样返回）；-1 = 参数不合法
 */
int render(const leave_with_log_header* hdr, const void* ring, uint64_t ring_bytes,
           emit_fn emit, void* ctx, stats* out);

} // namespace ringtext
