# Linux 7.3.5 静态 ELF 装载源码研究（SparrowOS 参考草案）

> 草案 — 2026-12-05
> 性质：**源码考古 / 参考笔记**，不是契约。源码版本
> `/mnt/huge_data/custom-kernel/linux-vfio/src/linux-7.3.5/`（Makefile `VERSION=7 PATCHLEVEL=3 SUBLEVEL=5`）。
> 目标：只研究「无 `PT_INTERP` 的静态链接 ELF（`ET_EXEC`，以及 `ET_DYN` static-PIE）」怎么被装载，
> 为 SparrowOS 的 `user_exec_once` / `process_spawn` 提供可照抄与不可照抄的清单。
>
> 关联：`Docs/SparrowOS_user_call/spawn_thread_process_draft.md` §4.3 / §5、
> `Docs/SparrowOS_user_call/spawn_thread_process_draft.md` §4（初始栈与 auxv）。

---

## 0. 结论（先看这五条）

1. **静态 = 没有 `PT_INTERP`**。内核不显式判断「static」；`interpreter == NULL` 就走
   `elf_entry = e_entry`、`AT_BASE = 0`。`ET_EXEC` 与 `ET_DYN`（static PIE）都允许。
2. **`ET_EXEC` 的 `load_bias = 0`**：段直接落在 `p_vaddr`。第一个 `PT_LOAD` 用
   `MAP_FIXED_NOREPLACE` 防撞，后续段用 `MAP_FIXED`。
3. **`elf_map` 有一个必须照抄的偏移修正**：
   `off = p_offset - (p_vaddr & (PAGE_SIZE-1))`。
   很多「按段表 p_vaddr 起、p_filesz 拷贝」的简化实现会漏掉它，遇到非页对齐段就错位。
4. **`p_memsz > p_filesz` 的余量不是「拷贝零」**：`padzero()` 只清最后一页的尾巴，
   其余用 `vm_brk_flags()` 建**匿名零页**（惰性）。纯 bss 段（`p_filesz == 0`）直接走匿名映射。
5. **Linux 在装载段之前就 `begin_new_exec()` 切了 mm**（`binfmt_elf.c:1010`），
   之后失败只能力杀进程。SparrowOS 的原子创建应把顺序反过来：**影子 AS 里全部装好，再提交**。
   这是 SparrowOS 相对 Linux 的改进点，不是照抄点。

---

## 1. 调用链总览

```
sys_execve (fs/exec.c:2035)
  └─ do_execveat_common (fs/exec.c:1900)
       ├─ alloc_bprm (fs/exec.c:1513)
       │    ├─ do_open_execat()
       │    └─ bprm_mm_init (fs/exec.c:258)
       │         └─ create_init_stack_vma (mm/vma_exec.c:112)   ← 新 mm 里的临时栈
       ├─ count(argv/envp) + bprm_stack_limits (fs/exec.c:403)
       ├─ copy_strings (fs/exec.c:453)          ← 把 argv/envp 字符串拷进新 mm 的栈
       └─ bprm_execve (fs/exec.c:1846)
            └─ exec_binprm (fs/exec.c:1797)
                 └─ search_binary_handler (fs/exec.c:1763)
                      ├─ prepare_binprm (fs/exec.c:1716)  ← 读 256B 头到 bprm->buf
                      └─ elf_format.load_binary = load_elf_binary (fs/binfmt_elf.c:829)
                           ├─ 校验 + load_elf_phdrs (fs/binfmt_elf.c:517)
                           ├─ begin_new_exec (fs/exec.c:1136)   ← 不可回退点
                           │    └─ exec_mmap (fs/exec.c:843)    ← 切 current->mm / CR3
                           ├─ setup_arg_pages (fs/exec.c:603)   ← 临时栈下移 + 扩展
                           ├─ PT_LOAD 循环 → elf_load/elf_map (fs/binfmt_elf.c:1188/368)
                           ├─ brk 设定
                           ├─ create_elf_tables (fs/binfmt_elf.c:165)  ← argc/argv/envp/auxv
                           └─ START_THREAD → start_thread (arch/x86/kernel/process_64.c:582)
```

`struct linux_binprm` 在 `include/linux/binfmts.h:28`。核心字段：

```c
struct linux_binprm {
    struct vm_area_struct *vma;   // 新 mm 里的临时栈 VMA
    struct mm_struct *mm;         // 影子地址空间
    struct mm_struct *old_mm;     // 被替换的地址空间
    unsigned long p;              // 栈顶游标（字符串从这里向下长）
    struct file *file;            // 可执行文件
    int argc, envc;
    const char *filename;
    unsigned long exec;           // argv[0]/文件名在栈上的地址（AT_EXECFN）
    struct rlimit rlim_stack;
    char buf[BINPRM_BUF_SIZE];    // 前 256B，用于识别 binfmt
} __randomize_layout;
```

---

## 2. 阶段 A：准备（旧 mm 还活着）

### 2.1 `alloc_bprm` + `bprm_mm_init`

- `do_open_execat()` 打开可执行文件，做 `MAY_EXEC` / noexec 挂载检查。
- `bprm_mm_init()` 调 `mm_alloc()` 建**新的空 mm**，并 `create_init_stack_vma()`
  在 `STACK_TOP_MAX` 放一个**临时栈 VMA**（只有一页，`VMA_STACK_INCOMPLETE_SETUP`）。
- 此时新 mm 里只有这一页栈，**没有任何 ELF 段**。旧 mm 仍是 `current->mm`。

### 2.2 argv/envp 拷贝

- `bprm_stack_limits()`：限制 `argv+envp` 字符串总量（`_STK_LIM*3/4`、`rlim_stack/4`、
  至少 `ARG_MAX`，再扣掉指针数组大小）。
- `count()` 数 argv/envp 个数（`MAX_ARG_STRINGS`）。
- `copy_strings()`：从**旧进程内存**读字符串，写进**新 mm 的临时栈**，从高地址向下长。
  - 用 `get_arg_page()` → `get_user_pages_remote(mm, pos, ...)` 按需分配目标页；
  - `strnlen_user(str, MAX_ARG_STRLEN)` 限长；
  - 逐页 `copy_from_user`；
  - `bprm->p` 随之下移；`bprm->exec` 记录文件名串地址。
- **关键设计点**：这一步发生在旧 mm 仍有效时，所以「读旧进程的 argv 指针」是安全的。
  SparrowOS 的 spawn 也必须在 commit 前把父进程的用户指针全部 copy-in（对应 spawn draft §5.2）。

### 2.3 `prepare_binprm`

- `kernel_read(bprm->file, bprm->buf, BINPRM_BUF_SIZE=256, 0)`。
- 只读前 256B，供 `search_binary_handler` 识别格式；ELF 头 64B 足够。

---

## 3. 阶段 B：提交（Linux 的分界线）

### 3.1 `begin_new_exec`（`fs/exec.c:1136`）

这是「不可回退点」。它做的是**替换当前进程**，不是新建进程：

- `de_thread()`：把多线程进程收敛成单线程（exec 语义）；
- `unshare_files()` / `do_close_on_exec()`：fd 表私有化 + O_CLOEXEC；
- `exec_mmap()`：把 `current->mm` 换成 `bprm->mm`，`activate_mm()` 切 CR3；
- 清 personality、flush 线程、信号、creds、comm 等；
- 之后 `point_of_no_return = true`，任何失败 → 进程被信号杀死，**不返回 errno**。

### 3.2 `exec_mmap`（`fs/exec.c:843`）

- `old_mm = current->mm`；
- `tsk->mm = tsk->active_mm = bprm->mm`；
- `activate_mm(old, new)` → 切 CR3；
- 旧 mm 交给 `setup_new_exec()` 在锁外释放。

### 3.3 对 SparrowOS 的意义

Linux 的顺序是：

```
建影子 mm → 拷 argv/envp → begin_new_exec（切 mm）→ 映射 ELF 段 → 建栈表 → start_thread
```

**切 mm 发生在映射 ELF 段之前**，所以 ELF 段映射失败时已经没有退路。

SparrowOS 的 `process_spawn` / `user_exec_once` 应改成：

```
建影子 AS → 映射/拷贝 ELF 段 → 建 bss → 建栈 + auxv → 建 task/帧
→ 提交（分配 pid、挂池、ready、首次运行时才装 CR3）
```

这正是 spawn draft §5 的两阶段提交。**Linux 的装载步骤可以照抄，提交点不要照抄。**

---

## 4. 阶段 C：静态 ELF 装载（`load_elf_binary`）

### 4.1 入口校验（`fs/binfmt_elf.c:856`）

```c
if (memcmp(elf_ex->e_ident, ELFMAG, SELFMAG) != 0) goto out;   // \x7fELF
if (elf_ex->e_type != ET_EXEC && elf_ex->e_type != ET_DYN) goto out;
if (!elf_check_arch(elf_ex)) goto out;                          // x86-64: e_machine == EM_X86_64
if (elf_check_fdpic(elf_ex)) goto out;
if (!can_mmap_file(bprm->file)) goto out;                       // 非常规文件/noexec
```

注意 Linux 这里**没有显式检查 `EI_CLASS` / `EI_DATA`**；它靠 `e_machine` +
`e_phentsize == sizeof(Elf64_Phdr)` 间接挡住 32 位。SparrowOS 建议**显式检查**
`EI_CLASS == ELFCLASS64`、`EI_DATA == ELFDATA2LSB`、`EI_VERSION == EV_CURRENT`，
早失败优于诡异 #PF。

### 4.2 读程序头（`load_elf_phdrs`，`fs/binfmt_elf.c:517`）

```c
if (elf_ex->e_phentsize != sizeof(struct elf_phdr)) fail;
size = sizeof(struct elf_phdr) * elf_ex->e_phnum;
if (size == 0 || size > 65536) fail;          // 上限 64KB
kmalloc(size); kernel_read(file, phdrs, size, e_phoff);
```

- `e_phnum` 是 16 位，最大 65535；Linux 用 64KB 上限兜住。
- `elf_read()` 要求**读满**，否则 `-EIO`。
- SparrowOS 可直接从 initramfs 的扁平表里取，不必走 VFS；但校验逻辑一样。

### 4.3 `PT_GNU_STACK`（`fs/binfmt_elf.c:993`）

- `PF_X` → 可执行栈；否则不可执行栈。
- 只影响栈的 `PROT_EXEC`，不影响装载本身。SparrowOS v1 建议**永远不可执行栈**，
  忽略 `PT_GNU_STACK` 的 `PF_X`（更安全），但要记录。

### 4.4 `PT_INTERP`：静态路径直接跳过

- 有 `PT_INTERP` → 读解释器路径、`open_exec`、读解释器 ELF 头、装载解释器；
- **没有 `PT_INTERP` → `interpreter == NULL`**，后面 `elf_entry = e_entry`、`AT_BASE = 0`。
- 静态二进制不需要动态链接器；SparrowOS v1 只支持这条路径。
- `load_elf_interp()`（`fs/binfmt_elf.c:642`）可以完全不看。

### 4.5 `PT_LOAD` 循环（`fs/binfmt_elf.c:1048`）

对每个 `PT_LOAD`：

```c
elf_prot  = make_prot(p_flags, ...);   // PF_R/W/X → PROT_*
elf_flags = MAP_PRIVATE;
vaddr     = p_vaddr;

if (!first_pt_load) {
    elf_flags |= MAP_FIXED;            // 后续段：直接落到指定地址
} else if (e_type == ET_EXEC) {
    elf_flags |= MAP_FIXED_NOREPLACE;  // 第一段：撞了要报错
} else { /* ET_DYN: 计算 load_bias，见下 */ }

error = elf_load(file, load_bias + vaddr, phdr, prot, flags, total_size);
```

#### `ET_EXEC`（经典静态）

- `load_bias = 0`，段地址就是 `p_vaddr`。
- 第一段 `MAP_FIXED_NOREPLACE`：如果目标地址已被占（正常不会，新 mm 只有临时栈），
  返回 `-EEXIST`，打印一行 `Uhuuh, elf segment ...`（`fs/binfmt_elf.c:399`）。
- 后续段 `MAP_FIXED`：允许覆盖，因为同一页可能同时属于 RX/RW 段（段重叠是合法的）。

#### `ET_DYN`（static PIE）

- `interpreter == NULL` 时走「loader」分支：`load_bias = 0`（交给 mmap 选地址），
  除非 `maximum_alignment()` 要求大对齐，才先试映射一次拿到地址、再 `munmap`、
  按对齐调整、后续用 `MAP_FIXED_NOREPLACE`。
- `total_mapping_size()` 先算整个 PT_LOAD 覆盖范围，`elf_map(..., total_size)` 一次性
  映射整段，再把尾部 `munmap`，避免 ASLR 选到与其它段重叠的位置。
- 最后 `load_bias = ELF_PAGESTART(load_bias - vaddr)`，让后续段偏移正确。
- **static PIE 的 `brk` 会被搬到 `ELF_ET_DYN_BASE`**（`fs/binfmt_elf.c:1329`），
  避免和 mmap 区撞车。

> SparrowOS M0 建议**只支持 `ET_EXEC`**。static PIE 需要处理 load_bias、对齐、
> 自重定位（glibc 的 `_dl_relocate_static_pie`），是独立一笔。musl `-static`
> 默认就是 `ET_EXEC`，够用。

### 4.6 `elf_map`：必须照抄的 offset 修正（`fs/binfmt_elf.c:368`）

```c
unsigned long size = p_filesz + (p_vaddr & (ELF_MIN_ALIGN-1));
unsigned long off  = p_offset - (p_vaddr & (ELF_MIN_ALIGN-1));
addr = page_align(addr);
size = page_align(size);

if (!size) return addr;                  // 纯 bss 段，p_filesz==0 合法

if (total_size) {                        // 仅 ET_DYN
    map_addr = vm_mmap(file, addr, page_align(total_size), prot, type, off);
    vm_munmap(map_addr + size, total_size - size);   // 去掉尾部
} else {
    map_addr = vm_mmap(file, addr, size, prot, type, off);
}
```

**为什么要有 `off` 修正**：ELF 允许 `p_vaddr` 不是页对齐，但 `mmap` 的文件偏移必须页对齐。
如果 `p_vaddr` 页内偏移是 `x`，那么目标页起始对应文件里的 `p_offset - x`。
漏掉它，段内容整体错位 `x` 字节。

**校验**：若 `p_offset < x`，`off` 下溢 → 必须 `-ENOEXEC`。链接器正常会保证
`p_vaddr % p_align == p_offset % p_align`，但内核不能信文件。

### 4.7 `elf_load`：bss 与余量（`fs/binfmt_elf.c:412`）

```c
if (p_filesz) {
    map_addr = elf_map(...);             // 映射 p_filesz（按页向上取整）
    if (p_memsz > p_filesz) {
        zero_start = map_addr + (p_vaddr & (PAGE-1)) + p_filesz;
        zero_end   = map_addr + (p_vaddr & (PAGE-1)) + p_memsz;
        padzero(zero_start);             // 只清最后一页里 p_filesz 之后的尾巴
    }
} else {
    map_addr = zero_start = page_align(addr);
    zero_end = zero_start + (p_vaddr & (PAGE-1)) + p_memsz;
}

if (p_memsz > p_filesz) {
    zero_start = page_align(zero_start);
    zero_end   = page_align(zero_end);
    vm_brk_flags(zero_start, zero_end - zero_start, prot & PROT_EXEC);
}
```

- `padzero()`（`fs/binfmt_elf.c:127`）用 `clear_user` 清掉 `p_filesz` 到页尾的残字节。
- 剩下的整页 bss 用 `vm_brk_flags()` 建**匿名零页**；不是 `memset`。
- `p_filesz == 0` 的纯 bss 段：不读文件，直接匿名映射。
- `p_filesz > p_memsz` 是非法 ELF，后面 `load_elf_binary:1229` 会 `-EINVAL`。
- SparrowOS 若 M0 直接从 initramfs 内存拷贝（不走文件 mmap），等价做法是：
  分配匿名页 → 拷 `p_filesz` → 余量清零（可惰性）→ 按 `prot` 建 PTE。

### 4.8 地址与溢出校验（`fs/binfmt_elf.c:1216`）

```c
if (BAD_ADDR(p_vaddr) || p_filesz > p_memsz ||
    p_memsz > TASK_SIZE || TASK_SIZE - p_memsz < p_vaddr)
    return -EINVAL;
```

`BAD_ADDR(x)` 是 `x >= TASK_SIZE`。这段防止段越界/回绕。SparrowOS 必须照抄等价检查，
且用自己的 user 区上限（LA57 时注意）。

### 4.9 entry / AT_PHDR / brk

```c
e_entry    = elf_ex->e_entry + load_bias;   // 静态：load_bias=0
elf_entry  = e_entry;                       // 无 interpreter
phdr_addr += load_bias;                     // 见下
elf_brk   += load_bias;
mm->start_brk = mm->brk = page_align(elf_brk);
```

`phdr_addr` 的计算（`fs/binfmt_elf.c:1207`）：

```c
if (p_offset <= e_phoff && e_phoff < p_offset + p_filesz)
    phdr_addr = e_phoff - p_offset + p_vaddr;
```

即：找到包含程序头表的那个 `PT_LOAD`，换算成运行时地址。正常静态 ELF 的第一个 RX 段
就覆盖 ELF 头 + 程序头，所以 `AT_PHDR` 有效。若没有段覆盖，`phdr_addr = 0`，
用户态不能依赖 `AT_PHDR`。

`elf_brk = max(p_vaddr + p_memsz)`，页对齐后作为初始 `brk`。ASLR 打开时 Linux 可能
再加一页间隙并 `arch_randomize_brk()`；SparrowOS v1 固定即可。

### 4.10 `create_elf_tables`：栈布局（`fs/binfmt_elf.c:165`）

在 `bprm->p`（字符串区最低地址）之下构建：

```
高地址
  [argv/envp 字符串]            ← copy_strings 从旧进程拷来，向下长
  [AT_PLATFORM 字符串]          ← 可选
  [16 字节 AT_RANDOM]
  [auxv 数组]                   ← AT_NULL 结尾
  [envp 指针..., NULL]
  [argv 指针..., NULL]
  [argc]
低地址  ← 初始 RSP
```

细节：

- `sp = p - ei_index`（auxv 占的字节数），
  `items = (argc+1) + (envc+1) + 1`（argc + argv 指针 + NULL + envp 指针 + NULL + argc），
  `bprm->p = (sp - items) & ~15` → **16 字节对齐**；
- 依次写 `argc`、`argv[]`、`NULL`、`envp[]`、`NULL`、`auxv[]`；
- `mm->arg_start/arg_end/env_start/env_end` 记录下来。

**必须提供的 auxv**（静态 musl/glibc 启动会读）：

| key | 值 |
|---|---|
| `AT_PAGESZ` | 4096 |
| `AT_PHDR` | 程序头表运行时地址 |
| `AT_PHENT` | `sizeof(Elf64_Phdr)` = 56 |
| `AT_PHNUM` | `e_phnum` |
| `AT_ENTRY` | `e_entry`（主程序入口，不是解释器） |
| `AT_BASE` | 0（静态） |
| `AT_RANDOM` | 16 字节随机（栈保护种子） |
| `AT_UID/EUID/GID/EGID` | 0（v1 单用户） |
| `AT_SECURE` | 0 |
| `AT_EXECFN` | 文件名串地址 |
| `AT_HWCAP` | CPUID 能力（至少给 0 或真实值） |
| `AT_CLKTCK` | 100 |
| `AT_PLATFORM` | "x86_64"（可选但建议） |
| `AT_NULL` | 0，结尾 |

> musl 静态启动主要要 `AT_PAGESZ / AT_PHDR / AT_PHENT / AT_PHNUM / AT_ENTRY / AT_RANDOM /
> AT_UID / AT_EUID / AT_GID / AT_EGID / AT_SECURE / AT_EXECFN`。`AT_HWCAP` 给 0 也能跑，
> 但某些 libc 的 memcpy 选择会退化为保守路径；建议至少填 CPUID 基础位。

### 4.11 `start_thread`（`arch/x86/kernel/process_64.c:582`）

```c
start_thread_common(regs, new_ip, new_sp, __USER_CS, __USER_DS, 0);
// regs->ip = entry; regs->sp = bprm->p;
// regs->csx = __USER_CS; regs->ssx = __USER_DS;
// regs->flags = X86_EFLAGS_IF | X86_EFLAGS_FIXED;   // = 0x202
```

这正好验证了 spawn draft §3.4 的决定：**入口 rflags 定死 `0x202`**。
另外 Linux 会把通用寄存器清零（`ELF_PLAT_INIT` → `elf_common_init`），
`fsbase/gsbase = 0`，`ds/es = 0`。SparrowOS 的 `thread_ctx` 允许设 GPR，
但「入口 flags 定死」应保持一致。

---

### 4.12 PT_LOAD 的对齐与尺寸要求（专答）

**先给结论：**

| 问题 | Linux 的答案 |
|---|---|
| `p_vaddr` 必须 4K 对齐吗？ | **不必须。** `elf_map` 用 `ELF_PAGESTART(addr)` 向下取整，再用 `off = p_offset - 页内偏移` 修正文件偏移，显式支持非页对齐的 `p_vaddr`。 |
| 有隐式对齐要求吗？ | **有：`p_offset ≡ p_vaddr (mod 4K)`。** 否则 `off` 不是页对齐，`vm_mmap` 直接 `-EINVAL`（`mm/util.c:614`）。这是 gABI 的 congruence 规则，Linux 靠 `vm_mmap` 间接执行，没有显式检查。 |
| `p_filesz` / `p_memsz` 必须 ≥4K 或 4K 整数倍吗？ | **不必须。** 任意字节数，内核按页向上取整。`p_filesz == 0`（纯 bss）合法，`p_memsz == 0`（空段）也合法。 |
| `p_align` 有要求吗？ | **`ET_EXEC` 完全不看 `p_align`。** `ET_DYN` 只用它来对齐 `load_bias`（且只认 2 的幂，0/1/非 2 的幂跳过），不校验每段。 |

**源码依据：**

- 映射粒度：`ELF_MIN_ALIGN = max(PAGE_SIZE, ELF_EXEC_PAGESIZE)`
  （`fs/binfmt_elf.c:81-85`）。x86-64 上两者都是 4K，所以粒度 4K。
- `elf_map`（`fs/binfmt_elf.c:368`）：

  ```c
  size = p_filesz + ELF_PAGEOFFSET(p_vaddr);   // 含页内前缀
  off  = p_offset - ELF_PAGEOFFSET(p_vaddr);   // 文件偏移回退
  addr = ELF_PAGESTART(addr);                  // 虚拟地址向下取整
  size = ELF_PAGEALIGN(size);
  vm_mmap(file, addr, size, prot, type, off);
  ```

- `vm_mmap`（`mm/util.c:608`）：

  ```c
  if (unlikely(offset_in_page(offset)))   // off 必须页对齐
      return -EINVAL;
  ```

  所以 `p_offset` 与 `p_vaddr` 的页内偏移必须一致；否则 `off` 非页对齐，
  `elf_map` 返回 `-EINVAL`，`load_elf_binary` 以 `-EINVAL` 失败。

- bss 侧：`vm_brk_flags()` 内部 `len = PAGE_ALIGN(request)`（`mm/mmap.c:1232`），
  不要求传入长度是 4K 倍数。

- 尺寸校验只有（`fs/binfmt_elf.c:1229`）：

  ```c
  p_filesz <= p_memsz
  p_memsz <= TASK_SIZE
  p_vaddr + p_memsz <= TASK_SIZE（防溢出）
  ```

**几个具体例子：**

| `p_vaddr` | `p_offset` | `p_filesz` | 结果 |
|---|---|---|---|
| `0x401003` | `0x1003` | `0x10` | `off = 0x1000`，映射页 `0x401000`，字节 `0x401003` 对应文件 `0x1003`，正确 |
| `0x401003` | `0x1000` | `0x10` | `off = 0xFFD` 非页对齐 → `vm_mmap -EINVAL` → exec 失败 |
| `0x401000` | `0x1000` | `0x1` | 映射 1 页；`p_memsz > 1` 时 `padzero` 清尾 |
| `0x401000` | `0` | `0` | `p_filesz==0`：不读文件；`p_memsz>0` 走匿名 bss |
| 任意 | 任意 | `p_filesz > p_memsz` | `-EINVAL` |

**页粒度带来的实际约束（内核不强制，但会咬人）：**

1. **一个 1 字节的段也占一整页。** 映射、记账、回收都按页，不能假设段是 4K 整数倍。
2. **相邻段可能共享同一页。** 后一个 `MAP_FIXED` 会把整页 PTE 改成自己的权限；
   若前一段 RX、后一段 RW 落在同一页，后者的权限覆盖前者。Linux 不阻止，
   靠链接器把段按页对齐（或 `-z separate-code`）来避免。
3. **`p_align` 不保护你。** `ET_EXEC` 下 `p_align=0x200000` 被完全忽略；
   段仍然落在 `p_vaddr`，只是链接器自己保证 2M 对齐。
4. **`p_vaddr` 非页对齐时，页首会映射 `p_offset - 页内偏移` 开始的文件内容。**
   程序若读段起点之前的字节，读到的是文件里的前缀，不是零。这是正常的整页映射语义。

**对 SparrowOS 的建议：**

- **显式校验 `p_vaddr % 4K == p_offset % 4K`**，失败返回 `-ENOEXEC`；
  比 Linux 依赖 `vm_mmap` 报 `-EINVAL` 更清晰（也便于定位坏 ELF）。
- **不要求 `p_vaddr` 4K 对齐**（照 Linux），否则会拒绝合法 ELF；
  若为了简化 loader 想强制对齐，必须在文档里写明「拒绝非对齐 ELF」，别假装是规范。
- **不要求段大小 ≥4K 或 4K 倍数**；分配/映射时 `page_align`，bss 用匿名零页。
- **`p_filesz == 0` / `p_memsz == 0` 都要能处理**（前者 bss，后者 no-op），
  不要 `size==0` 就 `-EINVAL`。
- **重叠段策略要显式**：建议拒绝「同一页内 prot 不同」的 `PT_LOAD` 重叠，
  或实现「按页合并权限」；不要无脑 `MAP_FIXED` 覆盖。

---

### 4.13 装载后的内存性质：文件缓存、匿名页，还是「特殊」？

> 设计方 2026-12-05 追问：ELF 被加载到内存后，到底算文件缓存还是特殊性质？
> 感觉是特殊性质——文件偏移可能和内存偏移在 4K 上不同模，而且 fork 也是以 MMU 为单位复制。

**结论：Linux 里 ELF 的 `p_filesz` 部分是普通文件页缓存；`p_memsz - p_filesz` 部分是匿名内存；
「特殊」只发生在 exec 的*文件语义*和*段尾混合页*，不在缓存类型。**

一个静态 ELF 装载后，地址空间里实际有三类页：

| 区域 | 性质 | 说明 |
|---|---|---|
| `p_filesz` 覆盖的页 | **文件页缓存**（`MAP_PRIVATE` file mapping） | 与 `read()`/`mmap()` 同一个 inode page cache；跨进程共享；写时 COW |
| 段尾 bss 尾巴所在的那一页 | **私有匿名页（COW 产生，仅可写段）** | `padzero()` 写用户地址 → 触发 MAP_PRIVATE COW → 整页变私有匿名 |
| `p_memsz - p_filesz` 的整页 bss | **匿名零页** | `vm_brk_flags()` 建独立 anon VMA；惰性分配 |

#### 为什么「4K 不同模」不是问题

`p_vaddr` 和 `p_offset` 本身可以都不是页对齐，但**它们必须同模 4K**。`elf_map` 做的是：

```c
addr = ELF_PAGESTART(p_vaddr);                 // VMA 基址页对齐
off  = p_offset - ELF_PAGEOFFSET(p_vaddr);     // 文件偏移也页对齐
vm_mmap(file, addr, size, prot, MAP_PRIVATE, off);
```

于是 **VMA 的基址和 `vm_pgoff` 都是页对齐的**，页缓存索引（`mapping, page index`）完全正常。
所谓「不同模」只存在于段的第一个字节相对页首的偏移，不存在于页缓存索引。

如果 `p_offset` 与 `p_vaddr` 不同模 4K，`off` 不是页对齐，`vm_mmap` 直接 `-EINVAL`。
**Linux 不是把它当特殊映射容忍，而是直接拒绝。**

#### 段尾混合页：唯一真正「特殊」的地方

假设某段 `p_filesz` 不在页边界结束、后面还有 bss。Linux 的处理是：

1. `elf_map` 按页映射文件（最后一页包含 `p_filesz` 之后到页尾的文件字节）；
2. `padzero()` 用 `clear_user` 把 `p_filesz` 到页尾清零；
3. 因为这是 `MAP_PRIVATE` 文件映射，这次写触发 **COW**，该页变成私有匿名页；
4. 后续整页 bss 由 `vm_brk_flags()` 建匿名零页。

所以一个 PT_LOAD 可能由「若干共享文件页 + 一个 COW 私有页 + 若干匿名 bss 页」组成。
这才是它「看起来特殊」的根源——不是缓存类型特殊，而是**一页同时承载文件前缀和零尾巴**。

> 如果 `p_filesz` 恰好页对齐，就没有 COW 页：文件页 + 纯匿名 bss，干净。

两个边界：

- **只读段**：`padzero()` 的写会失败，`elf_load` 只在 `(prot & PROT_WRITE)` 时把它当错误
  （`fs/binfmt_elf.c:430`）；正常链接器不会让只读段带 bss 尾巴。
- **bss 的权限**：`vm_brk_flags()` 只接收 `is_exec`，bss 实际拿到
  `VMA_DATA_DEFAULT_FLAGS`（x86 是 READ|WRITE，可能 EXEC），**不是段原本的 prot**。
  因为链接器把 bss 放在 RW 段，所以通常无害；SparrowOS 应按段的真实 prot 建 bss。

#### fork 到底复制什么

`fork` 复制的是 `mm_struct` 和页表（PTE），不是文件缓存：

- **文件页**：page cache 页的 refcount++，父子共享；`MAP_PRIVATE` 的 PTE 被 write-protect，
  任一方写 → COW → 产生私有匿名页；
- **匿名 bss 页**：同样 COW；
- 文件本身不复制，`mm->exe_file` 引用同一个 `struct file`。

所以「以 MMU 为单位复制」是对的：复制发生在页表/页粒度，文件缓存是共享的。
把 ELF 看成「特殊对象」再复制，是多余的；它就是「文件映射 + 匿名 bss + COW」。

#### exec 的真正特殊语义（与缓存无关）

1. `FMODE_EXEC` + `exe_file_deny_write_access()`（`fs/exec.c:774,801`）：
   可执行文件在运行期间禁止写入（`ETXTBSY`），防止 page cache 内容被改。
2. `VM_EXEC`：可执行 VMA 标志，影响 NX / W^X。
3. `mm->exe_file`：持有 `struct file` 引用，保证 inode/page cache 不被释放。
4. `AT_PHDR/AT_ENTRY` 指向文件映射里的位置。

这些是**文件/VMA 语义**，不是「另一种缓存」。

#### 对 SparrowOS 的两种建模选择

| 方案 | 装载方式 | 内存性质 | 代价 |
|---|---|---|---|
| **M0 load-copy** | 从 initramfs blob 读进匿名页 | **全匿名**，不是文件缓存 | 简单；但 text 不能跨进程共享，不能靠 page cache 回收 |
| **M4 file-backed** | 普通 file host（Inode）+ 私有写段/匿名 bss | 文件页缓存（只读段）+ `private_file_t` 私有副本（RW，0.2 eager 播种；COW 0.4）+ anon bss | 需要 VFS/页缓存 + rmap；COW 留到 0.4 |

对象模型不需要「ELF 特殊对象」，只靠 host 类型区分（见
`Docs/MemoryManagement/content_tree_draft.md` §7.2）：

```
VMA(只读段) = { host=Inode,                                  obj_offset=off/4K, prot, 只读共享 }
VMA(RW 文件) = { host=private_file_t（持源 inode）,          obj_offset=off/4K, prot }  // 0.2 单次读播种
VMA(bss)    = { host=pure_mem_t（无文件背衬）,               obj_offset=0,     prot }
```

- `obj_offset` 与文件页索引一一对应（都页对齐）；
- 段首的页内偏移只是 VMA 的 `va_base` 细节，不进对象索引；
- 段尾混合页：M0 可以整页复制成匿名页（简单）；M4 用 COW（省内存、共享文件页）；
- fork：file object 共享（refcount），anon object 按页 COW；`mapcount/rmap` 负责找到 PTE。

**一句话：把 ELF 当「普通文件映射 + 匿名 bss」建模，不要为它单开一种缓存。
真正特殊的是 exec 的文件写保护语义和段尾 COW 页，不是页缓存本身。**

---

### 4.14 非页对齐段 + bss gap 的页级处理（专答）

> 设计方 2026-12-05 追问：`p_vaddr % 4K == p_offset % 4K` 成立，但若
> `vbase = 2K, p_memsz = 8K, p_filesz = 4K`，bss gap 在 `[6K, 10K)`，
> 这段虚拟地址怎么处理？它理论上属于匿名内存，但 MMU 粒度必须 4K 基址。

**答案：不做子页映射。x86 页表最小粒度就是 4K；Linux 把边界页整页处理，
用「COW + 清零」和「匿名零页」把字节语义补齐，而不是在 6K 处切一个 2K 的映射。**

#### 走一遍具体数字

令页基址为 0，`p_vaddr = 2K`，`p_memsz = 8K`，`p_filesz = 4K`：

```
段范围：      [2K, 10K)
文件部分：    [2K,  6K)     ← p_filesz = 4K
bss gap：     [6K, 10K)     ← p_memsz - p_filesz = 4K

页 0: [0, 4K)    页 1: [4K, 8K)    页 2: [8K, 12K)
```

Linux 的步骤（`elf_map` + `elf_load`）：

1. **文件映射**：
   ```c
   size = page_align(p_filesz + 2K) = page_align(6K) = 8K;
   off  = p_offset - 2K;                 // 页对齐
   map  = mmap(page_align(p_vaddr)=0, 8K, prot, MAP_PRIVATE, off);
   ```
   映射页 0、页 1，文件内容覆盖段内 `[2K,6K)`。
2. **清边界页尾巴**：
   ```c
   zero_start = 0 + 2K + 4K = 6K;
   zero_end   = 0 + 2K + 8K = 10K;
   padzero(6K);          // 清 [6K, 8K)，即页 1 的尾巴
   ```
   对可写段，这次写触发 **COW**，页 1 变成私有匿名页
   （文件前缀 `[4K,6K)` 被复制，尾巴 `[6K,8K)` 清零）。
3. **整页 bss 走匿名**：
   ```c
   zero_start = page_align(6K) = 8K;
   zero_end   = page_align(10K) = 12K;
   vm_brk_flags(8K, 4K);   // 映射页 2，匿名零页
   ```

最终页表：

| 页 | 范围 | 性质 | 段内有效字节 |
|---|---|---|---|
| 0 | `[0, 4K)` | 文件页缓存（`MAP_PRIVATE`） | `[2K,4K)`；`[0,2K)` 是段前 padding |
| 1 | `[4K, 8K)` | **COW 私有匿名页**（可写段） | `[4K,6K)` 文件前缀；`[6K,8K)` 清零 |
| 2 | `[8K, 12K)` | **匿名零页** | `[8K,10K)` bss；`[10K,12K)` 段后 padding |

所以 `[6K,10K)` 这个 gap 被**页边界切成两半**：

- `[6K,8K)`：不是单独映射，而是页 1 的零尾巴（COW 页）；
- `[8K,10K)`：页 2 匿名零页的前半。

没有任何 2K 粒度的 PTE；MMU 不需要，也不支持。

#### 这就是「规避手段」

1. **永远按 `page_align(p_vaddr)` 向下、按 `page_align(p_vaddr + p_memsz)` 向上取整**，
   边界外的字节是 padding，程序不应访问。
2. **文件部分结束在页中间**：`padzero` 清掉该页剩余字节；可写段触发 COW，
   该页整页变成私有匿名页——它同时承载「文件前缀 + 零尾巴」。
3. **bss 从下一个页边界开始**：`vm_brk_flags(page_align(file_end), ...)` 建匿名零页。
4. **段后 padding 也映射、也清零**：`page_align(vaddr+memsz)` 可能超出 `p_memsz`，
   但必须清零，避免泄漏文件内容或旧数据。

#### SparrowOS 的对象化建模：建议「急切成页」

Linux 是**惰性 COW**：边界页先映射文件，`padzero` 写时才 COW。
对象化模型里更干净的做法是**装载时就把边界页定性**，保证「一页只属于一个对象」：

| 页 | 归属 | 做法 |
|---|---|---|
| 完全落在文件部分的页 | file object | 文件映射 |
| 含文件结尾 + bss 的边界页 | **anon object** | 分配匿名页，拷入文件前缀，剩余清零 |
| 完全落在 bss 的页 | anon object | 匿名零页 |
| 段前/段后的 padding 页 | anon object | 清零 |

例如上例：

- 页 0：文件部分 `[2K,4K)`，段前 `[0,2K)` 是 padding；
  - 若保留文件映射：`[0,2K)` 是文件里 `p_offset-2K` 开始的内容；
  - 若要求严格一页一对象：整页做 anon，拷 `[2K,4K)`，清零 `[0,2K)`（失去该页共享）。
- 页 1：**anon**，拷 `[4K,6K)`，清零 `[6K,8K)`；
- 页 2：**anon**，清零 `[8K,12K)`。

这样没有「半文件半匿名」的页，`chunk` 状态机简单，驱逐/换出也简单。
代价是边界页少共享 4K；对一个段最多两页（首、尾），可以接受。

**M0 load-copy 更简单**：整个段的所有页都做 anon，
把 `[p_vaddr, p_vaddr+p_filesz)` 拷进去，`[p_vaddr+p_filesz, page_align(end))` 清零。
连「文件部分」都不区分，完全没有混合页。

#### 别忘了首尾 padding 与相邻段共享页

- **首 page 的前缀** `[page_start(p_vaddr), p_vaddr)`：
  文件映射时是文件内容，anon 时是零。它被映射成段的 prot；
  程序读它属于越界读，但硬件不拦。
- **尾 page 的后缀** `[p_vaddr+p_memsz, page_align(end))`：必须清零。
- **相邻 PT_LOAD 共享同一页**：后一个 `MAP_FIXED` 会把整页权限改成后者的。
  Linux 不阻止；SparrowOS 建议**显式拒绝同一页内 prot 不同的 PT_LOAD 重叠**，
  或把共享页合并成一个 anon 页、按最严格 prot 处理。不要无脑覆盖。

**一句话：gap 不需要 2K 映射；它被页边界吸收成「边界页清零 + 后续匿名零页」。
对象化实现建议装载时就把边界页判给 anon，保证一页一对象。**

---

### 4.15 可写 PT_LOAD 为什么不会写回原文件：`MAP_PRIVATE` + COW

> 设计方 2026-12-05 追问：静态 ELF 里 `p_filesz != 0` 的可写段，被映射到文件页缓存，
> 怎么保证程序写它时不会写回原文件？

**答案：ELF 段用的是 `MAP_PRIVATE`（`fs/binfmt_elf.c:1056`），不是 `MAP_SHARED`。
私有映射的文件页在 PTE 里是只读的，第一次写触发 COW，写进新分配的匿名页；
原文件页缓存自始至终没被改过，也没有任何回写路径。**

#### 机制拆解

1. **VMA 标志**：
   ```c
   elf_flags = MAP_PRIVATE;   // fs/binfmt_elf.c:1056
   ```
   `vm_flags` 只有 `VM_WRITE`，没有 `VM_SHARED`。

2. **PTE 权限**：x86 的 `protection_map[]`（`arch/x86/mm/pgprot.c:8`）：

   ```c
   [VM_WRITE | VM_READ] = PAGE_COPY,        // 私有可写：只读用户页
   [VM_SHARED|VM_WRITE|VM_READ] = PAGE_SHARED, // 共享可写：可写页
   ```

   所以私有可写映射读缺页时，哪怕 VMA 是 `VM_WRITE`，PTE 也是 **`PAGE_COPY`（只读）**。
   这一步就保证了「代码直接写 PTE 指向的页缓存」不可能发生。

3. **写缺页走 COW**：`do_fault()`（`mm/memory.c:6147`）分派：

   ```c
   if (!(vmf->flags & FAULT_FLAG_WRITE))
       do_read_fault();                    // 读：映射文件页，只读
   else if (!(vma->vm_flags & VM_SHARED))
       do_cow_fault();                     // 私有写：COW
   else
       do_shared_fault();                  // 共享写：写页缓存
   ```

   `do_cow_fault()`（`mm/memory.c:6055`）：

   ```c
   folio = folio_prealloc(...);            // 新匿名页
   vmf->cow_page = &folio->page;
   __do_fault(vmf);                        // 读原文件页
   copy_mc_user_highpage(cow_page, page);  // 拷内容
   finish_fault(vmf);                      // 装可写 PTE，挂 anon rmap
   ```

   `set_pte_range()`（`mm/memory.c:5736`）在 `FAULT_FLAG_WRITE && !VM_SHARED` 时
   把新页按 **anon** 记账（`folio_add_new_anon_rmap` + `folio_add_lru_vma`），
   而不是 file rmap。因此这个页从此刻起就是匿名页：
   - 脏了 → 换出到 swap，不回到原文件；
   - 文件页缓存页仍然是干净的、共享的，refcount 减少。

4. **`padzero` 也一样**：清段尾用的是写用户地址，私有可写段同样触发 COW，
   不会把零写进文件页缓存。

5. **双保险：`ETXTBSY`**。`do_open_execat()` 调
   `exe_file_deny_write_access(file)`（`fs/exec.c:801`），运行期间对同一个 inode 的
   `open(O_WRONLY)` / `truncate` 会 `-ETXTBSY`。即使程序拿到自己的 fd 也写不进去。
   但这是第二道锁；第一道是 `MAP_PRIVATE` COW。

#### 什么情况下才会写回原文件？

| 路径 | 会不会写回 |
|---|---|
| `MAP_PRIVATE` 写缺页（ELF 段） | **不会**，COW 到匿名页 |
| `MAP_PRIVATE` + `msync(MS_SYNC)` | 不会；私有映射没有回写语义 |
| `write(fd, ...)` 到可执行文件 | 被 `deny_write_access` 拒绝（`ETXTBSY`） |
| `MAP_SHARED` 写 | **会**；脏页由回写线程写回 page cache → 磁盘 |
| 另一个进程 `open(O_RDWR)` 同一 inode | 被 `ETXTBSY` 拒绝（同一 inode） |

**结论：ELF 可写段的「写」永远落在匿名 COW 页上；文件页缓存只读共享。
只要不把段映射成 `MAP_SHARED`，就不存在写回原文件的路径。**

#### 对 SparrowOS 的建模含义

- **M0 load-copy**：整个段是匿名页，根本不存在「写回文件」问题。
- **M4 file-backed**：必须实现 `MAP_PRIVATE` 语义：
  - 文件页映射时 PTE **只读**（即使 VMA 可写）；
  - 写缺页 → 分配 anon 页 → 拷文件页内容 → 装可写 PTE → 挂 anon rmap；
  - 文件页保持 clean、共享；anon COW 页走 swap；
  - `p_filesz` 边界页的 `padzero` 同样 COW。
- **不要**为了省事把 ELF 段映射成 `MAP_SHARED`：那会让程序写 text/data 时
  直接改 page cache，并触发回写，既破坏共享也破坏文件。
- 对象模型上：同一个 VMA 的 `chunk` 允许从「file 页」在写缺页时**升级/替换**为
  「anon 页」；`mapcount` 与 rmap 必须同时处理 file→anon 的转换。

---

## 5. 静态装载的两种形态对照

| | `ET_EXEC`（`-static`，musl 默认） | `ET_DYN`（`-static-pie`） |
|---|---|---|
| `load_bias` | 0 | mmap 选出的基址（可 ASLR） |
| 第一段 flags | `MAP_FIXED_NOREPLACE` | `MAP_FIXED_NOREPLACE`（大对齐时）/ 普通 mmap |
| 后续段 | `MAP_FIXED` | `MAP_FIXED` |
| `total_size` | 0（逐段映射） | 先算总范围，一次性映射再裁尾 |
| `brk` | `page_align(max(p_vaddr+p_memsz))` | 搬到 `ELF_ET_DYN_BASE` |
| 自重定位 | 无 | 有（static PIE 启动代码自己做） |
| SparrowOS M0 | **支持** | 暂不支持 |

---

## 6. 与 SparrowOS 的对照清单

### 6.1 必须照抄（否则一定出 bug）

1. **`off = p_offset - (p_vaddr & (PAGE-1))`** 的页内偏移修正；下溢拒绝。
2. **`p_filesz` 按页向上取整映射，`padzero` 清尾，其余 `p_memsz` 用匿名零页**。
3. **`p_filesz == 0` 的纯 bss 段**要能处理（不读文件，直接匿名映射）。
4. **`p_filesz > p_memsz` / 段越界 / `TASK_SIZE` 溢出** 一律 `-ENOEXEC`，绝不 panic。
5. **`e_phentsize == sizeof(Elf64_Phdr)`；`e_phnum * size <= 64KB`；读满**。
6. **`AT_PHDR` 只在有段覆盖 `e_phoff` 时有效**；没有就置 0。
7. **栈 16 字节对齐**，布局为 `argc, argv[], NULL, envp[], NULL, auxv[], AT_NULL`。
8. **入口 `rflags = 0x202`**，`AT_RANDOM` 16 字节。
9. **`ET_EXEC` 第一段 `MAP_FIXED_NOREPLACE`**（或等价的前置重叠校验），后续段允许覆盖。
10. **`e_entry + load_bias`** 作为入口；主程序 `AT_ENTRY` 不用解释器入口。

### 6.2 不要照抄（SparrowOS 的差异）

| Linux 行为 | SparrowOS 建议 |
|---|---|
| `begin_new_exec` 在装载段之前切 mm，之后失败即杀进程 | **影子 AS 全部装好再提交**（spawn draft §5） |
| `execve` 原地替换当前进程 | `user_exec_once` / `process_spawn` 新建 task；v1 不做原地 exec |
| 动态链接器 / `PT_INTERP` | v1 不支持，直接 `-ENOEXEC` |
| `de_thread`、信号、creds、setuid、LSM、coredump | 全部不做；v1 单用户、无信号 |
| ASLR / `arch_randomize_brk` / `randomize_stack_top` | 固定布局，先把确定性跑出来 |
| `MAP_FIXED` 覆盖已有映射 | 影子 AS 为空，建议**每段都做重叠校验**（更严格） |
| `personality` / `READ_IMPLIES_EXEC` | 不做；`PT_GNU_STACK` 的 `PF_X` 忽略，栈永不可执行 |
| 文件-backed 段映射（`vm_mmap` + page cache） | M0 可从 initramfs 拷进匿名页；M4 再换文件映射 |

### 6.3 推荐的 SparrowOS 装载顺序

```
1. initramfs 查表拿到 ELF blob（或 file 对象）
2. 校验 ELF 头（magic/class/data/version/type/machine/phentsize/phnum）
3. 读 phdrs（上限 64KB）
4. 新建影子 AddressSpace（CR3 不装载）
5. for each PT_LOAD:
     - 校验 p_filesz<=p_memsz、地址范围、p_offset 页内偏移
     - 分配/映射 [page_align(p_vaddr), page_align(p_vaddr+p_memsz))
     - 拷贝 p_filesz 字节（M0：从 blob → 匿名页；M4：文件映射）
     - padzero + 匿名零页补 bss
     - 设 prot（R/W/X）
6. 记录 entry = e_entry、phdr_addr、brk
7. 建初始栈：写 argv/envp 字符串 → 写指针数组 + auxv（16 字节对齐）
8. 建 task/u_ctx/内核栈/FPU 初值
9. 提交：分配 pid、挂池、ready；首次运行前才装 CR3
```

失败任一步 → 销毁影子 AS、释放页、返回 errno；**pid 未被占、池里无残留**。

### 6.4 对现有 spawn draft §4.3 的修正

原句：

> 按段表 `PT_LOAD` 的虚拟地址区间逐段映射（p_vaddr 起、p_memsz 覆盖、p_filesz 拷贝、余量清零）

建议补三点：

1. **文件偏移要减页内偏移**：`off = p_offset - (p_vaddr & 0xFFF)`；
2. **余量不是全清零**：只清最后一页尾，整页 bss 走匿名零页；
3. **第一段/每段都要做重叠与越界校验**，不能假设 ELF 是链接器产出的就合法。

---

### 6.5 直接宽松：一个 per-page 分类循环

不要为「对齐/不对齐」写分支。把每个 `PT_LOAD` 归一化成「一页一页的分类」，
边界条件就只剩三种页：

```c
// 输入：PT_LOAD 的 p_vaddr / p_offset / p_filesz / p_memsz
// 输出：对 [page_start(p_vaddr), page_align(p_vaddr + p_memsz)) 每页分类

vaddr_t seg_start  = p_vaddr;
vaddr_t seg_end    = p_vaddr + p_memsz;
vaddr_t file_start = p_vaddr;
vaddr_t file_end   = p_vaddr + p_filesz;
vaddr_t map_start  = page_start(seg_start);
vaddr_t map_end    = page_align(seg_end);

for (vaddr_t va = map_start; va < map_end; va += PAGE) {
    vaddr_t page_end = va + PAGE;

    uint64_t file_bytes = overlap(va, page_end, file_start, file_end);
    uint64_t seg_bytes  = overlap(va, page_end, seg_start,  seg_end);

    if (file_bytes == PAGE && seg_bytes == PAGE) {
        // 整页文件：file object
        uint64_t file_off = (p_offset - (seg_start - map_start)) + (va - map_start);
        map_file_page(va, file_off, prot);
    } else if (file_bytes == 0) {
        // 整页 bss / 段前段后 padding：匿名零页
        map_anon_zero_page(va, prot);
    } else {
        // 部分文件 + 部分零（首/尾边界页）：匿名页，拷文件前缀，其余清零
        map_anon_copy_page(va,
                           file_off_for(file_bytes, ...),
                           file_bytes,
                           prot);
    }
}
```

三种页足以覆盖所有情况：

| 页 | 条件 | 处理 |
|---|---|---|
| 整页文件 | `file_bytes == PAGE && seg_bytes == PAGE` | 文件映射（M0 改成拷进匿名页） |
| 整页零 | `file_bytes == 0` | 匿名零页（bss 或 padding） |
| 边界页 | 其它（文件前缀 + 零尾巴 / 段前段后 padding） | 匿名页，拷文件前缀，其余清零 |

这套规则自动处理：

- `p_vaddr` / `p_offset` 非页对齐（`start_delta != 0`）；
- `p_filesz == 0`（纯 bss，`file_bytes` 恒 0）；
- `p_memsz == 0`（循环不执行，no-op）；
- `p_filesz` / `p_memsz` 非 4K 倍数；
- 文件部分和 bss 落在同一页（边界页）；
- 段前 padding（首 page 前缀）和段后 padding（尾 page 后缀）一律清零。

**M0 load-copy 更简单**：把 `map_file_page` 换成「读文件页 → 匿名页」，
所有页都走 `ANON_COPY` / `ANON_ZERO`，连 file object 都不用。

#### 硬校验只剩四条

在进入循环前做：

1. `p_offset ≡ p_vaddr (mod 4K)`（congruence；不满足 `-ENOEXEC`）；
2. `p_filesz <= p_memsz`；
3. `p_memsz <= TASK_SIZE` 且 `p_vaddr + p_memsz` 不溢出；
4. 段区间不重叠（或同一页内 prot 相同；否则拒绝）。

其余全是上面的 per-page 循环。**边界条件从「每个二进制都要对齐」变成「一个循环写一次」。**

#### 重叠策略（显式）

- 先把所有 `PT_LOAD` 的页区间登记下来，检查同一页是否被多个段覆盖；
- 同页同 prot：可以合并；
- 同页不同 prot：建议直接 `-ENOEXEC`（拒绝），不要用后写覆盖前者；
- 这样映射顺序不影响结果，也不需要 `MAP_FIXED` 的「后者赢」语义。

#### 文件偏移公式

对 `FILE` 页：

```c
file_off = (p_offset - start_delta) + (va - map_start);
// 其中 start_delta = p_vaddr & (PAGE-1)
// (p_offset - start_delta) 一定是页对齐（congruence 保证）
```

对 `ANON_COPY` 页的文件前缀：

```c
src_off = p_offset + (copy_start - p_vaddr);   // copy_start = max(va, file_start)
```

---

## 7. 验收清单（静态 ELF）

| # | 用例 | 期望 |
|---|---|---|
| 1 | `musl-gcc -static -no-pie hello.c` | 打印后退出，退出码正确 |
| 2 | `readelf -l` 有 2 个以上 `PT_LOAD`，含 RW bss | bss 读写正常，`.bss` 初值为 0 |
| 3 | `p_vaddr` 非页对齐的构造 ELF | 段内容不错位（检验 offset 修正） |
| 4 | `p_filesz == 0` 的纯 bss 段 | 不读文件，匿名映射成功 |
| 5 | `p_filesz > p_memsz` | `-ENOEXEC`，不 panic |
| 6 | `e_phnum` 巨大 / `e_phentsize` 错 | `-ENOEXEC` |
| 7 | 段地址越过 user 上限 | `-ENOEXEC` |
| 8 | static PIE (`-static-pie`) | v1 明确 `-ENOEXEC`（或后续支持） |
| 9 | 连跑 100 次 | pid/线程/内存不增长（回收正确） |
| 10 | `argv/envp` 超长 | `-E2BIG`，不越界 |

---

## 8. 代码锚点表

| 内容 | 位置 |
|---|---|
| `struct linux_binprm` | `include/linux/binfmts.h:28` |
| `bprm_mm_init` | `fs/exec.c:258` |
| `create_init_stack_vma` | `mm/vma_exec.c:112` |
| `bprm_stack_limits` | `fs/exec.c:403` |
| `copy_strings` | `fs/exec.c:453` |
| `setup_arg_pages` | `fs/exec.c:603` |
| `exec_mmap` | `fs/exec.c:843` |
| `begin_new_exec` | `fs/exec.c:1136` |
| `alloc_bprm` | `fs/exec.c:1513` |
| `prepare_binprm` | `fs/exec.c:1716` |
| `search_binary_handler` | `fs/exec.c:1763` |
| `exec_binprm` | `fs/exec.c:1797` |
| `bprm_execve` | `fs/exec.c:1846` |
| `do_execveat_common` | `fs/exec.c:1900` |
| `sys_execve` | `fs/exec.c:2035` |
| `create_elf_tables` | `fs/binfmt_elf.c:165` |
| `elf_map` | `fs/binfmt_elf.c:368` |
| `elf_load` | `fs/binfmt_elf.c:412` |
| `total_mapping_size` | `fs/binfmt_elf.c:460` |
| `elf_read` | `fs/binfmt_elf.c:477` |
| `load_elf_phdrs` | `fs/binfmt_elf.c:517` |
| `load_elf_interp` | `fs/binfmt_elf.c:642` |
| `load_elf_binary` | `fs/binfmt_elf.c:829` |
| 入口校验 | `fs/binfmt_elf.c:856` |
| `begin_new_exec` 调用 | `fs/binfmt_elf.c:1010` |
| `setup_arg_pages` 调用 | `fs/binfmt_elf.c:1028` |
| `PT_LOAD` 循环 | `fs/binfmt_elf.c:1048` |
| `ET_EXEC` / `ET_DYN` flags | `fs/binfmt_elf.c:1064` |
| `elf_load` 调用 | `fs/binfmt_elf.c:1188` |
| 溢出校验 | `fs/binfmt_elf.c:1229` |
| `e_entry` | `fs/binfmt_elf.c:1245` |
| `create_elf_tables` 调用 | `fs/binfmt_elf.c:1296` |
| `start_brk/brk` | `fs/binfmt_elf.c:1330` |
| `START_THREAD` | `fs/binfmt_elf.c:1376` |
| `elf_check_arch` (x86-64) | `arch/x86/include/asm/elf.h:145` |
| `START_THREAD` 默认宏 | `include/linux/elf.h:26` |
| `start_thread` | `arch/x86/kernel/process_64.c:582` |
| `start_thread_common` | `arch/x86/kernel/process_64.c:530` |

---

## 9. 实测：/bin 下 ELF 的 PT_LOAD 对齐现状（2026-12-05）

> 设计方设想：把 ABI 收紧为「PT_LOAD 的 `p_offset` / `p_filesz` / `p_memsz` / `p_vaddr`
> 全部 4K 对齐」，省掉边界条件。先测一下现实世界有多少买账。

复现脚本：`Docs/SparrowOS_user_call/assets/elf_ptload_survey.py`
（无依赖，按 `(st_dev, st_ino)` 去重 symlink；只统计 ELF32/64 little-endian）。

### 9.1 样本

- 路径：`/bin`（Arch 上 `/bin -> usr/bin`，因此实际是整个 `/usr/bin`）
- 唯一 ELF 文件：**3756**
- ELF64：3756；ELF32：0
- 动态（有 `PT_INTERP`）：3750；静态：6

### 9.2 结果

| 条件（对每个 `PT_LOAD`） | 通过 | 占比 |
|---|---|---|
| `p_vaddr % 4K == 0` | 4 | **0.11%** |
| `p_offset % 4K == 0` | 4 | **0.11%** |
| `p_filesz % 4K == 0` | 0 | **0.00%** |
| `p_memsz % 4K == 0` | 0 | **0.00%** |
| `p_align >= 4K` 且为 2 的幂 | 3756 | **100.00%** |
| **四项全对齐** | **0** | **0.00%** |
| 除最后一个 `PT_LOAD` 外 v/off 对齐 | 3725 | 99.17% |
| 第一个 `PT_LOAD` v/off 对齐 | 3756 | 100.00% |

每个文件的「非对齐 PT_LOAD 个数」分布：

```
0 个: 4 个文件      1 个: 3721 个      2 个: 3 个      3 个: 28 个
```

### 9.3 为什么几乎全部不满足

典型 PIE（`/bin/ls`）：

```
LOAD 0x000000 v=0x000000 fs=0x0024a0 ms=0x0024a0 R    0x1000
LOAD 0x003000 v=0x003000 fs=0x019f81 ms=0x019f81 R E  0x1000
LOAD 0x01d000 v=0x001d000 fs=0x008e40 ms=0x008e40 R   0x1000
LOAD 0x026d10 v=0x0026d10 fs=0x001550 ms=0x002868 RW  0x1000   ← 最后一个
```

- 前三个段页对齐；
- **最后一个 RW 段被链接器紧贴在文件/虚拟地址 `0x26d10`**，只保证
  `p_offset ≡ p_vaddr (mod 4K)`（都是 `0xd10`），并不页对齐；
- `p_filesz`/`p_memsz` 是节区大小的和，几乎不可能是 4K 整数倍。

这不是「坏 ELF」：ELF gABI 只要求 `p_offset ≡ p_vaddr (mod p_align)`，
Linux 的 `elf_map` 用 `page_start(p_vaddr)` + offset 修正专门支持这种布局。
**要求段起点页对齐，是比规范和 Linux 都更严格的约束。**

唯一 4 个 v/off 全对齐的样本也很说明问题：

- `containerd-shim-runc-v2`（Go 静态，`ET_EXEC`）
- `containerd-stress`、`ctr`（Go）
- `mariadb-embedded`（巨型 `ET_DYN`）

它们仍然 **不满足** `p_filesz % 4K == 0` / `p_memsz % 4K == 0`。所以「四项全对齐」
在 3756 个样本里是 **0 个**。

### 9.4 结论与建议

**结论：把「四项 4K 对齐」作为硬 ABI，现实世界 0% 买账；只要求 v/off 对齐，也有 99.9% 被拒。**
这会把「省脑力」变成「自己造一个新 ABI 并强迫所有二进制重链接」。

建议分两级，而不是一刀切：

#### Level A：兼容 ELF（loader 必须支持）

硬性要求只保留两条，这两条所有正常链接器都满足，且能消掉大部分边界条件：

1. **`p_offset ≡ p_vaddr (mod 4K)`**（gABI congruence；不满足直接 `-ENOEXEC`）。
   这一条就把「offset 修正后不是页对齐」的全部情况挡在门外。
2. **`p_align` 为 2 的幂且 ≥ 4K**（实测 100% 满足；对 0/1 可选择接受或拒绝）。

段起点**不要求**页对齐，段大小**不要求** 4K 倍数。边界页按 §4.14 的方式处理：
`page_start(p_vaddr)` 为映射基址，文件部分 `off = p_offset - 页内偏移`，
边界页判给 anon（急切）或 COW（惰性），bss 整页匿名零页。

这套逻辑写一次就固定了，边界条件集中在 `elf_load` 一个函数里，并不需要每个二进制配合。

#### Level B：SparrowOS-native 严格 ABI（可选快路径）

对**自己工具链产出**的 initramfs 程序，用自定义 linker script 强制：

- 每个 `PT_LOAD` 的 `p_offset`、`p_vaddr` 4K 对齐；
- `p_filesz`、`p_memsz` 用 `ALIGN(4K)` 补齐；
- `p_align = 4K`。

这样 loader 可以有一条「无边界页」的快路径。但**不要把它当成通用 ABI**：
第三方/现有 Linux 程序不买账，必须保留 Level A 的慢路径。

#### 一句话

> 用 **congruence（`p_offset ≡ p_vaddr mod 4K`）** 当硬约束，而不是用「四项页对齐」。
> 前者现实世界 100% 满足，后者 0%。省脑力的正确方式是「边界处理只写一次」，
> 不是「要求所有生产者对齐」。

---

### 9.5 「先严格 ABI，再松绑成宽松 ABI」可行吗？

**结论：可以作为测试顺序，不能作为架构顺序。**

如果严格实现是宽松实现的**子集**——即数据模型从第一天就能表达
`delta = p_vaddr & 0xFFF != 0`、非页大小的 `p_filesz/p_memsz`、边界页——
那么先跑严格用例、后开宽松路径是安全的，松绑只是「打开已有代码路径 + 去掉断言」。

但如果按「严格 ABI」去设计数据结构，松绑就会变成重构。典型会被写死的假设：

| 严格假设 | 松绑时要改什么 |
|---|---|
| `va_base = p_vaddr` | 改成 `page_align(p_vaddr)`，新增 `start_delta` |
| `obj_offset = p_offset / 4K` | 改成 `(p_offset - delta) / 4K` |
| 段大小是 4K 倍数 | bss/边界页逻辑全部要补 |
| 页缓存按 `p_vaddr` 索引 | 改成按对象页偏移索引 |
| 一个段 = 若干整页 | 变成「文件页 + 边界 anon 页 + bss anon 页」 |

这些假设会渗进 VMA 表示、页缓存 key、fork/COW、auxv/load map，松绑时不是改一个函数。

#### relaxation-safe 检查清单

1. VMA 永远存 `map_va = page_align(p_vaddr)`、`start_delta = p_vaddr & 0xFFF`、
   `map_off = p_offset - start_delta`；即使 `start_delta == 0` 也照存。
2. 页归属从第一天就分三类：**file 页 / 边界 anon 页 / bss anon 页**。
3. 页缓存 key 用 `obj_offset`（页号），不用 `p_vaddr`。
4. fork/COW 按页处理；`start_delta` 只影响 VMA 起始，不影响页级操作。
5. 严格路径只做**断言/快路径**，不改变数据结构。

满足这五条，严格 ABI 就只是宽松实现的一个 fast path；不满足，就是两套实现。

#### 开发顺序建议

- **M0**：通用 ELF（只要求 congruence）+ load-copy 进匿名页。
  非对齐段天然支持（按字节区间拷贝），一开始就兼容广泛程序。
- **M4**：file-backed + 边界页判给 anon（急切），复用同一套 VMA 模型。
- **严格 ABI 只作为 SDK / linker script 的产出约束**，不作为 loader 的准入条件。
  自己的 initramfs 程序可以四项对齐走快路径；第三方 ELF 走通用路径。

> **设计方 2026-12-05 拍板：直接走宽松 ABI，不做「严格先行」。**
> 理由：严格 ABI 省不掉边界条件（它只是把边界条件推给二进制生产者），
> 而现实世界 0% 买账；不如把边界条件在 loader 里一次处理干净。
> 落地算法见 §6.5「直接宽松：一个 per-page 分类循环」。

#### 更大的兼容门槛其实不是对齐

`/bin` 的 3756 个 ELF 里 **3750 个是动态链接**（有 `PT_INTERP`），只有 6 个静态。
所以「迁就广泛程序」的真正大头是**动态链接器 / `PT_INTERP` / `ld.so`**，
不是 4K 对齐。对齐可以宽松，静态 ELF 先跑；动态链接另开一笔，
但它比对齐重要得多——如果目标是跑现有 `/bin` 程序，静态 loader 做得再宽松也只是入场券的一小半。

---

## 10. 待设计方拍板

1. **M0 只支持 `ET_EXEC`**（建议）还是同时上 static PIE？
2. **段来源**：M0 从 initramfs blob 拷进匿名页（建议），还是提前做文件映射？
3. **重叠策略**：每段都做显式区间校验（建议，影子 AS 为空），还是照 Linux 用
   `MAP_FIXED_NOREPLACE` + 后续 `MAP_FIXED`？
4. **auxv 子集**：是否照 musl 最小集即可；`AT_HWCAP` 填 0 还是真实 CPUID？
5. **栈布局**：是否加 `AT_PLATFORM/AT_EXECFN`；`AT_RANDOM` 是否 v1 就随机化？
6. **`PT_GNU_STACK` 的 `PF_X`**：确认忽略、栈永不可执行？
7. **入口 GPR**：除 `rsp/rip` 外是否清零（建议是），`rdi/rsi` 是否用于传参
   （Linux 静态入口不传；SparrowOS 的 `thread_ctx` 可设，但 `_start` ABI 仍按栈读 argc）。
8. **PT_LOAD 对齐 ABI**：采用 Level A（`p_offset ≡ p_vaddr mod 4K` + `p_align` 2 的幂）
   + 可选 Level B（native 严格四对齐），还是坚持「四项 4K 对齐」硬 ABI？
   实测 `/bin` 3756 个 ELF：四项全对齐 0 个；只 v/off 对齐 4 个（0.11%）。

---

## 11. 落地状态（SparrowOS 0.0.1，2026-12-08）

按 §4.12 / §6.5 的结论，静态 ELF 的 PT_LOAD 对齐已分两步解禁，最终
**只保留 congruence 一条硬约束**（`p_offset ≡ p_vaddr (mod 4K)`）：

1. `b8443a8`：`p_filesz` / `p_memsz` 不要求 4K 对齐（部分文件页 + BSS 零页），
   `p_offset` / `p_vaddr` 仍要求页对齐。验收 `/tests/ucompat`（`e75bf5c`）。
2. `6653214`：`p_offset` / `p_vaddr` 也不再要求各自页对齐，只要求同余。
   懒加载从 `page_align(p_vaddr)` 起建 VMA，文件偏移回退 `p_vaddr & 0xFFF`；
   文件字节因此恒从边界页偏移 0 开始，三段绑定（blob / 边界 anon + copy /
   anon 零页）与已对齐段的代码完全同构。验收 `/tests/ucongruent`（`85b214f`）。

与本文建议的差异 / 仍未做：

- 仍是 M0 load-copy 的变体（blob 直接映射每个进程自己的镜像副本，不共享
  page cache）；file-backed + COW 属 M4。
- `p_filesz == 0` 的纯 bss 段走整段匿名零页（`lib` 侧对应 `vm_brk_flags`），
  已支持；`p_memsz == 0` 仍按空段拒绝（与本文「no-op」建议不同，保留严格）。
- 重叠策略比 Linux 严格：同一 4K 页内 prot 不同的 LOAD 直接 `-ENOEXEC`，
  不采用 `MAP_FIXED` 后者覆盖前者。
- `p_offset % p_align != p_vaddr % p_align`（p_align > 4K 时）未额外校验；
  只执行 4K congruence，与 Linux `vm_mmap` 的实际判据一致。
- static PIE（`ET_DYN`）、`PT_INTERP` 仍不支持，未在本次范围内。
