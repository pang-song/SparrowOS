# Astra 0.1 UABI 红队缺陷修复草案

> 2026-12-28
> **这是 draft，不是契约。** 代码、构建与 TCG 验证完成前不宣称稳定。
> 关联报告：`Docs/security/astra_redteam_0_1_attack_report.md`

---

## 1. VMA / 缺页 / munmap 生命周期

`vm.lock` 只保护 VMA 树与 interval/binding 元数据的短操作；缺页取页和
AddressSpace 页表操作仍在锁外执行。为覆盖锁外阶段，`ummu_interval_t` 增加
生命周期租约计数与 `dying` 状态：

1. `ummu_ensure_page` 在 `vm.lock` 读锁内确认 VMA 后取得一个 interval 租约，
   再取得 host 引用；补页完成后释放租约。
2. 用户 #PF 进入 priv shadow 后重新在 `vm.lock` 内取得当前 VMA 的快照与租约，
   handler 结束前释放租约，避免使用 raw fault 阶段的裸 interval/binding 指针。
3. `munmap`、`brk` 收缩和进程收尸在 `vm.lock` 写锁内先把待删 interval 标记
   `dying` 并从树摘除；释放写锁后等待租约清零，再撤 PTE、失效 TLB、解绑和
   销毁 interval。这样已开始的补页可以完成，但完成后一定先被 teardown 清掉，
   不会留下悬空 PTE；新的补页查找也不能命中 dying VMA。

这沿用 `process_vm_table.lock > content_host_t::lock`，不引入新锁，也不在锁内
等待。双 `munmap` 中只有先摘树的一方取得 teardown 所有权，后到者看到空洞。

## 2. mmap 发布原子性

宿主对象先在 `vm.lock` 外完整创建。随后在一次 `vm.lock` 写临界区内完成 VA
分配、interval 构造/插入、`ummu_bind` 和 fault handler 发布；写临界区结束后才
做 best-effort 预映射。这样并发 `munmap`、`mprotect` 和缺页查找不会观察到
「已占 VA、尚无 binding/fault」的半成品 VMA。

## 3. MAP_SHARED 文件的 mprotect 权限

`MAP_SHARED` 文件映射在 VMA 中保存创建时 fd 的可写凭证。`mprotect` 将该 VMA
从不可写升级为可写前，在元数据变更前拒绝只读 fd，返回已有契约中的 `-EACCES`；
匿名和 `MAP_PRIVATE` 路径保持原语义。interval split 继承该凭证。

## 4. 符号链接深度

`walk_impl` / `follow_symlink` 改为单个解析循环，用堆上的当前路径字符串和显式
base 引用承载下一次展开。`VFS_MAXSYMLINKS == 40` 与达到上限返回 `-ELOOP`
的对外语义保持不变，内核调用栈不再随链接层数增长。

## 5. 验收与实测记录（2026-12-28，QEMU TCG）

构建：`cmake --build build/kernel --target materials` 与
`scripts/build_image.sh --no-build --boot-cfg configs/run-ci.boot.cfg
--initramfs-config configs/run-ci.initramfs.json --out-dir out/run-ci`
均通过；`run-ci.sh` 内置的 ELF/向量寄存器 preflight 通过。

| 用例 | 结果 |
|---|---|
| `astra_hijack probe` | `ASTRA_PROBE_OK total=31 fails=0`，RESULT=PASS |
| `astra_hijack mprotect_ro` | `mprotect rc=-13`，`BLOCKED rc=-13`，RESULT=PASS |
| `astra_hijack pt_exploit 20` | 各轮 `vres=-14 chk=-14`，`ASTRA_PT_EXPLOIT_NO_ALIAS stale=0`，无 ring0 标记，RESULT=PASS |
| `astra_hijack mmap_race 500 2` | `iters=500 errs=0 unmaps=5489 last=0x244000`，`ASTRA_MMAP_RACE_NO_PANIC`，无 panic，RESULT=PASS |
| `astra_hijack munmap_race 5000` | `rounds=5000 survived=1`，无 panic，RESULT=PASS |
| `astra_hijack symlink_deep` | 40 links `open rc=3 read rc=2`，`ASTRA_SYMLINK_DEEP_SURVIVED`，无 `#DF`，RESULT=PASS |
| `ufaultin` | `UFAULTIN_PASS`，exit=0，RESULT=PASS |
| `ummap_suite shared_premap` | `UMMAP_SHARED_PREMAPPED_OK`，exit=0，RESULT=PASS |

备注：`mmap_race 5000 2` 的测试程序把 `last+4096` 当作下一快速路径地址；
当分配向上越过用户镜像代码区（本构建约 1000 页）时，锤线程会主动
`munmap` 主线程正在执行的代码页。修复前该页因 VMA 延迟出表而可被
缺页重新补回，修复后按正确语义杀死主线程（用户态 `#PF`，内核无 panic）。
因此追加 500 轮双锤作为不触碰自身代码的稳定回归；该观测不视为内核缺陷。
`mmap_race 5000 2` 运行中未触发内核 panic，只有上述用户态自伤。
