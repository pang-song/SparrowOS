# r8169 正式 RX：EtherType 分类 + 外部 sink 回调 draft

> 状态：**draft（接口草案）**。2026-12-02 设计方口径：
> 「参考 e1000e `device_v1.hpp` 的 RX 设计，ISR 里 5 种以太网类型由外部注册
> 回调函数处理；给 r8169 设计正式 RX ISR 与外部数据处理机制」。
>
> 2026-12-02 第二批（设计方追加口径）：**核心目标是造出一个兼容 e1000e /
> r8169 的纯虚类，作为未来 SpDB 操弄的接口**。本批已把 RX 视图 / 分类 /
> sink ops 提升到 `src/include/net/net_device.h` 的 `net::device` 纯虚接口，
> 两个驱动实现它，`spdb_rx` 改为设备无关。
>
> 落地状态见 §9：S0-a/b/c1/c2/d 已落地；只剩 S0-c3（实机三窗回归）
> 按原脚本跑一遍确认行为不变。
>
> 输入：
> - `src/include/arch/x86_64/core_hardwares/e1000e/device_v1.hpp`（正式 RX 参照）
> - `Docs/NIC_I219/e1000e_rx_formal_draft.md`（e1000e sink 注册的落地口径）
> - `Docs/r8169/rx_d2_draft.md`（D0/D1/D2 现状、r8169 与 e1000e 的硬差异）
> - `Docs/r8169/rx_delivery_draft.md`（TX=rendezvous / RX=publish-subscribe）
> - `Docs/kshell_v2/SPDB_NET_FRONTEND_DRAFT.md` §11 S0（r8169 RX 收口成 sink 模型）

---

## 0. 一句话

**驱动只做「硬件环 → 帧级校验 → 14 B 头分类 → 五类 sink 回调」；
协议缓冲、seq 对账、消费者阻塞全部属于注册进来的前端。**
D1 的槽环（设备内嵌、只认 0x88B5）是实验脚手架，S0 实现跳里整段删除，
职责搬进 `src/net/spdb/`（`spdb_rx`），驱动侧只剩分类与投递。

---

## 1. 分层与边界

```text
硬件 RX 环（256 × 16 KiB，online 分配，offline 释放）
        │  ISR：OWN 清 → 载荷屏障 → 帧级校验 → 去 FCS → 14 B 分类
        ▼
r8169_device_v1_t：5 个 sink 槽（arp / ipv4 / ipv6 / spdb / other）
        │  deliver(ctx, rx_frame_view_t)   ← ISR 上下文
        ▼
协议前端（ARP / IPv4 / IPv6 / SpDB / 兜底观察者）
        └─ SpDB：自己的槽环 + 单消费者阻塞 + 唤醒（spdb_rx）
```

驱动的边界（与 e1000e 逐条相同）：

- 认识 EtherType（含一层 VLAN 内层），**不认识任何协议载荷**；
- 不分配协议缓冲、不持有 `spdb_buff`、不做 seq 位图；
- 回调只负责「投递」，不负责「跑协议栈」；需要线程上下文的协议自己
  在回调里拷进自己的环，再唤醒自己的线程；
- 回调返回 `kRxSinkWoke` 时，ISR 把 `TOKEN_FLAG_MASK_TOKEN_SCHEDULE`
  并进返回值（与 TX 回收共用同一条调度出口）。

不做什么：

- 不恢复 RX 轮询兜底：正式 RX 只走中断（`rx_poll()` 仅保留为内核内诊断）；
- 不在驱动里解析 ARP / IP / TCP，也不为填满 5 个槽造空消费者；
- 不做多队列 / RSS；`RX128_INT_EN` 保持 Linux VER_40..52 的取值。

---

## 2. 接口

### 2.0 公共纯虚接口（`src/include/net/net_device.h`）

`net::device` 是 e1000e / r8169 / 未来驱动的唯一数据面契约，SpDB 只依赖它：

```cpp
namespace net {
struct rx_frame_view_t { const uint8_t* data; uint16_t len; uint16_t ethertype;
                         uint16_t vlan_tci; uint8_t flags; };
enum class rx_class_t : uint8_t { arp, ipv4, ipv6, spdb, other, count };
struct rx_sink_ops { uint32_t (*deliver)(void*, const rx_frame_view_t*);
                     void (*quiesce)(void*); };
struct frame_descriptor_t { phyaddr_t frame_base; uint16_t len; };

class device {
public:
    virtual const char* name() const = 0;
    virtual bool ready() const = 0;
    virtual bool station_mac(uint8_t out[6]) const = 0;
    virtual bool link_up() const = 0;
    virtual uint32_t link_speed_mbps() const = 0;
    virtual bool link_full_duplex() const = 0;

    virtual loc_code_t rx_start() = 0;
    virtual loc_code_t rx_stop() = 0;
    virtual bool rx_ready() const = 0;
    virtual loc_code_t rx_sink_register(rx_class_t, const rx_sink_ops*, void*) = 0;
    virtual loc_code_t rx_sink_unregister(rx_class_t) = 0;

    virtual loc_code_t send_frame_async(frame_descriptor_t*, uint16_t,
                                        uint64_t* out_token) = 0;
    virtual loc_code_t tx_wait_on(uint64_t token) = 0;
    virtual uint16_t tx_free_slots() = 0;
};
}
```

- **无虚析构**：驱动实例都是静态存储、永不 `delete`；虚析构会让 GCC
  生成 deleting destructor 并引用 `operator delete`，`-nostdlib` 下不可链接。
- 上电（`probe()` / `online(fw)`）不进接口：BDF、固件、PHY 属于装配层。
- 两驱动的 `mac_frame_descriptors_t` / `r8169_frame_descriptor_t` 改为
  `net::frame_descriptor_t` 的别名，既有调用点不用改；`link_state()` 等
  **返回驱动私有枚举**的访问器保留，接口另给 `link_up()` 等布尔/数值形式。

### 2.1 r8169 侧兼容壳（`namespace r8169_rx`）与历史名字

```cpp
namespace r8169_rx {   // 兼容壳：全部是 net:: 的别名
using rx_class_t      = net::rx_class_t;
using rx_frame_view_t = net::rx_frame_view_t;
using rx_sink_ops     = net::rx_sink_ops;
inline constexpr uint32_t kRxClassCount = net::kRxClassCount;
inline constexpr uint32_t kRxSinkWoke   = net::kRxSinkWoke;
}

loc_code_t r8169_rx_sink_register(r8169_rx::rx_class_t,
                                  const r8169_rx::rx_sink_ops*, void* ctx);
loc_code_t r8169_rx_sink_unregister(r8169_rx::rx_class_t);

// 设备对象
loc_code_t rx_start();
loc_code_t rx_stop();
uint32_t   rx_drain(bool* woke_out = nullptr);   // ISR 专用
```

### 2.2 历史名字怎么处理

- e1000e：类内 `using rx_class_t / rx_frame_view_t / rx_sink_ops =
  net::...;`，`e1000e_device_v1_t::rx_class_t::spdb` 等既有写法保持可用。
- r8169：`namespace r8169_rx` 变成 `net::` 别名的兼容壳；
  `r8169_rx::rx_class_t` / `kRxClassCount` 等既有写法保持可用。
- 两边的 `rx_sink_register` 自由函数都保留（单设备注册表），
  `net::device` 的虚函数只是同一张表的第二个入口。

### 2.3 注册纪律（与 e1000e 一致）

- **线程上下文，允许 RX 运行期注册/注销**：`deliver` 与注册/注销在同一把
  sink 锁内串行，**注销返回后保证没有在飞 `deliver` 还拿着这个 ctx**。
  前端必须先建好消费者再注册、先注销再释放 ctx（`online` 常开 RX，
  前端不可能等到 RX 停才挂上来）。
- 同一类别重复注册相同 `(ops, ctx)` 幂等成功，不同则失败；
  同一类别只允许一个 sink（单消费者）。要多消费者就在该 sink 的
  `deliver` 内部再分发，驱动不管。
- 未注册的类别只计 `rx_stats().unhandled[class]`，帧照常交还，不是错误。
- 注册表是 v1 单设备文件内全局表（与 e1000e 同口径）；将来多实例时
  迁进设备对象，接口不变。

### 2.4 回调纪律（ISR 上下文）

- 禁止分配、阻塞、睡眠、打印；允许取前端自己的叶锁、拷贝、推游标、
  取走一个 `task*`，**出锁后**再 `bq_flush_pending`。
- `f->data` 只在回调期间有效；回调返回后驱动立刻 `rx_rearm()` 交还
  描述符，下一帧可能覆盖同一块 DMA 缓冲。
- `deliver` 返回 `kRxSinkWoke` 必须**只在真的取到并唤醒了等待者**时置位；
  多报会让 ISR 无谓地请求调度，少报会让消费者多睡一轮（靠重判消化，
  但丢一次唤醒就是延迟）。

---

## 3. 帧级校验与分类（r8169 专属差异）

### 3.1 校验（L1 的边界，照 `rx_first_hop_draft.md §3.1.1`）

| 检查 | 依据 | 失败计入 | 是否投递 |
|---|---|---|---|
| `FirstFrag` 与 `LastFrag` 必须齐 | Linux `rtl8169_fragmented_frame()` | `fragmented` | 否 |
| `RxRES/RxCRC/RxRUNT/RxRWT` 必须为 0 | 描述符状态位 | `bad_frame` | 否 |
| `len_with_fcs >= 64` | 以太最小帧含 FCS | `runt` | 否 |
| `len_with_fcs <= 16383` | 缓冲/`RxMaxSize` 上界 | `oversize` | 否 |
| 其余 | — | — | **是** |

- 交付长度 = `len_with_fcs - 4`（r8169 描述符长度**含** 4 B FCS，
  这与 e1000e `SECRC=1` 后的口径不同）。
- **坏帧绝不进 sink**：SpDB 头可能完好、载荷已坏，交出去就是静默数据损坏。

### 3.2 分类（纯 14 B 头）

```
off = 12
outer = be16(frame[off])
if outer == 0x8100 || outer == 0x88A8:      // CPlusCmd.RxVlan=0 → tag 在帧内
    vlan_seen++; flags |= 1; vlan_tci = be16(frame[14]); off += 4
switch be16(frame[off]):
    0x0806 → arp      0x0800 → ipv4
    0x86DD → ipv6     0x88B5 → spdb
    default → other
```

- 只读 14 B（VLAN 时 18 B），不解析载荷、不做 ARP 应答、不看 IP 头。
- `other` 是兜底桶：允许注册一个观察者，但**默认没有消费者**，
  只计 `unhandled[other]`。
- 分类计数（`cls_*`）只数「通过帧级校验」的帧；VLAN 帧同时计入
  `cls_vlan_seen` **和**内层类别桶。

---

## 4. 生命周期

```text
online（现有 ①..⑨ 不变）
  ⑨ phase = tx_ready            // 先置阶段，rx_start 的前置检查依赖它
  ⑩ rx_start()
        rx_setup()              // 建环（逐块 16 KiB）
        → intr_mask_lock_ 内：intr_mask_armed_ |= rx_intr_mask
        → 写 IntrMask（msix_active_ 时）
        失败 → failed + 拆 TX 面（不留半上线）

offline
  ⓪ rx_stop()
        停 CmdRxEnb
        → 锁内摘 rx_intr_mask 并写 IntrMask（只按位清，不动 TX 位）
        → 有界等 isr_inflight_ 归零
        → 10 ms 等在飞 DMA
        → 逐 sink quiesce()      // 拆环之前叫醒消费者
        → rx_teardown()          // dump tally → 停接收 → 零化 RDSA → 释放
  ①..⑦ 现有中断/TX/环拆除顺序不变
```

- `phase_t::tx_ready` 的含义改为「TX + RX 全开」，**不新增 phase**，
  避免全仓状态机跟着漂（与 e1000e 同一取舍）。D1 过渡期 `rx_arm()` 在
  环已 ready 时只把槽环挂上去，不重复建环；`rx_disarm()` 只摘槽环，
  不拆 online 拥有的环。
- `rx_start()` 已 ready 时幂等 0；`rx_stop()` 从未 start 时幂等 0。
- 注册/注销是线程入口，允许在 `online()` 之后（RX 常开）进行；
  注销返回即保证没有在飞 `deliver`，所以前端可以安全释放自己的 ctx。

### 4.1 与 e1000e 的生命周期差异

e1000e 的 `rx_start` 接受缓冲尺寸（`RCTL.BSIZE` 多档），r8169 固定
`R8169_RX_BUF_SIZE = 16383`（`RxMaxSize = 16384`），所以 r8169 的
`rx_start()` **没有参数**，不造一个恒为常量的旋钮。

---

## 5. ISR 形状

现有 `on_interrupt()` 的 A2′ 纪律（读 `IntrStatus` → 关 `IntrMask` →
处理 → 按位 W1C → 锁内恢复当前掩码）**不改变**，只在其中加入 drain：

```text
on_interrupt:
  isr_inflight++
  st = IntrStatus;  st == 0 → spurious 返回
  IntrMask = 0                                  // A2′：先让中断线落下
  armed = intr_mask_armed_                      // 锁内读真值源
  rx_armed = armed & rx_intr_mask

  if (st & rx_armed):
      rx_irqs++; 溢出/RxErr 分别计数
      rx_drain(&woke)                           // 校验 → 分类 → 投递 → rearm
      woke → schedule = true
      ack |= st & rx_armed

  if (st & kTxIntrMask):  tx_reclaim_core(&woke) …
  if (st & LinkChg):      读 PHYstatus 翻 link …
  未处理位 → mask-on-fault（计数 + ack）

  IntrStatus = ack
  窗口探针（ack 后仍置位 → ack_window_events）
  IntrMask = intr_mask_armed_                   // 最后一条设备写
  isr_inflight--
  return schedule ? TOKEN_FLAG_MASK_TOKEN_SCHEDULE : 0
```

四条硬纪律：

1. **已 arm 的 RX 位绝不能进 unhandled**（否则第一次 RxOK 后 RX 中断被
   永久摘掉，e1000e R2a 踩过）；未 arm 的 RX 位必须算未处理（mask-on-fault），
   否则会反复投递。
2. `RxOK` 在 `RX128_INT_EN` 下不是「一帧一次」：**进了 ISR 但 drain 到 0 条
   是正常现象**，不计数为错误。
3. `rx_drain` 必须在 `IntrStatus` ack **之前**完成：投递是「已消费该事件」
   的一部分；先 ack 再投递会让「投递期间新到的帧」被当成已处理。
4. `rx_drain` **不改** `intr_mask_armed_`；它只读寄存器、只碰环。
   改掩码的唯一入口是 `rx_start/rx_stop` 与 ISR 出口（都持 `intr_mask_lock_`）。

### 5.1 ISR 内的工作量上界

`rx_drain` 扫到「队首 OWN=1」或整环（256 条）为止。环深是硬上界，
所以 ISR 最坏工作量有界；不做 NAPI 式预算/线程化 worker（v1 明确不做，
见 `rx_delivery_draft.md §5` 的备选方案）。64 B 线速下中断率的上限
只由 `RX128_INT_EN` 决定，若实测成灾，另立 A/B 变体立项，不混进本设计。

---

## 6. 计数与观测

`rx_stats_t` 在现有 D0/D1 字段上追加（本跳已进头文件）：

| 字段 | 含义 |
|---|---|
| `sink_delivered` | 成功交给某 sink 的帧数 |
| `sink_woke` | sink 报告唤醒了消费者的次数 |
| `unhandled[kRxClassCount]` | 无 sink 的类别计数（含 other） |

- `cls_dropped` 是 **D1 过渡字段**（「好帧但不是 0x88B5」），S0 落地后
  由 `unhandled[]` 取代并删除。
- 恒等式（实现跳的判据）：
  `frames == sink_delivered + Σunhandled + fragmented + bad_frame + runt + oversize`。
- 硬件锚仍是 `DTCCR` tally（`RxOk / RxEr / MissPkt / FAE`）：
  `rx_ok_delta ≈ 通过帧级校验的帧数`，`rx_errors` 与 `bad_frame` 同量级。
- `status` 增加一行 RX 摘要：`frames / bytes / 五类 / sink / unhandled /
  rx_irqs / overflow / rxerr`。前端（`spdb_rx`）的槽环计数由前端自己打。

---

## 7. 锁与上下文

| 锁 | 保护对象 | 持有者 | 锁序 |
|---|---|---|---|
| `intr_mask_lock_` | `intr_mask_armed_` + 一次 `IntrMask` 写 | ISR 出口 / `rx_start` / `rx_stop` / `isr_*` | 叶锁 |
| `g_rx_sink_lock`（文件内） | sink 表项 | 注册/注销 / ISR 取指针 | 叶锁，只拷指针 |
| `rx_slot_lock_`（过渡） | D1 槽环 | ISR / 作业线程 | 叶锁，S0 删除 |
| `TX_lock` | TX 游标/位图/token | 提交 / 回收 | `TX_lock > task_lock` |

- ISR 内顺序：`rx_drain`（可能取 sink 表锁 → 前端自己的锁，**出锁后**
  `bq_flush_pending`）→ 再取 `intr_mask_lock_` 写回掩码。**不同时持有**。
- `deliver` 内禁止反向调用驱动（`rx_stop` / `tx_*`）；前端与驱动之间
  只有 `deliver/quiesce` 两个入口。
- `bq_flush_pending` 只在锁外调用（内部取 `task_lock → sched_lock`）。

---

## 8. 与 e1000e 的差异表（照抄前必须看清）

| 维度 | e1000e | r8169 | 对本设计的影响 |
|---|---|---|---|
| 完成判据 | `DD` | `opts1.DescOwn == 0` | `rx_scan` 判据不同，接口不受影响 |
| 交还 | 推 `RDT` | 逐格重写 `opts1/opts2` | 投递完立刻 rearm；「投递/交还」解耦 |
| 长度口径 | `SECRC=1` 后不含 FCS | 描述符长度**含** 4 B FCS | 交付前 `len -= 4`，分类用 `len_l2` |
| 缓冲尺寸 | `BSIZE` 多档（旋钮） | 固定 16383 / `RxMaxSize=16384` | `rx_start()` 无参数 |
| 环尾 | `RDLEN` | `RingEnd` 位 | rearm 必须保留 eor |
| 中断应答 | `ICR` 读即清 + `IMS/IMC` | `IntrStatus` W1C + `IntrMask` | 依赖已落地的 A2′/`intr_mask_armed_` 单写者 |
| 中断频率语义 | 每帧/合并可调 | `RX128_INT_EN`：`RxOK` 非一帧一次 | ISR 允许 drain 0 条 |
| 硬件计数 | 直接读寄存器 | `DTCCR` tally DMA | 观测走 `tally_dump()` |

---

## 9. 落地拆分（每跳可编译）

| 跳 | 内容 | 自证 |
|---|---|---|
| **S0-a** | ✅ 本跳：`net::device` 纯虚接口 + `net/` 共享 view/class + 两驱动实现 + r8169 sink 分发 + `spdb_rx` 设备无关 | 所有相关 TU `-fsyntax-only` 通过 |
| **S0-b** | ✅ 并入 S0-a：`rx_scan` 先投 sink，未注册才回落 D1 槽环；`rx_start/rx_stop` 落地，`rx_arm/disarm` 改为复用它们 | `rx_d1/rx_d2` 仍走槽环路径，计数恒等式不变 |
| **S0-c1** | ✅ `online()` 末尾 `rx_start()`、`offline()` 开头 `rx_stop()`；`rx_arm/rx_disarm` 改为「只挂/只摘槽环」，D1 命令在常开 RX 下继续可用 | 编译 + TCG 通过 |
| **S0-c2** | ✅ 删除 `rx_arm/rx_disarm/rx_slot_*` 与槽环成员；`rx_d1/rx_d2` 改走 `spdb_rx`；注册改为运行期安全 | 编译 + TCG 通过 |
| **S0-c3** | ⬜ 待做：实机三窗回归（脚本与 tester 不变） | `rx_ok ≈ sink + unhandled`，D1/D2 判据不变 |
| **S0-d** | ✅ `status` 加 RX 摘要（sink/unhandled/irqs）；`Docs/LockDiscipline.md` 删槽环锁、补 sink 锁序 | 编译通过；TCG 零变化 |

拆分理由：S0-b 是「加投递、不改控制面」，S0-c 才动生命周期；两跳之间
可以跑 `rx_d1` 回归，证明 sink 化没有改变收帧结果。锁档案与代码同
commit 更新（宪法 §3.3）。

---

## 10. 待拍板

1. **视图/ops 的最终归属**：✅ 已定 —— `src/include/net/net_device.h`
   的 `net::` 类型 + `net::device` 纯虚接口；两驱动只留兼容别名。
2. **`other` 是否需要消费者**：默认不注册（只计数）；若 kshell 诊断要
   看「所有帧」，注册一个拷贝型观察者即可，不改驱动。
3. **64 B 线速下的中断率**：先照 Linux 配置（`RX128_INT_EN=1`）上机；
   若成灾，再立项 A/B，不在本设计里预留开关。
4. **多实例**：v1 单设备、注册表文件内全局；将来多张 r8169 时把表迁进
   设备对象，`r8169_rx_sink_register` 需要带设备参数 —— 届时改签名，
   不在现在预留空参数。`net::device` 的虚函数签名不变，SpDB 不受影响。

---

## 11. 落地记录（2026-12-02）

| 文件 | 内容 |
|---|---|
| `src/include/net/net_device.h` | 新增：`net::rx_class_t / rx_frame_view_t / rx_sink_ops / frame_descriptor_t` + `net::device` 纯虚接口（无虚析构） |
| `src/include/.../e1000e/device_v1.hpp` | 继承 `net::device`；RX 类型改为 `net::` 别名；`mac_frame_descriptors_t` 变成 `net::frame_descriptor_t` 别名；`rx_start()` 无参 override + `rx_start_with(buf_bytes)`；`rx_sink_register/unregister` override；补 `name/ready/link_*` |
| `src/arch/.../e1000e/device_v1_rx.cpp` | `rx_start` 拆分；成员 sink 注册入口委托自由函数 |
| `src/include/.../r8169/r8169_device_v1.hpp` | 继承 `net::device`；`namespace r8169_rx` 变别名壳；`r8169_frame_descriptor_t` 变别名；补 `rx_start/rx_stop/rx_sink_*/name/ready/link_*` |
| `src/arch/.../r8169/device_v1_rx.cpp` | sink 表 + 注册/注销 + `rx_scan` 投递（未注册回落 D1 槽环）+ `rx_start/rx_stop`；`rx_arm/rx_disarm` 改为复用它们（on line 常开时只挂/只摘槽环） |
| `src/arch/.../r8169/device_v1_lifecycle.cpp` | `online()` 末尾 `rx_start()`（失败回滚 TX/中断面）；`offline()` 开头 `rx_stop()`（在 `isr_teardown()` 之前） |
| `src/arch/.../e1000e/device_v1_rx.cpp` | 两驱动 `deliver` 移入 sink 锁内；删除“RX 停止才可注册”的 `g_rx_active` 门 |
| `src/arch/.../r8169/r8169_kshell_job.cpp` | `rx_d1/rx_d2` 改用 `spdb_rx_start/take/wait/stats/stop`；报告前 `rx_tally_snapshot()` |
| `src/arch/.../r8169/r8169_kshell_commands.cpp` | `status` 增 RX 摘要行 |
| `Docs/LockDiscipline.md` | 删 `rx_slot_lock_`，补 `g_rx_sink_lock` 与锁序 |
| `src/include/net/spdb/spdb_rx.h` / `spdb_rx.cpp` | `spdb_rx_start(net::device*, depth, stride)`；只依赖 `net::`，不再 include 具体设备头 |

**行为保持**：

- e1000e 的 `probe()` 仍在末尾 `rx_start()`，数据面判据不变；
  `rx_start_with(buf_bytes)` 保留 D0 的缓冲尺寸自变量。
- r8169 的 `online()` 已收编 `rx_start()`、`offline()` 已收编 `rx_stop()`
  （S0-c1），与 e1000e 的状态机顺序一致：先置 `tx_ready`，再 `rx_start()`；
  offline 先 `rx_stop()`，再 `isr_teardown()` / `tx_teardown()`。
- `rx_d1/rx_d2` 继续用槽环：`online` 已开 RX 时 `rx_arm()` 只挂槽环，
  `rx_disarm()` 只摘槽环并补一次 tally 快照（否则 D1 报告的前后差为 0），
  计数恒等式不变。
- 未注册 sink 的类别：正式路径计 `unhandled[class]`；D1 过渡期同时
  维持 `cls_dropped`（仅在槽环 ready 时），保证旧判据可读。
