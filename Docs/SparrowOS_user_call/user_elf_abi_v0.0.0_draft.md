# v0.0.0 用户程序 ELF ABI 与加载约束草案（严格型）

> 草案 — 2026-12-07
> **这是 draft，不是契约。** 未过编译 / 未过测试 / 未冷却，随时可被设计方一句话覆盖。
> 决策上下文在 git log；本文件只写 v0.0.0 用户 ELF 的 ABI 与加载实现约束。
>
> 关联：
> - `Docs/SparrowOS_user_call/uabi_versioning_draft.md`（版本/代际）
> - `Docs/SparrowOS_user_call/user_program_profile_v0.0_draft.md`（用户程序构建约束）
> - `Docs/SparrowOS_user_call/user_process_exit_reap_draft.md`（exit/reap 实现标准）
> - `Docs/SparrowOS_user_call/mmap_munmap_exit_v0.0.0_draft.md`（v0.0.0 的三个调用）
> - `Docs/SparrowOS_user_call/direct_syscall_abi_draft.md`（rax 编码 / class）
> - `Docs/Sched/task_v3设计.md`（task / u_ctx / priv_stack）
> - `src/include/init/initramfs_lookup.h`、`src/include/initramfs/fs_format.h`

---

## 0. 定位与范围

v0.0.0 的用户程序来源**只有一种**：打包在 `initramfs.img` 里的静态 ELF。
启动方式**只有一种**：kshell 单行命令新建 PCB + `task*`，跑起来，kshell 主线程
高精度睡眠指定时间后观察、收尸。

本文定两件事：

1. **严格 ELF ABI**：v0.0.0 用户 ELF 必须满足的段属性；
2. **加载实现约束**：从 initramfs 取文件 → 解包到 4K 对齐基址 → 原地建立映射
   （`ummu_interval_t` + 文件 proxy + 匿名 proxy）→ 建 task → 观察 → 收尸。

> v0.0.0 **没有 `read`/`write`**：用户程序不能打印，观测全部由内核侧写
> `kshell_log` / `kglog`。

---

## 1. 严格 ELF ABI（v0.0.0）

### 1.1 四条硬约束（每个 `PT_LOAD`）

```
Offset   % 4096 == 0
VirtAddr % 4096 == 0
FileSiz  % 4096 == 0
MemSiz   % 4096 == 0
MemSiz  >= FileSiz
```

这四条不是「建议」，是加载器的接受条件；不满足 → `-ENOEXEC`。

**为什么**：`FileSiz` 页对齐 + `MemSiz >= FileSiz` 让每个段天然切成
「整数个文件页 + 整数个匿名页」，**没有段尾混合页**——文件 proxy 和匿名 proxy
的分界（`p_vaddr + p_filesz`）正好落在页边界。这是 v0.0.0 能只靠
`ummu_interval_t` + proxy 切分来加载的前提。

### 1.2 其余校验

| 项 | 规则 |
|---|---|
| `e_type` | `ET_EXEC`（static，无 PIE） |
| `e_machine` | `EM_X86_64` |
| `PT_INTERP` | **禁止**（v0.0.0 无动态加载器） |
| `p_align` | `0x1000`（或 ≥ 4K 的 2 的幂；放置时直接信 `p_vaddr`） |
| `p_offset + p_fileSiz` | ≤ 文件大小（不信文件） |
| `p_vaddr + p_memsz` | 用户低半区、无 64 位溢出 |
| `p_memsz` | 必须 > 0（空段拒绝） |
| LOAD 区间 | 两两不重叠（按 vaddr 排序后 `prev_end <= next_vaddr`） |
| `e_entry` | 落在某个可执行 LOAD 的 `[vaddr, vaddr+memsz)` 内 |
| `e_phoff/e_phnum` | 合理、在文件内；未知 phdr 类型忽略（PT_NOTE 可忽略） |
| `p_flags` | `PF_R/W/X`；建议拒绝 `W+X`（W^X），至少记录 |
| 装载后权限 | `PF_X` → 可执行；`PF_W` → 可写；否则只读；U/S=1 |

> 加载器**运行期再校验一遍**：文件不可信。构建期校验（链接脚本/`readelf`）只是
> 提前发现问题，不替代运行期校验。

---

## 2. 加载模型：initramfs → 4K 对齐镜像 → 原地映射

### 2.1 取文件

- 命令参数是 **initramfs 内的绝对路径**（如 `/tests/uhello`）；
- `initramfs_lookup((const initramfs_header*)PHYACC_VA(g_initramfs_pa), path, &size)`
  返回文件数据基址（与 `hdr` 同地址空间）；
- `initramfs.img` 是扁平三段式（header / metadata / data），无压缩。

### 2.2 解包到 4K 对齐基址

initramfs 数据段基址不保证与 ELF 的 `p_offset` 同模 4K，所以**不能直接原地映射
initramfs 里的字节**。先拷贝到一个 4K 对齐的内核缓冲：

```
image_pages = ceil(size / 4K)
image       = __wrapped_pgs_valloc(&kurd, image_pages, page_state_t::user_file, 12, name)
memcpy(image, src, size)          // 字节拷贝；image 4K 对齐
```

- `image` 是 **每个进程私有**的解包镜像；v0.0.0 不做页缓存/共享；
- `image` 的物理页会作为文件 proxy 的背衬，**原地映射**进用户 VA（不再二次拷贝）；
- `image` 在进程回收时释放。

### 2.3 逐 `PT_LOAD` 建立 interval + 切 proxy

```
for each PT_LOAD ph:
    validate_strict(ph)                       // §1
    iv = interval_create(ph.p_vaddr, ph.p_memsz, prot(ph))

    if ph.p_filesz > 0:
        fp = proxy_blob_create(image, ph.p_offset, ph.p_filesz)  // 指向文件数据
        interval_bind(iv, ph.p_vaddr, fp)                        // 前段：文件

    if ph.p_memsz > ph.p_filesz:
        ap = proxy_anon_create(ph.p_memsz - ph.p_filesz)         // 后段：匿名零页
        interval_bind(iv, ph.p_vaddr + ph.p_filesz, ap)

    process_vm_table_insert(vm, iv)           // 拒绝重叠
```

三种情形：

| `FileSiz` | `MemSiz` | 绑定 |
|---|---|---|
| `> 0` | `== FileSiz` | 只有文件 proxy |
| `> 0` | `> FileSiz` | 文件 proxy + 匿名 proxy（**常见**） |
| `== 0` | `> 0` | 只有匿名 proxy（纯 bss） |

> 设计方原话「至少两个 proxy」对应最常见情形；纯 bss / 纯文件段自然退化为一个。

### 2.4 映射

- 文件 proxy 的每一页：`paddr = vaddr_to_paddr(image + p_offset + i*4K)`，
  以段的 `prot` 映射进用户 VA（U/S=1，cache WB）；
- 匿名 proxy 的每一页：FPA 分配零页，清零，再映射；
- 映射入口：`AddressSpace::enable_low_half_vm_interval`（`vpn/ppn/npages/access`）；
- 每页独立映射（文件页与匿名页物理上不连续）。

### 2.5 用户栈与入口

- 用户栈：v0.0.0 最小化，分配 4 页 RW 零页（可带 guard 页）；
- 初始 `RSP` = 栈顶 - 16（16 字节对齐）；v0.0.0 不强制 `argc/argv/auxv`，
  `_start` 不依赖参数（见 `user_program_profile_v0.0_draft.md`）；
- `RIP = e_entry`；`CS/SS` = ring3；`RFLAGS = IF=1 | DF=0`；FS/GS base = 0（无 TLS）；
- `u_ctx_t` 填好 `as / entry / rsp / xcr0_mask / cr4_mask`（FPU 不开，mask=0）。

---

## 3. 对象与职责

| 对象 | 职责 |
|---|---|
| `pcb_t` | v0.0.0 最小 PCB：pid、`AddressSpace*`、`process_vm_table*`、`task*`、`image`、退出码 |
| `process_vm_table` | 每个 `PT_LOAD` 一个 `ummu_interval_t`，按 vaddr 不重叠 |
| `ummu_interval_t` | `[p_vaddr, p_vaddr+p_memsz)`；bindings 指向文件/匿名 proxy；需带 `prot` |
| `mem_access_proxy_t` | v0.0.0 两种：**blob proxy**（指向 `image + p_offset`）与 **anon proxy** |
| `AddressSpace` | 写 PTE、TLB；loader 只调它的映射/取消映射接口 |
| `task` / `u_ctx_t` | 用户执行流；v0.0.0 单进程单线程，绑定当前处理器 |

### 3.1 blob proxy

v0.0.0 不接 VFS，因此文件 proxy 是「**blob proxy**」：

- 背衬 = 解包镜像的一段 `[image + p_offset, +p_filesz)`；
- 不经过 inode/page cache；`source_inode = nullptr`；
- 需要一个 raw base（`image`）与 `in_inode_base = p_offset`；
- `in_window_chunk.real_address` 直接记对应物理页 paddr；
- 进程回收时释放整个 `image`。

> `ummu_draft.h` 的 `mem_access_proxy_t` 目前只有 `source_inode` 占位；v0.0.0 落地时
> 加一个 blob 背衬（`blob_base` 或伪 inode），不要为它硬造 VFS。

---

## 4. kshell 单行命令与实验流程

### 4.1 命令

```
uexec <initramfs_abs_path> <sleep_us>
```

例：

```
uexec /tests/uhello 200000      # 跑 200ms 后观察/收尸
```

- `<initramfs_abs_path>`：必须以 `/` 开头；`initramfs_lookup` 查不到 → 命令报错；
- `<sleep_us>`：kshell 主线程 `kthread_sleep_hres(sleep_us)`（现有高精度睡眠调用）；
- v0.0.0 **只有 kshell 这一条启动路径**，不暴露 `process_spawn` / `execve`。

### 4.2 流程

```
uexec(path, sleep_us):
  1. src = initramfs_lookup(path, &size);  失败 → 报错返回
  2. image = unpack_to_4k_aligned(src, size)
  3. validate_strict_elf(image, size)      失败 → 释放 image，报错返回
  4. pcb = pcb_create()
  5. for each PT_LOAD: interval + proxy 切分 → process_vm_table
  6. map_intervals(pcb->as, pcb->vm)       // enable_low_half_vm_interval，逐页
  7. setup_user_stack(pcb)
  8. t = user_task_create(pcb, e_entry(image), stack_top)
     task_launch(t, current_processor)     // 现有发布接口；v0.0.0 绑当前核
  9. kthread_sleep_hres(sleep_us)
 10. observe(pcb)                          // 见 §5
 11. code = zombie_observe(tid, &zr)
     if (zr == ZOMBIE_ALIVE) { dump_running(pcb); kill_task(t); }
     else if (zr == ZOMBIE_DEAD) { pcb->exit_code = code; }
 12. reap(pcb)                             // 读退出码、拆 AS、释放 image/匿名页、销毁 task
```

### 4.3 收尸

- `zombie_observe(tid, &zr)` 是现有 zombie 观测接口：
  - `ZOMBIE_DEAD`：返回值为 `priv_ctx.rdi`（即 `exit` 写入的退出码）；
  - `ZOMBIE_ALIVE`：任务还在跑，返回 `INVALID_TID`；
  - `ZOMBIE_TID_NOT_FOUND`：tid 不存在。
- 若睡眠结束时 `ZOMBIE_ALIVE`：先 dump 现场，再强制该 task 退出/置 dead，然后回收；
- `exit` 的实现必须把退出码写进 `priv_ctx.rdi`，与 `zombie_observe` 的约定对齐；
- **回收由 `release_user_process(tid)` 完成**（见 `user_process_exit_reap_draft.md`）；
  `exit` 不释放 AS/页表/内核栈，这些在任务离核后由收尸者统一释放；
- 回收必须归还：用户 VA 的 PTE、匿名页、blob image、`process_vm_table`、
  `AddressSpace`、`priv_stack`、`task`；
- 记录回收前后的空闲页计数。

---

## 5. 观测通道（没有 read/write）

v0.0.0 的观测**全部在内核侧**，写入 `kshell_log` / `kglog`：

| 时机 | 记录 |
|---|---|
| 加载 | path、文件大小、image 基址、每个 `PT_LOAD` 的 `vaddr/off/filesz/memsz/flags`、proxy 切分、每页 paddr |
| 运行 | 每次 `mmap/munmap/exit` 的 class/args/返回；页计数变化 |
| 睡眠结束 | task 状态（running/zombie）、VMA/interval 摘要、匿名页与 blob 页内容（hex dump） |
| 收尸 | 退出码（`zombie_observe` 返回 `priv_ctx.rdi`）、各页释放情况、空闲页计数 before/after |

**用户程序怎么“输出”**：

1. **退出码**：`exit(status)`，低 8 位由 reaper 记录（例如 checksum、测试编号）；
2. **内存内容**：程序把结果写进 `mmap` 得到的匿名页（或 RW 数据段），内核在
   §5 的 dump 阶段用 `PHYACC_VA(paddr)` 读出来打印；
3. **不要**尝试 `read/write`——v0.0.0 没有它们。

> 为了让 dump 有东西可看，测试程序应在退出前/自旋中把已知 pattern 写进匿名页。
> 若程序立即 `exit`，内核在回收前 dump；若程序自旋，kshell 睡眠结束后 dump。

---

## 6. 验收判据

### 6.1 严格 ABI 拒绝用例

构造若干坏 ELF，确认加载器返回 `-ENOEXEC` 而不是崩溃/加载：

- `Offset/VirtAddr/FileSiz/MemSiz` 任一非 4K 对齐；
- `MemSiz < FileSiz`；
- `PT_INTERP` 存在；
- LOAD 区间重叠；
- `e_entry` 不在可执行段；
- `p_offset + p_filesz` 越界。

### 6.2 正常用例

一个 v0.0.0 测试程序（freestanding C++，见 user profile）应完成：

```
mmap(3*4K, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0)
  → 内核日志记录返回地址、3 个零页 paddr
写 pattern 到该区域
读回校验
munmap(同范围)
exit(7)
```

通过判据：

- ELF 段被正确切分：文件 proxy + 匿名 proxy 的 vaddr/paddr 日志符合预期；
- `.bss`（匿名 proxy）读出全 0；
- 文件段内容与 image 一致（内核 dump 对比）；
- `mmap` 返回后匿名页已分配且为零；
- `munmap` 后匿名页归还，页计数回落；
- `exit(7)` 被 reaper 记录，task/AS/image/页全部回收，无泄漏；
- 日志落在 `kshell_log` / `kglog`，可用 kshell 命令回看。

---

## 7. 落地前置 / 风险

1. **用户 `u_ctx` 加载路径**：`task::atomic_load()` 的 `u_ctx` 分支目前是 TBD；
   v0.0.0 必须先能把用户上下文真正 `iretq` 进去并返回（task_v3 §四）。
2. **用户 #PF 未实现**：v0.0.0 是 eager 映射，程序**不得访问未映射地址**；
   否则行为未定义（当前会落到内核 #PF 分支）。
3. **UMMU 未接线**：`process_vm_table` / `ummu_interval_t` / proxy 目前是草案；
   v0.0.0 加载器需要它们先能插入/绑定/映射。若先走 `AddressSpace` 直映，则
   “interval + proxy 切分”这条设计暂时只体现在日志里，后续再补实体。
4. **interval 需要 `prot`**：当前 `ummu_interval_t` 草案没有 `prot` 字段；加载器
   需要按段权限映射（`mprotect` 后续也要）。落地前补。
5. **blob proxy**：`mem_access_proxy_t` 目前只有 `source_inode` 占位；需要 blob 背衬。
6. **严格 ABI 的链接脚本 pad**：用户程序要让每个 `PT_LOAD` 的 `FileSiz` 是 4K
   倍数（见 `user_program_profile_v0.0_draft.md` §3.1 的已知摩擦）。
7. **kshell 命令注册**：新增 `uexec` 子命令，参考 `src/scheduler/sched_kshell_commands.cpp`
   的现有 kthread 测试命令（`creat_kthread` / `kthread_sleep_hres` / `zombie_observe`）。

---

## 8. 待拍板

1. `sleep_us` 单位用微秒还是毫秒？（建议微秒，直接喂 `kthread_sleep_hres`。）
2. 观测点：程序「立即 exit」由 exit 路径 dump，还是强制「自旋到 kshell 睡眠结束」再 dump？
3. dump 范围：全部匿名页，还是只 dump 最大的匿名映射前 N 字节？
4. blob proxy 的表示：加 `blob_base` 字段，还是造一个最小伪 inode？
5. 用户栈是否带 guard 页、初始栈是否放 `argc/argv/auxv`（v0.0.0 可省）。
6. `p_flags` 的 `W+X` 是拒绝还是只告警。
