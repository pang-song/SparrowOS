# futex 生产者-消费者验收 · 实现与测试计划（PM WBS）

> **历史提示（2026-12-18，跳 4）**：kshell `uexec` 命令已退役，由 `run <path> [args...] [--mt_cpu_mask 0x<hex>]` + `wait <tid> <max_us>` 取代；本文中的 `uexec` 命令/日志/内部函数名属于当时的历史记录（含已删除的源码路径与 `uexec_assert.py`），现行设计见 `Docs/SparrowOS_user_call/kshell_archipelago_multiproc_draft.md`。

> 草案 — 2026-12-10
> 定位：把「`../操作系统实验2/src/producer_consumer.c` 的表演」搬到 SparrowOS
> 用户态，作为 futex 0.1（WAIT/WAKE）的**最终验收**。本文只写怎么拆、改哪些
> 文件、怎么判绿；futex 协议本身见 `futex_0_1_draft.md`。
> 性质：draft，未编译 / 未跑 TCG，随时可被设计方覆盖。

---

## 0. 目标与最终判据

### 0.1 目标形态

原实验是 **1 生产者进程 + 1 消费者进程 + System V 共享内存/信号量**。
SparrowOS 0.1 **没有** `fork` / `shmget` / `semget` / `waitpid`，也不引入它们。
验收形态改为：

- **1 进程 : 2 线程**（`user_thread_spawn`，共享同一 `AddressSpace`）；
- 共享状态放进程级静态内存（线程同 AS，天然共享，不需要 shm）；
- `mutex / empty / full` 三个信号量**用 futex 在用户态自建**；
- 输出走 `write(1/2)`，由 `uexec` 边跑边 drain，串口可见；
- 主线程到点置 `stop`，等两个 worker 收尾，再打印汇总并 `exit_group(0)`。

### 0.2 最终命令（SCRIPT 前端，TCG stock QEMU）

```
uexec /tests/upc_futex 8000000
```

### 0.3 判绿（缺一不可）

1. `uexec` 不超时、不 panic，收尸成功；
2. 用户进程 `exit=0`；
3. `[uexec] threads total=3 zombie=3`（leader + producer + consumer）；
4. 解码后的用户日志满足：
   - `PC_START` 出现 1 次；
   - `PC_SUMMARY` 出现 1 次，且 `produced - consumed == remaining`、`remaining <= 5`；
   - `PC_PASS` 出现 1 次；
   - `full_waits >= 1` 且 `empty_waits >= 1`（两条同步路径都被走到）；
   - 消费者取到的产品序号**严格递增无缺口**（`seq == next_expected` 全程成立）；
   - 缓冲区 `count` 全程落在 `[0, 5]`；
5. `##SCRIPT_DONE## status=OK failed=0 unknown=0 parse_err=0`；
6. 全程无 `PANIC` / `USER-FAULT` / `PC_FAIL`；
7. 收尸后 FPA 空闲页回到执行前（允许 HCB 首次撑大的已知基线，见 §6.4）。

> 注意：`uexec` 只保证「程序跑完」，**不按用户 exit 码判失败**。所以 exit=0、
> 日志断言必须由宿主机侧 `uexec_assert.py` 补判，不能只看 `##SCRIPT_DONE##`。

---

## 1. 原程序 → SparrowOS 差距表

| 原程序 | 用途 | SparrowOS 替代 |
|---|---|---|
| `fork()` ×2 | 两个并发执行体 | `user_thread_spawn` ×2（0.1，class 1） |
| `shmget/shmat` | 共享缓冲区与计数 | 进程级静态变量（线程共享 AS） |
| `semget/semctl/semop` | mutex/empty/full | 用户态 futex 信号量（§2.2） |
| `semtimedop` 100 ms | 可被 stop 打断的等待 | `futex_wait(..., expected, 100000)` |
| `signal(SIGINT/SIGTERM)` | stop 标志 | 主线程到点直接写 `g_stop=1` |
| `nanosleep` | 节拍 | `user_nanosleep`（class 2） |
| `write(STDOUT)` | 整行输出 | `user_write(1, line, len)` |
| `time/localtime/strftime` | 时间戳 | 不取墙钟；`uexec` 每条 write 自带 `t_us` |
| `rand_r` | 随机产品号 | 改用**单调递增序号**，便于严格校验 |
| `printf/vsnprintf/strerror` | 格式化 | 手写十进制/十六进制小工具，不引 libc |
| `waitpid` | 等子进程 | `clear_child_tid`：内核退出时写 0 + wake；主线程 `futex_wait` 等值变 0 |
| `shmdt/shmctl/semctl(RMID)` | 资源释放 | 无（静态内存随进程收尸释放） |

**纪律**：原程序里的姓名缩写/学号等个人信息**不进 kernel 仓**（宪法 §7.8 的仓库
分工精神）；验收程序只用中性测试标识，报告侧需要时在实验仓填。

---

## 2. 验收程序 `upc_futex`

路径：`userland/0.1/apps/upc_futex/main.cpp`
（原文件是 C，但 0.1 userland 是 freestanding C++；**移植，不直接编译原文件**。）

### 2.1 共享状态（全部 `alignas(8)`，futex 字必须是 8 字节对齐 u64）

```cpp
constexpr int BUF_SIZE = 5;

struct Sem { alignas(8) u64 count; };   // futex 字就是 count

struct shared_area {
    alignas(8) u64 mutex;   // 1 = 可用
    alignas(8) u64 empty;   // 初值 BUF_SIZE
    alignas(8) u64 full;    // 初值 0
    // clear_child_tid join：每 worker 一格，初值 1；线程退出时内核写 0 + wake。
    // （ufutex_smoke 的纯 wait/wake 场景可另用一格 done 计数，不属于 PC 主路径。）
    alignas(8) u64 child_tid[2];
    int  buf[BUF_SIZE];
    u32  in, out, count;
    u64  produced, consumed;
    u32  full_waits, empty_waits;
    volatile int stop;
};
static shared_area g;
```

- `mutex/empty/full/child_tid[]` 都是 `u64` 且 8 字节对齐，直接作为 `uaddr` 传给 futex。
- 线程共享 AS ⇒ 静态区天然共享；**不需要** mmap 共享段。
- 每个 worker 的用户栈仍用 `user_mmap(MAP_PRIVATE|MAP_ANONYMOUS)`（照抄
  `uthreads_smoke`），64 KiB。

### 2.2 用户态 futex 信号量

```cpp
// 返回：0 = 取到；1 = 超时（调用方自行看 stop）；负 = -errno
int sem_p(u64* c, u64 timeout_us)
{
    for (;;) {
        u64 v = __atomic_load_n(c, __ATOMIC_ACQUIRE);
        while (v > 0) {
            if (__atomic_compare_exchange_n(c, &v, v - 1, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                return 0;
            // CAS 失败：v 已被刷成当前值，重试
        }
        long r = user_futex_wait((u64)c, 0, timeout_us);   // expected = 0
        if (r == 0) continue;                              // 正常唤醒，重抢
        if (r == -EAGAIN) continue;                        // 值已翻，重抢
        if (r == -ETIMEDOUT) {
            // 超时后必须再读一次：可能恰好在超时与返回之间被 post
            if (__atomic_load_n(c, __ATOMIC_ACQUIRE) != 0) continue;
            return 1;
        }
        return (int)r;
    }
}

void sem_v(u64* c)
{
    __atomic_fetch_add(c, 1, __ATOMIC_RELEASE);
    user_futex_wake((u64)c, 1);   // n = 1；n=~0ull 用于“醒全部”
}
```

- 所有 P 都带 `timeout_us`（建议 100 ms），这样 `stop` 最迟 100 ms 内被看到；
  原程序的 `SEM_UNDO` / 进程崩溃回滚**不做**（线程模型下没有 System V 的撤销语义）。
- `mutex` 的超时返回后**不得**进临界区，只是回循环头看 `stop`。

### 2.3 生产者 / 消费者

- 生产者：`sem_p(&empty)` → `sem_p(&mutex)` → 写 `buf[in]`、`in=(in+1)%5`、
  `count++`、`produced++` → 打印 → `sem_v(&mutex)` → `sem_v(&full)` → `nanosleep(прod_ms)`。
- 消费者：`sem_p(&full)` → `sem_p(&mutex)` → 取 `buf[out]`、校验序号、`out=(out+1)%5`、
  `count--`、`consumed++` → 打印 → `sem_v(&mutex)` → `sem_v(&empty)` → `nanosleep(cons_ms)`。
- 打印放在 mutex 临界区内（与原程序一致：日志顺序 = 缓冲区状态顺序）。
- 产品号改用**单调序号**：`product = produced`（写入前取），消费者校验
  `product == next_expected`，不匹配立即 `PC_FAIL` 并 `exit(5)`。
- `full_waits/empty_waits` 各用「一段阻塞只记一次」的 `blocked` 局部标志
  （照抄原程序），用于证明两条路径都被走到。

### 2.4 停止与收尾（v1 用 `clear_child_tid` join）

`clear_child_tid` 的 exit wake 在 v1 必须完成，所以验收程序直接用这条路径 join，
不再靠固定睡眠猜时间：

```
主线程：
  1) 打印 PC_START，spawn producer、consumer（SPAWN_IMMEDIATE）
     · 每个 worker 的 sparrow_thread_ctx.clear_child_tid = &g.child_tid[i]
     · 主线程预先写 g.child_tid[i] = 1（非 0，join 的“未退出”值）
  2) run_ms 到点：g.stop = 1
  3) 对每个 worker：futex_wait(&g.child_tid[i], 1, 100ms) 循环到值变 0
     （内核在线程退出时写 0 + wake；这就是 clear_child_tid join）
  4) 打印 PC_SUMMARY（produced/consumed/remaining/full_waits/empty_waits）
  5) 校验不变量；通过则 PC_PASS + user_exit_group(0)，失败则 PC_FAIL + exit_group(5)
```

- worker 收到 `stop` 后不再生产/消费，打印自己的结束行，然后 `user_exit(0)`；
  内核在退出路径写 `*clear_child_tid = 0` 并 `futex_wake(addr, 1)`。
- 主线程等的是“值变 0”，不是“计数到 2”；`g.child_tid[]` 是 u64、8 字节对齐，
  直接作为 futex 字。
- 顺带验收“多等待者 + exit wake”；`user_exit_group(0)` 前两个 worker 已退出，
  组终止只作兜底，不作为正常路径。
- 另保留一个显式 `done` futex 只用于 `ufutex_smoke` 的纯 wait/wake 场景，
  PC 主路径不依赖它。

### 2.5 日志协议（全 ASCII，便于宿主断言）

每行一次 `write`，避免交错；**不使用中文**，所有锚点与正文都是 ASCII，
解码器可直接按字节匹配：

```
PC_START buf=5 prod_ms=100 cons_ms=150 run_ms=3000
PC_P seq=12 id=42 buf=[A12 A13 A14 A15 A16] count=5/5
PC_C seq=13 id=42 buf=[A13 A14 A15 A16] count=4/5
PC_FULL_WAIT count=5/5
PC_EMPTY_WAIT count=0/5
PC_WORKER_DONE role=producer produced=12
PC_SUMMARY produced=12 consumed=8 remaining=4 full_waits=1 empty_waits=2
PC_PASS
```

- `PC_FAIL <reason>` 后立即 `exit(5)`。
- `buf=` 里只放当前有效项（按 `out` 起的环形顺序），便于人工对照。

### 2.6 参数档位

| 档位 | prod_ms | cons_ms | run_ms | P 超时 | 总时长 | 用途 |
|---|---|---|---|---|---|---|
| TCG-default（默认） | 100 | 150 | 3000 | 100 ms | ~3 s | TCG/CI，约 1.5 s 填满 5 格，能同时看到 full/empty |
| TCG-fast | 50 | 75 | 2000 | 50 ms | ~2 s | 短跑 / 5x 重复 / 定时器粒度压测 |
| 实机-ms | 10 | 15 | 1000 | 20 ms | ~1 s | LpVice/KVM 的 ms 级表演 |

- 三档都保持 `producer < consumer` 速率，确保先出现 empty 等待、后出现 full 等待。
- 默认仍取 `TCG-default`；`TCG-fast` 不替代它，只用于短跑与压力场景。
- 判据不因档位改变（§0.3）。

---

## 3. 用户态 shim（0.1 世代）

新增：

- `src/include/abi/usercall_abi.h`：
  - `SPARROW_NR_FUTEX_WAIT = 0x1002`（class 2）；
  - `SPARROW_NR_FUTEX_WAKE = 0x1003`（class 1）；
  - `SPARROW_NR_FUTEX_WAIT/WAKE`（纯 nr；类型由 rodata 表绑定 BLOCK/SHADOW）；
  - `ETIMEDOUT_V = 110`。
- `userland/0.1/include/user_futex.h`：
  ```c
  extern "C" long user_futex_wait(unsigned long uaddr, unsigned long expected,
                                  unsigned long wake_off_us);
  extern "C" long user_futex_wake(unsigned long uaddr, unsigned long n);
  ```
- `userland/0.1/runtime/futex.cpp`：与 `thread_spawn.cpp` 同款 `int $227` shim。
- `userland/0.1/CMakeLists.txt`：把 `runtime/futex.cpp` 加进 `ul_0_1_runtime`。

> 先落 shim + 一个 `ufutex_smoke`，再接 PC 程序；不要一开始就拿 PC 当第一个
> futex 调用者。

---

## 4. 内核实现 WBS（依赖顺序）

> 详细协议、锁序、状态机见 `futex_0_1_draft.md` §2–§5。这里只列工作包与判据。

### K1 — `task` 字段 + 桶结构（独立）

- `task.h` 本体加 `futex_as / futex_uaddr / futex_expect / futex_home / futex_claim`；
- `AddressSpace` 加 `futex_bucket futex_table[256]`（或全局表 + AS key，二选一，
  当前草案选挂 AS）；
- 桶用现成 `task_wait_queue`（`wait_node` 侵入式链 + `lock`），不新增节点类型；
- 桶锁的构造：AS 创建路径必须逐个 placement new / 构造 `spinlock_cpp_t`，
  不得靠清零。

**判据**：编译通过；AS 创建/销毁无泄漏；`uthreads_smoke` 回归不变。

### K2 — 用户字读取 + 键/桶定位（独立）

- `(as,uaddr)` → bucket，精确匹配；
- 8 字节对齐校验；不睡眠读（页表校验 + GPR load），失败 `-EFAULT`。

**判据**：宿主/内核单测式命令可读可拒绝；非对齐返回 `-EINVAL`。

### K3 — `futex_wait` class 2 提交路径（核心）

- 在 `user/syscall.cpp` 加 `do_futex_wait`；
- 仿 `sleep_hres_commit`，但：
  1. 持 bucket 锁做 expected 比较 + 入桶；
  2. 持 bucket 锁 + `task_lock` 做 `kthread_common_save` / `set_blocked` /
     `on_blockers_queue_bit=true`；
  3. **在同一个 bucket 锁临界区内插入 `timer_node`**（wake_off != 0）；
  4. 放锁后 `arm_if_needed`，然后 `next_task_with_routine()`；
- 返回值在切走前写 `uctx->xtd_ctx.rax = 0`。

**判据**：`ufutex_smoke` 的基本 wait/wake 与 -EAGAIN 通过；不踩 TSS.rsp0 OOR。

### K4 — `futex_wake` class 1（核心）

- 精确匹配 `(as,uaddr)`，从队首认领至多 n 个；
- `claim` 状态机：`queued → claimed_wake`，摘链、清 `futex_home`；
- 出锁后逐个 `timer_cancel_sync`；再复用 `bq_flush_pending` 的调度部分
  （它写 `priv_ctx.rax`，对 class 2 的 uctx 返回帧无害，但返回码已提前写好）；
- `n == ~0ull` 时按 64 一批循环，不把 `~0ull` 塞进 `uint32_t` 形参。

**判据**：多等待者 wake(1)/wake(~0ull)；同桶不同地址不误伤。

### K5 — 超时回调（核心）

- 新 `futex_timer_expire(void*)`：在 ISR 内取 bucket 锁、单认领
  `claimed_timeout`、摘链；写 `uctx->xtd_ctx.rax = -ETIMEDOUT`；set_ready；
- 与 `futex_wake` 的 claim 互斥，杜绝「双唤醒 / 双不管」。

**判据**：超时返回 `-ETIMEDOUT`；wake 与超时并发压测无双 set_ready。

### K6 — 击杀 / 退出摘链（依赖 K4）

- `send_pending` 增加 futex 分支：`futex_home != nullptr` 时按桶锁摘链 +
  清 claim + cancel timer，再走既有两段式唤醒；
- `do_thread_exit` 的 `clear_child_tid`：先写 0，再 `futex_wake(addr,1)`；
- 组终止 + 阻塞在 futex 的线程必须能立即死，且 AS ref 正常释放。

**判据**：`u4_exitgroup` 类测试里加一个 futex 等待线程；uexec 不超时、无泄漏。

### K7 — syscall 分发接线（收尾）

- `user_abi_cpp_enter` 表加 0x1002/0x1003，校验 class：
  wait=2、wake=1，错 class → `-EINVAL`；
- 未实现时返回 `-ENOSYS` 的分支要保留给旧镜像。

**判据**：错 class 返回 `-EINVAL`；未知 nr 仍 `-ENOSYS`。

---

## 5. 构建与打包

1. `userland/0.1/CMakeLists.txt`：
   - `ul01_app(upc_futex apps/upc_futex/main.cpp)`
   - `ul01_app(ufutex_smoke apps/ufutex_smoke/main.cpp)`
2. `configs/initramfs_config.json`（以及 `var/` 的本机覆盖按需）：
   - `/tests/upc_futex` ← `userland/0.1/build/upc_futex`
   - `/tests/ufutex_smoke` ← `.../ufutex_smoke`
   - `/scripts/futex_smoke.txt` ← `scripts/kshell/futex_smoke.txt`
   - `/scripts/futex_pc.txt` ← `scripts/kshell/futex_pc.txt`
3. `scripts/kshell/futex_smoke.txt` / `futex_pc.txt`：只放 `uexec` 行 + 注释。
4. 宿主断言工具：`dev_tools/kshell-ci/uexec_assert.py`（§6.3）。

---

## 6. 测试设计

### 6.1 T0 — 构建与静态自检

- `scripts/build_image.sh` 全量通过；
- 两个新 app 通过 `userland/tools/check_elf.sh`（严格 ABI）；
- `kernel.elf` 的 `%xmm/%ymm` 扫描不新增（futex 是纯 GPR 路径）。

### 6.2 T1 — `ufutex_smoke`（内核原语级，先于 PC）

一个程序内顺序跑 6 个场景，每个场景打印 `FS_CASE n PASS/FAIL`：

| # | 场景 | 期望 |
|---|---|---|
| 1 | A 等 `w=0`，B 置 1 并 wake(1) | A 返回 0 |
| 2 | `w=1`，wait expected=0 | `-EAGAIN`，不睡 |
| 3 | 等 expected=0，wake_off=20ms，无唤醒者 | `-ETIMEDOUT` |
| 4 | 3 个等待者，wake(1) 再 wake(~0ull) | 先 1 后 2，计数正确 |
| 5 | 两个不同 uaddr 命中同桶 | 互不误伤（A 不被 B 的 wake 叫醒） |
| 6 | 一个线程无限等，主线程 exit_group | 进程整体退出，uexec 不超时、无泄漏 |
| 7 | `clear_child_tid` join：子线程退出 | 内核写 0 + wake，等待方返回 0 |

判据：`FS_CASE 1..9 PASS` + `FS_PASS` + `uexec` 收尸 `exit=7`
（场景 6 的终态就是 `exit_group(7)`，不是 0）。

### 6.3 T2 — `upc_futex` 主验收

```
uexec /tests/upc_futex 8000000
```

判据见 §0.3。宿主侧：

```sh
dev_tools/kshell-ci/run-script.sh --mode tcg --script /scripts/futex_pc.txt \
    --timeout 120 --work /tmp/kshell-futex-pc
python3 dev_tools/kshell-ci/uexec_assert.py \
    /tmp/kshell-futex-pc/script.serial --profile pc
```

`uexec_assert.py` 职责：

1. 解析串口里的 `[uexec] seq/t_us/len/fd/flags/hex` 记录；
2. 按 `fd` 重组每个 desc 的字节，拼回用户 stdout/stderr；
3. 在 stdout 里找 `PC_START / PC_SUMMARY / PC_PASS / PC_FAIL`；
4. 校验 §0.3 的计数与不变量；
5. 顺带从 `t_us` 估算首尾时间跨度，防止“根本没跑”却误判。

> 为什么需要解码器：`uexec` 目前把用户输出打成 **hex + ASCII 旁注**
> （`src/user/uexec.cpp:emit_desc`），直接 grep 文本会被 16 字节/行切碎。

### 6.4 T3 — 重复与泄漏

```
run-script.sh --mode kvm --script /scripts/futex_pc_x5.txt --smp 8 \
    --review NONE --work /tmp/futex-t4/x5
```

`futex_pc_x5.txt` 已把 `meminfo` + 5 次 `uexec /tests/upc_futex` 串在一个
boot 里（同一个 QEMU 实例），这样才分得清「每趟泄漏」与「首趟 HCB/每核堆
一次性撑大」。

判据：

- 5 次都 `PC_PASS`；
- FPA free 前两趟允许一次性下降（HCB 撑大，见
  `scripts/kshell/uthreads_smoke_mem.txt` 的既有结论），第 3 趟起持平；
- `HEAP used` 每趟回落到基线；
- page-table pages live 持平。

### 6.5 T4 — 负例 / 边界

| 场景 | 期望 |
|---|---|
| `uaddr` 非 8 字节对齐 | `-EINVAL`（`FS_CASE` 增加） |
| `wake_off` 溢出 | `-EINVAL`，不静默变无限 |
| 错 class（wait 传 1 / wake 传 2） | `-EINVAL` |
| 进程在 futex 等待中被 exit_group | 立即死，无 PANIC，节点离链 |
| 同键 3 等待者 + wake(2) | 唤醒 2 个，剩 1 个超时/后续唤醒 |

### 6.6 T5 — 实机 ms 档（可选，LpVice + SpDB）

- 用 `SPARROW_PC_PROFILE=ms` 编译或运行时选择 10/15 ms 档；
- 判据同 §0.3，总时长约 1 s；
- 该档不作为 TCG 的 CI 门禁，只作为“ms 级表演”的实机证据。

---

## 7. 风险与对策

| 风险 | 后果 | 对策 |
|---|---|---|
| class 2 在 int-227 栈上停留/开中断 | TSS.rsp0 OOR panic | 入桶即 `kthread_common_save` + 切走，绝不 `sti`；K3 单独一跳验收 |
| 先入桶、后 arm timer | wake 先到 → cancel 未插入的 timer → 永久挂起 | timer 插入与入桶同处 bucket 锁（`futex_0_1_draft.md` §3.1 第 6 步） |
| wake 与 timeout 双认领 | 双 set_ready / 双不管 | `claim` 状态机，全部在桶锁内迁移 |
| 持桶锁调 `timer_cancel_sync` | 与时钟 ISR 互等 | 先放桶锁，再 cancel |
| 只用 uaddr 做键 | 跨进程误唤醒 | 键 = `(AddressSpace*, uaddr)` |
| 用户态 sem 丢唤醒 | 消费者永久阻塞 | expected=0 的锁内比较；post 用 release 语义 + wake |
| uexec 只打 hex | 无法直接 grep 文本 | `uexec_assert.py` 解码 |
| TCG 定时器粒度 | 100 ms 节拍抖动 | TCG 档允许 150/200 ms；判据只看事件顺序与不变量 |
| write 环阻塞 | 生产者在临界区内卡住 | 日志保持短行；`write` 已有环满阻塞 + uexec 持续 drain |

---

## 8. 建议 commit 切片（每跳可编译）

1. `sched/futex: task 字段 + AS 桶表 + 空实现`（K1/K2，旧路径不受影响）
2. `usys/futex: wait class 2 提交路径`（K3，配 `ufutex_smoke` 场景 1/2）
3. `usys/futex: wake class 1 + 单认领`（K4/K5，场景 3/4/5）
4. `usys/futex: 击杀/退出摘链 + clear_child_tid wake`（K6，场景 6/7）
5. `userland: futex shim + upc_futex + kshell 脚本 + assert 工具`（T2/T3）
6. `docs: futex PC 验收记录（测试结果写实验仓，kernel 只留判据）`

---

## 9. 已拍板

1. app 名 = **`upc_futex`**，脚本名 = **`futex_pc.txt`**。
2. 时间档三档并存：默认 `TCG-default 100/150/3000`、`TCG-fast 50/75/2000`、
   实机 `ms 10/15/1000`。默认仍是 TCG-default；两边（TCG / 实机）都保留自己的档位。
3. **`clear_child_tid` 的 exit wake 在 v1 完成**；PC 主路径直接用
   `clear_child_tid` join（§2.4），另在 `ufutex_smoke` 加第 7 个场景。
4. `uexec_assert.py` 放 **`dev_tools/kshell-ci/`**。
5. 用户日志**全 ASCII**，不使用中文（§2.5）。

---

## 10. 实测状态（2026-12-10，TCG/KVM 8 核 + LpVice 实机）

| 级别 | 环境 | 结果 |
|---|---|---|
| T0 构建 | `scripts/build_image.sh` | 通过；两个新 ELF 过 `check_elf.sh` |
| T1 原语冒烟 | TCG 8 核 | `FS_CASE 1..9` 全 PASS，`exit=7`，约 300 ms |
| T1 原语冒烟 | KVM 8 核 | 同上，约 300 ms |
| T2 PC 主验收 | TCG 8 核 | `PC_PASS`；produced=25 consumed=20 remaining=5；full_waits=1 empty_waits=10；约 3.07 s |
| T2 PC 主验收 | KVM 8 核 | 同上；约 3.07 s |
| T3 T4 重复/泄漏 | KVM 8 核，单 boot 5 趟 | 5 趟全 `PC_PASS`；uexec FPA delta = -2721 / -520 / -520 / 0 / 0；page-table pages live 17→18 后持平 |
| T3 T4 重复/泄漏 | TCG 8 核，单 boot 5 趟 | 5 趟全 `PC_PASS`；uexec FPA delta = -640 / 0 / 0 / 0 / 0；page-table pages live 收敛后持平 |
| T5 实机 ms 档 | KVM 8 核（预演） | `upc_futex_ms` `PC_PASS`；produced=72 consumed=67；约 1.03 s |
| T5 实机 | LpVice（SPDB_NET 交互前端） | **PASS**：smoke 9/9、`upc_futex_ms` 与 `upc_futex` 均 `PC_PASS`、连跑 5 趟 FPA 收敛；取证见 `real_mechain_test` @ `fc62ff6` |

T5 产物（real_mechain_test）：

```
# 实机走 SPDB_NET 交互前端（不是 SCRIPT），一次 BootNext 进入 SparrowOS：
scripts/lpvice_spdb_shell.sh --no-tui     # 构建/推 ESP/重启/拉起 spdbd
# 然后逐条驱动（spdb-run --sock /tmp/spdbd.sock …）：
#   uexec /tests/ufutex_smoke 5000000
#   uexec /tests/upc_futex_ms 3000000
#   uexec /tests/upc_futex 8000000
# 判定：dev_tools/kshell-ci/uexec_assert.py（输入取 spdb-run 的第 4 列 body）
```

回 Linux：`spdb-run --confirm=yes reset`（`BootNext` 一次性，复位后回默认 GRUB）。

实机运行结果（串口/屏幕日志、机器事实）按宪法 §7.8 写
`real_mechain_test` 仓，不回填本文件。

**结案（2026-12-11，设计方拍板）**：futex 0.1 至此关闭，不再追加验收项；
后续排期归入用户态主线下一版本，本文件保持现状作为 0.1 的验收记录。