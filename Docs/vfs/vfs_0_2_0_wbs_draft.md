# 0.2.0 VFS + tmpfs 完全体 — WBS 与里程碑草案

> **历史提示（2026-12-18，跳 4）**：kshell `uexec` 命令已退役，由 `run <path> [args...] [--mt_cpu_mask 0x<hex>]` + `wait <tid> <max_us>` 取代；本文中的 `uexec` 命令/日志/内部函数名属于当时的历史记录（含已删除的源码路径与 `uexec_assert.py`），现行设计见 `Docs/SparrowOS_user_call/kshell_archipelago_multiproc_draft.md`。

> 草案 — 2026-12-13。**给设计方审核用，不是契约。**
> 目标文档（本文不改它们，只引用）：
> - `Docs/vfs/vfs_0_2_draft.md`（切片、契约矩阵、验收口径）
> - `Docs/vfs/vfs_0_2_0_tmpfs_struct_draft.md`（形状、功能矩阵、施工顺序 §8）
> - `Docs/vfs/tmpfs_test_cmd_draft.md`（测试夹具、SPDB 驱动）
> - `Docs/vfs/vfs_stability_ledger_draft.md`（稳定性台账）
>
> 本文只回答一件事：**把 0.2.0 拆成可派给子代理、可逐跳判绿的工作包，并规定怎么指挥。**

---

## 0. 现状核查（2026-12-13，动手前的事实）

不是设计推断，是仓库里的实际状态：

| 事实 | 证据 | 对 WBS 的影响 |
|---|---|---|
| VFS 代码为零 | `src/vfs/` 不存在；`src/include/` 无 vfs 头 | 0.2.0 是**新建子系统**，不是改造 |
| UABI 无 `struct stat` / `statfs` / `linux_dirent64` | `grep -rn "struct stat" src/include` 无命中 | 必须先冻结 ABI（步 0） |
| fd 1/2 不是 `file_t` | `src/user/syscall.cpp:1156+` 的 `do_write` 直接按 `fd-1` 取 `process::out[]` | 泛化是**行为迁移**，会碰 0.1 回归 |
| `process` 无 `fds` / `cwd` / `view` | `src/include/Scheduler/process.h:45+` | 生产 fd 表要新增字段并接 teardown |
| 可睡眠锁已有 | `src/include/Scheduler/sleep_sync.h`（`kmutex` / `krwlock` / `ksemaphore`） | `s_vfs_lock` / `i_rwsem` 不需要新造锁 |
| 自旋锁 + guard 齐全 | `src/include/util/lock.h` | dcache/inode_hash/d_lock/i_lock 直接复用 |
| 侵入链 / 树 / XArray 已有 | `src/include/lib/Ktemplats.h`、`src/include/lib/xarray.h` | 目录树、dcache 桶、页索引不重新发明 |
| inode-as-host 的宿主基类已定 | `src/include/ummu/host.h`（`content_host_t` 必须在偏移 0，`content_tree` 由宿主内联） | `inode_t` 布局从第一天就按这个约束写 |
| 页索引接口够用 | `src/include/ummu/page_index.h`（`find/insert/erase/has_conflict/for_each_range`） | `truncate`/`fallocate` 打洞有承载 |
| kshell 命令注册表成体系 | `src/include/shell/kshell_v2.h` + 各 `register_*_kshell_v2_commands()` | `tmpfs_test` 走同一注册协议 |
| SPDB / SCRIPT 两条 CI 面都在 | `dev_tools/spdb/`、`dev_tools/kshell-ci/run-script.sh` | 数据依赖测试用 SPDB；smoke 用 SCRIPT |
| 宿主单测面可用 | `tests/host/Makefile` + 单文件 g++（如 `xarray_test.cpp` 的 ASAN 判据） | 纯逻辑可以先在宿主证伪，省 TCG 回合 |
| 基线构建可用 | `build/kernel/kernel.elf`、`out/human/{init.elf,initramfs.img,PlayOSloader.efi}`（12 月 13 日 12:55/12:56） | 起跑点干净，可立刻建门禁 |

结论：**0.2.0 的工作量集中在「新建 + 迁移」两件事**，不是补丁。
WBS 必须先把 ABI 与对象骨架冻结，再让 tmpfs 和测试夹具并行，最后才接 syscall 面。

---

## 0.5 设计方拍板（2026-12-13）

| # | 拍板结果 | 对本文的改动 |
|---|---|---|
| D1 | 目录布局：`src/vfs/`（core）、**`src/fs/tmpfs/`**（不是 `src/vfs/tmpfs/`）、`src/vfs/test/`（`tmpfs_test`）；头文件 `src/include/vfs/` + **`src/include/fs/tmpfs/`**；后续 RavenFS 走 `src/fs/ravenfs/` + `src/include/fs/ravenfs/` | 全文路径已替换；M2/M6 的 tmpfs 后端文件全部落 `src/fs/tmpfs/` |
| D2 | 子代理只写代码、跑验收；PM review 后统一 commit | 不变（§4.2 第 6 条） |
| D3 | 最小用户 smoke **不在 0.2.0.0**；最早 0.2.0.1 | M3-3 的用户态验证移出 0.2.0.0 |
| D4 | SPDB 门禁：M2/M4/M5/M6/M7 必跑；M0/M1/M3 用构建+宿主单测+TCG | 不变 |
| D5 | `s_vfs_lock`/`i_rwsem` 用 `krwlock`；其余现有自旋锁 | M0-1 按此登记 |
| D6 | 宿主单测只测纯逻辑，分配器用 fake | 不变 |
| D7 | **syscall 面（接线 + 用户 smoke）不在 0.2.0.0**；0.2.0.0 不接新 syscall | **M3 整包推迟到 0.2.0.1** |
| D8 | `super_ops` 加 `put_super` 释放后端 `s_fs_info`（实现期发现的生命周期缺口） | 结构草案 §3.8 已同步为 Q18；内部 vtable，非 UABI |
| D9 | **0.2.0.x 不溶解 initramfs.img**；用户程序仍由现有 initramfs 查表加载 | 不碰 `src/init/`；根挂载留到 0.2.1 |
| D10 | **立 kshell 级 view**：`kshell_view` 在 kshell 启动时创建，根**自动挂载**空 tmpfs；`uexec` 把它按引用传给用户进程（不深拷贝）；`tmpfs_test` 私有 view 保持隔离 | 新增 `src/vfs/kshell_view.cpp` + `vfs_kshell_view_init/acquire`，kshell init 调用；详见 `vfs_0.2.0.1_vfs_usercall.md` §1/§4（第一版“共享 tmpfs_test view”已被 2026-12-13 修订推翻） |
| D11 | **fd 表正规化**：每 `process` 一棵 `{fd, file_t*}` 红黑树，节点存 `file_t*` 以便共享；本版**不建 handle 表**（`file_t::f_handle` 恒 0） | `process::fds` + `fd_lock`（`kmutex`）；见 `vfs_0.2.0.1_vfs_usercall.md` §2 |
| D12 | fd **0/1/2 不进红黑树**，继续走 `process::out[2]` 环；`read(0)`/`close(1|2)` → `-EBADF` | `do_write` 原分支保留，fd≥3 才查表 |
| D13 | **确认不用 handle 表**：采用 Linux 式引用计数（`file_t::f_count`），`f_handle` 不再承担转发职责 | 0.2.0.1 已是 `fd → file_t*`；后续不引入全局 handle 号（`dup` 也走 refcount） |
| D14 | **进程 cwd**：`process->cwd`（`path_t`，持 mnt+dentry 引用），**初始值 = `/`**；相对路径从 cwd 解析；新增 `chdir(80)` / `getcwd(79)`（SHADOW） | `process.h` + `process_create`（初始化）+ 收尸 `path_put` + `syscall.cpp` + 新 VFS 助手 |
| D15 | **fd 0/1/2 正规化**：kshell_view 初始化时建 `/stdin.txt`（空）、`/stdout.txt`、`/stderr.txt`；每个新进程装上 fd0（只读）/fd1/fd2（写，spawn 前 truncate）；`uexec` 收尸后把文件内容 dump 到 kshell slice | 取代 `out_ring` 的用户 fd1/2 路径；旧 console_ring 测试退役（环代码清理另开一跳） |
| D16 | `kshell_view` 根参数接 **boot.cfg**：`vfs.kshell.max_pages` / `vfs.kshell.max_inodes`，缺失回退 4096/512 | `kshell_view.cpp` + `configs/boot.cfg.default` |
| D17 | **VFS 调用只考虑 priv_stack 影子上下文**（读盘可能阻塞）；不提供 IF=0 直通，性能调优阶段再议 | `user_syscall_shadow_try` 门 + `dispatch` 默认 `-ENOSYS` |
| D18 | **用户输出缓冲必须先驻留**：`read/write_span` 只拷已驻留页，不代触发缺页；这条写进 0.2.x 用户态约定 | `user_mem` 注释 + 用户态约定文档 |


### 执行边界（2026-12-13 修订）

~~本轮只推 M0 → M1 → M2，M2 判绿后暂停~~ 该边界已在同日解除：
M2 判绿后设计方拍板 D9–D12，**下一段先做 M3（0.2.0.1），再做 M4–M7**。
M3 的 syscall 接线现在合法；`src/user/syscall.cpp` 只按
`vfs_0.2.0.1_vfs_usercall.md` §3 的六个调用接线，不顺手扩面。

- 0.2.0.0 的「内核层」目标不因暂停而缩水：M4–M7 仍然是 0.2.0.0 的 tmpfs 完全体内容，
  只是**排序待定**；
- 暂停点之前不写任何 syscall 接线、不碰 `src/user/syscall.cpp` 的调用分派；
- `tmpfs_test` 是本轮唯一验收面，所有工作包都必须能被它或宿主单测判绿。

---

## 1. 里程碑（M0–M7，对齐结构草案 §8 的 0–7 步）

| 里程碑 | 主题 | 判绿（全部满足才算过） | 依赖 |
|---|---|---|---|
| **M0** | 地基：ABI + 锁档案 + 模块骨架 + 咬合复核 | `struct stat/statfs/linux_dirent64` 布局 `static_assert` 过；锁档案登记 VFS 锁族；`Vfs_module` 进构建；`scripts/build_image.sh` 绿；TCG `RESULT=KSHELL` 且 `REASON=MATCH` | — |
| **M1** | VFS 对象骨架：view/mount/sb/inode/dentry/hash | 宿主单测（身份唯一、引用计数、mount/umount 摘链）全绿；构建绿；TCG KSHELL 无回归 | M0 |
| **M2** | tmpfs 最小闭环 + `tmpfs_test` + SPDB runner（**本轮执行终点，2026-12-13 已判绿**） | 私有 view 显式 `mount / 1024 256` 后建文件、写、读回一致；`leakcheck` 全 0；`basic.tmt` SPDB 全绿；构建/TCG 绿 | M1 |
| **M3** | 生产面（0.2.0.1）：fd 红黑树、`process->view`、`kshell_view` 自动挂载根、`uexec` 按引用传 view、`openat/read/write/close/lseek/fstat` 接线 + 用户 smoke（**2026-12-14 已判绿**） | 程序 A 在 `/u.txt` 写 `hello` 并读回（`UVFS_OK`），程序 B 另起进程读回同一文件（`UVFS_PERSIST_OK`）；`tmpfs_test basic.tmt` 仍全绿；旧 `uhello/uwrite*` 回归；构建/TCG 绿 | M2（已判绿） |
| **M4** | 命名空间：`mkdir/rmdir/unlink/rename/link` + dcache 失效（**2026-12-14 已判绿**） | `namespace.tmt` 全绿（跨目录 rename、替换、负项失效、nlink、EBUSY 挂载点）；构建/TCG 绿 | M2（内核层，不依赖 M3；顺序待重排） |
| **M5** | 路径语义：`symlink/readlink/getdents64/chdir/getcwd`（**2026-12-14 已判绿**） | `path.tmt` 全绿（环检测、`..` 跨挂载、getdents cookie、cwd 重命名）；构建/TCG 绿 | M4（顺序待重排） |
| **M6** | 数据面与限额：`truncate/fallocate/statfs/mknod/fsync` + ENOSPC（**2026-12-14 已判绿**） | `data.tmt` 全绿（稀疏读零、页内零化、打洞、ENOSPC、statfs 对账）；构建/TCG 绿 | M5（顺序待重排） |
| **M7** | 回收与验收：dcache prune、泄漏、全矩阵（**2026-12-14 已判绿；0.2.0 完成**） | 全 `.tmt` 回归绿 + SCRIPT smoke 绿 + 契约矩阵 tmpfs 列逐行填表 + `leakcheck` 全 0 + 文档收尾 | M6（顺序待重排） |

**0.2.0 判绿 = M7 过**；M7 的判据直接抄主文档 §11 的 0.2.0 行，不另立标准。
M4–M7 不以 M3 为硬前置（它们只走内核 API + `tmpfs_test`）；2026-12-13
拍板顺序为 **M3 先、M4–M7 后**，见 §0.5 D9–D12。

---

## 2. WBS 工作包

字段说明：
- **规模**：S（一次交互内）/ M（一到两轮交互）/ L（需要拆成多个子包或多次 review）。
- **文件范围**：子代理的**允许改动清单**；越界即返工。
- **接口冻结**：本包开始前必须由 PM 冻结并写进头文件的签名/字段；子代理不得自创。
- **验收**：必须实际跑的命令/判据，不是「看起来对」。

### M0 地基

| # | 工作包 | 内容 | 文件范围 | 验收 | 规模 |
|---|---|---|---|---|---|
| M0-1 | VFS 锁族登记 | 把 `s_vfs_lock` / `vfs_view->lock` / `dcache->lock` / `inode_hash->lock` / `d_lock` / `i_lock` / `host.lock` / `i_rwsem` / `f_lock` / `cwd_lock` / `fd_table->lock` / handle 桶锁写进总表：类型、保护对象、能否睡眠、锁序位置 | `Docs/LockDiscipline.md` | 表格条目与结构草案 §6.2 一一对应；锁序图与总表不矛盾 | S |
| M0-2 | UABI 冻结（步 0） | `struct stat` / `statfs` / `linux_dirent64`、`S_IF*`、`AT_*`、`RENAME_*`、`O_*` 补齐、errno 复用清单；只追加不改既有调用号 | `src/include/abi/usercall_abi.h`、`tests/host/abi_layout_test.cpp`（新） | 宿主单测 `static_assert` 全部过；构建绿 | M |
| M0-3 | 模块骨架 | `Vfs_module` OBJECT 库、`add_subdirectory`、头文件根、空实现通过链接；`tmpfs_test` 的注册函数骨架（只注册空命令，不实现） | `src/vfs/CMakeLists.txt`、`CMakeLists.txt`、`src/include/vfs/*.h`、`src/vfs/*.cpp` | `scripts/build_image.sh` 绿；`help` 能看到 `tmpfs_test`；TCG KSHELL | S |
| M0-4 | 咬合复核（设计门，无代码） | 用 `trimmed_ravenfs_driver.hpp` 语义把主文档 §4 矩阵逐行过一遍，标出「只有 tmpfs 能实现」的格子；有冲突就回到结构草案补字段/标待观察 | `Docs/vfs/vfs_0_2_0_tmpfs_struct_draft.md`（§4.3 追加结论） | 矩阵无待观察格；设计方签字 | S |

**M0 门禁**：`scripts/build_image.sh` + TCG `--stop-on '##KSH_READY##'`，结果必须 `RESULT=KSHELL` 且 `REASON=MATCH`（`REASON=TIMEOUT` 按未到运行时处理）。

### M1 对象骨架

| # | 工作包 | 内容 | 文件范围 | 验收 | 规模 |
|---|---|---|---|---|---|
| M1-1 | 对象与分配器 | `superblock_t` / `inode_t`（`content_host_t` 偏移 0 + 内联 `content_tree`）/ `dentry_t` / `file_t` 的构造、析构、引用计数、kpoolmemmgr 分配包装 | `src/include/vfs/*.h`、`src/vfs/object.cpp` | 宿主单测：构造/析构/refcount 不泄漏；`offsetof(inode_t, host)==0` 静态断言 | M |
| M1-2 | 全局 hash（Q11） | `dcache_t` / `inode_hash_t` 全局单例；桶数组 + 链；键含 sb；`s_dentries` / `s_inodes` 拥有链；LRU 骨架；计数 | `src/include/vfs/dcache.h`、`inode_hash.h`、`src/vfs/dcache.cpp`、`inode_hash.cpp` | 宿主单测：同键同对象；插入/查找/摘除/遍历；umount 能按拥有链清空 | L |
| M1-3 | view / mount / path | `vfs_view_t` / `vfsmount_t` / `path_t`；`vfs_view_create/put`、`vfs_mount`（M1 只根挂载）、`vfs_umount`；无 view → `-ENOENT` 的入口守卫（M2） | `src/include/vfs/view.h`、`mount.h`、`path.h`、`src/vfs/view.cpp`、`mount.cpp` | 宿主单测：创建 view → 挂空 sb → 卸 → 计数归零；空/外来 mnt `-EINVAL`；成功 umount 后指针失效（UB，不测二次卸） | M |
| M1-4 | 宿主单测骨架 | 一个 `tests/host/vfs_host_test.cpp` + Makefile 目标；fake 分配器（不依赖真实物理页） | `tests/host/vfs_host_test.cpp`、`tests/host/Makefile` | ASAN+UBSAN 通过；`##VFS_UNIT_PASS##` 标记 | M |

**M1 门禁**：宿主单测全绿 + `build_image.sh` 绿 + TCG KSHELL（本跳没有用户可见路径，TCG 只证不回归）。

**风险止损**：M1-1 若 `inode_t` 与 `host_as_pure_mem` 的既有 cast 点冲突 → 停，先做 §9-R3 的 cast 审计，不把冲突带进 M2。

### M2 tmpfs 最小闭环 + 测试夹具

| # | 工作包 | 内容 | 文件范围 | 验收 | 规模 |
|---|---|---|---|---|---|
| M2-1 | tmpfs sb + inode 容器 | `tmpfs_sb_info_t`（显式 `max_pages/max_inodes`）、`tmpfs_inode_t` union、`tmpfs_dir_t`/`tmpfs_dirent_t`（`by_name` + `by_off`，`.`/`..` 固定 cookie） | `src/include/fs/tmpfs/*.h`、`src/fs/tmpfs/super.cpp`、`dir.cpp` | 宿主单测：插入/删除/改名/按偏移遍历；`d_off` 单调不复用 | L |
| M2-2 | tmpfs 文件面 | `lookup` / `create` / `read` / `write` / `lseek`（f_pos 由上层）/ `fstat` / `truncate(0)`；页树 `find/insert/erase`，洞读零 | `src/fs/tmpfs/file.cpp`、`inode.cpp`、`page.cpp` | 宿主单测：写-读一致、跨页、洞读零、超 `max_pages` → `-ENOSPC` | L |
| M2-3 | dcache 接入路径解析 | `lookup` 填充正/负项、引用计数、父链；未命中回后端再 double-check | `src/vfs/dcache.cpp`、`src/vfs/path.cpp` | 宿主单测：命中/未命中/负项失效；两次 lookup 返回同一 dentry | M |
| M2-4 | `tmpfs_test` 骨架 | 静态 POD ctx、私有 view、`file_t*[256]`、命令解析、`TMPFS_TEST_*` marker、`mount/reset/status/fds/help/leakcheck` | `src/vfs/test/tmpfs_test.cpp`、`src/vfs/test/tmpfs_test_cmds.cpp` | `help` 列出全部命令；未挂根返回 `no-root`；构建/TCG | M |
| M2-5 | `tmpfs_test` 文件命令子集 | `mkdir` / `open` / `close` / `read` / `readhex` / `write` / `writehex` / `lseek` / `fstat` / `truncate` / `unlink` | 同上 | 串口手测：open→write→lseek→readhex 回读一致；`reset` 后 `fds` 空、`leakcheck` 全 0 | M |
| M2-6 | SPDB runner + `.tmt` | `dev_tools/kshell-ci/tmpfs_test_spdb.py`：解析 marker、`$fd` 替换、`expect_*`、退出码 6/7 中止；`scripts/kshell/tmpfs/0.2.0/basic.tmt`；SCRIPT 最小 smoke 脚本 + initramfs 打包条目 | `dev_tools/kshell-ci/tmpfs_test_spdb.py`（新）、`scripts/kshell/tmpfs/0.2.0/*.tmt`（新）、`scripts/kshell/tmpfs_smoke.txt`（新）、`configs/initramfs_config.json` | `basic.tmt` 在 TCG 上全绿；`run-script.sh --script /scripts/tmpfs_smoke.txt` 返回 0 | M |

**M2 门禁**：`basic.tmt` 全绿 + `leakcheck` 全 0 + 构建/TCG 绿。
这是 0.2.0 第一个「用户看得见」的里程碑：私有 view 里能建目录、写文件、读回、卸干净。

### M3 生产面：fd 树 + view 共享 + syscall（0.2.0.1）

> 设计正本：`Docs/vfs/vfs_0.2.0.1_vfs_usercall.md`。
> 与旧 M3 的差异（D9–D12）：**不做 handle 表、不做 console 泛化、不溶解 initramfs**；
> fd 直接映射 `file_t*`；用户进程共享 `tmpfs_test` 的私有 view。

| # | 工作包 | 内容 | 文件范围 | 验收 | 规模 |
|---|---|---|---|---|---|
| M3-1 | fd 树 + 进程字段 | `process::fds`（`rb_map<uint32_t, file_t*>`，fd≥3）+ `fd_lock`（`kmutex`）；`vfs_fd_alloc/get/close/close_all`；`process` 创建/收尸接入；`LockDiscipline.md` 登记 `process::fd_lock` 替代 `fd_table::lock` | `src/include/Scheduler/process.h`、`src/include/vfs/fd_table.h`（新）、`src/vfs/fd_table.cpp`（新）、`src/vfs/CMakeLists.txt`、`src/scheduler/process_teardown.cpp`、`Docs/LockDiscipline.md`、`tests/host/vfs_host_test.cpp` | 宿主单测：最小空位分配、fd 复用、满 256 → `-EMFILE`、close 后 file 引用归零、两表项共享同一 `file_t` 时 refcount=2；构建/TCG 绿 | M |
| M3-2 | `process->view` + `kshell_view` 自动挂载 | `process::view`；`src/vfs/kshell_view.cpp`（create + 自动 `mount /`，默认 4096 页 / 512 inode）；kshell init 调用；`vfs_kshell_view_acquire()`；`creat_user_process` pkg.view（借入 + 进程 get）；uexec 取 view/失败提示；收尸 `vfs_view_put` | `src/include/Scheduler/process.h`、`src/include/vfs/kshell_view.h`（新）、`src/vfs/kshell_view.cpp`（新）、`src/vfs/CMakeLists.txt`、`src/kshell_v2/kshell_v2.cpp`、`src/include/user/process_create.h`、`src/user/process_create.cpp`、`src/user/uexec.cpp`、`src/scheduler/process_teardown.cpp` | TCG：kshell 起来后 `kshell_view` 已挂根（调试 marker）；uexec 成功；进程退出后 view refcount 回 1；`tmpfs_test` 隔离不受影响 | M |
| M3-3 | syscall 入口（六个） | `openat/read/write/close/lseek/fstat`；`AT_FDCWD` + 绝对路径；fd 1/2 写环路径逐字节不变；fd≥3 走 VFS；`user_mem::write_span`（kernel→user 跨页）；class 表 + 未知 nr `-ENOSYS` | `src/user/syscall.cpp`、`src/include/abi/usercall_abi.h`、`src/include/user/user_mem.h`、`src/user/user_mem.cpp` | 旧回归 `uhello/uwrite/uwrite_seq` 不变；无 view → `-ENOENT`；`close(1)`/`read(0)` → `-EBADF` | L |
| M3-4 | 用户程序 `uvfs` + `uvfs_check` + 端到端 | `uvfs`：openat("/u.txt",O_CREAT|O_RDWR) → write "hello" → lseek → read → fstat size=5 → close → `UVFS_OK`；`uvfs_check`：openat("/u.txt",O_RDONLY) → read 5 → `UVFS_PERSIST_OK`；runtime 补六个 shim；initramfs 打包；SCRIPT 序列 + 串口断言 | `userland/0.1/apps/uvfs/main.cpp`（新）、`userland/0.1/apps/uvfs_check/main.cpp`（新）、`userland/0.1/CMakeLists.txt`、`userland/0.0/runtime/runtime.cpp`、`userland/0.0/include/user_runtime.h`、`configs/initramfs_config.json`、`scripts/kshell/vfs_smoke.txt`（新） | SCRIPT：`uexec /tests/uvfs` → `uexec /tests/uvfs_check`；串口出现 `UVFS_OK` + `UVFS_PERSIST_OK`，两次 exit 0；`tmpfs_test basic.tmt` 仍全绿；TCG 绿 | L |
| M3-5 | 回归与收口 | 跑 `uhello`/`uwrite`/`uwrite_seq` + 全部 `.tmt` + 宿主单测；记录 0.2.0.1 判绿证据 | 无代码或仅测试脚本 | 全绿；报告写进 WBS §12 | S |

**M3 门禁**：`vfs_smoke.txt` 端到端绿（用户程序写的文件被 `tmpfs_test` 读回）+
旧用户态回归绿 + 宿主单测 + 构建/TCG 绿。

**顺序决定（2026-12-13）**：M3 先做，M4–M7 随后。理由：M3 只依赖 M2 已有的
open/read/write 语义；M4–M7 是纯内核层补全，不阻塞 syscall 接线，后续按同一套
接线方式追加 `mkdir/rename/...` 的调用号即可。

### M4 命名空间

| # | 工作包 | 内容 | 文件范围 | 验收 | 规模 |
|---|---|---|---|---|---|
| M4-1 | `mkdir` / `rmdir` | 父目录校验、分配 DIR inode、条目插入、`i_nlink` 维护、空目录检查、挂载点 `-EBUSY` | `src/fs/tmpfs/dir.cpp`、`src/vfs/namespace.cpp` | `namespace.tmt`：建/删；非空 `-ENOTEMPTY`；挂载点上 `-EBUSY` | M |
| M4-2 | `unlink` | 非目录检查、条目删除、`i_nlink--`、orphan 标记、dcache 失效 | 同上 | 打开-删-关闭后 inode 才销毁；负项生成 | M |
| M4-3 | `rename` | 同目录改名（原位键）、跨目录迁移、替换目标、`RENAME_NOREPLACE`、后代检查、`EXDEV`、dcache 迁移 | `src/vfs/namespace.cpp`、`src/vfs/dcache.cpp` | `rename.tmt`：6 类用例全绿；`RENAME_EXCHANGE` → `-EOPNOTSUPP` | L |
| M4-4 | `link` + 命令补齐 | 非目录检查、`i_nlink++`、`EMLINK`；`tmpfs_test` 补 `rename/link/rmdir` | `src/vfs/namespace.cpp`、`src/vfs/test/tmpfs_test_cmds.cpp` | `namespace.tmt` 全绿 | M |

**M4 门禁**：`namespace.tmt` 全绿（含负向），构建/TCG 绿。

### M5 路径语义

| # | 工作包 | 内容 | 文件范围 | 验收 | 规模 |
|---|---|---|---|---|---|
| M5-1 | `symlink` / `readlink` / 解析 | 目标存页树（Q9）、绝对/相对目标、`MAXSYMLINKS` 环检测、`O_NOFOLLOW`、尾斜杠 | `src/fs/tmpfs/symlink.cpp`、`src/vfs/path.cpp` | `path.tmt`：环 → `-ELOOP`；`O_NOFOLLOW` → `-ELOOP`；目标字节完全一致 | L |
| M5-2 | `getdents64` | `.`/`..`、`by_off` 遍历、cookie 单调、分块与续读、用户缓冲校验 | `src/fs/tmpfs/dir.cpp`、`src/vfs/readdir.cpp` | `getdents.tmt`：读一半删/建再续读不错位 | M |
| M5-3 | `chdir` / `getcwd` | cwd 持 (mount, dentry)、`..` 跨挂载、被重命名目录的 getcwd | `src/vfs/path.cpp`、`src/include/Scheduler/process.h` | `cwd.tmt`：重命名 cwd 后 getcwd 正确；跨挂载 `..` 停在挂载点 | M |

**M5 门禁**：`path.tmt` + `getdents.tmt` + `cwd.tmt` 全绿。

### M6 数据面与限额

| # | 工作包 | 内容 | 文件范围 | 验收 | 规模 |
|---|---|---|---|---|---|
| M6-1 | `truncate` / `fallocate` | 缩短释放页、页内 `[new_size, page_end)` 清零（I9）、增长留洞、`FALLOC_FL_KEEP_SIZE/ZERO_RANGE/PUNCH_HOLE` | `src/fs/tmpfs/page.cpp`、`src/fs/tmpfs/file.cpp` | `data.tmt`：稀疏读零、打洞后读零、截短再增长不暴露旧数据 | L |
| M6-2 | `statfs` + 限额 | 计数器与 sb 对账、`max_pages/max_inodes` 边界、`ENOSPC`、`f_bfree/f_ffree` | `src/fs/tmpfs/super.cpp` | `statfs` 与 `nr_*` 一致；写满 `max_pages` → `-ENOSPC`；删后计数回落 | M |
| M6-3 | `mknod` 空桩 + `fsync` + 错误面 | `mknod` 建 inode（stat/rdev 可见，open `-ENODEV`）；`fsync` 返回 0；`ioctl` `-ENOTTY`；`xattr/O_TMPFILE/O_DIRECT` 显式错误 | `src/vfs/namespace.cpp`、`src/vfs/file.cpp` | `mknod/fsync` 用例绿；错误码与 §5.1 一致 | M |
| M6-4 | 错误矩阵回归 | 负向用例逐条：`EEXIST/ENOTDIR/EISDIR/ENOTEMPTY/ELOOP/ENOSPC/EMFILE/EBADF/EINVAL` | `scripts/kshell/tmpfs/0.2.0/errors.tmt` | 全绿；预期错误 `TMPFS_TEST_ERR <errno>` + runner 退出 0 | M |

### M7 回收与验收

| # | 工作包 | 内容 | 文件范围 | 验收 | 规模 |
|---|---|---|---|---|---|
| M7-1 | dcache 回收 | `dcache_prune_unused` / `prune_all`、LRU、计数上限、`d_mount_count` 保护；`tmpfs_test prune` | `src/vfs/dcache.cpp`、`src/vfs/test/tmpfs_test_cmds.cpp` | prune 前后 `getdents/stat/open` 结果完全一致（证明 dcache 只是缓存） | M |
| M7-2 | 泄漏与计数 | churn（反复建/删/改名）+ 强制 umount；断言 sb/dentry/inode/file/chunk 全归零 | `src/vfs/test/tmpfs_test_cmds.cpp`、`scripts/kshell/tmpfs/0.2.0/churn.tmt` | `leakcheck` 全 0；`status` 未初始化 | M |
| M7-3 | 全矩阵 + 文档收尾 | 跑全部 `.tmt` + SCRIPT smoke；契约矩阵 tmpfs 列逐行填结果；结构草案/台账同步；`vfs_0_2_draft` 的 0.2.0 行改「已过」 | `Docs/SparrowOS_user_call/*`、`Docs/vfs/vfs_stability_ledger_draft.md` | 文档与实测一致；没有「未验证却标绿」的行 | M |
| M7-4 | 验收证据归档 | TCG/SPDB 输出、`RESULT/REASON`、`.tmt` 结果摘要入 `../real_mechain_test/`（机器事实与日志路径不进 kernel 仓） | `../real_mechain_test/docs/` | 报告可复现；kernel 仓只留机制结论 | S |

---

## 3. 并行计划（子代理批次）

原则：**接口先冻结，再并行；文件范围重叠就不并行。**

| 批次 | 并行工作包 | 串行前置 | 说明 |
|---|---|---|---|
| B1 | M0-1（锁档案） ∥ M0-2（UABI） ∥ M0-4（咬合复核） | — | 三者文件不重叠；M0-4 是设计动作，可与代码并行 |
| B2 | M0-3 → M1-1 | B1 | 模块骨架与对象定义串行，避免头文件打架 |
| B3 | M1-2 ∥ M1-3 | M1-1 | hash 与 view/mount 文件分离；接口由 M1-1 冻结 |
| B4 | M1-4 → M2-1 | B3 | 单测先立，再开发后端 |
| B5 | M2-2 → M2-3；M2-4 ∥ M2-6 | M2-1 | `tmpfs_test` 骨架与 Python runner 可并行（marker 协议已冻结） |
| B6 | M2-5 | B5 | **本轮终点**：M2-5 判绿后暂停 |
| — | ~~暂停，重新规划 M3 / 0.2.0.1 与 M4–M7 的顺序~~ **2026-12-13 已拍板：M3 先做，M4–M7 随后** | B6 | 见 §0.5 D9–D12 与 `vfs_0.2.0.1_vfs_usercall.md` |
| B7 | M3-1 → M3-2 → M3-3 → M3-4 → M3-5（0.2.0.1） | M2 | 都碰 `process.h` / `syscall.cpp` / `uexec.cpp`，必须串行；M3-4 依赖前两包的产物 |
| B8 | M4-1 → M4-2 → M4-3 → M4-4 | B7 | 同一文件 `namespace.cpp`，必须串行 |
| B9 | M5-1 → M5-2 → M5-3 | B8 | 路径解析同一文件，串行 |
| B10 | M6-1 ∥ M6-2 | B9 | `page.cpp` 与 `super.cpp` 分离 |
| B11 | M6-3 → M6-4 → M7-1 → M7-2 → M7-3 → M7-4 | B10 | 收尾必须串行，验收不能并行拼凑 |

**最大并行度**：2 个实现子代理。再多就是文件冲突和 review 带宽耗尽，不是加速。

---

## 4. 子代理指挥协议（每个工作包一次）

### 4.1 PM（我）在每个 WP 前做的事

1. 冻结接口：把头文件里的签名、字段、错误码写死，并指明**不能改**的部分；
2. 写 WP brief：编号、目标、允许文件清单、验收命令、已知陷阱（引用结构草案 §6/§7 条款）；
3. 指定验证层级：宿主单测 / `tmpfs_test` / SPDB / TCG，四选一并说明理由；
4. 不把「顺便重构」写进 brief。

### 4.2 子代理的硬约束（写进每次 prompt）

```
1. 只改 allowlist 里的文件；需要改别的文件 → 停下报告，不许顺手改。
2. 不许新增/修改 ABI：调用号、class、errno、结构体布局一律以已冻结头文件为准。
3. 不许新增锁：需要新锁 → 停下报告；锁序以 Docs/LockDiscipline.md 为准。
4. 构建入口只有 scripts/build_image.sh；不许用 build/（clang++）。
5. 必须实际运行验收命令，并把输出尾部贴回；没跑就说没跑，不许写「应该能过」。
6. 不要 git commit / git add；提交由 PM 做。
7. 不实现「以后可能用」的字段/分支；0.2.0 用不到的就不写。
8. 每个失败/取巧点必须在报告里列出，不许隐藏。
```

### 4.3 子代理交付格式

```
WP: <编号>
改动文件: <列表，含行数变化>
接口实现: <对照 brief 的签名逐条说明>
验收输出: <命令 + 关键输出尾部>
偏离 brief: <无 / 具体项 + 理由>
未决问题: <需要设计方或 PM 拍板的点；没有就写「无」>
```

### 4.4 PM 的 review 清单（每 WP）

- [ ] 改动是否只在 allowlist 内
- [ ] 是否偷偷加了字段/错误码/锁
- [ ] 锁序是否与档案一致（尤其 `d_lock → dcache->lock` 不能反）
- [ ] 「清零 ≠ 构造」：非平凡类型是否 `placement new` / 显式构造
- [ ] 是否引入 `%xmm`/向量指令（FPU 纪律）
- [ ] 错误码是否与 §5.1/§5.2 一致
- [ ] 验收命令是否真的跑过、判据是否真的满足
- [ ] commit 粒度：一个逻辑变更；message 写 what/why/ref + 设计方反馈

---

## 5. 每跳门禁（Definition of Done）

任何 WP 的 commit 必须满足：

1. **构建**：`scripts/build_image.sh` 零错误（g++ / `build/kernel/`）；
2. **运行时**：能跑到 `RESULT=KSHELL` 且 `REASON=MATCH`；本跳确实跑不了 TCG → commit message 写明原因；
3. **测试**：本 WP 的验收项全绿；负向用例也要跑；
4. **文档**：形状/接口变化同步结构草案；锁变化同步 `LockDiscipline.md`；稳定性判断变化同步台账；
5. **历史**：commit message 记录设计方反馈原文（若有否决/修正）与修正理由。

里程碑门禁额外要求：

- M0/M1：宿主单测 + 构建 + TCG；
- M2–M7：对应的 `.tmt` 全绿 + `leakcheck` 全 0 + 构建 + TCG；
- M7：再加 SCRIPT smoke + 契约矩阵填表 + 文档收尾。

---

## 6. 风险 → 工作包映射（沿用结构草案 §9）

| 风险 | 落在哪个 WP | 止损动作 |
|---|---|---|
| R1 目录真相与 dcache 双份名字分叉 | M2-1 / M4-* | 所有命名空间变更只走 §7.3 事务；出现第二条改名路径即停 |
| R2 `s_vfs_lock` 粗粒度 | M0-1 / M7-3 | 0.2.0 接受；0.2.4 前复核，数据说话再拆 |
| R3 inode 当 `pure_mem_t` 的旧 cast | M1-1 / M3-4 | 0.2.0 不 publish inode 树；M1-1 前先做 cast 审计 |
| R4 dcache 无界增长 | M7-1 | 计数上限 + prune；0.2.3 接 shrinker |
| R5 锁内缺页/睡眠 | M2-2 / M6-1 | 先拷内核 staging；chunk pin 后放锁拷贝 |
| R6 rename 替换打开文件 | M4-3 | 专项：打开-rename-覆盖-unlink-close |
| R7 getdents cookie 错位 | M5-2 | 单调 `d_off` + 「读一半删/建再续读」 |
| R8 无凭据导致权限矩阵不可验收 | M6-3 / M7-3 | 只存 uid/gid；矩阵标「0.2.0.x 补课前不验」，不假绿 |
| R13 挂载点做成全局 dentry 标志 | M1-3 / M2-4 | mountpoint 只在 `view->mounts` 解析；两 view 同 dentry 不同挂载专项 |
| R14 `tmpfs_test` 卸不干净 | M2-4 / M7-2 | 末尾强制 umount + `vfs_view_put`；计数归零断言 |
| R15 `uexec` 传 view 提前释放 | M3-4 | process 持引用；线程组最后一个退出才放 |

---

## 7. 已拍板（2026-12-13）

见 §0.5。这里只留**执行口径**，不再列问题：

- 目录：`src/vfs/`（core）、`src/fs/tmpfs/`、`src/vfs/test/`；头文件
  `src/include/vfs/`、`src/include/fs/tmpfs/`（后续 `src/fs/ravenfs/` + `src/include/fs/ravenfs/`）。
- 提交权：PM。
- 0.2.0.0 不接新 syscall；M3 整包推迟到 0.2.0.1。
- 本轮止于 M2 判绿，随后暂停重排。
- SPDB 门禁频率、锁类型、宿主单测范围按 §0.5 执行。

---

## 8. 追溯表：WBS → 功能矩阵（结构草案 §5.1）

| 功能行 | 工作包 |
|---|---|
| `openat` | M2-2（后端）、M4-*（名字操作）；syscall 接线 → 0.2.0.1（M3-3） |
| `read/write` | M2-2（页/洞）；syscall 接线 → 0.2.0.1（M3-3）；console 泛化不在 0.2.0.1（D12，fd1/2 继续走环） |
| `close` | 0.2.0.1（M3-1）；`tmpfs_test close` 在 M2-5 |
| `lseek` | M2-2（f_pos 由上层）；syscall → 0.2.0.1 |
| `fstat` | M2-2；syscall → 0.2.0.1 |
| `mkdir/rmdir` | M4-1 |
| `unlink` | M4-2 |
| `rename` | M4-3 |
| `link` | M4-4 |
| `symlink/readlink` | M5-1 |
| `getdents64` | M5-2 |
| `chdir/getcwd` | M5-3 |
| `truncate/fallocate` | M6-1 |
| `statfs` | M6-2 |
| `mknod`（空桩） | M6-3 |
| `fsync` | M6-3 |
| `mmap/msync` | 0.2.2，不在本 WBS |
| `ftruncate/newfstatat/pread/pwrite` | 0.2.0.x，不在本 WBS |
| dcache 回收 / 泄漏 | M7-1 / M7-2 |
| view 隔离 | M1-3 / M2-4 / M7-2 |

---

## 9. 提交节奏（预计 commit 形态）

- 每个 WP：1–3 个 commit（基础设施 / 功能 / 测试+文档）；
- 里程碑收口：1 个「验收 + 文档同步」commit（不带新功能）；
- M0-4、M7-3 这类纯设计/纯文档的 commit 允许不跑 TCG，但 message 必须写明；
- 不把「重构 + 功能」塞进同一个 commit（宪法 §7.2）。

---

## 10. 参考

- `Docs/vfs/vfs_0_2_draft.md` §11（切片与判绿）、§4（契约矩阵）
- `Docs/vfs/vfs_0_2_0_tmpfs_struct_draft.md` §5（功能矩阵）、§6（不变量/锁）、
  §7（关键算法）、§8（施工顺序）、§9（风险）
- `Docs/vfs/tmpfs_test_cmd_draft.md` §5（命令）、§6（SPDB）、§10（验收）
- `Docs/LockDiscipline.md`（锁分法与锁序唯一总表）
- `Docs/CONSTITUTION.md` §1.3（构建）、§3.3（锁）、§7（史官纪律）
- `dev_tools/spdb/README.md`、`dev_tools/kshell-ci/run-script.sh`

---

## 11. M2 收口记录（2026-12-13）

**判绿证据（全部实跑）**

| 门禁 | 结果 |
|---|---|
| `make -C tests/host run_vfs_host` | `##VFS_UNIT_PASS##` pass=232 |
| `make -C tests/host run_tmpfs_host` | `##TMPFS_UNIT_PASS##` pass=373 |
| `scripts/build_image.sh` | EXIT=0，零编译警告 |
| `dev_tools/tcg-trace --stop-on '##KSH_READY##'` | `RESULT=KSHELL` + `REASON=MATCH` |
| SCRIPT `tmpfs_smoke.txt` | `RESULT=OK failed=0`；末次 `LEAK 0/0/0` |
| SPDB `basic.tmt`（`tmpfs_test_e2e.sh --accel tcg`） | `RESULT=PASS passed=23 failed=0`，含 `expect_leak_zero` |

**本阶段交付的代码面**

- VFS core：对象/引用计数、全局 dcache + inode_hash、view/mount/path、
  路径解析、open/mkdir/unlink/rmdir、read/write/lseek/fstat/truncate/fsync。
- tmpfs：sb/inode 容器、目录真相（树+创建序链）、名字操作、页数据面、
  ENOSPC/页释放、根挂载与子挂载、显式 mount 参数。
- `tmpfs_test`：持久 ctx + 私有 view + `file_t*[256]` + 管理命令 + 文件命令。
- CI：`dev_tools/kshell-ci/tmpfs_test_spdb.py`、`tmpfs_test_e2e.sh`、
  `scripts/kshell/tmpfs/0.2.0/basic.tmt`。

**遗留到后续切片的口径（不在 M2 拍）**

1. `pin_count` 是否参与 truncate/release 跳过判断 → **0.2.3**（shrinkable 路径必须看）。
2. write 中途 `-ENOMEM` 的整笔回滚 vs 保留前缀 → **0.2.0.1**（syscall 面定短写语义）。
3. 跨 sb 路径事务的两级 `s_vfs_lock` → **M4 rename/link**（并同 commit 更新 `LockDiscipline.md`）。
4. `tests/` 被 `.gitignore` 整目录忽略；`.tmt` 用 `git add -f` 收录。
   若将来测试源码变多，再单独开一笔改成「忽略二进制、放行 `tests/**/*.tmt`」。
5. `krwlock` 宿主桩目前在 `vfs_host_test.cpp` / `tmpfs_host_test.cpp` 各一份；
   第三个宿主测试出现时抽公共 shim。

**下一步**：按 §0.5 暂停，与设计方重排 M3（0.2.0.1 syscall 面）与
M4–M7（tmpfs 完全体剩余）的顺序。

---

## 12. M3（0.2.0.1）收口记录（2026-12-14）

**判绿证据（全部实跑）**

| 门禁 | 结果 |
|---|---|
| `make -C tests/host run_vfs_host` | `##VFS_UNIT_PASS##` pass=300 |
| `make -C tests/host run_tmpfs_host` | `##TMPFS_UNIT_PASS##` pass=373 |
| `scripts/build_image.sh` | EXIT=0，零新警告 |
| `dev_tools/tcg-trace --stop-on '##KSH_READY##'` | `RESULT=KSHELL` + `REASON=MATCH` |
| SCRIPT `vfs_smoke.txt` | `RESULT=OK failed=0`；串口 `UVFS_OK` + `UVFS_PERSIST_OK`；两次 uexec exit=0 |
| SCRIPT `tmpfs_smoke.txt` | `RESULT=OK failed=0`；末次 `LEAK dcache=0 inodes=0 nr_open=0`（GLOBAL inodes=1 = kshell 常驻根） |
| SCRIPT `console_ring_0_1.txt` | `RESULT=OK failed=0`；`stdout writes=1 bytes=6` 与 0.1 口径一致 |
| SCRIPT `user_0_0_0.txt` | `RESULT=OK failed=0`；`uhello exit=7` |
| SPDB `basic.tmt` | `RESULT=PASS passed=23 failed=0`（含 `expect_leak_zero`） |

**本阶段交付的代码面**

- fd：`process.fds` 红黑树（fd≥3 → `file_t*`，可共享）+ `kmutex fd_lock`；
  `vfs_fd_alloc/get/close/close_all`；收尸排空。
- namespace：`kshell_view` 启动时自动挂空 tmpfs 根；`process->view` 持引用；
  `uexec` 传引用、收尸归还；`tmpfs_test` 私有 view 仍隔离。
- syscall：`openat(257)/read(0)/close(3)/fstat(5)/lseek(8)`，全 class 1 SHADOW；
  `write` 的 fd 1/2 环路径不变，fd≥3 走 VFS；`user_mem::write_span`。
- userland：runtime 五个 shim；`uvfs` / `uvfs_check` 跨进程闭环。

**遗留口径（0.2.0.1 明确不做的）**

1. ~~无 handle 表（D11）~~ **已确认（D13）**：采用 Linux 式引用计数，`file_t` 已去掉
   `f_handle`；`dup` 将来只多一个表项共享同一 `file_t`。
2. **只支持绝对路径 + `AT_FDCWD`**：没有 `process->cwd`，`chdir/getcwd` 未接；
   相对路径 `-EINVAL`。
3. ~~fd 0/1/2 仍是特例（D12）~~ **已由 D-3 解决**：0/1/2 是普通表项，
   分别装 `/stdin.txt`、`/stdout.txt`、`/stderr.txt`；`out_ring` 已整体删除（D-5）。
4. **`kshell_view` 根参数写死**（4096 页 / 512 inode）：尚未接 boot.cfg。
5. **泄漏判据改增量**：`tmpfs_test leakcheck` 从 0.2.0.1 起报「相对根 mount 前基线」的
   增量；全局原值见 `TMPFS_TEST_GLOBAL`。
6. **用户输出缓冲必须先驻留**：`user_mem::read/write_span` 只拷已驻留页，不代触发缺页；
   用户程序把缓冲交给 `read/fstat` 前要自己写一次。后续 libc 封装应把这条写进约定。
7. **VFS 五个调用只走影子**：`user_syscall_dispatch` 不为它们加 IF=0 直通；
   没有 priv_stack 的上下文会落 `-ENOSYS`。

**下一步**：M4–M7（tmpfs 完全体：namespace / symlink+getdents / truncate+statfs / 回收），
之后 0.2.2（file-backed mmap）、0.2.3（swap/回收压力）、0.2.4/0.2.5（RavenFS）。

---

## 13. 0.2.0.x 补票（2026-12-14 设计方拍板）

M3 判绿后不立即进 M4；先把 0.2.0.1 暴露的欠账补掉（D13–D18）。
**不着急**：每票仍是独立可编译/可回归的一跳，按下面顺序串行。

| # | 补票 | 内容 | 判绿 |
|---|---|---|---|
| D-1 | cwd + `chdir/getcwd` | `process->cwd` 初始 `/`；相对路径从 cwd 解析；`chdir(80)` / `getcwd(79)` SHADOW；收尸 `path_put(cwd)` 在 `vfs_view_put` 之前 | 用户程序 `chdir("/a")` → `getcwd` 得 `/a`；相对 `openat("f")` 命中 `/a/f`；跨子挂载 `..` 与 getcwd 正确；旧回归绿 |
| D-2 | kshell_view 参数接 boot.cfg | `vfs.kshell.max_pages` / `vfs.kshell.max_inodes`，缺失回退 4096/512；非法值回退（warning 入 dmesg 环） | **已落地 2026-12-14**：`[uexec] view ... root_pages=<n> root_inodes=<n>` 可见；自定义 1234/77 生效，0/超大值回退 4096/512 |
| D-3 | fd0/1/2 正规化 | 见 D15；`uexec` 收尸后 dump `/stdout.txt`、`/stderr.txt`；`read(0)` 读到 EOF；`close(1)` 合法 | **已落地 2026-12-14**：fd 空间 0..255；`uvfs` 断言 `fstat(1).st_size=8`、`fstat(0).st_size=0`；marker 经 dump 上串口；旧 `console_ring_0_1*` 的字节统计退役 |
| D-4 | 文档/契约清扫 | D13 引用计数口径、D17 影子策略、D18 缓冲驻留；删除 `f_handle` 字段与过期注释；`out_ring` 标记退役（D-5 删除） | **已落地 2026-12-14**：`file_t` 去掉 `f_handle`；`FD_INFO` 改打 f_count；user_runtime 写明缓冲驻留义务 |

顺序：**D-1 → D-2 → D-3 → D-4**。D-3 会改变用户输出通道，放在最后并单独回归。

---

## 14. 0.2.0.x 补票收口（2026-12-14）

| 票 | 结果 | 关键提交 |
|---|---|---|
| D-1 cwd | `process->cwd` 初始 `/`；`chdir(80)`/`getcwd(79)`；相对路径 | `d159d65` |
| D-2 boot.cfg | `vfs.kshell.max_pages` / `max_inodes`；`[uexec] view ... root_pages=` 可见 | `8947538` |
| D-3 fd0/1/2 | 0..255 普通表项；`/stdin.txt`、`/stdout.txt`、`/stderr.txt`；uexec dump | `8e27e7f` |
| D-4 清扫 | 去 `f_handle`；影子/缓冲约定入档 | `e49f5d6` |
| D-5 | 删除 `out_ring` | `out_ring.h/.cpp`、`process::out[2]`、uexec drain/stat 全部移除；用户输出只剩 `/stdout.txt`、`/stderr.txt` dump | 本笔 |

**口径（已生效）**

- **引用计数而非 handle（D13）**：fd 表项直接持 `file_t*`，每项 1 个 `f_count`；
  没有全局 handle 号。
- **VFS 只走影子（D17）**：读盘可能阻塞，`openat/read/write/close/lseek/fstat/chdir/getcwd`
  只在 priv_stack（IF=1）执行；`dispatch` 落到这些 nr 一律 `-ENOSYS`。
- **用户缓冲必须先驻留（D18）**：`user_mem::read_span/write_span` 只拷已驻留页；
  用户程序把缓冲交给 `read/fstat/getcwd` 前要自己写一次（见 `user_runtime.h`）。
- **out_ring**：已整体删除（D-5）。`process::out[2]`、`out_ring.h/.cpp`、
  uexec 的 drain/stat 全部移除；用户输出只由 `/stdout.txt`、`/stderr.txt` dump。

**测试口径变更**

- `console_ring_0_1*` 脚本的「环字节统计」退役；只保留 `RESULT=OK failed=0`。
  用户输出改由 `[uexec] stdout:` / `[uexec] stderr:` dump 呈现。
- `TMPFS_TEST_FD_INFO` 的第 2 列由 handle 改为 `f_count`（无 handle 层）。

---

## 15. M4 命名空间收口记录（2026-12-14）

**判绿证据（全部实跑）**

| 门禁 | 结果 |
|---|---|
| `make -C tests/host run_vfs_host` | `##VFS_UNIT_PASS##` pass=299（见下方说明） |
| `make -C tests/host run_tmpfs_host` | `##TMPFS_UNIT_PASS##` pass=671 |
| `scripts/build_image.sh` | EXIT=0 |
| `dev_tools/fpu-vector-check/check.sh` | 命中 0 条 |
| SPDB `namespace.tmt` | `RESULT=PASS passed=69 failed=0`（M4-1/2/4 段） |
| SPDB `rename.tmt` | `RESULT=PASS passed=102 failed=0`（6 类 rename） |
| SPDB `basic.tmt` | `RESULT=PASS passed=23 failed=0`（回归） |

**提交链**

| WP | 提交 | 内容 |
|---|---|---|
| M4-1 | `dc42d4e4` | rmdir 挂载点 `-EBUSY`（父侧 `d_mount_count`）；`namespace.tmt` 建/删段 |
| M4-2 | `95eafe92` | unlink 用例：打开-删-关闭时序、orphan、负项失效、同名重建（实现未改） |
| M4-3 | `fc08b771` | `vfs_rename` + dcache `d_move` + tmpfs 目录三段式（`prepare/commit/discard/rename_take`）；`rename.tmt` |
| M4-4 | `be60a442` | `vfs_link` / `tmpfs_link`；`link` 命令；`namespace.tmt` M4-4 段 |

**代码面**

- 命名空间：`mkdir/rmdir/unlink/rename/link` 的 VFS 语义层与 tmpfs 后端闭环；
  `rename` 支持同目录原位改键、跨目录迁移、替换、`RENAME_NOREPLACE`、
  目录后代检查、`EXDEV`、挂载点 `EBUSY`；`RENAME_EXCHANGE` → `-EOPNOTSUPP`。
- dcache：`d_move` 是后端 rename 成功后唯一的缓存迁移点；名字副本在调用后端前
  分配，失败路径 dentry 不变。
- 测试命令：`tmpfs_test` 已具备 `mkdir/rmdir/unlink/rename/link/truncate` 等
  命名空间子命令。

**口径与遗留**

1. **M4 只做内核 API + `tmpfs_test`**：`mkdir/rmdir/unlink/rename/link` 的
   syscall 接线尚未做，等 M5/M6 语义稳定后按 0.2.0.1 的同一套影子策略追加。
2. **`.tmt` 仍由 SPDB runner（`dev_tools/kshell-ci/tmpfs_test_spdb.py`）驱动**：
   SCRIPT 前端当前只有 `tmpfs_smoke.txt` 极简顺序 smoke，不含 `expect_*` 断言。
   是否把 `.tmt` 收编进 SCRIPT 前端（in-guest runner 或前端期望指令）待设计方拍板。
3. **`vfs_host` 299 与 §12 的 300**：D-4 删除了 `file.f_handle` 那一条宿主断言，
   `fail=0`；§12 记录的是删除前的数值，不回改历史，以本节 299 为准。
4. **`.` / `..` 名字的错误码按父路径先解析**：根/目录下的名字 → `-EINVAL`；
   普通文件下的 `.` → `-ENOTDIR`（与 `unlink/rename` 同口径，`namespace.tmt`
   两种情况都覆盖）。

---

## 16. M5 路径语义收口记录（2026-12-14）

**判绿证据（全部实跑）**

| 门禁 | 结果 |
|---|---|
| `make -C tests/host run_vfs_host` | `##VFS_UNIT_PASS##` pass=299 |
| `make -C tests/host run_tmpfs_host` | `##TMPFS_UNIT_PASS##` pass=1046 |
| `scripts/build_image.sh` | EXIT=0 |
| `dev_tools/fpu-vector-check/check.sh` | 命中 0 条 |
| SPDB `path.tmt` | `RESULT=PASS passed=50 failed=0` |
| SPDB `getdents.tmt` | `RESULT=PASS passed=37 failed=0` |
| SPDB `cwd.tmt` | `RESULT=PASS passed=50 failed=0` |
| SPDB 回归 | `namespace` 69/69、`rename` 102/102、`basic` 23/23 |

**提交链**

| WP | 提交 | 内容 |
|---|---|---|
| M5-1 | `661c1e03` | `symlink/readlink` + 路径解析跟随（`VFS_PATH_MAX=4096`、`VFS_MAXSYMLINKS=40`、`VFS_WALK_NOFOLLOW`） |
| M5-2 | `fe8a6140` | `getdents64`（`readdir.cpp`、`tmpfs_dir_t.parent_ino`、`TMPFS_TEST_DIRENT`） |
| M5-3 | `0ef30872` | `chdir/getcwd` 命令与 `cwd.tmt`；修 `cursor_next` 跨挂载赋值顺序缺陷 |

**代码面与口径**

- 路径解析：中间段符号链接一律展开；最终段由 `VFS_WALK_NOFOLLOW` 决定是否保留
  LNK 正项。`vfs_open` 把 `O_NOFOLLOW + LNK` 翻成 `-ELOOP`；`unlink/rmdir/rename/link`
  的最终段不跟随（删/搬的是名字本身）。
- 相对 target 以链接所在目录为基准，绝对 target 从当前 view 根重启；展开递归
  次数上限 40，拼接路径上限 4096。
- `getdents`：`. / ..` 由 `tmpfs_dir_t.parent_ino` 合成；真实条目沿 `by_off`；
  `d_reclen` 8 字节对齐；`f_pos` 由 VFS 层推进到最后一条 `d_off`，后端不写。
- `getcwd`：跨挂载经 `mnt_parent/mnt_mountpoint` 拼出挂载点路径；`cwd.tmt` 的
  `/m → ..` 仍为 `/m`、再 `..` 回 `/`。
- **M5 只做内核 API + `tmpfs_test`**：`symlink/readlink/getdents64` 的用户 syscall
  尚未接线；`chdir/getcwd` 在 D-1 已接（syscall 79/80）。
- **`.tmt` 仍由 SPDB runner 驱动**；SCRIPT 前端收编待设计方拍板（同 §15 遗留 2）。

---

## 17. M6 数据面与限额收口记录（2026-12-14）

**判绿证据（全部实跑）**

| 门禁 | 结果 |
|---|---|
| `make -C tests/host run_vfs_host` | `##VFS_UNIT_PASS##` pass=299 |
| `make -C tests/host run_tmpfs_host` | `##TMPFS_UNIT_PASS##` pass=1285 |
| `scripts/build_image.sh` | EXIT=0 |
| `dev_tools/fpu-vector-check/check.sh` | 命中 0 条 |
| SPDB `data.tmt` | `RESULT=PASS passed=139 failed=0` |
| SPDB `errors.tmt` | `RESULT=PASS passed=337 failed=0` |
| SPDB 回归 | `cwd` 50/50、`getdents` 37/37、`path` 50/50、`basic` 23/23 |

**提交链**

| WP | 提交 | 内容 |
|---|---|---|
| M6-1 | `cd81919a` | `vfs_fallocate` / `tmpfs_fallocate`（mode 0、KEEP_SIZE、PUNCH_HOLE|KEEP_SIZE；ENOSPC 预判） |
| M6-2 | `3ba86223` | `vfs_statfs` / `tmpfs_statfs`；`stat_<key>` runner 变量；限额对账 |
| M6-3 | `c171cc17` | `vfs_mknod` / `tmpfs_mknod` 空桩；设备 open `-ENODEV`；`vfs_ioctl` `-ENOTTY` |
| M6-4 | `66a38c0f` | `errors.tmt` 全负向矩阵（含 256 次 open 的 EMFILE 段） |

**代码面与口径**

- `truncate`：缩小释放整页并零化尾页；扩大为稀疏洞；页内 `[new_size,page_end)` 零化。
- `fallocate`：mode 0 只补缺失页（已有页内容不动）并扩展 `i_size`；KEEP_SIZE 不改 size；
  PUNCH_HOLE|KEEP_SIZE 释放整页 + 零化边缘；PUNCH 单独 / ZERO_RANGE / COLLAPSE /
  INSERT → `-EOPNOTSUPP`；ENOSPC 在分配前按缺失页数一次判定。
- `statfs`：`f_type=s_magic`、`bsize=frsize=4096`、`blocks=max_pages`、
  `bfree=bavail=max_pages-nr_pages`、`files=max_inodes`、`ffree=max_inodes-nr_inodes`；
  四个计数在 `s_lock` 内一次快照。SPDB runner 把 `TMPFS_TEST_STAT` 的数值键
  暴露成 `stat_<key>`。
- `mknod`：只建 REG/CHR/BLK inode（`i_rdev` 可见），FIFO/SOCK/目录拒绝；
  设备节点 open 在 VFS 正项入口统一 `-ENODEV`。`vfs_ioctl` 对合法 file 一律
  `-ENOTTY`；`vfs_fsync` 空后端返回 0。
- **M6 只做内核 API + `tmpfs_test`**：`fallocate/statfs/mknod/ioctl` 的用户 syscall
  尚未接线；`truncate` 仅有按路径版本，`ftruncate` 仍属 0.2.0.x。
- **`.tmt` 仍由 SPDB runner 驱动**；SCRIPT 前端收编待设计方拍板（同 §15 遗留 2）。

---

## 18. M7 回收与验收收口记录（2026-12-14）

**判绿证据（全部实跑）**

| 门禁 | 结果 |
|---|---|
| `make -C tests/host run_vfs_host` | `##VFS_UNIT_PASS##` pass=299 |
| `make -C tests/host run_tmpfs_host` | `##TMPFS_UNIT_PASS##` pass=2531 |
| `scripts/build_image.sh` | EXIT=0 |
| `dev_tools/fpu-vector-check/check.sh` | 命中 0 条 |
| `.tmt` 全矩阵（10 套） | `basic 23`、`namespace 69`、`rename 102`、`path 50`、`getdents 37`、`cwd 50`、`data 139`、`errors 337`、`prune 44`、`churn 488`；全部 `RESULT=PASS failed=0` |
| SCRIPT `tmpfs_smoke.txt` | `##SCRIPT_DONE## status=OK failed=0`；`LEAK pages=0` |
| SCRIPT `vfs_smoke.txt` | `UVFS_OK` + `UVFS_PERSIST_OK`，两次 uexec exit=0 |
| SCRIPT `user_0_0_0.txt` | `uhello exit=7` |
| SCRIPT `console_ring_0_1.txt` | `hello` / `oops` 经 uexec dump |

> SCRIPT smoke 取证时必须用**入库基线** `configs/initramfs_config.json` 重新打包
> initramfs；本机 `var/initramfs_config.json` 是 22 文件的覆盖集，不含这些脚本，
> 直接跑会静默降级 SCREEN（表现 `##KSH_READY##` 后 TIMEOUT，不是内核缺陷）。

**提交链**

| WP | 提交 | 内容 |
|---|---|---|
| M7-1 | `87d84470` | `dcache_prune_unused/all` + `tmpfs_test prune`；prune 前后用户可见结果不变 |
| M7-2 | `0bada406` | `leakcheck pages=` 增量；`churn.tmt` 32 轮 / 宿主 64 轮全零 |
| M7-3 | 本笔 | 全矩阵取证 + 契约矩阵/台账/结构草案收口 |
| M7-4 | 见 `real_mechain_test` | **2026-12-14 已跑通**：实机 `vfs_smoke` → `UVFS_OK` + `UVFS_PERSIST_OK`，两次 uexec exit=0，无 PANIC，34s 后自动回 Linux；机器事实/日志在同仓 `logs/20261214-014310_lpvice_run.md`（commit `1d9fa13`） |

**代码面与口径**

- dcache：LRU 逐条摘链、锁外 `vfs_inode_put` + `vfs_dentry_free`；先子后父，
  `prune_all` 收敛；根/挂载点/cwd 持引用的 dentry 不摘。
- 泄漏判据：`TMPFS_TEST_LEAK dcache/inodes/nr_open/pages` 四项均为相对根 mount
  前基线的增量；`reset` 保留基线。
- 契约矩阵：tmpfs 列除 `mmap`（0.2.2 才见真章，标「待观察」）外均有运行时证人；
  `syscall 边界`仍成立（0.2.0 只接 8 个调用，其余是内核 API）。
- **0.2.0 判绿 = M7 过**；0.2.0.x 的 syscall 面与 `newfstatat/ftruncate/pread/pwrite`
  仍按原计划后补，不改变本切片“tmpfs 完全体 + 全局 dcache”的验收结论。
