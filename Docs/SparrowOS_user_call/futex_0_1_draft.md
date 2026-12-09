# futex 0.1 设计草案（WAIT / WAKE 最小面）

> 草案 — 2026-12-10
> **这是 draft，不是契约。** 未过编译 / 未过测试 / 未冷却，随时可被设计方一句话覆盖。
> 决策上下文在 git log；本文件只写「当前结论 + 待拍板」。
>
> 关联：
> - `Docs/SparrowOS_user_call/direct_syscall_abi_draft.md`（class 1 SHADOW 契约）
> - `Docs/SparrowOS_user_call/spawn_thread_process_draft.md`（T1 线程 / `clear_child_tid` join）
> - `Docs/LockDiscipline.md`（锁序总表）
> - `src/include/Scheduler/kthread_abi.h`（7/8/9 内核谓词版）

---

## 0. 范围

**做：**

- `FUTEX_WAIT` / `FUTEX_WAKE`；
- `FUTEX_PRIVATE_FLAG` 在 v1 单地址空间下**接受并忽略**（musl/glibc 会带）。

**不做（明确划到后续能力代）：**

- `FUTEX_WAIT_BITSET` / `FUTEX_WAKE_BITSET`（定时 / bitset 条件变量）；
- `FUTEX_REQUEUE` / `CMP_REQUEUE`；
- PI（优先级继承）系列；
- `FUTEX_SHARED` 跨进程键（将来键从 `uaddr` 换成「物理页 + 页内偏移」）。

---

## 1. 调用形状

```c
// nr = 202, class 1 SHADOW
long futex(uint32_t* uaddr, int op, uint32_t val,
           const struct timespec* timeout, uint32_t* uaddr2, uint32_t val3);
```

- 参数寄存器沿用 SysV 六件：`rdi/rsi/rdx/rcx/r8/r9`。
- 入口 `rax = 0x40000000000000CA`（`class 1 << 62 | 202`）。
- v1 只看 `uaddr` / `op` / `val`；`timeout` / `uaddr2` / `val3` 忽略（`WAIT` 不支持超时，
  超时路径返回 `-ENOSYS`，不要假装支持）。
- `uaddr` 必须 4 字节对齐，否则 `-EINVAL`。

### 1.1 op 解析

| op | 值 | v1 |
|---|---|---|
| `FUTEX_WAIT` | 0 | ✅ |
| `FUTEX_WAKE` | 1 | ✅ |
| `FUTEX_WAIT_PRIVATE` | 128 | ✅ 同 WAIT |
| `FUTEX_WAKE_PRIVATE` | 129 | ✅ 同 WAKE |
| 其余 | — | `-ENOSYS` |

解析时 `op & ~FUTEX_PRIVATE_FLAG` 取基础 op；private 位只影响“要不要跨进程”，v1 单 AS 下无差别。

### 1.2 返回

| 情形 | 返回 |
|---|---|
| WAIT 被唤醒 | `0` |
| WAIT 值 != expected | `-EAGAIN` |
| WAIT 用户页不可读 | `-EFAULT` |
| 参数非法（未对齐 / op 不支持） | `-EINVAL` / `-ENOSYS` |
| WAKE | 实际唤醒的等待者数 |

`WAIT` 必须重新检查用户字后再决定是否睡，不能“先睡再看”。

---

## 2. 数据结构：哈希桶，不是区间树

futex 的键是**精确的 32 位字地址**，不是 VMA 区间。`ummu_interval_t` / RBTree 回答
“地址落在哪个 VMA”，无法区分同一 VMA 内不同 futex 字。因此：

```c
// 每个 AddressSpace 一张，随 AS 引用计数归零销毁
struct futex_bucket {
    spinlock_cpp_t                 lock;
    Ktemplats::locked_list<task*>  waiters;   // 多等待者
};

constexpr uint32_t FUTEX_BUCKETS = 256;       // 2 的幂
futex_bucket futex_table[FUTEX_BUCKETS];

key = ((uintptr_t)uaddr >> 2) & (FUTEX_BUCKETS - 1);
```

- 表挂在 `AddressSpace` 上：线程共享 AS，天然共享 futex 表。
- **不新建容器**：`locked_list<task*>` + `bq_pop_head_n` / `bq_pop_all` / `bq_flush_pending`
  已在仓库。
- **不用 `block_if_equal_slot`**：futex 允许多个线程等同一个地址，slot 版「一槽一人」
  是硬件队列的语义，套到 futex 上是错误的。
- 哈希冲突不影响正确性：同一桶内不同地址的等待者被唤醒后会自行重查用户字，
  多醒几个最多是伪唤醒，不是数据错误。

---

## 3. 等待 / 唤醒协议

### 3.1 `FUTEX_WAIT`

```
futex_wait(uaddr, expected):
  1) 锁外 fault-in：确保 uaddr 所在页可读（失败 → -EFAULT）
  2) 取 bucket.lock（irq-save）
  3) 做一次「不睡眠」的 32 位读：
       读失败（munmap 竞态）→ 放锁，返回 -EFAULT
       值 != expected      → 放锁，返回 -EAGAIN
  4) 值 == expected：
       set_blocked + waiters.push_back(当前 task)   // 与第 3 步同一临界区
  5) 放锁 → next_task_with_routine() 切走
  6) 被唤醒后返回 0；用户态自行重查条件
```

**丢唤醒论证**：用户态改字 + 调 `FUTEX_WAKE` 之间，如果改字发生在第 3 步之前，
第 3 步会读到新值并 `-EAGAIN`；如果发生在第 3 步之后，`WAKE` 必须取同一把
`bucket.lock`，而等待者已在第 4 步入队，因此一定能被 pop 到。两者之间没有窗口。

### 3.2 `FUTEX_WAKE`

```
futex_wake(uaddr, n):
  1) 取 bucket.lock
  2) 桶空 → 放锁，返回 0（快路径，不切影子之外的重活）
  3) bq_pop_head_n(&waiters, clamp, n)      // 锁内只搬
  4) 放锁 → bq_flush_pending(&clamp)        // 锁外唤醒
  5) 返回实际唤醒数
```

`FUTEX_WAKE` 不修改用户字；用户态的原子写由用户自己完成。

### 3.3 32 位读必须真按 32 位

- `expected` 来自用户 `rdx`，按 `uint32_t` 比较；不要符号/零扩展到 64 位再比。
- 读必须是单次对齐 4 字节 load，不能用 `uint64_t*` 一次读 8 字节：
  会跨页、会与相邻 futex 字竞争、并把 4 字节对齐要求偷偷抬成 8 字节。

### 3.4 与 `munmap` 的竞态（T1 线程共享 AS 后新增）

真内核多线程后，另一个线程可以在本线程 `FUTEX_WAIT` 期间 `munmap` 掉该页。v1 处理：

- 第 1 步锁外 fault-in；
- 第 3 步锁内用“不睡眠读”，失败即 `-EFAULT`，**不 panic、不阻塞**；
- 不引入页引用（v1 接受“等待期间被 munmap 则返回 `-EFAULT`”）。
- 若将来要求“等着的页不能被 unmap”，那是 VMA 层页引用 / pin 的账，不是 futex 单独做。

---

## 4. 内核原语编号

### 4.1 新增 `kthread_call_num::block_if_equal_u32 = 11`

**编号纪律（设计方 2026-12-10）：** kthread_call 号是 u64，**直接追加、不回收**；
5/6 已退役但不复用，10 已占 `sleep_hres`，下一个就是 11。

```c
// 与 7 号同形，只是谓词是用户态 32 位字，且读可能失败。
// 返回：0 = 谓词已翻、没等；1 = 阻塞后被唤醒；<0 = -EFAULT
uint64_t block_if_equal_u32(Ktemplats::locked_list<task*>* q,
                            uint32_t* uaddr, uint32_t expected,
                            task::event_type_t wait_type);
```

与现有三个的关系：

| 号 | 谓词 | 等待者容器 | 失败读 |
|---|---|---|---|
| 7 `block_if_equal` | 内核 `uint64_t*` | `locked_list` | 不允许 |
| 8 `block_if_equal_tagged` | 内核 `uint64_t*` | `locked_list` | 不允许 |
| 9 `block_if_equal_slot` | 内核 `uint64_t*` | 单槽 | 不允许 |
| **11 `block_if_equal_u32`** | **用户 `uint32_t*`** | **`locked_list`** | **`-EFAULT`** |

- **不修改 7/8/9**：它们服务 `write`、四个驱动、三种睡眠锁，改签名会连带一大片。
- futex syscall 在 shadow 上下文直接调同一段 commit 实现；11 号只是给它补一个
  trap 入口，供内核线程复用，不是必须。
- 5/6/10 的编号语义保持不动。

### 4.2 为什么不是“把 u64 改 u32 复用 7 号”

- 7 号的谓词是内核内存，没有 fault 语义；futex 谓词在用户内存，可能缺页 / 被 unmap。
- 7 号的 `block_token` 是 u64，比较语义与 futex 的 u32 不等价。
- 复用会同时污染 `write`、驱动、睡眠锁的语义，收益为零。

---

## 5. 锁序与临界区

```
futex_bucket.lock  >  task_lock  >  sched_lock
```

- 桶锁是**叶锁**，与现有 `locked_list::lock` 同层；不得在其内取 `process_vm_table` 锁。
- 桶锁内：只做 32 位读、状态迁移、`push_back` / `pop`；**不睡眠、不 fault、不做 I/O**。
- 唤醒侧严格两段式：锁内 `bq_pop_*`，出锁 `bq_flush_pending`。
- 必须同步登记到 `Docs/LockDiscipline.md`（新增锁实体 + 锁序），否则视为未完成。

---

## 6. 与 T1 join 的接法

- 线程退出时清 `clear_child_tid`，然后 `futex_wake(clear_child_tid, 1)`；
- joiner `futex_wait(clear_child_tid, 旧值)`；
- 顺序固定：**先写 0，再 wake**，反了就是丢唤醒。
- `clear_child_tid` 的地址校验在 spawn 时做（非 0 必须在 user 区）。

---

## 7. 验收

1. 两个线程：A `futex_wait`，B `futex_wake` → A 返回 0。
2. 值已变场景：B 先改字再 wake，A `wait` 返回 `-EAGAIN`（不睡）。
3. 多等待者：3 个线程等同一地址，`wake(1)` 只醒 1 个，`wake(INT_MAX)` 醒其余。
4. 多地址同桶：两个不同 futex 字哈希到同一桶，互不误伤（伪唤醒可接受）。
5. `clear_child_tid` join：线程退出 → joiner 被唤醒。
6. `munmap` 竞态：等待期间 unmap 该页，`wait` 返回 `-EFAULT`，不 panic。
7. 未对齐地址 → `-EINVAL`；未知 op → `-ENOSYS`。
8. 锁序：KVM 双核压测无 ABBA / 自死锁。

---

## 8. 待拍板

1. 桶数 256 是否足够（按预期线程数 / futex 字数定）。
2. `munmap` 竞态：接受 `-EFAULT`，还是做页引用 / pin。
3. 是否在 v1 就补 `WAIT_BITSET`（musl 条件变量会用到，可能晚于 join）。
4. `FUTEX_WAKE` 的 `n` 上限与 `INT_MAX` 语义。
5. 跨进程 `FUTEX_SHARED` 的键方案（物理页 + 偏移），以及它与未来 VFS 页缓存的交界。
