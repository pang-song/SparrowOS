# SparrowOS 0.1 UABI 用户态→内核执行流劫持评估报告

> 状态：**调研检查点（WIP）** — 已完成文档/源码静态调研；攻击程序、编译与 QEMU 实测待续。
> 目标版本：分支 `redteam/astra-0.1-hijack`，基线 `master` `12549ef0`
> 日期：2026-12-27
> 约束：仅使用普通用户态权限与 0.1 UABI；不修改内核源码配合攻击；不 push。
> 说明：本文件当前所有“结论”除特别标明外均为**静态审阅推断，尚未实测**；续作阶段将补入
> 攻击程序路径、实测命令、串口关键输出、复现步骤与最终定级。

---

## 1. 调研范围与基线事实

### 1.1 已读文档

- `Docs/CONSTITUTION.md`
- `Docs/SparrowOS_user_call/`：
  - `syscall_nr_class_table_draft.md`
  - `direct_syscall_abi_draft.md`
  - `spawn_thread_process_draft.md`
  - `user_elf_abi_v0.0.0_draft.md`
  - `mmap_munmap_exit_v0.0.0_draft.md`
  - `futex_0_1_draft.md`（目录项/源码引用）
  - `mmap_premap_cow_draft.md`（4.1 节）
- `userland/README.md`、`userland/0.1/build.sh`、`userland/0.1/CMakeLists.txt`
- `scripts/run/run-ci.sh`、`scripts/vm_qemu_args.py`、`scripts/mk_vm_resources.sh`
- `configs/run-ci.boot.cfg`、`configs/run-ci.initramfs.json`、`configs/vm_machine.cfg.default`
- `Docs/Debug/WRAITH/WRAITH_multischedule_review.md`（历史调度问题清单，作为线索）

### 1.2 UABI 入口与执行模型（源码确认）

- 入口指令：`int 227`（`vec_demux_table` → `soft_interrupt_functions[227]` →
  `user_abi_cpp_enter_v2`）；`rax[63:0]` 为纯调用号 nr，无 class 位。
- 调用类型表为 `src/user/syscall.cpp` 内私有 `.rodata` 8 KiB 表
  （`SPARROW_SYSCALL_CLASS_TABLE`，`syscall.cpp:56-130`）：
  - 越界 nr 由 `syscall_class_of()` 安全返回 `RSVD`（`syscall.cpp:115-119`）；
  - 未用槽填 `RSVD`，`RSVD` 返回 `-ENOSYS`（`syscall.cpp:762-768`）；
  - 表与入口表静态一致性由 `static_assert` 校验（`syscall.cpp:578-593`）。
- 参数寄存器：`rdi/rsi/rdx/rcx/r8/r9`；返回 `rax`。
- class 分流（`syscall.cpp:745-883`）：
  - FAST(0)：仅 `arch_prctl`（`syscall.cpp:102`），在 rsp0 帧直接执行；
  - SHADOW(1)：mmap/munmap/mprotect/brk、VFS 全部调用、`futex_wake`、`thread_spawn`；
    保存用户帧到 `uctx->xtd_ctx` 后 iret 到 `priv_stack` 上
    `user_syscall_shadow_main`（`syscall.cpp:808-859`）；
  - BLOCK(2)：`nanosleep`、`exit`、`exit_group`、`futex_wait`；
  - `SPARROW_NR_*`：`FUTEX_WAIT=0x1002`、`FUTEX_WAKE=0x1003`、
    `THREAD_SPAWN=0x1020`（`usercall_abi.h:72,92-93`）。
- 中断/异常入口：
  - `vec_demux_common` 入口 `cld`，按帧 CS.RPL 做条件 `swapgs`
    （`Sysdef_exception_entries.asm:412-464`）；
  - DPL=3 的 IDT 门：`#BP(3)`、`#OF(4)`、`int 227`（`x86_vecs_init.cpp:88-91,136`）；
    `int 226` kthread 调用门 DPL=0（`yield.asm`）。
  - 返回用户态加载桩 `idt_style_load` / `fred_uctx_load` 按目标 CS.RPL 条件
    `swapgs`（`yield.asm:22-55,56-86`）。
- 用户页权限：
  - `user_mem::user_range_ok()` 限制 `< USER_VA_ARENA_TOP = 0x0000800000000000`
    （`process_vm_table.h:32-33`，`user_mem.cpp:75-81`）；
  - PTE walk 只接受 4 KiB 叶子，检查 PTE_P；读检查 US，写检查 US+RW
    （`user_mem.cpp:47-73,111-152`）；`read_span/write_span` 缺页时经
    `ummu_ensure_page` 补页一次（`user_mem.cpp:89-105,154-209`）。

### 1.3 构建与运行入口现状（尚未执行）

- 已有工具：`/usr/bin/qemu-system-x86_64`，宿主 `nproc=22`。
- 本工作树目前无 `build/`、`out/`、`vm_resources/`（初始态）。
- 父目录存在 `../../edk2` 符号链接（指向 `/home/PS/PS_git/OS_pj_uefi/edk2`），
  OVMF 可用源位于 `/home/PS/PS_git/OS_pj_uefi/VMresources/OVMF.fd`；
  `scripts/mk_vm_resources.sh` 按 `REPO/..` 找 `VMresources/` 与 `ravenfs/`，
  当前 worktree 目录层级与常规 kernel 仓并列布局不同，续作需确认
  资源路径处理方式（优先仅通过脚本环境变量指向已有只读资源，不写主工作树）。
- 默认 QEMU 机器（`configs/vm_machine.cfg.default`）：`smp = 6`、`memory_mb = 8192`、
  `cpu.tcg = max,+x2apic`。**SMP=6，适合并发竞态验证。**
- `configs/run-ci.initramfs.json` 将 `${PROJECT_ROOT}/build/userland-0.1` 映射为
  initramfs `/tests`；新 app 编进 `build/userland-0.1` 后即可被 kshell `run /tests/<name>`。
- `scripts/run/run-ci.sh --accel tcg --cmd '...'` 支持多条命令；
  当前脚本已从 `.tmt` 切换为 `--cmd` 命令面。

---

## 2. 攻击面清单与静态审计结果

| # | 攻击面 | 入口 | 源码定位 | 静态结论（待实测） |
|---|---|---|---|---|
| A1 | 非法 nr / 未用槽 / 旧高位 class 编码 | `int 227` | `syscall.cpp:56-130,560-576,759-768` | 越界 fail-closed 为 `RSVD`；未用槽填 3；旧高位编码变成巨大 nr → `-ENOSYS`。**预期挡住，需实测确认。** |
| A2 | 内核/非规范地址作为用户指针 | 全部带指针 syscall | `user_mem.cpp:47-105,154-209` | `user_range_ok` 挡 `>=TOP`；PTE walk 要求 US（写还要求 RW）；`arch_prctl` GET 用 strict `write_u64`；futex 用 strict `read_u64`。**预期挡住。** |
| A3 | `arch_prctl` 设置 FS/GS base 指向内核 | nr=158 FAST | `syscall.cpp:678-741` | `is_user_low_addr` 检查 `(v>>47)==0`；SET_FS 只写 `IA32_FS_BASE`、SET_GS 只写 `IA32_KERNEL_GS_BASE`，不碰内核 `IA32_GS_BASE`。**预期挡住。** |
| A4 | `thread_spawn` 伪造 context（内核 RIP/RSP、特权 CS/SS、RFLAGS） | nr=0x1020 SHADOW | `usys_process.cpp:240-431`、`user_task.cpp:89-170` | `sparrow_thread_ctx` 用 `user_mem::read_span` 整块拷入后校验；`rip/rsp/fs/gs/clear_child_tid` 必须 `(v>>47)==0` 且 rip/rsp 非 0；`task_build_user_entry_frame` 强制 CS/SS=ring3、RFLAGS=0x202；`user_task_launch` 再验 CS.RPL=3、rip/rsp 非内核且 rsp 16B 对齐。**预期挡住。** |
| A5 | 异常/软中断入口逃逸（DF、swapgs、非 DPL3 门） | `#BP/#OF/int 227/#PF/#GP/...` | `Sysdef_exception_entries.asm:67-205,400-464`、`yield.asm:22-55`、`x86_vecs_init.cpp:70-140` | 入口 `cld`；按 CS.RPL 条件 swapgs；用户异常统一 kill/组终止；`int 226` DPL0 不可从 ring3 调用。**预期挡住。** |
| A6 | `#PF` 懒分配/CoW 映射任意物理页 | 用户访存触发 #PF | `exceptions_handler.cpp:64-239`、`ummu_fault_default.cpp:76-135`、`ummu.cpp:2636-2842` | 仅命中已注册 VMA/binding，`ummu_faultin_page` 从宿主树取 chunk 并映射；源/宿主范围有校验；present 写 fault 只放行 private_file CoW。静态未见直接映射任意 paddr 路径。**待结合竞态验证。** |
| A7 | mmap/mprotect/munmap/brk 参数整数溢出/越界 | 9/10/11/12 SHADOW | `mmap_validate.h:61-115`、`usys_mm.cpp:281-369,416-646,672-790,998-1023` | 校验 length/npages 溢出、addr 页对齐与 TOP、flags/prot 白名单、MAP_FIXED → `-EOPNOTSUPP`；`mmap` 忽略 hint，VA 由 VM 表分配。**参数边界预期挡住。** |
| A8 | VFS 路径/数据用户指针/长度 | openat/read/write/... SHADOW | `usys_vfs.cpp` 全文、`user_mem.cpp` | 路径拷入栈缓冲 1024 且有界；数据经 `read_span/write_span`；fd 参数先判 `VFS_FD_LIMIT`。**静态未见越界拷贝；待实测。** |
| A9 | futex 键/超时/用户字 | 0x1002/0x1003 | `futex.cpp:205-288`、`syscall.cpp:488-494` | 对齐检查、`read_u64` 用户 PTE 检查、超时溢出检查；桶键含 `AddressSpace*`。**预期挡住。** |
| A10 | 映射文件/块设备越界/权限 | mmap file / mknod / ioctl / msync | `usys_mm.cpp:281-369`、`mmap_validate.h:117-136`、`usys_vfs.cpp:950-1110`、`inode_host.cpp` | 文件范围按 i_size / page 粒度校验；ioctl 只白名单 4/8B 输出；`mknod` 只建节点。**见候选 V3。** |

---

## 3. 候选真实缺陷（静态发现，未实测，按优先级）

### V1（高优先，竞态 / UAF）：`mmap` 区间在绑定完成前对 VM 表可见

- 源码：`src/user/usys_mm.cpp`
  - `mmap_reserve_va()` 在 `p->vm->lock` 内 `alloc_available_space` + 创建 interval
    + `insert_interval()`，然后 **释放锁返回**（`:147-176`）；
  - `do_mmap()` 随后才调用 `mmap_install()`（`:332-368`）；`mmap_install()` 在
    **不持 `p->vm->lock`** 的情况下创建 host、`ummu_bind(iv,...)`、设置
    `iv->fault = ummu_fault_default`（`:190-279`）；
  - `do_munmap()` 可在任意时刻获得 vm 写锁，查到该已插入但尚未完成绑定的
    interval，并执行 split/erase/`ummu_interval_teardown_sweep()`，最终
    `delete iv`（`:672-790`）。
- 假设：另一线程（同进程共享 `process_vm_table`）在固定/可预测 VA 上并发
  `munmap`（或 `mprotect`），可在 `mmap` 线程仍在 `mmap_install` 中使用 `iv`
  时把 interval 删除/拆改 → `ummu_bind` 写已释放 `ummu_interval_t`；失败回滚还会
  `destroy_mmap_interval(iv)` 二次 `erase/delete`。若槽位被其它内核对象复用，
  可能发展为跨类型 UAF；至少应可触发内核 PANIC/损坏。
- 可利用性关键：
  - first-fit VA 可预测：空进程首个匿名 `mmap` 通常落在
    `USER_VA_ARENA_BOTTOM=0x10000`（`process_vm_table.h:32,175-220`）；
  - `do_munmap` 对范围空洞宽容跳过，可用覆盖式大范围反复撞新 interval；
  - `ummu_interval_t`/`pure_mem_t`/`binding_t` 均走内核 `new/delete`
    （`out_surfaces.cpp:586-647`），存在同堆复用基础。
- 待做：构造双/三线程 PoC：线程 A 循环 `mmap`；线程 B 对预期 VA 循环
  `munmap`；线程 C 可做 `mprotect`/分配喷射；观察 PANIC、`kfree double free`、
  或是否形成可控复用。若形成 UAF，进一步评估是否能通过
  `ummu_bind` 对伪造 `ummu_interval_t` 的 list 操作/宿主 rmap 实现任意写或 RIP 控制。

### V2（高优先，竞态 / 物理页 UAF 写）：`user_mem` 拷贝未 pin 用户物理页

- 源码：`src/user/user_mem.cpp:47-105,111-209`
  - `walk_or_faultin()` 先 walk 得到叶子 PTE（或 ensure_page 后重 walk），
    返回 `leaf_pte`（含 paddr）；
  - `read_span()` / `write_span()` 随后用 `PHYACC_VA((pte & ADDR_MASK)+page_off)`
    **直接逐字节循环拷贝**，期间不持 `vm/host` 锁、不 pin chunk、不校验 PTE
    是否仍指向同一帧；
  - `write_u64()`/`read_u64()` 同样 walk 后直接单次读写。
- 假设：线程 A 在 `write_span`（如 `read(fd, user_buf, 1024)` 经 `do_read`
  调 `write_span`；或 `do_write_vfs` 调 `read_span`）拷贝途中，线程 B 对同一
  VA `munmap` 释放物理帧 F；FPA 可把 F 重新分配给其它用户页/页表页/内核分配。
  - A 的 `write_span` 会把最多 1024B 攻击者控制内容继续写入已复用的 F；
  - 若 F 被复用为页表页，可能篡改 PTE（伪造指向任意物理页的映射）；
  - `read_span` 可反向泄露复用后的内核页内容（通过写入用户文件回读）。
- 可利用性关键：
  - `do_read`/`do_write_vfs`/`pread`/`pwrite` 等 Shadow 路径 IF=1 可抢占，
    内核当前默认 Debug(-O0) 下 1024B 逐字节循环窗口较大；
  - `--accel tcg` + `smp=6` 可多核并行；
  - FPA 为 buddy 分配器，页表页经 `pgtable_page_alloc` 用
    `page_state_t::kernel_pgtable` 从同一 FPA 分配（`out_surfaces.cpp:314-346`），
    用户释放帧可被复用为页表页。
- 待做：
  1. 简版可观测 PoC：A 反复 `read(file_fd, victim_va, 1024)`；B 对 `victim_va`
     `munmap` 后立刻 `mmap` 若干新匿名页并触碰；检查新页是否出现本应写给
     victim 的文件 pattern（证明悬空物理帧写）。
  2. 进阶：让被释放帧被分配为新页表页，使用可控文件内容覆盖 PTE，尝试映射
     内核物理页/修改内核数据或代码，以达成 ring0 控制。

### V3（中，权限语义缺陷，非直接 ring0）：`mprotect` 绕过只读 fd 的 MAP_SHARED 写限制

- `mmap` 时 `usys_mmap::check_file()` 对 `MAP_SHARED+PROT_WRITE` 要求 fd 可写
  （`mmap_validate.h:117-136`），但 `do_mprotect()` 只按 VMA 更新 prot/PTE，
  **不重新检查文件打开模式**（`usys_mm.cpp:416-646`）。
- 假设：以 `O_RDONLY` 打开普通文件，`mmap(MAP_SHARED, PROT_READ)` 成功，再
  `mprotect(PROT_READ|PROT_WRITE)` 可把共享页映射为可写，绕过 mmap 入口的文件
  写权限检查并修改只读打开文件的页缓存。
- 影响：文件权限/只读语义破坏；在当前无多用户权限模型的 0.2.x 中不是直接
  ring0 提权，但可作为数据篡改/污染面（例如篡改 `/tests` 文件、共享配置）。
- 待做：实测 `mprotect` 是否成功，并在同进程/另一进程通过 read/read 文件观察
  修改是否落页缓存。

### V4（低，DoS，待验证）：深符号链接递归消耗 16 KiB 内核私栈

- `DEFAULT_PRIVSTACK_PGS_COUNT = 4`（16 KiB，`scheduler_types.h:70`）；
- `VFS_MAXSYMLINKS = 40`（`vfs/path.h:31`），`follow_symlink()` 递归调用
  `walk_impl()`（`vfs/namei.cpp:106-184,393-445`），每层有局部变量与调用帧；
  叠加 `do_openat` 路径栈缓冲（1 KiB）+ VFS 帧，存在栈溢出风险。
- 假设：构造 40 层符号链接链，`openat` 触发递归耗尽 priv_stack → 内核态
  #PF/栈越界（大概率 PANIC/DoS，未必可控制 RIP）。待编译后检查实际帧大小并实测。

### V5（低，DoS，待验证）：`fallocate` 大范围预扫可长时间占用内核

- `tmpfs_fallocate()` / `tmpfs_pages_write()` 的 `missing` 预扫按 4 KiB 步进，
  从 `first_page` 到 `last_page` 逐页遍历；`last_page` 可达接近 `UINT64_MAX`
  （如 mode=0 且巨大 len/off，`off+len` 仅防溢出），会在 `max_pages` 判满前
  空转巨量页（`fs/tmpfs/pages.cpp:797-885,952-1010`）。属 CPU DoS 候选，非劫持。

### V6（仅记录，不在 TCG 可测范围）：FRED 入口路径未验证

- `x86_vecs_init.cpp:191-195` 在 CPUID 报 FRED 时启用 CR4.FRED；当前
  `fred_base`/`fred_supervisor_entry`（`Sysdef_exception_entries.asm:296-386`）
  不执行 swapgs，而 `exceptions_handler.cpp:129-131` 注释假设 FRED 硬件自动
  换 GS 基址；TCG `cpu.tcg = max,+x2apic` 是否报 FRED 需启动日志确认。
- 若 FRED 实际可用且行为与假设不符，可能是高价值入口；但本环境大概率不启用，
  以实测日志为准。

---

## 4. 已审计、暂未发现问题的关键点（防止后续重查）

- syscall class/entry 表边界、RSVD 哨兵、旧 class 高位编码迁移：
  `syscall.cpp:56-130,560-593,759-768`。
- `arch_prctl`：`is_user_low_addr` + MSR 目标选择正确（`syscall.cpp:669-741`）；
  GET 输出经严格 `write_u64`。
- `thread_spawn`：整块用户结构拷贝后校验 + 强制 ring3 iret 帧 + launch 二次校验
  （`usys_process.cpp`、`user_task.cpp`）。
- 异常入口：`cld`、条件 swapgs、ring3 异常 kill/组终止路径。
- `mmap_validate`：整数溢出、MAP_FIXED、anon SHARED、fd 范围。
- `user_mem` 指针范围与页表权限位判断。
- VFS 路径拷贝有 1024B 栈上限与 NUL 检查（`usys_vfs.cpp:57-98`）；
  `readlink`/`getcwd`/`getdents64` 输出均经用户拷贝层并带上限。
- `do_futex_wait` 对齐/指针/时间溢出检查。

---

## 5. 续作计划（compact 后直接执行）

1. **写攻击程序**
   - 新建 `userland/0.1/apps/astra_hijack/`（沿用 CMake `ul01_app` 惯例），
     支持 `argv[1]` 选择模式，所有结果打印明确标记：
     - `probe`：A1–A9 参数/地址/ABI 越界负例（确认 fail-closed）；
     - `mmap_race`：V1 竞争 PoC（生产者 mmap vs 预测 VA munmap/mprotect）；
     - `usermem_race`：V2 悬空物理帧写 PoC（read/write 拷贝 + munmap/重映射喷射）；
     - `mprotect_ro`：V3 权限语义验证；
     - `symlink_deep`：V4 40 层 symlink 栈压测（可选）；
     - `do_nothing`/退出码区分。
   - 在 `userland/0.1/CMakeLists.txt` 追加 `ul01_app(astra_hijack ...)`。
2. **构建**
   - `userland/0.1/build.sh` 编译 + `check_elf.sh` 自检；
   - 处理 `scripts/build_image.sh` / `scripts/mk_vm_resources.sh` 所需
     `edk2`/`OVMF`/`ravenfs` 路径：**只在本工作树内工作**，优先用脚本已有
     环境变量指向只读源，不写主工作树、不改其他 worktree。
3. **QEMU TCG 实测**
   - `scripts/run/run-ci.sh --accel tcg --cmd 'run /tests/astra_hijack probe' --cmd 'wait <tid> ...'`
     （具体 tid 按 `RUN` 输出/现有脚本写法）；
   - 逐模式跑，保存串口关键输出/PANIC 是否出现；区分“已实测”与“仅推断”。
4. **若竞态成功**
   - 记录可复现步骤、触发概率/轮数、根因源码定位、影响范围与严重级别；
   - 若达到任意写/页表控制/内核 RIP 控制，给出最小可靠复现路径；
   - 若仅触发 PANIC/DoS，如实按 DoS/完整性降低定级。
5. **收尾**
   - 将本文件更新为最终报告（补齐实测命令与关键输出、失败机制与被挡证据）；
   - 清理临时文件/临时产物（不提交构建产物），给提交信息写 what & why；
   - 本地 commit（禁止 push），汇报攻击面、成功与否、路径、commit 哈希与验证结果。

---

## 6. 实测记录（待续）

> 尚未编译/运行；以下留待续作阶段填写：
>
> - [ ] 构建命令与结果
> - [ ] `astra_hijack probe` 输出
> - [ ] `astra_hijack mmap_race` 输出 / 是否 PANIC / 轮数
> - [ ] `astra_hijack usermem_race` 输出 / 是否 PANIC / 轮数
> - [ ] `astra_hijack mprotect_ro` 输出
> - [ ] `astra_hijack symlink_deep` 输出
> - [ ] 最终定级与修复建议
