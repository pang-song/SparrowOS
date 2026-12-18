// ════════════════════════════════════════════════════════════════
// kcirclebufflogMgr_v2.cpp — DmesgRingBuffer_v2（kernel.elf / init.elf 共用资产）
//
// 与 v1（kcirclebufflogMgr.cpp，静态成员、kernel-only）并存；本 TU 只实现 v2。
// 零「侧向」依赖：只用 stdint + 头里的类；【无外部符号】——
// 时间戳由调用点采样后经 ts_us 参数传入（2026-12-02 起环内不再采样）。
// 锁【归属于环】：lock 成员是本环唯一的写者锁 / 快照读锁。共享环只允许经
//   write_record()（原子写）与 snapshot_valid()（锁内拷贝）触碰；
//   record_add()/putsk() 是给「已持锁的原子写实现」和「panic 旁路」用的原语。
//   单写者窗口（init.elf 在 handoff 前、IF=0）可例外，见 Docs/LockDiscipline.md §五。
//
// 环模型：
//   · 底层是一段线性字节缓冲（buff，容量 buffSize），单里程计 accumulate_mileage
//     单调递增 = 自出生以来累计追加字节数。
//        圈内写点 = accumulate_mileage % buffSize
//        回绕圈数 = accumulate_mileage / buffSize
//     记录数 accumulate_record_count（同时用作单调 seq）。
//   · 一条记录 = [log_record_head_t(17B, 基址 8B 对齐)][body(len B)]；
//     record_add 只写头（ts_us 由调用点传入）并回传 {ts_us, record_seq}；
//     body 由紧随的 putsk 写。
//
// ⚠️ 跨 ELF 转生：soul 必须带【物理描述】才能交给对方（两边 VA 不同）。
//    本 TU 只吃 soul.buff 原样；物理化 / VA 重绑由上层薄层负责。
// ════════════════════════════════════════════════════════════════
#include "kcirclebufflogMgr.h"

namespace
{
inline void ring_copy(void* dst, const void* src, uint64_t n)
{
    uint8_t*       d = (uint8_t*)dst;
    const uint8_t* s = (const uint8_t*)src;
    for (uint64_t i = 0; i < n; ++i) d[i] = s[i];
}

inline uint64_t align_up8(uint64_t v) { return (v + 7ull) & ~7ull; }
}

// ——— 转生：内容原地完整继承，odometer 随行 ——
void DmesgRingBuffer_v2::Reincarnate(DmesgRingBuffer_soul* soul)
{
    if (!soul) return;
    working_soul = *soul;
}

const DmesgRingBuffer_soul* DmesgRingBuffer_v2::get_soul()
{
    return &working_soul;
}

// ——— record_add：插入记录头（8B 对齐，可绕尾），返回压缩身份 {ts_us, record_seq} ——
// 语义：
//   1) 把记录基址上对齐到 8（跳过不足 8 的残余，残余内容无意义）；
//   2) 若基址 + sizeof(head) 越尾 → 跳到下一圈圈首（mileage 补到 buffSize 的整数倍）；
//   3) 写头（含 magic 锚点），mileage += 17，record_count++（=record_seq）；
//   4) 返回 {ts_us, record_seq} 供多后端共享同一 ts/seq。
// ts_us 由调用点采样传入（无默认值）：环内【不采样】时间 —— 否则
// 「批量补写」型调用点（如 commit_slice_to_ring）会把整片记录的时间
// 统一覆盖成补写时刻，采集地点整体漂移。
log_record_head_compressed DmesgRingBuffer_v2::record_add(uint16_t len, uint8_t level,
                                                          uint64_t ts_us)
{
    log_record_head_compressed out{0, 0};
    if (working_soul.buff == nullptr || working_soul.buffSize == 0) return out;

    // 1) 记录基址 8B 对齐（假设 buffSize 为 8 的倍数，则换圈后仍对齐）
    working_soul.accumulate_mileage = align_up8(working_soul.accumulate_mileage);
    uint64_t pos = working_soul.accumulate_mileage % working_soul.buffSize;

    // 2) 头放不下 → 绕到尾后圈首
    if (pos + sizeof(log_record_head_t) > working_soul.buffSize)
    {
        working_soul.accumulate_mileage += (working_soul.buffSize - pos);
        pos = 0;
    }

    // 3) 组装并落头
    uint32_t seq = (uint32_t)(working_soul.accumulate_record_count + 1);

    log_record_head_t head;
    head.len        = len;
    head.level      = level;
    head.magic1     = LOG_REC_MAGIC1;
    head.record_seq = seq;
    head.ts_us      = ts_us;
    head.magic2     = LOG_REC_MAGIC2;

    ring_copy((uint8_t*)working_soul.buff + pos, &head, sizeof(head));
    working_soul.accumulate_mileage      += sizeof(log_record_head_t);
    working_soul.accumulate_record_count += 1;

    out.ts_us      = ts_us;
    out.record_seq = seq;
    return out;
}

// ——— putsk：从当前写点落 body ——
// 语义：越尾则分两段拷贝（环绕）；len 超过整环则保留末尾 buffSize 字节；mileage += 实写字节。
void DmesgRingBuffer_v2::putsk(char* str, uint16_t len_in_bytes)
{
    if (str == nullptr || len_in_bytes == 0) return;
    if (working_soul.buff == nullptr || working_soul.buffSize == 0) return;

    uint64_t n = len_in_bytes;
    if (n > working_soul.buffSize)
    {
        str += (n - working_soul.buffSize);
        n = working_soul.buffSize;
    }

    uint64_t pos       = working_soul.accumulate_mileage % working_soul.buffSize;
    uint64_t remaining = working_soul.buffSize - pos;

    if (n <= remaining)
    {
        ring_copy((uint8_t*)working_soul.buff + pos, str, n);
    }
    else
    {
        ring_copy((uint8_t*)working_soul.buff + pos, str, remaining);
        ring_copy((uint8_t*)working_soul.buff, str + remaining, n - remaining);
    }
    working_soul.accumulate_mileage += n;
}

// ——— 原子写：record_add + putsk 同一临界区（共享环唯一写入口）———
// 为什么不把锁塞进 record_add/putsk：panic 旁路必须能在崩溃现场绕过锁；
// 而普通写者（包括 sti 之后的 init_printk）如果只包一半，头和 body 会被
// 另一个写者插进来 —— 环结构当场坏账。所有普通写者走这里，锁范围正好覆盖
// 「头 + body」，不包含任何 I/O / 格式化。
log_record_head_compressed DmesgRingBuffer_v2::write_record(
    const char* body, uint16_t len, uint8_t level, uint64_t ts_us)
{
    // 头与 body 必须同生同灭：body 为空时宁可不写头，避免留下 len>0 的
    // 半条记录（读侧会把它当成完整记录去解析，等于制造垃圾）。
    if (body == nullptr || len == 0) return log_record_head_compressed{0, 0};

    spinlock_interrupt_about_guard g(lock);
    log_record_head_compressed h = record_add(len, level, ts_us);
    putsk(const_cast<char*>(body), len);   // putsk 只读输入
    return h;
}

// ——— 锁内快照：把有效前缀按时间顺序线性化拷出 ———
// 返回的拷贝是「从最老有效字节到 mileage 写点」的连续流，等价于把环
// 逆着回绕点剪开铺平。buff_size / mileage / records 与拷贝出自同一临界区，
// 后续渲染（文本或二进制头）全部以这份快照为准，不再回头看活环。
bool DmesgRingBuffer_v2::snapshot_valid(void* dst, uint64_t cap,
                                        DmesgRing_snapshot* out)
{
    if (dst == nullptr || out == nullptr) return false;

    spinlock_interrupt_about_guard g(lock);

    const uint64_t size = working_soul.buffSize;
    if (working_soul.buff == nullptr || size == 0) return false;

    const uint64_t mileage = working_soul.accumulate_mileage;
    const uint64_t valid   = (mileage < size) ? mileage : size;
    if (valid > cap) return false;            // 调用方缓冲不够：宁可报错，不截断

    const uint8_t* base  = static_cast<const uint8_t*>(working_soul.buff);
    const uint64_t start = mileage - valid;
    const uint64_t spos  = start % size;
    const uint64_t first = (size - spos < valid) ? (size - spos) : valid;

    uint8_t* d = static_cast<uint8_t*>(dst);
    if (first != 0)
    {
        ring_copy(d, base + spos, first);
    }
    if (valid > first)
    {
        ring_copy(d + first, base, valid - first);
    }

    out->buff_size = size;
    out->mileage   = mileage;
    out->records   = working_soul.accumulate_record_count;
    out->valid     = valid;
    return true;
}
