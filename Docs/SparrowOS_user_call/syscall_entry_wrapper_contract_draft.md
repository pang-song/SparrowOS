# 系统调用入口统一 wrapper 与 class-2 返回契约草案

> 草案 — 2026-12-20
> **这是 draft，不是契约。** 未过编译 / 未过测试 / 未冷却，设计方一句话即可覆盖。
> 决策上下文进 git log；本文件只记录当前设计结论与待拍板项。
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
   - class 0（FAST）调用的 `uf` 必然是 `rsp0` 栈上的原始用户帧，**非空**；
   - class 1（SHADOW）/ class 2（BLOCK）调用传 **`nullptr`**，wrapper 通过 GS
     取当前 `task*`，再取 `task->uctx->xtd_ctx` 作为权威上下文。
4. wrapper 返回 `void`，自己的结果写到 `uf`（主要是 `uf->rax`，必要时还包括
   iret/FRED 帧字段）；**全量上下文恢复由调用方/调度器负责**，不是 wrapper 的返回值。
5. 通用实现 `usys_*::do_*` 彻底不接触 `x64_standard_context_v2`：它们接收架构无关的
   普通参数（或裸标量参数）；只有架构 wrapper 认识 `uf` 的寄存器布局。

---

## 1. 背景：为什么改这个

当前 `src/user/syscall.cpp` 的薄包装族（`shadow_h_*` / `fast_h_*` / `block_h_*`）：

```cpp
int64_t shadow_h_write(task*, process* p, x64_standard_context_v2* uf)
{ return usys_vfs::do_write(p, uf); }
```

把 `uf` 原样交给 `usys_mm.cpp` / `usys_vfs.cpp` / `usys_process.cpp`，导致这些
“实际系统调用执行函数”内部继续读 `frame->rdi / rsi / ...`，机器架构帧和业务逻辑
绑死。这与 Linux 的边界相反：Linux 里 `pt_regs` 只出现在架构 wrapper
（`__x64_sys_*`）中，真正实现 `__do_sys_*` 接收的是声明好的普通 C 参数。

同时，当前调用表的分派路径为：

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

先前的 `SPARROW_SYSCALL_CLASS_TABLE` 草案曾考虑把 `[2:4]` 编码参数个数，由
dispatcher 运行时按 argc 动态解释 `direct_fun_entry` 的函数格式。

本稿确定 `direct_fun_entry` 是**编译期写死、统一签名**的架构 wrapper 后：
- 每个 wrapper 自己知道本 nr 有几个参数、各参数如何从 `uf` 取；
- 编译器检查所有 wrapper 与 `syscall_entry_fn_t` 类型一致；
- 不再存在“运行期把裸函数指针 cast 成不同参数个数原型”的 C++ UB 风险；
- `SPARROW_SYSCALL_CLASS_TABLE` 可以继续保持纯 class 表：
  `bits[1:0] = class`，`bits[7:2]` 保留恒 0（`static_assert` 不变）。

---

## 2. 统一 wrapper 签名与 `uf` 契约

### 2.1 表项与函数类型

```cpp
using syscall_entry_fn_t = void (*)(x64_standard_context_v2* uf);

struct syscall_entry_t {
    /* 表对象本身 constexpr（落 .rodata）；成员不写 const 以便 constexpr lambda
     * 先整体填空洞再逐项覆盖。direct_fun_entry 是编译期写死的架构级 wrapper，
     * 所有表项共享同一签名 syscall_entry_fn_t；不再按不同参数格式重解释。 */
    vaddr_t direct_fun_entry;   // 或改为 syscall_entry_fn_t（见 §7 待拍板）
    const char* name;
};
```

> 备注：若成员保留 `vaddr_t`，消费点统一
> `reinterpret_cast<syscall_entry_fn_t>(e->direct_fun_entry)` 一次即可；若改为
> `syscall_entry_fn_t`，则由编译器强制所有表项类型一致。两种都符合“编译期写死、
> 统一签名”，待设计方拍板（§7）。

### 2.2 `uf` 的语义

`uf` 是一个**入参 + 出参合一的用户上下文对象**（`x64_standard_context_v2`）：

- wrapper 读取调用前寄存器（`uf->rdi / rsi / rdx / rcx / r8 / r9 / rax` 等）；
- wrapper 把系统调用结果写入 `uf->rax`；需要改变返回目标/其他寄存器时直接改
  `uf` 中对应字段（如未来 `execve`、`rt_sigreturn` 的 iret/FRED 帧）；
- wrapper 不负责保存、复制、切换上下文；全量恢复由调用链上的入口/调度器完成。

### 2.3 可空规则与解析 helper

| 调用路径 | 传给 wrapper 的 `uf` | wrapper 内解析结果 | 谁负责最终全量恢复 |
|---|---|---|---|
| class 0 FAST | `frame`（`rsp0` 栈上原始用户帧，非空） | 直接使用该栈帧 | 异常入口 asm iret 该栈帧 |
| class 1 SHADOW | `nullptr` | GS → `current_task` → `&task->uctx->xtd_ctx` | 影子体/chosen scheduler 从 uctx iret |
| class 2 BLOCK | `nullptr` | GS → `current_task` → `&task->uctx->xtd_ctx` | 快路径回栈帧；慢路径调度器从 uctx iret |
| 非表内直接调用 | 允许空或有效上下文指针 | 空走 GS 解析；非空按可信内部指针使用 | 由调用方保证与返回路径一致 |

建议集中成一个架构 helper，例如：

```cpp
x64_standard_context_v2* x64_current_uctx_frame();  // GS → task → uctx->xtd_ctx

// wrapper 内部统一用法：
x64_standard_context_v2* f = uf ? uf : x64_current_uctx_frame();
```

失败语义：
- `current_task == nullptr` 或 `current_task->uctx == nullptr`（例如 kthread 上下文误入）
  必须 **fail-loud panic**，不得静默返回错误或访问空指针；
- 非空 `uf` 是内核内部受信指针：调用方必须保证它是当前任务的权威用户上下文或当前
  正在返回的 `rsp0` 栈帧，不在 wrapper 里做用户可控指针校验；
- wrapper 需要 `task*` / `process*` 时自行通过 `current_task_from_gs()` 获取
  （`process* p = t->uctx->proc`），通用 `usys_*::do_*` 保持显式接收 `task*` /
  `process*` 或普通参数，便于测试与复用。

### 2.4 class 0 的 `uf` 必然是非空 `rsp0` 栈帧

class 0 在当前的 `int 227` 特权上下文直接执行后原路返回。它没有切影子栈、也不
放弃 `rsp0` 栈帧，因而 dispatcher 传给 wrapper 的 `uf` 就是 `rsp0` 栈上的原始用户帧：

- wrapper 写的 `uf->rax` 等字段，异常入口 asm 返回时直接用于 iret；
- 不允许把 class 0 的 `uf` 换成 `uctx->xtd_ctx`，否则改动会落在非返回路径使用的
  副本上；如要统一为 uctx 返回，需整体改 class 0 为“从 uctx 恢复”，属于另一档
  设计变更，不在本稿默认范围。

### 2.5 class 1 / class 2 的 `uf` 必须为 `nullptr`

class 1 的 dispatcher 已把 `*frame` 保存为唯一用户上下文副本
`t->uctx->xtd_ctx` 并切到 `priv_stack`（`rsp0` 栈帧随时可能被本核下一次陷入复用）；
class 2 的 dispatcher 同样先保存 `*frame` 到 `t->uctx->xtd_ctx`，随后可能放弃
`rsp0` 栈帧并切走。两者都不存在“仍可在返回时使用的 `rsp0` 栈帧”。

因此：

- class 1 / class 2 调用 wrapper 时一律传 `nullptr`；
- wrapper 通过 GS 取当前 `task*`，使用 `&t->uctx->xtd_ctx`；
- 这个 `uctx->xtd_ctx` 就是权威上下文，任何返回值/上下文改写都直接落在这里；
- 绝不能再把 `rsp0` 栈帧指针传给 class 1/2 wrapper 或通用实现。

---

## 3. 三类调用的入口流程

### 3.1 class 0 FAST

```
user_abi_cpp_enter_v2(frame)   // frame = rsp0 栈上的原始用户帧
  IF=0; 校验 CS.RPL==3; 取 nr、class
  fn = entry[nr].direct_fun_entry
  fn(frame)                    // 唯一非空 uf 路径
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

class 2 有两条路径，必须严格区分：

```
user_abi_cpp_enter_v2(frame)
  IF=0; *frame 存进 t->uctx->xtd_ctx；t->choose = u_ctx
  fn(nullptr)                  // wrapper 内解析 &t->uctx->xtd_ctx

  ├─ 快路径：fn 返回（未阻塞）
  │    wrapper 已把最终返回值写入 t->uctx->xtd_ctx.rax
  │    dispatcher 把 uctx 上下文同步回 rsp0 栈帧（或统一改从 uctx iret）
  │    return;  // 异常入口 asm iret
  │
  └─ 慢路径：fn 成功阻塞（不返回）
       fn 在切走前把默认返回码写入 t->uctx->xtd_ctx.rax
       阻塞原语置 blocked + 挂等待队列/定时器 + 切走
       t->next_task_with_routine()  // 永不返回；原 rsp0 C 续体被放弃
       ── 之后由唤醒者决定是否改写 uctx->xtd_ctx.rax ──
       调度器选中该 task → choose==u_ctx → 加载 uctx->xtd_ctx → iret 回用户
```

class 2 的 `void` wrapper 不再向 dispatcher 返回“成功/失败码”；dispatcher 的
`if (ret >= 0) panic("class 2 returned without switching")` 逻辑被“wrapper 返回即
快路径、慢路径永不返回”的契约取代。若某个慢路径阻塞原语在成功切走后调度器又
返回到了 C 续体，仍由阻塞原语内部的 `panic_v2` 直接报错（现有行为不变）。

---

## 4. class-2 返回契约（核心问题）

### 4.1 为什么 class 2 的慢路径返回值是一个真问题

class 2 在 `int 227` 的 `rsp0` 栈上、`IF=0` 运行。它不能像 class 1 那样在
`priv_stack` 上被抢占并保留内核续体，因此一旦成功阻塞，唤醒后**不会回到
“阻塞函数 C 栈帧的下一行”**，而是调度器直接按 `t->uctx->xtd_ctx` 整帧 iret 回
用户态。当前代码中，返回值实际上被分散写在几处：

| 路径 | 当前写入位置 | 说明 |
|---|---|---|
| `nanosleep` 快失败 | `do_nanosleep` 返回负 errno → dispatcher 写 `frame->rax` 与 `uctx->xtd_ctx.rax` | 未阻塞，返回 `user_abi_cpp_enter_v2` |
| `nanosleep` 成功阻塞 | `do_nanosleep` 先写 `frame->rax = 0`，`kthread_common_save(frame)` 再把它拷进 `uctx` | 依赖“rsp0 栈帧尚未被改写” |
| `futex_wait` 快失败 | `do_futex_wait` 返回负 errno → dispatcher 写栈帧和 uctx | 未阻塞，直接返回 |
| `futex_wait` 成功阻塞 | `futex_block_prepare` 内先 `kthread_common_save(frame)`，随后再写 `t->uctx->xtd_ctx.rax = 0` | 顺序与 nanosleep 相反 |
| `futex_wait` 超时唤醒 | `futex_timer_expire` 写 `w->uctx->xtd_ctx.rax = -ETIMEDOUT`，再 `bq_flush_pending` | 超时侧覆盖返回值 |
| `futex_wait` 正常 wake | `bq_flush_pending` 只写 `priv_ctx.rax = 1`，**不写** uctx 返回帧 | 依赖阻塞前已暂存 0 |

这套“有些写 frame，有些写 uctx；唤醒工具只写 priv_ctx”的隐式约定脆弱且难以扩展。
新契约应把它收敛为：**`t->uctx->xtd_ctx` 是 class 2 唯一权威返回帧，返回值在切走前
暂存、在唤醒前按最终结果覆盖。**

### 4.2 快路径（未阻塞）契约

触发条件（任一）：
- 参数/状态校验失败（如 `-EINVAL`、`-EAGAIN`、`-EFAULT`）；
- 调用语义允许且实际无需阻塞就完成（例如未来 `sleep(0)` 特判直接成功）；
- 其他在首轮执行就得出最终结果的情况。

动作：
1. wrapper 负责把最终 `int64_t` 结果转成 `uint64_t` 写入 `uf->rax`（`uf` 已解析为
   `&t->uctx->xtd_ctx`）；
2. wrapper 正常返回；
3. dispatcher 将权威 uctx 上下文同步回 `rsp0` 栈帧（建议全量
   `*frame = t->uctx->xtd_ctx`，保证 wrapper 可能改动的所有字段一致），然后返回
   异常入口 asm，由 asm iret 回用户；
   - 备选：class 2 快路径也走 `t->choose = u_ctx; t->atomic_load()` 从 uctx 全量
     恢复（与慢路径统一）；但会增加快路径一次切栈/恢复开销，待拍板（§7）。

### 4.3 慢路径（成功阻塞）契约

进入慢路径前提：调用已通过校验，且必须让当前任务进入 `blocked`（或进入
`exit`/`exit_group` 这类永不返回的编排）。

步骤（由 class 2 wrapper 与阻塞原语共同保证）：

1. **切走前暂存默认返回码**  
   在释放“让任务可被唤醒”的所有权之前，把默认返回值写入
   `t->uctx->xtd_ctx.rax`：
   - `nanosleep` 睡满 = `0`；
   - `futex_wait` 被正常唤醒 = `0`；
   - `exit` / `exit_group` 无用户返回，不写返回码，走终止重定向。
2. **不可再走旧的 `kthread_common_save(frame)` 覆盖路径**  
   新契约下 class 2 dispatcher 已先把 `*frame` 存进 `t->uctx->xtd_ctx`，wrapper
   已把 uctx 中的 `uf->rax` 改成默认返回值。若阻塞原语随后仍拿 `rsp0` 栈帧
   `frame` 调 `kthread_common_save(frame, true, t)`，它会用旧栈帧整结构体覆盖
   `t->uctx->xtd_ctx`，**把 wrapper 暂存的返回值冲掉**（当前 `sleep_hres_commit` /
   `futex_block_prepare` 都有这个调用）。
   
   必须改为以下二者之一：
   - 阻塞原语直接接收/使用 `t->uctx->xtd_ctx` 作为已保存权威帧（调用
     `kthread_common_save(&t->uctx->xtd_ctx, true, t)` 自赋值或拆出
     `save_user_frame_to_uctx` 的纯状态步骤）；它只负责状态检查、事件记账、
     `choose=u_ctx` 与阻塞状态迁移，不重新覆盖帧内容；
   - 或 dispatcher 不再提前存 uctx，由 class 2 阻塞原语在阻塞前统一保存 `*frame`
     到 uctx，再由 wrapper 写 `uctx->xtd_ctx.rax`；但这样 null `uf` 解析出的 uctx
     在 wrapper 执行期间尚未含最新用户现场，不能读参数——与“class 2 传 null 靠
     uctx”冲突，因此**推荐第一条**。
3. **只把任务置为 `blocked` 并让唤醒方拥有它**  
   入等待队列/定时器节点、`set_blocked`、`choose = u_ctx` 等按现有锁序完成；
   wrapper 不返回，调用 `next_task_with_routine()` 切走。原 `rsp0` 栈上的
   `do_*` / wrapper C 栈帧全部被放弃（不得再被读取或写入）。
4. **唤醒/恢复**  
   调度器选中任务后，`choose == u_ctx` → `area->frame = t->uctx->xtd_ctx` →
   iret 回用户。用户看到的 `rax` 就是 `t->uctx->xtd_ctx.rax` 的当前值。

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
wrapper x64_sys_nanosleep(uf):
    f = resolve(uf)             // null -> &t->uctx->xtd_ctx
    if ns > MAX -> f->rax = -EINVAL; return;   // 快路径
    // 慢路径：
    f->rax = 0                  // 睡满返回 0，先在权威帧暂存
    do_nanosleep_block(t, us)   // 状态+事件+blocked+deadline，切走；不返回
```

当前 `do_nanosleep` 通过 `frame->rax = 0; user_task_sleep_hres(t, frame, us)` 实现
返回值暂存；改制后改为写 uctx 权威帧，并去掉阻塞提交里对旧栈帧的整结构体重拷。
若将来支持 `ns == 0` 不阻塞直接成功，则在快路径写 `f->rax = 0` 后返回。

#### `futex_wait`（class 2）

- 校验失败（对齐、`-EFAULT`、期望值不等 `-EAGAIN`）：wrapper/通用准备层返回负
  errno，wrapper 写 `f->rax = rc` 后**返回**（快路径）；
- 期望值匹配进入阻塞：在桶锁内完成入桶 + `set_blocked` 前，确保
  `t->uctx->xtd_ctx.rax = 0` 已暂存；然后释放锁、武装 timeout、切走（不返回）；
- 超时 ISR 认领成功时先写 `t->uctx->xtd_ctx.rax = -ETIMEDOUT`，再 flush ready；
- 正常 wake 保持默认 `0`；kill/terminate 走终止路径，不再返回用户。

### 4.6 `exit` / `exit_group`

- `exit` / `exit_group` 是 class 2 的 `[[noreturn]]` 语义，不适用“返回码”；
- 它们仍通过 wrapper 从 `uf->rdi` 取 `status`，但成功路径要么在 `rsp0` 上直接
  走线程退出/组终止编排（不返回用户），要么重定向到 priv shadow 执行组终止广播；
  C++ 返回类型是 `void`，实现上必须保证任何路径都不返回；若意外返回由 wrapper/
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

### 5.2 调用表与 class 表

- `SPARROW_SYSCALL_TABLE` 的 8K 平铺结构和 `syscall_entry_t` 保留；
- 每个有效 nr 的 `direct_fun_entry` 编译期写死为对应架构 wrapper，签名统一为
  `syscall_entry_fn_t`；
- `SPARROW_SYSCALL_CLASS_TABLE` 保持 8K 项、`bits[1:0]=class`、未用槽位 `3`；
  `bits[7:2]` 继续保留恒 0，不启用参数个数编码；
- `sparrow_syscall_tables_consistent()` 仍校验 class 表与入口表空洞一致；
- 静态一致性检查无法代替 C++ 类型系统：统一 `direct_fun_entry` 的签名（推荐直接
  改为 `syscall_entry_fn_t`）可以让编译器检查表项目标签名。

### 5.3 私有区高速迭代与消费者同步

- Linux 兼容区（`nr <= 0x1000`）：`LINUX_NR_*` 按 ISA 对照 Linux 表，保持编号和
  行为稳定，改动按 `uabi_versioning_draft.md` / 宪法 §9 纪律走；
- 私有区（`nr > 0x1000`）：允许改号、回收号、改参数、改行为、改 class；但要求
  **同一逻辑变更内同步更新** `userland/` 的 shim / 程序、`scripts/kshell/` 验收脚本、
  initramfs 配置和 `Docs/` draft；
- 任何“私有调用固化为对外契约”的例外再单独评审，不提前把 Linux 的兼容负担
  背到私有区上。

---

## 6. 建议实现拆分（后续 commit，不在本稿本跳落地）

1. **README/接口层先行**：新增 `x64_current_uctx_frame()` / 当前 task helper；
   把 `usys_ops.h` 的 frame 参数改为类型化参数；wrapper 层实现解参并写 `uf`；
   业务文件去掉 `pt_regs` 依赖。此跳验证 `usys_*` 不再接触 `x64_standard_context_v2`。
2. **表与 dispatcher 收敛**：`syscall_entry_fn_t` 统一表项；class 0 传 `frame`，
   class 1/2 传 `nullptr`；class 1 shadow main 同步传空；移除旧 `(t,p,frame) -> ret`
   handler 调用形式。
3. **class-2 慢路径返回契约收口**：将 `kthread_common_save` 的 class 2 调用点改为
   使用权威 `uctx`（不复写旧栈帧）；明确默认返回码暂存、唤醒侧覆盖时机、
   `bq_flush_pending` 不承担 class 2 uctx 返回码；`nanosleep` / `futex_wait` 按本稿
   改写并补验收。
4. **测试与文档**：`make -C tests/host` 既有宿主测试回归；`materials` 编译；
   `fpu-vector-check` 0 命中；run-ci TCG 跑 `ummap_file` / `uvfs_ns` /
   `ubdev_vfs_smoke` / `ubdev_node_smoke` / `ufutex_smoke` / `utls_runtime_selftest` /
   `uthreads_smoke`；同步更新 `syscall_nr_class_table_draft.md` 等关联稿。

---

## 7. 待设计方拍板项

1. **`direct_fun_entry` 成员类型**：继续保留 `vaddr_t`（消费点一次重解释），还是
   改为 `syscall_entry_fn_t`（编译器检查表项签名一致）？本稿推荐后者。
2. **class 2 快路径如何回到用户**：
   - 方案 A（推荐）：wrapper 写 `uctx->xtd_ctx`，dispatcher 全量同步回 `rsp0` 栈帧后
     正常返回，异常入口 asm iret；保留当前低开销快路径；
   - 方案 B：class 2 快路径也 `atomic_load()` 从 uctx 全量恢复，与慢路径统一，
     但不走 `rsp0` 栈帧返回。
3. **class 2 阻塞原语接口**：`user_task_sleep_hres` / `futex` 阻塞提交是否统一改为
   “调用方已保存 uctx 权威帧，原语只做状态迁移+切走”，并新增显式
   `stage_block_return(task*, int64_t)` / `wake_block_return(task*, int64_t)` helper？
4. **空 `uf` 解析失败策略**：确认 GS 取不到 task 或 `uctx == nullptr` 时 panic
   （fail-loud），不返回错误码。
5. **用户态私有区版本观测**：私有区高速迭代下，是否需要一个 `sparrow_abi_version`
   之类的版本/位图探测（class 0）供同仓 userland 做编译期/启动期自检；当前不改变
   本稿 wrapper 契约，留待另稿。
