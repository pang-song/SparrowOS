# 指针版 block_if_equal / 句柄系统退役 — 设计草案

> 最新版 — 2026-11-06
> **草案**：设计方一句话即可覆盖，不视为契约；升 `_spec.md` 需过编译 + 测试 + 冷却。
> 每一跳的决策上下文在 git log（一跳一 commit），本文件只写「当前最新结论」。

---

## 一、结论（当前最新）

1. `block_if_equal` 的 arg0 从 `bq_id_t`（进全局容器查表）改成**等待队列本体指针**
   `Ktemplats::locked_list<task*>*`。热路径不再吃 `container_lock` 读锁 + `rb_map::find`，
   顺带消灭两个既有坑：`bq_alloc` 失败返回 0 与「0 是合法 id」的哨兵冲突、
   `q==nullptr` 后仍无条件 `*q` 的空指针解引用。
2. `Ktemplats.h` 保持**纯容器库的原子性**（设计方 2026-11-06 明确否决把锁掺进去）：
   带锁组合体单独成头 `src/include/util/locked_list.h`（与 `lock.h` 同层）。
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
6. 句柄系统（`container` / `bq_alloc` / `bq_free` / `container_lock` / `next_will_alloc_qid`）
   整体退役；`block_queue` 的死代码（`state` / `enable_queue` / `disable_queue` /
   `is_queue_ready` / `pop_head` / `queue_event`）一并清除。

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
| 2 | NVMe：cq 等待队列下放 per-SQ，中断改「先发布后唤醒」两段式（补独立 `cq_lock` 护环状态） | ⬜ |
| 3 | i8042 其余 4 个订阅队列切指针，删对应 `_qid` 全局 | ⬜ |
| 4 | 拔 `container` / `bq_alloc` / `bq_free` / `container_lock` + 超时扫描退役 + 删 `block_queue` 死代码 + NVMe `res&2` 死分支 | ⬜ |
| 5 | 删 `block_if_equal_byqid` 与调用号 6（最后一批调用点迁完才做） | ⬜ |

**顺序说明**：曾讨论「先去超时、再上指针」。实际执行选了「指针先上」——新路径本就不带
超时，旧路径的超时随句柄系统在第 4 跳一并退役，这样并存期间新旧两套只差「指针 vs 句柄」
这一个变量，试点出问题好二分。试点选 `i8042_led_worker`：单线程、无并发提交、失败只表现
为 LED 不亮，最容易判定新路径死活。

## 四、第 1 跳验证记录（2026-11-06）

- 编译：源码内 `make kernel_resources` 零错误（g++）；`readelf -SW` 无 `.ltext`；
  `nm` 见 `block_if_equal` / `block_if_equal_byqid` / 两个 cppenter 均就位。
- 冒烟：`Tools/tcg-trace/tcg-trace.sh` → `RESULT=KSHELL`。
- 无人值守 kshell（`Tools/kshell-ci`，kbdstatus / kbdled ×5 / hpet / exit）全通、无 PANIC。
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

## 五、待办 / 风险

- [ ] 跳 2 的 NVMe 中断两段式要重排锁：现 `cq_wq_lock > sq_lock` 嵌套要拆；`cq_complex`
      的环状态（`head_idx` / `phase`）今天蹭 `wait_queue.qlock`，下放后需独立 `cq_lock`。
- [ ] 超时退役后 NVMe `res&2` 超时诊断分支成死码（随跳 4 删）；「控制器挂死」的可观测性
      移交 CI —— 建议 CI 清单加一条「无任务滞留 blocked 超 N 秒」的断言。
- [ ] int 226 的 IDT DPL 未核：若 ring3 可达，裸指针 arg0 需补 ring3 约束（现按内核态用）。
- [ ] `wait_type` 取值待定稿：LED worker = `wait_other`（等别的上下文发布请求）；
      NVMe = `wait_io`（跳 2）；i8042 事件/字符订阅者跳 3 时定。
