# e1000e RX 接收环 / SpDB 槽环 / 协商式 RX 压测 — draft

> 状态：**草案（draft）**。设计方 2026-11-29 拍板的方向；未过编译、未上机，随时可改。
> 2026-11-29 实机 D0b 暴露 §9.2（D0b1：PHY 平台配置），优先级临插在 R1 之前。
> 契约来源（寄存器/位/描述符）：Linux `e1000e` 7.3.5
> （`/mnt/huge_data/custom-kernel/linux-vfio/src/linux-7.3.5/drivers/net/ethernet/intel/e1000e/`）
> 与仓内 `src/include/arch/x86_64/core_hardwares/e1000e/{csr_bits,desc,csr}.hpp`。
> 机器事实、寄存器原始采样、抓包与日志路径只落 `real_mechain_test` 仓。
> 关联：`e1000e_kernel_lifecycle_scope_draft.md`（phase/ISR inflight）、
> `e1000e_i219_jumbo_draft.md`（PCH 巨帧 workaround）、
> `Docs/r8169/rx_delivery_draft.md`（RX 公开/订阅处分，本文在其上落地）、
> `Docs/ravenfs/spdb_memdump_draft.md`（SpDB 12 B 头形状）。

---

## 0. 设计方裁定（2026-11-29）

1. **16K 单描述符**：`RCTL.BSEX=1, BSIZE=SZ_16384`，一帧一描述符，不做 EOP 多描述符拼装。
2. **RX ISR**：硬件搬来什么就以 MAC 帧为准；按 EtherType 计数
   （ARP / IPv4 / IPv6 / SpDB / 其它）。ARP、IPv4、IPv6 **没有消费者，直接丢**；
   SpDB 帧转进专用槽环。
3. **槽环**：自旋锁保护、单生产者（ISR）/ 单消费者（外部线程）SPSC；
   两个游标都是 u64；只带一个 `task*` 表示单消费者；ISR 有唤醒该消费者的职责。
   消费不及时丢包必须计数。
4. **不给 kshell 加 arm 命令**：测试线程自己 `arm rx → TX send → rx observe → disarm rx`。
5. **时间戳先不打**；先做位图。
6. **RX 描述符环 256**；**SpDB 槽环测试期 1024 槽**（后期按实测收缩）。
7. **帧 id 从 0 到 `id_limit-1`，期望数 = `id_limit`，位图按 `id_limit` 定尺寸**。
   压测可能十万帧以上，位图必须**动态申请/归还**。
8. **RX 只在测试窗口内 arm**：ARP/IPv4/IPv6 计数是**本次测试周期**的增量，
   不是生命周期计数。RX 稳定性/可靠性测过之后才谈常开。
9. **`rxtest start` 显式给对端 MAC**（不做 ARM 握手）。
10. **`stream = 5` 只是 test-local**：不占正式流号，不进 `spdb_roadmap`。
    理由：过早设计——压测协议还没被实验证实稳定，先不冻结线上格式。
11. **`rx_end` 必发**。理由：SUT 无法区分「最后一帧丢了」与「tester 还没发完」；
    没有 `rx_end` 就只能等满 deadline，而且拿不到 tester 自报的 `sent`。
    本轮**假设 `rx_end` 自身不会丢**（它丢了 → 退化成超时判据，报告里标 `end_missing`）。
12. **先 D0 再 D1**：在写阻塞/非阻塞的 tester 线程之前，先用最裸的路径确认
    `SZ_16384` 在 I219 上真能工作（见 §9）。这是纸面能力，不能用后面的
    槽环/位图/命令面掩盖它。
13. **调度器「每任务时间片」暂不做**：除非实验矩阵暴露出「20 ms 唤醒粒度」
    真的污染了判据，否则不为 RX 改调度器。D1 按紧轮询落地（§7.1）。

---

## 1. 硬件口径

### 1.1 `RCTL` 目标值

| 位 | 值 | 理由 |
|---|---|---|
| `EN` | 测试窗口内 1，其余 0 | 裁定 8 |
| `LPE` | 1 | 允许 > 1518 B |
| `BSEX` + `BSIZE` | 1 + `SZ_16384` | 16K 单描述符；没有 9K 档（见 §1.2） |
| `BAM` | 1 | 广播兜底 |
| `UPE/MPE` | 0 | 不做混杂 |
| `SBP` | 0 | 坏帧不要（错误由描述符位兜底） |
| `DPF/PMCF` | 0 | — |
| `VFE/CFIEN` | 0 | **VLAN tag 保留在帧内**，分类器自己做偏移（§5.2） |
| `SECRC` | **1** | PCH 巨帧硬要求；见 §1.3 |
| `DTYP_PS` | 0 | 扩展描述符，不做 packet split |
| `RDMTS` | `RDMTS_HALF` | 与 `RXDMT0` 配套 |

另：`RFCTL.EXTEN=1`（扩展状态位）；`RXCSUM=0`（不解析 IP，不要校验和卸载）；
`RDTR=0`、`RADV=0`（Linux 注释：`RDTR` 非 0 有挂死风险）。

### 1.2 为什么是 16K 而不是 9K

`csr_bits.hpp:141-149` 的全部编码：

| BSEX | 可选尺寸 |
|---|---|
| 0 | 2K / 1K / 512 / 256 |
| 1 | 16K / 8K / 4K |

**没有 9216。** Linux 巨帧走的是 `4096 + EOP 链`（`netdev.c:3105-3121`、
`e1000_clean_jumbo_rx_irq` `netdev.c:1526`），一帧跨 3 个描述符。
本驱动选 16K 单描述符，代价是每帧浪费约 7 KB、整环 4 MiB；
收益是 ISR 里不用追链，一帧一描述符一槽。

> 已知风险：`SZ_16384` 在 I219 上是 Linux **从不实际走到**的编码
> （`rx_buffer_len` 只到 4096）。这是纸面能力，第一刀必须实测；
> 若不工作，回退 `4K + EOP 链`（届时 ISR 过滤/拷贝要重新评估，§3）。

### 1.3 PCH 巨帧的 RX 三笔（当前 TX-only 没做）

`e1000e_lv_jumbo_workaround_ich8lan` 的 enable 分支（`ich8lan.c:2705`）里，
除 TX 的 KMRN/PHY 那几笔外，还有三笔只影响收包，**必须和开 RX 同一 commit 落**：

1. `RCTL.SECRC=1`（`ich8lan.c:2752-2754`）。Linux `e1000_change_mtu` 明确：
   pch2lan 及以上、MTU>1500 且没开 CRC stripping → 直接 `-EINVAL`（`netdev.c:6067`）。
2. `FFLT_DBG` 巨帧位：`&= ~BIT(14); |= (7 << 15)`（`ich8lan.c:2747-2750`）。
3. **RAR/RAICC → PHY**：逐条 RAR 写 `PCH_RAICC(i)`，再
   `e1000_copy_rx_addrs_to_phy_ich8lan()`（`ich8lan.c:2725-2744`）。
   PHY 侧有独立的地址过滤，不灌进去可能出现「小帧能收、9K 单播收不到」。

### 1.4 PBA

巨帧 RX 的下限（Linux `e1000e_reset`，`netdev.c:4022-4024`）：
`min_rx_space = ALIGN(max_frame_size, 1024) >> 10 = 9 KB`。
实机 14 KB、QEMU 26 KB 都满足，**不需要改 PBA**。

注意总量：I219 的 32 KB 里 TX 巨帧要 18 KB、RX 要 9 KB = 27 KB，
两边同时打满时余量很小。压测必须读 `MPC` / `RNBC`（§5.4），
否则 FIFO 溢出会被误判成驱动丢帧。

### 1.5 描述符与长度口径

- `union rx_extended`（16 B）：`wb.upper.status_error` / `wb.upper.length` / `wb.upper.vlan`。
- 状态位在 `status_error` 低 8 位（`rxd_stat::DD/EOP/...`），
  扩展错误位在 dword 高位（`bits::rx_ext_staterr::*`，
  掩码 `RXDEXT_ERR_FRAME_ERR_MASK`）。
- **开 SECRC 后 `length` 不含 FCS**。全仓统一口径：
  `len` = L2 长度（不含 FCS），与 TX 侧 `kBurstMaxLen = 9014` 一致。

---

## 2. 两个环

### 2.1 RX 描述符环（DMA，256 × 16K）

- 描述符 256 × 16 B = 4 KiB，128 B 对齐；缓冲 256 × 16K = 4 MiB。
- **生命周期**：`online` 时一次分配，整段持有；**不随单次测试分配/释放**。
- **拷贝模型**：ISR 把帧拷进槽环，描述符立刻交还；因此
  **`buffer_addr` 在测试期内恒定**——arm 时写一次，之后只动 `RDT`。
- `RDT` 口径：`RDT = 最后交还的描述符下标`（Linux 同口径，环里恒留 1 个不改动槽）。
  初次填满 0..255 后 `RDT = 255`。
- 缓冲地址**不要求**跨描述符物理连续，只要求每个 16K 块自身连续。
- 4 MiB 一次性分配按 `FreePagesAllocator` 走（H4 已证 2.2 MiB burst 块可拿；
  视碎片情况可能吃 order 11/12）。

### 2.2 SpDB 槽环（CPU 内存，1024 槽）

```cpp
struct spdb_slot_ring {
    uint8_t*  base;          // FPA 物理页 → PHYACC_VA
    uint32_t  stride;        // 本测试的槽步长 = 协商 len（§6）
    uint32_t  depth;         // 1024
    uint64_t  head;          // 生产者（ISR）游标
    uint64_t  tail;          // 消费者游标
    task*     consumer;      // 单消费者；null = 无人消费（D1 恒 null）
    uint64_t  dropped;       // 环满丢帧计数
    uint64_t  oversize;      // 帧长 > stride
    spinlock_cpp_t lock;
};
```

- **stride 跟随协商的 `len`**，不固定 9014：
  `len=64 → 64 KiB`、`len=1514 → 1.5 MiB`、`len=9014 → 8.8 MiB`。
  理由不是省内存，而是让 16 MiB 级连续块只出现在 9K 用例里。
  分配失败**当测试失败上报**，不允许退化成小环。
- 每槽 `u16 len + 数据`（len 单独存，拷贝只拷 `len` 字节）。
- 生产者（ISR）：槽满 → 丢**最新** + `dropped++`；**但描述符照常交还**。
- 消费者：`tail != head` 即有待收；按槽顺序消费。
- 消费者注册/注销在锁内做；注销时清 `consumer` 并 bump 一次发布游标，
  防止 ISR 唤醒已退出的任务。
- 该环是 CPU 内存，不需要物理连续以外的任何特性；也不被 DMA 触碰。

### 2.3 锁纪律（先写在这里，落地同步 `Docs/LockDiscipline.md`）

- **ISR 与消费者共同使用 `spdb_slot_ring::lock`**；
  消费者线程必须用**关中断版** guard（宪法 §3.3：先关中断再上锁）。
- 锁内只搬：写槽、游标、计数、取走 `task*`；
  **`bq_flush_pending()` 必须出锁后调**（`bq_system.h` 头注）。
- 该锁与 `TX_lock` 不嵌套；`RCTL`/`IMS` 的读改写不在这把锁里做（见 §4）。

---

## 3. ISR 顺序

单 MSI 向量、`ICR` 一次读即应答，所以 **ICR 只读一次**，所有原因在这一轮处理完。

```
ISR:
  irq_inflight++                              // 现有 isr_inflight_
  icr = read(ICR)                             // 一次读 = 应答 + 取原因
  if (icr & TXDW)  → 现有 TX 回收路径
  if (icr & (RXT0|RXDMT0)) → rx_drain()
  // 其它位：只计数并 IMC 摘除；但 RX 位不得进「永久摘除」集合（§4.2）
  出口：IMS = 当前 mask（不是常量）
  irq_inflight--
```

### 3.1 `rx_drain()`

```
for (i = next_to_clean; ; i = next(i)) {
    d = &ring[i];
    if (!(d.wb.upper.status_error & DD)) break;
    dma_rmb();                                // 先屏障，再读 status/length/数据
    len = d.wb.upper.length;
    st  = d.wb.upper.status_error;

    if (!(st & EOP))            { non_eop++; discarding=true; continue; }
    if (st & FRAME_ERR_MASK)    { bad_frame++; continue; }
    if (len < 60)               { runt++;    continue; }
    if (len > kMaxL2)           { oversize++; continue; }

    classify(frame)             // §5：ARP/IPv4/IPv6/SpDB/other/vlan
    // SpDB 且 len <= stride：lock → 写槽 → head++ → 取走 consumer → unlock
    //                     → bq_flush_pending
    // 否则：分类计数 + dropped/oversize，不进槽环
}
next_to_clean = i;
write(RDT, last_freed_index(i));              // 只动尾指针，地址不变
```

硬规矩：

1. `dma_rmb()` 之后再读 `length` / `status_error` / 数据。
2. **坏帧绝不进槽环**：SpDB 头可能完好、载荷已坏，转发出去就是静默数据损坏。
3. `!EOP` 只可能是配置错或帧 > 16K；进 `discarding` 态并计数，
   直到下一条 `EOP` 才恢复（Linux `FLAG2_IS_DISCARDING` 同构）。
4. **交还和丢弃解耦**：槽环满只跳过拷贝，`RDT` 照常前进；
   否则硬件耗尽描述符后整条 RX 停摆（现象是全丢，不是丢几帧）。
5. 一次中断可能完成多帧；循环扫到 `DD` 清为止，不假设一中断一帧。

### 3.2 唤醒（D1 / D2 分界）

- **D1（先做）**：ISR 只入环计数，不唤醒。`consumer` 恒 null。
  测试线程在观测窗口内**紧轮询**槽环（理由见 §7.1）。
- **D2（后做）**：`consumer` 非空时，锁内取走 `task*`、出锁
  `bq_flush_pending()`；消费者用 `block_if_equal_slot(&lock, &consumer,
  &head, tail, wait_other)`。
- 两种模型下槽环的写路径完全一致，D2 只是多一次唤醒。

---

## 4. arm / disarm 时序

由测试线程独占执行；kshell 命令层不暴露 arm。

### 4.1 arm

```
1. 分配槽环 + 位图（失败 → 测试失败）
2. lock: ring->stride/depth/head=tail=0/dropped=0；发布 ring 指针
3. 快照 e1000e 统计（GPRC/MPC/CRCERRS/RUC/ROC/RNBC）
4. RCTL &= ~EN
5. RDBAL/RDBAH/RDLEN；RDH=0
6. 填 256 个 buffer_addr（恒定，之后不再改）
7. RDT = 255
8. RCTL |= EN（接 §1.1 的位）
9. lock: mask |= (RXT0|RXDMT0)；write(IMS, mask)
```

### 4.2 `IMS` 是单写者，这一点必须先改

现状：ISR 出口**无条件** `write(IMS, ims_armed_)`（`device_v1.cpp:1552-1555`），
而 `ims_armed_` 是常量 `TXDW`（:1468）。若测试线程用 `IMC=RXT0` 去 disarm、
而此刻 ISR 正在飞行，ISR 出口会把 `RXT0` 写回去 → **ring 已释放后 RX 中断重新打开**
→ 下一帧 UAF。

修法：

- `ims_armed_` 变成**唯一真值源**，arm/disarm 在锁内改它；
- ISR 出口只写当前值；
- 现有「未处理位永久 `IMC` 摘除」（`device_v1.cpp:1540-1545`）的
  可摘集合必须排除 RX 位：`handled = TXDW | (armed ? RXT0|RXDMT0 : 0)`，
  只有 `icr & ~handled` 才摘。QEMU 的 `TXQE(0x2)` 仍按预期摘。

### 4.3 disarm

```
1. RCTL &= ~EN                            // 先停新 DMA
2. lock: mask &= ~(RXT0|RXDMT0)；写回
3. write(IMC, RXT0|RXDMT0)                // 按位清，不动 TXDW
4. 等 isr_inflight_ == 0（有界）           // device_v1.cpp:1509 现成
5. 等 10 ms（Linux e1000e_down 口径，给在飞 DMA 落地）
6. lock: 清 ring 指针与 consumer；bump 发布游标
7. 快照统计，算 delta → 写报告
8. free 槽环 + 位图
```

---

## 5. 分类与计数

### 5.1 只读 L2 头

分类是**纯 14 B 头函数**：不解析 payload、不做 ARP 应答、不看 IP 头。
未知 EtherType 一律进 `other`。这条边界守住，驱动才不会长成协议栈。

### 5.2 VLAN

`RCTL.VFE=0` ⇒ tag 留在帧内：offset 12 是 `0x8100`，真实 EtherType 在 offset 16。
分类器显式处理，否则带 tag 的 SpDB 会被算成 `other`。
v0 约定 tester 不打 tag，但 `vlan_seen` 计数器必须有。

### 5.3 计数桶

| 桶 | 位置 | 说明 |
|---|---|---|
| `arp / ipv4 / ipv6 / other / vlan_seen` | ISR 全局计数 | 每次 arm→disarm 一个周期 |
| `bad_frame / runt / oversize / non_eop` | ISR 全局计数 | 帧级丢弃原因 |
| `ring_dropped` | 槽环 | 消费者不及时 |
| `oversize_for_slot` | 槽环 | 帧长 > stride |
| `spdb_other_op` | 消费者 | 非本次测试的 op/stream |

全局计数单写者（ISR），消费者用 `__atomic_load_n(relaxed)` 取快照。

### 5.4 硬件统计 delta（压测必须取）

| 寄存器 | 含义 | 用途 |
|---|---|---|
| `GPRC` | 好帧接收计数 | MAC 到底收了多少 |
| `MPC` | missed packets | RX FIFO 溢出 |
| `RNBC` | rx no buffers | 描述符环耗尽 |
| `CRCERRS` / `RUC` / `ROC` | CRC / undersize / oversize | 线上坏帧 |

判读规则（H3.1 踩过的归因坑）：

- `missing > 0` 且所有软/硬桶 delta 全 0 → **才**指向驱动；
- `MPC > 0` → FIFO 溢出，调 PBA 或降速；
- `GPRC < tester_sent` → 线上或对端发送侧问题。

---

## 6. 协商协议（test-local）

复用 SpDB 的 12 B 头形状（`spdb_memdump_draft.md` §2），
`stream = 5`，**仅为 test-local 占用**（裁定 10）：不进正式流号表、不改
`spdb_roadmap`；将来若要转正，另开一版协商。
全部字段小端。

```
hdr: magic('S') version stream(=5) op flags hdr_bytes session   // 12 B
```

| op | 方向 | 载荷 | 说明 |
|---|---|---|---|
| `rx_req = 1` | SUT → tester | `len:u16, id_limit:u32, session:u32` | 宣告参数 |
| `rx_data = 2` | tester → SUT | `seq:u32` + padding | 每条都补齐到 `len` |
| `rx_end = 3` | tester → SUT | `sent:u32, last_seq:u32` | **必发**，收尾对账 |

线序（SUT 必须先 arm 再发 REQ，否则 tester 收到 REQ 立刻开炮，
前几帧落在 `EN=0` 窗口里）：

```
SUT: arm rx（§4.1）
SUT: 发 rx_req{len, id_limit}
tester: 按 id = 0..id_limit-1 连发 rx_data
tester: 发 rx_end{sent, last_seq}
SUT: 收满 / 收到 rx_end / 超时 → disarm
```

`len` 取值范围 `[60, 9014]`（含 14 B 以太头，不含 FCS）。
`rx_data` 的 seq 就是 id；`id >= id_limit` 记 `out_of_range`，不索引位图。

### 6.1 `rx_end` 为什么不能省（裁定 11）

缺号归因的两种解释在 SUT 侧**不可区分**：

| 现象 | 含义 A | 含义 B |
|---|---|---|
| 位图缺 3 个 id，之后再无帧 | tester 发的这 3 帧在线上/驱动里丢了 | tester 卡住了，根本没发完 |

没有 `rx_end`，只能等 deadline；deadline 一到还是要判「缺号」，但**缺号数的分母
（tester 到底发了多少）未知**，压测结果就只能写「SUT 少收了 N 帧」，
无法断言 `GPRC`/`sent` 的差口在哪一段。

有了 `rx_end{sent, last_seq}`：

- 收到 `rx_end` → 立刻 disarm，不必等满 deadline（压测时长从分钟级降到秒级）；
- `sent` = tester 自报发出数；`last_seq` = 它发到的最后一个 id；
- 三方对账：`sent` vs `GPRC delta` vs `popcount(bitmap)`。
  - `sent < GPRC` → tester 少发或 SUT 收到重复/越界；
  - `sent > GPRC` → 线上丢了（MAC 之前），或对端发送队列丢；
  - `GPRC > received` → 驱动/槽环丢（再拆 `MPC/RNBC/ring_dropped`）。

**本轮假设 `rx_end` 不会丢**（与数据帧不同，它只有一条，且发在数据流之后）。
若 `rx_end` 也丢：连接超时路径，报告 `end_missing = 1`，`tester_sent` 记为未知，
完成判定回退到 `received == id_limit || deadline`。

---

## 7. 测试线程与命令面

### 7.1 观测窗口必须紧轮询

`sched()` 每次切换重挂心跳闹钟 **20 ms**（`per_processor_scheduler.cpp:468`），
且闹钟处理体是空桩（`lapic.cpp:75-78`）；`kthread_sleep` 的唤醒来自
`next_task_with_routine()` 里的 `sleep_tasks_wake()`，空闲路径是
`common_idle: sti; hlt; yield`（`yield.asm:149-155`）。即
**`kthread_sleep(500)` 实际是「下一次调度事件，最坏 20 ms」**。

20 ms 在 1 Gbps 下能积压：9K ≈ 278 帧（1024 槽够）、1514 ≈ 1653 帧（不够）、
64 B ≈ 3 万帧（远远不够）。所以：

- **观测窗口内测试线程紧轮询**：drain → 每 4096 次查 deadline →
  每 8192 帧 `kthread_yield()`；空转用 `pause`。1024 槽这时才只是缓冲。
- kshell 的 `rxtest status` 仍可用 sleep 轮询（20 ms 粒度对交互无影响）。

### 7.2 生命周期

照 `rfs_kshell/rfs_trimmed_dump.cpp` 的 `dump_start / dump_reap_if_finished /
dump_stop` 模板（`zombie_observe` → `release_kthread`）：

```
rxtest start <len> <id_limit> <tester_mac>
  kshell: 先 reap 上一轮 → 起测试线程 → 立即返回 tid
  thread: arm → 发 rx_req → 紧轮询观测 → 收满/超时/rx_end → disarm
          → 算报告 → free → kthread_exit(zombie)
rxtest status   读 report（线程死后仍可读）
rxtest stop     置 abort 旗标 → 有界等 zombie → release_kthread
```

判据/超时：

- 完成条件优先级：**收到 `rx_end`** > `received == id_limit` > deadline；
  收到 `rx_end` 立即 disarm（不必等满 deadline，§6.1）；
- **deadline 必须由测试线程自己持有**：丢一帧就永远等不到 `id_limit`，
  不能只靠 kshell 轮询；
- `abort` 旗标每轮 drain 检查一次。

### 7.3 报告必须比位图活得久

线程结束会 free 槽环和位图，而 `rxtest status` 可能在那之后才敲。
所以 free 之前把摘要拷进**静态 `rxtest_report_t`**：

```cpp
struct rxtest_report {
    uint32_t state;            // running / done / aborted / failed
    uint32_t len, id_limit;
    uint64_t expected, received, missing, duplicate, out_of_range;
    uint64_t bad_len;          // 帧长 != 协商 len
    uint64_t ring_dropped, oversize_for_slot, spdb_other_op;
    uint64_t arp, ipv4, ipv6, other, vlan_seen;
    uint64_t bad_frame, runt, oversize, non_eop;
    uint64_t tester_sent, tester_last_seq;
    uint32_t end_received;     // 1 = 收到 rx_end；0 = 只能靠 received/deadline 判完
    uint32_t end_missing;      // 1 = 判据走的是超时路径（rx_end 没来）
    uint32_t missing_ranges;   // 首 16 段，其余只给计数
    struct { uint32_t first, count; } range[16];
    struct { uint64_t gprc, mpc, rnbc, crcerrs, ruc, roc; } hw_delta;
    uint8_t  mac[6], tester_mac[6];
};
```

位图：`bytes = (id_limit + 7) / 8`，bit i 对应 id i（`0..id_limit-1`）。
`received = popcount`；`missing = id_limit - received`；
缺号段由位图扫零位得到（10 万级 id 扫描是毫秒量级）。
位图与槽环都用 FPA 申请，`__builtin_memset` 清字节区（§3.4.1 允许字节区）。

---

## 8. `id_limit` 与位图边界

- 帧 id `0 .. id_limit-1`，期望数 `id_limit`，位图 `ceil(id_limit/8)` 字节；
- `id_limit` 加硬上限（建议 64M = 8 MiB 位图），防一条命令申请几百 MB；
- 重复 id：bit 已置 → `duplicate++`，不改计数；
- `id >= id_limit`：`out_of_range++`，不索引；
- 帧长 `!= len`：`bad_len++`，仍按 id 记位（可选，默认记位并计 bad_len）。

---

## 9. D0 / D1 / D2 分界

三级递进，**每一级只引入一个变量**；下一级失败时能回指上一级已证的部分。

### 9.1 D0 — `SZ_16384` 裸验证（先做）

目的只有一个：**证明 16 K 单描述符在这块 I219 上真的能收整帧**。
`SZ_16384` 是 Linux 从不走的编码（`rx_buffer_len` 只到 4096），属纸面能力。

形态（刻意最裸）：

- RCTL 按 §1.1 配好，环 256 × 16K，**不开中断**、不建槽环、不解析 EtherType；
- kshell `e1000e rx <ms> [buf]`：轮询 `RDT` 前移，把每条完成的描述符的
  `length / status_error / 前 16 B` 打出来（限前 8 条 + 汇总计数）；
  `buf` ∈ {1024, 2048, 4096, 8192, 16384} 是**对照实验的自变量**，见下；
- 不设位图、不发 `rx_req` —— 对端用现成工具（Linux 侧 `pktgen` / 自写脚本）手动发。

判据（全过才算 D0 通过）：

| 检查 | 期望 |
|---|---|
| `RCTL` 回读 | `BSEX=1`，`BSIZE=SZ_16384` 没被硬件夹回其它值 |
| 64 B 帧 | 描述符 `length == 60`（SECRC 已扣 FCS） |
| 1514 B 帧 | `length == 1514` |
| 9014 B 帧 | `length == 9014`，**单描述符、`EOP=1`** |
| 9014 B 帧数据 | 前 16 B 与对端发送内容逐字节一致（不是只信 length） |
| 环 256 个跑过一圈 | 无 `non_eop`、无停摆（`RDT` 持续前进） |

**对照实验（2026-11-29 补）**：单看一档 `buf=16384` 时，
「尺寸编码没生效（硬件按 4K 切）」与「巨帧 RX 通路没通（帧根本没进来）」
现象相同、不可区分。所以在**同一条流**上跑 16384 / 4096 / 16384 / 1024
四窗，用 `non_eop` 的形状做对照：16384 应为 0，4096 应为
`2 × #9014`（4096+4096+822），1024 更高（1514 也被切）。
只有「16384 出 0 且 4096 出大量」才说明尺寸位被硬件认下。
实验设计、激励参数与归因树见 `e1000e_rx_d0_draft.md`；
SUT 脚本 `scripts/kshell/e1000e_rx_d0.txt`。

三项关键判读：

1. **`length` 被夹到 2048/4096** → `BSIZE` 编码没生效，16 K 路线作废；
2. **9014 B 帧出 `EOP=0` 或跨多描述符** → 该尺寸就是 4 K 档，16 K 不成立；
3. **小帧全过、9 K 全丢** → 不是 `BSIZE` 问题，是 §1.3 的 PCH RX 三笔没做
   （D0b 依赖 R1；QEMU 上不会暴露这一条）。

失败处置：退回 `4K + EOP 链`（Linux 同构），届时 §3 的 ISR 必须处理
`!EOP` 重组或整帧丢弃，槽环 stride 与位图逻辑不变。**这是路线变更，
必须停下来让设计方拍板，不自行降级。**

> D0 在 QEMU 与实机各跑一遍：QEMU 验「编码 + 描述符语义」，
> 实机验「PCH 巨帧三笔 + 9K 真收」。两者判据不同，别混。

### 9.2 D0b1 — PHY 平台配置（NVM 扩展配置）在复位后回灌

> **节外生枝**：这一跳不在原计划里。D0b 第一次上实机时，四窗全部
> `frames=0` / `gprc=0` / `crcerrs` 稳定 ≈133/4 s，按
> `e1000e_rx_d0_draft.md` 的归因树落在 **F3（帧没进 MAC）**——
> 连 `SZ_16384` 的边都没碰到，D0b 的一切判据无从谈起。

现象（判据用的硬事实）：

- `crcerrs` 每窗 ≈133，恰好等于该窗口内 60 B + 1514 B 的帧数（各 66.7 帧）：
  **每一个小帧都 FCS 坏**；9 K 帧根本没进 CRC 统计（要看 `RLEC/ROC` 才知去哪）；
- 同一条线、同一块 I219、同一份激励：Linux 侧 `--classes B` 与 `--classes L`
  各 500 帧、`rx_crc_errors` 增量 **0** → 激励/链路/对端全部排除；
- `mpc/rnbc = 0`（不是 FIFO 饿死）、`RCTL/RFCTL/RDLEN` 回读全部站住
  （不是环配置）、`polls == empty_rounds`（不是 DMA 停摆）。

结论：**TX 通、RX 逐帧确定性 FCS 坏** → 问题在 PHY→MAC（Kumeran）方向，
既不是 `SZ_16384`，也不是 §1.3 的三笔 MAC 侧动作。定位到一处硬缺口：

> PCH 的 PHY **平台配置存放在 NVM 的扩展配置区**，
> `e1000_sw_lcd_config_ich8lan()`（`ich8lan.c:2240`）在**每次 PHY 复位后**
> 手工回灌。该函数头注写死了原因：*NVM 配置在掉电/复位后不会自动重载，
> 所以每次 PHY 复位后由 SW 手工从 NVM 读出来重新写回*。

我们的 `pch_prepare()` 只做了这个函数的**前半段**（gate / ULP / K1 /
PHY 可达性），后半段「读 NVM → 写 PHY」**一条也没做**，全仓也没有任何
NVM 读取实现（`nvm.hpp` 只有 ABI 常量）。而 `pch_reset()` 每次 probe 都真的
写 `CTRL.PHY_RST` —— 于是复位把 PHY 打回 ROM 默认，平台调校无人补。

形状（现场由 `EXTCNF_CTRL` / `EXTCNF_SIZE` 算出，不写死任何值）：

- `cnf_base_addr = (EXTCNF_CTRL & 0x0FFF0000) >> 16`，`word_addr = cnf_base_addr << 1`；
- `cnf_size = (EXTCNF_SIZE & 0x00FF0000) >> 16` → 本机 22 个字对；
- 每对是 `(value, addr)`：`addr == 0x1F` 是页选择（`addr |= page` 后继续），
  否则 `addr |= 当前页` 写一条 PHY 寄存器；
- 本机解出 **11 条写**：3 条页内直写（含 `HV_PM_CTRL` 的完整平台值——
  我们只在 link up 时 `|= K1_CLK_REQ`，`K1_ENABLE` 等位全丢；
  `I217_INBAND_CTRL` 与 `772.16` 则从不写）+ 8 条 EMI `0x10/0x11` 间接写。

> 具体寄存器与取值属**机器事实** → 落 `real_mechain_test` 仓；本节只留机制。
> 顺带排除过：本机 PHY 是 I217（`0x015400a6`），82577 的巨帧 IPG errata 不适用；
> `RFCTL.EXTEN=1` 与 Linux `netdev.c:3125` 一致。

落地（两跳，各自独立可编译）：

| 跳 | 内容 | 自证手段 |
|---|---|---|
| R0.5 | `nvm` 层：PCH（`pch_spt` 及以后）**flash 读**（`e1000_read_flash_dword_ich8lan` + bank detect，不是 `EERD`） | 读出的整段必须与 Linux `ethtool -e` **逐字节一致**；整段字和 == `0xBABA`；NVM 里的 MAC 字与 `RAR0` 一致 |
| R0.6 | `pch_sw_lcd_config()`：按上面的循环回灌，挂 `pch_reset()` 收尾；同段补 `BM_PORT_GEN_CFG.BM_WUC_HOST_WU_BIT` 清零 | 日志逐条 `page/reg/value`，可与 R0.5 的读值逐项对账 |

失败策略：校验和不过 / `addr|page` 超出 `0x1FFF` / 任一写失败 →
**整段跳过 + `ERROR` 日志**，绝不拿脏数据写 PHY。

> 状态（2026-11-29）：
>
> - **R0.5 已过实机对账** —— `family_pch_nvm.cpp`（flash 窗口 / bank 检测 /
>   SPT+ 的 32 位访问）+ 只读命令面 `e1000e nvm <word> [count]`。判据 1 全过：
>   字 96..139 与 Linux `ethtool -e` **逐字节一致**、字 0..0x3F 之和
>   = `0xBABA`、NVM MAC 字 = `RAR0`、签名字 0x13 判定 bank 0 有效。
> - **R0.6 已落地**（`pch_sw_lcd_config()`，挂在 `pch_reset()` 的 post-reset
>   段，Linux 顺序：清 host-wakeup → LCD → OEM bits）。与 Linux 的三处故意
>   差异：① 写 PHY 前先验 NVM 校验和 `0xBABA`；② 任何失败**整段跳过 +
>   ERROR**、不阻断 online（Linux 是 return，会让 bring-up 直接失败）；
>   ③ 不做同段的 SMBus 地址 / `HV_LED_CONFIG`（BMC 与 LED，不碰数据面）。
>   **实机判据 2 通过、判据 3 未过**（2026-11-29 第二轮）：`sw_lcd ok
>   (writes=19)`，11 条配置（3 条页内直写 + 8 条 EMI 各 2 次写）全部落地，
>   `770.17` 回读 0xD704（平台值 + link-up 位）。但 RX 仍 `frames=0`、
>   `gprc=0`，**`crcerrs` 从 ≈133/4 s 降到 ≈92/4 s** —— PHY 配置确实影响
>   收包（错帧少了三成），只是还没补齐。
>
>   下一步按「分层取证」走：`hw_delta2`（`algnerrc` / `rlec` / `rxerrc` /
>   `cexterr` / `ruc` / `roc` / `fcruc` 的 delta）+ `ring_at_end`
>   （`rdh`/`rdt`）分开判「符号/对齐错」与「长度错」；同时用
>   `e1000e phyrd` / `e1000e emird` 对同一组 PHY 寄存器做 **`online` 前后
>   差分**，找出「PHY 硬复位抹掉、而 NVM 扩展配置区没写回」的那部分。
>   脚本：`scripts/kshell/e1000e_phy_afex.txt`。
>
>   **分层取证结果（2026-11-29 第三轮，日志 `kshell_log_1YF1GK6Z1A2CJKSYDE77`）**：
>
>   | 项 | 值 | 读法 |
>   |---|---|---|
>   | `algnerrc` | **0** | 不是符号/对齐错 → 不是 PHY 模拟指标（PLL/均衡）的锅 |
>   | `rlec` | **69** | 长度类错为主 → PHY→MAC 的**帧交付/字节口径** |
>   | `rxerrc` | 25 | 总口径的一个子集 |
>   | `cexterr` | 0 | 排除半双工/速率不匹配 |
>   | `ruc` / `roc` | 0 / 0 | 排除 runt 与 oversize（`roc=0` 说明 16 K 口径在硬件眼里**不是** oversize） |
>   | `crcerrs` | 92 | 4 s 窗内对端发了约 600 帧（B/L/J 各 ~200），**只有 15% 在 MAC 上留痕** |
>   | `ring_at_end` | 旧读数 `rdlen=0` 无效 | 采样点在 teardown 之后（9374fbb 已修） |
>
>   前/后差分（`e1000e phyrd`，同一组 10 个寄存器）：
>
>   | 寄存器 | `online` 前 | `online` 后 | 判读 |
>   |---|---|---|---|
>   | 772.16 / 770.17 / 770.18 | 0x4800 / 0xD304 / 0x0A03 | 0x4800 / 0xD704 / 0x0A03 | sw_lcd 写的值**复位前就已经在**（固件/ME 早写好了）→ 回灌是「保真复现」，不是新增 |
>   | 8 条 EMI（0xB404…0xB64C） | 001C/0009/0010/0018/0018/0018/9C2C/0005 | 完全一致 | 同上，EMI 写入站住了 |
>   | 769.16 `KMRN_MODE_CTRL` | 0x2180 | 0x0180 | BIT(13) 是巨帧块有意清掉的（Linux 同） |
>   | 769.23 / 776.20 / 776.23 | 0x8000 / 0xC021 / 0x7E00 | 0x86E0 / 0xC07D / 0xF100 | 巨帧块的写，符合 Linux `e1000_lv_jumbo_workaround_ich8lan(enable=true)` |
>   | 770.16 `KMRN_FIFO_CTRLSTA` | 0x0204 | **0x0384** | 无人显式写过 → 复位后的硬件默认叠加 link-up 状态位；preamble 字段（14:12）两次都是 0，不是「剥错 preamble」 |
>
>   结论 1（诊断）：**rlec 主导 + algnerrc=0 + roc=0**，说明问题不在模拟指标、
>   也不在 16 K 尺寸，而在「帧被 PHY 交给 MAC 时已经有问题 / 大量帧根本没交」。
>   结论 2（对拍）：sw_lcd 那一段我们**只是把固件已经写好的值又写了一遍**，
>   所以 `crcerrs 133→92` 的变化来自复位本身，而不是 R0.6 的新写入。
>   结论 3（结构性差异）：对拍 `e1000_reset_hw_ich8lan()` 发现我们只脉冲
>   `CTRL.PHY_RST`，而 Linux 是 `CTRL = ctrl | PHY_RST | RST`（**全芯片复位**，
>   注释原文：「Full-chip reset requires MAC and PHY reset at the same time to
>   make sure the interface between MAC and the external PHY is reset.」），
>   且复位收尾必写 `KABGTXD |= BGSQLBIAS`（AFE 的 band-gap/squelch 基准偏置；
>   我们此前只定义常量、一次没写）。这两条是**唯一剩下的结构性差异**，
>   见 c2ce23b（并前置 d987a1f：全芯片复位会清掉 RAR0，所以先补
>   NVM→RAR0 的编程）。
>
>   **⚠ 全芯片复位的第一版把整机写死了（2026-11-29，三份日志
>   `KSEVATJ…` / `Z43VT1…` / `H8CC4T…`，100% 复现）**：`online: started`
>   之后一行日志都没有，整机不再调度（i8042 的 LED worker 停摆，大写锁定灯
>   不再响应）。根因两处叠加，都在 Linux 的同一段代码上：
>   ① 复位写 `CTRL = ctrl | PHY_RST | RST` 之后紧接着 `e1e_flush`（读 STATUS）
>      —— Linux 在这一行的注释是 `/* cannot issue a flush here because it
>      hangs the hardware */`，复位期间发起的 MMIO 读等不到 PCIe completion；
>   ② 同一段的等待误用 `kthread_sleep(20)`，而它吃**微秒** —— 20 µs 而不是
>      Linux 的 `msleep(20)`，于是 ① 的读正好落在复位刚写下的瞬间。
>   修法（0d8c4a6）：复位写之后只 `wait_ms(20)`、期间一次寄存器都不碰；
>   不回读 CTRL、不调 `pch_swflag_release()`（它要读 EXTCNF_CTRL）、不做
>   300 µs settle 忙等 —— 让第一次读数落在 ≈30 ms（get_cfg_done 的 mdelay(10)
>   之后），与 Linux 一致。
>
>   **教训（写进判据）**：凡是「写一个会触发硬件复位/重配置的寄存器」，其后的
>   第一次 MMIO 读必须按 Linux 的 flush 注释单独审一遍；`kthread_sleep` 的单位
>   是微秒，毫秒常量必须过 `wait_ms()`。
>
>   **全芯片复位的结论（2026-11-29 第四轮，日志
>   `kshell_log_VXAQGEFYEF4HA5HW4HSN`）——否定**：
>
>   - 复位本身跑通了（`sw_lcd ok (writes=19)`、`post-reset ok`、
>     `mac: RAR0=40:c2:ba:4c:cb:64 AV=1`），但 RX **一点没变**：
>     `frames=0`、`gprc=0`、`crcerrs=90`、`rlec=69`、`algnerrc=0`、`roc=0`。
>   - `ring_at_end rdh=0 rdt=255 rdlen=0x1000`（这次采样点在 teardown 之前，
>     可信）→ 描述符环**一次都没前进**：SECRC=1 把坏帧全丢了，我们至今
>     没看到过任何一帧的字节。
>   - `KABGTXD=0x00000000 (BGSQLBIAS=0)` → 写入不站住。该寄存器在本机
>     **读恒 0、写被丢弃（RAZ）**，所以 Linux 那条「AFE band-gap 偏置」在
>     这块硅片上**无法验证**，不作为主线假设。常量与写入保留（对真实
>     实现的硅片仍是正确动作），日志如实记录「写没站住」。
>   - 前后 36 格 HV 寄存器差分：除巨帧块的 4 格（769.16/769.23/776.20/
>     776.23）、link-up 的 2 格（770.17 K1_CLK_REQ、772.19 bits14:15）与
>     770.16（0x0204→0x0384，link 状态位）外，**其余全部与复位前一致**。
>     即：可见的 PHY 状态已经与 Linux 同序同值，差异不在这些格子里。
>
>   于是判据转向**直接看数据**：`e1000e rxbad`（清 `RCTL.SECRC`、置
>   `RCTL.SBP`）让坏帧进环，用已有的 `rx_sample[]`（len + status + 前 16 B）
>   一次回答三件事：哪一类帧进得来（60 / 1514 / 9014）、内容有没有移位
>   （dst 与 `0x88b5` 是否在原位）、长度差几个字节。
>
>   **`rxbad` 的第一手结果（2026-11-29 第五轮，日志
>   `kshell_log_SVADVJQSGN6MRYHS0HDY`）——D0b1 的定性结论**：
>
>   ```
>   rx: done buf=16384 frames=164 bytes=187907 min=62 max=3249
>   drop non_eop=0 bad_frame=164 runt=0 len_saturated=0
>   ring_at_end rdh=164 rdt=163 rdlen=0x00001000   ← 环真的动了
>   rx_sample[0] len=62   status=0x01000003 hdr=ff ff ff ff ff ff | 30 d0 42 34 de a5 88 b5 52 58
>   rx_sample[1] len=1516 status=0x01000003 （同上）
>   rx_sample[2] len=3090 status=0x81000003 （同上）
>   ```
>
>   1. **帧到了，而且内容完全正确**：dst = 广播、src = 激励机、EtherType =
>      `0x88B5`、payload 以 `52 58`（"RX"）开头 —— 一个字节都没移位。此前
>      「PHY 收不好 / 模拟通路坏」整条线可以划掉。
>   2. **每帧比线上短 2 字节**：激励侧口径是「L2 长度、不含 FCS」
>      （`spdb_tx.py` 头注），B=60 / L=1514；`SECRC=0` 时描述符长度应含 FCS
>      （64 / 1518），实得 **62 / 1516**。
>   3. **`status` 的 `CE`（0x01000000，CRC 错）出现在全部 164 帧上** —— 这
>      直接解释 `gprc=0`：每一帧 CRC 都对不上，所以没有「好帧」。
>   4. 巨帧（9018）被截到 ~3090 且多带一个 `RXE`（0x80000000）→ 另一层是
>      FIFO/交付错，属于同一族问题的长帧版本。
>
>   机制判读：「内容对、长度差 2、CRC 全错」= **PHY→MAC 交付口径**问题。
>   这条链上本驱动动过、且正好决定该口径的，只有 H4 巨帧 workaround 那一组写
>   （`769.16` bit13 / `769.23` bits11:5=0x37 / `776.20` / `776.23` /
>   KMRN `CTRL`+`HD_CTRL`）。两个可疑点同时存在：
>   **① 位置** —— 我们在 autoneg 之前写，Linux 在 `setup_link` 之后
>   （`e1000_configure`）写；**② 有无** —— 同机 Linux 是 MTU 1500（走
>   `enable=false` 分支）且收包干净，我们是 MTU 9000（`enable=true`）。
>   两者都在 41f89ab 里做成了可 A/B 的形态（位置修正 +
>   `e1000e online nojumbo`）。
>
>   **A/B 定案（2026-11-29 第六轮，日志
>   `kshell_log_99WMX97NEJR7HQS5D93R`）：`SZ_16384` 与 PHY 平台配置都不是原因，
>   病根是 H4 巨帧 PHY workaround 的 enable 分支本身。**
>
>   同一次启动、三个窗口，变量只有「巨帧块开/关」：
>
>   | 段 | 配置 | `frames` | MAC 计数 | 样本 |
>   |---|---|---|---|---|
>   | A | 开（且已挪到 link up **之后**） | **0** | `gprc=0` `crcerrs=62` `rlec=41`，`rdh=0` | 无 |
>   | B | 关 | **>0**（job rc=0，`rdh=86`） | — | `len=60/1514`，`status=0x00000003`（**无 CE**），内容逐字节正确 |
>   | C | 关 + `rxbad` | 111（`bad_frame=21`） | `gprc=101` `crcerrs=11` `rlec=0` | `len=64/1518` = L2+FCS（符合 `SECRC=0` 口径） |
>
>   两条结论：
>   1. **位置不是根因** —— A 段把块挪到 link up 之后，`frames` 仍为 0；
>   2. **这一组写本身是根因** —— 关掉立刻收到干净帧，且 `rlec` 归零。
>   enable 分支改的是 `769.16` bit13 / `769.23` bits11:5=0x37 / `776.20` /
>   `776.23` / KMRN `CTRL`+`HD_CTRL`；复位默认值（= Linux 的 `enable=false`
>   分支结果）是 `769.23=0x8000`、`769.16` bit13=1、`776.20=0xC021`。
>   **cad10c5 起默认不跑该块**（`e1000e online jumbo` 才显式打开）。
>   到底哪一条写有害，留给逐条 bisect。
>
>   **顺带修正一个我之前算错的数**：我曾按「20 ms × 三类 = 150 帧/s」推算
>   「4 s 内 600 帧、只有 92 帧留痕」，并据此怀疑「八成帧在 PHY 就丢了」。
>   按激励机自己的日志核算，实际速率约 **17 帧/s**（打印本身就限速），
>   4 s ≈ 66 帧 + 局域网噪音 ≈ 100 帧 —— 与 `crcerrs=94` / `frames=111`
>   完全吻合。**没有大批量丢帧**，之前那条推论作废。
>
>   仍未解决（D0b 的下一个课题）：**巨帧（9014 B）在关掉 workaround 后被截到
>   ~3 KB 并带 `RXE`**。这正是 enable 分支要解决的问题 —— 所以后续不是「不要
>   那块 workaround」，而是「找出 enable 分支里哪几条写会把小帧的交付口径
>   带偏 2 字节」，修好之后巨帧才有望整帧入 16 K 描述符。
>
>   **默认配置的收包确认（2026-11-29 第七轮，日志
>   `kshell_log_997DG2D04ZXAZ2BC0GJB`）**：
>
>   | 段 | 配置 | `frames` | `gprc` | `crcerrs` | `rlec` | 其它 |
>   |---|---|---|---|---|---|---|
>   | A | 默认（巨帧块关）产品口径 3 s | **103** | **103** | 3 | **0** | `bad_frame=0` `non_eop=0` `rdh=103`，样本 60/1514 无 CE、内容正确 |
>   | B | 同配置 `rxbad` | 74 | 70 | 5 | 0 | 长度 64/1518（含 FCS，口径正确） |
>   | C | `online jumbo`（全开） | **0** | 0 | 66 | 53 | `rdh=0`，回归稳定复现 |
>
>   A 段就是 D0b1 要的答案：**60 B 与 1514 B 都能完整收下、字节正确、CRC
>   通过**（103 帧里 100 帧干净，3 个坏帧是本机其它流量）。
>
>   **B 段暴露了一个新的观测缺陷**：4 个样本全是缓冲金丝雀 `0xA5` —— 硬件
>   报了 `DD` 与长度、MAC 也认下 70 个好帧，但我们读的缓冲一个字节都没被写
>   过。第一窗口永远正常、第二个窗口才这样。为此 `rx_d0` 新增
>   `buf_pa=… ring0.buffer_addr=… match|MISMATCH` 自证行：MISMATCH 说明描述符
>   指向别处；match 说明「硬件报完成但没写数据」。两个方向对应完全不同的
>   后续，必须先分开。（不影响 A/C 的结论 —— 那两段的判据是
>   `gprc`/`frames`/`crcerrs` 这些硬件计数。）
>
>   **下一步是逐组 bisect**：`family_ops::jumbo` 增加 mask 参数
>   （bit0 KMRN `CTRL` / bit1 `769.23` / bit2 `769.16` / bit3 `776.20` +
>   `776.23`），`e1000e online jumbo=<mask>` 逐组打开，一次启动跑完
>   1/2/4/8 四个窗口即可定位元凶
>   （`scripts/kshell/e1000e_jumbo_bisect.txt`）。
>
>   **bisect 结果（2026-11-29 第八轮，日志 `kshell_log_ATB957BEBS3WDXEMXDSZ`）**：
>
>   | mask | 组 | `frames` | `gprc` | `crcerrs` | `rdh` | 判 |
>   |---|---|---|---|---|---|---|
>   | 0 | 基线 | 51 | 52 | 5 | 51 | ✅ |
>   | 1 | KMRN `CTRL` bit0 | **0** | **0** | **0** | 0 | ❌ 内部通路全断 |
>   | 2 | `769.23` bits11:5=0x37 | **0** | **0** | **0** | 0 | ❌ 同上 |
>   | 4 | `769.16` 清 bit13 | 52 | 52 | 3 | 52 | ✅ |
>   | 8 | `776.20`+`776.23` | 52 | 52 | 2 | 52 | ✅ |
>
>   五次 bringup 的**线上** link 都是 1000/full（`phy: link state=up`），
>   所以 mask=1/2 不是掉链，而是**内部 PHY→MAC 通路被切断** —— 连坏帧都
>   进不来（`crcerrs=0`，对比全开时 `crcerrs=62~66`）。`769.23` 是 CV_SMB
>   控制寄存器，写 bits11:5 很可能把 PHY 切进 SMBus 模式。
>   **结论：`e1000_lv_jumbo_workaround_ich8lan()` 的 PHY 部分是为 82579 写的，
>   在 I219 上不成立**（Linux 在同一台机器上从来没跑过它，因为 MTU 是 1500）。
>
>   仍然没人试过的是 **MAC 侧**那一半：Linux enable 分支里的
>   `FFLT_DBG &= ~BIT(14); FFLT_DBG |= (7<<15)`（外加 `PCH_RAICC` 与
>   `copy_rx_addrs_to_phy`）。前两条已实现为 mask=0x10，`e1000e online jumbo`
>   现在的语义就是**只开 MAC 侧**（PHY 侧那 4 组留作取证，不再默认）。
>
>   **脚本纪律（第八轮学到）**：每个 rx 窗口前面必须 `offline` + `online`。
>   同一 online 内连续两个 rx 窗口时，第二个窗口的样本会读到缓冲金丝雀
>   `0xA5`（硬件报了 `DD`/长度、`MAC` 也计数，但数据没落进我们读的页）；
>   隔一次 online 就正常 —— 第八轮 5 个窗口全部真实数据、`buf_pa` 与
>   `ring0.buffer_addr` 全部 `match`。该现象仍未定位到根因，但已有可靠绕法。
>
>   **MAC 侧也否（2026-11-29 第九轮，日志
>   `kshell_log_6Z7T575X8WKSHG46EYDY`）**：
>
>   | 段 | 配置 | `frames` | `gprc` | `crcerrs` | `bad_frame` | `max` |
>   |---|---|---|---|---|---|---|
>   | A | 基线 mask=0 | 51 | 51 | 4 | 0 | 1514 |
>   | B | mask=0x10（`FFLT_DBG`）产品口径 | **0** | 0 | **73** | — | — |
>   | C | mask=0x10 `rxbad` | 91 | 0 | 92 | **91** | 3078 |
>
>   C 段的字节最有说服力：帧内容逐字节正确、**连 FCS 都在缓冲里**
>   （64 B 帧的 `hdr[60..63]` 就是 FCS 那 4 个字节）、长度也对，但 MAC 仍置
>   `CE`。也就是说 `FFLT_DBG` bits17:15 改的是 **MAC 比对 FCS 的口径**，
>   不是数据通路。于是 `e1000_lv_jumbo_workaround_ich8lan()` 的**五组写
>   全部被证否**，没有一组能让 9014 B 整帧进来；巨帧仍被截在 ~3078 B + `RXE`。
>
>   发送侧已核实（激励机 pcap）：60 / 1514 / 9014 三种长度各 2000 帧、发端
>   `mtu 9000`，发送侧没问题 ⇒ 截断发生在 SUT 的 PHY/MAC 这一段。
>
>   **因此 D0 的 SZ 裁决改在 1514 B 上做**：用 `buf=16384 / 4096 / 1024` 三档，
>   看 1514 B 的帧在 1024 档是否被切成 `1024 + 490`（`non_eop > 0`）。那一格
>   出现，就证明 `BSIZE/BSEX` 编码被硬件认下、`SZ_16384` 的语义成立 ——
>   9 KB 只是同一语义的长帧版本，不再阻塞裁决
>   （`scripts/kshell/e1000e_sz_ab.txt`）。
>
>   **外部印证：这台机器的 I219 RX 在 ~3 KB 处就是断的（与驱动无关）**
>
>   平行的链路质量实验（`../real_mechain_test/logs/2026-11-29_eth_link_quality.md`，
>   commit `3867f21`）用**纯 Linux + ethtool 计数**量出同一件事：
>   - 尺寸扫描的切点落在 3 KB 附近（3042 B 全通，3092 B 起基本全丢）；
>   - 与 `mtu`（4000/5000/9000）、`ping` 与裸 L2（AF_PACKET，绕过 IP/ICMP）、
>     两端 offload、`ethtool -r` 重协商、两端整机重启**全都无关**；
>   - 方向不对称：本机发 9000 B 到对端是干净的（对端 `rx_errors=0`），
>     只有**本机 I219 收**才坏（`rx_errors`/`rx_crc_errors` 涨、帧不交付）。
>
>   这与本驱动看到的完全同型：`max ≈ 3078`、状态带 `RXE`、样本内容正确但
>   帧在 ~3 KB 处断掉。所以**巨帧收不下来不是我们驱动的问题，也不是
>   `SZ_16384` 的问题，而是这台机器 I219 接收路径当前的一种退化状态**
>   （11-26 那次线速压测后出现，复位对端曾恢复，现在两端重启都不恢复）。
>
>   > ⚠ **2026-11-30 更正**：上面这段的「退化状态 / 环境阻塞」定性**作废**——
>   > 3 KB 切点是 **K1 退出延迟**（见本节末尾「K1 裁决」）。列出的**观测**全部
>   > 成立，「不是驱动的问题」也成立（K1 是平台默认开启的省电配置，不是驱动
>   > bug），但「网卡退化」「跑热了才出现」是误判：它是**恒定的默认配置**，
>   > 所以重插/重载/重启都不恢复。
>
>   结论：
>   1. **D0b 的巨帧分支在此状态下不可测** —— 记为「环境阻塞」，不是「判据不成立」；
>      若之后整机断电冷启动能恢复 3 KB 以上的接收，再回到这一支；
>      → **2026-11-30：此条作废。不需要冷启动，K1 off 即可测（见「K1 裁决」）。**
>   2. `SZ_16384` 的裁决按上面 1514 B 的 A/B 出 —— 尺寸语义与 9 KB 是否可达
>      是**两个独立问题**，此前把它们绑在一起是错的。
>
>   **数据手册给出的架构与两个关键寄存器
>   （`Intel-Ethernet-Connection-I219_Datasheet_2015.pdf`）**
>
>   接收路径是**两级 FIFO**（这与「>3 KB 的帧被截」直接对应）：
>
>   ```
>   wire → PHY → 【3 KB FIFO（I219 侧）】→ in-band(PCIe/Kumeran)
>        → LAN controller【32 KB packet buffer，按 PBA 在 TX/RX 间分配】
>        → PCIe DMA → host
>   ```
>
>   - §7.1/§7.2 原文：「The I219 maintains a 3 KB FIFO on the receive side …」
>     并注明 K1 恢复须在 ~10 us 内，否则丢包。**3 KB 就是观测到的切点**。
>   - §9.5.5.1 `770.16` 的真名是 **PCIe FIFOs Control/Status**：
>     bit6 = Tx FIFO Overflow、**bit8 = Rx FIFO Overflow**，两者都是
>     `RO/SC`（读即清）。我们此前把它当「KMRN FIFO」读，读到的
>     `0x0204`（复位后，bit8=0）/ `0x0384`（收包后，**bit8=1**）其实是
>     **溢出标志** —— 也就是说「长帧被截 + RXE」现在有了寄存器级直证。
>   - §9.5.6.5 `772.25 LANWAKE# Control` 里藏着 **jumbo fix** 三位（默认全 0）：
>     bit9 `Filter on 1Gbps`、bit10 `Crop ANM DA Jumbo`、
>     bit11 `Crop BCST DA in Jumbo`。**该寄存器只对 Power Good 复位**，
>     PHY 复位/全芯片复位都不会把它打回默认 —— 这解释了为什么
>     「11-26 压测后出现、复位对端一度恢复、之后两端重启都不恢复」：
>     它是被一次真正的电源事件清掉的，而不是被我们的复位清掉的。
>
>   据此判据改为：**用 `770.16` bit8 直接量溢出**，再逐条试
>   `772.25` 的 jumbo fix 位与 `770.17` bit8（PLL stop in K1 giga，本机为 1，
>   而默认是 0=Disable）。脚本 `scripts/kshell/e1000e_fifo_probe.txt`，
>   工具是新增的 `e1000e phymod <page> <reg> <or> <and>`（原子读-改-写，
>   因为 772.25 必须保留其它位）。
>
>   ---
>
>   ### D0 裁决（2026-11-29 第十轮，日志 `kshell_log_YKW85F0N0EXACG6G39HC`）
>
>   **`SZ_16384` 语义成立。** 1514 B 的帧在三档缓冲下：
>
>   | 窗口 | `buf` | `frames` | `min/max` | `non_eop` | `len_saturated` |
>   |---|---|---|---|---|---|
>   | W1 | 16384 | 51 | 60 / **1514** | 0 | 0 |
>   | W2 | 4096 | 51 | 60 / **1514** | 0 | 0 |
>   | **W3** | **1024** | 77 | 60 / **1024** | **25** | **25** |
>
>   W3 的 25 个 `non_eop` + 25 个满格，正是「1514 B 被切成 1024 + 490」的形状
>   （描述符数 26 + 25×2 = 76，实测 77，含本机其它流量）。也就是说
>   **`BSIZE/BSEX` 编码被硬件认下**：`SZ_16384` 就是「一帧一描述符」，
>   1514 B 的帧在 16384/4096 档都是一条描述符收完。
>
>   ⇒ **D0 的 `SZ_16384` 判据：通过**。9 KB 那一支之所以不可测，唯一的
>   原因是 I219 的 3 KB 接收 FIFO 过不去（见上），**与描述符尺寸无关**。
>   把两者绑在一个判据里是本文档早期的设计错误，现已拆开。
>
>   ### 巨帧：结案为「环境阻塞」（证据链完整）
>
>   > ⚠ **2026-11-30**：本小节结论作废，下面第 1、6 条已被 **K1** 解释；
>   > 第 2~5 条作为「这些旋钮都不管用」的排除记录仍然有效。
>
>   1. `770.16` bit8（Rx FIFO Overflow，RO/SC）在**只要有 >3 KB 的帧在流**
>      时就置位；空闲（未建链、无流量）时是 0；
>   2. 数据手册 §7.2 写明 3 KB FIFO 的存在与 10 µs 恢复预算 —— 与实测切点
>      3072 B 完全对应；
>   3. `772.25` 的 jumbo fix 三位（bit9/10/11）实测**本来就是 0**，
>      单独开 bit9、或三位全开，都不影响溢出；
>   4. 清 `770.17` bit8（PLL stop in K1 giga）、抬 `770.18` Max retries
>      （3→7）都不影响；
>   5. `770.21` K1 exit timeout 归零会让 RX **全死**（frames=0/gprc=0），
>      说明该字段是 in-band 通路的硬依赖，不能拿它当「调快」手段；
>   6. 平行的 Linux 实验（`../real_mechain_test/logs/2026-11-29_eth_link_quality.md`）
>      给出同一 3072 B 切点，且与 MTU/offload/重协商/重启无关。
>
>   ⇒ 在这台机器**当前状态**下，I219 无法把 >3 KB 的帧交给 LAN controller。
>   这是唯一剩下的一条「冷启动/断电是否恢复」的未知项；如果不恢复，
>   巨帧在本机就是硬件/固件限制，驱动侧已无可调项。
>
>   > ⚠ **2026-11-30**：这段作废。「驱动侧已无可调项」不成立 —— 关 K1 就是可调项，
>   > 且已实测有效。下一小节即裁决。
>
>   ---
>
>   ### K1 裁决（2026-11-29 第十一轮，日志 `kshell_log_GG30KFP0QMCEY8FBPNR7`）
>
>   上一轮把 `770.17` 只当「bit8 PLL stop in K1 giga」试过，**没有动
>   `K1_ENABLE` 本身**。第十一轮在同一个 boot 里做了三段 A/B（9K 激励 =
>   LpVice 100 pps、burst 1、9000 B，覆盖全部窗口）：
>
>   | 段 | `770.17` | 窗口后 `770.16` | `rx` 结果 |
>   |---|---|---|---|
>   | 基线 | `0xD304`（K1 on） | `0x0384`（bit8=1） | 85 帧 / max **1514** / crcerrs 17 |
>   | **K1 OFF** | **`0xB304`**（bit14=0、bit13=1） | **`0x0284`（bit8=0）** | **378 帧 / max 9014 / crcerrs 0** |
>   | K1 ON（对照） | `0xD304` | `0x0384`（bit8=1） | 86 帧 / max **1514** / crcerrs 17 |
>
>   `0xB304` 与 `0xD304` 只差 bit14/bit13（bit8 保持 1），所以不是 PLL 位。
>   **K1 off 后 3 KB FIFO 不再溢出，9K 帧直接进环（max=9014）**。
>
>   ⇒ 根因是**平台 K1 退出延迟超过数据手册 §7.2 的 10 us 预算**，不是
>   I219「只能收 3 KB」。驱动侧有可调项：在 1G link-up 时清
>   `HV_PM_CTRL.K1_ENABLE` 并置 `Giga_K1_disable`（bit13）。
>   `pch_link_up()` 已按此修改；「环境阻塞/冷启动唯一未知」的结论作废。

判据（D0b1 通过 = 三项全过）：

1. R0.5 的 NVM 读与 Linux `ethtool -e` 逐字节一致（flash 协议自证）；
2. R0.6 的 11 条写全部 `ok`，且 `HV_PM_CTRL / I217_INBAND_CTRL / 772.16`
   回读到平台值；
3. `e1000e rx 4000` 在 B/L 流上 `frames > 0`、`non_eop = 0`、`bad_frame = 0`。

三项过了才回到 §9.1 的 `SZ_16384` 判据；否则 D0b 的结论只能写「未达成」。

失败处置（补完仍全坏，按代价从小到大）：

1. `RXDCTL` 水位从没配过（Linux 在 ICH/PCH + jumbo 时 `|= 0x3|BIT(8)`，
   `netdev.c:3290`）；
2. §1.3 的三笔 MAC 侧动作（`FFLT_DBG` / RAR→PHY / `RCTL.SECRC`）；
3. `e1000_set_eee_pchlan`（对端不广告 EEE，属低危但应补）；
4. jumbo PHY 块当前写在 **AN 之前**，Linux 写在 **link up 之后**，时序差单独评估。

一条口径修正：`device_v1_phy.cpp` 头注「PHY 段只观测、link 不是 online 的
成败条件」在 PCH 上**不成立为「可以只做最小骨架」**——PHY 平台配置缺一段，
RX 就整段不通。link 仍然不是成败条件，但「骨架完整性」是。

### 9.3 D1 — 中断 + 槽环 + 紧轮询消费者

| | D1（本轮） | D2（下轮） |
|---|---|---|
| 消费者等待 | 紧轮询（§7.1） | `block_if_equal_slot` |
| `consumer` 字段 | 恒 null | 注册/注销 |
| ISR 唤醒 | 不唤醒 | 锁内取槽 + 出锁 flush |
| deadline | 轮询里查 | 心跳线程 bump 发布游标 |

D2 的心跳线程：每 N ms 拿同一把锁 → bump `head` → 取走 `task*` →
出锁 flush。用途只有一个：`block_if_equal_slot` **没有超时出口**
（`kthread_abi.h:44`、`bq_system.h` 头注），deadline 必须由第二个唤醒者提供。

> 原「每任务时间片」提案（把硬编码 20 ms 改成 `task::slice_us`、测试线程自设 1 ms）
> **本轮不做**（裁定 13）。它要改 `resched` 那条 FIX-F3/F4/F5 交接修复路径，
> 风险与本实验无关。只有当实验矩阵真的出现「1 ms 内积压溢出 1024 槽」的证据，
> 再单独立调度器草案；D1 的紧轮询不依赖它。

---

## 10. 落地顺序（每跳可编译，目标过 TCG 摸到运行时）

| 跳 | 阶段 | 内容 | 判据 |
|---|---|---|---|
| R0 | D0a | RCTL/环/256 缓冲 + 轮询 `e1000e rx <ms> [buf]` 原始转储（不开中断） | QEMU：三种 `buf` 编码回读站住；实机：64/1514 B 的 `length` 逐项正确、`EOP=1` |
| R0.5 | D0b1 | `nvm` 层：PCH flash 读（SPT+，非 `EERD`）+ 校验和 / MAC 字自证 | NVM 读值与 Linux `ethtool -e` 逐字节一致；字和 `0xBABA` |
| R0.6 | D0b1 | `pch_sw_lcd_config()` 在 PHY 复位后回灌 + `BM_WUC_HOST_WU_BIT` 清零 | 11 条写全部 `ok`；`e1000e rx` 在 B/L 流上出帧且 `non_eop=0` |
| R1 | D0b | PCH RX 巨帧三笔（SECRC 已在 `rx_setup`；补 FFLT_DBG / RAR→PHY） | 实机四窗对照：16384 窗 9014 帧单描述符、`non_eop=0`，4096 窗分裂（`e1000e_rx_d0_draft.md`） |
| R2 | D1 | MSI RX 原因 + ISR + 槽环 + 分类计数，消费者紧轮询（不唤醒） | 中断计数与收包计数自洽；槽环 `dropped` 与 `RDT` 前进不互锁 |
| R3 | D1 | 协商协议 + 测试线程 + 位图/报告 + `rxtest start/status/stop` | 端到端压测出报告，`sent/GPRC/received` 三方对账 |
| R4 | D2 | `block_if_equal_slot` + 心跳 deadline | 小帧线速不靠紧轮询 |

R0 先轮询是照 `lifecycle_scope_draft.md:306` 已规划的 `e1000e rx <ms>`；
中断出问题时，至少“环/严格化/补货”那一半是已证的。

R0 与 R1 的先后不可交换：`SECRC` / RAR→PHY 只在巨帧路径上被检验，
如果先加它们，`SZ_16384` 本身不工作时就分不清「编码不支持」还是「workaround 写错」。
D0a 用 64/1514 B 就能判 `BSIZE` 是否生效，不需要巨帧 workaround。

R0.5 / R0.6 必须排在 R1 之前：实机 D0b 证明了 PHY 平台配置缺一段时**一帧都收不到**
（`crcerrs` 涨、`gprc` 恒 0），此时 R1 的三笔无法被检验。

---

## 11. 未决

1. **`SZ_16384` 在 I219 上是否真工作**（D0 的全部目的，§9.1）。
   QEMU 与实机要分别过；失败即路线变更（退 4K + EOP 链），需设计方拍板。
2. **槽环 depth**：1024 是测试期慷慨值；D2 落地后按实测收缩
   （小帧线速紧轮询下 256 已够）。收缩前先看 R2/R3 的 `ring_dropped` 实测值。
3. 中断合并（`ITR`）是否需要在 RX 压测时关闭——当前 `ITR` 只服务 TX，
   RX 走“关源→扫空→开回”的天然合并，暂不动。
4. **D0b1 的归因是否充分**（§9.2，2026-11-29 实机暴露）：补完 11 条
   NVM 扩展配置写之后 RX 是否立刻恢复。若仍全坏，按 §9.2 的失败处置
   逐条排查，**不要**回头怀疑 `SZ_16384`——那一条到现在还没被检验过。

已关闭（2026-11-29 设计方拍板）：

- ~~`stream = 5` 正式占号 vs test-local~~ → **test-local**，不过早设计（裁定 10）；
- ~~`rx_end` 是否必发~~ → **必发**，本轮假设它自身不丢（裁定 11，§6.1）；
- ~~调度器「每任务时间片」~~ → **暂不做**，除非实验矩阵暴露 20 ms 粒度污染判据
  （裁定 13，§9.3）。

