# 指针版 block_if_equal / 句柄系统退役 — 设计草案

> 最新版 — 2026-11-06
> **草案**：设计方一句话即可覆盖，不视为契约；升 `_spec.md` 需过编译 + 测试 + 冷却。
> 每一跳的决策上下文在 git log（一跳一 commit），本文件只写「当前最新结论」。

---

## 一、结论（当前最新）

1. `block_if_equal` 的 arg0 从 `bq_id_t`（进全局容器查表）改成**等待队列本体指针**
   `task_wait_queue*`（2026-12-10 起节点内嵌 `task::wait_node`、零分配）。热路径不再吃 `container_lock` 读锁 + `rb_map::find`，
   顺带消灭两个既有坑：`bq_alloc` 失败返回 0 与「0 是合法 id」的哨兵冲突、
   `q==nullptr` 后仍无条件 `*q` 的空指针解引用。
2. `Ktemplats.h` 保持**纯容器库的原子性**（设计方 2026-11-06 明确否决把锁掺进去）：
   带锁组合体单独成头 `src/include/Scheduler/wait_queue.h`（util 层只留纯锁/容器，不依赖 task）。
3. 新增第 4 参 `wait_type`（`task::event_type_t`，走 rcx）。汇编零改动：
   `KTREAD_CALL_TEMPLATE` 只置 `rax=调用号` 后 `int 226`，参数寄存器原样进帧；
   `vec_demux_common` 的 15 GPR 存帧序与 `x64_standard_context_v2` 布局一致。
   这一参同时修掉一个既有 bug：旧版读 `block_queue::queue_event`，而 `enable_queue`
   全仓库零调用者 → 该字段恒为默认值 0（= `init`），**所有旧路径等待者事件都被记成 init**。
4. **取消 5s 超时兜底**（设计方决策）：`bq_timeout_sweeper` 靠全局容器枚举队列，句柄系统
   退役它就没腿；更根本的理由是——超时自扫本就是「中断 CI 自动化水平不够高」时代的补丁，
   现在 ai 时代先过模拟器再上实机、中间可以塞大量 CI，不再需要它兜底。
   代价：丢唤醒 = 任务永久挂起，防线整体移交 CI。
5. NVMe `block_queue` 从 CQ 下放到每个 SQ（每 SQ 已有自己的 `block_tokens[]`，再补自己的
   等待队列），谓词与守护锁不再跨结构借锁（今天是「SQ 的数据用 CQ 的锁护」）。
   **后续（2026-11-25）**：NVMe 再下放到「每 cid 一个 `task*` 单槽」，
   `sq_complex_t::wait_queue` 已不存在，见 `Docs/Drivers/NVMe/per_cid_waiter_draft.md`。
   本节其余内容仍描述 i8042 在用的 `task_wait_queue` 指针版。
6. 句柄系统整体退役（已完成，2026-11-06 第 4 跳）：`container` / `container_lock` /
   `bq_id_t` / `bq_alloc` / `bq_free` / `next_will_alloc_qid` / `block_queue` 全部删除，
   连 `block_if_equal_byqid`（调用号 6）与 `bq_timeout_sweeper` 一起走。
   现存只剩：`task_wait_queue` + `block_if_equal`（调用号 7）+
   `bq_pop_all` / `bq_flush_pending` 两段式。

## 二、不变量（后续每一跳都必须守住）

1. **判谓词 + 入队在同一把锁内，且与唤醒侧互斥**：唤醒侧「锁内 `bq_pop_all` → 出锁
   `bq_flush_pending`」，等待侧「锁内读谓词 → `set_blocked` → 入队」。两段互斥 ⇒ 不存在
   「读到旧 token 且没被 pop 到」的丢唤醒窗口。**这是无超时兜底之下唯一的正确性防线**
   （见 `Docs/LockDiscipline.md` §七.5），不许为缩短临界区把它拆成两段加锁。
2. **谓词重判循环保留**：per-SQ ≠ per-cid，同一 SQ 多笔在飞（尤其 admin qid=0 全局共享）
   时伪唤醒仍在，调用方必须 do/while 重判，不许「醒来直接当成功」。
3. **队列生命周期**：队列析构前必须断言 `empty()`；`NVMe_Controller::offline` 先排空
   等待者再释放 `sqs[]`。i8042 各队列 `new` 后永不 `delete`，暂不涉及。
4. **返回值整字赋值**：0 = 谓词已翻、没等；1 = 阻塞后被唤醒。禁止位掩码——rax 进函数时
   是调用号，历史坑（`res=6` 被读成超时）见 `kthread_interfaces.cpp` 旧版注释。
5. 队列必须先于等待者存在；null 队列 = 调用方编程错误，`panic_v2` 而不是吞成假成功。

## 三、迁移计划（一跳一 commit，每跳 g++ 可编译 + TCG `RESULT=KSHELL`）

| 跳 | 内容 | 状态 |
|---|------|------|
| 1 | `locked_list` + 指针版签名（调用号 7）+ 旧版改名 `block_if_equal_byqid`（6）+ **i8042 LED worker 试点** | ✅ 2026-11-06 |
| 2 | **i8042 中断 handler 与线程消费者**：analyzed / char / text_input 三个订阅队列切指针（IRQ 唤醒侧 + 线程等待侧），删对应 `_qid`；新增 `kbdinject` / `kbdcons` 测试入口 | ✅ 2026-11-06 |
| 3 | NVMe：cq 等待队列下放 per-SQ，中断改「先发布后唤醒」两段式（补独立 `cq_lock` 护环状态） | ✅ 2026-11-06 |
| 4 | 拔 `container` / `bq_alloc` / `bq_free` / `container_lock` + 超时扫描退役 + 删 `block_queue` 死代码（含 i8042 scancode 死队列）**+ 顺带删 `block_if_equal_byqid` 与调用号 6** | ✅ 2026-11-06 |
| 5 | ~~删 `block_if_equal_byqid` 与调用号 6~~ | 并入第 4 跳（见下） |

**顺序说明**：曾讨论「先去超时、再上指针」。实际执行选了「指针先上」——新路径本就不带
超时，旧路径的超时随句柄系统在第 4 跳一并退役，这样并存期间新旧两套只差「指针 vs 句柄」
这一个变量，试点出问题好二分。试点选 `i8042_led_worker`：单线程、无并发提交、失败只表现
为 LED 不亮，最容易判定新路径死活。

**跳序调整（2026-11-06，设计方指示）**：原计划第 2 跳做 NVMe，实际改为先把 i8042 全部
订阅队列迁完（中断 handler 唤醒侧 + 线程消费者等待侧）。理由：i8042 是「真 IRQ 上下文
pop `locked_list`」的唯一现成试验场，且其三个消费者线程结构简单；NVMe 的 per-SQ 下放
牵动环状态锁重排（`cq_lock`），留在下一跳整块做。

**第 5 跳并入第 4 跳（2026-11-06）**：原计划把「删 `block_if_equal_byqid`（6 号）」留成
单独一跳，前提是「最后一批调用点迁完」。实际上第 3 跳之后它已经零调用者，而它的实现
必须经 `container` 查表——容器一拔，这个函数就没有实现的可能。于是「删容器」和「删
byqid」只能是同一跳，硬拆会让中间态不可编译（违反 §7.4 bisect-safe）。

## 四、第 1 跳验证记录（2026-11-06）

- 编译：源码内 `make kernel_resources` 零错误（g++）；`readelf -SW` 无 `.ltext`；
  `nm` 见 `block_if_equal` / `block_if_equal_byqid` / 两个 cppenter 均就位。
- 冒烟：`dev_tools/tcg-trace/tcg-trace.sh` → `RESULT=KSHELL`。
- 无人值守 kshell（`dev_tools/kshell-ci`，kbdstatus / kbdled ×5 / hpet / exit）全通、无 PANIC。
- **gdb 停点直读队列本体**（`i8042_led_subscriber_queue`，非计数器间接推断）：
  - 驻留态：`m_size=1`、`task_state=blocked`、`current_event=wait_other(7)`
    —— 7 是第 4 参落地的直接证据（旧路径恒为 `init=0`）；
  - `kbdled` 之后：`m_size=0` 且 `i8042_led_dirty` 归零 —— 该位**只有 worker 的处理体会清**
    （写者仅 `request_led` 置真 / worker 置假），即唤醒路径真的把 worker 放了出来；
  - 随后 `m_size` 回 1 重新驻留 → 阻塞/唤醒闭环可重复；
  - 还采到一次 `qlock=1, m_size=0`：worker 被冻结在「持锁判谓词后、入队前」，
    正是不变量 1 的现场证据；其余停点 `qlock=0`，锁未泄漏。
- **计数器盲区（记下来免得下次误判）**：kshell 的 `LED ok/fail` 对 worker 不可见——worker
  与 kshell 直下发撞 `i8042_led_busy` 时静默 return 且不计数。故判据用 `dirty` 位 + 队列直读。

## 五、第 2 跳验证记录（2026-11-06）

**范围**：`i8042_analyzed_buffer_subscriber_queue`（真 IRQ `publish_event` 唤醒）、
`i8042_char_buffer_subscriber_queue`（char 订阅线程唤醒）、`text_input_subscribers_queue`
（整条链休眠，仅编译级迁移）。三个队列都改成 `locked_list<task*>*`、删 `_qid`、唤醒侧
「锁内 `bq_pop_all` → 出锁 `bq_flush_pending`」、等待侧指针版 + `wait_other`。

**设计方拍板**：
1. `wait_type` 三个队列一律 `wait_other`。判据是「等的东西是不是**已提交出去的 IO 的完成**」：
   i8042 等的是 ring 里被发布的字节，不是 NVMe 那种命令完成，故不是 `wait_io`。
2. 加 `kbdcons` 测试消费者命令（char 队列等待侧原本零调用者，不造消费者就永远踩不到）。

**突破：绕开宿主 sendkey 的注入通道（顺手解掉九月 T2 死结）**

九月实测宿主 `sendkey` 进不了 guest（`Docs/i8042_kshell_ci_tests.md` §4）。本跳发现
**guest 内两条端口写就能造出真 IRQ1**，完全不需要宿主注入：

```
outb 0xD2 -> 0x64    # QEMU pckbd.c: KBD_CCMD_WRITE_OBUF，挂起 write_cmd
outb <byte> -> 0x60  # KBD_CCMD_WRITE_OBUF 分支 -> kbd_queue -> ps2_queue -> ps2_raise_irq
                     # write_cmd 用后清零，不污染驱动自己的 0x60 写
```

落成 `kbdinject <scancode>` 命令（**必须是同一条命令内的两次端口写**：拆成两条 kshell
命令会跨 magic-port STOP 窗口，实测偶发挂起被抹掉 → `evt_pub` 恒 0，这是第一轮失败的根因）。
`status` 回读仅作在环证据，IRQ handler 可能已抢先取走。

**验证配置**：`kbdstatus` → `kbdcons start` → `kbdcons status` → `kbdinject 0x1e/0x9e/0x30/0xb0`
→ `kbdcons wait 3000` → `kbdstatus` / `kbdmon 6` / `kbdchars 6` / `kbdcons status`。

**结果（全绿）**：
- 编译：`make kernel_resources` 零错误（g++）；`readelf -SW` 无 `.ltext`；两个新命令符号就位。
- 冒烟：`tcg-trace.sh` → `RESULT=KSHELL`。
- `kbdcons start` 输出 `(resident) q_depth=1` —— 消费者已真正阻塞在 char 队列。
- 注入后 `kbdmon` 见 `key=0x1e MAKE`，`kbdstatus` 见 `evt published: 2`。
- `kbdcons wait` → **`WOKEN rounds 0->1 chars 0->1`**；`kbdchars` 见 `ch='a' src=0x1e`。
- gdb 停点直读（每个 STOP）：
  - analyzed 队列 `m_size=1`、等待者 `state=blocked`、**`current_event=7=wait_other`**；
  - char 队列 `m_size=1`、等待者 `state=blocked`、`event=7`（tid=8 = kbdcons）；
  - 唤醒瞬间 char 队列 `m_size=1→0`，随后 `kbdcons` 消费完毕重新驻留（`m_size` 回 1）。
- 锁未泄漏：所有停点 `lock.status=0`。

**方法论教训（写下来免得重踩）**：
1. **magic-port 的宿主侧 `time.sleep` 不代表 guest 在跑**——driver 是「先发 `@` 行/命令、
   后 continue」，睡眠时 target 仍 stopped。要让 guest 推进，只能在 guest 内 `kthread_sleep`
   让出 CPU（`kbdcons start` 驻留等待 / `kbdcons wait` 就是为此）。
2. `i8042_blockable_keyboard_listening` 自带 `kptrace` 栈帧门槛，测试线程用它会静默早返回
   成忙循环；测试消费者直接调 `i8042_char_wait_event` + `read_event_by_seq` 更可靠。
   （2026-12-06：该接口与其 RBP 门槛已整体删除。）

## 六、第 3 跳验证记录（2026-11-06）

**范围**：等待队列从 `cq_complex::wait_queue`（句柄版 `block_queue`）下放到
`sq_complex_t::wait_queue`（指针版 `locked_list<task*>`，内嵌、零分配）；
`cq_complex` 删掉 `wait_queue` / `block_queue_id`，补独立 `cq_lock` 护环状态；
`cq_interrupt_handler` 改「段 1 持 `cq_lock` 扫环发布 → 段 2 出锁逐 SQ 唤醒」；
`io_queue_cmd` / `NVMe_init_and_shutdown` 的 `bq_alloc` / `bq_free` 全部删除。

**为什么必须下沉**：谓词 `block_tokens[cid]` 本来就是每 SQ 一份，队列挂在 CQ 上是
「SQ 的数据用 CQ 的锁护、用 CQ 的队列等」。一个 CQ 被多条 SQ round-robin 共享时，
任一 SQ 的完成都会广播唤醒整条 CQ 的等待者（旧 `[FIX-NVMe-SW]` 的重判循环就是给
这种伪唤醒擦屁股的）。下沉后唤醒范围收缩到真正有完成的那条 SQ；重判循环仍保留
（per-SQ ≠ per-cid）。

**锁重排**：
- 旧：`cq_wq_lock`（= `cq.wait_queue.qlock`，兼护 CQ 环状态）`> sq_lock`，唤醒在锁内。
- 新：`cq_lock > sq_lock`（仅 IRQ 路径）；唤醒段出 `cq_lock` 才做，
  `wait_queue.lock` 与 `sq_lock` **完全不嵌套**；`bq_flush_pending` 仍在队列锁外。
- 提交/清理路径只碰 `sq_lock`，不碰 `cq_lock`。

**超时诊断就地删除**：指针版 `block_if_equal` 只返回 0/1，`res&2` 分支在切换当刻就成死码，
连同上方的 `processed_at_submit` 快照（每次 IO 多拿一次 `sq_lock`）一起删。
原计划把它留到第 4 跳，但留着等于在读者面前假装「还有超时路径」——它已经不存在了。
「控制器挂死」的可观测性整体移交 CI（见 §六）。

**验证（3 个 NVMe 控制器，QEMU）**：
- 编译：`make kernel_resources` 零错误（g++）；`readelf -SW` 无 `.ltext`。
- 冒烟：`tcg-trace.sh` → `RESULT=KSHELL`。
- gdb 断点 `block_if_equal_cppenter`（入参是 context 帧，真 arg0 = `context->rdi`）：
  `wait_type=wait_io(6)` 命中 **ctrl0.sq0 = 78 / ctrl1.sq0 = 78 / ctrl2.sq0 = 78**，
  **没有任何一次落在非 SQ 队列上**；同时 i8042 两条队列（`wait_other=7`）仍有命中
  → 第 2 跳路径未回归。
- 停点直读每控制器 7 条 SQ：每条都有自己的 `wait_queue`（地址间隔恰为
  `sizeof(sq_complex_t)=0x18C0`，`wait_queue` 偏移 0x1880），`waiters=0`、`qlock=0`；
  `submit == processed == 78`（无滞留等待者、无未完成命令）；
  各 CQ `irq == done == 78`、`cq_lock=0`（锁无泄漏）。
- **未覆盖**：I/O SQ（sqid 1..6）运行期零提交——内核目前没有任何块设备消费者，
  `nvme_parallel_init_all` 只建队不发 IO。所以「一个 CQ 挂多条 SQ 时只唤醒对应 SQ」
  这条收益目前只有结构证据（每 SQ 独立队列 + 按 `belonged_cqid` 逐 SQ 唤醒），
  没有运行期命中。等内核侧出现第一条真实 IO（或加一条块读测试命令）再补测。

## 七、第 4 跳验证记录（2026-11-06）—— 老代码退役

**删除清单**（全部零调用者，逐项确认后删）：
- `src/scheduler/bq_system.cpp`：`container`（`rb_map<bq_id_t, block_queue*>`）/
  `container_lock` / `next_will_alloc_qid` / `bq_system_init` / `bq_alloc` / `bq_free` /
  `block_queue` 全部成员函数（`push_tail` / `enable_queue` / `disable_queue` /
  `is_queue_ready` / `pop_head` / `pop_timeouts` / `pop_all` / `get_queue_event`）/
  `bq_timeout_sweeper`。文件只剩 `bq_pop_all` + `bq_flush_pending` + clamp 构造。
- `block_if_equal_byqid`（旧句柄版 cppenter，调用号 6）与 `yield.asm` 的
  `block_if_equal_byqid` / `block_queue` 两个桩、`KTHREAD_CALL_BLOCK_QUEUE(_IF_EQUAL)` 宏。
- `scheduler_types.h`：`BLOCK_QUEUE_SYSTEM_EVENTS` 事件树、`bq_id_t` / `BQ_ID_INVALID`、
  调用号 5 / 6。**编号不复用**（历史 vmcore / 日志里的旧错误码（已退役）与调用号要保持可解读）。
- `bq_timeout_sweeper` 线程与 `if_bq_sweeper` 开关（`kthread_ymir.cpp` / `.h`）。
- i8042 `i8042_scancode_buffer_subscriber_queue`（只 `new` 从未用的死队列）。
- `bq_flush_pending` 的 `is_timeout` 参数、`blocked_tasks_clamps_t::is_timeout_mov_early`、
  `bq_flush_pending` 内的 `0b10` 超时位。唤醒返回码现在恒为 `1`。
- `block_if_equal` 里对 `min_wakeup_stamp` 的写入（它只服务 sleep_queue）。

**保留 / 有意不动**：
- 旧错误树里 `TASK_ON_BLOCK_QUEUE` 原因常量（已退役）：名字带历史包袱，但语义仍是「任务已挂在某条
  阻塞队列上，外部不得直接唤醒」；改名属于错误树拓扑命名，留给设计方拍。
- `rb_map<K,V>`：句柄系统是它唯一调用者，但它是纯容器库（Ktemplats RBTree 之上的通用
  映射），不属于本次退役范围。只把注释里的 `block_queue` 示例换掉。

**为什么第 5 跳并入本跳**：`block_if_equal_byqid` 的实现必须经 `container` 查表；
容器一删它就没有实现可能。硬拆成两跳会产生「不可编译的中间态」，违反 §7.4。

**验证（QEMU）**：
- 编译：`make kernel_resources` 零错误（g++）；`readelf -SW` 无 `.ltext`。
- 符号面：`nm` 中 `block_if_equal_byqid` / `bq_alloc` / `bq_free` / `bq_timeout_sweeper` /
  `container`（BQ 那个）全部消失；只剩 `block_if_equal` / `bq_pop_all` / `bq_flush_pending`。
- 冒烟：`tcg-trace.sh` → `RESULT=KSHELL`。
- kshell CI 回归（i8042 第 2 跳路径，证明退役没伤到指针版）：
  - `kbdcons start` → `(resident) q_depth=1`
  - `kbdinject 0x1e/0x9e` → `kbdcons wait` → **`WOKEN rounds 0->1 chars 0->1`**
  - `kbdchars 4` → `ch='a' src=0x1e flags=0x0000`
- NVMe（第 3 跳路径，证明阻塞入口换掉后 IO 仍闭环）：3 控制器各
  `submit == processed == 78`、`irq == done == 78`、每 SQ `waiters=0`、所有锁 `status=0`。

## 八、待办 / 风险

- [x] 跳 4：句柄系统（容器 / 句柄 / qlock / 超时 sweeper / 调用号 6）全部删除。
- [x] 跳 3 的 NVMe 中断两段式：`cq_wq_lock > sq_lock` 嵌套已拆；`cq_complex` 环状态改用独立
      `cq_lock`；等待队列已下放 per-SQ。（验证见 §六）
- [ ] **I/O SQ 运行期路径未覆盖**：内核暂无块设备消费者，sqid 1..6 零提交。需要一条
      内核侧读测试（kshell 命令或正式 IO 路径）来实测「完成哪条只唤醒等那条的等待者」。
      （NVMe 已于 2026-11-25 再下放到每 cid 单槽，见
      `Docs/Drivers/NVMe/per_cid_waiter_draft.md`；本条覆盖缺口不变。）
- [ ] `NVMe_Controller::offline` 仍未断言各 SQ 等待位已空就释放 `sqs[]`（旧路径
      `bq_free` 同样不唤醒等待者，非本次回归）。真要支持「有关键 IO 时关机」，需要先排空。
- [ ] 超时退役后「控制器挂死」的可观测性移交 CI —— 建议 CI 清单加一条「无任务滞留
      blocked 超 N 秒」的断言。
- [ ] int 226 的 IDT DPL 未核：若 ring3 可达，裸指针 arg0 需补 ring3 约束（现按内核态用）。
- [x] `wait_type` 取值定稿：i8042 LED/analyzed/char/text_input 全部 `wait_other`（等发布）；
      NVMe 全部 `wait_io`（跳 3 实测 78×3 次命中均为 6）。
- [ ] `kbdcons` / `kbdinject` 是测试入口（kshell 命令）。第 4 跳后句柄系统已走，它们
      留下作为「指针版阻塞原语」的回归探针（CI 用人肉命令清单驱动）；若要收编进正式
      键盘测试套件或删除，另行决定。
- [x] `i8042_blockable_keyboard_listening` 仍零调用者（真实消费 API 未接线）；其
      `kptrace` 门槛对「新造线程」误判的问题另案处理。
      → 2026-12-06 定案：接口与门槛一并删除（见 commit `bac9271`）；kernel 内
      RBP 回溯随后整体拆除，panic 取证走全量转储。
