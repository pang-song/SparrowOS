#pragma once
#include <stddef.h>
#include <stdint.h>

// SpDB 公共帧头（EtherType 0x88B5 之后）。单 tester ↔ 单 SUT 的 v1。
//
// 语言范围：本头是 **C++ 头**（同 `abi/spdb_memdump.h` 口径：`constexpr` /
// `static_assert` / 不做 `struct` 前缀兼容）。将来若有纯 C 消费者，再单独
// 出一份 C 友好的薄头，不要把本头改成双语言宏汤。
//
// 纪律：
//   · 全部小端；按偏移用 spdb_rd_le* 读写，不要整结构体强转
//     （帧起点是 ether+14，字段不一定对齐）。
//   · 公共头只允许【尾部追加 + bump version】，不重排；老解析器靠
//     subhead_off 跳过不认识的追加区，新解析器按 version 决定读不读。
//   · subtype = 帧类型，不是行为；一个类型可被多个行为复用，
//     行为由对应子协议定义。
//   · 子协议 subhead 以 spdb_subhead_common_t 开头（自带 version/bytes），
//     于是载荷起点 = frame + 14 + subhead_off + bytes。
//   · 载荷延伸到帧尾（长度由以太网描述符给出，已去 FCS），公共头不带长度；
//     日志帧的 body_len 由子协议自己带。
//   · 帧不足 60 B 时补 0 到以太最小帧，接收端忽略帧尾多余字节。
//   · v1 不提供 tester→SUT 存活判定（subtype 6 推迟）：断线时 kshell 的
//     get_line 会永久阻塞在槽环上，只能靠外部复位收摊。这是已知的 v1
//     边界，不是 bug。

struct spdb_frame_common_head_t
{   // 在以太网上是 ethertype 0x88b5 后才会继续分
    uint16_t magic;        // 0x5053 = 'S','P'（小端 ASCII）
    uint16_t version;      // 公共头版本，从 1 起
    uint16_t subhead_off;  // 相对本结构体起点；最小 sizeof(本结构)
    uint16_t subtype;      // 帧类型
} __attribute__((packed));

static_assert(sizeof(spdb_frame_common_head_t) == 8,
              "spdb common head 必须是 8 B");
static_assert(offsetof(spdb_frame_common_head_t, magic) == 0);
static_assert(offsetof(spdb_frame_common_head_t, version) == 2);
static_assert(offsetof(spdb_frame_common_head_t, subhead_off) == 4);
static_assert(offsetof(spdb_frame_common_head_t, subtype) == 6);

struct spdb_subhead_common_t
{
    uint16_t version;  // 子协议版本（与公共头 version 无关）
    uint16_t bytes;    // 子头总长（含本 4 字节）
} __attribute__((packed));

static_assert(sizeof(spdb_subhead_common_t) == 4,
              "spdb subhead 公共段必须是 4 B");

// ── 公共常量 ─────────────────────────────────────────────────────
inline constexpr uint16_t kSpdbEtherType   = 0x88B5;  // 以太网上按大端写
inline constexpr uint16_t kSpdbEthHeaderBytes = 14;
inline constexpr uint16_t kSpdbMagic       = 0x5053;  // 'S','P'
inline constexpr uint16_t kSpdbVersion     = 1;
inline constexpr uint16_t kSpdbFrameMin    = 60;      // 不含 FCS

// ── 小端读（内核与宿主共用，不要各写一套）─────────────────────────
static inline uint16_t spdb_rd_le16(const uint8_t* p)
{
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

static inline uint32_t spdb_rd_le32(const uint8_t* p)
{
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

// ── 帧合法性：magic / version / 子头偏移一次判完 ───────────────────
//
// `frame` 指向以太头起点（dst MAC），`frame_len` 不含 FCS。
// 通过后，子头起点 = frame + 14 + subhead_off。
static inline bool spdb_head_valid(const uint8_t* frame, uint32_t frame_len)
{
    if (frame == nullptr ||
        frame_len < static_cast<uint32_t>(kSpdbEthHeaderBytes) +
                        sizeof(spdb_frame_common_head_t))
        return false;

    const uint8_t* h = frame + kSpdbEthHeaderBytes;
    if (spdb_rd_le16(h + 0) != kSpdbMagic)
        return false;
    if (spdb_rd_le16(h + 2) != kSpdbVersion)
        return false;

    const uint16_t off = spdb_rd_le16(h + 4);
    return off >= sizeof(spdb_frame_common_head_t) &&
           static_cast<uint32_t>(off) <=
               frame_len - static_cast<uint32_t>(kSpdbEthHeaderBytes);
}

/**
 * 我能构思出来的 subtype（帧类型；新增必须来这里占号，避免撞号）：
 * 0=心跳帧：SUT向tester报告链路存活
 * 1=命令帧：tester向SUT发送的命令执行帧，一个命令必须完全在一个帧之内，纯文本
 * 2=命令执行日志帧：SUT向tester发布的，kshell的日志链表中的日志，推荐保留原始序列号，时间戳，日志等级的二进制性，文本渲染交给tester进程
 * 3 run_end SUT→tester（一次命令运行结束）
 * 4 confirm_req SUT→tester
 * 5 confirm_rsp tester→SUT
 * 6 心跳 tester→SUT（SUT 判对端存活用），虽然这个实现级别很后面，毕竟真要实现就得构思考量tester断网了怎么办，降级策略等一大串非良定义问题，第一版本绕过。
 * 7 bye SUT→tester（收摊宣告：exit / reset / shutdown / offline；reason 见子头）
 * 8 hello SUT→tester（前端就绪；v1 **单播**到 boot.cfg 里配置的 tester MAC）
 * 9 hello_ack tester→SUT（回显 nonce，宣告 tester 在位；启动握手一次）
 *
 * v1 发现策略（设计方 2026-12-02 拍板）：**只做单播**，tester MAC 提前配在
 * boot.cfg（`spdb.tester.mac`）。不广播，不做 MAC 学习，不引入 session。
 * 加密本版不做（可信链路假设）。
 */
