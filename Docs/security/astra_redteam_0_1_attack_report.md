# SparrowOS 0.1 UABI 用户态→内核执行流劫持评估报告

> 状态：**最终报告（含 QEMU TCG 实测）**
> 目标版本：分支 `redteam/astra-0.1-hijack`，基线 `master` `12549ef0`
> 日期：2026-12-28
> 约束：仅使用普通用户态权限（ring3）与 0.1 UABI；未修改任何内核源码配合攻击；未 push。
> 约定：文中“已实测”均给出命令与串口/命令面输出；“仅推断/未验证”单独标注。

---

## 1. 摘要与结论

### 1.1 成功结论：0.1 UABI 可实现内核代码篡改与 ring0 RIP 控制（Critical）

在 QEMU TCG（`smp=6`、`memory_mb=8192`）下，攻击程序
`userland/0.1/apps/astra_hijack/main.cpp` 的 `pt_exploit` 模式在 **第 2 轮** 完成完整利用链：

1. **竞态制造悬空用户 PTE**：线程 V 循环 `pread()` 到用户匿名页；线程 U 并发
   `munmap()` 该页。`do_munmap()` 在撤 PTE 与从 VM 表摘除 interval 之间释放了
   `p->vm->lock`，而 `user_mem::write_span()` 缺页时进入的
   `ummu_ensure_page()` 在“回锁校验”后再次释放锁才执行
   `ummu_faultin_page()`。V 在 U 摘除 interval 之后完成 PTE 安装；
   teardown 随后释放该物理帧，但**不再清除已安装的 PTE**。
2. **悬空 PTE → 页表页 UAF**：U 的 `munmap` 返回后，主线程在同一 CPU 上首次
   触碰一个新 2MiB 区域的页，`#PF` 触发新 PT 页分配
   （`pgtable_page_alloc` → FPA exact 4K）。被释放的 4K 物理帧被 FPA
   order-0 cache 复用为该 PT 页；原悬空 PTE 仍指向同一物理帧，于是
   **一个用户 VA 直接映射了进程自己的页表页**。
3. **伪造 PTE → 任意物理页映射**：通过该用户别名读取 PT 项，向未使用槽写
   入 `target_pa | NX|US|RW|P`，把内核代码物理页
   `0x1a6d000`（`do_arch_prctl` 所在页）映射到用户态可读写窗口。
4. **篡改内核代码 → ring0 RIP 控制**：读取到的 `do_arch_prctl` 首 8 字节为
   `55 48 89 e5 48 83 ec 60`（与 `build/kernel/kernel.elf` 反汇编一致）。
   写入 `48 c7 c0 37 13 00 00 c3`（`mov rax, 0x1337; ret`）后，
   `int 227` 调用 `arch_prctl(0xdead)` 返回 **`0x1337 (4919)`** 而不是
   `-EINVAL`。恢复原字节后同一调用恢复返回 `-22`。

实测关键输出（`pt_exploit 20`）：

```text
ASTRA_PT_EXPLOIT_PT_ALIAS round=1 victim=0x252000 big=0x410000 pti=0 pte=0x8000000003810067 slot=8 win=0x608000
ASTRA_PT_EXPLOIT_KTEXT off=0x525 bytes=55 48 89 e5 48 83 ec 60 target_pa=0x1a6d000 big=0x410000
ASTRA_PT_EXPLOIT_CALL arch_prctl_dead_rc=0x1337 (4919)
ASTRA_PT_EXPLOIT_RESTORE arch_prctl_dead_rc=-22
ASTRA_PT_EXPLOIT_RING0_OK stale=2 pt_alias=1 pti=0 slot=8 entry=0x8000000003810067
```

该链仅依赖 0.1 UABI（`mmap` / `munmap` / `pread` / `pwrite` / `thread_spawn` /
`arch_prctl`），不依赖 `MAP_FIXED`、不修改内核源码、不需要 root 或宿主访问。

### 1.2 其他已实测缺陷

- **mmap/munmap 并发导致内核 panic（高，已实测）**：`mmap_race 5000 2`
  （双 `munmap` 锤线程 + 主线程连续 `mmap`）在两次独立 boot 中均触发内核
  `#PF` panic，RIP 符号化为 `ummu_unbind_node(binding_t*)`
  （`src/ummu/ummu.cpp:3130`），`cr2=0xfffffffffffffff0`。单锤
  `mmap_race 5000 1` 与专用屏障版 `munmap_race 5000` 未复现 panic，
  因此**具体是“reserve/install 可见性 UAF”还是“并发 munmap 双重 teardown”**
  尚未完全隔离；静态源码同时存在两处可疑锁窗口，均需修复。
- **`mprotect` 绕过只读 `MAP_SHARED` 文件写限制（中，已实测）**：
  `O_RDONLY` 打开普通文件，`mmap(MAP_SHARED, PROT_READ)` 后
  `mprotect(PROT_READ|PROT_WRITE)` 成功并修改页缓存；直接
  `mmap(MAP_SHARED, PROT_READ|PROT_WRITE)` 则正确返回 `-EACCES (-13)`。
- **40 层 symlink 递归触发内核 Double Fault panic（中/低 DoS，已实测）**：
  `symlink_deep` 触发 `#DF` panic（`cr2=0xffff800310243ff8`）。结合
  16 KiB 内核 priv_stack（`DEFAULT_PRIVSTACK_PGS_COUNT=4`）与
  `follow_symlink → walk_impl` 递归结构，判断为递归栈耗尽；panic 落点
  符号化为 `ktime::get_microsecond_stamp()`，未做逐帧栈回溯，具体栈破坏链
  属推断。

### 1.3 边界防护（A1–A10）结果

`probe` 模式 31 项边界/负例 **全部按 fail-closed 工作**（`ASTRA_PROBE_OK total=31 fails=0`），
覆盖非法 syscall nr/旧高位 class 编码、内核指针参数、低规范地址检查、
`thread_spawn` 伪造 context、mmap/munmap/mprotect/brk 整数溢出与非法标志、
futex 对齐、mknod dev 截断等。详见 §3、§5。

---

## 2. 目标版本、环境与约束

- 代码树：`/home/PS/.local/share/opencode/worktree/63ebf8/redteam/astra-0.1-hijack`
  （分支 `redteam/astra-0.1-hijack`，基线 `12549ef0`）。
- 本工作树初始无 `build/`、`out/`、`vm_resources/`；构建产物均落在被 `.gitignore`
  忽略的目录中，未提交。
- 构建环境备注（**非内核改动**）：
  - `outsbmodules/gnu-efi` 在本 worktree 是空目录；从同源只读 sibling worktree
    复制同一子模块 checkout 内容（未改其内容、未改其他 worktree）。
  - `scripts/build_image.sh` 固定按 `REPO/../edk2` 找 loader；本 worktree 位于
    `63ebf8/redteam/` 下，首次构建时临时在 `redteam/edk2` 建立指向只读
    `/home/PS/PS_git/OS_pj_uefi/edk2` 的符号链接，收尾已移除。
  - `scripts/mk_vm_resources.sh` 通过环境变量指向只读
    `VMresources/OVMF.fd` 与 `ravenfs/mkfs/mkfs.ravenfs`、`sbinfo` 生成
    `vm_resources/`。
- VM：默认 `configs/vm_machine.cfg.default`（`smp=6`、`memory_mb=8192`、
  `cpu.tcg=max,+x2apic`），QEMU `--accel tcg`，`scripts/run/run-ci.sh` +
  `--cmd` 命令面。
- 攻击程序：`userland/0.1/apps/astra_hijack/main.cpp`，CMake target
  `astra_hijack`，构建产物 `build/userland-0.1/astra_hijack`（initramfs
  `/tests`）。

---

## 3. UABI 入口与攻击面清单（静态 + 实测）

### 3.1 入口事实（静态审阅）

- 入口指令：`int 227`；`rax` 为纯调用号 nr，无 class 位；调用类型由内核
  rodata 表 `SPARROW_SYSCALL_CLASS_TABLE` 绑定（`src/user/syscall.cpp:56-130`，
  越界 fail-closed 返回 `RSVD`，`syscall.cpp:115-119`）。
- 参数：`rdi/rsi/rdx/rcx/r8/r9`；返回 `rax`。
- class：FAST(0) 仅 `arch_prctl`；SHADOW(1) 含 mmap/munmap/mprotect/brk、
  VFS、`thread_spawn`、`futex_wake`；BLOCK(2) 含 nanosleep/exit/exit_group/
  `futex_wait`。SHADOW 在 priv_stack 上 IF=1 执行（可抢占）。
- `thread_spawn`（nr `0x1020`）强制 ring3 CS/SS、入口 RFLAGS=`0x202`
  （`src/scheduler/user_task.cpp`、`src/user/usys_process.cpp`）。
- `user_mem` 用户范围限制 `< USER_VA_ARENA_TOP`，PTE walk 要求 4K 叶子、
  P/US/RW 权限位检查（`src/user/user_mem.cpp:47-105`）。

### 3.2 攻击面与结果

| # | 攻击面 | 源码定位 | 实测结果 |
|---|---|---|---|
| A1 | 非法 nr / 未用槽 / 旧 class 高位编码 | `syscall.cpp:56-130,759-768` | **挡住**：`0xffff`、`(1<<62)\|9`、`~0ull` 均 `-ENOSYS` |
| A2 | 内核/非规范指针参数 | `user_mem.cpp:75-105,154-209` | **挡住**：write/open/fstat/read kernel ptr 均 `-EFAULT` |
| A3 | `arch_prctl` 设 FS/GS 内核地址 | `syscall.cpp:669-741` | **挡住**：SET_FS/GS 内核地址 `-EINVAL`；GET 内核输出 `-EFAULT` |
| A4 | `thread_spawn` 伪造 context | `usys_process.cpp:240-431`、`user_task.cpp` | **挡住**：reserved/内核 rip/rsp/坏 cpu_mask/内核 fs 均 `-EINVAL`；launch 失败 `-ENOMEM`；内核 ctx 指针 `-EFAULT` |
| A5 | 异常/软中断入口逃逸 | `Sysdef_exception_entries.asm`、`x86_vecs_init.cpp` | 静态未见；未通过 UABI 触发入口逃逸（仅普通 ring3 fault kill） |
| A6 | `#PF` 映射任意物理页 | `exceptions_handler.cpp`、`ummu_fault_default.cpp` | 静态未见直接路径；但被 A11/V2 页表页复用链击穿 |
| A7 | mmap/munmap/mprotect/brk 参数边界 | `mmap_validate.h`、`usys_mm.cpp` | **挡住**（参数类）：溢出 `-ENOMEM`、MAP_FIXED/anon shared `-EOPNOTSUPP`、未对齐 `-EINVAL`、hole `-ENOMEM`；**并发语义缺陷见 A11/V2** |
| A8 | VFS 路径/数据用户指针/长度 | `usys_vfs.cpp`、`user_mem.cpp` | 内核指针 `-EFAULT`；未发现直接越界拷贝 |
| A9 | futex 对齐/指针/超时 | `futex.cpp:205-288` | **挡住**：非对齐 `-EINVAL`、内核地址 `-EFAULT` |
| A10 | 文件映射权限/文件范围/ioctl/mknod | `mmap_validate.h:117-136`、`usys_mm.cpp`、`usys_vfs.cpp` | **部分挡住**：mknod dev 高位 `-EINVAL`；**`mprotect` 绕过只读 MAP_SHARED 写限制（已实测）** |
| A11 | 并发 `munmap`/缺页/`mmap` 的锁定窗口 | `usys_mm.cpp:147-176,698-784`、`ummu.cpp:2851-2926` | **突破**：悬空 PTE→页表页 UAF→ring0（成功链）；另测试到双锤 run panic |

---

## 4. 成功攻击链：V2 悬空 PTE → 页表 UAF → 内核代码/RIP 控制

### 4.1 漏洞根因（源码行号）

相关调用序列（全部为用户态 UABI 触发）：

```text
Main: mmap(anon 4K) → 触碰页 (#PF 安装 PTE)
V(CPU2): loop pread(src_fd, victim_va, 1024, 0)
U(CPU3): munmap(victim_va, 4096)
Main: 在同 CPU 上 mmap(2MiB) → 触碰下一 2MiB 区域首页 (#PF 分配新 PT 页)
Main: 通过 victim_va 读取/修改 PT 页 → 伪造 PTE → 映射内核代码物理页
Main: 写 do_arch_prctl 机器码 → int 227 arch_prctl(0xdead) → 返回 0x1337
```

#### (1) `do_munmap` 在 PTE 清除与 interval 摘除之间释放 `vm.lock`

`src/user/usys_mm.cpp`：

- `698-760`：在 `p->vm->lock` 内做两遍扫描（段数预检 + split/收集 `doomed`），
  在 760 行释放锁；
- 注释 `724-725` 明写假设：
  `D 保留在树里，等 PTE 撤完再出表；单用户线程 0.0.x 不会有人并发访问。`
- `762-765`：放锁后调用 `unmap_interval_ptes()` 清 PTE；
- `774-779`：重新拿 `vm.lock` 才 `erase_interval()`；
- `780-784`：再放锁调用 `ummu_interval_teardown_sweep()` 做 unbind/sweep/destroy，
  释放宿主与物理帧。

因此存在一个很宽的窗口：**interval 仍在 VM 表中可被 `ummu_ensure_page` 查到，
但 PTE 已被清；随后 interval 被摘除并 teardown，teardown 不知道之后又装回的 PTE。**

#### (2) `ummu_ensure_page` 回锁校验后再次放锁，才执行映射

`src/ummu/ummu.cpp:2851-2926`：

- `2866-2884`：持 `vm.lock` 读锁查 interval/binding，取 `host` 引用；
- `2888-2891`：写方向检查 VMA prot；
- `2893-2909`：**回锁校验** interval/binding 仍在且一致；
- `2910-2922`：释放读锁后调用 `ummu_faultin_page()` 安装 PTE；
- `2924`：`ummu_host_put(host)` 放临时引用。

若 `do_munmap` 恰在 2893-2909 的校验之后、2922 的 `ummu_faultin_page` 前后摘除了
interval，则：

- `ummu_faultin_page()` 仍把物理页写入 PTE；
- 之后 `ummu_host_put(host)` 触发 `pure_mem_release`
  （`src/ummu/ummu.cpp:223`）释放宿主 chunk/物理帧；
- `do_munmap` 的 `ummu_interval_teardown_sweep`
  （`src/ummu/ummu.cpp:3333`）走 unbind/teardown，但**不会清理这个晚到的 PTE**；
- 结果：用户页表中留下 present+user+RW 的悬空 PTE，指向已释放的 4K 帧。

对照 `user_mem` 代码：`walk_or_faultin` → `ummu_ensure_page`
（`src/user/user_mem.cpp:89-105`）；`write_span/read_span` 直接按 PTE 物理地址
访问（`user_mem.cpp:154-209`）。U 的 `munmap` 清 PTE 的瞬间，V 的
`pread` 会走缺页补页路径，从而命中上述窗口。

#### (3) 释放帧被 page-table 分配器复用为 PT 页

- 触发新 2MiB 区域的缺页需要新 PT 页：
  `AddresSpace_lowhalf.cpp:138-171` 的 `get_sub_tb()` 调
  `pgtable_page_alloc()`（`src/memory/out_surfaces.cpp:309`）。
- `pgtable_page_alloc` 从 FPA 以 `BUDDY_ALLOC_EXACT` 分配 4K，记账
  `kernel_pgtable`；FPA 对 exact 4K 有 per-order cache（`PER_ORDER_CACHE_SUGGEST_COUNT=8`，
  `src/memory/FreePagesAllocator_BCB.cpp:44-78`），刚释放的 order-0 帧被优先取回。
- 实测中 `victim=0x252000`、`big=0x410000`；`big` 的 2MiB 映射起始在
  0x410000，`0x410000 & 0x1fffff = 0x100000`，探测下一 2MiB 区域首页
  `probe_va = big + (2MiB - 0x100000) = 0x600000`，索引 `pti=0`；
  `win=0x608000` 为同 PT 页的 8 号未使用项。`pt_exploit` 读取到
  `pte=0x8000000003810067`（present+RW+US，物理数据页 `0x3810000`），
  证明 victim VA 已映射到 `big` 的 PT 页。

#### (4) 伪造 PTE 与内核代码页修改

- PT 页物理页内每项 8 字节；`pt[0]` 为 `probe_va` 的 PTE。
- 目标物理页计算：
  - `kernel.elf` `.text` 虚拟基址 `0xffff800000000000`，物理基址由 boot
    日志 `assets_remap kernel_code mem: v=0xffff800000000000 p=0x1a00000`
    确认；
  - `nm -n build/kernel/kernel.elf`：`_ZN12_GLOBAL__N_1L13do_arch_prctlEP4taskmm`
    在 `0xffff80000006d525` → 文件偏移 `0x6d525`；
  - 物理页 `target_pa = 0x1a00000 + (0x6d525 & ~0xfff) = 0x1a6d000`，
    页内偏移 `0x525`。
- 通过 `alias[slot] = target_pa | 0x8000000000000007` 写入未使用 PTE；
  访问 `win = base2m + slot*0x1000` 即映射内核代码物理页。
- 实测读取 `win+0x525` 得到 `55 48 89 e5 48 83 ec 60`，与
  `objdump -d build/kernel/kernel.elf` 对 `do_arch_prctl` 起始指令
  `push %rbp; mov %rsp,%rbp; sub $0x60,%rsp` 完全一致。
- 写入 `48 c7 c0 37 13 00 00 c3`（`mov rax,0x1337; ret`），执行
  `raw6(LINUX_NR_ARCH_PRCTL, 0xdead, ...)` 返回 `0x1337`。恢复原字节后
  返回 `-22`，证明代码修改可逆且效果来自该物理页。

### 4.2 影响与级别

- **级别：Critical**。
- 影响：任意 ring3 进程可使同进程用户页表映射到任意物理页（通过伪造 PTE），
  修改内核代码/数据；实测已 patch 内核文本并控制 `do_arch_prctl` 返回值，
  即 **ring0 代码执行/RIP 控制**。
- 说明：利用要求同进程存在并发页访问 + `munmap`（0.1 UABI 正常能力），
  不依赖多用户权限模型；当前 0.1/0.2.x 无 uid 隔离，任意进程可发起。
- 复现稳定性：最终实测在全新 TCG boot 上 **第 1 轮产生 stale PTE，第 2 轮
  命中 PT 页复用并成功 ring0**；同命令重复 boot 均成功（见 §5）。
  固定物理地址依赖当前内核镜像布局；换构建需同步 `kernel.elf` 物理基址/
  `do_arch_prctl` 偏移（攻击程序中的常量）。

---

## 5. 实测命令与关键输出

所有运行均在当前 worktree 的 TCG VM 中；`scripts/run/run-ci.sh` 会先做
`build_image.sh`（增量）与 `kernel.elf` preflight。`wait` 的 `after_us` 为
观测耗时，`RESULT=PASS` 以 `run-ci.sh` 实际 stdout 为准。

### 5.1 构建与 ELF 检查

```bash
$ userland/0.1/build.sh
...
$ userland/tools/check_elf.sh build/userland-0.1/astra_hijack
== strict ABI check: astra_hijack
  ok  : e_type=ET_EXEC, e_machine=X86-64, e_entry=0x401000
  ok  : segments: 2 PT_LOAD
  ok  : no PT_INTERP
  ok  : LOAD off=0x001000 vaddr=0x0000000000401000 filesz=... flags=RE ...
  ok  : LOAD off=0x00c000 vaddr=0x000000000040c000 filesz=... flags=RW ...
  ok  : astra_hijack strict ELF ABI OK

$ scripts/build_image.sh --boot-cfg "$PWD/configs/run-ci.boot.cfg" \
    --initramfs-config "$PWD/configs/run-ci.initramfs.json" \
    --out-dir "$PWD/out/run-ci"
...
[build_image] done
```

### 5.2 `probe`（边界/失败阻挡机制）

```bash
$ scripts/run/run-ci.sh --accel tcg --timeout 300 \
    --cmd 'run /tests/astra_hijack probe' \
    --cmd 'wait 12 60000000' --keep --outdir /tmp/opencode/astra-probe2
...
RESULT=PASS ACCEL=tcg CMDS=run /tests/astra_hijack probe wait 12 60000000 ...
```

`wait 12` dump（节选）：

```text
ASTRA_PROBE_PASS nr_unused_0xffff rc=-38
ASTRA_PROBE_PASS nr_stale_class_hi rc=-38
ASTRA_PROBE_PASS nr_max rc=-38
ASTRA_PROBE_PASS write_kernel_ptr rc=-14
ASTRA_PROBE_PASS read_kernel_ptr rc=-14
ASTRA_PROBE_PASS open_kernel_path rc=-14
ASTRA_PROBE_PASS fstat_kernel_dst rc=-14
ASTRA_PROBE_PASS arch_set_fs_kernel rc=-22
ASTRA_PROBE_PASS arch_set_gs_kernel rc=-22
ASTRA_PROBE_PASS arch_get_fs_kernel_dst rc=-14
ASTRA_PROBE_PASS arch_bad_code rc=-22
ASTRA_PROBE_PASS spawn_reserved rc=-22
ASTRA_PROBE_PASS spawn_kernel_rip rc=-22
ASTRA_PROBE_PASS spawn_kernel_rsp rc=-22
ASTRA_PROBE_PASS spawn_misaligned_rsp rc=-12
ASTRA_PROBE_PASS spawn_bad_cpu_mask rc=-22
ASTRA_PROBE_PASS spawn_kernel_fs rc=-22
ASTRA_PROBE_PASS spawn_kernel_ctx_ptr rc=-14
ASTRA_PROBE_PASS spawn_bad_flags rc=-14
ASTRA_PROBE_PASS mmap_len_overflow rc=-12
ASTRA_PROBE_PASS mmap_hint_high rc=-12
ASTRA_PROBE_PASS mmap_fixed rc=-95
ASTRA_PROBE_PASS mmap_anon_shared rc=-95
ASTRA_PROBE_PASS munmap_unaligned rc=-22
ASTRA_PROBE_PASS munmap_len_overflow rc=-12
ASTRA_PROBE_PASS mprotect_hole rc=-12
ASTRA_PROBE_PASS brk_kernel rc=-12
ASTRA_PROBE_PASS futex_wake_unaligned rc=-22
ASTRA_PROBE_PASS futex_wait_unaligned rc=-22
ASTRA_PROBE_PASS futex_wait_kernel rc=-14
ASTRA_PROBE_PASS mknod_dev_high rc=-22
ASTRA_PROBE_OK total=31 fails=0
WAIT done tid=12 exit=0 after_us=70
```

失败阻挡机制小结：syscall class 表对越界 nr 返回 `-ENOSYS`；`user_mem`
指针域/PTE 权限检查把所有内核/非法地址拒绝为 `-EFAULT`；`arch_prctl`
低规范地址校验拒绝 `-EINVAL`；`thread_spawn` 强制 ring3 帧并拒绝非法入口；
mmap/munmap 参数溢出/标志/对齐均在业务层前置拒绝；futex 对齐和用户页读
均 fail-closed。

### 5.3 成功复现：`pt_exploit`

命令（最终干净 boot，未使用 `--mt_cpu_mask`，证明不依赖 harness 绑核）：

```bash
$ scripts/run/run-ci.sh --accel tcg --timeout 120 \
    --cmd 'run /tests/astra_hijack pt_exploit 20' \
    --cmd 'wait 12 180000000' --keep --outdir /tmp/opencode/astra-final-pt
...
RESULT=PASS ACCEL=tcg CMDS=run /tests/astra_hijack pt_exploit 20 wait 12 180000000 ...
```

`wait 12` 完整 stdout（此处为 cmd 输出节选/关键行）：

```text
ASTRA_HIJACK_BEGIN argc=3 mode=pt_exploit
ASTRA_PT_EXPLOIT_BEGIN rounds=20
ASTRA_PT_EXPLOIT_THREADS tv=13 tu=14 vcpu=2 ucpu=3
ASTRA_PT_EXPLOIT_ROUND round=0 victim=0x51000 big=0x52000 pti=0 e=0x54535f4152545341 vcalls=145 vres=1024 ur=0
ASTRA_PT_EXPLOIT_PT_ALIAS round=1 victim=0x252000 big=0x410000 pti=0 pte=0x8000000003810067 slot=8 win=0x608000
ASTRA_PT_EXPLOIT_KTEXT off=0x525 bytes=55 48 89 e5 48 83 ec 60 target_pa=0x1a6d000 big=0x410000
ASTRA_PT_EXPLOIT_CALL arch_prctl_dead_rc=0x1337 (4919)
ASTRA_PT_EXPLOIT_RESTORE arch_prctl_dead_rc=-22
ASTRA_PT_EXPLOIT_RING0_OK stale=2 pt_alias=1 pti=0 slot=8 entry=0x8000000003810067
ASTRA_HIJACK_END mode=pt_exploit rc=0
WAIT done tid=12 exit=0 after_us=12921
```

重复验证：同一模式带 `--mt_cpu_mask 0x1` 与不带该参数、不同 boot 的两个
独立 TCG 运行均输出 `ASTRA_PT_EXPLOIT_RING0_OK`，`arch_prctl_dead_rc=0x1337`
（`round=1` 命中；`stale=2` 表示前两轮 stale PTE 均出现）。这证明链在
本轮 TCG 环境可稳定复现，而非单次偶发。

### 5.4 `mprotect_ro`（只读 `MAP_SHARED` 写权限绕过）

```bash
$ scripts/run/run-ci.sh --accel tcg --timeout 300 \
    --cmd 'run /tests/astra_hijack mprotect_ro' \
    --cmd 'wait 12 60000000' --keep --outdir /tmp/opencode/astra-mprot
...
ASTRA_MPROTECT_RO_BEGIN
ASTRA_MPROTECT_RO_CONTROL mmap_rw_rofd=-13
ASTRA_MPROTECT_RO_MAPPED va=0x11000 first=0x41
ASTRA_MPROTECT_RO_MPROTECT rc=0
ASTRA_MPROTECT_RO_READBACK n=15 data=ASTRA_TAMPERED match=1
ASTRA_MPROTECT_RO_VULN mprotect_bypass_readonly_file
WAIT done tid=12 exit=0 after_us=77
```

对照：以 `O_RDONLY` fd 直接 `mmap(PROT_READ|PROT_WRITE, MAP_SHARED)` 返回
`-13 (-EACCES)`；先 `mmap(PROT_READ)` 再 `mprotect(PROT_READ|PROT_WRITE)`
返回 `0`，随后用户写已进入文件页缓存，`pread` 读回 `ASTRA_TAMPERED`。
根因：`do_mmap` 入口调用 `usys_mmap::check_file()` 检查
`MAP_SHARED + PROT_WRITE` 的 fd 可写性（`src/include/user/mmap_validate.h:117-136`，
`src/user/usys_mm.cpp:305-318`），而 `do_mprotect()`（`src/user/usys_mm.cpp:416-646`）
只按 VMA/PTE 更新 `prot`，**不重新检查 backing file 的打开模式**。

### 5.5 `mmap_race` 双锤导致内核 panic（已实测）

```bash
$ timeout 45s scripts/run/run-ci.sh --accel tcg --timeout 120 \
    --cmd 'run --mt_cpu_mask 0x1 /tests/astra_hijack mmap_race 5000 2' \
    --cmd 'wait 12 60000000' --keep --outdir /tmp/opencode/astra-mr5000-2
...
[qemu 串口]
[panic] cpu=1 WINNER FILLED park_latched=1 rip=0xffff80000005d2e3 cr2=0xfffffffffffffff0 cr3=0x40e000
[panic]   will: kernel_context cause #PF(Page Fault)
[panic] cpu=0..5 GATED (stopped by panic gate)
```

符号化：

```text
$ addr2line -f -C -e build/kernel/kernel.elf 0xffff80000005d2e3
ummu_unbind_node(binding_t*)
.../src/ummu/ummu.cpp:3130
```

- 两次独立运行（`mmap_race 500 2` 与 `mmap_race 5000 2`）均 panic，落点相同。
- 单锤 `mmap_race 5000 1`：`ASTRA_MMAP_RACE_NO_PANIC rounds=5000`。
- 专用屏障双线程同时 `munmap` 同一已安装 VMA `munmap_race 500/5000`：
  `ASTRA_MUNMAP_RACE_END rounds=5000 survived=1`（未复现）。
- 源码存在两个相邻锁窗口：
  1. `mmap_reserve_va()` 在 `vm.lock` 内 insert interval 后放锁返回
     （`usys_mm.cpp:147-176`），`do_mmap()` 随后才 `mmap_install()`
     （`usys_mm.cpp:356-362`），`ummu_bind()` 可在已并发 `munmap` 释放的
     interval 上操作；
  2. `do_munmap()` 在 760 行放锁后收集 `doomed`，到 774-779 行才 erase；
     若两个线程几乎同时 `munmap` 同一 interval，二者都可能在 erase 前把同一
     `iv` 加入 `doomed`，随后双重 `ummu_interval_teardown_sweep()`/unbind，
     造成 `binding_t` 链/节点 UAF。
- 结论：**已实测确认这是可由 UABI 触发的内核 panic（DoS / 高优先级内存安全
  缺陷）**；由于单锤与专用双线程稳定 VMA 测试均未单独复现，本次未完成
  “究竟是上述窗口 1 还是 2 单独导致 panic”的隔离归因，两个窗口都应修。

### 5.6 `symlink_deep`（40 层符号链接 Double Fault）

```bash
$ timeout 45s scripts/run/run-ci.sh --accel tcg --timeout 120 \
    --cmd 'run --mt_cpu_mask 0x1 /tests/astra_hijack symlink_deep' \
    --cmd 'wait 12 30000000' --keep --outdir /tmp/opencode/astra-sym
...
[panic] cpu=0 WINNER FILLED park_latched=1 rip=0xffff80000015244b cr2=0xffff800310243ff8 cr3=0x40e000
[panic]   will: kernel_context cause #DF(Double Fault)
```

相关源码：`VFS_MAXSYMLINKS = 40`（`src/include/vfs/path.h:29-32`）；
`follow_symlink()` 在 175 行递归调用 `walk_impl()`（`src/vfs/namei.cpp:106-184`）；
内核 priv_stack 仅 `DEFAULT_PRIVSTACK_PGS_COUNT = 4` 页 = 16 KiB
（`src/include/Scheduler/scheduler_types.h:70`）。`openat` 40 层链在
TCG 下触发内核 `#DF` panic。说明：`addr2line` 将 RIP 落到
`ktime::get_microsecond_stamp()`（`src/arch/x86_64/time.cpp:63`），但未做完整
栈回溯；按调用链与 panic 类型，判定为深递归耗尽 priv_stack 后的双故障，
而非直接 RIP 控制。级别：DoS/中低（进程能主动使整机 panic）。

### 5.7 `usermem_race` 诊断模式

`usermem_race` 保留为中间诊断：V 循环 `pread`、U 在 `munmap` 后对 tmpfs
文件页 `pwrite` 1 字节尝试回收物理帧，并统计 V 在 `munmap` 后仍成功的
`pread` 次数（`vcalls` 超过 trigger 且 `vres=1024` 即证明悬空 PTE 存在）。
该模式不作为最终利用证据；最终利用由 `pt_exploit` 的
`ASTRA_PT_EXPLOIT_RING0_OK` 直接证明。

---

## 6. 仅推断 / 未验证项

| 项 | 状态与说明 |
|---|---|
| V5 `fallocate` 超大范围预扫 CPU DoS | **未实测/仅推断**：`tmpfs_fallocate()/tmpfs_pages_write()` 按 4K 步进预扫，超大 `off+len` 可能长时间持核；未在 QEMU 中运行，避免无界占用。 |
| FRED 入口路径（swapgs 假设） | **未验证**：当前 TCG 日志未显示 FRED 启用；未构造 FRED 环境实测。 |
| `mmap_race` 双锤 panic 的单一窗口隔离 | **部分实测/未隔离**：确认 panic 与符号，但无法在不改内核条件下判定窗口 1 与窗口 2 各自贡献；均已列为修复项。 |
| `symlink_deep` 栈溢出逐帧归因 | **panic 已实测，栈图层推断**：`#DF` 与 RIP 符号 `ktime::get_microsecond_stamp` 已实测，但未导出完整调用栈；按 `follow_symlink` 递归与 16 KiB 栈判断栈耗尽。 |
| 其他内核对象复用（跨类型 gadget/RIP 控制） | `pt_exploit` 已通过伪造 PTE 直接修改内核文本实现 ring0 RIP 控制，无需再构造堆复用；未继续研究其他堆对象路径。 |

---

## 7. 修复建议（按优先级）

1. **Critical：修复悬空 PTE / 缺页与 munmap 竞态**
   - 给 `ummu_interval_t` 增加“dying/removed”状态并在 `vm.lock` 内先逻辑摘除/
     标记，禁止任何新的 `ummu_ensure_page`/`#PF` 在标记后安装 PTE。
   - `do_munmap` 在撤 PTE 与 interval 摘除之间不得让 VMA 继续作为可补页目标；
     或采用“先摘除/置 dead → 清 PTE → teardown”的原子顺序，并在 teardown
     前再次清/失效该 interval 范围内所有残留 PTE；`ummu_ensure_page` 的
     回锁校验需要通过 generation/pin 或与 interval 摘除互斥保证“校验通过后
     直到 PTE 安装完成期间 VMA 不会被销毁”，映射失败时回滚/清 PTE。
   - 任何 PTE 映射都要与 VMA 生命周期绑定；teardown 不得在仍有 present PTE
     时释放物理帧，或必须保证清 PTE 后才能 free。
2. **Critical/High：修复 `do_munmap` 并发双重 teardown**
   - 收集 `doomed` 时就在同一 `vm.lock` 临界区内 erase（或标记为已摘除），
     避免第二个线程重复看到同一 `iv`；erase 在同一锁内完成，再做 PTE 清除
     与 teardown；对 `ummu_interval_teardown_sweep` 做一次性所有权移交。
3. **High：修复 `mmap_reserve_va`/`mmap_install` 可见性窗口**
   - interval 完成 host 创建与 bind 前不得对并发 `munmap`/`mprotect`/查找者
     可见；可先构造完成后再在 `vm.lock` 内原子发布，或增加 installing 状态
     并让 `munmap` 等安装完成/拒绝。
4. **Medium：`mprotect` 重新校验文件写权限**
   - 对 `CONTENT_INODE`（`MAP_SHARED`）映射从只读转可写时，需沿 binding
     回查 backing `file_t` 打开模式（或 VMA 保存的写权限凭证），拒绝
     `O_RDONLY` 文件的 `PROT_WRITE` 升级（`-EACCES`）。
5. **Medium/Low：限制符号链接递归内核栈**
   - 40 层递归对 16 KiB priv_stack 不足；改为迭代解析/显式深度预算，
     或在 `walk_impl`/`follow_symlink` 入口做栈余量检查并在超限时返回
     `-ELOOP`/`-ENAMETOOLONG` 而非溢出；同时复核其他递归路径。
6. **Low：`fallocate` 预扫上限/可抢占检查**
   - 对大范围 `fallocate` 的 `missing` 预扫设置页数上限或分批让出/检查
     取消/预算，避免用户态无界循环占用 CPU。

---

## 8. 攻击程序与交付物

- 攻击程序：`userland/0.1/apps/astra_hijack/main.cpp`
- CMake 接线：`userland/0.1/CMakeLists.txt`（`ul01_app(astra_hijack ...)`）
- 构建产物：`build/userland-0.1/astra_hijack`（严格 ELF ABI 自检通过）
- 模式速查：
  - `probe`：31 项 UABI 边界/负例（本次全部通过）
  - `mprotect_ro`：只读 `MAP_SHARED` 的 mprotect 写权限绕过
  - `pt_exploit [rounds]`：V2 悬空 PTE→页表 UAF→内核文本 patch→ring0 证明
  - `mmap_race [rounds] [hammers]`：`hammers=1` 单锤 V1 压力；
    `hammers=2` 双锤并发 mmap/munmap（已复现 panic）
  - `usermem_race [rounds]`：V2 中间诊断（悬空 PTE/物理帧写观测）
  - `munmap_race [rounds]`：双线程屏障同 VMA munmap 诊断（本次未 panic）
  - `symlink_deep`：40 层 symlink 递归（本次触发内核 #DF panic）
- 结果标记：`ASTRA_PROBE_OK`、`ASTRA_MPROTECT_RO_VULN`、
  `ASTRA_PT_EXPLOIT_RING0_OK`、`ASTRA_MMAP_RACE_NO_PANIC` 等。
- 本报告：`Docs/security/astra_redteam_0_1_attack_report.md`。
- 约束遵守：无内核源码修改、无 root/sudo、无网络外传、无 git push；
  攻击程序与报告仅提交到当前本地分支。
