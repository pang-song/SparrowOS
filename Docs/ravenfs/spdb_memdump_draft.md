# SpDB memdump：全量内存转储协议草案（流 04）

> 状态：**draft**（2026-11-08，按设计方给的骨架展开；未实现）
> 骨架来源：`kernel/var/tmp.txt`（设计方原文）
> 关联：`Docs/ravenfs/spdb_roadmap.md`（流号 04 = memdump）、
> `src/include/abi/sparrowos_vmcore.h`（note ABI）、
> `src/utils/fullmemdump.cpp`（段筛选与落盘判据）、
> `src/include/memory/memory_base.h::mem_type_is_dumpable_ram()`（唯一筛选标准）、
> `src/init/phase_4_panic_prepare.cpp`（内核四段/GS 交接）、
> `Docs/r8169/tx_ping_m2_draft.md`（M2a 的 TX/RX 基础）。
> 接收端实现与机器事实只在 `real_mechain_test` 仓。

---

## 0. 设计方骨架（原文照录，作为本草案的边界）

> 内存转储协议我想设计的是确认接收端，输出端。输出端协议开始先确认接收端存在，
> 5s 内受到 echo 就进行下一轮，元数据传输（尤其是那个物理内存区间表，init.elf
> 清洗的那个表，和 kernel.elf 的 .text/.rodata/.data/.bss 四段的 vminterval），
> 数据传输（每一帧都是自描述了，物理地址区间，当然还有序列号等信息，以及每 xx
> 包一次检查有没有接收端的重传要求，一个比率。必须要是单线程，因为这个设计是
> 需要 panic.elf 兼容的）。
>
> 接收端用 C++（要直接对接数据结构）。
> fullmem 的来源参考现在那个 fullmemdump 的筛选标准。

本草案把这句话展开成可实现的帧格式、状态机与判据；**没有新增任何筛选标准**。

---

## 1. 传输层与帧长

- EtherType **0x88B5**（SpDB），`stream = 4`（memdump）——不新开 EtherType；
- 数据帧长 **不是常量**：`14 (Eth) + 28 (hdr+data) + data_payload`，其中
  `data_payload = 64 对齐(协商 l2_payload - 28)`（§3.1）。两条边界：
  - `l2_payload ≤ kMaxL2Payload = 9000`（协议上限，只用来定静态缓冲）；
  - `l2_payload ≥ kMinL2Payload = 128`。
  举例：协商 4000 ⇒ payload 3968 ⇒ 线上 4010 B；协商 1500 ⇒ 1472 / 1514 B。
  统一用 `md::data_payload_for(l2)` 算，**任何地方不许再写字面量**
  （v1 的 `kDataPayload = 8960` 已删除，见 §14）。
- **SUT 需要接收**的控制帧（`probe_ack / meta_ack / ack / done / abort`）
  总长必须 **≤ 64 B（含 14 B 以太头）**。这是硬约束：kernel.elf 的 L2 事件
  只带 64 B 帧头快照，超过就得扩 `kL2HeadBytes`（或另开交付路径）。
  当前最大的是 `ack`（14 + 32 = 46 B）。
- 发送端自己发的 `probe / meta / end` 同样不得超过协商出的 `l2_payload`；
  它们不经过 SUT 的 RX 交付路径。
- 全部字段 **小端**（两侧都是 x86_64，但显式写死，避免以后宿主工具踩坑）。

## 2. 线上格式（`src/include/abi/spdb_memdump.h`，待批后落地）

设计原则与 `sparrowos_vmcore.h` 相同：**接收端 include 同一份头**，字段改一处
两侧编译期炸，不复制结构体。该头只依赖 `<stdint.h>`，不拉内核头。

```cpp
namespace spdb::md {

inline constexpr uint16_t kEtherType = 0x88B5;
inline constexpr uint8_t  kMagic     = 0x53;   // 'S'
inline constexpr uint8_t  kVersion   = 2;      // v2：尺寸字段改协商语义
inline constexpr uint8_t  kStream    = 4;

enum class op : uint8_t {
    probe = 1, probe_ack = 2,      // 阶段 0：确认接收端 + 尺寸协商
    meta = 3, meta_ack = 4,        // 阶段 1：元数据
    data = 5,                      // 阶段 2：数据
    checkpoint = 6, ack = 7,       // 每 burst 一次对账/重传
    end = 8, done = 9,             // 阶段 3：收尾
    abort = 10,
};

struct hdr {                       // 12 B
    uint8_t  magic;                // 0x53
    uint8_t  version;              // 2
    uint8_t  stream;               // 4
    uint8_t  op;                   // op
    uint16_t flags;
    uint16_t hdr_bytes;            // 本 op 的头长（自描述，可跳过未知 op）
    uint32_t session;              // 会话号（发送端生成，一轮一个）
};

struct probe { hdr h; uint32_t nonce; uint16_t l2_payload; uint16_t burst; };      // 20 B
struct probe_ack { hdr h; uint32_t nonce; uint16_t l2_payload; uint16_t burst;
                   uint32_t status; };                                            // 24 B

// 元数据：kind = 1 note / 2 memsegs / 3 ksegs；index/count 支持分片
struct meta  { hdr h; uint32_t kind; uint32_t index; uint32_t count;
               uint32_t bytes; };                                                 // 28 B
struct meta_ack { hdr h; uint32_t kind; uint32_t index; uint32_t status; };       // 24 B

// 数据：每帧自描述（PA + 长度 + 序号）
struct data  { hdr h; uint64_t pa; uint32_t seq; uint16_t bytes; uint16_t flags; };// 28 B
//   flags bit0 = zero-page（无 payload，接收端留洞）
//   flags bit1 = last-of-segment（诊断用，不参与判据）

struct checkpoint { hdr h; uint32_t last_seq; uint32_t frames; uint32_t bytes; };// 24 B
struct ack { hdr h; uint32_t cum_seq;    // 小于它的 seq 全部收到
             uint32_t sack_base;         // 位图起点 = 最近一个 burst 起点
             uint16_t words;             // 固定 2（64 个 seq）
             uint16_t reserved;
             uint32_t sack[2]; };// 32 B → 14+32 = 46 ≤ 64
struct end  { hdr h; uint32_t last_seq; uint32_t frames; uint64_t bytes;
              uint32_t elapsed_ms; uint32_t reserved; };                         // 40 B
struct done { hdr h; uint32_t last_seq; uint32_t status; };                      // 20 B
struct abort{ hdr h; uint32_t reason; };                                         // 16 B

// ── 元数据载荷：与内核结构一一对应，但去掉位域，字段显式 ──
struct memseg { uint64_t pa; uint64_t bytes; uint32_t type; uint32_t reserved; }; // 24 B
struct kseg   { uint64_t vpn, ppn, npages; uint32_t access_bits, reserved; };     // 32 B
struct note   {                                                                  // 176 B
    uint64_t dump_start_posix_s;
    uint32_t start_dump_ns, end_dump_ns;
    uint64_t dump_end_posix_s;
    uint64_t all_dump_bytes_count;
    uint32_t logical_processor_count;
    uint32_t executor_x2apic_id;
    uint64_t gs_complex_base;
    kseg     kintervals[4];        // 下标同 SPARROWOS_KSEG_TEXT/DATA/RODATA/BSS
};
static_assert(sizeof(note) == 176);   // 与 SparrowOS_note_struct_t 同尺寸
}
```

`access_bits` 编码（与 `pgaccess` 一一对应，写入方转换）：
`bit0 is_kernel / bit1 writeable / bit2 readable / bit3 executable / bit4 global /
bits[7:5] cache_strategy(UC=0,WC=1,WT=4,WP=5,WB=6,UC-=7)`。

## 3. 阶段 0：确认接收端存在 + 尺寸协商（5 s）

```
t=0      PROBE(nonce, l2_payload=提议, burst=提议)  ──>
        每 200 ms 重发一次
t<5 s    <── PROBE_ACK(nonce, l2_payload=接受, burst=接受, status)
        收到且 nonce 一致 → 会话建立，进入阶段 1
t≥5 s    没有应答 → abort(reason=NO_RECEIVER)，整体失败
```

- PROBE 用**给定 dmac**单播；不用广播（接收端和发送端是点对点直连）；
- `burst` 同一套规则：接收端回 ≤ 请求值（它的 socket 缓冲决定），发送端再夹
  到自己的窗口（16）；
- 5 s 是**总预算**，不是单次超时；panic 世界同样遵守，避免挂死。

### 3.1 为什么尺寸必须协商（2026-11-09 设计方拍板）

两端网卡的巨帧能力和"能不能扛住"都不同：实测 r8169 → e1000e 一路上，
**9K 巨帧的坏帧率极高**（`real_mechain_test/logs/20261109-0005_*`：头 75 s
`nic_crc 658/s`，同一形状两轮复现），而 60 B 控制帧**一帧不丢**。所以：

1. **拒绝硬编码**。v1 的三处定值全部删掉：
   - 引擎 `kDataPayload = 8960` → 改成按协商值算（§1 的 `data_payload_for`）；
   - 发送端 `probe.mtu = kMaxL2Payload` → 改成**提议**值，来自调用方；
   - 接收端 `probe_ack.mtu = 9000`（无条件）→ 改成按**接口 MTU** 回接受值。
2. **协商语义**（写进 ABI 头，v2）：
   - `probe_ack.l2_payload ≤ probe.l2_payload`；回更大的值 = 对端没在协商
     （v1 硬编码），发送端按 `bad_frame` **中止**，绝不"接受了再说"；
   - `0` = 明确拒绝 → 发送端 `no_space`；
   - 发送端用回的那个值切帧，之后**所有**帧长都从它派生。
3. **提议值从哪来（实验阶段）**：kshell 命令行显式给
   （`r8169 dump mem <mac> [burst] [limit_mb] <l2_payload>`），
   **引擎没有默认值** —— 默认值就是下一处硬编码。9K 想复现就显式写 9000，
   想避开 r8169 的巨帧损坏区就写 4000（线上 4010 B < `MaxTxPacketSize`
   的 `EarlySize` 4992 B，early-TX 不触发 —— E1 假设，见
   `real_mechain_test/logs/20261109-0005_lpvice_m2c_burst_ab.md` §7）。
4. **panic 世界（无反复实验余地）**：移植时由调用方把提议值定死在一个常量里，
   并写进那一轮的 commit message；引擎侧契约不变（照样要求 >0 且过协商）。

接收端的接受值**不猜**：`SIOCGIFMTU` 读接口 MTU。运营侧忘了
`ip link set <if> mtu 9000` 的后果因此变成"协商降到 1500 继续跑"，
而不是 AF_PACKET `EMSGSIZE` / 静默丢帧。

### 3.2 失败语义

| 对端回 | 发送端 | 原因 |
|---|---|---|
| `status != ok` | 以该 status 失败 | 对端主动拒绝 |
| `l2_payload == 0` | `no_space` | 明确不接受这个尺寸 |
| `l2_payload > 提议` | `bad_frame` | 没在协商（v1 接收端） |
| `l2_payload < 128` 或 `burst ∉ [1, 提议]` | `bad_frame` | 协议违约 |

失败原因**原样写进 `prog->last_err`**（不再统一盖成 `no_receiver`）——
"对端拒了尺寸"和"对端不存在"是上机排查时最需要区分的两件事。

## 4. 阶段 1：元数据（来源 = fullmemdump 的同一套）

三块元数据，**原样使用现有唯一标准**，不新增筛选：

| kind | 内容 | 内核来源 | 线上类型 |
|---|---|---|---|
| 1 | `SparrowOS_note_struct_t`（时间窗口留 0，结束时回填） | `panic_v2_bbs()->kimg_4_sges` / `GS_complex_base` / `logical_processor_count` | `note` (176 B) |
| 2 | 纯物理内存区间表 | `phymem_segments[phymem_segments_count]`，逐条按 `mem_type_is_dumpable_ram()` 过滤、`size>0` | `memseg[]` (24 B/条) |
| 3 | kernel 四段 vminterval | 同上 bbs 的 `kimg_4_sges[4]`（TEXT/DATA/RODATA/BSS） | `kseg[4]` (32 B/条) |

- 与 `fullmemdump()` 的段选择**逐字对齐**：`mem_type_is_dumpable_ram(s.type) &&
  s.size != 0`，不做合并、不排序（视图片本身有序；接收端按 PA 写文件，不依赖顺序）；
- kind 2 的条目数在典型机器上是几十到一两百条，条/帧 = `data_payload / 24`
  （协商 4000 时 165 条；9K 时 373 条），一帧通常够；`index/count` 仍然保留，
  防止极端机器；
- 每片 `meta` 都要 `meta_ack`；超时 50 ms，重试 3 次，仍失败 → abort。

**为什么元数据必须单独一轮**：接收端要先知道"哪些 PA 是合法可写的、
文件要 ftruncate 到多大"，才能对 data 帧做边界检查。data 帧本身也自描述
（PA 在每帧里），但接收端仍要用区间表拒绝越界 PA，不能盲信发送端。

## 5. 阶段 2：数据（自描述 + 比率对账）

发送端把 kind 2 的区间按 PA 顺序**串成一条逻辑流**，按 payload 大小切块：

```
seq = 0; last_sent = 0; cum = 0
while (还有未发送的数据) or (cum <= last_sent):
    if (cum > last_sent):              # 上一轮已补齐 → 才允许发新数据
        装一个 burst（≤16 帧），一次性 tx_submit（流水）
        last_sent = seq - 1
    checkpoint(last_sent); ack = wait_ack()
    cum = ack.cum_seq
    if (cum <= last_sent):             # 有缺口：**不发新数据**，只补洞
        补发 [cum, min(last_sent, ack.sack_base + 63)] 里位图为 0 的 seq
        连续 32 轮 cum 不动 → ack_timeout 退出
```

**缺口优先（deficit）是硬规则**：只要 `cum` 还落在 `last_sent` 之内，就
不产生任何新 seq。否则 `last_sent` 单调前进，而 SACK 只有 64 位，
补发窗口会跟着 `last_sent` 一起膨胀 —— M2c 的活锁（§13）。

- `payload_cap = data_payload_for(协商 l2_payload)`；`meta` 每帧条数
  `= payload_cap / sizeof(memseg)`，两者都随协商值变（协商 4000 时 165 条/帧）；
- **每帧自说明**：`pa/bytes/seq` 都在头里，接收端不依赖"到达顺序 = 流顺序"；
- **重传比率**：默认 `burst = 16`（每 16 帧一次 checkpoint）。这个比率在
  probe_ack 里由接收端回报（≤ 发送端提议），可调 1..16（上限由 16 个数据
  slot 决定，§5.1 表里的 burst 32 只是理论外推）——它是唯一的流控参数；
- **重传不缓存 payload**：源是物理内存，重发就是**重读同一个 PA 再发**，
  不需要 8×9K 的帧缓存队列。单线程、零分配、panic 可复用；
- 接收端 `ack`：
  - `cum_seq`：小于它的都收到了；
  - `sack_base + 64 bit`：最近 64 个 seq 的接收位图；
  - 发送端只补发 `[cum_seq, min(last_sent, sack_base + 63)]` 里位图为 0 的
    seq。窗口外的 ack 无法表态，不猜、不重发 —— 留到下一轮 checkpoint
    再判断（那时 `sack_base` 已随 `cum` 前移）；
- 重复帧（seq < cum_seq）接收端只 `pwrite` 到同一 PA，天然幂等；计数即可。

### 5.1 吞吐与空转率（256 entry 环 / 1 Gbps）

下表按**上线当初的 9K 帧**算（payload 8960，线上含前导 8B + FCS 4B + IFG 12B
= **8998 B ≈ 72.0 µs**，有效载荷速率 **124.5 MB/s**，32 GiB 的纯线速下限 4.6 min）。
协商到更小的帧时，每帧的固定开销（前导/FCS/IFG/以太头/头结构）摊得更重：
线上每帧固定 66 B，所以效率是 `payload / (payload + 66)`。8960 → 99.3%，
3968（协商 4000）→ 98.4%，1472（协商 1500）→ 95.7%。
**降帧长主要买的是"别丢帧"，代价是几个百分点的线速** —— 这正是这一版
把尺寸做成协商参数的原因：M2c 的丢失量（10%）远大于这点开销。

| 模式 | 空闲率 | 有效速率 | 32 GiB 用时 |
|---|---:|---:|---:|
| 逐帧 `submit → wait`（不流水） | ~20%（每帧多 18 µs ISR/唤醒） | 99.6 MB/s | 5.8 min |
| burst 8 + ACK（RTT 50–100 µs） | 8–15% | 106–114 MB/s | 5.0–5.4 min |
| **burst 16 + ACK** | **4–8%** | **114–119 MB/s** | **4.8–5.0 min** |
| burst 32 + ACK | 2–4% | 119–122 MB/s | 4.7–4.8 min |

结论（也是对本节算法的一条硬要求）：

- **必须流水**：一个 burst 的所有帧（16 或 64）先全部 `tx_submit`，再按序 `tx_wait`；
  否则每帧多出的 18 µs 完成中断/唤醒会把空闲率抬到 20%
  （32 GiB 多花约 1.2 min）。M2a 实测 `wait_us=18–48`（74 B 帧）就是这条的输入。
- **burst 16 合适**：ACK 往返（50–100 µs）摊到 1.16 ms 的 burst 上只剩 4–8%；
  再往上加收益递减，且接收端 socket 缓冲开始吃紧
  （16×9K=144 KiB，默认 `rmem_max` 只有 208 KiB）。
- **256 entry 环不是瓶颈**：窗口只用到 16 条（6%），环深留的是以后大窗口/多会话的余量；
  真正的上界是"接收端能缓冲多少"和"多久对一次账"。
- 流水要求同一时刻有 16 块帧缓冲在飞，所以引擎要带
  **16 × (14 + 28 + 8960) ≈ 141 KiB 静态缓冲**（协议上限开的 BSS，实际只用
  协商值那一段；零拷贝，不分配）。按 seq % 窗口复用；一个 burst 内不复用，
  跨 burst 在 `tx_wait` 全部返回后才复用。

> **2026-11-10 改判：窗口常量 `spdb_md_window` 16 → 64。**
> 上面那张表是"9K 帧 + 1 Gbps + 不丢帧"的账，算出来 burst 16 的空转只有 4–8%。
> 实机不是这个形状：4K 分片下 burst 16 每批只带 64 KiB，而每补一个洞都要停
> 一轮 checkpoint/ACK，引擎被压在 0.1–1.2 MB/s（两轮 4K 现场逐秒日志在
> `real_mechain_test`）。**64 不是随手加的**：SACK 只有 64 位，
> `sack_base + 63` 是协议能表态的最远一帧（`resend_missing()` 按它夹取），
> 窗口再大，"补洞"与"对账"就落不到同一范围里 —— 64 是不改线上 ABI 的上限。
> 代价：BSS 从 16×9 KiB ≈ 141 KiB 涨到 64×9 KiB ≈ 566 KiB（仍在 16 MiB BSS 内）。
> burst 的实际值仍由 `r8169 dump mem <mac> <burst> ...` 给，窗口只当上界。

## 6. 阶段 3：收尾

```
END {last_seq, frames, bytes, elapsed_ms}
  └─> 接收端核对：收到的 seq 连续、字节数 = Σ memseg、fsync 完成
      <── DONE {last_seq, status}
  └─> 失败路径：接收端回 done(status=MISSING)，发送端按 ack 补发后重发 END
```

- **不做整图哈希**：与 `sparrowos_vmcore.h` 同一口径——dump 的写路径本身
  就在被转储的 DRAM 里跑，在线 dump 更是移动靶，对移动靶算哈希没有意义。
  完整性靠「seq 连续 + 字节数对平 + 接收端 fsync 成功」；panic 世界若以后
  需要更强的完成凭证，再单独加（不改变本协议骨架）；
- 接收端 `ftruncate` 到 `dram_top`（= max(pa+bytes)），文件稀疏，
  空段天然是洞；`fsync` 成功后才回 DONE。

## 7. 单线程 / panic.elf 兼容的引擎边界

引擎放 **`src/utils/spdb_memdump.{h,cpp}`**（与 `fullmemdump.cpp` 同模块）：
三世界编同一份，且以后它就是 SparrowOS 侧 SpDB 客户端的核心组件之一
（kshell-over-SpDB / logcat / gdbstub 都会复用同一套"确认对端 → 元数据 →
数据 → 对账"骨架）。**不知道**自己在哪个世界：

```cpp
struct md_platform {
    void*    ctx;
    // 发一帧；0 = 已交给 NIC（kernel: cookie 完成 / panic: 轮询完成）
    int      (*tx)(void* ctx, const void* frame, uint32_t len);
    // 收控制帧：返回 0 = 收到一帧（只可能是 ≤64B 的控制帧）
    int      (*rx_poll)(void* ctx, uint8_t* buf, uint32_t cap,
                        uint32_t timeout_us, uint32_t* out_len);
    uint64_t (*now_us)(void* ctx);
    void     (*log)(void* ctx, const char* fmt, ...);   // 或定长行回调
};
int spdb_memdump_run(md_platform* plat, const md_request* req);
```

- 引擎内**没有线程、没有锁、没有堆**；状态全在栈/静态；
- kernel.elf 的实现：`tx = tx_submit + tx_wait`（ISR 路径）；
  `rx_poll` = 轮询 L2 事件环里 `stream=4` 的控制帧；
- panic.elf 的实现：`tx = send_frame`（共享核轮询）+ `rx_poll = rx_ring::poll`
  直接在 panic 上下文收（没有 worker、没有中断）；窗口基址用
  `bbs->panic_img_paddr_access_window.vbase()`；
- init.elf 的实现：同一份 `fullmemdump` 世界的窗口基址，用于"装机后立刻 dump"；
- panic 侧需要把 r8169 的**环物理地址/MAC/窗口**通过 bbs 交接（照 NVMe 的
  `panic_nvme` 先例）——这是后续一跳，不在本协议里发明第二套 DMA 初始化。

## 8. 接收端（PSLaptop，C++）

### 8.1 传输期：稀疏裸物理镜像

- AF_PACKET + `ETH_P_ALL`/0x88B5，绑定接口；按 `magic/stream/session` 过滤；
- 输出两个文件：
  - `<out>.img`：**稀疏裸物理镜像**，`pwrite(fd, payload, len, pa)`，
    `ftruncate(dram_top)`。文件偏移 = PA，缺口就是不可 dump 区间；
    这是**传输期格式**——幂等、可重传、不需要顺序；
  - `<out>.meta`：`note` + `memseg[]` + `kseg[]` + 会话统计（版本、时间、
    burst、重传次数）。直接 `reinterpret_cast<const spdb::md::note*>`。
- 数据面：预分配 9K 接收缓冲 + 批量 `recv`（或 `recvmmsg`），单线程循环；
  ACK 在 checkpoint 时回，不逐帧回；
- 边界检查：`pa+bytes` 必须落在某个 `memseg` 内，否则计数丢弃（不写文件）；
- 退出条件：END→DONE 后 fsync；空闲 5 s 未收到帧 → 关闭会话并保留现场。

### 8.2 收尾清洗：稀疏镜像 → ELF core（复用 `sparrowos_vmcore.h`）

传输完成后（或边收边做）由接收端的 clean 阶段把 `.img + .meta` 转成标准
ELF64 CORE，**布局与 note 直接复用 `src/include/abi/sparrowos_vmcore.h`**：

- 每个 `memseg` 一个 `PT_LOAD`：`p_vaddr = p_paddr = seg.pa`，
  `p_filesz = seg.bytes`，`p_offset` 连续（与 `fullmemdump()` 同构，
  `Tools/tcg-trace/vmcore-mkcore.py` / `gdb kernel.elf <core>` 直接吃）；
- note：`Elf64_Nhdr{namesz=8, descsz=176, type=0x53504D44}` + `"SPARROW\0"`
  + `SparrowOS_note_struct_t`，**整条 note 最后写**（"note 有效 = 完成"，
  与现有实现同一语义）；
- `kintervals[4]` 来自 `.meta` 的 `note`（发送端已从 `panic_v2_bbs()` 取到）；
- 清洗器**不重新推导**任何字段，只做搬运与长度对齐——与 `fullmemdump()`
  唯一不同的是数据来源（网络镜像而不是 RavenFS 写入）。

> 代价：ELF core 的 PT_LOAD 是**密排**的，dumpable RAM 有多大文件就多大
> （32 GiB 机器 ≈ 30+ GiB 文件）。稀疏 `.img` 只是传输期省磁盘的中间态。

## 9. 失败 / 超时 / 幂等

| 事件 | 发送端 | 接收端 |
|---|---|---|
| probe 无应答 5 s | abort(NO_RECEIVER) | — |
| meta_ack 超时 50 ms ×3 | abort(META_TIMEOUT) | 保留已收元数据，等下一轮 probe |
| checkpoint ack 超时 50 ms ×3 | 重发整个 burst（按 cum_seq） | 丢弃重复 seq |
| 接收端重启 | 下一次 checkpoint 收不到 ack → abort | 新 session 覆盖旧文件 |
| END 后 DONE 超时 | 重发 END ×3 → abort | 保留文件，不写完成标记 |
| 会话空闲 >5 s | — | 关闭会话（文件保留） |

## 10. 落地顺序（建议）

| 步 | 内容 | 判据 |
|---|---|---|
| M2b | 9K 单帧 TX（`tx jumbo`），对端 MTU 9000 抓包 | 9014 B 帧到达、完成时间 ~72 µs |
| M2c | `abi/spdb_memdump.h` + 引擎骨架 + 接收端 C++，**dump 1 MiB**，burst=4 | `.img`/`.meta` 可读，seq/字节数对平 |
| M2d | burst=16 流水 + 重传路径（人为丢一帧）+ 全量 dump | 补发后文件完整、空闲率 4–8% |
| M2e | 接收端 clean：稀疏镜像 → ELF core（复用 vmcore note） | `gdb kernel.elf <core>` 能打开、kintervals 正确 |
| M2f | panic.elf 侧 r8169 交接 + 无中断 dump | panic 现场能落一份 `.img` |

## 11. 待设计方拍板

1. **zero-page 优化**（`data.flags bit0`）：跳全零页 + 接收端留洞，
   能显著缩短 32 GiB 空闲内存的传输；要不要进 v1？
2. **哈希口径**：在线 dump 不做整图哈希（与 vmcore note 一致），
   panic dump 是否需要单独的完成凭证？如果需要，放在 `end` 里还是只在本地统计？
3. **clean 的时机**：接收端收完一次性清洗（磁盘需要 ≈ RAM 大小的空闲），
   还是边收边写 ELF（省一份中间文件，但重传/乱序会让偏移计算变复杂）？
4. **`burst` 是否自适应**：固定 16，还是按 ACK 延迟/缺帧率在 8/16/32 之间调
   （接收端在 `probe_ack` 里回报上限）？

---

## 12. 实现落点（M2c，2026-11-08）

已落地（未实机）：

| 组件 | 位置 | 状态 |
|---|---|---|
| 线上 ABI | `src/include/abi/spdb_memdump.h` | 完成（packed + 尺寸/偏移 static_assert） |
| 发送引擎 | `src/utils/spdb_memdump.{h,cpp}` | 完成；单线程/无锁/无堆；`md_platform` 抽象 |
| kernel 平台 | `r8169_kernel_dump.cpp` | 完成：TX=零拷贝+ISR，RX=L2 事件环控制帧 |
| 画板进度 | `r8169_board.h::dump` | 完成：phase/seq/acked/frames/bytes/retrans/last_err/age |
| 命令面 | `r8169_kshell_commands.cpp` | `r8169 dump mem <dmac> [burst] [limit_mb] <l2_payload> / stats / stop` |
| 宿主闭环 | `src/tests/spdb_memdump_host.cpp` | PASS：干净链路 + 丢帧重传 + 尺寸协商降级/拒绝 |
| 接收端 C++ | `real_mechain_test`（待写） | 未完成 |

命令语义：

- `dump mem` **立即返回**（只 spawn 线程）；进度靠 `dump stats` 轮询，
  命令层不设超时、不做失败判定；
- `dump stats` 打印 `age_ms`（距上次进度更新），>5 s 只提示、不判死；
  同时打印**协商后的** `l2` / `data`（0 = 还没过 probe）；
- `dump stop` 置位后按 2 s 预算收尸；`offline` 也会先停 dump；
- `burst` 上限 16（= 引擎窗口）；`limit_mb` 用于小流量联调（0 = 全量）；
- `l2_payload` **必填**（128..9000）：那是**提议**值，实际帧长由 probe_ack 定。

判据（第一次实机跑 1 MiB）：

```
dump: ready=1 phase=3 session=0x...
dump: seq=N acked=N frames=N bytes=1 MiB retrans=0
dump: last_err=0 age_ms=0
```

接收端落盘后 `cmp` 对应 PA 区间 + `.meta` 的 note/memseg 对账。

---

## 13. 首次实机复盘：重传窗口扩散（2026-11-08）

实机第一次跑（limit=0）没跑完就 panic 了。取证结论（机器事实与原始数据在
`real_mechain_test/logs/20261108-1952_lpvice_m2c_panic_postmortem.md`）里有两条，
其中**协议层这条是本文的债**：

### 13.1 症状

```
dump: phase=3 seq=896 acked=16 frames=22489 bytes=8019456 retrans=21593
```

接收端 `.meta`：1258 帧到达、791 个唯一帧（88%）、`cum_seq` 卡在 16。

### 13.2 机制

`resend_missing()` 的补发窗口是 `cum .. last_seq`：

- 第一个空洞（seq=16）只要没补上，**每一轮都把 `16..last_seq` 里所有未被
  SACK 标记的帧重发一遍**；
- 而 64 位 SACK 只覆盖 `sack_base .. sack_base+63`，更远的一律判"没收到"；
- 于是一边补、一边发新 burst，窗口随 `last_seq` 单调增长（后期 ≥800 帧/轮），
  接收端 socket 缓冲持续溢出 → 越补越丢 → 活锁。

**这不是链路问题**：SUT 侧 `tx_err=0`，网卡把每一帧都"发完"了。

### 13.3 改法（已实施，2026-11-08）

四条都落地了，对应 kernel `03bcbba` / `2800b97`、`real_mechain_test` `32b131e`。

1. **补发窗口夹到 SACK 能表达的范围**
   `resend_missing()` 的补发上界 = `min(last_seq, sack_base + 63)`。
   窗口外的帧 ack 根本没法表态，旧代码一律当"没收到"重发 —— 这正是放大器。
   现在窗口外的不猜，留给下一轮 checkpoint（那时 `sack_base` 已随 `cum` 前移）。

2. **缺口优先（deficit）**
   `fill_holes()` 在 `cum <= last_seq`（有洞）时**不发新数据**，只补 SACK
   窗口内的洞；补齐（`cum > last_seq`）才允许下一个 burst。
   同一个洞连续 `kDeficitStallLimit = 32` 轮 `cum` 不动 → 带 `ack_timeout`
   退出，不再无限重试。这条是治本：`last_seq` 不再单调前进，窗口就没有
   膨胀的机会。
   顺带删掉收尾里「最多补 3 轮」的循环 —— 主循环已保证每轮退出无缺口，
   那个循环既冗余，又会在补不满时静默放行去发 END。

3. **接收端放大 socket 缓冲**
   `SO_RCVBUFFORCE` 64 MiB（失败退回 `SO_RCVBUF`），并打印生效值。
   同时修了接收端两处「尾号」语义：`last_seq` 取 max（重传会回退）、
   DONE 的缺口判定改用 END 帧声明的 `last_seq`（尾部整段丢帧原来会被
   误判成"全收到"）。

4. **判据**
   `retrans / frames < 5%`：接收端 summary 打印百分比并告警；SUT 侧
   `r8169 dump stats` 也带上百分比。

另外把 `locate_seq` 从 O(seq) 改成 O(段数)（`bce2a84`）：重传每次都要
重新定位，旧实现沿 `next_chunk` 从头走，风暴中退化成 O(seq²)。

宿主回归 `src/tests/spdb_memdump_host.cpp` 增加了两个模式：

| 模式 | 注入 | 断言 |
|---|---|---|
| `s` | 同一 seq 连丢 8 次（洞补不上的形状） | `retrans == 8`、`max_lag ≤ 2×burst` |
| `l` | `limit` 在段中间截断 + 丢最后一个短帧 | 镜像前缀逐字节一致、越过预算的部分未被写 |
| `x` | 某个 seq 永远收不到 | 32 轮后返回 `ack_timeout`，不挂死、不跳到 END |

对照组（同一 harness，只把两处改回旧行为）：
`retrans=168 / 8`、`max_lag=127` → 放大 21 倍；修后 `retrans=8`、
`max_lag=15`。这就是 M2c 现场 96% 重传率的可复现缩影。

### 13.4 还没做的（记账，不算已还）

- **判据还缺「对端三数配平」**：`retx%` 只说明「没收到」，分不清是线上坏帧、
  发送端没发出去、还是对端网卡压根没见着。2026-11-09 的**上游对照实验**
  （Linux r8169 打同一根线、同帧长、同速率，~27 GB，丢/坏 0.002%）把三层
  拆开了：`rx_packets` **只数好帧**，坏 FCS 单独进 `rx_crc_errors`，
  两者之外才是「连对端 MAC 都没见着」。按这个口径重算 M2c 现场
  （`real_mechain_test` `ec9fc64`）：SUT 芯片自报 1,126,325 帧且 `tx err=0`，
  对端只见 1,058,571（其中 41,587 坏 FCS）⇒ **67,754（6.0%）连对端 MAC
  都没见着**，9.7% 全在发送侧。**下次复跑必须同时打对端
  `rx_packets / rx_crc / (tx − rx − crc)` 三个数**，只盯 SUT 的 `tx err=0`
  等于没有判据。
- **checkpoint 没有序号**：`send_checkpoint` 超时会重发同一个 checkpoint，
  接收端就会回多份 ack；这些旧 ack 可能被下一轮 `wait_op` 当成新回复。
  现在只是"多补一轮、多花点带宽"，不会错判完成（`cum` 单调）。
  彻底解法是给 checkpoint/ack 加一个 token 回显 —— 那是**改线上 ABI**，
  要设计方拍板，不在本次范围内。
- **接收端仍是单线程 `recv → pwrite`**：缓冲放大只是把盖子抬高，没有
  消除瓶颈。真要跑满 1 Gbps 得拆收/写两段，或直接 `recvmmsg` 批收。
- 重传仍是「一帧一 wait」，没有像新数据那样流水。缺口优先之后重传是
  低频路径（<5%），暂时不值得为它加复杂度。

### 13.5 顺带暴露的驱动债

同一次事故里，`tx_reap_isr → bq_pop_all` 在一个 entry 的等待队列上取到了
毒指针 → #GP。**归因后来修正过**：节点不是「被释放后仍挂链」，而是 kpool
位图丢位把同一段内存发了两次，节点的 `next` 被第二个主人覆盖（取证见
`Docs/Debug/BUG_kpool_bitmap_shift64_silent_skip.md`，记账见
`Docs/MemoryManagement/HCB_v2.1_欠账账本_draft.md` 的 D10）。
**队列逻辑本身是自洽的**。

但这条债仍然成立：等待队列节点是堆分配的，而 ISR 里 `free_node` 会走
`kfree`；`kfree` 只用 `spintrylock_*`（不关中断），与 `kalloc` 共用同一把
`hcb_lock` —— ISR 路径碰堆，与「中断上下文不做分配/释放」的纪律冲突。
治本方向：entry 内嵌固定等待者槽，或改侵入式链表（节点内嵌在 task 里）。

### 13.6 逐秒对数（第二次复跑前的取证手段）

第一次实机复跑暴露了新的形状：`retrans/frames = 28%`、线上只跑到 ~61 MB/s
（≈488 Mbps，链路一半利用率），最后卡在 `tx_wait`，而接收端 `retrans=0`、
`drops` 未知。累计数只能给出"28%"，回答不了两个关键问题：

- 28% 是**每帧独立的固定概率**，还是**随时间爬升**（= 有资源在耗尽）？
- 丢在**线上/TX**，还是**接收端 socket 队列**？

所以两侧各加一条 1 s 窗口的增量日志（字段与判读见
`real_mechain_test/docs/r8169_m2c_memdump_runbook_draft.md` §4.1）：

- SUT：`spdb_memdump.cpp` 的 `kProgressLogIntervalUs`，每窗口打印
  `frames / retx% / uniq / rate / lag / burst / cp`；
- 接收端：每窗口打印 `data / retx% / drops / pkt / pwrite / rate`。

判读靠**减法**而不是比例：`frames(发出) − data(收到) − drops(队列满丢弃)`
每窗口应 ≈ 0；不为 0 的部分才是真的丢在发送侧或线上。

粒度选择：burst=16 时「每 8 个 burst」只有 ~26 ms、140 s 要写 5000+ 行，
而日志的 pwrite 就发生在被测量的那个线程里（klog → kshell 环 → rfs），
会自己污染测量。1 s 窗口在 60 MB/s 上 ~6700 帧，分辨率优于 0.5%，
既能看趋势又能定位卡死发生在第几秒；要更细改常量即可（不建议 < 200 ms）。

**取回方式（容易踩的坑）**：`kernel_platform::log` 的 sink 只在**命令执行期间**
绑定（`sink_scope` 在命令返回时 `rebind_sink(nullptr)`），所以 dump 线程里打的
日志落的是全局环，**进不了** kshell 日志卷 —— M2c 复跑实证：`dump: spawned`
在日志里，`memdump: ...` 一行都没有。引擎的逐秒行因此先存进
`r8169_kernel_dump.cpp` 的 1024 行文本环，再由 `r8169 dump log` 在命令上下文
吐一遍才落盘。这条也解释了为什么"日志里看不到进度"不能当作"引擎没在跑"。

---

## 14. 硬编码清理：帧尺寸改为协商（2026-11-09）

设计方反馈（原文）：

> 貌似代码里面有很多硬编码9k巨帧的现象，这不好。首先第一是必须拒绝硬编码，
> 其二是协商阶段得输出端和输入端协商一个大小，毕竟实际上两个机器的巨帧MTU
> 不一样，并且r8169在9k巨帧上损坏率巨高，开头必须协商好，主要是发送端发一个
> 未来主要数据包大小，然后接收端看能否接受。虽然中间TX发的控制包一般都很小。

### 14.1 清掉的硬编码

| 位置 | v1 | v2 |
|---|---|---|
| `abi/spdb_memdump.h` | `kDataPayload = 8960`、`kMaxDataPayload` | 删除；`data_payload_for(l2)` 纯函数 |
| `utils/spdb_memdump.cpp` | `kDataBytes = md::kDataPayload` 用于切帧 / 重传定位 / meta 分片 | 全部改成 `run_ctx::data_bytes`（协商值） |
| `utils/spdb_memdump.cpp` | `probe.mtu = kMaxL2Payload`（发送端自说自话） | `probe.l2_payload = req->l2_propose`（调用方给） |
| 接收端 `reply_probe_ack` | `a->mtu = 9000`（无条件） | `min(probe.l2_payload, SIOCGIFMTU)` |
| 接收端 `a->burst = kDefaultBurst(16)` | 硬编码 | `min(probe.burst, rcvbuf 推出的上限)` |
| `r8169 dump mem` | 没有帧尺寸参数 | `l2_payload` **必填**，引擎无默认值 |

`kMaxL2Payload = 9000` 保留，但语义收窄为**协议上限**：只用于定静态缓冲
（`g_data[16][kFrameBytes]`），不参与任何一次实际组帧。

### 14.2 不再"回显不了"的语义

v1 的 `probe_ack.mtu` 是"我的能力"，发送端取 min 看似无害，但实际是
**接收端单方面降级**，而且发送端根本没读它。v2 要求两端都按同一条规则说话：
提议 → 接受（≤ 提议）→ 发送端按接受值切帧，并把协商结果打进日志：

```
memdump: negotiated l2=4000 data=3968 (165 segs/meta) burst=16 (proposed l2=4000)
negotiate: ask l2=4000 burst=16 | caps l2=9000 burst=1243 -> accept l2=4000 burst=16
```

### 14.3 回归

宿主闭环新增两个模式（`src/tests/Makefile`）：

| 模式 | 注入 | 断言 |
|---|---|---|
| `n` | 提议 4000，接收端只能 1500 | `prog.l2=1500 / data=1472`，线上最长帧 1514 |
| `r` | 接收端回 `l2_payload=0` | 返回 `no_space`，不自行挑尺寸继续发 |

所有模式都额外断言 `max_frame ≤ 协商值 + 14`（帧长只能来自协商）与
`prog.l2_payload / data_payload` 等于两端能力的交集。

### 14.4 还没验的

- **真机**：下一轮上机要同时看两侧日志 —— SUT 的 `negotiated l2=...` 与接收端
  的 `negotiate: ask ... -> accept ...`。两边数字不一致 = 有一侧没走协商。
- **E1 假设本身**（4000 是否能让 `nic_crc` 归零）未验；这一版只是把
  "能不能试 4000" 变成了一个命令行参数，而不是改常量重编。
- **panic 世界的提议值**：移植那一跳定死，并按 §7 的三世界纪律在 commit
  message 里记录所选值与理由。

