# 第一批系统调用 v0.0.0：mmap / munmap / exit 草案

> 草案 — 2026-12-07
> **这是 draft，不是契约。** 未过编译 / 未过测试 / 未冷却，随时可被设计方一句话覆盖。
> 决策上下文在 git log；本文件只写第一批三个调用的 v0.0.0 形状。
>
> 关联：
> - `Docs/SparrowOS_user_call/direct_syscall_abi_draft.md`（rax 编码 / class / SysV 六参数）
> - `Docs/SparrowOS_user_call/user_program_profile_v0.0_draft.md`（v0.0 测试程序的构建约束）
> - `Docs/SparrowOS_user_call/user_elf_abi_v0.0.0_draft.md`（加载器侧的严格 ELF ABI）
> - `Docs/SparrowOS_user_call/user_process_exit_reap_draft.md`（exit/reap 实现标准）
> - `src/include/memory/AddresSpace.h`（v0.0.0 的页表落点）

---

## 0. 目标与阶段

**远景目标**：`<sys/mman.h>` 全量 ABI（`mmap/munmap/mprotect/mremap/msync/madvise`…）。

**v0.0.0 只做三个调用**，且只做最小切片：

| 调用 | nr | class | v0.0.0 能力 |
|---|---|---|---|
| `mmap` | 9 | `SHADOW` (1) | **只**立即分配匿名私有内存（`MAP_PRIVATE\|MAP_ANONYMOUS`） |
| `munmap` | 11 | `SHADOW` (1) | 释放 v0.0.0 mmap 建立的整段映射 |
| `exit` | 60 | `BLOCK` (2) | 带退出码进入 zombie，等外部收尸者 |

`mmap` 在 v0.0.0 一律**立即分配**物理页并建立 PTE：返回时映射已完整可用。

> **后续（0.0.1）**：匿名段改为 **#PF 懒分配**，本节“立即分配”降级为 0.0.0 的
> 历史行为，权威设计见 `ummu_fault_upcall_draft.md`。落地时 `syscall.cpp` 的
> `map_anon_pages` 会被删除，`mmap` 只建懒 anon proxy + 挂 `iv->fault`。

---

## 1. 三个调用的入口编码

按 `direct_syscall_abi_draft.md`（2026-12-19 去 class 位）：`rax[63:0]` 为完整 nr，
调用类型由 rodata 类型表按 nr 绑定；参数走 SysV `rdi, rsi, rdx, rcx, r8, r9`；返回 `rax`。
> 下表入口值为历史记录（旧高位编码）；现行入口即纯 nr（9 / 11 / 60），旧编码一律 `-ENOSYS`。

| 调用 | 入口 `rax` | 参数 |
|---|---|---|
| `mmap` | `0x4000000000000009` | `rdi=addr, rsi=length, rdx=prot, rcx=flags, r8=fd, r9=offset` |
| `munmap` | `0x400000000000000B` | `rdi=addr, rsi=length` |
| `exit` | `0x800000000000003C` | `rdi=status` |

> `exit` 永不返回，`rax` 返回语义不适用。

---

## 2. `mmap` v0.0.0

### 2.1 签名（libc 视角）

```c
void *mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset);
```

直接系统调用层返回：成功 = 页对齐的用户虚拟地址（非负）；失败 = `-errno`。
`MAP_FAILED` / `errno` 是 libc shim 的转换（`-errno` → `MAP_FAILED` + `errno`）。

### 2.2 v0.0.0 支持的子集

```c
flags 必须恰好包含:  MAP_PRIVATE | MAP_ANONYMOUS
prot  必须是 PROT_READ / PROT_WRITE / PROT_EXEC 的子集（可为 PROT_NONE）
fd    必须为 -1
offset 必须为 0
```

常量照抄 Linux：`PROT_READ=0x1`、`PROT_WRITE=0x2`、`PROT_EXEC=0x4`、`PROT_NONE=0`；
`MAP_SHARED=0x01`、`MAP_PRIVATE=0x02`、`MAP_FIXED=0x10`、`MAP_ANONYMOUS=0x20`。

### 2.3 校验与 errno

| 条件 | 返回 |
|---|---|
| `length == 0` | `-EINVAL` |
| `length` 向上取整到页时溢出，或 `addr+length` 越过用户低半区 | `-ENOMEM` |
| `addr != NULL` 且非页对齐 | `-EINVAL` |
| `prot` 含 RWX 之外的位 | `-EINVAL` |
| `flags` 缺 `MAP_ANONYMOUS` | `-EINVAL` |
| `flags` 同时有 `MAP_PRIVATE` 与 `MAP_SHARED`，或都没有 | `-EINVAL` |
| `flags` 含 `MAP_SHARED`（合法但 v0.0.0 不支持） | `-EOPNOTSUPP` |
| `flags` 含 `MAP_FIXED` / 其它已知扩展 | `-EOPNOTSUPP` |
| `flags` 含未知位 | `-EINVAL` |
| `fd != -1` 或 `offset != 0` | `-EINVAL` |
| 物理页分配失败 / 地址空间无空档 | `-ENOMEM` |

### 2.4 v0.0.0 语义

1. `length` 向上取整到 4K，得到 `npages`。
2. 由 `process_vm_table::alloc_available_space(npages*4K, 4K)` 在用户低半区
   吞一段**不与既有 interval 重叠**的区间（`addr` 只作提示，v0.0.0 可忽略；
   返回地址页对齐）。分配与 `insert_interval` 必须在同一写临界区完成。
3. **立即**分配 `npages` 个物理页，**整段清零**（匿名内存必须零初始化），
   以 `PROT_*` 与 U/S=1 映射进当前 `AddressSpace`。
4. 成功返回该虚拟基址；失败不留下任何映射/物理页（全有或全无）。

### 2.5 说明

- `addr` 非 NULL 时 v0.0.0 **不保证**落在该地址（不是 `MAP_FIXED`）；只校验页对齐。
- `MAP_PRIVATE|MAP_ANONYMOUS` 的写入是私有的；v0.0.0 无 fork/COW，等价于「一块私有匿名内存」。
- 清零按「字节区」处理（`ksetmem` 类），不属于宪法 §3.4 的对象构造问题。
- `PROT_EXEC` 允许；v0.0.0 不做 W^X 强制。

### 2.6 v0.0.0 明确不做

文件背衬、`MAP_SHARED`、`MAP_FIXED`、`MAP_NORESERVE`、`MAP_HUGETLB`、
`mremap`、`msync`、`madvise`、`mprotect`、COW。

### 2.7 file-backed 扩展边界（0.2.2 起，复用 nr=9 / class=1 SHADOW）

> v0.0.0 的「仅 `MAP_PRIVATE|MAP_ANONYMOUS`」仍是匿名路径的基线；下列扩展由
> 0.2.2 按 `vfs_0.2.2_tmpfs_mmap.md` 叠加，不改匿名语义、不新增调用号：

- **支持形态**：文件（仅普通 REG inode）`MAP_PRIVATE` 与 `MAP_SHARED`；
  `MAP_SHARED|MAP_ANONYMOUS` 仍 `-EOPNOTSUPP`，`MAP_FIXED` 仍 `-EOPNOTSUPP`，
  未知 flags/prot `-EINVAL`，`fd == -1` 的文件映射 `-EBADF`，目录 `-EINVAL`、
  设备/特殊 `-ENODEV`；`PROT_READ` 需读模式；`MAP_SHARED+PROT_WRITE` 需写模式
  （`-EACCES`），`MAP_PRIVATE+PROT_WRITE` 不要求 fd 可写。
- **背衬**：`MAP_PRIVATE` 绑 `private_file_t`（懒播种、不回写源 inode）；
  `MAP_SHARED` 直接绑 `inode_t` 页缓存（与 read/write/pread/pwrite 共用 chunk，
  写不扩展 `i_size`）。两者都只建 VMA/binding，不预建 PTE/chunk。
- **越 EOF（D7）**：允许映射超过文件最后页 / 空文件 / `offset>=i_size`；最后
  部分页 `[i_size,page_end)` 尾零合法；访问整页 `page_off >= i_size` 的文件页
  走 #PF 补页失败 → 杀当前进程（SIGBUS 下位替代，无信号投递）。
- **munmap/mprotect**：支持文件背衬整段/部分 unmap 与 mprotect（复用既有
  interval split + PTE/TLB 失效口径）。
- **仍不在本版**：`msync`（移出 0.2.2，后续切片再议）、swap、bdev、fork/COW；
  v0.0.0 的匿名 `MAP_PRIVATE` 行为（含 `MAP_SHARED` 拒绝位在匿名面）保持。

---

## 3. `munmap` v0.0.0

### 3.1 签名

```c
int munmap(void *addr, size_t length);
```

成功返回 `0`；失败返回 `-errno`。

### 3.2 校验

| 条件 | 返回 |
|---|---|
| `addr` 非页对齐 | `-EINVAL` |
| `length == 0` | `-EINVAL` |
| `addr+length` 溢出 / 越出用户低半区 | `-EINVAL` |
| 区间没有对应映射 | `-EINVAL` |
| **v0.0.0 限制**：区间不是某一次 `mmap` 的完整范围（部分 unmap / 跨映射） | `-EINVAL` |

> 「部分 unmap」是 POSIX 允许的，但 v0.0.0 先拒绝，标为**版本限制**，不是最终 ABI。
> 长远的全量实现要支持按页拆分。

### 3.3 语义

1. 找到该区间对应的 v0.0.0 映射。
2. 撤 PTE、`invlpg`（v0.0.0 单线程）。
3. 归还全部物理页。
4. 从进程 VMA 表删除该区间。
5. 成功返回 0；失败不改动任何状态（可回滚）。

### 3.4 说明

- v0.0.0 **不定义**访问已 unmap 地址的行为：不要拿它当验收项。
- `munmap` 不负责「把页换出」；它是真正的释放。

---

## 4. `exit` v0.0.0

### 4.1 签名

```c
void exit(int status);   // 直接层：rdi = status
```

`exit` **永不返回**；不产生 `rax` 结果。

### 4.2 v0.0.0 语义

1. 记录退出码（低 8 位是 POSIX `wait` 可见的状态；内核可保存完整 32 位），写入 `priv_ctx.rdi`。
2. **不释放正在使用的 `AddressSpace` / 页表 / 内核栈**：CR3 仍指着它，释放等于自杀；
   这些物理资源留给收尸者在任务离核后统一释放（见 `user_process_exit_reap_draft.md`）。
3. 当前 task 置 `zombie`，进入不可运行状态；保留 `task` 结构、退出码与待释放资源指针。
4. 调用调度器让出；之后该 task 不再被调度，等待外部收尸者（v0.0.0 = kshell / 内核 reaper）
   读取退出码并调用 `release_user_process(tid)` 销毁 `task` 与释放资源。
5. `wait4` 在 v0.0.0 **不暴露**；收尸由内核侧完成。

### 4.3 class 2（BLOCK）的含义

`exit` 是「以阻塞/终止为目的」的调用：在特权上下文里直接走调度器，不切影子。
它不会返回，所以 class 2 的「唤醒后返回」对它不适用。

### 4.4 说明

- v0.0.0 单进程单线程：`exit` 即终止整个用户进程；`exit_group` 暂不暴露。
- 退出码由 reaper 记录到内核日志，作为 v0.0.0 的验收观测点。

---

## 5. class 与执行路径（呼应 direct_syscall_abi）

| 调用 | class | 执行路径 |
|---|---|---|
| `mmap` | 1 SHADOW | 切特权影子上下文；分配物理页、清零、建 PTE |
| `munmap` | 1 SHADOW | 切特权影子上下文；撤 PTE、TLB、归还物理页 |
| `exit` | 2 BLOCK | 特权上下文直接走调度器；不返回 |

`mmap`/`munmap` 在影子上下文里分配/释放，满足 `LockDiscipline.md` §3.4.1
「raw body 禁分配、priv shadow 可分配」的边界。

---

## 6. v0.0.0 验收判据

用一段最小的静态用户程序跑完：

```c
void *p = mmap(NULL, 3 * 4096, PROT_READ | PROT_WRITE,
               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
// 1) p 页对齐、非 MAP_FAILED
// 2) 读 p[0..N) 全 0（零初始化）
// 3) 写 p[0..N) 再读回一致
// 4) munmap(p, 3*4096) == 0
// 5) munmap(p, 3*4096) 再调一次 == -EINVAL
// 6) exit(7)
```

通过判据：

- `mmap` 返回后物理页**已经**分配（可通过页计数观测）；
- 读未写过的字节为 0；
- `munmap` 后物理页归还（页计数回落到 mmap 前）；
- 重复 `munmap` 返回 `-EINVAL`，不破坏其它映射；
- `exit(7)` 后 task 进入 zombie，reaper 记录退出码 7，任务与页无泄漏。

---

## 7. 落地锚点（v0.0.0 实现路径）

- 页表：`AddressSpace::enable_low_half_vm_interval` / `disable_low_half_vm_interval`
  + `invalidate_tlb_of_VM_desc`。
- 物理页：`FreePagesAllocator`（FPA）取/还页；清零走已映射窗口。
- VMA：v0.0.0 的 `mmap` 直接用 `process_vm_table`：
  `alloc_available_space` 吞 VA → 建 anon interval/proxy → `insert_interval`。
  （早期若 UMMU 未接线，可临时用 `AddressSpace` 直映，但 `alloc_available_space`
  这条 VA 分配路径应保留在 `process_vm_table` 里，不要退回 per-process cursor。）
- zombie：`task::set_zombie` + 调度器；reaper 由 kshell 侧收。
- 入口：`user_abi_cpp_enter`（当前空桩）接 dispatcher；`mmap`/`munmap` 走 class 1，
  `exit` 走 class 2。

---

## 8. 待拍板

1. `mmap` 的 `addr` 提示：v0.0.0 完全忽略，还是「对齐且空闲就照给」？
2. `munmap` v0.0.0 只允许整段，还是直接做按页拆分（多花一点，但少一次限制）？
3. `exit` 退出码保存宽度：仅低 8 位，还是完整 32 位？
4. v0.0.0 的 `mmap` 返回地址是否固定从一个确定性 bump 区开始（便于测试/复现）？
