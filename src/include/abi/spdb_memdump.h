#pragma once

/**
 * spdb_memdump.h — SpDB 流 04（memdump）的线上 ABI
 *
 * 定位：**线上格式**，发送端（SparrowOS init/kernel/panic 三个世界的
 *       `spdb_memdump` 引擎）与接收端（PSLaptop 的 C++ server）共享的
 *       唯一布局定义。与 `sparrowos_vmcore.h` 同一纪律：读取方 include
 *       同一份头，改字段两侧编译期炸，不许复制结构体。
 *
 * 本头只依赖 `<stdint.h>` / `<stddef.h>`，不拉任何内核头 —— 宿主 C++ 直接编。
 *
 * ── 线格式约定 ─────────────────────────────────────────────────────
 *   · EtherType = 0x88B5（SpDB），`hdr.stream = 4`；
 *   · 全部字段 **小端**；两侧都是 x86_64；结构体一律 `pack(1)`，
 *     线上偏移 = 声明顺序，不允许编译器插 padding；
 *   · `hdr_bytes` 让接收端能跳过不认识的 op；
 *   · 发送端自己发的 probe/meta/end 最大可到协商出的 `l2_payload`（上限
 *     `kMaxL2Payload`）；**接收端要回的控制帧必须 ≤ 64 B（含 14 B 以太头）**
 *     —— kernel.elf 的 L2 事件只带 64 B 帧头快照。当前最大是 `ack`
 *     （14 + 32 = 46 B）。
 *
 * ── 为什么独立于 sparrowos_vmcore.h ────────────────────────────────
 *   vmcore note 是**盘上** ELF core 的 ABI（含 vm_interval 位域、RAVENFS
 *   语义）；本头是**线上**格式（显式字段、packed、无位域）。两者在
 *   收尾清洗时对接：接收端把线上的 `note/memseg/kseg` 转成 vmcore 的
 *   `SparrowOS_note_struct_t` / PT_LOAD，见
 *   `Docs/ravenfs/spdb_memdump_draft.md` §8.2。
 */

#include <stddef.h>
#include <stdint.h>

#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__)
#  error "spdb_memdump: 线上格式是小端，当前编译目标不是小端"
#endif

#pragma pack(push, 1)

namespace spdb {
namespace md {

inline constexpr uint16_t kEtherType = 0x88B5;
inline constexpr uint8_t  kMagic     = 0x53;   // 'S'
/// v2：`probe/probe_ack` 的尺寸字段改名为 `l2_payload` 并改为**协商语义**
///     （v1 是"我的 MTU 能力"+ 接收端硬编码 9000，发送端回了也不用）。
inline constexpr uint8_t  kVersion   = 2;
inline constexpr uint8_t  kStream    = 4;      // SpDB 流号：memdump
inline constexpr uint16_t kEthHeaderBytes = 14;

/**
 * 一帧 L2 载荷的**协议上限**（不含 FCS）。
 *
 * 只用来给静态缓冲定上界；**每一轮实际用多大由 probe/probe_ack 协商**，
 * 任何环节都不许把这个数当成"本次要发的帧长"。两端网卡/驱动能力不同
 * （r8169 对 9K 巨帧的损坏率高、e1000e 侧上限也不同），定值即错。
 */
inline constexpr uint32_t kMaxL2Payload = 9000;

/// 协商下限：至少装得下 data 头 + 一个 64 B 对齐的载荷（128-28 → 64）。
inline constexpr uint32_t kMinL2Payload = 128;

enum class op : uint8_t {
    probe     = 1,   ///< 发送端：确认接收端存在
    probe_ack = 2,   ///< 接收端
    meta      = 3,   ///< 发送端：元数据分片
    meta_ack  = 4,   ///< 接收端
    data      = 5,   ///< 发送端：数据帧（自描述 PA + seq）
    checkpoint= 6,   ///< 发送端：每 burst 一次对账请求
    ack       = 7,   ///< 接收端：累计 + 64 位 SACK
    end       = 8,   ///< 发送端：收尾
    done      = 9,   ///< 接收端：收尾确认
    abort     = 10,  ///< 任一方向：中止
};

enum class meta_kind : uint32_t {
    note    = 1,   ///< spdb::md::note（176 B）
    memsegs = 2,   ///< spdb::md::memseg[]
    ksegs   = 3,   ///< spdb::md::kseg[4]（与 note.kintervals 同源，便于对账）
};

/// data.flags
inline constexpr uint16_t kDataFlagZeroPage     = 1u << 0;  ///< payload 省略，接收端留洞
inline constexpr uint16_t kDataFlagSegmentEnd   = 1u << 1;  ///< 该段最后一帧（诊断）

/// status / abort reason
enum class status : uint32_t {
    ok            = 0,
    no_receiver   = 1,
    meta_timeout  = 2,
    ack_timeout   = 3,
    tx_error      = 4,
    stopped       = 5,
    bad_state     = 6,
    end_timeout   = 7,
    missing_frames= 8,   ///< DONE 时接收端仍有缺口
    bad_frame     = 9,
    no_space      = 10,
};

// ── 公共头（12 B） ────────────────────────────────────────────────
struct hdr {
    uint8_t  magic;       ///< kMagic
    uint8_t  version;     ///< kVersion
    uint8_t  stream;      ///< kStream
    uint8_t  op;          ///< op
    uint16_t flags;       ///< 保留，0
    uint16_t hdr_bytes;   ///< 本 op 的头长（自描述）
    uint32_t session;     ///< 会话号
};

/**
 * 尺寸协商（阶段 0 的唯一实质内容）。
 *
 * 发送端**提议**自己将要用的数据帧 L2 载荷（不含 14 B 以太头），
 * 接收端按自己的接收能力回**接受值**。规则：
 *
 *   1. `probe_ack.l2_payload` 必须 ≤ `probe.l2_payload`；
 *      回更大的值 = 对端没有在协商（v1 的硬编码 9000），发送端按协议错中止；
 *   2. `l2_payload == 0` = 明确拒绝，发送端以 `status::no_space` 失败；
 *   3. 发送端最终用它回的那个值切帧：`data 载荷 = 64 对齐(l2_payload - 28)`。
 *      之后**所有**组帧（data/meta/probe/end）都从这一个数派生，没有第二处常量。
 *
 * burst 同一套规则：接收端回 ≤ 请求值，发送端再夹到自己的窗口。
 */
struct probe {                      // 20 B
    hdr      h;
    uint32_t nonce;
    uint16_t l2_payload;            ///< 提议：数据帧 L2 载荷（不含以太头）
    uint16_t burst;                 ///< 提议：每批帧数
};

struct probe_ack {                  // 24 B
    hdr      h;
    uint32_t nonce;
    uint16_t l2_payload;            ///< 接受：≤ 请求值；0 = 拒绝
    uint16_t burst;                 ///< 接受：≤ 请求值
    uint32_t status;                ///< status（no_space = 尺寸不接受）
};

struct meta {                       // 28 B
    hdr      h;
    uint32_t kind;                  ///< meta_kind
    uint32_t index;                 ///< 分片下标
    uint32_t count;                 ///< 分片总数
    uint32_t bytes;                 ///< 本片载荷字节数
};

struct meta_ack {                   // 24 B
    hdr      h;
    uint32_t kind;
    uint32_t index;
    uint32_t status;
};

/**
 * 数据帧头（28 B）。
 *
 * 每帧自描述：接收端不依赖"到达顺序 = 流顺序"，只按 `pa` 写文件、
 * 按 `seq` 判缺口。重传就是重读同一个 PA 再发，天然幂等。
 */
struct data {                       // 28 B
    hdr      h;
    uint64_t pa;                    ///< 物理地址（payload 起点）
    uint32_t seq;                   ///< 逻辑流序号（0 起，逐帧 +1）
    uint16_t bytes;                 ///< payload 字节数（zero-page 时为 0）
    uint16_t flags;                 ///< kDataFlag*
};

struct checkpoint {                 // 24 B
    hdr      h;
    uint32_t last_seq;              ///< 本次已发出的最后一个 seq
    uint32_t frames;                ///< 累计发送帧数
    uint32_t bytes;                 ///< 累计发送字节数（低 32 位，仅供显示）
};

/**
 * 接收端对账（32 B；14+32 = 46 B ≤ 64 B 快照上限）。
 *
 * `cum_seq`：小于它的 seq 全部收到；
 * `sack_base .. sack_base+63`：位图为 1 = 收到（`sack[0]` 的 bit0 是 base）。
 */
struct ack {
    hdr      h;
    uint32_t cum_seq;
    uint32_t sack_base;
    uint16_t words;                 ///< 固定 2
    uint16_t reserved;
    uint32_t sack[2];
};

struct end_frame {                  // 36 B
    hdr      h;
    uint32_t last_seq;
    uint32_t frames;
    uint64_t bytes;
    uint32_t elapsed_ms;
    uint32_t reserved;
};

struct done {                       // 20 B
    hdr      h;
    uint32_t last_seq;
    uint32_t status;                ///< status
};

struct abort_frame {                // 16 B
    hdr      h;
    uint32_t reason;                ///< status
};

/**
 * 由**协商出的** L2 载荷推导每帧数据载荷（发送端切帧规则，接收端用它核对）。
 *
 * `data` 头 28 B，剩下的向下取 64 B 对齐（memcpy/向量化的自然粒度）。
 * 这是该协议里**唯一**的切帧规则：元数据分片数、重传定位、帧缓冲长度
 * 全部从这里派生，别处不许再出现字面量（v1 的 8960 就是反例）。
 *
 * @return 0 = 协商值小到切不出帧（发送端应判 no_space）
 */
inline constexpr uint32_t data_payload_for(uint32_t l2_payload)
{
    if (l2_payload <= sizeof(data))
        return 0;
    return (l2_payload - static_cast<uint32_t>(sizeof(data))) & ~63u;
}

// ── 元数据载荷 ────────────────────────────────────────────────────

/// 可 dump 的物理区间（对应 kernel 的 phymem_segment；type = PHY_MEM_TYPE）。
struct memseg {                     // 24 B
    uint64_t pa;
    uint64_t bytes;
    uint32_t type;
    uint32_t reserved;
};

/// 内核段（对应 vm_interval，去掉位域；下标同 SPARROWOS_KSEG_*）。
struct kseg {                       // 32 B
    uint64_t vpn;
    uint64_t ppn;
    uint64_t npages;
    uint32_t access_bits;           ///< bit0 kernel / bit1 W / bit2 R / bit3 X /
                                    ///< bit4 global / bits[7:5] cache_strategy
    uint32_t reserved;
};

/// 与 `SparrowOS_note_struct_t` 的 **v1 前缀**同尺寸、同字段（176 B）。
/// ⚠ 线格式仍是 v1 子集：note v2 尾部的 `kernel_identity_t` 尚未随线上扩展
/// （欠账见 Docs/Postmortem/postmortem_automation_draft.md §6 的 1b）。
struct note {
    uint64_t dump_start_posix_s;
    uint32_t start_dump_ns;
    uint32_t end_dump_ns;
    uint64_t dump_end_posix_s;
    uint64_t all_dump_bytes_count;
    uint32_t logical_processor_count;
    uint32_t executor_x2apic_id;
    uint64_t gs_complex_base;
    kseg     kintervals[4];
};

// ── 布局锁 ────────────────────────────────────────────────────────
static_assert(sizeof(hdr) == 12, "spdb hdr 必须 12B");
static_assert(sizeof(probe) == 20, "probe 布局漂移");
static_assert(sizeof(probe_ack) == 24, "probe_ack 布局漂移");
static_assert(sizeof(meta) == 28, "meta 布局漂移");
static_assert(sizeof(meta_ack) == 24, "meta_ack 布局漂移");
static_assert(sizeof(data) == 28, "data 布局漂移");
static_assert(sizeof(checkpoint) == 24, "checkpoint 布局漂移");
static_assert(sizeof(ack) == 32, "ack 布局漂移");
static_assert(sizeof(end_frame) == 36, "end 布局漂移");
static_assert(sizeof(done) == 20, "done 布局漂移");
static_assert(sizeof(abort_frame) == 16, "abort 布局漂移");
static_assert(sizeof(memseg) == 24, "memseg 布局漂移");
static_assert(sizeof(kseg) == 32, "kseg 布局漂移");
static_assert(sizeof(note) == 176, "note 必须是 SparrowOS_note_struct_t 的 v1 前缀（176 B）");
static_assert(SPARROWOS_VMCORE_NOTE_DESC_BYTES_V1 == sizeof(note),
              "线格式 note 与 abi 的 v1 尺寸必须一致");

static_assert(offsetof(data, pa) == 12, "data.pa 偏移漂移");
static_assert(offsetof(note, kintervals) == 48, "note.kintervals 偏移漂移");
static_assert(sizeof(ack) + kEthHeaderBytes <= 64,
              "ack 超过 L2 事件 64B 快照上限");

}  // namespace md
}  // namespace spdb

#pragma pack(pop)
