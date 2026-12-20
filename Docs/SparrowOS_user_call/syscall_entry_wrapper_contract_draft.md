# 系统调用入口统一 wrapper 与 class-2 返回契约草案

> 草案 — 2026-12-20
> **这是 draft，不是契约。** 未过编译 / 未过测试 / 未冷却，设计方一句话即可覆盖。
> 决策上下文进 git log；本文件只记录当前设计结论与已拍板项。
>
> 关联：
> - `Docs/SparrowOS_user_call/direct_syscall_abi_draft.md`（`int 227` / class 语义）
> - `Docs/SparrowOS_user_call/syscall_nr_class_table_draft.md`（私有 class 表）
> - `Docs/SparrowOS_user_call/syscall_shadow_0_1_draft.md`（class 1 影子）
> - `Docs/SparrowOS_user_call/nanosleep_v0.0.0.1_draft.md`（class 2 首例）
> - `Docs/SparrowOS_user_call/futex_0_1_draft.md`（class 2 等待队列首例）
> - `Docs/SparrowOS_user_call/uabi_versioning_draft.md`（版本纪律）
> - `Docs/CONSTITUTION.md` §9（Linux 兼容区 / 私有区调用号命名）

---

## 0. 一句话结论

1. **Linux 兼容区**（`nr <= 0x1000`）：按 ISA 分别抄 Linux 的 nr 与语义，保持稳定；
   **SparrowOS 私有区**（`nr > 0x1000`）：故意反其道而行之，允许高速迭代、扬了重构，
   并在同一 commit 内同步重构仓库内 `userland/` 消费者。理由：用户态在同一个仓库、
   没有外部客户，系统长期处于迭代期，私有调用的设计错误不可避免。
2. 调用表项 `syscall_entry_t.direct_fun_entry` 在**编译期写死**为架构级 wrapper；
   **表里不存运行时参数个数，也不做按 argc 的动态函数指针解释**。
3. 所有架构级 wrapper 统一签名：

   ```cpp
   using syscall_entry_fn_t = void (*)(x64_standard_context_v2* uf);
   ```

   `uf` **允许为 `nullptr`**：
   - class 0（FAST）调用的 `uf` 指向 `rsp0` 栈上的原始用户帧（非空）；
   - class 1（SHADOW）调用传 `nullptr`，wrapper 通过 GS 取当前 `task*`，再取
     `task->uctx->xtd_ctx` 作为权威上下文；
   - class 2（BLOCK）**照 class 0 的入口形态**：dispatcher 不代存上下文，直接传
     `rsp0` 上的原始用户帧；快路径像 class 0 一样写帧后立刻返回，慢路径由 wrapper
     自己保存上下文并切走。
4. wrapper 返回 `void`，自己的结果写到 `uf`（主要是 `uf->rax`，必要时还包括
   iret/FRED 帧字段）；**全量上下文恢复由调用方/调度器负责**，不是 wrapper 的返回值。
5. 通用实现 `usys_*::do_*` 彻底不接触 `x64_standard_context_v2`：它们接收架构无关的
   普通参数（或裸标量参数）；只有架构 wrapper（及必要的阻塞提交 glue）认识 `uf`
   的寄存器布局。

---

## 1. 背景：为什么改这个

改造前 `src/user/syscall.cpp` 的薄包装族（`shadow_h_*` / `fast_h_*` / `block_h_*`）：

```cpp
int64_t shadow_h_write(task*, process* p, x64_standard_context_v2* uf)
{ return usys_vfs::do_write(p, uf); }
```

把 `uf` 原样交给 `usys_mm.cpp` / `usys_vfs.cpp` / `usys_process.cpp`，导致这些
“实际系统调用执行函数”内部继续读 `frame->rdi / rsi / ...`，机器架构帧和业务逻辑
绑死。这与 Linux 的边界相反：Linux 里 `pt_regs` 只出现在架构 wrapper
（`__x64_sys_*`）中，真正实现 `__do_sys_*` 接收的是声明好的普通 C 参数。

同时，改造前调用表的分派路径为：

```cpp
using syscall_handler_t = int64_t (*)(task*, process*, x64_standard_context_v2*);
```

`direct_fun_entry` 用 `vaddr_t` 存裸入口，消费时按上述固定 handler 签名重解释；
每个调用都显式带 `task*`、`process*`、`frame*`。本稿把入口签名进一步收敛为
**单参数 `uf` + `void` 返回**，把“取当前 task/process + 解参 + 写回帧”收进架构
wrapper。

### 1.1 与 Linux 的关系

- 不照搬 Linux 的“已发布调用永不变更、旧号永不复用”到**私有区**。私有区没有
  外部二进制客户，直接改号/改签名/改语义并同步重构消费者更符合长期迭代利益。
- 照搬 Linux 的**分层思想**：架构解参只存在于架构 wrapper；通用实现只接收
  架构无关参数；一个 nr 的入口在编译期绑定，不做运行时 argc 解释。
- Linux 兼容区仍受宪法 §9 约束：`LINUX_NR_*` 编号取 Linux 原值，按 ISA 对照；
  私有区重构不得影响兼容区调用的编号/语义。

### 1.2 为什么不再需要 `[2:4]` 参数个数

先前 `SPARROW_SYSCALL_CLASS_TABLE` 草案曾考虑把 `[2:4]` 编码参数个数，由
dispatcher 运行时按 argc 动态解释 `direct_fun_entry` 的函数格式。

本稿确定 `direct_fun_entry` 是**编译期写死、统一签名**的架构 wrapper 后：
- 每个 wrapper 自己知道本 nr 有几个参数、各参数如何从 `uf` 取；
- 编译器检查所有 wrapper 与 `syscall_entry_fn_t` 类型一致；
- 不再存在“运行期把裸函数指针 cast 成不同参数个数原型”的 C++ UB 风险；
- `SPARROW_SYSCALL_CLASS_TABLE` 继续保持纯 class 表：
  `bits[1:0] = class`，`bits[7:2]` 保留恒 0（`static_assert` 不变）。

---

## 2. 统一 wrapper 签名与 `uf` 契约

### 2.1 表项与函数类型

```cpp
using syscall_entry_fn_t = void (*)(x64_standard_context_v2* uf);

struct syscall_entry_t {
    /* 表对象本身 constexpr（落 .rodata）；成员不写 const 以便 constexpr lambda
     * 先整体填空洞再逐项覆盖。direct_fun_entry 是编译期写死的架构级 wrapper，
     * 成员直接使用统一函数指针类型 syscall_entry_fn_t，由编译器检查表项签名
     * 一致；不再用 vaddr_t 按不同参数格式重解释。 */
    syscall_entry_fn_t direct_fun_entry;
    const char* name;
};
```

> 设计方 2026-12-20 拍板：采用类型化函数指针 `syscall_entry_fn_t`，不再保留
> `vaddr_t`。所有 wrapper 必须是 `void (*)(x64_standard_context_v2*)`。

### 2.2 `uf` 的语义

`uf` 是一个**入参 + 出参合一的用户上下文对象**（`x64_standard_context_v2`）：

- wrapper 读取调用前寄存器（`uf->rdi / rsi / rdx / rcx / r8 / r9 / rax` 等）；
- wrapper 把系统调用结果写入 `uf->rax`；需要改变返回目标/其他寄存器时直接改
  `uf` 中对应字段（如未来 `execve`、`rt_sigreturn` 的 iret/FRED 帧）；
- wrapper 不负责保存、复制、切换上下文（class 2 慢路径由 `sleep` / `futex`
  阻塞路径各自直接调用 `kthread_common_save(uf)` 完成保存，再切走）；全量恢复由
  调用链上的入口/调度器完成。

### 2.3 可空规则与解析 helper

| 调用路径 | 传给 wrapper 的 `uf` | wrapper 内解析结果 | 谁负责最终全量恢复 |
|---|---|---|---|
| class 0 FAST | `frame`（`rsp0` 栈上原始用户帧，非空） | 直接使用该栈帧 | 异常入口 asm iret 该栈帧 |
| class 1 SHADOW | `nullptr` | GS → `current_task` → `&task->uctx->xtd_ctx` | 影子体/调度器从 uctx iret |
| class 2 BLOCK 快路径 | `frame`（`rsp0` 栈上原始用户帧，非空） | 直接使用该栈帧（同 class 0） | 异常入口 asm iret 该栈帧 |
| class 2 BLOCK 慢路径 | 同上，进入时仍是该栈帧 | 阻塞提交时保存进 `&task->uctx->xtd_ctx` | 调度器从 uctx iret |
| 非表内直接调用 | 允许空或有效上下文指针 | 空走 GS 解析；非空按可信内部指针使用 | 由调用方保证与返回路径一致 |

集中成一个架构 helper：

```cpp
x64_standard_context_v2* x64_current_uctx_frame();  // GS → task → uctx->xtd_ctx

// wrapper 需要兼容空指针时统一用法（class 1 主要用这条）：
x64_standard_context_v2* f = uf ? uf : x64_current_uctx_frame();
```

失败语义：
- `current_task == nullptr` 或 `current_task->uctx == nullptr`（例如 kthread 上下文误入）
  必须 **fail-loud panic**，不得静默返回错误或访问空指针；
- 非空 `uf` 是内核内部受信指针：调用方必须保证它是当前任务的当前用户帧或权威
  用户上下文，不在 wrapper 里做用户可控指针校验；
- wrapper 需要 `task*` / `process*` 时自行通过 `current_task_from_gs()` 获取
  （`process* p = t->uctx->proc`），通用 `usys_*::do_*` 保持显式接收 `task*` /
  `process*` 或普通参数，便于测试与复用。

### 2.4 class 0 与 class 2 的 `uf` 都是 `rsp0` 栈帧

class 0 在当前的 `int 227` 特权上下文直接执行后原路返回；class 2 的 dispatcher
也**不代存用户上下文**，直接把 `rsp0` 栈帧交给 wrapper：

- `user_abi_cpp_enter_v2` 的 `SPARROW_SC_BLOCK` 分支与 `SPARROW_SC_FAST` 同形：
  - 不写 `t->uctx->xtd_ctx`；
  - 不改 `t->choose`（运行中的用户任务本来就是 `u_ctx`）；
  - 直接 `fn(frame)` 传 `rsp0` 帧；
- wrapper 快路径：像 class 0 一样读 `uf->rdi...`、写 `uf->rax`、正常返回；异常入口
  asm 用同一个 `frame` iret；
- wrapper 慢路径：由 wrapper 自己（或其调用的阻塞提交 helper）在切走前把
  `*uf` 保存成 `t->uctx->xtd_ctx`、置 `t->choose = u_ctx`、完成 blocked/入队后
  `next_task_with_routine()` 跑飞，永不返回。

这样 class 2 快路径**不需要任何 uctx 副本同步**，也没有“dispatcher 先存一份、
修正后又重拷一份”的双写问题。

### 2.5 class 1 的 `uf` 必须为 `nullptr`

class 1 的 dispatcher 已把 `*frame` 保存为唯一用户上下文副本
`t->uctx->xtd_ctx` 并切到 `priv_stack`（`rsp0` 栈帧随时可能被本核下一次陷入复用），
因此：

- class 1 调用 wrapper 时一律传 `nullptr`；
- wrapper 通过 GS 取当前 `task*`，使用 `&t->uctx->xtd_ctx`；
- 这个 `uctx->xtd_ctx` 就是权威上下文，任何返回值/上下文改写都直接落在这里；
- 绝不能再把 `rsp0` 栈帧指针传给 class 1 wrapper 或通用实现。

---

## 3. 三类调用的入口流程

### 3.1 class 0 FAST

```
user_abi_cpp_enter_v2(frame)   // frame = rsp0 栈上的原始用户帧
  IF=0; 校验 CS.RPL==3; 取 nr、class
  fn = entry[nr].direct_fun_entry
  fn(frame)                    // uf = rsp0 栈帧，非空
  // wrapper 已把结果写进 frame->rax
  return;                      // 异常入口 asm iret 同一 frame
```

### 3.2 class 1 SHADOW

```
user_abi_cpp_enter_v2(frame)
  *frame 存进 t->uctx->xtd_ctx；t->choose = u_ctx
  priv_ctx 配好直接 iret 到 user_syscall_shadow_main
  t->atomic_load()             // 不返回

user_syscall_shadow_main(t)
  nr = t->uctx->xtd_ctx.rax
  fn(nullptr)                  // wrapper 内解析 &t->uctx->xtd_ctx
  // wrapper 已把结果写进 uctx->xtd_ctx.rax
  user_deliver_pending(t)
  IF=0; t->choose = u_ctx; t->atomic_load()  // 从 uctx 全量 iret 回用户
```

### 3.3 class 2 BLOCK

```
user_abi_cpp_enter_v2(frame)
  IF=0; 校验；不写 uctx、不改 choose
  fn(frame)                    // uf = rsp0 栈帧，非空

  ├─ 快路径：fn 正常返回（未阻塞）
  │    wrapper 已把最终返回值写入 frame->rax（同 class 0）
  │    dispatcher 原样 return;  // 异常入口 asm iret 同一 frame
  │
  └─ 慢路径：fn 确认必须阻塞（不返回）
       wrapper/阻塞路径先确保 frame->rax 已写默认返回码
       （或保存后在 uctx->xtd_ctx.rax 写入；二者必须一致且无 TOCTOU）
       sleep/futex 阻塞路径各自直接调用 kthread_common_save(uf)（CS.RPL==3 分支），
       把 *uf 保存进 t->uctx->xtd_ctx、置 t->choose = u_ctx，
       置 blocked + 入等待队列/挂 timer（单认领状态）
       调用 next_task_with_routine()  // 永不返回；原 rsp0 C 续体被放弃
       ── 之后由唤醒者决定是否改写 uctx->xtd_ctx.rax ──
       调度器选中该 task → choose==u_ctx → 加载 uctx->xtd_ctx → iret 回用户
```

class 2 的 `void` wrapper 不再向 dispatcher 返回“成功/失败码”；dispatcher 的
`if (ret >= 0) panic("class 2 returned without switching")` 逻辑被“wrapper 返回即
快路径、慢路径永不返回”的契约取代。若某个慢路径阻塞原语在成功切走后调度器又
返回到了 C 续体，仍由阻塞原语内部的 `panic_v2` 直接报错（现有行为不变）。

---

## 4. class-2 返回契约

### 4.1 为什么这样收敛

旧路径由 `user_abi_cpp_enter_v2` 在调用 fn 之前先做一次
`t->uctx->xtd_ctx = *frame; t->choose = u_ctx;`，再由 fn 内部：

- 快路径失败时返回负 errno，dispatcher 再同步写 `frame->rax` 与 `uctx->xtd_ctx.rax`；
- 慢路径成功时不同的阻塞原语在自己内部用 `kthread_common_save(frame)` 又存一遍
  uctx，有的先写 `frame->rax` 再存，有的存完再写 `uctx->xtd_ctx.rax`。

具体说，返回值在现实现里分散在几处：

| 路径 | 当前写入位置 | 说明 |
|---|---|---|
| `nanosleep` 快失败 | `do_nanosleep` 返回负 errno → dispatcher 写 `frame->rax` 与 `uctx->xtd_ctx.rax` | 未阻塞，返回 `user_abi_cpp_enter_v2` |
| `nanosleep` 成功阻塞 | `do_nanosleep` 先写 `frame->rax = 0`，`kthread_common_save(frame)` 再把它拷进 `uctx` | 依赖“rsp0 栈帧尚未被改写” |
| `futex_wait` 快失败 | `do_futex_wait` 返回负 errno → dispatcher 写栈帧和 uctx | 未阻塞，直接返回 |
| `futex_wait` 成功阻塞 | `futex_block_prepare` 内先 `kthread_common_save(frame)`，随后再写 `t->uctx->xtd_ctx.rax = 0` | 顺序与 nanosleep 相反 |
| `futex_wait` 超时唤醒 | `futex_timer_expire` 写 `w->uctx->xtd_ctx.rax = -ETIMEDOUT`，再 `bq_flush_pending` | 超时侧覆盖返回值 |
| `futex_wait` 正常 wake | `bq_flush_pending` 只写 `priv_ctx.rax = 1`，**不写** uctx 返回帧 | 依赖阻塞前已暂存 0 |

新契约收成两句话：

- **class 2 调用期间，`rsp0` 上的 `frame` 是唯一现场；快路径直接改它并返回。**
- **一旦进入慢路径，返回链的权威帧变成 `t->uctx->xtd_ctx`；切走前写入默认结果，
  唤醒侧决定覆盖时在 ready 之前覆盖 `uctx->xtd_ctx.rax`。**

### 4.2 快路径（未阻塞）契约

触发条件（任一）：
- 参数/状态校验失败（如 `-EINVAL`、`-EAGAIN`、`-EFAULT`）；
- 调用语义允许且实际无需阻塞就完成（例如未来 `sleep(0)` 特判直接成功）；
- 其他在首轮执行就得出最终结果的情况。

动作：
1. wrapper 在 `rsp0` 的 `uf` 上校验/准备；若得最终结果，把 `int64_t` 结果写入
   `uf->rax`；
2. wrapper 正常返回；
3. dispatcher 直接 `return` 给异常入口 asm，asm 用同一个 `rsp0` 帧 iret 回用户。
   ——与 class 0 完全相同，不需要 `choose`/`uctx`/拷贝。

### 4.3 慢路径（成功阻塞）契约

进入慢路径前提：调用已通过校验，且必须让当前任务进入 `blocked`（或进入
`exit`/`exit_group` 这类永不返回的编排）。

步骤（由 class 2 wrapper 与其阻塞提交 helper 共同保证）：

1. **先定默认返回码**  
   在任务成为可唤醒者之前，修改 `frame->rax` 为默认返回值（例如
   `nanosleep` 睡满 = `0`、`futex_wait` 正常唤醒 = `0`），或者保存后在同一临界区
   写 `t->uctx->xtd_ctx.rax`。推荐统一成：
   - 先写 `frame->rax = default_ret`；
   - 再让保存 helper 把包含该值的整帧复制进 `t->uctx->xtd_ctx`。
   这样“保存现场”和“暂存返回值”是同一个原子动作，不会出现两份不同步。
2. **保存现场并置切换态**  
   设计方 2026-12-20 拍板：**不抽统一的 `x64_syscall_block_switch` helper**；
   由 `sleep` / `futex` 慢路径各自直接调用 `kthread_common_save(uf, true, t)`
   的 CS.RPL==3 分支（校验 task running、事件记账、`save_user_frame_to_uctx`、
   `choose=u_ctx`），保证在任务状态变成 blocked / 进入等待队列之前，
   `t->uctx->xtd_ctx` 已包含：
   - 完整用户 GPR + iret/FRED 帧；
   - 已更新的 `rax`（默认返回码）。
   **关键约束：保存 helper 必须在 blocker 取得“可被唤醒”状态之前完成保存**，
   否则唤醒方可能先写 uctx，随后保存 helper 用旧 `frame` 覆盖掉返回值。
3. **阻塞并切走**  
   入等待队列/挂 timer、`set_blocked`、释放各锁，调用
   `next_task_with_routine()` 切走，永不返回。原 `rsp0` 上的 `do_*` / wrapper C
   栈帧全部被放弃（不得再被读取或写入）。
4. **唤醒/恢复**  
   调度器选中任务后，`choose == u_ctx` → `area->frame = t->uctx->xtd_ctx` →
   iret 回用户。用户看到的 `rax` 就是 `t->uctx->xtd_ctx.rax` 的当前值。

> 注意：这意味着 class 2 的 wrapper 不再保证“我先返回给 dispatcher，dispatcher
> 再统一写 uctx”；慢路径中 wrapper 调用的是永不返回的阻塞提交，`frame` 只在保存
> 之前被 wrapper 读写。

### 4.4 唤醒侧覆盖返回值规则

若唤醒原因决定返回值不是默认值（典型：`futex_wait` 超时返回 `-ETIMEDOUT`，或
未来等待被信号/计数条件修改返回码），覆盖必须满足：

- **在使目标变成 ready/可调度之前写入 `target->uctx->xtd_ctx.rax`**；
- 由唯一的认领方写入（例如 futex 桶锁内的 claim 状态机：wake / timeout / kill
  谁先认领谁负责；`futex_timer_expire` 已是先写 `-ETIMEDOUT` 再 flush）；
- 写入时目标必须尚未被回收；阻塞中的任务不会被收尸释放 `uctx`（退出走终止路径）；
- **不得依赖 `bq_flush_pending` 的 `priv_ctx.rax = 1` 来给 class 2 写返回值**：
  该赋值是给内核等待原语 `block_if_equal` 的 `priv_ctx` 续体用的；class 2 的
  `choose==u_ctx` 返回帧是 `uctx->xtd_ctx`。两者必须分开；
- 延迟唤醒（`sched_owner_cpu(t) >= 0` → `wake_pending`）路径也遵守同一口径：
  `wake_pending_rax` 只服务 `priv_ctx`；若该次唤醒还需改变 class 2 返回码，
  调用方应在设置唤醒意图前写入 `t->uctx->xtd_ctx.rax`，调度器交接点只负责
  `set_ready` + 入队，不覆盖 uctx 返回帧。

### 4.5 以现有两个调用为例

#### `nanosleep`（class 2）

```
wrapper x64_sys_nanosleep(uf):          // uf = rsp0 frame，非空
    t = current_task_from_gs()
    if ns > MAX -> uf->rax = -EINVAL; return;   // 快路径，同 class 0
    uf->rax = 0                                  // 慢路径：默认睡满返回 0
    user_task_sleep_hres(t, uf, us)              // 保存 *uf -> uctx、blocked、切走；不返回
```

`user_task_sleep_hres` 内部现有 `sleep_hres_commit` -> `kthread_common_save(uf)`
会把 `uf->rax = 0` 一并存进 uctx，故无需预先拷贝 `uctx`。`kthread_common_save`
在锁内完成后才置 blocked/入 timer 队列，满足 §4.3 的“先保存后可见可唤醒”。
若将来支持 `ns == 0` 不阻塞直接成功，则在快路径写 `uf->rax = 0` 后返回。

#### `futex_wait`（class 2）

- 校验失败（对齐、`-EFAULT`、期望值不等 `-EAGAIN`）：wrapper/准备层返回负 errno，
  wrapper 写 `uf->rax = rc` 后**返回**（快路径，与 class 0 相同）；
- 期望值匹配进入阻塞：在桶锁内完成入桶 + `set_blocked` 之前，先把默认返回 `0`
  放进 `uf->rax`（或保存后在同一桶锁临界区写 `uctx->xtd_ctx.rax = 0`），再让
  `kthread_common_save(uf)` 保存权威 uctx；之后释放锁、武装 timeout、切走；
- 超时 ISR 认领成功时先写 `t->uctx->xtd_ctx.rax = -ETIMEDOUT`，再 flush ready；
- 正常 wake 保持默认 `0`；kill/terminate 走终止路径，不再返回用户。

### 4.6 `exit` / `exit_group`

- `exit` / `exit_group` 是 class 2 的 `[[noreturn]]` 语义，不适用“返回码”；
- 它们仍通过 wrapper 从 `uf->rdi` 取 `status`，但成功路径要么在 `rsp0` 上直接
  走线程退出/组终止编排（不返回用户），要么重定向到 priv shadow 执行组终止广播；
- 这些路径不需要保存用户帧到 uctx（任务不会再 iret 回用户；现有
  `do_thread_exit` 只写已有的 `t->uctx->xtd_ctx.rdi` 供收尸/诊断，不依赖 dispatcher
  预先拷贝最新 `rsp0` 帧）；
- C++ 返回类型是 `void`，实现上必须保证任何路径都不返回；若意外返回由 wrapper/
  通用层 panic 收口。

---

## 5. 对通用实现与表的约束

### 5.1 `usys_*` 彻底脱帧

以下文件/接口的 `do_*` 签名不再出现 `x64_standard_context_v2*`：

- `src/user/usys_mm.cpp`、`src/user/usys_vfs.cpp`、`src/user/usys_process.cpp`
- `src/include/user/usys_ops.h`（去掉 `#include "arch/x86_64/abi/pt_regs.h"`）
- 历史遗留的 `src/user/user_mem.cpp` 中的 x86 PTE/PHYACC 实现另行按 uaccess
  arch 层讨论（可在后续 commit 迁入 `src/arch/x86_64/` 的 uaccess 模块，接口
  `user_mem.h` 保持通用）。

wrapper 在 `src/user/syscall.cpp`（或后续拆出的 x86 syscall wrapper 文件）中做：

```cpp
// 示意：类型化通用函数 + x86 解参 wrapper
int64_t usys_vfs::do_write(process* p, uint64_t fd, uint64_t uva, uint64_t len);

void x64_sys_write(x64_standard_context_v2* uf)
{
    x64_standard_context_v2* f = uf ? uf : x64_current_uctx_frame();
    task* t = current_task_from_gs();      // 需要时
    process* p = t->uctx->proc;
    f->rax = static_cast<uint64_t>(
        usys_vfs::do_write(p, f->rdi, f->rsi, f->rdx));
}
```

wrapper 只是架构胶水；参数个数、类型转换、符号扩展、错误写回都在这里固定。
`usys_*::do_*` 的业务校验和返回值语义保持原契约，只是参数改为普通类型化参数。

class 2 的阻塞提交需要保存现场（这是架构相关的）。按设计方拍板：不抽统一的
`x64_syscall_block_switch` helper；`sleep` / `futex` 的阻塞路径各自直接调用
`kthread_common_save(uf)` 完成保存、状态迁移和切走。`usys_mm` / `usys_vfs` /
`usys_process` 的普通业务体仍不接收 `x64_standard_context_v2`；`uf` 只进入架构
wrapper 以及 `sleep` / `futex` 这类需要保存用户现场以阻塞切走的原语。

### 5.2 调用表与 class 表

- `SPARROW_SYSCALL_TABLE` 的 8K 平铺结构和 `syscall_entry_t` 保留；
- 每个有效 nr 的 `direct_fun_entry` 编译期写死为对应架构 wrapper，签名统一为
  `syscall_entry_fn_t`；
- `SPARROW_SYSCALL_CLASS_TABLE` 保持 8K 项、`bits[1:0]=class`、未用槽位 `3`；
  `bits[7:2]` 继续保留恒 0，不启用参数个数编码；
- `sparrow_syscall_tables_consistent()` 仍校验 class 表与入口表空洞一致；
- 静态一致性检查无法代替 C++ 类型系统：`direct_fun_entry` 已采用
  `syscall_entry_fn_t`，由编译器检查表项目标签名一致。

### 5.3 私有区高速迭代与消费者同步

- Linux 兼容区（`nr <= 0x1000`）：`LINUX_NR_*` 按 ISA 对照 Linux 表，保持编号和
  行为稳定，改动按 `uabi_versioning_draft.md` / 宪法 §9 纪律走；
- 私有区（`nr > 0x1000`）：允许改号、回收号、改参数、改行为、改 class；但要求
  **同一逻辑变更内同步更新** `userland/` 的 shim / 程序、`scripts/kshell/` 验收脚本、
  initramfs 配置和 `Docs/` draft；
- 任何“私有调用固化为对外契约”的例外再单独评审，不提前把 Linux 的兼容负担
  背到私有区上。

---

## 6. 实现拆分（已落地，2026-12-21）

1. **接口层先行**（`ab386f26`）：把 `usys_ops.h` / 三份 `usys_*.cpp` 的 frame
   参数改为类型化参数；wrapper 层先完成解参传参；业务文件去掉 `pt_regs` 依赖。
   此跳验证 `usys_*` 不再接触 `x64_standard_context_v2`。
2. **表与 dispatcher 收敛**（`0fcd133e`）：新增 `x64_current_uctx_frame()` / 当前
   task/process 解析 helper；`syscall_entry_fn_t` 统一表项；dispatcher 的
   `SPARROW_SC_FAST` 与 `SPARROW_SC_BLOCK` 同形传 `frame`，`SPARROW_SC_SHADOW`
   的 shadow main 传 `nullptr`；移除旧 `(t,p,frame) -> ret` handler 调用形式。
3. **class-2 慢路径返回契约收口**（`7535f1c9`）：不抽统一 block-switch helper，由 `sleep` /
   `futex` 阻塞路径各自直接调用 `kthread_common_save(uf)`；统一慢路径“先写
   `frame->rax` 默认返回再保存，或同临界区写 `uctx->xtd_ctx.rax`”的顺序；
   确保 `futex_timer_expire` 等唤醒覆盖发生在 ready 前；清理 `bq_flush_pending`
   对 class 2 的 `priv_ctx.rax` 误用/注释；`nanosleep` / `futex_wait` 按本稿改写并
   补验收。
4. **测试与文档**：`make -C tests/host` 既有宿主测试回归；`materials` 编译；
   `fpu-vector-check` 0 命中；run-ci TCG 跑 `ummap_file` / `uvfs_ns` /
   `ubdev_vfs_smoke` / `ubdev_node_smoke` / `ufutex_smoke` / `utls_runtime_selftest` /
   `uthreads_smoke`；同步更新 `syscall_nr_class_table_draft.md` 等关联稿。
   已通过验收：`materials` 编译、`fpu-vector-check` 0 命中、宿主
   `abi_layout` / `vfs` / `tmpfs` / `bdev` / `bdev_vfs`、run-ci TCG 顺序 7 个用户测试
   （`ummap_file` / `uvfs_ns` / `ubdev_vfs_smoke` / `ubdev_node_smoke` / `ufutex_smoke` /
   `utls_runtime_selftest` / `uthreads_smoke`）`RESULT=PASS`。

> `16bf1ef7`：class-1 直接 iret 到 `user_syscall_shadow_main` 的入口 rsp 改为 `top - 72`，
> 既满足 SysV `%16==8` 又低于 `kthread_common_save` 的 `top - 64` 栈界，修掉入口头几条
> 指令被中断命中误报 OOR。

---

## 7. 已拍板项（2026-12-20）

1. **`direct_fun_entry` 成员类型**：采用 `syscall_entry_fn_t`（函数指针），由编译器
   检查所有表项签名一致；不保留 `vaddr_t` 重解释。
2. **class 2 慢路径保存 helper 归属**：不在 x86 入口侧抽统一
   `x64_syscall_block_switch(t, uf)`；保留 `kthread_common_save(uf)` 供 `sleep` /
   `futex` 阻塞路径各自直接调用。
3. **class 2 快路径返回路径**：同 class 0，直接修改 `rsp0` 上的 `uf` 并返回由异常
   入口 asm iret；不引入 uctx 副本同步。已确认无其他路径需要在该调用前读取
   `t->uctx->xtd_ctx` 的最新现场。
4. **空 `uf` 解析失败策略**：GS 取不到当前 task 或 `task->uctx == nullptr` 时立即
   `panic`（fail-loud），让现场最小腐坏、便于排查；不返回错误码、不静默兜底。
5. **用户态私有区版本观测**：**不搞** `sparrow_abi_version` 之类的版本/位图探测；
   私有区高速迭代由同仓 `userland/` 同步重构承担，不额外引入版本观测接口。
