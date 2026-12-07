# UMMU 缺页 upcall 设计草案（#PF → priv shadow → 两级回调）

> 草案 — 2026-12-07
> **这是 draft，不是契约。** 未过编译 / 未过测试 / 未冷却，随时可被设计方一句话覆盖。
> 决策上下文在 git log；本文件只写「当前讨论到哪」。
>
> 关联：
> - `Docs/Sched/task_v3设计.md`（priv_ctx / priv_stack / atomic_load / 竖直切换）
> - `Docs/LockDiscipline.md` §3.4.1（IF=0 自旋锁内分配的受控例外；raw body vs priv shadow）
> - `Docs/SparrowOS_user_call/direct_syscall_abi_draft.md`（int 227 入口 / class / errno 边界）
> - `Docs/Strategy/2026-12-04_单进程单线程优先路线图_draft.md`（M0/M1）
> - `src/include/ummu/ummu.h`（伞头；process_vm_table / ummu_interval_t / mem_access_proxy_t）

---

## 0. 结论（先看这五条）

1. **#PF 不是新机制，是 v3 已有的「用户→内核竖直切换」**：和 `int 227` 同构，
   只是分派用 `CR2→interval`，返回是**重试故障指令**而不是下一条。
2. **raw #PF body 与 priv shadow 分两段**：raw body 在每 CPU `TSS.RSP0` 栈、IF=0、
   **禁止分配**，只做「取 CR2/errcode → 存用户现场 → 填 priv_ctx + choose=priv → atomic_load() 切走」；
   priv shadow 在本 task `priv_stack`、IF=1、可被时钟抢占、**允许分配**。
3. **回调是两级**：
   - `ummu_interval_t::fault` —— **主回调**，只有它知道虚拟地址、绑定、prot/cache；
   - `mem_access_proxy_t::backing_fault` —— **背衬回调**，只知道窗口偏移与 inode，
     **只负责「把这一个窗口偏移对应的页拿来」**（分配 / 读页缓存 / 换入）；
   - 顺序固定：**interval 回调先调 proxy 回调拿到 paddr，再调 `AddressSpace` 映射**。
4. **不做 process_spawn、不做信号**：回调失败 = 杀当前 task（v1 无信号投递）。
5. `fault_ctx_t*` 只交给 interval 级回调；proxy 级回调拿的是**不含虚拟地址**的
   `mem_access_fault_req_t`（只有 `in_window_off`）。

---

## 1. 为什么主回调必须在 ummu_interval_t 层

一句话：**认识虚拟地址的只有 interval/binding，proxy 不认识。**

| 对象 | 知道什么 | 不知道什么 |
|---|---|---|
| `process_vm_table` | 进程 VMA 全表 | 某一页怎么抓 |
| `ummu_interval_t` | `[vbase, vend)`、每个 bindings 的 `vbase/proxy_off`、prot/cache | 页从哪来 |
| `proxy_node_t` | 某 proxy 窗口在本 interval 的落点 | proxy 内部页布局 |
| `mem_access_proxy_t` | `window_size`、`in_inode_base`、`source_inode`、`pages` 树 | **虚拟地址、prot、cache、当前 task/AS** |
| `AddressSpace` | 页表物理机制 | 页从哪来、为什么缺 |

所以：

- **虚拟地址→窗口偏移** 的换算只能在 interval 层做：
  `off = vaddr - binding->vbase + binding->proxy_off`；
- **prot / cache_strategy** 是 interval 级的（`vm_interval.access`），proxy 不该知道；
- **映射进哪张页表** 只有 `process_vm_table::address_space` 知道。

proxy 唯一能干的、也应该只干的，是「给定窗口偏移，返回一个可用的 paddr（或已换入）」。
它读 inode / 页缓存 / 换入槽，都是 backing 的私事，不需要知道虚拟地址。

> 设计方原话：proxy 只认得到自己的窗口和 inode 上的偏移，认识不到那里自己的代码。
> 对。因此 `fault_ctx_t*` 归 interval，proxy 只拿 `mem_access_fault_req_t`。

---

## 2. 数据结构

### 2.1 交给 interval 回调的 `ummu_fault_ctx_t`

带 CR2 / errcode / vaddr / interval / binding / uctx（设计方指定），外加 vm/as/proxy
与输出字段。

```cpp
/* 由 x86 #PF error code 译出的语义位，避免各回调自己拆位 */
enum ummu_fault_flag_t : uint64_t {
    UMMU_PF_WRITE   = 1ull << 0,   /* 写访问（COW / 写缺页） */
    UMMU_PF_PRESENT = 1ull << 1,   /* P=1：保护性缺页，不是 not-present */
    UMMU_PF_USER    = 1ull << 2,   /* 用户态发起 */
    UMMU_PF_IFETCH  = 1ull << 3,   /* 取指缺页 */
    UMMU_PF_RSVD    = 1ull << 4,   /* 保留位被置 */
    UMMU_PF_PK      = 1ull << 5,   /* 保护密钥 */
    UMMU_PF_SHSTK   = 1ull << 6,   /* shadow stack */
    UMMU_PF_SGX     = 1ull << 7,
};

struct ummu_fault_ctx_t {
    /* ── raw #PF 现场 ── */
    uint64_t cr2;          /* 故障线性地址（进入 raw body 第一条就读，防被覆盖） */
    uint64_t errcode;      /* 原始 error code（未翻译） */
    uint64_t flags;        /* ummu_fault_flag_t 位组合 */
    uint64_t vaddr;        /* = cr2；显式冗余，便于回调断言 vaddr 落在 interval 内 */

    /* ── 归属链（raw body 已解析好，回调直接用）── */
    process_vm_table*    vm;
    AddressSpace*        as;        /* = vm->address_space */
    ummu_interval_t*     interval;  /* vaddr 命中的 VMA */
    proxy_node_t*        binding;   /* interval 内命中的绑定 */
    mem_access_proxy_t*  proxy;     /* = binding->proxy（冗余） */
    uint64_t             in_window_off;  /* 已算好：vaddr - binding->vbase + binding->proxy_off */

    /* ── 用户现场（返回用；RIP = 故障指令，返回即重试）── */
    x64_standard_context_v2* uctx;

    /* ── 输出（interval 回调写入，返回路径/AddressSpace 消费）── */
    uint64_t         out_paddr;    /* proxy 回调拿到的物理页 */
    cache_strategy_t out_cache;    /* interval 级 cache 策略（UC/WC/WB…） */
    uint8_t          out_prot;     /* r/w/x，来自 interval 的 prot */
    KURD_t           status;       /* 回调返回值镜像（便于审计） */
};

using ummu_fault_fn = KURD_t (*)(ummu_fault_ctx_t*);
```

挂到 `ummu_interval_t`（草案头文件下一版加）：

```cpp
struct ummu_interval_t {
    // ... 现有字段 ...
    ummu_fault_fn fault;   /* 本 VMA 的缺页主回调；nullptr = 不可缺页（拒绝） */
};
```

### 2.2 交给 proxy 回调的 `mem_access_fault_req_t`

**不含虚拟地址**，只有窗口偏移与「要什么页」。

```cpp
struct mem_access_fault_req_t {
    uint64_t          in_window_off;  /* 页对齐；proxy 的窗口内偏移 */
    uint64_t          errcode;        /* 原始 #PF error code（backing 可能只关心 W） */
    uint8_t           write;          /* 写缺页？anon 需清零页 / file 需 COW 预判 */
    uint8_t           _pad[7];

    /* 输出 */
    uint64_t          out_paddr;      /* 抓到的物理页（4K 对齐） */
    cache_strategy_t  out_cache;      /* backing 建议的 cache（interval 可覆盖） */
};

using mem_access_backing_fault_fn =
    KURD_t (*)(mem_access_proxy_t*, mem_access_fault_req_t*);
```

挂到 `mem_access_proxy_t`：

```cpp
struct mem_access_proxy_t {
    // ... 现有字段 ...
    mem_access_backing_fault_fn backing_fault;  /* 只分配/加载，不摸页表 */
};
```

### 2.3 职责边界（写死，别互相越界）

| 动作 | interval 回调 | proxy 回调 | AddressSpace |
|---|---|---|---|
| 解析 vaddr → binding/offset | ✅ | ❌ 不知道 vaddr | ❌ |
| 决定 prot / cache_strategy | ✅ | ❌ | 只执行 |
| 分配物理页 / 读页缓存 / 换入 | ❌ 交给 proxy | ✅ | ❌ |
| 写 PTE / TLB invalidation | ❌ | ❌ | ✅ |
| 决定失败是否杀 task | ✅（上层策略） | 只返回 KURD | ❌ |

---

## 3. 控制流

### 3.1 raw #PF body（RSP0 栈，IF=0，禁止分配）

```
page_fault_cpp_enter(raw_frame):
  cr2     = read_cr2()                 // 先读，第一条，防被后续操作覆盖
  errcode = raw_frame->errcode
  cs      = raw_frame->iret.cs

  if (cs & 3) != 3:                    // 内核态缺页
      // copy_from_user 的缺页走异常表 fixup，绝不进 upcall（否则重入）
      // 真内核 bug → wraith 留证 + panic
      return kernel_fault_path(raw_frame, errcode, cr2)

  uctx = task->uctx                    // v3: 入口即存用户现场
  filt_frame(uctx, raw_frame)          // 原始帧 → 标准 x64_standard_context_v2
  // 此刻 uctx->iret.rip = 故障指令（fault，不是 next），返回即重试

  iv = task->vm->find_by_vaddr(cr2)
  if (!iv || !iv->fault):
      kill_task(task)                  // v1 无信号
      return
  binding = iv->find_binding_containing(cr2)   // interval 方法：沿 bindings 找 vbase 前驱（待加）
  if (!binding):
      kill_task(task); return

  // fault_ctx 必须放 task 上（task->pf_ctx），不能放 RSP0 栈局部：
  //   iretq 后 IF=1，时钟可能立刻打断影子并调度另一个用户任务；那个任务从
  //   CPL3 陷入时会复用本 CPU 的 TSS.RSP0，把栈上的 fault_ctx 踩掉。
  //   每个 task 同时只有一个在途 #PF（fault_depth 保证），所以一个内嵌 pf_ctx 足够。
  __builtin_memset(&task->pf_ctx, 0, sizeof task->pf_ctx);
  task->pf_ctx.cr2          = cr2;
  task->pf_ctx.errcode      = errcode;
  task->pf_ctx.flags        = decode_pf_flags(errcode);
  task->pf_ctx.vaddr        = cr2;
  task->pf_ctx.vm           = task->vm;
  task->pf_ctx.as           = task->vm->address_space;
  task->pf_ctx.interval     = iv;
  task->pf_ctx.binding      = binding;
  task->pf_ctx.proxy        = binding->proxy;
  task->pf_ctx.in_window_off = cr2 - binding->vbase + binding->proxy_off;
  task->pf_ctx.uctx         = uctx;

  // 入口帧写进 task->priv_ctx（一次性 bootstrap；用户现场已在 uctx）
  //   priv_ctx 就是「寄存器文件」：GPRs 在头部，iret 帧在 core_ctx 里。
  //   清零一律 __builtin_memset(&priv_ctx, 0, sizeof priv_ctx)（宪法 §3.4，
  //   不要用 ksetmem 擦掉类型）。
  __builtin_memset(&task->priv_ctx, 0, sizeof task->priv_ctx);
  task->priv_ctx.rdi        = (uint64_t)&task->pf_ctx;
  task->priv_ctx.rsi        = cr2;
  task->priv_ctx.rdx        = errcode;
  task->priv_ctx.core_ctx.idtctx.iret.rip    = (uint64_t)&ummu_fault_upcall_entry;
  task->priv_ctx.core_ctx.idtctx.iret.rsp    = task->priv_stack_base
                                               + ((uint64_t)task->priv_stack_pages << 12) - 64;
  task->priv_ctx.core_ctx.idtctx.iret.cs     = K_cs_idx << 3;
  task->priv_ctx.core_ctx.idtctx.iret.ss     = K_ds_ss_idx << 3;
  task->priv_ctx.core_ctx.idtctx.iret.rflags = INIT_DEFAULT_RFLAGS;  // 0x202: IF=1, DF=0

  task->choose = task::ctx_choose::priv;   // 选好牌子
  task->atomic_load();                     // 单一大跳空降（不返回）
```

> **为什么走 `atomic_load()` 而不是裸 `idt_style_load(&entry_ctx)`：**
> `atomic_load()` 是 v3 唯一的「按 `choose` 装载上下文」出口，和 `kthread_init`
> 的启动路径、调度器 `sched()` 的恢复路径同源。fault 入口只是把「要装载的帧」
> 换成了 trampoline，没必要再开一条旁路。`atomic_load()` 内部对 `priv` 调
> `idt_style_load`/`fred_pctx_load`，长模式 iret 无条件弹 RSP/SS，所以
> `iret.rsp` 能真正落到 priv_stack 顶。
>
> 调用前提：当前 task 正在本核 `running`，没有别的核在并发 `kthread_common_save`
> 覆盖它的 `priv_ctx`。若将来要求更严，用 `atomic_load_from(&snapshot)` 传入
> 锁内快照（与 sched 同款），语义不变。

> raw body 里**只看不建**：不建 chunk、不 new、不做页缓存 I/O。见 §5。

### 3.2 priv shadow（priv_stack，IF=1，可抢占，可分配）

```
ummu_fault_upcall_entry(ummu_fault_ctx_t* ctx):   // 固定 trampoline
  task = current
  if (task->fault_depth++ != 0):      // 重入 guard
      panic("nested #PF in priv shadow")   // 内核 bug，不递归
  k = ctx->interval->fault(ctx)       // ← 主回调
  task->fault_depth--
  if (k is success):
      return_to_user(ctx->uctx)       // iretq；RIP=故障指令 → 重试
  else:
      kill_task(task)                 // v1 无信号
```

### 3.3 interval 主回调（典型实现）

```
KURD_t interval_fault(ummu_fault_ctx_t* ctx):
  // 1. 绑定已知（raw body 已算 in_window_off），但保险起见再校验
  if (ctx->vaddr < ctx->binding->vbase || ... out of window): return fail

  // 2. 先问 proxy 要页（只 alloc / 读页缓存 / 换入；不摸页表）
  mem_access_fault_req_t req = {
      .in_window_off = ctx->in_window_off,
      .errcode       = ctx->errcode,
      .write         = !!(ctx->flags & UMMU_PF_WRITE),
  };
  k = ctx->proxy->backing_fault(ctx->proxy, &req)
  if (k fail): return k

  // 3. 再自己映射（prot/cache 是本 interval 的，proxy 无权决定）
  ctx->out_paddr = req.out_paddr
  ctx->out_cache = req.out_cache          // 可由 interval 覆盖
  ctx->out_prot  = interval_prot_to_bit(ctx->interval)
  vm_interval iv{
      .vpn    = (ctx->vaddr & ~0xFFFull) >> 12,   // 页对齐
      .ppn    = req.out_paddr >> 12,
      .npages = 1,
      .access = { .is_kernel     = 0,
                  .is_writeable  = !!(ctx->out_prot & W),
                  .is_readable   = !!(ctx->out_prot & R),
                  .is_executable = !!(ctx->out_prot & X),
                  .is_global     = 0,
                  .cache_strategy= ctx->out_cache },
  };
  return ctx->as->enable_low_half_vm_interval(iv)
```

> 注：`vm_interval` 的真实字段是 `vpn / ppn / npages / access`（见
> `src/include/memory/memory_base.h:299`），没有 `vbase/pbase/len`；上面用页号写法。
> `enable_low_half_vm_interval` 是现有接口，要求 vbase/pbase 4K 对齐。
```

> 顺序是设计方定的：**interval 回调 → proxy 回调 → AddressSpace 映射**。
> 不允许 proxy 回调自己写 PTE；也不允许 interval 回调自己读 inode。

### 3.4 返回用户态（原子切回）

入口和返回最终应走同一个出口：**设 `choose` + `atomic_load()`**。

```
返回（目标形态）:
  task->choose = task::ctx_choose::u_ctx;   // 牌子翻到用户
  task->atomic_load();                      // u_ctx 分支 → iretq 回 CPL3
```

但 `atomic_load()` 的 `u_ctx` 分支目前是空的（`task_v3设计.md` §四 TBD），所以本轮先：

```
return_to_user(uctx):
  持 IF=0：
    校验 uctx 完整（CS.RPL==3、RSP/SS 合法、RIP 可执行）
    // 若 handler 用过 FPU：XSAVEC 用户态到 uctx / 或先懒保存
    // 同任务纵向返回：CR3 不换（AS 未变）
    // TODO: GS/FS base 还原（yield.asm 的 swapgs 仍是 TODO）
  idt_style_load(uctx)    // 单条 iretq；RIP=故障指令 → 重试；RFLAGS.IF 由用户帧恢复
```

等 `u_ctx` 分支落地后，把 `return_to_user` 收编进 `atomic_load()`，入口/返回一条路。

「原子」的定义：**整帧建好 + IF=0 校验 + 最后单条 iretq**。在此之前被时钟抢占不算破坏
（影子可恢复）；但**不得在半建好的返回帧中途开中断**。

---

## 4. Handler 契约（硬规则）

1. **路由**：只有 `CS.RPL==3` 的 #PF 进 upcall。内核态访问用户地址（`copy_from_user`）
   的缺页走异常表 fixup，**绝不**进 upcall（会重入）。
2. **fault ≠ next**：`uctx.iret.rip` 是故障指令本身；回调**不得改 RIP**，成功返回即重试。
   （与 int 227 相反：那边 RIP 指向下一条，见 `direct_syscall_abi_draft.md` §5。）
3. **重入 guard**：`task->fault_depth` 非 0 时再 #PF = 内核 bug → panic。
4. **priv_ctx 双用隔离**：raw body 先把用户现场存 `uctx`，再用 `priv_ctx` 写入口帧
   （trampoline + args + priv_stack rsp）并 `choose=priv` → `atomic_load()`；
   一旦进入影子，`priv_ctx` 就归调度器（时钟抢占会覆盖），别再回头读入口参数。
5. **FPU**：影子用 FPU 前先 `XSAVEC` 用户态到 `uctx`；`-mgeneral-regs-only` 下
   回调本不该碰 FPU，保持零 FPU。
6. **可抢占 ⇒ 并发正确**：回调运行在 IF=1，可被时钟打断；UMMU 锁要短、irq-save、
   不跨阻塞。阻塞型 fault（M4 文件 I/O）就是正常调度切换——「不换调度」只约束入口那一步。
7. **DF=0**：宪法 §3.5；`INIT_DEFAULT_RFLAGS=0x202` 已含。
8. **栈**：影子跑在 `priv_stack`（`DEFAULT_PRIVSTACK_PGS_COUNT=4` 页），
   `kthread_common_save` 会校验 rsp ∈ `[base, base+pages*4K-64]`；guard page 负责抓溢出。

---

## 5. 与 LockDiscipline §3.4.1 的关系

`Docs/LockDiscipline.md` §3.4.1 条件 5 原文：「ISR / NMI / **fault 处理体**内一律禁止分配」。
本方案给该条一个明确边界：

| 段 | 栈 | IF | 可分配 | 本文定位 |
|---|---|---|---|---|
| raw #PF body | 每 CPU `TSS.RSP0` | 0 | ❌ | fault 处理体（只保存+切换） |
| priv shadow | task `priv_stack` | 1 | ✅ | 线程上下文（建 chunk / 抓页 / I/O） |

分界线 = 一条 `iretq`。所以 `in_window_chunk` 的 `new` 发生在 priv shadow 的
`backing_fault` 里，**不在** raw body 里——合规。

---

## 6. 失败语义（v1）

- 回调返回非成功 `KURD_t` → 当前 task 进入 `dead/zombie`，由调度器回收；
- v1 无信号，所以「用户态坏地址」= 杀进程，不是 SIGSEGV；
- `backing_fault` 只返回 `KURD_t`，不决定杀不杀；杀 task 是 interval/上层策略。

---

## 7. 落地前置（不解决就别谈回调）

1. **user-save 路径**：`kthread_common_save` 目前对 `cs&3==3` 直接 panic
   （`src/scheduler/kthread_interfaces.cpp:106-108`）；影子被时钟抢占前必须补齐。
2. **`choose` 归属**：`kthread_common_save` 只 copy `priv_ctx`，未写 `choose`；
   换影子前后谁立 `choose=priv` 要明确。
3. **priv_stack 公式**：`base + (pages<<12) - 64`（已修 `task_v3设计.md` §五）。
4. **`ummu_fault_upcall_entry` trampoline**：固定内核函数；raw body 把
   `priv_ctx.core_ctx.idtctx.iret.rip` 指向它，`choose=priv`，再 `atomic_load()`。
5. **`ummu_interval_t::fault` / `mem_access_proxy_t::backing_fault` 字段**
   （`ummu/proxy.h` 下一版加）。
6. **`task::pf_ctx` 字段 + `fault_depth`**：在途 #PF 的 `fault_ctx` 必须挂 task，
   不能放 RSP0 栈局部（见 §3.1 的被踩风险）；单槽由 `fault_depth==0` 保证。
7. **proxy 来自全局固定槽池**：`mem_access_proxy_t` 由 `proxy_pool_t` 分配
   （`ummu/proxy_pool.h`，位图 + 空闲链 + generation + used-list），不走逐个 `new`；
   `fault_ctx.proxy` 指向池槽。

---

## 8. 待拍板

1. `backing_fault` 返回 `EAGAIN`（需阻塞）时，是回调内部睡，还是返回给 trampoline 决定？
   （建议：回调内部用现有 `block_if_equal` 睡，trampoline 只负责 fail→kill。）
2. `out_cache` 是 backing 建议、interval 覆盖，还是只由 interval 决定？
   （建议：interval 决定，backing 的 `out_cache` 仅作默认。）
3. 设备（BAR）区间是否挂 `fault`？建议 **nullptr**：设备页必须 eager 映射，
   缺页即 bug（不属于可分配路径）。
4. `fault_depth` 放 `task` 还是 per-CPU？（建议：per-task，因为影子是 task 的竖直延伸。）
5. GS/FS base 的返回还原，放本轮还是推后？（当前 `idt_style_load` 无 swapgs。）
