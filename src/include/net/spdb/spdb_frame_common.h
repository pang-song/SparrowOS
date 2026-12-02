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
// L2 上限：硬编码，不协商。与两驱动 default_mtu_bytes=9000 + 14 对齐
// （含 14 B 以太头，不含 FCS）。RX 单槽 / TX 页 / tester 都按它开。
inline constexpr uint16_t kSpdbMaxL2       = 9014;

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

// ── 一帧的解析视图（只读、指向原始帧，不做拷贝）────────────────────
//
// 这是接收路径的**唯一入口**：先判 magic/version，再按 subhead_off 找子头，
// 再按子头自带的 bytes 算载荷起点。通过后，消费方只碰 view，不再自己算偏移。
struct spdb_frame_view_t
{
    const uint8_t* frame;        // L2 起点（dst MAC）
    uint16_t       len;          // L2 长度，不含 FCS
    const uint8_t* common;       // frame + 14：公共头
    const uint8_t* subhead;      // frame + 14 + subhead_off
    const uint8_t* payload;      // subhead + 子头 bytes
    uint16_t       payload_len;  // 载荷到帧尾的字节数（可为 0）
    uint16_t       subtype;
};

// 成功返回 true 并填 out；失败返回 false 并把 out 清空。
// 失败即「不是 SpDB 帧 / 版本不符 / 子头越界」，调用方只计数，不再细分。
static inline bool spdb_parse(const uint8_t* frame, uint32_t frame_len,
                              spdb_frame_view_t* out)
{
    if (out == nullptr)
        return false;
    *out = spdb_frame_view_t{};

    if (!spdb_head_valid(frame, frame_len))
        return false;

    const uint8_t* h = frame + kSpdbEthHeaderBytes;
    const uint32_t off = spdb_rd_le16(h + 4);
    if (static_cast<uint32_t>(frame_len) - kSpdbEthHeaderBytes - off <
        sizeof(spdb_subhead_common_t))
        return false;

    const uint8_t* sh = h + off;
    const uint16_t bytes = spdb_rd_le16(sh + 2);
    if (bytes < sizeof(spdb_subhead_common_t))
        return false;
    if (static_cast<uint32_t>(bytes) >
        static_cast<uint32_t>(frame_len) - kSpdbEthHeaderBytes - off)
        return false;

    out->frame       = frame;
    out->len         = static_cast<uint16_t>(frame_len);
    out->common      = h;
    out->subhead     = sh;
    out->payload     = sh + bytes;
    out->payload_len = static_cast<uint16_t>(
        frame_len - kSpdbEthHeaderBytes - off - bytes);
    out->subtype     = spdb_rd_le16(h + 6);
    return true;
}

/**
 * 我能构思出来的 subtype（帧类型；新增必须来这里占号，避免撞号）：
 * 0=心跳帧：SUT向tester报告链路存活
 * 1=命令帧：tester向SUT发送的命令执行帧，一个命令必须完全在一个帧之内，纯文本
 * 2=命令执行日志帧：SUT→tester。**一帧装尽可能多条完整记录**（不跨帧切记录），
 *    子头带帧序号 frame_seq（本轮内从 1 起、重传单位）与 record_count，
 *    其后是 record 条目流：{u32 seq, u64 ts_us, u16 body_len, u8 level,
 *    u8 flags, body[body_len]}。原始序号/时间戳/等级保持二进制，文本渲染
 *    交给 tester。
 * 3 run_end SUT→tester（一次命令运行结束；带命令序号 + SUT 宏观/微观时间。
 *    本轮所有 log 帧发完之后**最后**发这一条，tester 见它才宣告本轮结束）
 * 4 confirm_req SUT→tester
 * 5 confirm_rsp tester→SUT
 * 6 心跳 tester→SUT（SUT 判对端存活用），虽然这个实现级别很后面，毕竟真要实现就得构思考量tester断网了怎么办，降级策略等一大串非良定义问题，第一版本绕过。
 * 7 bye SUT→tester（收摊宣告：exit / reset / shutdown / offline；reason 见子头）
 * 8 hello 握手协商帧，**双向、只由 SUT 发起**：
 *     SUT→tester 先发（单播到 boot.cfg 的 tester MAC）；tester 校验
 *     spdb_frame_common_head_t.version 后，回一条**同 subtype** 的 hello，
 *     nonce 原样回显。版本对不上 tester 直接报错（不猜、不降级解析）。
 *     L2 尺寸不协商（9014 写死），所以 hello 里没有 max_l2 字段。
 * 9 【已释放】原 hello_ack；握手应答改为复用 subtype 8，此号不再使用，
 *     也不要拿来占新类型——避免和旧解析器撞语义。
 * 10 busy SUT→tester（SUT 在「正忙」时丢弃了 tester 的帧；子头带丢弃计数。
 *    只可能由 cmd 触发：执行期间新到的 cmd 一律不执行、不排队，在这里回话。
 *    注意 v1 的 TX 是线程上下文阻塞接口，ISR 发不了帧，所以 busy 只能在
 *    当前命令的 run_end **之后**由 kshell 线程补发。busy 不属于任何一轮，
 *    是本轮收尾之后的独立通知。）
 * 11 run_begin SUT→tester（命令被接受、即将执行；带命令序号 + SUT 宏观/微观
 *    时间 + 回显命令正文。它是「接受契约」：发不出去就不执行、不发 run_end，
 *    避免 tester 超时重发导致重复执行。）
 * 12 log_nack tester→SUT（日志重传请求；带 run_seq + 若干 {frame_seq, count}
 *    区间。SUT 从日志留存环里按 frame_seq 找回原帧重发，不发新号。
 *    它走 RX 的**旁路环**，不受单槽 expect 门限制：发送日志期间和空闲等待
 *    命令期间都要能被消费。）
 *
 * SUT 的 RX 消费 tester→SUT 的四类：1 cmd / 5 confirm_rsp / 8 hello（应答）/
 * 12 log_nack。前三个走单槽期待门；12 走旁路环（可在执行/发日志期间到达）。
 * 其余方向相反的帧一律丢弃并计数（回环 / 串味 / 未来心跳）。
 *
 * v1 发现策略（设计方 2026-12-02 拍板）：**只做单播**，tester MAC 提前配在
 * boot.cfg（`spdb.tester.mac`）。不广播，不做 MAC 学习，不引入 session。
 * 加密本版不做（可信链路假设）。
 */
