# e1000e RX 正式化 — 协议 sink 注册 / online 常开 draft

> 状态：**草案（draft）**。2026-12-01 设计方拍板方向；实现期间随时可改。
>
> 输入：
> - `e1000e_rx_stream_draft.md`（RX 环 / 分类 / 槽环的原始设计）
> - `e1000e_rx_d1_draft.md`、`e1000e_rx_d2_draft.md`（ISR 拷贝 + 单消费者阻塞）
> - 设计方 2026-12-01 口径：
>   1. `online` 时 `rx_arm`，RX 常开；
>   2. 裁掉 D1 实验位图，`rx_arm` 不再接受 `limit/expected_len`；
>   3. 驱动不再硬编码 `spdb_buff`，改为外部注册四类回调
>      （ARP / IPv4 / IPv6 / SpDB）；
>   4. 回调全部在 **ISR 中断上下文**执行；
>   5. 删除 kshell `rx / rx_d1 / rx_d2 / rxbad / tx / txhold / burst`，
>      保留 `hello`；
>   6. SpDB 前端落在 `src/net/spdb/`；
>   7. `phymod/phywr` 用编译宏控制是否进命令表，默认不定义。

---

## 0. 一句话

**驱动只做「硬件环 → 帧校验 → EtherType 分类 → 四个 sink 回调」；
协议缓冲、SpDB 槽环、单消费者等待全部属于前端。**
D2 已经踩出来的「ISR 入槽 + 取走等待者 + 出锁唤醒」原样搬到 SpDB 前端，
不再以测试代码的形状留在设备对象里。

---

## 1. 分层

```text
RX 描述符环（256 × 16K，online 分配，offline 释放）
        │  ISR：DD → 屏障 → 校验 → 分类 → 交还
        ▼
e1000e_device_v1_t：4 个 sink 槽
        │  deliver(ctx, frame_view)   ← ISR 上下文
        ▼
协议前端（ARP / IPv4 / IPv6 / SpDB）
        └─ SpDB：自己的槽环 + 单消费者阻塞 + 唤醒
```

驱动的边界：

- 认识 EtherType（含一层 VLAN 内层），不认识任何协议载荷；
- 不分配协议缓冲，不持有 `spdb_buff`，不做 seq 位图；
- 回调只负责「投递」，不负责「跑协议栈」；需要进程上下文的协议
  自己在回调里拷进自己的环，再唤醒自己的线程；
- 回调返回 `kRxSinkWoke` 时，ISR 把 `TOKEN_FLAG_MASK_TOKEN_SCHEDULE`
  并进返回值（与 TXDW 回收共用同一条调度出口）。

---

## 2. 驱动接口

```cpp
enum class rx_class_t : uint8_t { arp = 0, ipv4, ipv6, spdb, other };

struct rx_frame_view_t {
    const uint8_t* data;      // 14 B 以太头起；回调返回后失效
    uint16_t len;             // 不含 FCS
    uint16_t ethertype;       // VLAN 已剥到内层
    uint16_t vlan_tci;        // 有标签时有效
    uint8_t  flags;           // bit0 = 有 VLAN
};

struct rx_sink_ops {
    uint32_t (*deliver)(void* ctx, const rx_frame_view_t* f);
    void     (*quiesce)(void* ctx);   // rx_stop 时叫醒前端等待者
};

loc_code_t rx_sink_register(rx_class_t c, const rx_sink_ops* ops, void* ctx);
loc_code_t rx_sink_unregister(rx_class_t c);

loc_code_t rx_start(uint32_t buf_bytes);
loc_code_t rx_stop();
```

纪律：

- **注册/注销允许 RX 运行期进行**（2026-12-02 修订，原为“只允许 RX 停止时”）：
  `deliver` 与注册/注销在同一个 sink 锁内串行，注销返回后保证没有在飞
  `deliver` 还拿着该 ctx。前端仍建议静态生命周期；ctx 的释放必须在
  注销之后。
- 未注册的类别只计 `unhandled[class]`，帧照常交还，不是错误。
- 同一类别只允许一个 sink（单消费者），重复注册不同 ops 返回失败；
  相同 ops/ctx 重复注册幂等成功。
- `deliver` 内**禁止**分配、阻塞、打印、睡眠；允许取前端自己的叶锁、
  拷贝、推游标、取走一个 `task*`，出锁后 `bq_flush_pending`。
- `rx_frame_view_t::data` 只在回调期间有效；要留存必须自己拷。

---

## 3. 生命周期

```text
probe:
  … phy_bringup → rx_addrs_setup → tx_setup → isr_setup
  → phase = tx_ready
  → rx_start(16384)
      失败：phase = failed → isr_teardown → tx_teardown（不留半上线）

offline:
  rx_stop()            // RCTL.EN=0 → 摘 RX IMS 位 → 等 in-flight
                       // → sinks.quiesce() → 槽环/环释放
  → isr_teardown()
  → tx_teardown()
```

`phase_t::tx_ready` 的含义改为「TX + RX 全开」，不新增 phase，避免全仓
状态机跟着漂。RX 环在 online 分配、offline 释放，不再按测试窗口反复
arm/disarm。

---

## 4. SpDB 前端（`src/net/spdb/`）

```cpp
struct spdb_rx_ring {
    uint8_t*  buf;        // depth × stride
    uint16_t* len;        // 每槽长度
    uint32_t  depth, stride;
    uint64_t  head, tail;
    uint64_t  enqueued, consumed, dropped, oversize;
    uint64_t  wait_calls, wait_wakes, wake_calls, wake_safety;
    task*     consumer;
    spinlock_cpp_t lock;
};

loc_code_t spdb_rx_start(uint32_t depth, uint32_t stride);
loc_code_t spdb_rx_stop();
bool spdb_rx_take(uint8_t* dst, uint32_t cap, uint32_t* len_out);
void spdb_rx_wait();
```

- `deliver`：锁内判满 → 拷贝 → `head++` → 取走 `consumer`（一次 drain
  只取一次）→ 出锁 `bq_flush_pending`；返回 `kRxSinkWoke` 当且仅当
  真的取到了等待者。
- `quiesce`：`rx_stop` 时取走 `consumer` 并唤醒，防止消费者永远等一个
  已经摘掉的环。
- 深度/步长由前端调用方给，驱动不再出现 `rx_slot_depth/stride`。
- D1 实验位图**不进本模块**：它是测试消费者的对账工具，随命令一起删除。

---

## 5. kshell 命令面

| 删除 | 保留 |
|---|---|
| `rx`、`rx_d1`、`rx_d2`、`rxbad` | `online`、`offline` |
| `tx`、`txhold`、`burst` | `hello`（唯一数据面探针） |
| 对应 job kind 与源文件 | `status`、`jobs`、`regs` |
| `rx_slot:` 状态行 | `phy`、`phyrd`、`nvm`、`emird` |
| — | `phywr`、`phymod`：仅当定义 `E1000E_ENABLE_PHY_WRITE_CMDS` 时进表 |

`status` 增加驱动级 RX 摘要（frames / bytes / 四类 / unhandled /
`mpc_delta` / `rnbc_delta`）。SpDB 槽环计数由 SpDB 前端自己打。

---

## 6. 计数与诊断

驱动保留：

- `rx_stats_t`：`polls`（删除）、`frames/bytes/non_eop/bad_frame/runt/
  oversize/len_saturated`、`cls_*`（分类计数）、`sink_delivered`、
  `sink_woke`、`unhandled[5]`；
- 硬件 delta：`GPRC/MPC/RNBC/CRCERRS/...`，仍在 status 里做前后差；
- 不做逐帧日志，不做 seq 位图。

---

## 7. 非目标

- 不把 r8169 的 L2 ring + 多订阅者线程搬进 e1000e；将来若需要多消费者，
  把 L2 ring 作为**某个 sink 的内部实现**，不改驱动核心。
- 不在驱动里解析 ARP / IP / TCP。
- 不为了填满四个回调造空消费者；没人注册就计 `unhandled`。
- 不恢复 RX 轮询兜底；正式 RX 只走中断。

---

## 8. 迁移顺序（每跳可编译）

1. 驱动：sink 注册表 + ISR 分发（旧槽环暂留，SpDB 未注册时走旧路）。
2. SpDB：槽环/等待者迁到 `src/net/spdb/`，注册 sink；D1/D2 命令改用它。
3. online：`rx_start/rx_stop` 常开；删位图 / `limit` / `expected_len`。
4. kshell：删测试命令、job kind、源文件；`phywr/phymod` 加宏门。

---

## 9. 落地记录（2026-12-01）

| commit | 内容 |
|---|---|
| `400a9e7` | sink 注册表 + ISR 分发；`rx_disarm` 调 sink `quiesce`；status 增 rx 摘要 |
| `fca4042` | `src/net/spdb/` 落地；D1/D2 命令改用 SpDB 槽环；seq 位图移到命令层 |
| `57b7107` | `online` 内 `rx_start` 常开；删位图/limit/取样/`rx/rx_d1/rx_d2/rxbad` |
| 本 commit | 删 `tx/txhold/burst`；`phywr/phymod` 宏门（默认关） |

KVM（`-smp 4`）自证：

- `rx_d2` 1000×1514：`received=1000`、`wait_blocks==wait_wakes=477`、
  驱动 `sink=1000 woke=477`，旧 `rx_slot` 全 0；无 panic。
- 正式版 `online` 后 `status` 显示 `rx: state=ready`；
  `online→offline→online` 三次均 `rc=0`；`hello` DD 成功。
- 默认命令表已无 `tx/txhold/burst/phywr/phymod`；
  宏打开时构建通过，命令表恢复 `phywr/phymod`。

SpDB 前端当前是「已编译、可 attach」的库：未来 `kshell_v2` 的
`SPDB_NET` 前端或协议栈调用 `spdb_rx_start()` 后才注册 sink；未 attach
时驱动把 0x88B5 计进 `unhandled[spdb]`，不崩、不误投。
