# r8169 TX / RX 分离压测设计草案

> draft — 2026-12-01
> 设计方定方向：**不再用 fullmem_dump 当第一跳验收；TX、RX 分别压**。
> TX 压测照 `e1000e burst` 的形态设计；LpVice 实体机测试走顺序 kshell 脚本引擎。
> 关联：`Docs/r8169/dump_throughput_draft.md`（fullmem_dump 的失败复盘）、
> `Docs/NIC_I219/e1000e_i219_tx_execution_board_draft.md` H3.1/H3.1.1、
> `Docs/kshell_v2/SCRIPT_FRONTEND_DRAFT.md` §2.5（job_wait_ms）、
> `Docs/r8169/tx_ping_m2_draft.md`（现有人工 TX 探针）。
> 机器事实、原始日志、对端计数只进 `real_mechain_test` 仓。

---

## 0. 一句话

`r8169 dump mem` 同时压 TX、RX、SpDB 协议与 ACK 引擎，任何一环出问题都
无法归因；它是**集成测试**，不是第一跳。第一跳必须是：

```
TX 压测：只有我方发，对端只收 / 只计数
RX 压测：只有对端发，我方只收 / 不碰 TX
```

两者都做成 **kshell 后台作业**，由顺序脚本引擎逐条等待、逐条取证。

---

## 1. 为什么 fullmem_dump 不能当第一跳（复盘口径）

`Docs/r8169/dump_throughput_draft.md` 里已经出现过的形状：

- 同一 boot 内跑过两次大转储之后，后续不管什么帧长都塌；帧长不是自变量，
  `boot 内第 N 次 dump` 才是 —— 说明状态在 TX/RX/协议三者之间串了；
- 1.5k 档 300 µs/帧、9k 档 89 µs/帧，链路长期空转，但 `undrn=0`；
- `dump stop` 超时收不回来，线程卡在 `tx_wait` 的无超时阻塞上。

这些现象里，**TX 环回收、RX 环回收、ISR 唤醒、协议 checkpoint 往返**四个
候选混在一起。fullmem_dump 只适合在 TX/RX 各自单压都通过之后，用来回答
"合起来还能不能跑"。

因此本草案把 fullmem_dump 降级为：

- 不进入第一跳验收脚本；
- 不作为吞吐数字的来源；
- 保留命令与代码，等 TX/RX 单压各自有稳定基线后再作为集成项。

---

## 2. e1000e TX 压测解剖（照抄什么，不照抄什么）

`e1000e burst <len> <n>`（`cff7df6` 前的 `e1000e_kshell_burst.cpp`）的骨架：

| 设计点 | e1000e 做法 | 为什么有效 |
|---|---|---|
| 作业模型 | 起一个 per-job kthread，命令立即返回 | shell 线程不被阻塞；脚本能继续下一条；`status` 可随时收割 |
| 分块 | `cap = tx_free_slots()` 现场取，`take = min(剩余, cap)` | 不把 `tx_desc_count - 1` 写死成契约，环换了也不用改压测 |
| 帧缓冲 | 专用 DMA 区，**每帧独立物理地址** `pa + i*len` | 批内帧不再逐字节相同，对端丢帧可归因到具体帧 |
| 序号 | 偏移 14..17 大端 32 位 seq，每帧不同 | 对端 pcap / 计数器可判 gap / dup / 乱序 |
| 等待 | 只等块尾一个完成，不等每一帧 | 环按序回收，块尾完成 ⇒ 块内全部完成；省掉 N-1 次唤醒 |
| 进度 | 每 256 帧一行，收尾一行汇总 | 日志有界；卡死时最后一行能定位到块号 |
| 失败 | `free_slots==0` 直接失败收尾，不忙等 | 环卡死时把现场留在日志里，而不是挂住整台机 |
| 判据 | 本侧 `frames_completed` + 对端计数 + tally | 双侧对账，避免"自己说自己成功" |

不照抄的部分：e1000e 的 `batches_completed / reclaimed_slots / tx_irqs` 是它
自己的统计面；r8169 对应的是 `tx_current()` 的
`submitted / completed / full_waits / doorbells / rekicks / in_flight` 与
`rmon` 的 `tx_packets / tx_errors / tx_aborted / tx_underrun`。

---

## 3. r8169 TX 压测设计（H1）

### 3.1 命令面

```
r8169 tx burst <len> <n> [--no-merge] [--dst <mac>]
```

- `len`：帧长（不含 FCS），范围 **60..9014**。60 是最小以太帧；
  9014 = 9000 MTU + 14 B 头。9K 需要两侧 MTU 都到 9000，脚本里单独一组。
- `n`：总帧数，范围 **1..65535**（单条命令内），压测总量靠脚本多行拼；
  `n` 不设 4096 那种硬上限 —— r8169 环 256，分块后总量与环无关。
- **默认合并门铃**（`tx_submit_many()`，整块一次 `TxPoll`）；
  `--no-merge` 退回逐帧门铃，用于 A/B 对照。默认值按设计方 2026-12-01 拍板。
- `--dst <mac>`：目的 MAC，默认广播 `ff:ff:ff:ff:ff:ff`。需要单播时显式给，
  避免依赖对端邻居表 / ARP。
- 设备必须 `online` 完全体（TX ready + MSI-X armed）。未 ready 直接失败，
  不自动 `online`（压测只压一件事）。

配套只读命令：

```
r8169 tx stats          # 现有：TX 通道计数
r8169 tx job            # 作业快照：id / state / done / blocks / rc
r8169 rmon              # 现有：tally 计数，第二次调用打 Δ
```

### 3.2 作业模型（顺序引擎的接口）

TX burst **必须是后台作业**，不能像现有 `tx ping` 一样在 handler 里阻塞循环：

- 命令 handler 只校验参数 → `job_launch()` → 立即返回；
- 作业体在 kthread 里执行分块提交；
- 作业状态挂到 **kshell 作业注册表**（`kshell_v2_job_register`），
  `pending()` / `result()` 非阻塞；
- 顺序脚本引擎在下一行命令前自动 `kshell_v2_jobs_wait(job_wait_ms)`，
  于是脚本天然满足"上一条压完再发下一条"。

约束：

1. **同一时刻只允许一个 TX 作业**；新命令遇 pending 直接 BUSY，
   不排队、不等待（与 e1000e 单设备单作业同口径）。
2. 作业 pending 时，会动设备的命令（`offline` / `msix off` / `dump mem`）
   必须拒绝，理由写进错误行。
3. 单条作业时长**不写死 30 s**：`kshell.script.job_wait_ms` 是显式参数
   （毫秒），按线速推断后写进本轮的 boot 配置 / 脚本包。推断口径：
   `线上时间 ≈ n × (len + 24) × 8 / 1e9` 秒（24 B ≈ 前导/IFG/FCS 余量），
   等待预算取 `线上时间 × 1.5 + 5 s`。例：1 Gbps、1514 B、100 万帧 ≈ 12.3 s
   线上时间，预算取 ~23.5 s。总量超过单次预算时用多行 `tx burst` 拼。
   脚本作者负责让每条作业落在自己的等待预算内，不靠引擎兜底。
4. `offline` 入口先检查 TX 作业 / dump 线程 / worker，任何还活着都拒绝。

> 现状缺口：r8169 目前**没有任何** `kshell_v2_job_register`。`dump mem` 起了
> 线程却没登记，顺序引擎不知道它在跑。H1 把 TX burst 作为第一个登记的作业；
> `dump` 的登记另开一笔，避免混改。

### 3.3 分块契约

```
剩余 = n；done = 0；blocks = 0
while 剩余 > 0:
    cap  = tx_free_slots()              # 现场值 = ring - in_flight - 1
    if cap == 0: 失败收尾（打印 done/n、blocks、tx stats）
    take = min(剩余, cap, kStressMaxBlock)
    填 take 张描述符 → tx_submit_many / 逐帧 tx_submit
    只等这一块的**最后一张** cookie（tx_wait）
    剩余 -= take；done += take；blocks += 1
```

- `tx_free_slots()` 是 H1 新增的只读接口：`kTxDescCount - (cur - dirty) - 1`。
  与 e1000e 的 `tx_free_slots()` 同义，扣掉"永远留一个空槽"。
- `kStressMaxBlock` 取 255（= `kTxDescCount - 1`）只作数组兜底；正常 `take`
  由 `cap` 决定。
- 只等块尾：r8169 的 `tx_reap_isr()` 按 `dirty..cur` 顺序写回 cookie，
  块尾 `done` ⇒ 块内全部完成。这是**环按序回收**的推论，不是偷懒。
- `tx_submit_many()` 中途失败时，已交出的帧照样敲门铃（现有实现），
  调用方不再等这些帧；作业以失败收尾并把 `posted` 打进日志。

### 3.4 帧缓冲与序号

- 每帧独立物理地址：`base_pa + i * len`。缓冲一次性 `dma_alloc`
  `kStressMaxBlock * len`（9K 时 ≈ 2.3 MiB），作业开始时分配、结束时归还。
- 帧内容：
  - 12 B 目的/源 MAC（源用 `MAC0/MAC4` 读出的本站地址）；
  - 偏移 12..13：`0x88B5`（与现有测试帧一致，对端好过滤）；
  - 偏移 14..17：**大端 32 位 seq**，全作业单调（`done + i + 1`）；
  - 偏移 18..len-1：固定图案 `0x40 + (i & 0x3F)`。
- `len < 18` 时不写 seq，日志标 `seq=off`（实际最小 60，正常不会触发）。

### 3.5 日志契约（CI grep 用，字段顺序固定）

作业线程不能直接用命令切片（sink 只在命令上下文绑定）。H1 的取舍：

- 作业往**画板文本环**写进度（复用 `board_log_at` / `board_pop`，
  `r8169 tx job` 在命令上下文吐出）；
- 同时用 `klog::printk` 写一行收尾，保证串口 / 持久环有锚点。

契约行：

```
[r8169] tx burst: start id=<id> len=<len> n=<n> merge=<0|1> dst=<mac>
[r8169] tx burst: progress done=<d>/<n> blocks=<b>
[r8169] tx burst: done len=<len> n=<n> blocks=<b> frames=<done>/<n>
        elapsed_ms=<ms> fps=<fps> merge=<0|1>
[r8169] tx burst: stats submitted=<n> completed=<n> in_flight=0
        full_waits=<n> doorbells=<n> rekicks=<n> not_contig=<n> bad_len=<n>
```

失败时最后一行改为：

```
[r8169] tx burst: failed at blocks=<b> done=<d>/<n> free_slots=<f> rc=0x<kurd>
```

### 3.6 验收判据（TX 单压）

本侧（`r8169 tx stats` / `r8169 rmon`）：

- `submitted == completed == n`，`in_flight == 0`；
- `not_contig == 0`（DMA 缓冲本来是连续的；非 0 = 提交路径给错地址）；
- `bad_len == 0`；
- `full_waits` 允许非 0（环满时按设计阻塞），但 `rekicks` 不应持续 ≈ 帧数；
- `rmon` Δ：`tx_packets == n`，`tx_errors == 0`，`tx_aborted == 0`，
  `tx_underrun == 0`。

对端（PSLaptop / stock Linux，人工或脚本）：

- 计数增量 == `n`；
- seq 检查：`gap == 0`、`dup` 只允许出现在测试脚本的 linger 模式，
  乱序不计失败但必须记录；
- 坏 FCS 只允许出现在 9K 组，且必须单独列账。

任一侧对不上就不算通过；先看 `rmon` 定位"发没发出去"，再看对端定位
"线上丢没丢"。

### 3.7 失败指纹

| 现象 | 先查 |
|---|---|
| `free_slots=0` 且 `in_flight` 不降 | 环没被 MAC 消费：`TxPoll` / `ChipCmd.TxEnb` / 链路灯 |
| `completed` 落后 `submitted` | ISR 没扫或没唤醒；`tx_reap_isr` 的补敲是否触发 |
| `tx_underrun` 增长 | 9K + `EarlyTxThreshold` 组合；用 `r8169 mxpkt` 扫阈值 |
| 本侧全对、对端少帧 | 线上 / 对端 RX；再跑 RX 单压区分 |
| 8K 以上坏 FCS | 我侧 TX FIFO 截断；看 `rmon` 是否仍报 0（手册说残帧不计） |

---

## 4. r8169 RX 压测设计（H2，与 TX 解耦）

RX 单压时**我方不发任何数据帧**，只让对端按已知 seq 打流，我方只收。

### 4.1 命令面（草案）

```
r8169 rx window <ms> [--expect <n>]
```

- 同样做成后台作业：窗口内只轮询/统计，不碰 TX；
- 统计口径复用 `poll_test` 的 `blj_collector`：按 `rx_probe` 的 `cls/seq`
  记 `got / len / gaps / dups / err_mask / foreign`；
- 收尾输出 `rx: window ms=... got=... gaps=... dups=... err=... rmon Δ`；
- 对端发送器与 TX 压测共用帧格式（`0x88B5` + 偏移 14..17 seq），
  只是方向反过来。

### 4.2 验收判据

- 本侧描述符 `err_mask == 0`（`RxCRC/RxRUNT/RxRES/RxRWT` 全 0）；
- `rmon` Δ：`rx_packets` 跟上对端发送数，`rx_errors == 0`；
- `gaps == 0`；`dups == 0`（除非对端明确 linger）；
- `foreign` 只应来自背景广播，且对端用独立 ethertype 时 `foreign` 应为 0。

### 4.3 与 TX 压测的边界

- RX 窗口期间不主动发帧；需要 ACK / 控制帧的协议（SpDB memdump）不参与；
- RX 压测只回答"环 + ISR + worker + 订阅者"这条链，不回答 TX；
- fullmem_dump 放在两者都通过之后，作为集成项。

---

## 5. LpVice 实体机：顺序 kshell 执行引擎

实体机无人值守测试不再手敲命令，统一走 initramfs 里的顺序脚本
（`kshell.script.path`），由 `src/kshell_v2/kshell_v2_script.cpp` 前端执行。

### 5.1 已有机制

- 一行一条命令，无变量 / 分支 / 循环；
- 每行前调用 `kshell_v2_jobs_wait(job_wait_ms)`：先 `log flush`，再以 10 ms
  步长等已注册作业完成；超时只记一次，然后继续；
- 收尾 `##SCRIPT_DONE##` → 审查窗口 → `log flush` → 真机强制 `reset`。

### 5.2 r8169 侧要补的

1. **作业登记**：TX burst 调用 `kshell_v2_job_register({name="r8169",
   pending, result, ud})`；启动新作业时 `kshell_v2_job_reset_wait("r8169")`。
2. **只读收尾命令**：脚本在 burst 之后固定跟
   `r8169 tx stats`、`r8169 rmon`、`r8169 tx job`，把结论写进同一份日志。
3. **禁止并行**：作业 pending 时拒绝 `offline` / `dump mem` / `msix off`，
   否则顺序引擎超时后继续执行会把设备拆在作业脚下。
4. **脚本包**：`scripts/kshell/r8169_tx_stress_{64,1500,9000}.txt`，
   每组总时长压在 30 s 内，用多行拼总量（与 e1000e 压测脚本同法）。

### 5.3 脚本骨架（TX 64B 示例）

```
log status
log flush
kglog

r8169 online 3:00.0
r8169 tx stats
r8169 rmon                    # 基线

r8169 tx burst 60 4096
r8169 tx stats
r8169 tx burst 60 4096
r8169 tx stats
r8169 rmon                    # Δ
r8169 tx job
kglog
log flush

r8169 offline
kglog
log flush
```

> 注：BDF 与对端 MAC 随机器不同，脚本里用占位/由构建期配置注入；
> 机器事实不写进 kernel 仓。

---

## 6. 落地跳次（每跳单独 commit、可编译）

| 跳 | 内容 | 判据 |
|---|---|---|
| H1a | `tx_free_slots()` 只读接口 + `tx_stats` 暴露 | 编译过；不改变现有行为 |
| H1b | TX burst 作业体 + `r8169 tx burst` + 作业登记 | TCG 编译过；本侧 `submitted==completed` |
| H1c | 进度/收尾日志契约 + `r8169 tx job` | 日志字段固定，CI 可 grep |
| H1d | 三组实体机脚本 + 对端计数口径 | LpVice 实机跑完 `##SCRIPT_DONE## status=OK` |
| H2a | RX window 作业 + 统计 | 与 TX 互不干扰 |
| H2b | RX 实体机脚本 | gaps/dups/err 判据 |
| H3 | fullmem_dump 集成复跑（可选） | TX/RX 基线都稳定后 |

重构与功能分开：H1a 是纯接口新增，H1b 才是压测功能；不要在 H1b 里顺手改
`tx_wait` 的超时语义（另开 bugfix）。

---

## 7. 本草案不做的事

- 不改 `tx_wait()` 的无超时语义（这是现有失败形态，另开修复）；
- 不改 fullmem_dump 的协议与实现；
- 不在 TX 压测里做 ACK / 重传 / 协议校验；
- 不做多队列 / RSS / TSO / 多设备并发压测；
- 不把机器 MAC / IP / BDF 写进代码或脚本模板。

---

## 8. 已拍板（2026-12-01）

1. 命令名：`r8169 tx burst <len> <n>`（挂在 `tx` 子命令下）。
2. 默认合并门铃；`--no-merge` 退回逐帧。
3. 作业等待时间走 **显式参数** `kshell.script.job_wait_ms`（毫秒），
   由脚本/配置按线速推断后写入；不在驱动里写死 30 s。

## 9. 仍待确认

1. RX window 的窗口上限与对端发送器归属（是否共用 e1000e 的 peer 脚本）；
2. `n` 上限 65535 是否长期够用（更大总量继续靠多行拼）。


## 10. 落地记录（2026-12-01）：`tx burst` 作业 + 命令内有界等待

第一跳没有按 §3.3 的分块契约实现，而是刻意用**逐帧**的
`send_frame_async(1) + tx_wait_on`：

- 压测目标是「阻塞等待被唤醒」这条路径。按块等只会把 `tx_wait_on` 的调用
  次数压到 `n/255`；逐帧等才能把它走满 n 次。
- 分块合并门铃（默认路径）留给后续吞吐基线，不在本跳混入。

### 10.1 命令面（设计方两轮拍板后的形状）

```
r8169 tx burst <len> <n> [wait_ms]   # 启动作业 + 本条命令内有界等待 + verdict
r8169 tx job                          # 只读快照（复查用，不再负责收割日志）
```

关键点是**这条命令不是甩手异步**：

1. handler 校验参数 → `job_launch()`（起 per-job kthread）→ 立即进入观测位；
2. **等待预算按 1 Gbps 线速推断**：`线上时间 ≈ n × (len + 24) × 8 / 1e9`，
   `wait_ms = 线上时间 × 1.5 + 5 s`（§3.2 的口径），可用第 4 参数显式覆盖；
3. shell 只做 `kthread_sleep(10 ms)` 分片等 —— **不忙等、不 join、不碰 TX**；
   无界的 `tx_wait_on` 一定在作业线程里；
4. 等到收尾 → 打 `PASS ... frames=n/n`；等不到 → 打
   `FAILED timeout ... frames=done/n ... tx_head_opts1 / IntrStatus / IntrMask`
   并把作业标成 failed。**不把「挂死」说成「还在跑」**。

### 10.2 日志：把打印器交给作业体，不复造静态文本环

作业体接受 kshell 传来的**日志打印器引用**（`kthread_creating_package.args[0]`
→ `tx_burst_body(void* arg)`），行落进**发起命令的 `exec_log_slice`**：
命令一返回，kshell 核心就把整片 commit 进环 / 落盘，作业过程与 verdict
天然在同一条 run 里。因此**不再需要** e1000e 那个 8 KiB 静态文本环 +
`status` 收割的轮子。

`exec_log_slice` 的头注写死了「单线程 by construction、无锁、禁止在其它
线程上触碰」，所以跨线程必须补**唯一的门**（`r8169_kshell_job.cpp` 头注）：

- 门 = 静态单作业对象上的 `lock + slice`；作业线程写切片前先拿门；
- 命令返回前 `job_printer_detach()` 拿门把 `slice` 置空，此后作业线程再也
  碰不到切片；
- 命令自己的结论行在 **detach 之后**才打 —— 切片上每个时刻只有一个写者。

另外作业行**恒**先落 `klog::printk` 持久环（kglog 取证通道），切片只是
第二份；交接期丢了切片行，证据也还在。

### 10.3 隔离铁律

- 无界阻塞只在作业 kthread；handler 永不 join；
- 单设备单作业：作业 pending 时 `online` / `offline` / `tx` / `txb` /
  `txpoll` 一律拒绝（BUSY），不排队、不等待；
- 前端仍登记 `kshell_v2_job_register("r8169")`：作业若在预算内没收尾而
  命令已经返回，下一行命令前前端会先 `log flush`（证据落盘）再继续，
  `kshell.script.job_wait_ms` 置 0（真正的等待已由 `tx burst` 自己管）。

### 10.4 第一次实机跑（3 组 × 3000 帧）

9K 组 `PASS frames=3000/3000 elapsed=342 ms`，`wait_ms=5324` 是按线速算出来
的（实际只用了 6% 的预算）；1.5K 组在第 530 帧睡死，`FAILED timeout` 在
**5.07 s** 就给出（改造前要等 50 s），指纹与之前一致：`batches = 已完成 + 1`、
`free = 254`、批尾 `DescOwn` 已清零而 `IntrStatus` 的 TxOK 仍挂着、ISR 计数
不再增长。`stuck` 每帧 +1，说明 OWN 写回滞后于 TxOK 是常态。

作业隔离在这种情况下生效：shell 继续跑完后续命令，`offline` 被 BUSY 正确
拒绝，脚本以 `finish=RESET` 收尾，没有把整条 kshell 线程带死。

原始读数与日志见 `real_mechain_test` 仓；kernel 侧只记机制。

### 10.5 修复记录（2026-12-01）：A2′ + B 组

**A2′（ISR ack 纪律，commit 6a85c4d）**

丢中断的第一个变体（实机指纹 `intr=0x0004`、ISR entries 冻结）：事件 B 在
「读 IntrStatus」与「W1C」之间置位时，事件 A 的位还高着，B 的置位不产生
上升沿（中断行已高）；W1C 只清 A 读到的位 → 行被 B 撑住永远不落下 → 之后
再无新边沿。手册只给了 W1C 语义，没写这个竞态；Linux `rtl8169_interrupt`
的形状是 `read → rtl_irq_disable → … → ack → (poll 末) rtl_irq_enable`。

我们的 ISR 现在照抄这个形状：读 st → `IntrMask=0`（强制行落下）→ 回收/唤醒
→ W1C 只清读到的位 → 探针读一次 IntrStatus（`ack_window_events`）→ 最后
恢复 `IntrMask`。处理窗口内新到的事件在重新 arm 时补发，不再丢。
`isr_teardown` 在等 in-flight 归零后再断言一次 `IntrMask=0`。

实机（1.5K×3000 逐帧）：`PASS frames=3000/3000 elapsed=116 ms`，
`ackwin=5`（孤儿窗口命中 5 次，全部被补发救回）。此前后同脚本在 483/530/342
帧必挂。

**B 组（配置对齐 Linux 7.3.5，commit 8847489）**

A2′ 之后 64B 仍挂，但指纹不同：`intr=0x0000`、批尾 OWN 已清、`stuck` 每帧
+1 —— TxOK/TDU 事件都已被本轮 ISR 消费，而描述符写回还没落地，之后再无
事件来救（Linux 有 RX/链路事件与 tx 超时兜底，我们没有；那是 A1，属 RX
业务的结构性补齐）。

配置侧补齐了 8 项（细节见 commit message）：
`B1` ERI FIFO 尺寸 + pause 门限（开了 `TXCFG_AUTO_FIFO` 却从没写配套值）、
`B2` `rtl_hw_start_8168h_1` 整段（EPHY 表 / 包过滤器 / ERI / DLLPR / MAC OCP
尾段）、`B3` `rtl_hw_init_8168g`（probe 期 MCU 握手）、`B4` `rtl_pci_commit`、
`B5` CPlusCmd、`B6` 关 EEE + OCP 0xe048 TX-idle、`B7` 门铃补敲（8168
"TxPoll requests are lost when the Tx packets are too close" erratum）、
`B8` arm 顺序（`IntrMask` 最后一条写，掩码补 LinkChg）。

实机效果：64B 的 `stuck` 从 6001（每帧 +1）降到 **7**，`irqs` 从 ~2/帧降到
~1/帧；`rekick=7` 与 `stuck` 完全对应。3 档矩阵 9K/1.5K/64B 全部
`PASS`（9000/9000 帧）。

### 10.6 仍未做

- A1：多事件源 / tx 超时看门狗（属 RX 业务的结构性补齐，设计方暂不指望）；
- RX 环 / 排空 / 软件栈：按设计方口径留到压测之后。

### 10.7 修复记录（2026-12-02）：批量提交改 A/B 双缓冲流水

**问题（设计方指出）**：`tx batch` 旧写法是「一次 `send_frame_async` 灌满
255 槽 → 阻塞在批尾」。等价于**每轮必须把环排空到 0 才补货**，排空瞬间
TX 引擎手上无帧，DMA 停摆；空档是结构性的，与帧长无关。

**测算（旧写法的实机日志）**：9K 每轮 255 帧实测 25.5 ms，线上应占
18.4 ms，差 ≈ 7.1 ms/轮（≈28%），且进展完全线性、无恶化 —— 说明不是
「越来越慢」，而是每轮一个固定空档。

**改法**（设计方拍板 A/B 双缓冲；块大小按**线上时间**而非固定帧数）：

- 环分 A/B 两块，各 `chunk` 帧；`chunk` 由 5 ms 线上时间反算
  （`chunk_frames_for_len()`），上限 `kBatchMax / 2 = 127`（两块合计
  不越过后台 255 槽）。**不能写死 64 帧**：64 帧在 9K 上是 4.6 ms，
  在 60 B 上只有 44 µs —— 比一次唤醒延迟还短，同一帧数在不同 len 下
  差 100 倍。
- 先 A、B 各灌一批，之后「等最老的那块 → 立刻补它的货」严格交替。
  环里因此始终至少有一整块在飞。
- 必须等**最老**块：`tx_reclaim_core` 从 `next_to_clean` 按批 FIFO 回收，
  等最新一批等于等全部排干，会退化成旧行为。A/B 交替天然是 FIFO 序。
- 帧池按 `stages × chunk × len` 申请，每块一块独立物理区，块被
  `tx_wait_on` 确认整块归还后才复写（否则硬件 DMA 读到被覆盖的内容）。
- 逐帧模式（`batch_max == 1`）保持原语义：`stages=1、chunk=1`，与旧版
  逐帧压测完全一致（保留 620 Mbps 那条基线）。
- 失败路径不归还帧池：`tx_wait_on` 无超时，作业放弃时可能仍有批次在飞，
  归还等于让硬件 DMA 写进可能已被复用的页 —— 宁可漏一块。

**新增诊断**：汇总行后的 `split submit_us=… wait_us=… wire_ideal_us=…
ratio_x100=…` 把「CPU 补货」与「线上时间 + 空档」分开；`ratio_x100=100`
即在 1 Gbps 线速，>100 就是有空档或跟不上。

**实机效果**（数值与原始日志在 `real_mechain_test/logs/`）：

| 组 | chunk | 结果 | ratio_x100 | submit_us | wait_us |
|----|-------|------|------------|-----------|---------|
| 9K | 69 | PASS | 121（≈826 Mbps） | 4.03 s | 10.52 s |
| 1.5K | 127 | PASS | 107（≈932 Mbps） | 9.00 s | 3.87 s |
| 60 B | 127 | FAILED timeout（40% 帧） | — | — | — |

9K 从旧写法的 ~646 Mbps 提到 ~826 Mbps（+28%），并且**第一次在 15 s 预算
内跑完**；1.5K 跑到 93.5% 线速。环排空空档这一项已被消掉。

**新瓶颈（本轮读数指向）**：

1. **补货是 CPU 侧的**：`submit_us` 在 9K 占 4.03 s、1.5K 占 9.00 s。其中
   `build_frame()` 每帧把 9 KB 载荷逐字节重写一遍（`-O0` 下宿主实测
   5.4 µs/帧），而 99.9% 的字节每轮都相同 —— 纯浪费。下一步应改为
   「整块预填一次、每帧只补 4 B 序号」。
2. **每帧一次中断**：三组的 `irqs` 都 ≈ 帧数（1.5K 组 12.9 s 内 97 万次，
   ≈75 kHz），大量 ISR 进来只 `tx_stuck_polls +1` 后 stall。小帧要接近线速
   必须先做中断合并（`IntrMitigate`）——**设计方决策项，本轮不动**。
3. **超时作业仍不可收割**：60 B 组超时后 `worker_alive=1`，后续命令
   `BUSY`、`offline: BUSY`。`tx_wait_on` 无超时是设计定的，所以「卡住的
   作业怎么收尸」需要单独设计（kill kthread / 有界退出），本轮未做。

