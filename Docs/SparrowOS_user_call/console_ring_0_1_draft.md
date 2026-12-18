# 0.1 用户输出：per-process 双环形缓冲（草案）

> **历史提示（2026-12-18，跳 4）**：kshell `uexec` 命令已退役，由 `run <path> [args...] [--mt_cpu_mask 0x<hex>]` + `wait <tid> <max_us>` 取代；本文中的 `uexec` 命令/日志/内部函数名属于当时的历史记录（含已删除的源码路径与 `uexec_assert.py`），现行设计见 `Docs/SparrowOS_user_call/kshell_archipelago_multiproc_draft.md`。

> **已退役（2026-12-14，0.2.0.x D-5）**：用户 fd1/2 已改为 kshell_view 里的
> `/stdout.txt`、`/stderr.txt` 普通文件，`out_ring` 代码整体删除。本文件仅作
> 0.1 历史设计记录；文中的环字节统计、环满阻塞语义不再适用于当前内核。

> 草案 — 2026-12-09。**不是契约。** 未过编译 / 未过测试 / 未冷却，设计方一句话即可覆盖。
> 决策上下文进 git log。
>
> 定位：0.1「libc 能力代」里 `write(1/2)` 的实现方案。
> 目标不是 0.2 的 VFS，而是**让 musl 的 `printf/puts` 有地方落**，并且
> **让 kshell 的 `uexec` 在等待测试进程时直接把每个字节看全**。
>
> 关联：
> - `Docs/SparrowOS_user_call/libc_capability_0_1_draft.md` §5.1（`write` 是硬缺口）
> - `Docs/SparrowOS_user_call/direct_syscall_abi_draft.md` §4.2（class 1 SHADOW）
> - `Docs/SparrowOS_user_call/tls_fs_gs_0_1_draft.md` §7（用户内存安全读写原语，共同前置）
> - `Docs/SparrowOS_user_call/user_process_exit_reap_draft.md`（reap 顺序）

---

## 0. 一句话

- **单进程模型**：0.1 的用户进程只由 kshell `uexec` 创建和观察，因此输出环
  **per-process、直接挂在 PCB 上**，不需要全局注册表、不需要侵入式链、不需要兜底 pump。
- **双环**：`stdout`(fd 1) 与 `stderr`(fd 2) 各一条环，**各 256 深度**，消费者两条都消费。
- **8 KiB / desc，创建时预分配**：回退到固定大小方案，减少分配器幺蛾子；
  每条 desc 的数据缓冲在环创建时一次备好。
- `write` 是 **class 1 SHADOW**，业务全在 `priv_ctx`；超过 8 KiB 拆多条 desc，
  中途环满则 short write。
- 唯一消费者是 **kshell 的 `uexec`**：轮询时消费，消费到就打印进 `exec_log_slice`；
  kshell 上直接看到回放历史。
  消费时元数据逐字段、数据每字节 hex 打进 `exec_log_slice`。

---

## 1. 边界

### 1.1 0.1 范围内

| 项 | 决策 |
|---|---|
| 进程模型 | **单用户进程**：只由 `uexec` 创建；输出环归 PCB 所有 |
| fd | 1 = stdout 环；2 = stderr 环；其他 `-EBADF` |
| 环数量 | 每进程 **2 条**（stdout / stderr），互相独立 |
| 环深度 | **256 desc / 环** |
| 单条 desc 数据 | **8192 B**，固定；环创建时**一次性预分配** |
| 单次 `write` | 可超过 8 KiB：拆成多条连续 desc；中途环满 → short write |
| 环满 | 用户线程在 `priv_ctx` 里阻塞（§6） |
| 消费者 | **只有 kshell `uexec`**：轮询自动消费，消费即打印（§7） |
| 兜底 pump | **没有**（单进程 + uexec 必然在消费；§7.4） |
| 数据生命周期 | 进程退出不丢数据；`uexec` 先消费完再 `release_user_process`（§5） |
| 调用类别 | `write` = **class 1 SHADOW**，业务全在 `priv_ctx`（§4.1） |

### 1.2 明确不做（留给 0.2+）

- `openat/read/close/lseek/fstat`、fd 表、file-backed 内容；
- 真正的终端语义（行缓冲、`\n` 换行、回车转换、ANSI 解析）；
- `O_NONBLOCK` / `poll` / `epoll`；
- 跨进程共享 fd（`SCM_RIGHTS`）；
- 输出重定向到文件（0.2 VFS 换消费者即可）；
- 多进程同时输出、多 sink、spdb 回传（本期全部不做）；
- 动态分配 desc 数据 / 运行时扩环。

---

## 2. 为什么不需要全局结构

早期草案为「多进程 + 任意消费者」设计了全局侵入式链表和兜底 pump。单进程约束落地后
这些都变成多余复杂度：

| 若保留 | 代价 | 单进程下的事实 |
|---|---|---|
| 全局 ring 注册表 + 侵入式节点 | 一把全局锁 + 摘链/遍历/释放竞态 | 环就在 PCB 上，`uexec` 手上有 `process*` |
| live / draining 双链 | 退出时搬节点 | `uexec` 收尸前必然先 drain，不存在孤儿环 |
| 默认 pump 线程 | 唤醒/调度开销、生命周期 | `uexec` 等待窗口本来就在轮询，顺手消费 |
| 多 sink 模式开关 | 状态机 | kshell 单线程，同一时刻只有一个消费者 |

**结论：环 = PCB 的成员，访问路径 = `uexec` 直接拿 `process*` → `p->out[fd-1]`。**
没有全局对象、没有全局锁、没有跨界遍历。

> 单进程是**硬前提**：0.1 不允许用户进程绕过 `uexec` 创建。若将来放开，
> 再引入全局注册表（把本节的删除动作反向做一遍即可，数据布局不变）。

---

## 3. 数据结构

```c
// src/include/Scheduler/out_ring.h（建议位置；也可放 user/）

constexpr uint32_t OUT_DESC_DATA_MAX = 8192;   // 单条 desc 数据上限（固定）
constexpr uint32_t OUT_RING_DEPTH    = 256;    // 每条环的 desc 数

// fd 1 / 2 → 环下标
inline constexpr uint32_t OUT_FD_STDOUT = 1;
inline constexpr uint32_t OUT_FD_STDERR = 2;
inline constexpr uint32_t OUT_RING_COUNT = 2;

struct out_desc {
    uint64_t seq;       // per-ring 单调递增，+1/条；回绕不处理（评测量级到不了）
    uint64_t t_us;      // ktime::get_microsecond_stamp()，µs
    uint32_t len;       // 本条实际字节数（≤ 8192）
    uint16_t fd;        // 1 或 2（冗余记录，便于消费者打印）
    uint16_t flags;     // bit0 = 被截断（0.1 不用，留位）；bit1 = 进程退出前最后一条
};

struct out_ring {
    out_desc descs[OUT_RING_DEPTH];    // 256 × 16B = 4 KiB
    uint8_t* data;                     // 预分配：OUT_RING_DEPTH × 8192 = 2 MiB，连续
                                       // 第 i 槽数据 = data + i*OUT_DESC_DATA_MAX

    uint32_t head;                     // 生产者下一个可写槽
    uint32_t tail;                     // 消费者下一个可读槽
    uint64_t seq_next;                 // 下一条 desc 的 seq
    uint64_t space_gen;                // 空间代际，唤醒 token（§6）

    spinlock_t lock;                   // 保护 head/tail/descs/数据；IF=0 临界区
    task_wait_queue* waiters;  // 环满时阻塞的生产者

    // 观测
    uint64_t stat_writes;              // write 次数（按 desc 计）
    uint64_t stat_bytes;               // 接受的字节数
    uint64_t stat_blocks;              // 因环满阻塞的次数
    uint64_t stat_dropped;             // 硬丢弃字节数（0.1 不使用，留字段）

    uint64_t created_us;
};

// PCB 持有两条环（指针；创建进程时一次性建好）
struct process {
    // ...
    out_ring* out[OUT_RING_COUNT];     // [0] = stdout(fd1)，[1] = stderr(fd2)
};
```

### 3.1 固定 8 KiB + 创建时预分配

**回退固定大小方案**（设计方 2026-12-09 拍板），理由：0.1 的优先级是**测试可靠性**，
不是内存利用率。分配路径越少、越可预测越好。

- 每条环创建时一次性分配：
  - `descs[]` 随 `out_ring` 一起（4 KiB，整对象按页分配）；
  - 数据区 = `OUT_RING_DEPTH × OUT_DESC_DATA_MAX` = 256 × 8 KiB = **2 MiB 连续块**
    （FPA exact 分配，`PHYACC_VA` 访问）。
- **两笔都用 `page_state_t::kernel_pinned` 记账**（设计方 2026-12-09 拍板）：
  这是内核特殊缓冲区，不是用户 anon 页，不并入进程 anon 账本；
- 没有「首写懒分配」，没有 KPL/FPA 按长度二选一，没有逐槽分配；
  槽 `i` 的地址恒为 `ring->data + i*8192`，释放只认这一整块。
- 元数据与数据分离的理由仍然成立：`descs[]` 与数据块分开，消费者只读描述头，
  数据按需拷贝/hex，不需要把 8 KiB 描述塞进数组。

### 3.2 内存账

- 每条环：`out_ring`（约 4 KiB descs + 头） + **2 MiB 数据块**；
- 每进程两环：约 **4 MiB** 常驻（从创建进程起就占满，不随输出量增长）；
- 0.1 单用户进程，可接受；这份成本换来「运行期零分配」和稳定的测试行为。
- **记账口径**：两笔都标 `kernel_pinned`（见 `page_state_t`），由 FPA 统一统计，
  **不计入 `process::mem` 的 anon 页**。reap 日志可打一行信息量
  `out_pinned=4194304`（仅展示，不参与进程 anon 配额），释放时由
  `FreePagesAllocator::free(...)` 按同尺寸回冲 `kernel_pinned`。

### 3.3 构造纪律（`out_ring` 不是平凡类型）

`out_ring` 内嵌 `spinlock_t` / `task_wait_queue`，**不是**可清零即用的 POD：

- 环对象若来自 FPA 原始页，必须 placement `new (p) out_ring()`，不得
  `ksetmem_8` 后当已构造对象使用（宪法 §3.4.1，`-Werror=class-memaccess`）；
- `waiters` 随环一起显式构造；
- 数据块是裸字节区，可以用页分配器 + 必要时清零，但**不要**把它当对象。

---

## 4. 前置：用户内存安全读写

`write` 是内核第一次**读**用户内存；`arch_prctl(GET_*)` 是第一次**写**用户内存
（见 `tls_fs_gs_0_1_draft.md` §7）。共用同一对原语，单独一拍提交：

```c
// 返回 KURD；失败统一 -EFAULT（reason = EFAULT）
KURD_t user_read_span(uint64_t user_va, void* kdst, uint64_t n);
KURD_t user_write_span(uint64_t user_va, const void* ksrc, uint64_t n);
KURD_t user_write_u64(uint64_t user_va, uint64_t value);
```

实现要点：

1. `user_va + n` 不得回绕，且整个区间 `< AddressSpace::PAGE_LV4_USERSPACE_SIZE`；
2. 逐页走当前进程 `AddressSpace` 的页表，确认 `present && user && readable/writable`；
3. 确认后直接 `memcpy`（当前未开 SMAP，无需 `stac/clac`；将来开 SMAP 时只改这一处）；
4. 任何一页缺失 → 返回 `-EFAULT`，**绝不**让内核态 `#PF` 走到 panic。

> 反模式：直接 `__builtin_memcpy(kdst, (void*)user_va, n)`。野指针 = ring0 `#PF` = PANIC。
> 这是 0.1 里最容易踩、后果最严重的一个坑。

### 4.1 `write` 是 class 1 SHADOW：业务全在 `priv_ctx`

按 `direct_syscall_abi_draft.md` §4.2，`write`（nr=1）归 **class 1 SHADOW**：

- 入口切到特权影子上下文（`priv_stack`，IF=1，可被时钟抢占），业务不在 raw
  `rsp0` 上跑；
- 用户内存校验/拷贝（§4）、环满时用等待队列阻塞、发布 desc，都在 `priv_ctx` 完成；
- 选 class 1 而不是 class 0/2：环满阻塞依赖等待队列，而等待队列只在 SHADOW/
  内核线程上下文成立（class 2 的边界见草案 §4.3）；
- 返回值仍由 dispatcher 统一写 `frame->rax`。

---

## 5. 生命周期

### 5.1 创建

- 在 `process_create` 里，**两条环都建好**：`p->out[0]`(stdout) / `p->out[1]`(stderr)，
  每条预分配 2 MiB 数据块（§3.1）；失败则整个进程创建失败 `-ENOMEM`；
- 创建时间记入 `out_ring::created_us`；
- 单进程前提：此时 `uexec` 已经持有新进程的 tid，创建后即可开始观察。

### 5.2 生产者退出（`exit` / `exit_group` / 异常斩杀）

- 进程退出后，环**仍然留在 PCB 里**，数据不动；
- `uexec` 在 `release_user_process` **之前**把两条环 drain 干净（§7.3）；
- `release_user_process` / `process_teardown` 里统一释放：
  `out_ring_free(p->out[0])`、`out_ring_free(p->out[1])`，各自释放数据块、
  `waiters`、环对象，并按 `kernel_pinned` 回冲（不是 anon 账）；
- 不存在「draining 链」「producer 指针」——没人会绕过 `uexec` 提前释放。

### 5.3 消费者释放

- 消费者只 `tail++`，**不释放环、不释放数据块**（数据块是环的预分配资产）；
- 环对象只由 `process_teardown` 释放，且必须发生在 `uexec` drain 之后；
- 因此没有「消费者认为空 vs 生产者正在写」的释放竞态——释放整个环时进程已死、
  消费者已收手。

### 5.4 迁移

环不随 CPU 迁移，任何核上的生产者/消费者都走 `ring->lock`。不需要 per-CPU 结构。

---

## 6. 阻塞与唤醒

### 6.1 语义

一次 `write` 可超过 8 KiB，按 8192 拆条；环满时可能产生 short write：

```
write(fd, buf, n):                 // 全程在 priv_ctx（class 1）
    if fd != 1 && fd != 2: return -EBADF
    if n == 0:  return 0
    if buf == 0: return -EFAULT
    验证 [buf, buf+n) 可读（§4）

    ring = p->out[fd - 1]
    written = 0
    while written < n:
        chunk = min(OUT_DESC_DATA_MAX, n - written)
        lock(ring)
        if (head - tail) == OUT_RING_DEPTH:
            token = ring->space_gen
            stat_blocks++
            unlock(ring)
            if written > 0: return written        // short write
            block_until_space(ring, token)        // §6.2
            continue
        slot = head % OUT_RING_DEPTH
        user_read_span(buf + written, ring->data + slot*8192, chunk)  // 持锁拷贝
        descs[slot] = {seq++, t_us, chunk, fd, flags}
        head = (head + 1) % OUT_RING_DEPTH
        stat_writes++; stat_bytes += chunk
        unlock(ring)
        written += chunk
    return written
```

要点：

1. **持锁拷贝用户内存**：拷贝前已通过 §4 全区间校验，拷贝本身不会缺页；0.1 单进程
   可接受长窗口。预分配意味着锁内没有分配器调用。
2. **只在「一个字节都没写」时阻塞**，与 POSIX short write 兼容；musl stdio 会重试。
3. 数据块预分配 ⇒ `write` 路径**不会** `-ENOMEM`（只有进程创建会）。
4. flags.bit1 不用：消费者以进程变成 zombie 为终止判据，字段仅保留（§10）。

### 6.2 唤醒原语：复用 `block_if_equal`

class 1 SHADOW 的业务在 `priv_ctx` 执行，返回值由 dispatcher 统一写 `frame->rax`，
不需要自造返回出口。环满时复用现有 `block_if_equal`
（`src/scheduler/kthread_interfaces.cpp`）：

```
block_until_space(ring, token):
    for (;;) {
        if (block_if_equal(ring->waiters, &ring->space_gen, token,
                           task::event_type_t::wait_other) == 0) break;  // 谓词已翻
        lock(ring); free = OUT_RING_DEPTH - (head - tail); unlock(ring);
        if (free > 0) break;
        token = ring->space_gen;
    }
```

- 判谓词（`space_gen`）与入队由 `block_if_equal` 在 `q->lock` 同一临界区完成；
- **不能持 `ring->lock` 睡觉**；入队前已释放环锁；
- 消费者 `tail++` 后 `space_gen++`，再 `bq_pop_all` + 出锁 `bq_flush_pending`；
- 无超时兜底（与 `block_if_equal` 一致）：丢唤醒 = 永久挂起，靠 CI 兜底。
  0.1 的消费者是 `uexec` 轮询，必须保证每轮都 drain（§7.3）。

### 6.3 `space_gen` 的单调性

`uint64_t` 自增，回绕只在 2^64 次释放后发生，不处理。

---

## 7. 消费者模型：只有 kshell

### 7.1 唯一消费者

| 入口 | 形态 | 用途 |
|---|---|---|
| **`uexec` 等待窗口** | kshell 线程在等目标进程退出时，每轮 1 ms 短睡顺带 drain 两条环 | **唯一消费者**：测试程序运行期间就能看到输出 |

- 没有 `uout`、没有默认 pump、没有多 sink、没有模式开关。
- kshell 单线程 ⇒ 同一时刻只有一个消费者，天然不撕数据。
- `out_ring` 不加全局锁，消费者只需 `ring->lock`。

### 7.2 消费顺序与唤醒

每轮把 **stderr 环先 drain 完、再 drain stdout 环**（设计方 2026-12-09 定，顺序固定、
便于复现）：

```
drain_one(ring):
    for (;;) {
        out_desc d;
        lock(ring);
        if (head == tail) { unlock(ring); break; }
        slot = tail % OUT_RING_DEPTH;
        d = descs[slot];
        tail = (tail + 1) % OUT_RING_DEPTH;
        ++space_gen;
        bq_pop_all(waiters);           // 锁内 pop
        unlock(ring);
        bq_flush_pending(waiters);     // 出锁后 flush
        emit(d, ring->data + slot*8192);   // 打印（§7.3.1）
    }
```

- 数据块是环的资产，`emit` 只读、不释放；`tail++` 就把槽让给生产者复用。
- `emit` 必须在 `unlock` 之后调用，避免持环锁打串口/写切片（长时间临界区）。
- 两环独立：stdout 满不会阻塞 stderr 的生产者，反之亦然。

### 7.3 `uexec`：硬超时 + 粒度轮询 + 退出即时收尸

命令签名**保持** `uexec <path> <timeout_us>`——`timeout_us` 是**硬上限**，
不能去掉（设计方 2026-12-09 拍板）。kshell 是单线程：任何命令都必须在有限时间内
返回。2026-12-15 起追加可选 `--mt_cpu_mask 0x<hex>`（前后位置都接受；hex 必须
`0x`/`0X` 前缀，0 = 不限制；旧两参形式完全兼容，见
`thread_cpu_mask_getcpu_draft.md` §3）。改动主体仍在**等待方式**：

```
uexec <path> <timeout_us> [--mt_cpu_mask 0x<hex>]
uexec --mt_cpu_mask 0x<hex> <path> <timeout_us>
```

- **按固定 1 ms 粒度轮询，不一睡到底**：每轮先 `drain(p->out[1])`(stderr) +
  `drain(p->out[0])`(stdout)，再 `zombie_observe`，未死则短睡 1 ms
  （`kthread_sleep_hres`），循环到退出或超时；
- **终止判据 = 进程变成 zombie**：`zombie_observe` 返回 `ZOMBIE_DEAD` 的那一轮，先把
  两条环 drain 干净，再打印一行 `stat_*` 汇总（§9），然后立刻打印
  `time_bank` / `termination` / `obs` 并 `release_user_process`——不额外多睡；
- **`timeout_us` 到点仍未退出**：打印 WARN、返回 `-EBUSY`，资源不回收
  （0.1 没有强制 kill）。这条是 kshell 单线程安全的底线；
- 轮询粒度固定 1 ms；`timeout_us` 仍由调用方显式给出（硬上限）。CI 现有
  `uexec /tests/xxx 200000` 调用不变。

#### 7.3.1 消费打印格式：逐字段 + 全字节 hex → `exec_log_slice`

消费到一条 desc 就打印，直接写进 **kshell 会话日志切片**（`exec_log_slice& out`），
kshell 上看到的就是**回放历史**。格式固定、机器可解析：

```
[uexec]   seq=17
[uexec]   t_us=1234567
[uexec]   len=42
[uexec]   fd=1
[uexec]   flags=0x0000
[uexec]   hex len=42:
[uexec]   0000  68 65 6c 6c 6f 2c 20 77 6f 72 6c 64 0a 00 00 00  |hello, world....|
[uexec]   0010  00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00  |................|
[uexec]   ...
```

约定：

- **元数据逐字段**：`seq` / `t_us` / `len` / `fd` / `flags` 各占一行，字段名固定；
  CI 用 `grep '\[uexec\]   seq='` 一类锚点取值。
- **hex 全量**：从该槽数据起始读满 `len` 字节，**每个字节都打**、不截断；
  每行 16 字节 + 4 位偏移 + ASCII 旁注（不可打印显示 `.`）。
- **规模有界**：`len ≤ 8192` ⇒ 每条 desc 最多 **512 行 hex**，不需要任何上限参数。
- **每条 `print` 一行**：用 `klog::format_to` 拼栈上缓冲，再一次性 `out.print`；
  不要一个字节一条记录（`exec_log_slice` 每条记录一次堆分配）。

> 实现锚点：`exec_log_slice::print(klog::level_t, const char* fmt, ...)` 支持
> `%02x` / `%llx`；行拼装可复用 `klog::format_to`（`log/vprintkv2.h`）。

### 7.4 为什么没有兜底 pump

- 0.1 用户进程只能由 `uexec` 创建，而 `uexec` 在进程存活期间**每轮轮询都 drain**；
- 因此「有人在写、却永远没人消费」的窗口不存在；
- 进程退出后 `uexec` 先 drain 再收尸，残留数据也不会丢；
- 代价：若将来放开「非 uexec 启动的用户进程」或「后台常驻进程」，必须重新引入
  消费者（届时再评估 pump 或全局注册表）。这一条写死为单进程前提的一部分。

### 7.5 没有 `uout`

本期**不设计 `uout`**（设计方 2026-12-09 拍板）。理由：

- 唯一消费者是 `uexec`，它在轮询期间就边消费边打印；
- kshell 上直接看到**回放历史**，不需要再提供一条手动补看命令；
- 少一个命令 = 少一套「按 tid 找 PCB / 多进程选择」的边界。

若将来需要手动补看，再以 `uexec` 同一渲染器为基础加命令，不改环/`write` 的 ABI。

---

## 8. 与 0.1 最小面的关系：别忘了 `exit_group`

musl 的 `exit()` 最终走 **`exit_group`(231)**，不是 60。只做 `write` 不做 `exit_group`，
真实 musl 程序打完 hello 会在退出时拿到 `-ENOSYS`，验收失败。

- `exit_group` 单进程单线程下与 `do_exit` 同语义，直接复用；
- 建议与 `write` 同一批进入 0.1 最小面；
- 这也决定了 §5.2 的退出路径会被真实程序频繁走到，必须验收。

---

## 9. 观测与计费

环形缓冲是**内核特殊缓冲区**，用 `page_state_t::kernel_pinned` 记账（§3.1/§3.2），
**不进 `process::mem` 的 anon 账本**。因此：

- 不新增 `process::mem.out_bytes`；ring 内存由 FPA 的 pinned 统计覆盖；
- reap 日志可打一行**展示用**的 `out_pinned=`（两环预分配总量），只用于对账，
  不参与 anon 配额：

```
reap pid=3 out_pinned=4194304 (kernel_pinned, not anon)
```

- 环头 `stat_*` 由 `uexec` 在收尸前**固定打印一行汇总**（设计方 2026-12-09 拍板）：

```
[uexec] stat stdout:writes=3 bytes=1234 blocks=0 stderr:writes=1 bytes=42 blocks=0
```

  放在最终 drain 之后、`release_user_process` 之前；单行、字段固定，CI 在 hex
  洪水之外可直接判绿。
- 数据块与 `out_ring` 都是 FPA exact 整块分配/释放，按 `kernel_pinned` 回冲；
  不要按写入量重复计。

---

## 10. 已确认决策与余下待拍板

### 10.1 已确认（2026-12-09）

1. 单用户进程 + 环**绑在 PCB 上**，不要全局注册表 / 侵入式链 / 兜底 pump。
2. 回退 **8 KiB/desc**；环创建时**预分配**（运行期零分配）。
3. **双环** stdout/stderr，各 **`OUT_RING_DEPTH = 256`**（实机测试经验绰绰有余）。
4. 两环在 `process_create` 时建好，不懒建。
5. `write` = class 1 SHADOW，业务在 `priv_ctx`。
6. `uexec` 保留 `timeout_us` 硬上限；轮询粒度 **1 ms**；每轮先 **stderr 后 stdout**。
7. 终止判据 = 进程变成 **zombie**；`flags.bit1` 不用，字段仅保留。
8. **不设计 `uout`**；`uexec` 边轮询边消费，消费到就打印进 `exec_log_slice`，
   kshell 上直接看到回放历史。
9. 消费打印 = 元数据逐字段 + 每字节 hex；8K 上界 ⇒ ≤512 行/desc，无额外上限。
10. `uexec` 收尸前**固定打印一行 `stat_*` 汇总**（writes/bytes/blocks，含 stdout/stderr），
    放在最终 drain 之后、`release_user_process` 之前。
11. 环内存（`out_ring` 对象含 `descs[]` + desc-data 预分配）**用
    `page_state_t::kernel_pinned` 记账**，视为内核特殊缓冲区，**不计入**
    `process::mem` 的 anon 账本。
12. spdb / 多 sink / 动态分配本期不做。

### 10.2 余下待拍板

暂无——实现过程中若遇到记账/打印细节问题，再按实际反馈补。

---

## 11. 风险清单

| # | 风险 | 处置 |
|---|---|---|
| R1 | 直接 `memcpy` 用户指针 → ring0 `#PF` → PANIC | §4 安全拷贝，单独一拍先落地 |
| R2 | 进程退出丢输出（printf 后立刻 exit） | §5.2 环留 PCB；§7.3 收尸前 drain |
| R3 | 没有消费者时 `write` 永久阻塞 | §7.4 单进程前提：只有 `uexec` 启动进程，uexec 必然在消费 |
| R4 | 持 ring 锁睡觉 | §6.2；入队前释放环锁 |
| R5 | 唤醒丢事件（判谓词与入队不在同一锁） | §6.2；复用 `block_if_equal` 的 `task_wait_queue` 纪律 |
| R6 | 两环共用一把锁/一个消费者导致互相拖累 | §3 两环独立 `lock`；§7.2 分别 drain |
| R7 | 消费者未及时 drain 导致写者阻塞 | §7.3 每轮轮询都 drain；`timeout_us` 给测试兜底 |
| R8 | 时间戳用裸 TSC，TCG 多核乱跳 | 用 `ktime::get_microsecond_stamp()` |
| R9 | 4 MiB/进程预分配在小内存环境不可用 | §3.2 明确成本；`kernel_pinned` 记账，单进程测试环境可接受；不够再调 depth |
| R10 | 进程创建失败后已分配的一条环泄漏 | §5.1 建环失败走统一 `out_ring_free`，与 teardown 同路径 |
| R11 | `uexec` 超时返回但进程仍在写 → 后续无消费者 | §7.3 超时打印 WARN；资源不回收；此时 shell 已回到提示符，需人工/复位处理（0.1 已知限制） |
| R12 | 大 `write` short write 后调用方未重试 | §6.1 明确返回已接受字节数；musl stdio 会重试；验收覆盖 |

---

## 12. 验收

### 12.1 用户态程序（0.1 世代）

| 程序 | 行为 | 判据 |
|---|---|---|
| `uwrite` | `write(1, "hello\n", 6)` 后 `exit(7)` | `[uexec] seq=0`、`len=6`、`fd=1` 各字段行齐全；hex 行含 `68 65 6c 6c 6f 0a`；exit 7 |
| `uwrite_big` | 写 20000 B | 3 条 desc（8192/8192/3616），seq 连续，总长 20000，顺序正确 |
| `uwrite_stderr` | 分别写 fd1 和 fd2 | 两条环各自 `seq=0`；按先 stderr 后 stdout 顺序打出 |
| `uwrite_block` | 写满环后再写 | `stat_blocks >= 1`；`uexec` 下一轮 drain 后继续推进；无 PANIC |
| `uwrite_exit` | 写 1 条后立刻 `exit(0)` | 进程已 reap 前 `uexec` 已读到该条（收尸前 drain） |
| `uwrite_badfd` | `write(3, ...)` / `write(1, 0, 10)` | `-EBADF` / `-EFAULT`，无 PANIC |
| `uwrite_badptr` | `write(1, 0xdeadbeef, 16)` | `-EFAULT`，无 PANIC（证明 §4 生效） |

### 12.2 内核侧

- `uexec` 收尸前打印的 `writes/bytes/blocks` 汇总与用户程序行为对得上；
- reap 日志有 `out_pinned`（kernel_pinned 展示量），且释放后 FPA pinned 回到基线；
- 6 轮 `uexec` 后 FPA 回到基线（两条 2 MiB 数据块 + `out_ring` 页都回收）；
- `uexec` 在程序运行期间即时打出输出，且 `timeout_us` 到点能按时返回。

### 12.3 环境

TCG 必过（纯内存 + 阻塞调度，与硬件无关）；KVM 顺带。多进程 / spdb / 真机回传
本期不验收。

---

## 13. 提交拆分

1. `user: 用户内存安全读写原语`（§4；与 TLS 共用，谁先谁落）
2. `sched: out_ring 数据结构 + 双环预分配 + PCB 槽位`（§3/§5，不含 syscall）
3. `usys: write(1/2) 作为 class 1 SHADOW 接入双环`（§4.1/§6，含阻塞与 short write）
4. `usys: exit_group 复用 do_exit`（§8）
5. `kshell: uexec 保留 timeout，1ms 轮询消费双环（先 stderr 后 stdout）+ 退出即时收尸`（§7.2/§7.3）
6. `kshell: desc hex 渲染器（逐字段 + 全字节）+ uexec 回放输出`（§7.3.1）
7. `userland: uwrite* 测试程序`（§12.1）
8. `Docs: 验收结论与实测`

每笔可编译；2 之后 3 之前可以先合，但 3 合入前必须已经过 1。

---

## 14. 参考

- `Docs/SparrowOS_user_call/libc_capability_0_1_draft.md` §5
- `Docs/SparrowOS_user_call/direct_syscall_abi_draft.md` §4.2（class 1 SHADOW）
- `Docs/SparrowOS_user_call/tls_fs_gs_0_1_draft.md` §7（安全读写原语）
- `Docs/SparrowOS_user_call/user_process_exit_reap_draft.md`
- 代码锚点：
  - `src/user/uexec.cpp`（观察窗口、`zombie_observe`、`release_user_process`）
  - `src/user/syscall.cpp`（dispatcher；class 1 处理与 `frame->rax` 回写）
  - `src/scheduler/kthread_interfaces.cpp`（`block_if_equal` / `kthread_sleep_hres`）
  - `src/include/log/exec_log_slice.h`（消费输出承载）
  - `src/include/ktime.h`（时间戳入口）
  - `src/include/Scheduler/wait_queue.h`（等待队列纪律）
  - `src/include/memory/memory_base.h`（`page_state_t::kernel_pinned`）
  - `src/include/memory/FreePagesAllocator.h`（2 MiB exact 预分配、pinned 记账）

---

## 15. 实现状态（2026-12-09 milestone）

> 本节是**实测记录**，不是新契约；契约部分以上文与代码为准。

已落地（本地 commit 顺序）：

1. `sched: out_ring 双环预分配 + PCB 槽位 + teardown`
2. `usys: write(1/2) 接入双环（非阻塞里程碑版）`
3. `kshell: uexec 1ms 轮询消费双环 + hex 回放 + stat 汇总`
4. `userland: uwrite 测试程序 + /tests 打包 + 验收脚本`
5. `usys: exit_group(231) 复用 do_exit`（M2）
6. `userland: M2 输出完整性测试 + 验收脚本`
7. 本文件

### 15.1 milestone 实测（TCG / SCRIPT 前端 / stock QEMU）

命令：`uexec /tests/uwrite 200000`（`scripts/kshell/console_ring_0_1.txt`）

串口关键行：

```
[uexec]   seq=0 ... len=5 fd=2 flags=0x0000
[uexec]   0000  6f 6f 70 73 0a                    |oops.|
[uexec]   seq=0 ... len=6 fd=1 flags=0x0000
[uexec]   0000  68 65 6c 6c 6f 0a                 |hello.|
[uexec] stat stdout:writes=1 bytes=6 blocks=0 stderr:writes=1 bytes=5 blocks=0
[uexec] termination tid=8 kind=exited status=7
[uexec] reaped tid=8 exit=7 ...
##SCRIPT_DONE## status=OK ... failed=0 unknown=0 parse_err=0
```

- 顺序符合 §7.2：先 stderr 后 stdout。
- `write` 的三种返回都验证到：fd1/fd2 完整接收、fd3 = `-EBADF`。
- FPA：首跳 `delta=-640`（分配器首次做 2 MiB exact 切分的一次性水位），
  同一会话第二跳 `delta=0`，基线稳定，判为无逐进程泄漏。

### 15.1.1 M2 实测（TCG，2026-12-10）

命令：`scripts/kshell/console_ring_0_1_m2.txt`（4 个程序，`##SCRIPT_DONE## status=OK`，
`0 PANIC`）：

| 程序 | 实测 |
|---|---|
| `ubadptr` | `-EFAULT` 在内核内部消化，程序 `exit=7`；`stat stdout:writes=0` |
| `uwrite_seq` | 三条 desc `seq=0/1/2`、`len=1/2/3`、hex `41` / `42 43` / `44 45 46` |
| `uexitgroup` | 一条 `bye\n` desc；`termination kind=exited status=7` |
| `uwrite_big` | `len=8192 / 8192 / 3616`，`seq=0/1/2`，`stat bytes=20000`；hex 逐字节匹配 pattern |

同一会话 FPA：首跳 `-640`（已知一次性切分），其后全部 `delta=0`。

### 15.2 已知偏离（必须保留在案）

- **`write` 当前是非阻塞版**：dispatcher 尚无 `priv_ctx` 影子上下文，class 1
  直接在 `rsp0`、IF=0 上跑。因此环满时：
  - 已写入 > 0 → short write；
  - 一字未进 → `-EAGAIN`。
  §6 要求的「环满在 `priv_ctx` 阻塞」**尚未实现**，等影子上下文那一笔；
  不在本 milestone 冒充完成。
- 因无等待队列，`out_ring` 暂不含 `waiters` / `space_gen` 的唤醒路径
  （`space_gen` 字段保留，消费者仍 `+1`，留给后续阻塞实现）。
- `stat_blocks` 在当前版本恒为 0（只有阻塞才计数）。
- `exit_group`(231) 已在 M2 接入（class 2，单进程复用 `do_exit`），
  `uexitgroup` 已实测 `status=7`；真实 musl 程序不再缺这一环。
- 大写入的拆分由 `write` 内核侧完成（8 KiB/条），用户程序只看到返回总字节数；
  M2 实测 20000 B → 8192/8192/3616。

---

## 16. 后续里程碑（2026-12-10 规划）

> 只规划「输出通道」这条线；每个里程碑独立可验收，不把下一里程碑的假设
> 塞进当前实现。

### M2 — 输出通道完整性（非阻塞阶段收口）

目标：把当前非阻塞 `write` 的语义边界全部变成可复现的测试，并补齐 libc
最小面里与退出相关的硬缺口。

| 项 | 内容 | 判据 |
|---|---|---|
| `exit_group` | nr=231 / class 2，单进程语义 = `do_exit` 复用 | 用户程序 `exit_group(7)` 被 reaper 记为 `exit=7` |
| 大写入 | `uwrite_big` 写 20000 B | 3 条 desc（8192/8192/3616），seq 连续、内容逐字节正确 |
| 野指针 | `uwrite_badptr` 写 `0xdeadbeef` | `-EFAULT`，无 PANIC（证明 §4 生效） |
| 退出即输出 | `uwrite_exitgroup` 写 1 条后立刻 `exit_group` | 收尸前 uexec 已回放该条 |
| 连续运行 | 同一会话连跑多个程序 | 每跳 FPA 稳定，第二跳起 `delta=0` |

本里程碑**不引入**阻塞、不碰调度器；环满行为继续是 short write / `-EAGAIN`。

### M3 — 阻塞写入（需要 `priv_ctx` 影子上下文）

目标：让 `write` 真正兑现 class 1 SHADOW 的契约，环满时阻塞而不是失败。

前置（缺一不可）：
1. task v3 的竖直切换落地：`priv_stack` + `priv_ctx` + IF=1 可抢占；
   `int 227` 的 class 1 入口切影子，返回沿保存帧恢复。
2. `Docs/Sched/priv_stack_layout.md` 的栈布局与 guard page 已实现并自检。

本里程碑内容：
- `out_ring` 增加 `waiters`（`task_wait_queue`）与 `space_gen` 唤醒 token；
- 写者环满：`block_if_equal(waiters, &space_gen, token, wait_other)`，
  判谓词与入队必须在 `q->lock` 同一临界区；**不得持 `ring->lock` 睡觉**；
- 消费者 `tail++` 后 `space_gen++` → `bq_pop_all` → 出锁 `bq_flush_pending`；
- `stat_blocks` 开始有真实计数。

验收：环满写者不占 CPU、drain 后继续；无丢唤醒；`uexec timeout` 到点仍能
返回且不把内核锁死（超时进程资源保留的既有限制不变）。

### M4 — 真实 libc hello（静态 musl）

目标：`printf("hello\n")` 走真实 libc 路径落到本输出环。

前置：`Docs/SparrowOS_user_call/libc_capability_0_1_draft.md` 的 TLS/FPU/
auxv/stdio 面就绪；`exit_group` 已在 M2 补齐。

验收：静态 musl `hello` 由 `uexec` 启动，kshell 回放 `hello\n` 的 desc，
退出码正确，无 PANIC。

### M5 — 0.2 重定向（不在 0.1）

把消费者从 `exec_log_slice` 换成 VFS 文件；`write` ABI 与环布局不变。
仅作方向锚点，不排期。

### 依赖关系

```
M2（非阻塞收口 + exit_group）
  └─ M3（priv_ctx 影子 + 阻塞写）── 独立于 M4 的 libc 面
       └─ M4（musl hello）── 还依赖 libc/TLS 线
            └─ M5（0.2 VFS 重定向）
```

M3 与 M4 可以并行推进，但 M3 的调度器改动必须先有设计方对 task v3 竖直
切换的拍板；M2 不需要任何新架构决策，可立即开工。
