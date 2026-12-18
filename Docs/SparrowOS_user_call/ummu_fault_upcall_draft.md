# UMMU 缺页 upcall 设计草案（#PF → priv shadow → 单层 interval 回调 + noreturn 判决）

> **历史提示（2026-12-18，跳 4）**：kshell `uexec` 命令已退役，由 `run <path> [args...] [--mt_cpu_mask 0x<hex>]` + `wait <tid> <max_us>` 取代；本文中的 `uexec` 命令/日志/内部函数名属于当时的历史记录（含已删除的源码路径与 `uexec_assert.py`），现行设计见 `Docs/SparrowOS_user_call/kshell_archipelago_multiproc_draft.md`。

> 草案 — 2026-12-07（2026-12-08 重构：ctx 精简 + handler noreturn）
> **这是 draft，不是契约。** 未过编译 / 未过测试 / 未冷却，随时可被设计方一句话覆盖。
> 决策上下文在 git log；本文件只写「当前讨论到哪」。
>
> **实现状态（2026-12-08）**：mmap 匿名段、**用户栈**、**PT_LOAD** 的懒 #PF
> 均已接通并通过 TCG 验证（`b5a37f7`、`7736af3`、`b8443a8`）；PT_LOAD 的
> 文件尾部分页走“私有页 + 前缀拷贝”，见 §7.1。ELF 对齐已放宽到只要求
> `p_offset ≡ p_vaddr (mod 4K)`（`6653214`）。
> 0.0.0.2 的 fail 路径（`user_fault_kill` → termination → zombie → 调度）
> 保留为“无法懒补”的兜底；懒路径能补页时走
> `ummu_fault_default → resume_user`，补不了才由 handler 判决 kill。
> 契约头 `src/include/ummu/fault.h`、interval/task 字段、entry stub、
> 两个 terminal、fetch_page、raw body 分类均已落地（见 §7.1）。
>
> 关联：
> - `Docs/SparrowOS_user_call/ummu_proxy_binding_draft.md`（proxy/binding 共享模型、refcount、空洞清扫；0.0.2 根基）
> - `Docs/Sched/task_v3设计.md`（priv_ctx / priv_stack / atomic_load / 竖直切换）
> - `Docs/LockDiscipline.md` §3.4.1（IF=0 自旋锁内分配的受控例外；raw body vs priv shadow）
> - `Docs/SparrowOS_user_call/direct_syscall_abi_draft.md`（int 227 入口 / class / errno 边界）
> - `Docs/SparrowOS_user_call/user_fault_kill_v0.0.0.2_draft.md`（已实现的 fail 路径）
> - `Docs/Strategy/2026-12-04_单进程单线程优先路线图_draft.md`（M0/M1）
> - `src/include/ummu/fault.h`（本文件 §2 的实际头文件）
> - `src/include/ummu/{interval,proxy,process_vm_table}.h`（VMA / 绑定 / 映射对象）

---

## 0. 结论（先看这六条）

1. **#PF 不是新机制，是 v3 已有的「用户→内核竖直切换」**：和 `int 227` 同构，
   只是分派用 `CR2→interval`，返回是**重试故障指令**而不是下一条。
2. **raw #PF body 与 priv shadow 分两段**：raw body 在**内核入口栈**上跑、IF=0、
   **禁止分配**，只做「取 CR2/errcode → 存用户现场到 `t->uctx` → 填 `t->pf_ctx`
   + 入口帧 → `atomic_load()` 切走」；priv shadow 在本 task `priv_stack`、IF=1、
   可被时钟抢占、**允许分配**。分界线是一条 `iretq`。
   具体栈（2026-12-08 起）：用户态 `#PF` 用每 CPU 的 `TSS.rsp0`（`#PF` 已从
   IST2 切到 IST0，见 `2192653`）；内核态 `#PF` 直接叠在当前内核栈。
   两种都是**每 CPU 单例**：下一次 CPL3 陷入会从 `TSS.rsp0` 顶部重新压帧，
   所以 raw body 里留下的任何栈局部都活不过下一次陷入——这是 `pf_ctx` 必须挂
   task 的直接原因（见 §2.4）。
3. **回调只有一层，挂在 interval**：`ummu_interval_t::fault`。
   `mem_access_proxy_t` 不挂任何回调——它是数据中心结构（全局固定槽池、可共享、
   kswapd 要全局遍历）；「窗口偏移 → paddr」是普通帮助函数
   `ummu_proxy_fetch_page()`，不是第二层回调。
4. **handler 是 priv_ctx iret 的落点，noreturn**：raw body 下面没有可返回的调用帧，
   用户现场也已经在 `t->uctx`。handler 不能用返回值表达成功/失败，结尾只能落到
   两个 terminal 之一：
   - `ummu_fault_resume_user()` —— 映射已建立，`choose=u_ctx` + `atomic_load()`
     回到用户态，RIP 仍是故障指令，自动重试；
   - `ummu_fault_kill_current()` —— 判决当前用户进程死刑（0.0.0.2 终止语义），
     再切到下一个任务。
5. **ctx 只传现场事实 + 归属链**：`vaddr / errcode / t / p / vm / as / interval`。
   不传 `flags`、`binding`、`in_window_off`、`uctx`、`out_*`；这些要么 handler
   自己探查，要么已经从 `t->uctx` / `interval->find_binding()` 得到。
6. **不做信号、fault 路径不 spawn 新进程**：失败 = 当前进程被斩杀。
   仍然 panic 的三种情形沿用 0.0.0.2：`#DF`、内核态（RPL==0）异常、
   ring3 异常但拿不到 PCB（无法归因）。

> 历史（已否决，只留结论）：proxy 级 `backing_fault` 两层回调、`int`/`KURD_t`
> 返回值表达成功失败、带 `cr2/flags/binding/proxy/in_window_off/uctx/out_*` 的
> 富 ctx、`ummu_fault_fn_v2`——全部作废。理由见 §1 和 §3.6；完整拉扯见 git log。

---

## 1. 为什么只能是一层 interval 回调，而且必须 noreturn

### 1.1 proxy 是数据，不是行为主体

一句话：**认识虚拟地址的只有 interval/binding，proxy 不认识。**

| 对象 | 知道什么 | 不知道什么 |
|---|---|---|
| `process_vm_table` | 进程 VMA 全表 | 某一页怎么抓 |
| `ummu_interval_t` | `[vbase, vend)`、bindings 的 `vbase/bytes/proxy_off`、prot | 页从哪来 |
| `proxy_node_t` | 某 proxy 窗口在本 interval 的落点 | proxy 内部页布局 |
| `mem_access_proxy_t` | `window_size`、`source_inode`、`blob_pbase`、`pages` 树 | **虚拟地址、prot、cache、当前 task/AS** |
| `AddressSpace` | 页表物理机制 | 页从哪来、为什么缺 |

所以：

- **虚拟地址→窗口偏移** 的换算只能在 interval 层做：
  `off = vaddr - binding->vbase + binding->proxy_off`；
- **prot / cache_strategy** 是 interval 级的（`vm_interval.access`）；
- **映射进哪张页表** 只有 `process_vm_table::address_space` 知道。

proxy 只做数据：`pages` 树记录「窗口内哪个偏移驻留在哪个 paddr」，
`source_inode` / `in_inode_base` / `blob_pbase` 记录背衬来源。它不需要知道虚拟地址，
也不该知道「缺页了该怎么办」。回调是策略，策略归 VMA；机制是普通函数。

> 设计方原话：proxy 是数据为中心的结构体，应该是 ummu_interval 级别的回调看到
> 地址操弄数据结构；实在不行找 inode 里面的回调，也不可能找 proxy 级别的。

### 1.2 handler 没有调用者，所以不能返回

进入 priv shadow 的方式是 **`priv_ctx` + `atomic_load()` + iret**：

```
raw #PF body (TSS.rsp0, IF=0)
    │  保存用户现场到 t->uctx
    │  填 t->pf_ctx（本文件 §2.1）
    │  priv_ctx.rdi = &t->pf_ctx
    │  priv_ctx.iret.rip = entry stub
    │  priv_ctx.iret.rsp = priv_stack 顶
    ▼
atomic_load() ── iret（不是 call）──▶ entry stub ── call ──▶ handler
```

因此：

- raw body 的栈帧**不在 handler 下面**，没有「返回 raw body」这条路；
- 用户现场已由 raw body 存进 `t->uctx`，handler 不需要再保存；
- handler 的「返回值」没有消费者——它必须自己决定：
  - 装好映射后，**切回用户上下文**重试故障指令；
  - 或**杀掉当前用户进程**，接回调度器。

这就是 `ummu_fault_fn` 为 `void (*)(const ummu_fault_ctx_t*)` + 约定 noreturn
的原因。成功/失败由两个 terminal helper 表达，不由返回值表达。

---

## 2. 数据结构

### 2.1 `ummu_fault_ctx_t`（实际头文件 `src/include/ummu/fault.h`）

```cpp
struct ummu_fault_ctx_t {
    /* ── 现场事实 ── */
    uint64_t vaddr;      /* CR2；故障线性地址 */
    uint64_t errcode;    /* 原始 #PF error code，不预解码；handler 自己拆位 */

    /* ── 归属链 ── */
    task*             t;         /* 当前用户任务（TCB；用户帧在 t->uctx） */
    process*          p;         /* 当前用户进程 PCB；ring3 缺页时非空 */
    process_vm_table* vm;        /* = p->vm（只读便捷） */
    AddressSpace*     as;        /* = vm->address_space（只读便捷） */
    ummu_interval_t*  interval;  /* vaddr 命中的 VMA；raw body 已保证 fault 非空 */
};
```

设计取舍：

- **不传 `flags`**：`errcode` 原样给 handler，由它用
  `ummu_pf_is_present/write/user/rsvd/ifetch()`（`fault.h` 内联）自己拆位。
  是缺页业务还是 COW，只有 handler 自己最清楚。
- **不传 `binding` / `in_window_off`**：handler 用
  `ctx->interval->find_binding(ctx->vaddr)` 自己找；
  `find_binding()` 校验 `[vbase, vbase+bytes)` 与 proxy 窗口，返回 `proxy_node_t*`。
- **不传 `uctx`**：raw body 已把用户帧存进 `t->uctx`，handler 直接读。
- **不传 `out_paddr/prot/cache`**：handler 自己调 `fetch_page`、自己映射，
  没有「交给上层消费」的输出。
- **不传 `cr2` 别名**：`vaddr` 就是 CR2。

### 2.2 handler 类型与两个 terminal

```cpp
using ummu_fault_fn = void (*)(const ummu_fault_ctx_t* ctx);

/* 成功：映射已建立，切回用户上下文重试故障指令（单条 iretq）。 */
[[noreturn]] void ummu_fault_resume_user(const ummu_fault_ctx_t* ctx);

/* 失败：按 0.0.0.2 的终止语义收割当前进程，再切到下一个任务。
 * why 只用于留证/日志，不参与控制流。 */
[[noreturn]] void ummu_fault_kill_current(const ummu_fault_ctx_t* ctx, KURD_t why);
```

挂到 interval（`src/include/ummu/interval.h` 已落地）：

```cpp
struct ummu_interval_t {
    // ... 现有字段 ...
    ummu_fault_fn fault = nullptr;   /* nullptr = 本 VMA 不可缺页：命中即拒绝 */
    proxy_node_t* find_binding(uint64_t vaddr);   // 见 interval.h 内联实现
};
```

`fault` 是 **VMA 策略覆盖点**：默认实现按所绑定 proxy 的 flags 分派
anon / blob / inode；纯匿名段复用同一个；将来栈增长等特殊 VMA 可换成自己的实现
（先做 guard / grow 判定，再调同一个 `ummu_proxy_fetch_page`）。

### 2.3 页抓取帮助函数 `ummu_proxy_fetch_page`（普通函数，不是回调）

「把窗口偏移变成一页」是**机制**，不挂在 proxy 上做回调。机制收敛为一个普通函数，
由 handler 显式调用：

```cpp
/* 纯机制：把 proxy 窗口偏移变成可用 paddr。
 * 不碰页表、不决定 prot、不决定杀不杀；out_cache 仅作默认提示。
 * write 只作为 anon 清零 / 文件 COW 预判的输入。 */
KURD_t ummu_proxy_fetch_page(mem_access_proxy_t* proxy,
                             uint64_t in_window_off, bool write,
                             uint64_t* out_paddr,
                             cache_strategy_t* out_cache);
```

内部分派（**if/switch，不是函数指针表**）：

| `proxy->flags` | 取页机制 |
|---|---|
| `UMMU_PROXY_ANON` | 查 `pages` 树；**命中即原样返回**（get-or-fill，不重复分配）；缺页则 FPA exact 分一页（v0 `order=0`）、`chunk` 插树（`proxy.lock`，irq-save），返回 paddr |
| `UMMU_PROXY_FILE` + `blob_pbase` | `paddr = blob_pbase + in_window_off`（ELF 镜像背衬，不分配；背衬生命周期归 loader / PCB） |
| `UMMU_PROXY_FILE` + `source_inode` | `inode_off = in_inode_base + in_window_off`，调 inode / VFS 的 readpage 或换入回调（VFS 落地后实现） |

约束：

- `proxy.lock` **只包住** `pages` 树的查 / 插；拿完 paddr 先放锁，
  映射 PTE 与 inode I/O 一律不在锁内（锁序见 `ummu.h`：
  `process_vm_table.lock > proxy.lock`）。
- 同一 proxy 被多个 interval 绑定时（将来 `MAP_SHARED` / fork），两核同时缺同一页
  靠 `pages` 树插入的原子性去重；`chunk::state=FAULTING` 的等待语义保留。
- **cache 不由它决定**：`out_cache` 只是数据侧默认提示，最终映射用 interval 的
  策略（见 §8 第 2 条）。
- inode 的 readpage 回调只出现在这个帮助函数里；handler 完全不需要知道 VFS。

### 2.4 interval / binding / task 侧新增字段

| 位置 | 字段 / 方法 | 作用 |
|---|---|---|
| `ummu_interval_t` | `fault` | 唯一缺页回调；nullptr = 拒绝 |
| `ummu_interval_t` | `find_binding(vaddr)` | vaddr → 绑定；校验 `[vbase, vbase+bytes)` |
| `proxy_node_t` | `bytes` | 本次绑定的虚拟窗口长度（原 `ummu_bind` 收了却没存） |
| `task` | `pf_ctx` | 在途 #PF 现场；必须挂 task，不能放 `TSS.rsp0` 栈局部 |
| `task` | `fault_depth` | 同一 task 同时只允许一个在途 #PF |
| `task` | `pf_retry` / `pf_retry_vaddr` / `pf_retry_rip` | 三振出局守卫（§4 第 11 条）；同 `(vaddr,rip)` 连续缺页计数 |

`pf_ctx` 必须挂 task 的原因：`#PF` 自 2026-12-08 起走 IST0——用户态缺页的
raw body 落在每 CPU 的 `TSS.rsp0` 上，而 `TSS.rsp0` 是本 CPU 所有任务共用的一条
入口栈；下一次任意任务的 CPL3 陷入都会从栈顶重新压帧，把留在栈上的 ctx 直接覆盖。
每个 task 同时只有一个在途 #PF（`fault_depth` 保证），所以一个内嵌 `pf_ctx` 足够。

### 2.5 职责边界（写死，别互相越界）

| 动作 | interval handler | `fetch_page` 帮助函数 | AddressSpace |
|---|---|---|---|
| 解析 vaddr → binding/offset | ✅（`find_binding`） | ❌ 只收 `in_window_off` | ❌ |
| 决定 prot / cache_strategy | ✅ | cache 只给默认提示，prot 不管 | 只执行 |
| 分配物理页 / 读页缓存 / 换入 | ❌ 交给 `fetch_page` | ✅ | ❌ |
| 写 PTE / TLB invalidation | ❌ | ❌ | ✅ |
| 决定 resume 还是 kill | ✅（terminal helper） | 只返回 KURD | ❌ |

---

## 3. 控制流

### 3.1 raw #PF body（内核入口栈，IF=0，禁止分配）

> 栈位置（2026-12-08 起）：`#PF` 的 `ist_index=0`（commit `2192653`）。
> 用户态 `#PF` 由 CPL3→0 切到每 CPU 的 `TSS.rsp0`（0x8000 字节，前后各有
> guard page）；内核态 `#PF` 不切栈，直接叠在当前 rsp 上。
> 因此**内核态 #PF 的帧完整性取决于 rsp 本身**——rsp 坏了就进 #DF panic；
> 栈溢出触发的 #PF 也走 #DF，不再有独立异常栈可取证（这是切 IST0 的有意代价）。
> 用户态 raw body 的现场在切私栈后即被放弃，真正要保住的是 `t->pf_ctx`。

```
page_fault_cpp_enter(raw_frame):
  cr2     = read_cr2()                 // 先读，第一条，防被后续操作覆盖
  errcode = raw_frame->errcode
  cs      = raw_frame->iret.cs

  if (cs & 3) != 3:                    // 内核态缺页
      // copy_from_user 的缺页走异常表 fixup，绝不进 upcall（否则重入）
      // 真内核 bug → wraith 留证 + panic
      return kernel_fault_path(raw_frame, errcode, cr2)

  // 1) 用户现场先落 uctx（RIP = 故障指令，返回即重试）
  //    现存实现是 kthread_interfaces.cpp 里的 static kthread_save_user_frame()，
  //    需要提升为 Interrupts 可调用的接口（见 §7.2）。
  p = t->uctx ? t->uctx->proc : nullptr
  if (!p || !p->vm):
      user_fault_kill("PF-user", 14, raw_frame, errcode, cr2, true)  // 不返回
  save_user_frame_to_uctx(t, raw_frame)      // 用户帧 → t->uctx->xtd_ctx

  // 2) 找 VMA / 回调；没有就沿用 0.0.0.2 的 raw-frame 斩杀，不进 shadow
  iv = p->vm->find_by_vaddr(cr2)
  if (!iv || !iv->fault):
      user_fault_kill("PF-user", 14, raw_frame, errcode, cr2, true)  // 不返回

  // 2.5) 先分类（不分配、不建对象）：这几种在 raw body 就判死，不进 shadow
  //      P==1 不是缺页，是权限类；细分见 §3.3.0
  if (ummu_pf_is_present(errcode)):
      user_fault_kill(classify_pf_tag(iv, errcode), 14,
                      raw_frame, errcode, cr2, true)   // PF-cow / PF-wronly / PF-ifetch
  if (!vma_allows_any_access(iv->prot)):               // PROT_NONE：0.0.x 首触即杀
      user_fault_kill("PF-prot-none", 14, raw_frame, errcode, cr2, true)
  if (!iv->find_binding(cr2)):                         // VMA 内没有 proxy 窗口
      user_fault_kill("PF-unbound", 14, raw_frame, errcode, cr2, true)
  if (pf_retry_bump(t, cr2, rip) > PF_RETRY_MAX):      // 三振出局（§4 第 11 条）
      user_fault_kill("PF-retry", 14, raw_frame, errcode, cr2, true)

  // 只有真·懒缺页才进影子；fault_depth++ 放在分类之后，
  // 免得被分类斩杀的任务把计数留在 TCB 上。
  if (t->fault_depth++ != 0):
      panic("nested #PF in priv shadow")      // 内核 bug，不递归

  // 3) 填在途现场（挂 task，不放栈上）
  __builtin_memset(&t->pf_ctx, 0, sizeof t->pf_ctx)
  t->pf_ctx.vaddr    = cr2
  t->pf_ctx.errcode  = errcode
  t->pf_ctx.t        = t
  t->pf_ctx.p        = p
  t->pf_ctx.vm       = p->vm
  t->pf_ctx.as       = p->vm->address_space
  t->pf_ctx.interval = iv

  // 4) 入口帧：handler 是 iret 落点；rsi 传 handler 地址（给 asm stub 用）
  __builtin_memset(&t->priv_ctx, 0, sizeof t->priv_ctx)
  t->priv_ctx.rdi        = (uint64_t)&t->pf_ctx
  t->priv_ctx.rsi        = (uint64_t)iv->fault
  t->priv_ctx.core_ctx.idtctx.iret.rip    = (uint64_t)&ummu_fault_entry_stub
  t->priv_ctx.core_ctx.idtctx.iret.rsp    = t->priv_stack_base
                                            + ((uint64_t)t->priv_stack_pages << 12) - 64
  t->priv_ctx.core_ctx.idtctx.iret.cs     = K_cs_idx << 3
  t->priv_ctx.core_ctx.idtctx.iret.ss     = K_ds_ss_idx << 3
  t->priv_ctx.core_ctx.idtctx.iret.rflags = INIT_DEFAULT_RFLAGS   // 0x202: IF=1, DF=0

  t->choose = task::ctx_choose::priv
  t->atomic_load()                     // 单一大跳空降（不返回）
```

> raw body 里**只看不建**：不建 chunk、不 new、不做页缓存 I/O。见 §5。
> `classify_pf_tag` / `vma_allows_any_access` / `pf_retry_bump` / `PF_RETRY_MAX`
> 是伪代码名字，落地时按 §3.3.0 表实现为 `Interrupts` 内的 inline helper。
> `rip` 取 `IDT_RIP(raw_frame)`；COW 判定只看 `interval->prot`，不读 PTE。

### 3.2 entry stub（asm 胶水，不是判决层）

`priv_ctx` 用 iret 落地，不能直接把 C++ handler 当 iret 目标——`allkthread_true_enter`
已经在做同样的栈对齐修正。保留几行 asm：

```
ummu_fault_entry_stub:
    push rbp                    // iret 落点 rsp = priv_stack 顶（16 对齐）
    mov  rbp, rsp
    add  rsp, 8                 // 使 call 后 handler 看到 SysV 入口对齐
    mov  rax, rsi               // rsi = iv->fault（raw body 填的）
    call rax                    // rdi 已经是 &t->pf_ctx
    ud2                         // handler 违约返回 = 内核 bug
```

stub 只做 ABI 胶水；**判决仍在 handler 里**。

### 3.3.0 #PF 先分类（P 位决定：进 shadow 还是直接斩杀）

分类只读 `errcode` + `interval->prot`，**不读 PTE、不分配**，所以放在 raw body。
只有 `P==0` 且 VMA 允许访问的缺页才进 priv shadow；其余全部走 0.0.0.2 的
raw-frame 斩杀，tag 写进日志用于区分原因。

| P | 条件 | 含义 | 0.0.x 动作 |
|---|---|---|---|
| 0 | VMA prot 有任一访问位 | 真·未驻留（懒分配目标） | **进 shadow**，anon/blob 补页 |
| 0 | VMA prot 全 0（`PROT_NONE`） | 预留但不可访问 | kill `PF-prot-none`；不分配页 |
| 0 | `find_binding` 无命中 | VMA 内没有 proxy 窗口 | kill `PF-unbound` |
| 1 | W=1 且 VMA **可写** | **COW 形态**（PTE 只读、VMA 可写） | kill `PF-cow`（0.0.x 无 COW） |
| 1 | W=1 且 VMA **不可写** | 违反写契约 | kill `PF-wronly` |
| 1 | W=0 且 I/D=1 | 取指违反可执行契约（NX） | kill `PF-ifetch` |
| 1 | W=0 且 I/D=0 | 读违反可读契约 | kill `PF-prot` |
| 1 | RSVD=1 | 页表项保留位被置 | kill `PF-rsvd`（内核页表 bug 倾向 panic） |

**COW 与真违规必须分开记**：
`P==1 && W==1 && interval->prot.is_writeable` 是“私有可写匿名页被摆成只读”的
COW 形态；0.0.x 没有 COW 实现，所以仍杀，但 termination/tag 记 `PF-cow`，
不是笼统的 `PF-prot`。等 0.1 做 COW 时，这里换成「clone-proxy 或复制页 →
重映射为可写 → resume」；`W==1 && !is_writeable` 的真违规保持杀。
判据只看 VMA 权限，不需要读 PTE，所以现在就能落。

> 取指（I/D）与读写分开的理由：同一个 `P=1` 在事后日志里语义完全不同，
> 混成一个 `PF-prot` 会让“用户写只读数据”和“用户跳到 NX 页”无法区分。

### 3.3 handler（唯一一层，典型实现）

```
[[noreturn]] void interval_fault(const ummu_fault_ctx_t* ctx):
  // 前置（raw body 已判）：P==0、VMA 允许访问、未超重试上限
  // 1. vaddr → 绑定（ctx 不传 binding，自己找）
  b = ctx->interval->find_binding(ctx->vaddr)
  if (!b):
      ummu_fault_kill_current(ctx, <EFAULT 类 KURD>)

  // 2. 机制层：拿页（anon 分配 / blob 背衬 / inode 读页），不碰页表
  //    anon 新页由 fetch_page 分配后清零（匿名语义），返回 paddr
  off = ctx->vaddr - b->vbase + b->proxy_off
  KURD_t k = ummu_proxy_fetch_page(b->proxy, off,
                                   ummu_pf_is_write(ctx->errcode),
                                   &paddr, &cache)
  if (error_kurd(k)):
      ummu_fault_kill_current(ctx, k)          // 不返回

  // 3. 策略层：prot 是本 interval 的，fetch_page 无权决定
  //    映射粒度跟随 chunk.order（2^order 页）：从 chunk 基址起算，
  //    与 binding 页范围 / interval vend 求交；按 2 MiB PD 边界分段调用
  //    enable_low_half_vm_interval（pte_4kb 单次 ≤512 项、不跨 PD）。
  //    块内其余页一并预取，后续 #PF 次数相应下降。
  map_chunk(ctx->as, chunk, ctx->interval->prot)  // 现有 enable_low_half_vm_interval

  // 4. 唯一出口
  ummu_fault_resume_user(ctx)                  // 不返回
```

> 撤映射侧（munmap / teardown）按同样的 PD 分段循环 `disable_low_half_vm_interval`；
> 4K 清理路径对「未映射页 / 缺失上级页」按 no-op 处理（与 `protect_low_half_range`
> 同口径），这样多页 chunk 内被部分 munmap 留下的洞不会让收尸报错。

> `cache` 对 anon 是冗余的：`interval->prot.cache_strategy` 在 mmap 时已是 WB，
> 映射直接用 interval 的 pgaccess；`fetch_page` 的 `out_cache` 只对 blob/inode 有意义。

- handler 运行在 IF=1，**可以阻塞**（inode / 页缓存 I/O 睡一觉再回来继续）；
  noreturn 只是说不回到 stub / raw body，不是不能中途被调度。
- handler 不得改 `uctx` 的 RIP；成功 = 故障指令原样重试。

**PT_LOAD 与纯匿名怎么复用同一层回调**：

- 一个 **PT_LOAD 段**：文件前缀挂 blob proxy、匿名尾巴挂 anon proxy（同一 interval
  两个 binding，或拆成两个相邻 interval）。handler 用 `find_binding` 选中 binding，
  再靠 `proxy->flags` 分派——不需要为「文件部分 / 匿名部分」各写一个回调。
- **纯匿名 mmap 段**：复用同一个通用 handler。
- **特殊 VMA**（栈增长 / 设备窗口）：给该 interval 换自己的 `fault`，
  先做 guard / grow / 拒绝判定，再调同一个 `fetch_page`。

### 3.4 terminal A：`ummu_fault_resume_user`

```
[[noreturn]] void ummu_fault_resume_user(const ummu_fault_ctx_t* ctx):
  t = ctx->t
  t->fault_depth--
  cli
  校验 uctx 完整（CS.RPL==3、RSP/SS 合法、RIP 可执行）
  // FPU / FS / GS：0.1 之前一律不碰（见 §4 第 7 条）
  t->choose = task::ctx_choose::u_ctx
  t->atomic_load()        // u_ctx 分支：shift_addresSpace(uctx->as) + iretq
                          // iretq 从用户帧恢复 RFLAGS.IF；本函数不返回
```

「原子」的定义：**整帧建好 + IF=0 校验 + 最后单条 iretq**。在此之前被时钟抢占不算
破坏（影子可恢复）；但**不得在半建好的返回帧中途开中断**。

### 3.5 terminal B：`ummu_fault_kill_current`

```
[[noreturn]] void ummu_fault_kill_current(const ummu_fault_ctx_t* ctx, KURD_t why):
  t = ctx->t; p = ctx->p
  t->fault_depth--
  没有 p（内核线程 / uctx 已拆）→ panic（无法归因）
  写 p->termination = { kind=fault, vector=14, errcode=ctx->errcode,
                        address=ctx->vaddr,
                        rip=t->uctx->xtd_ctx.core_ctx.idtctx.iret.rip }
  p->exit_status = 128 + 14
  同步 t->priv_ctx.rdi / t->uctx->xtd_ctx.rdi
  task_lock 内 task_event_shift(offline) + set_zombie()
  next_task_with_routine()        // 与 0.0.0.2 / kthread exit 同一条交接路径
```

注意：**不能再调用 0.0.0.2 那个吃 raw 异常 frame 的 `user_fault_kill`**——
priv shadow 里已经没有那个 frame 了。需要拆出一个
`user_fault_kill_from_uctx(t, vec, errcode, cr2, rip)`，日志也改用 uctx +
termination 记录（见 §7.2）。

### 3.6 为什么否决「返回 int/KURD_t」

- handler 是 iret 落点，没有调用者；返回码没有消费者；
- 若保留返回值，trampoline 就得在 handler 返回后做 `if (ok) resume else kill`，
  等于把判决从 handler 挪回一个中间层，和「handler 自己判决」的设计冲突；
- 内部操作仍然返回 `KURD_t`（`ummu_proxy_fetch_page`、映射接口）；
  handler 拿 KURD 做判决，terminal helper 不返回。
  这样也避免在回调边界上自造一套 errno/负数编码，不碰宪法 §3.2 的 KURD 模型。

---

## 4. Handler 契约（硬规则）

1. **路由**：只有 `CS.RPL==3` 的 #PF 进 upcall。内核态访问用户地址
   （`copy_from_user`）的缺页走异常表 fixup，**绝不**进 upcall（会重入）。
2. **noreturn**：handler 不得返回；结尾只能调用
   `ummu_fault_resume_user()` 或 `ummu_fault_kill_current()`。
   stub 里的 `ud2` 是违约兜底。
3. **fault ≠ next**：`uctx` 的 RIP 是故障指令本身；handler **不得改 RIP**，
   `resume_user` 成功即重试。
4. **ctx 只读**：handler 通过 `ctx->interval / binding / proxy / as` 操弄数据结构，
   不改 `ctx` 本身。
5. **重入 guard**：raw body `fault_depth++`，两个 terminal 里 `fault_depth--`；
   非 0 时再进 #PF = 内核 bug → panic。
6. **priv_ctx 双用隔离**：raw body 先用 `priv_ctx` 写入口帧，进入影子后
   `priv_ctx` 归调度器（时钟抢占会覆盖）；handler 只读 `t->pf_ctx`。
7. **FPU**：影子用 FPU 前先 `XSAVEC` 用户态到 `uctx`；`-mgeneral-regs-only` 下
   handler 本不该碰 FPU，保持零 FPU（0.1 之前用户态也禁用）。
8. **可抢占 ⇒ 并发正确**：handler 运行在 IF=1，可被时钟打断；UMMU 锁要短、
   irq-save、不跨阻塞。阻塞型 fault（M4 文件 I/O）就是正常调度切换。
9. **DF=0**：宪法 §3.5；`INIT_DEFAULT_RFLAGS=0x202` 已含。
10. **栈**：影子跑在 `priv_stack`（`DEFAULT_PRIVSTACK_PGS_COUNT=4` 页），
    `kthread_common_save` 校验 rsp ∈ `[base, base+pages*4K-64]`；guard page 抓溢出。
11. **三振出局（重试保护，已拍板）**：per-task 记 `(pf_retry_vaddr, pf_retry_rip)`
    + `pf_retry`；raw body 里若与上次同键则 `++pf_retry`，否则重置为 1 并换键；
    `pf_retry > 3` 即 kill（tag `PF-retry`）。目的是抓「handler 说补好了、故障指令
    却继续缺」的死循环。
    **实现注记**：这里的“成功清零”按「换了一次故障键」理解。如果 `resume_user`
    成功也把计数清零，守卫就永远抓不到死循环——两者是冲突的。若设计方坚持
    resume 清零，需要另加一条兜底（例如同键命中 N 次后不再尝试补页）。
12. **内核态 #PF 一律 panic**：`copy_from_user` 的缺页走异常表 fixup，不进本路径；
    其余 RPL==0 缺页是内核 bug。`#PF` 自 `2192653` 起走 **IST0**：内核态缺页
    直接在当前 rsp 上压帧（rsp 坏了就进 #DF），用户态缺页落在每 CPU `TSS.rsp0`。

---

## 5. 与 LockDiscipline §3.4.1 的关系

`Docs/LockDiscipline.md` §3.4.1 条件 5 原文：「ISR / NMI / **fault 处理体**内一律禁止分配」。
本方案给该条一个明确边界：

| 段 | 栈 | IF | 可分配 | 本文定位 |
|---|---|---|---|---|
| raw #PF body | 用户：每 CPU `TSS.rsp0`；内核：当前 rsp | 0 | ❌ | fault 处理体（只保存+切换） |
| priv shadow handler | task `priv_stack` | 1 | ✅ | 线程上下文（建 chunk / 抓页 / I/O） |

分界线 = 一条 `iretq`。所以 `chunk` 的 `new` 发生在 priv shadow 的
`ummu_proxy_fetch_page` 里，**不在** raw body 里——合规。

---

## 6. 失败语义（v1，接 0.0.0.2）

> 0.0.0.2 已经落地「ring3 异常 → 杀当前进程 → 继续调度」，权威文档
> `user_fault_kill_v0.0.0.2_draft.md`。本节不重新定义终止语义，只规定
> **handler 判决失败后如何接回那条既有路径**。

- handler 调 `ummu_fault_kill_current(ctx, why)` → 走 0.0.0.2 的终止记账：
  `termination.kind=fault`、`termination.vector/errcode/address/rip`、
  `exit_status = 128 + 14`、`set_zombie()`、`next_task_with_routine()`；
  回收由 `uexec` / 父进程侧完成（`release_user_process`）。
- v1 无信号，所以「用户态坏地址」= 杀进程，不是 SIGSEGV。
- `ummu_proxy_fetch_page` 只返回 `KURD_t`，不决定杀不杀；杀 task 是 handler 判决。
- **失败原因分级（已拍板）**：日志 tag 至少分 `PF-user`（无 VMA/无 handler）、
  `PF-prot-none`（PROT_NONE 首触）、`PF-unbound`（窗口内无绑定）、`PF-cow`
  （COW 形态、0.0.x 未实现）、`PF-wronly`（写不可写 VMA）、`PF-ifetch`
  （NX 取指）、`PF-prot`（读权限）、`PF-retry`（三振）。`termination` 字段
  仍只记 kind/vector/errcode/address/rip，不新增字段；细分靠 tag 进日志与
  `excstat`，便于事后区分「用户真的越权」和「内核把 PTE 摆错了」。
- 与 0.0.0.2 的唯一区别在**触发点**：0.0.0.2 是「缺页本身 = 失败 → 杀」；
  懒 #PF 代是「先尝试补页，handler 判决失败才杀」。终止记录字段、
  `exit_status` 编码、zombie 收割路径三者完全一致，不新增第二套失败语义。
- 仍然 panic 的三种情形沿用 0.0.0.2：`#DF`、内核态（RPL==0）异常、
  ring3 异常但拿不到 PCB（无法归因）。

---

## 7. 落地状态

### 7.1 已落地（留档，勿重复实现）

1. **契约头**：`src/include/ummu/fault.h`（ctx / `ummu_fault_fn` /
   两个 terminal 声明 / `ummu_pf_is_*` 解码）。
2. **interval 钩子**：`ummu_interval_t::fault` + `find_binding()`。
3. **绑定窗口**：`proxy_node_t.bytes`，`ummu_bind()` 已写入（原来收了 `bytes`
   却没存，`find_binding` 无法判断边界）。
4. **task 在途现场**：`task::pf_ctx` + `task::fault_depth`。
5. **0.0.0.2 fail 路径**：`user_fault_kill()` + `process.termination` +
   `excstats` + `uexec` 收尸。
6. **用户上下文保存**：`kthread_common_save` 的 `cs&3==3` 分支走
   `save_user_frame_to_uctx()`（公共接口，`c15d441`）；`atomic_load()` /
   `atomic_load_from()` 的 `u_ctx` 分支已落地（`a7ca084`）。
7. **priv_stack 公式**：`base + (pages<<12) - 64`（`faf0b43`）。
8. **proxy 固定槽池**：`proxy_pool_t` 已随 UMMU 实体层落地（`d9b29e5`）。
9. **entry stub**：`ummu_fault_entry.asm`（`c15d441`）——cld + SysV 对齐 +
   `call handler` + `ud2`。
10. **两个 terminal + 无 frame 收割**：`ummu_fault_terminal.cpp`、
    `user_fault_kill_from_uctx`（`0fc2d22`）。
11. **取页机制 + 懒 proxy**：`ummu_proxy_fetch_page` /
    `ummu_proxy_anon_create_lazy`（`52907f7`）。
12. **raw body 接线**：ring3 分类（`PF-cow/PF-wronly/PF-ifetch/PF-prot/
    PF-rsvd/PF-prot-none/PF-unbound/PF-retry`）、三振字段、`pf_ctx` +
    `priv_ctx` 入口帧 → `atomic_load()`（`248815e`）。
13. **mmap 匿名段懒分配**：`syscall.cpp` 只建区间 + 懒 proxy + 绑定 +
    挂 `ummu_fault_default`；`map_anon_pages` 已删除（`b5a37f7`）。
14. **运行时验证**（2026-12-08 TCG + SCRIPT 前端）：
    `/tests/uhello`（3 页 mmap → 读零 → 写 pattern → 读回 → munmap）
    `exit=7`、`termination kind=exited`、无 `USER-FAULT`；
    `/tests/ufault_*`、`nanosleep` 回归 OK。mmap 已无 eager 映射，
    uhello 能读出页内容即证明懒 #PF 路径生效。
15. **用户栈 8 MiB + 懒分配**（`7736af3`）：`process_map_stack` 只建
    8 MiB interval + 懒 proxy + 挂 `ummu_fault_default`；物理页按触碰补，
    `stack_vbase` 为硬下限。
16. **CR2 页对齐修正**（`ddc9dc5`）：handler 传 `fetch_page` 的窗口偏移
    必须 `& ~0xFFF`（CR2 是页内任意字节），否则非页基址访问被
    `PAGE_BAD_OFFSET` 误杀。
17. **栈验收**（`1764cc2`）：`/tests/ustack` 在 top−4K / −1MiB / −4MiB
    三页验证零初始化 + 写读回，`exit=7`；uhello / ufault_* / nanosleep
    同时回归全绿。
18. **PT_LOAD 懒分配**（`b8443a8`）：加载时不再写 PTE；每个段按
    “整页文件（blob）/ 文件尾不足一页（私有 anon + copy 前缀）/
    文件后零页（anon）”三段绑定，统一挂 `ummu_fault_default`。
19. **文件尾前缀拷贝**（`09e8b24`）：`mem_access_proxy_t.copy_pbase/
    copy_bytes` + handler 建 PTE 前拷入；proxy 池 alloc 复位背衬字段。
20. **ELF 兼容性放宽**（`b8443a8`）：`p_filesz/p_memsz` 不再要求 4K
    对齐；`p_offset/p_vaddr` 仍 4K 对齐。验收 `/tests/ucompat`
    （RW 段 filesz=0x100 / memsz=0x238b）`exit=7`（`e75bf5c`）。
21. **对齐只剩 congruence**（`6653214`）：`p_offset/p_vaddr` 不再各自
    页对齐，只要求 `p_offset ≡ p_vaddr (mod 4K)`（Linux elf_map 同款）。
    段首带 `delta = p_vaddr & 0xFFF` 时，VMA 从 `page_align(p_vaddr)`
    起、文件偏移回退 `delta`（`map_off = p_offset - delta`）；三段切分用
    `span_file = delta+filesz` / `span_all = delta+memsz`，文件字节恒从
    边界页偏移 0 开始拷贝。纯 bss 整段匿名零页。
    验收 `/tests/ucongruent`：两个 LOAD 的 vaddr/offset 都带 0x180 页内
    偏移、入口就在非页对齐段首，`exit=7`（`85b214f`）。

### 7.2 未完成（后续代次）

1. **栈的 guard / 下限策略**：0.0.2 起 8 MiB 栈 VMA **固定在
   `USER_VA_ARENA_TOP - 8MiB`**（不再用 `alloc_available_space`），与
   PT_LOAD / brk / mmap 分离。向下越界若落进相邻 VMA 仍会被当作合法访问；
   彻底隔离需要在栈下方留 guard interval（无绑定、`fault=nullptr`）。
   本轮仍是“8 MiB VMA 一次建好、页按需补”，没有“当前 limit 逐步向下扩”
   的状态；`stack_pages` 只是上限页数。
2. **PT_LOAD 的 PTE 记账与文件背衬 munmap**：blob 整页的 PTE 不在
   `proxy.pages` 留 chunk，`process_teardown::unmap_interval_pages()`
   看不到它们；当前靠“进程退出直接销毁 AS”兜底。将来若要支持文件背衬
   VMA 的 munmap / 局部撤图，需要 handler 记 chunk 或 teardown 改按
   interval 区间扫 PTE。`copy_bytes` 也只支持窗口首页 ≤4K 的拷贝。
3. **部分 munmap / mprotect**：当前 munmap 只接受整段；`PROT_NONE` 首触
   kill 是临时策略，`mprotect` 落地后改为改 prot 并 resume。
4. **inode 背衬**：`fetch_page` 的 inode 分支返回
   `PAGE_INODE_UNSUPPORTED`，等 VFS / readpage。
5. **COW**：`PF-cow` 目前直接 kill；0.1 改为复制页 / clone-proxy 后
   重映射可写并 resume。
6. **阻塞型 fault**：`fetch_page` 的 `EAGAIN`/换入路径尚未定义等待语义
   （anon 不会阻塞，文件页才会）。
7. **出锁后的 VMA 裸指针**：raw body 读锁释放后仍持 `iv`（`ctx.interval`
   契约）；v0 单线程安全，多线程 + 并发 munmap 需要 pin / 引用计数。
8. **destroy 锁内 free**：`ummu_proxy_destroy` 仍在 `proxy->lock` 内逐页
   `FreePagesAllocator::free`（既有），后续单独一笔收集到锁外。
9. **FRED 的 u_ctx 返回**：`atomic_load()` 的 `u_ctx` 分支无条件用
   `idt_style_load`（iretq），只有 `priv` 分支看 `fred_support_catch_bit`；
   既有行为，真机 FRED 验证时单独处理。

---

## 8. 已拍板（2026-12-08）与剩余待定

已拍板：

1. **重试保护**：per-task，`(vaddr, rip)` 同键计数，N=3 kill（三振出局）。
   清零口径见 §4 第 11 条的实现注记。
2. **`P==1` 语义**：必须区分 COW 形态与真的违反写/读/取指契约，分类表见
   §3.3.0；0.0.x 无 COW，统一杀，但 tag 分开记。
3. **`PROT_NONE`**：首次触摸即 kill（`PF-prot-none`），不为它分配页；
   `mprotect` 落地后再改。
4. **内核态 #PF**：一律 panic。`#PF` 已改为 **IST0**（commit `2192653`）：
   用户态缺页用每 CPU `TSS.rsp0`，内核态缺页叠在当前 rsp 上；栈溢出/#DF
   不再有独立异常栈可取证，属有意接受的代价。`pf_ctx` 挂 task 的约束不变。

仍待定：

1. **阻塞型 fault**：`fetch_page` 返回 `EAGAIN`（需读 inode / 换入）时，
   handler 内部用现有 `block_if_equal` 睡完再继续判决；`fetch_page` 本身不睡。
   （建议按此定，避免 terminal 前持锁。）
2. **设备（BAR）区间**：`fault = nullptr`，设备页必须 eager 映射，缺页即 bug。
3. **GS/FS base 与 FPU**：0.1 之前一律不碰；`resume_user` 只加载 GPRs + iret。
4. **`user_fault_kill_from_uctx` 的日志格式**：wraith / `excstat` 仍要能检索
   `USER-FAULT` / `USER-KILL` 锚点，具体字段沿用 0.0.0.2。