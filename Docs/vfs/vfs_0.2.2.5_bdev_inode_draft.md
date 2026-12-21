# VFS 0.2.2.5 — 块设备 inode + bdev address_space 实现规划（草案）

> **历史提示（2026-12-18，跳 4）**：kshell `uexec` 命令已退役，由 `run <path> [args...] [--mt_cpu_mask 0x<hex>]` + `wait <tid> <max_us>` 取代；本文中的 `uexec` 命令/日志/内部函数名属于当时的历史记录（含已删除的源码路径与 `uexec_assert.py`），现行设计见 `Docs/SparrowOS_user_call/kshell_archipelago_multiproc_draft.md`。

> 草案 — 2026-12-17。**这是 draft，不是契约；只是实现规划，不是施工授权。**
> 未过编译 / 未过测试 / 未冷却；设计方一句话即可覆盖。
>
> 上游（只引用、不改写）：
> - `Docs/vfs/vfs_0_2_draft.md` §5 / §11（0.2.2.5 切片）、§12（ABI 约束）、§13（R14/R16/R18）、§14
> - `Docs/SparrowOS_user_call/uabi_versioning_draft.md` §5.2 / §9（版本纪律）
> - `Docs/vfs/vfs_0.2.2_tmpfs_mmap.md`（0.2.2 已落地事实与边界）
> - `Docs/MemoryManagement/content_tree_draft.md`（host / content_tree / chunk 定位）
> - `Docs/MemoryManagement/chunk_layout_deself_flags_draft.md` 与 commit `794c432e`（**本跳的 chunk 新真值**）
> - `Docs/LockDiscipline.md`（锁序；本跳任何锁改动必须同 commit 同步）
> - `Docs/vfs/vfs_stability_ledger_draft.md`（字段/算法寿命台账）
> - 外部 audit 真值：`../ravenfs/audit/`（只读独立校验器；移植为 guest 载荷）
>
> 代码真值（2026-12-17，`794c432e` 之后；并已合入本文件 §1.3 的 S1 部分实现）：
> - `src/include/ummu/{chunk.h,page_index.h,host.h,content_tree.h,ensure.h,ummu.h}`
> - `src/include/vfs/{vfs_types.h,inode.h,file.h,open.h}`
> - `src/vfs/{inode_host.cpp,private_file.cpp,open.cpp,fd_table.cpp}`
> - `src/include/block_device.hpp`、`src/block/*`、`src/arch/x86_64/core_hardwares/NVMe/nvme_gendisk*.cpp`
> - `src/include/arch/x86_64/core_hardwares/NVMe/NVMe_surface.h`、`NVMe_init_and_shutdown.cpp`
> - `src/user/{syscall.cpp,user_mem.cpp,ummu_fault_default.cpp}`
> - `src/include/abi/usercall_abi.h`、`tests/host/kblk_fake_disk.h`
> - `../ravenfs/audit/audit_image.cpp`、`audit_entry.cpp`
> - S1 部分落地文件：`src/include/memory/AddresSpace.h`、
>   `src/memory/arch/x86_64/AddresSpace_lowhalf.cpp`、`src/include/ummu/{host.h,ummu.h}`、
>   `src/ummu/ummu.cpp`、`src/vfs/{inode_host.cpp,private_file.cpp}`、
>   `tests/host/writable_map_hook_host_test.cpp`、`Docs/LockDiscipline.md`

---

## 0. 一句话与边界

> **给块设备建一个真正的页缓存宿主（class = `CONTENT_BLOCK`）与全局 bdev inode：
> 读/写/mmap 统一走 content_tree 页缓存；写脏由「首次 writable 映射/写」立即标脏、
> 由「PTE dirty bit 扫描」补抓所有绕过内核的后续用户写；`msync`/`fsync`/`close`
> 回写，`evict` 提供干净丢/脏回写钩子；0.2.2.5 只建机制，不启 kswapd、不主动驱逐。**

### 0.1 设计方已拍板（2026-12-17）

| # | 决定 | 落实口径 |
|---|---|---|
| **D0-1** | **mmap 写脏可见性 = 「PTE dirty bit 扫描」+「首次 writable 映射/写」两条都做；不搞「保守写脏」落后路径** | ① 绝不因为在 `mmap()` 建 binding 就把整窗/未触页标脏；② 页第一次以可写 PTE 装进页表、或经 `write()/pwrite()` 写入时，立即在 chunk 上置 `kDirty`；③ 此后用户在已映射可写 PTE 上的 store 不再触发 #PF，由 `msync`/`fsync`/`close`/`sync`/`evict` 前扫描 PTE D 位补抓；④ 扫描清 D 后必须失效对应 TLB，保证之后的新写能重新置 D |
| **D0-2** | 沿用 `794c432e` 的 chunk 新布局 | `chunk.raw_meta`（`order[0:5]` / `state[6:11]` / `flags[12:23]` / 保留 `[24:63]`）；`kDirty/kWriteback/kUptodate/kAccessed/kDetached` 位已定义（2026-12-17 设计方：删除 `kLocked`，互斥由 `content_host_t::lock`/content_tree 锁 + `kWriteback`/pin 承担）、`kDetached` 已使用；**chunk 不再携带窗口偏移**，所有按 chunk 操作的新接口必须显式带 page_index key（字节偏移/页号），不得从 `chunk*` 反推偏移 |
| **D0-3** | **0.2.2.5 块设备查询接口只做两个 ioctl：`BLKSSZGET`（逻辑块大小）与 `BLKGETSIZE64`（64 位字节容量）；其它块设备身份/归属/生命周期体系全部推迟到 0.2.7** | 0.2.2.5 不实现：`BLKGETSIZE`（旧 32 位/扇区接口）或其它块 ioctl、完整 `/dev` 自动设备树/devtmpfs/udev、sysfs/uevent/设备属性面、NVMe Identify 元信息导出（NGUID/UUID/EUI64/序列号/型号/固件版本等）、GPT/MBR 完整身份元信息（PARTUUID/Type GUID/Disk GUID、`by-*` 符号链接）、热插拔/namespace 增删/容量变更事件、完整设备注册表所有权与 unregister/offline 生命周期重构。**唯一纳入的静态夹具**：`kthread_ymir` 启动时把现有 NVMe NS 与现有 GPT 分区建成 `/dev/nvmexny` 与 `/dev/nvmexnypz` 块设备节点（只建节点/分区窗口，不导出 GPT/Identify 元信息、不做动态重扫，见 §5.1）；只保留最小 `bdev_register` 与 bdev inode 生命周期 |
| **D0-4** | **控制器 / 导出的 gendisk / bdev 表条目用侵入式双链表组织（设计方 2026-12-17 提议）** | `NVMe_Controller` 嵌链节点挂 NVMe 活动控制器链表；`kblk::gendisk` 基类嵌链节点挂导出的 gendisk 链；`bdev_entry_t` 嵌链节点挂 bdev 表链并内嵌整盘 `kblk::block_device` 值窗口（可拷贝的 `block_device` 本身不嵌节点）。dev_t 的 minor 在注册时分配并冻结在 entry 中，不用链位置/下标/指针编码。详见 §2.1 |
| **D0-5** | **dev_t 编码 / bdev 表落点采用最小口径（设计方 2026-12-17 拍板：同意作为 0.2.2.5 的临时凑合方案）** | ① 采用「全局 bdev 表 + 共享 bdev inode + 伪 bdevfs sb」；② `major/minor` 按 Linux 风格编码现在冻结，minor 在 `bdev_register` 注册时单调分配并冻结，不随链位置/下标/指针变化；③ bdev 表落点归 **VFS 模块**：`src/include/fs/bdev/` + `src/fs/bdev/`（具体文件名施工时按模块化纪律定），不放 `src/block`；④ D0-4 侵入链布局与 minor 注册时冻结不变；完整设备注册表/发现/命名/生命周期归属仍推迟到 0.2.7，本跳不为它提前冻结外部 ABI。**这是 0.2.2.5 临时凑合方案，非 0.2.7 最终生命周期体系**。详见 §2.1 / §8.2 |

### 0.2 本切片要做什么（来自 `vfs_0_2_draft.md` §11）

1. 块设备 inode + bdev address_space：`fault / dirty / sync / evict / msync / fsync`；
2. 块设备读写 `mmap`（允许 `MAP_SHARED` 读写；`MAP_PRIVATE` 继续走 `private_file_t`）；
3. `mknod` 设备节点接线（0.2.0 空桩转真），打开 `S_IFBLK` 节点解析到 bdev inode；
4. 移植 audit 探针为 guest 载荷，用真实块设备页缓存跑只读校验；
5. 只建机制：脏页只在 `msync` / `fsync` / `close` / 显式 `sync` /（0.2.3 接线的）`evict` 时回写；**不启 kswapd、不主动驱逐**。

### 0.3 明确不做

| 不做 | 归属 | 原因 |
|---|---|---|
| kswapd / 水位 / 主动回收压力测试 | 0.2.3 | R18：0.2.2.5 不主动驱逐 |
| swap-out / swap-in / `SWAPPED` 状态机 | 0.2.3 | 本跳只定义/消费 bdev 相关 flags |
| RavenFS 挂载 / extent 寻址 | 0.2.4 / 0.2.5 | bdev 是比 RavenFS 更便宜的真后端 |
| `/dev` 完整字符/块设备树、devtmpfs 自动发现、动态设备管理 | 0.2.7 | 本跳只在 `kthread_ymir` 启动时静态创建 NVMe NS 与 GPT 分区块设备节点（`/dev/nvmexny`、`/dev/nvmexnypz`）；不建设备发现/热插拔 |
| 块设备身份/元信息面（sysfs/uevent 等价物、NVMe Identify 元信息、序列号/NGUID/UUID 等） | 0.2.7 | 0.2.2.5 只用 `stat/fstat` 与两个 ioctl 查询；不建设备属性面 |
| GPT/MBR 完整身份管理：PARTUUID/Type GUID/Disk GUID 导出、`by-*` 符号链接、分区表重扫/动态分区管理 | 0.2.7 | 0.2.2.5 只为静态夹具用现有 `kblk::gpt` 建分区窗口和 `/dev/nvmexnypz` 节点，不导出 GPT 身份元信息、不做重扫 |
| 完整设备表所有权、热插拔/namespace 增删/容量变更、unregister/offline 全生命周期体系 | 0.2.7 | 本跳只为静态注册现有 NVMe gendisk + 最小 pin 防悬垂；不设计通用设备模型 |
| `BLKGETSIZE` 及其它块设备 ioctl（`BLKPBSZGET`/`BLKROGET`/`BLKRRPART`/NVMe passthrough 等） | 0.2.7 | D0-3：本跳 ioctl 白名单只有 `BLKSSZGET` 与 `BLKGETSIZE64` |
| `/proc` 文件 | 0.2.7 | 观测走新增的 bdev 只读计数器 + kshell 观测命令（2026-12-17 已确认，见 §6.2/§8.2） |
| `fork` / COW / 多进程共享页表模型 | 0.4 | 现有 binding / host 模型不变 |
| bdev `truncate` / `fallocate` / 扩容 | — | 块设备容量固定；VFS 层继续拒绝非 REG |
| 完整 async writeback worker / `MS_ASYNC` 真异步 | 留待后续 | 本跳 `MS_ASYNC` 处理见 §4.3 默认口径 |
| 块设备 bar 之外的特殊设备 mmap | — | `/dev/zero` 等 0.2.7 待拍板 |

### 0.4 ABI / 版本边界

- 仍属 **0.2.x** 同世代兼容增补：
  - `mknod`(133) 接线、`msync`(26) 新增、`ioctl`(16) 接线；
  - `mmap`(9) 复用，放开 `S_IFBLK` 文件背衬并接受 `MAP_NORESERVE`（见 §4）；
  - 新增/补齐常量必须先进 `abi/usercall_abi.h`，再改实现；
  - 版本号触发条件按 `uabi_versioning_draft.md` §9：同 minor 兼容增补不动 major。
- **class 注意**：`uabi_versioning_draft` 旧表把 `msync` 建议为 class 2 BLOCK；但 0.2.0.2 D-d 已定「会睡眠的 VFS 调用不能走 class 2 的 IF=0 分支」，**本跳把 `msync/mknod/ioctl` 全部按 class 1 SHADOW 接线**（`msync` 要等块 I/O，必须在线程态 IF=1）。该修正写进 UABI/文档。

---

## 1. 当前事实与缺口（`794c432e` 后）

### 1.1 已经具备的地基

- `chunk` 头部已是 `raw_meta` 元数据字：`order/state/flags` 通过 `constexpr` 访问器读写；
  `flags` 已有 `kDirty / kWriteback / kUptodate / kAccessed / kDetached`（不含 `kLocked`；互斥由 host/content_tree 锁承担），
  其中 `kDetached` 已被 BORROWED 延迟退休使用；**其余位尚无消费者**（本跳开始消费）。
- `page_index_t` 已改为显式键 XArray：
  - `find(off)` / `find_with_key(off,&off)` / `insert(off,chunk*)` / `erase(off)`；
  - `for_each([&](uint64_t off, chunk& c){...})` 与 `for_each_range` 回调携带 entry 起始字节偏移；
  - 结论：**新代码不再有 `c.in_window_off()` / `in_window_pfn`**；任何 `chunk*` 回调/快照必须同时带 `off`。
- `content_host_ops` 现字段：`chunk_load_or_found` / `release` / `range_ok` /
  `range_page_ok` / `chunk_lookup_resident` / `chunk_load_or_found_ro` /
  `retire_borrowed` / `chunk_cow_break` / `borrow_map_commit`。
  **尚无 `evict/sync`**，也没有 dirty 标记入口。
- `inode_host.cpp` 通用慢路径已存在：
  锁外分配帧 → 清零 → 锁外调 `i_op->readpage(ino, page_off, kva)` → `i_lock > host.lock`
  复核 `i_size` 并插入 `tree.pages`；失败成对回收。
  `inode_host_chunk_load_or_found` 当前要求 `host->klass == CONTENT_INODE`，且无
  `kUptodate` 置位。
- `kblk`：`gendisk / block_device / bio` 完整；`block_device::read/write/flush` 同步糖可用；
  `pio` 缓冲 `pbuf_t{pbase,size}` 要求物理地址按 DMA 对齐。
  `kblk_fake_disk.h` 支持宿主单测脚本化错误/延迟/队列满。
- NVMe 控制器有 `try_pin_fs()/unpin_fs()` 生命周期钉住计数；`NVMe_gendisk` 由控制器持有。
- VFS `mknod` 空桩：`tmpfs_mknod` 只建 `S_IFBLK` inode 并落 `i_rdev`，`vfs_open` 对非
  REG/LNK/DIR 一律 `-ENODEV`；`vfs_ioctl` 恒 `-ENOTTY`；`vfs_inode_alloc` 无条件把
  `host.klass` 设为 `CONTENT_INODE`；目录/CHR/BLK 不 publish `content_tree`。
- `inode_t` 内联 `content_tree tree`；`fill_stat` 的 `st_blksize` 硬编码 4096，
  `st_size` 取 `i_size`。
- 现有 syscall 表已接 0.2.0/0.2.2 的 `openat/read/write/pread/pwrite/lseek/fstat/fsync/...`
  和 `mmap(9)/munmap/mprotect`；**没有 `mknod(133)`、`msync(26)`、`ioctl(16)`**；
  `usys_mmap::check_file` 只允许 `S_IFREG`；`validate_args` 拒绝 `MAP_NORESERVE`。
- `vfs_read/vfs_write` 只在 `S_IFREG` 上取 `i_rwsem`；`vfs_ioctl` 未接 fops。

### 1.2 直接挡 0.2.2.5 的缺口

| # | 缺口 | 位置 | 影响 |
|---|---|---|---|
| G1 | 无全局块设备注册表 / dev_t 编码 | 只有 `NVMe_Controller::node_array` + `get_gendisk` | `mknod` rdev 无法解析到设备；0.2.7 `/dev` 还会再踩 |
| G2 | 无 bdev inode（`CONTENT_BLOCK`）与独立生命周期 | `vfs_inode_alloc` 固定 `CONTENT_INODE`；`inode_host` 拒绝非 INODE | 块设备页缓存无宿主 |
| G3 | `content_host_ops` 无 `evict/sync` | `host.h` | 回写/丢弃机制无法接 |
| G4 | 无 dirty/writeback 状态消费 | `chunk.flags` 已定义但无消费者 | 写脏不可见、无法回写 |
| G5 | 无 PTE D 位扫描/清除 API | `AddressSpace` 只有 `protect_low_half_range`（保留 D） | 无法补抓已映射可写 PTE 的后续写 |
| G6 | `readpage` 只有 `kva`，没有物理 paddr | `vfs_types.h` / `inode_host.cpp` | kblk `pbuf_t` 需要物理地址；bdev 无法直接用 |
| G7 | `S_IFBLK` 在 open/mmap/ioctl/fstat 面未放开 | `open.cpp`、`mmap_validate.h`、`vfs_ioctl`、`fill_stat` | 设备节点打不开、不能 mmap、拿不到 LBS |
| G8 | 无 `mknod/msync/ioctl` syscall、无 `MAP_NORESERVE` | `usercall_abi.h`、`syscall.cpp` | audit 当前源码直接用 `ioctl(BLKSSZGET)` + `MAP_NORESERVE` |
| G9 | audit 当前用 `MAP_PRIVATE` | `audit_image.cpp` | 按 0.2.2 D4 会绑 `private_file_t` 懒播种，**绕开 bdev 页缓存**（见 §6.4） |
| G10 | 无 bdev 访问控制器的 pin/unpin 接线 | `NVMe_Controller::try_pin_fs` 仅 FS 挂载用 | 设备 offline/shutdown 可能拆掉仍有脏页/mapping 的 gendisk |
| G11 | `close` 无回写钩子 | `file_ops` 只有 read/write/lseek/fsync | 「脏页在 close 回写」无落点 |
| G12 | `vfs_file_put` 无释放回调 | `object.cpp` | bdev inode 全局生命周期与 fd 释放分开设计 |

### 1.3 实现进度：S1 部分已落地（2026-12-17，未冷却；随本文件同批提交）

已落地的只是「写脏可见性」的公共骨架，**不是 bdev 功能，也未接入 bdev host**：

| 已落地项 | 代码真值 | 验证状态 |
|---|---|---|
| `AddressSpace::scan_clear_pte_dirty(vpn, npages, out_vpns, cap, cursor, out_count)` | `src/include/memory/AddresSpace.h`、`src/memory/arch/x86_64/AddresSpace_lowhalf.cpp` | `kernel.elf` 编译通过；**真实 4 级页表/TLB 路径尚未跑 TCG/KVM 单测**；宿主单测不链接页表实现 |
| `content_host_ops::note_writable_map(h, off, c, pages)` 可选回调（追加在 ops 末尾） | `src/include/ummu/host.h` | 旧 ops 初始化不提供该槽 = 零行为变化 |
| `ummu_chunk_map_req::host_off` 显式宿主偏移；`ummu_chunk_map` 可写 PTE 成功落表后、解除 pin 前调用 `note_writable_map` | `src/include/ummu/ummu.h`、`src/ummu/ummu.cpp` | `run_writable_map_hook_host` pass=18 fail=0（参数/只读不触发/旧 ops 兼容/pin 保护） |
| `default_ummu_handler` 路径覆盖：`ummu_faultin_page` 填 `mreq.host_off = lo`，覆盖可写 VMA 读 fault 与写 fault；`inode_host` / `private_file` 预映射调用同步填 `host_off` | `src/ummu/ummu.cpp`、`src/vfs/{inode_host.cpp,private_file.cpp}` | 现有 premap/s3a/s3b/s4/tmpfs 宿主测试无回归（见下） |
| 锁纪律登记：`AddressSpace::lock` 的扫描两阶段口径、`note_writable_map` 调用上下文（无新增锁类型/锁序边） | `Docs/LockDiscipline.md` | 与代码同批提交 |

已验证命令（2026-12-17）：
- `cmake --build build/kernel --target kernel.elf -j2`：成功；
- `make -C tests/host -j2 run_writable_map_hook_host run_premap_resident_host run_s3a_borrow_host run_s3b_cow_host run_s4_closeout_host run_tmpfs_host`：
  writable_map_hook 18/0、premap 184/0、s3a 223/0、s3b 215/0、s4 485/0、tmpfs 3129/0；
- KVM 8 核基线回归（提交前已构建镜像）：`mmap_cow_mt_smoke.txt` `status=OK`、`MMAP_COW_MT_ALL_OK`、`rounds=32`、`utlb_shootdown_total=33946`、无 PANIC。

**本跳尚未实现（留待 S1 后半 / S2+）**：
- `mark_dirty_from_ptes(host, off_lo, off_hi)` 绑定快照→按 binding 调 `scan_clear_pte_dirty`→回锁置 `kDirty` 的编排 helper；
- 回写驱动 helper（dirty 快照/`kWriteback`/pin/调用 `sync`/失败恢复 `kDirty`）；
- `mprotect` 转可写路径的 bdev 标脏钩子；
- bdev host 对 `note_writable_map` 的具体实现（短取 `host.lock` 置 `kDirty`）；
- `write()/pwrite()` 的 bdev 标脏（属 S2 bdev fops）；
- `readpage_paddr` / `kUptodate` 通用慢路径改造 / bdev inode / VFS syscall / audit 全部未动。

---

## 2. 总体设计

### 2.1 对象模型：全局 bdev 表 + 共享 bdev inode

为了避免「同一设备两个 mknod 节点各有一棵页缓存」的双真值，**已确认（D0-5，2026-12-17）
作为 0.2.2.5 最小/临时口径**采用 Linux `bdev` 相似的两层身份（「全局 bdev 表 + 共享 bdev
inode + 伪 bdevfs sb」）；完整设备注册表/发现/命名/生命周期归属仍推迟到 0.2.7：

```
路径节点 inode（tmpfs S_IFBLK，带 i_rdev）
        │ vfs_open → 按 i_rdev 解析
        ▼
全局 bdev 表（设备身份 → bdev inode，唯一）
        └── bdev inode_t（class=CONTENT_BLOCK, 内联 content_tree = 设备页缓存）
```

- **mknod 节点 inode**：仍由所在文件系统（首版 tmpfs）创建，`S_IFBLK | perms`，只保存
  `i_rdev`；`stat(path)` 看节点自身；unlink 节点不销毁 bdev inode。
- **bdev inode**：由全局 bdev 表持有（表持一个 `vfs_inode_get` 引用 + `i_nlink=1`），
  既是 `content_host_t` 宿主，也是 `file_t::f_inode`（打开设备后 `fstat(fd)` 看它的
  `mode=S_IFBLK`、`i_rdev`、`i_size=capacity_bytes`、`st_blksize=logical_block_size`）。
  多个路径节点、多次 `open`、多个 `MAP_SHARED` 共享同一个 bdev inode / 页缓存。
- **bdev inode 所属 sb**：已确认（D0-5）建一个不被用户 view 挂载的伪 superblock（`bdevfs`），
  提供 `alloc_inode/destroy_inode/statfs`；`fill_stat` 的 `st_dev` 有稳定来源。
  不入 inode 身份缓存路径解析，仅作为 inode 所有者/销毁回调宿主。
- **bdev 表 API 与目录落点（已确认，D0-5）**：归 **VFS 模块**，落点 `src/include/fs/bdev/`
  （头）与 `src/fs/bdev/`（实现），不放 `src/block`（宿主是 inode）；具体文件名与 API
  命名由施工时按模块化纪律确定，以下签名为 0.2.2.5 最小口径形状（非 0.2.7 外部 ABI）：
  ```cpp
  struct bdev_entry_t; // 内部：gendisk*、block_device whole window、bdev inode_t*、rdev/minor、链节点
  int bdev_register(kblk::gendisk* disk, const char* name,
                       uint32_t* out_rdev);      // 0.2.2.5：NVMe 就绪后静态登记，分配 minor（枚举体系 0.2.7）
  void   bdev_unregister(uint32_t rdev);         // 仅测试收尾/设备拆除前；有引用/脏页需先失败或强刷
  int    bdev_lookup_inode(uint32_t rdev, inode_t** out);  // 带引用返回 bdev inode
  int    bdev_open_node(inode_t* node_inode, uint32_t flags, file_t** out);
  ```
  - **dev_t 编码（已确认，D0-5，2026-12-17 冻结）**：沿用 Linux 32-bit `new_encode_dev`
    风格的 `major/minor` 拆位；首个 block major 固定取 Linux 常用动态块 major（如 259）
    或统一 `BDEV_MAJOR`（施工时按该口径定值后冻结）。**minor 在 `bdev_register` 时单调
    分配并保存进 `bdev_entry_t`，绝不用链表下标/遍历顺序/entry 指针编码**——侵入链的
    位置会变化，而一旦暴露 `stat.st_rdev` 就必须保持稳定。0.2.2.5 只增不回收；minor
    回收/复用规则与分区 minor 规划留 0.2.7。`st_rdev` 与 `mknod` 的 `dev` 使用同一编码，
    节点 inode 的 `i_rdev` 存 `uint32_t`（与现有 `vfs_mknod` 签名一致）；`mknod`/节点
    `i_rdev`/`fstat.st_rdev` 三者必须一致。该编码是 0.2.2.5 临时凑合方案（最小口径），
    完整设备注册表/发现/命名/生命周期归属仍推迟到 0.2.7，本跳不为它提前冻结外部 ABI。
  - **发现/注册时序（0.2.2.5 最小口径）**：不做通用设备发现/udev 等价物；NVMe 的
    gendisk 在控制器 ready 后创建；`kthread_ymir` 在 `nvme_parallel_init_all()` 之后
    调用 `bdev_create_dev_nodes()`：为每个 NVMe NS 静态 `bdev_register` 整盘，用
    `kblk::gpt` 读分区项、`open_window` 建分区窗口并各注册独立 `bdev_entry_t`，再经 VFS
    建 `/dev/nvmexny` 与 `/dev/nvmexnypz` 节点（见 §5.1）。完整设备注册表、枚举、
    热插拔和 namespace 增删事件**推迟到 0.2.7**（D0-3）。
  - **生命周期（0.2.2.5 最小口径）**：只保证测试期间 gendisk 不悬垂——bdev inode
    创建/首次打开时对底层 gendisk 控制器调用 `try_pin_fs()`，销毁/测试收尾时
    `unpin_fs()`；注册时保存最小 pin/unpin 回调即可，不设计通用设备所有权模型。
    完整 unregister/offline/热插拔生命周期**推迟到 0.2.7**（D0-3）。

#### 2.1.1 侵入式双链表组织（D0-4，2026-12-17 设计方提议收口）

目的：不用固定数组/可搬家容器承载“活着的控制器 → 导出的 gendisk → bdev 表条目”，
避免注册表扩容/搬移导致 `gendisk*`/`block_device*`/`name_` 指针失效；同时为 0.2.7 的
设备发现/生命周期预留遍历骨架。统一复用 `Ktemplats::ListIntrusive<T, Hooks>`
（节点嵌在元素内、零分配、`linked` 哨兵判成员、`{}` 值初始化即未入链）。

1. **`NVMe_Controller` 侵入链**
   - `NVMe_Controller` 内嵌 `Ktemplats::ListIntrusiveNode ctrl_link{};`；NVMe 侧提供
     全局 `ListIntrusive<NVMe_Controller, CtrlListHooks> live_ctrls`，Hooks 用
     `offsetof` 回投到 `NVMe_Controller`。
   - 控制器构造/`device_init` 进入可用状态后 link；offline/shutdown 销毁前先 erase。
     节点必须在构造/值初始化时清零（`linked=false`）；已入链对象禁止拷贝/搬移。
   - 现有 `node_array` **保留**为 PCIe 扫描/唯一索引的探测数组（`my_index` 命名仍用它），
     不作为 bdev 枚举接口；0.2.7 再评估是否把发现期结构也收敛到链上。
   - 锁：`live_ctrls` 表头由 NVMe 控制器注册表锁保护（规划为叶自旋锁、irq-save；
     实现 S4 时如新增锁类型/锁序必须同步 `Docs/LockDiscipline.md`）。遍历/摘链只做
     短临界区，**不得持该锁发 I/O、等待、分配或回调 bdev/VFS**。

2. **`kblk::gendisk` 导出链**
   - 在 `kblk::gendisk` 基类增加侵入节点（规划名 `disk_link{}`，由块层/注册表通过
     Hooks 访问）；所有驱动派生类（`NVMe_gendisk`、`fake_gendisk`）自动带节点。
   - `NVMe_gendisk[]` 每个 namespace 元素独立 link；链接发生在 `bdev_register` 成功时。
     offline/shutdown 在 `delete[] gendisks` **之前**必须逐个 unlink，否则链表悬垂；
     数组元素本身不搬移，节点地址稳定。0.2.2.5 只做静态登记/测试收尾，完整热生命周期
     仍推迟 0.2.7。
   - 该链用于“已导出块设备”枚举与 0.2.7 发现面，不代替 VFS bdev 表（VFS 表还要挂
     bdev inode 和 `rdev`）。

3. **`block_device` 与 `bdev_entry_t` 侵入链（重要边界）**
   - `kblk::block_device` 是**可拷贝值窗口**（`whole()` / `open_window()` 返回值语义，
     调用方也可以放栈上），**不直接嵌侵入节点**：复制一个已入链的窗口会把
     `prev/next/linked` 一起复制，链表立即损坏。保持它纯值、可拷贝。
   - 在 VFS bdev 层定义 `bdev_entry_t`，由 entry 自己嵌链节点并**内嵌整盘窗口**：
     ```cpp
     struct bdev_entry_t {
         Ktemplats::ListIntrusiveNode all_link{}; // 全局导出的 bdev 链
         // 0.2.7 可再加 by_rdev_link{} 等第二链节点，实现哈希桶
         uint32_t rdev = 0;        // 注册时按 major/minor 编码后冻结，不随链位置变
         uint32_t minor = 0;       // dev_t 分配单元
         kblk::gendisk* disk = nullptr;
         kblk::block_device whole{}; // 整盘窗口；地址稳定（entry 不搬移）
         inode_t* bdev_inode = nullptr; // 共享 bdev inode（由表持引用）
         // pin/unpin 回调、状态位等最小字段
     };
     ```
     `bdev_entry_t` 在注册时分配后地址固定（堆或静态池，不放进会 realloc 的数组/vector），
     `whole` 的 `name_` 指向稳定存储；`bdev` 表链接目标是 `bdev_entry_t`，不是
     `block_device` 值本身。
   - 未来分区 bdev（0.2.7）也各自建独立 `bdev_entry_t`（不同 `rdev`、不同 `whole`
     窗口），挂同一套链；不需要改动 `block_device` 值类型。
   - 表头 `ListIntrusive<bdev_entry_t, BdevListHooks> bdev_list` + 锁；0.2.2.5 表项很少
     （单机几个 namespace），`bdev_lookup_inode(rdev)` 在锁内线性扫描即可；0.2.7 再给
     entry 加第二侵入节点挂 dev_t 哈希桶，ABI 不变。

> `CONTENT_BLOCK` 枚举已存在（`ummu/host.h`）；内容页宿主类型仍用 `inode_t`
> （`inode_t.host` 在偏移 0），`host.klass` 例外地设为 `CONTENT_BLOCK`，不新建第二套
> 页记录结构。相关 `inode_host` 的 class 检查改为允许 `CONTENT_INODE | CONTENT_BLOCK`，
> 或为 bdev 提供独立的 `bdev_host_ops`（复用 inode-host 的通用页查找/插入 helper）。
> 规划默认：**抽出通用页缓存 helper，bdev 用自己的 `content_host_ops`**，避免把
> bdev 的 `sync/evict` 或 class 判断揉进 tmpfs/RavenFS 的 inode host。

### 2.2 bdev inode 的 inode_ops / file_ops

新增（或扩展）字段必须放结构体末尾保持旧初始化兼容：

```cpp
struct inode_ops {
    ... 现有 ...
    /* 页缓存 miss 填充（唯一填充槽）：把 page_off 页内容填进已分配、已清零
     * 的 4K 帧 pa（可读写 VA 由回调按 PHYACC_VA(pa) 自取；kblk pbuf_t 需要
     * 物理基址）。通用 inode_host 慢路径在后端无 page_miss_alloc 槽时调用。 */
    int (*readpage_paddr)(inode_t* ino, uint64_t page_off, phyaddr_t pa);
};

struct file_ops {
    ... 现有 read/write/lseek/fsync ...
    /* 可选：设备 ioctl；kbuf 为内核 staging（syscall 层负责用户拷贝），
     * len 给出可用缓冲大小；返回 0 成功或 -errno；out_len 返回写回字节数。 */
    int  (*ioctl)(file_t* file, uint32_t cmd, void* kbuf,
                  uint32_t len, uint32_t* out_len);
    /* 可选：最后一个 file 引用释放时的关闭动作（bdev 回写脏页；tmpfs 空）。 */
    int  (*release)(file_t* file);
};
```

- bdev `i_op.readpage_paddr` 实现：把 `page_off` 页从 kblk 读入 `pa`
  （VA 由 `PHYACC_VA(pa)` 推出）；`page_off` 必须页对齐且 `< i_size`；`i_size`
  为设备字节容量。
- bdev 页缓存填充统一走 inode host 的慢路径：
  `chunk_load_or_found` 查 tree 快路径 → miss 时用 `page_miss_alloc` 或通用回退（分配
  `user_file` 帧、`memset` 清零、调用 `readpage_paddr` 读盘）→ `i_lock > host.lock` 复核
  容量并插入 chunk；**成功插入后置 `kUptodate`**，失败不插树并释放帧。
  通用回退对 `readpage_paddr` 成功页置 `kUptodate`（tmpfs 页新建时也置，保持不变量）。
- bdev 不实现 `truncate/fallocate`；VFS 现有对非 REG 的拒绝保持不变。
- bdev `i_fop`：
  - `read` / `write` 走页缓存（见 §2.3），不直接绕过缓存发 kblk；
  - `fsync` = 全设备脏页回写 + kblk `flush`（若设备支持）；
  - `ioctl` 白名单只支持两个（D0-3）：
    - `BLKSSZGET`（`_IO(0x12,104)`）：返回 `int logical_block_size`；
    - `BLKGETSIZE64`（`_IOR(0x12,114,size_t)`）：返回设备容量字节数
      （`uint64_t capacity_bytes`，x86_64 8 字节）；
    - 其它 cmd（含 `BLKGETSIZE`、`BLKPBSZGET`、`BLKRRPART`、NVMe passthrough 等）
      一律 `-ENOTTY`，全部推迟到 0.2.7；
  - `release` 在最后一个 fd 引用关闭时回写脏页 + flush（见 §4.4）；
  - 非 bdev file 的 `ioctl` 仍由 `vfs_ioctl` 返回 `-ENOTTY`。
- `vfs_open` 对 `S_IFBLK` 节点：
  1. 按 `i_rdev` 查 bdev 表；未登记 → `-ENODEV`；
  2. 取 bdev inode（`vfs_inode_get`），以 `bdev_inode->i_fop` 分派 `vfs_file_alloc`；
  3. 忽略/拒绝 `O_TRUNC`（规划默认：块设备 `O_TRUNC` 返回 `-EINVAL`，避免误清盘）；
     `O_DIRECTORY` 自然 `-ENOTDIR`；`O_APPEND` 允许但写不扩展设备容量；
  4. 节点 inode 的 `i_rdev` 与 bdev inode 的 `i_mode/i_rdev` 在 `fstat(fd)` 上一致。
- 文件类型判定：`abi/usercall_abi.h` 目前只有 `SPARROW_S_ISDIR/REG/LNK`；本跳可加
  `SPARROW_S_ISBLK`（内部/ABI 辅助）供 VFS/mmap 使用，不新增 syscall。

### 2.3 bdev 页缓存数据路径（统一抓页，不另开分支）

所有入口统一落到 `content_tree`：

```
read()/pread()   ─┐
write()/pwrite() ─┼─→ 页缓存 chunk_load_or_found（get-or-fill + pin）
mmap #PF（shared）┘        │
                           ├─ 命中 RESIDENT → pin 返回，不二次读盘
                           └─ miss → FPA alloc 4K 帧 → readpage_paddr → kblk read → 插树(kUptodate, pin=1)
```

- **read**：按页取 chunk（`chunk_load_or_found`，get-or-fill+pin）→ `memcpy` 到 staging →
  `ummu_chunk_put(host, c, 0)` 归还 pin（不涉及 PTE，`pte_new=0`）；命中不再发 kblk I/O。
- **write / pwrite**：
  - 必须在容量内；越过设备末尾的写规划默认按短写/拒绝（见 §2.5 边界矩阵）；
  - **部分页写是 read-modify-write**：页不在缓存时先 `chunk_load_or_found` 读盘（不能像
    tmpfs 那样清零新建，否则破坏盘上其余字节）；整页覆盖可优化为跳过读盘但首版可统一走
    读盘回退，正确性优先；
  - 拷贝到页后，在 `host.lock` 内置 `kDirty`（`kAccessed` 可同置），并令 `i_rwsem`
    串行 write（§3.3）；不直接调 `ops->sync`，不立刻回写。
- **mmap 写**：
  - `MAP_SHARED` 绑 bdev inode host；`MAP_PRIVATE` 仍走既有 `private_file_t`（D4 不变），
    私有映射不回写源设备，`msync` 对其 no-op（见 §4.3）；
  - 首次可写 PTE 装入时立即标脏（§3.1）；后续 store 由 PTE D 扫描补抓；
  - `mmap` 不预建 PTE/chunk（R14），整盘映射（audit）只建 VMA/binding，访问触页才分配。
- **read_kernel**：
  - 供 `private_file_t` 懒播种/CoW 源读；按契约不分配源页、不回填源页缓存（C9）；
  - 因为 kblk `pbuf_t` 要物理缓冲区，规划默认用 FPA 临时页作为 bounce（逐页读，拷到
    `kbuf`，释放 bounce），不通过 bdev 页缓存；
  - **副作用**：`MAP_PRIVATE` 的 bdev 映射不会走 bdev 页缓存（见 §6.4），所以 audit
    验收必须改成 `MAP_SHARED|PROT_READ`（或另加明确要求，不推荐改 D4）。
- **逻辑块大小**：
  - bdev inode 的 `logical_block_size = limits.logical_block_size`；
  - 4K 页缓存要求 `lbs <= 4096` 且 `4096 % lbs == 0`（512 / 1024 / 2048 / 4096）；
    不满足时 `bdev_register`/open 直接失败（`-EOPNOTSUPP`/`-ENODEV`），不做 4K 页跨
    多 LBA 的 RMW 复杂路径；
  - 一页对应的 kblk LBA 数 = `4096 / lbs`；页偏移 `page_off` 对应 `lba = page_off / lbs`；
  - `fill_stat` 对 bdev inode 输出 `st_blksize = lbs`、`st_size = capacity_bytes`
    （`capacity_lbas * lbs`），并保留 `st_rdev`。
- **回写**：
  - `sync/fsync/msync/close/evict` 均以页为粒度回写：`pbuf_t{chunk.real_address, 4096}`
    直接给 kblk write（页缓存帧天然 4K 对齐、满足 DMA 对齐）；
  - 需要 `kblk::op::flush` 的调用点：`fsync`（和 `close` 仿照 fsync）；`msync(MS_SYNC)`
    是否只写页不 flush 设备缓存：规划默认 `msync` 回写页后调 `block_device::flush()`
    （若 `flush_supported`；否则忽略），确保「mmap 写 → msync → 重读一致」；
  - 失败语义：写回 bio 失败保留 `kDirty`、清 `kWriteback`，向上返回 `-EIO`；
    audit/测试不得把失败当成功。

### 2.4 页缓存状态位约定（消费 `794c432e` 的 flags）

| flag | 本跳语义（bdev） | 置位/清位点（均在 `host.lock` 内） |
|---|---|---|
| `kUptodate` | 页内容已从盘完整读入（或已被完整写入） | 新页 readpage 成功且插入时置；读失败不插树；写回成功不清 |
| `kDirty` | 页相对背衬已修改，待回写 | 首次 writable 映射、present 写 fault 的 writable PTE、`write/pwrite` 拷贝完成、PTE D 扫描发现脏；写回开始快照清位（失败回置）、写回期间的新写重新置位 |
| `kWriteback` | 本 chunk 有一次回写在途 | 回写开始置，I/O 完成（成功或失败）清；持有期间其他 sync/evict 跳过该 chunk |
| `kAccessed` | 访问/热度提示 | read/mmap 命中、write 可选置；0.2.3 LRU 消费前只是观测位 |
| `kDetached` | 已从 page_index 摘除但存活 | 既有 BORROWED 延迟退休语义不变；bdev 释放/摘除 chunk 若需延迟释放也沿用 |

- **无 `kLocked` 位（2026-12-17 设计方拍板删除）**：chunk 上没有独立 per-chunk 锁位；页/树互斥由 `content_host_t::lock`（保护 content_tree/page_index/rmap/flags/pin）与 `state` / `kWriteback` / `pin_count` 承担。
- `raw_meta` 保留位 `[24:63]` 与 `flags` 保留逻辑位 5..11 必须恒 0；不得越界置位。
- **禁止**在 chunk 上保存窗口偏移；任何按 chunk 的同步/驱逐/标脏接口都必须同时传
  `off`（page_index key），见 §3.4。

### 2.5 边界与错误矩阵（bdev 默认口径）

| 场景 | 行为 |
|---|---|
| `read/pread` 起点 ≥ capacity | 返回 0（EOF） |
| `read/pread` 跨 capacity 末尾 | 短读至 capacity |
| `write/pwrite` 起点 ≥ capacity | `-ENOSPC`（不扩展设备） |
| `write/pwrite` 跨 capacity 末尾 | 短写至 capacity（已写部分保留）；首字节越界 `-ENOSPC` |
| `lseek(SEEK_END)` | 返回 capacity 字节（`i_size`） |
| `mmap` 长度基于设备容量 | 允许映射；越过 capacity 页 #PF 失败按既有 kill 路径（SIGBUS 下位替代） |
| `truncate/ftruncate` bdev | 沿用 VFS：非 REG → `-EINVAL`（不实现后端 truncate） |
| `fallocate` bdev | 沿用 VFS：非 REG → `-ENODEV` |
| `mmap(PROT_WRITE)` 只读 fd（非 shared 写） | `MAP_SHARED+PROT_WRITE` 需 fd 可写（沿用 `check_file`）；只读 fd 的只读映射允许 |
| `mmap` 设备 `/dev/zero` 等 | 仍非 REG/BLK，`-ENODEV`；本跳只放开 `S_IFBLK` |
| LBS 不支持（>4K 或不整除 4K） | 设备不注册/打开失败，明确 errno，不静默按 4K 混用 |
| `O_TRUNC` 打开 `S_IFBLK` | `-EINVAL` |

---

## 3. 写脏与回写机制（核心）

### 3.1 双路径脏可见性（D0-1 落地）

**路径 A —— 「首次 writable 映射 / 写」即时标脏**：

1. **`write()` / `pwrite()`**：bdev fops 把数据拷入页缓存 chunk 后，在 `host.lock` 内置
   `kDirty`（同时可选 `kAccessed`）。
2. **可写 PTE 装入**：所有把 chunk 映射进用户页表的公共出口都必须经过一个可选 host 回调
   （建议在 `content_host_ops` 末尾追加，旧初始化兼容）：
   ```cpp
   /* 可选：chunk 刚以可写 PTE 映射进某 AS（或 mprotect 首次转可写）时通知宿主。
    * 调用方不得持 host.lock；实现内部短锁置 kDirty（只对确实需要回写的宿主实现）。 */
   void (*note_writable_map)(content_host_t* h, uint64_t off, chunk* c,
                             uint64_t pages);
   ```
   - 调用点必须覆盖：`ummu_chunk_map()` 成功写入可写 PTE 时（`req->prot.is_writeable`）；
     `vfs_inode_premap_resident()` 提前映射（同样走 `ummu_chunk_map`）；
     present 写 fault 的 owned RO→RW 重映射；**`mprotect` 把 bdev 映射段改为可写时**
     （`protect_low_half_range` 成功之后，按 range 找回 resident bdev chunks 标脏）。
   - 为什么必须显式标：`enable_low_half_vm_interval` 每次重建 PTE 都把 `dirty` 位初始化为 0
     （`PageTableEntryUnion.raw=0` 后填字段），且 `mprotect` 的 `protect_low_half_range`
     是保留旧 D 位、不会主动置位；所以不能假设「可写 PTE 一出现 D 就为 1」。
   - **不搞保守写脏**：`mmap()`/`mmap_install` 只建 VMA+binding，**不**给未触页/整窗标脏；
     只有真的把某个 resident chunk 装成可写 PTE（或写入了它）才标该 chunk。
3. **写 fault / 首次缺页**：
   - 只读 VMA 上的 `MAP_SHARED` 页读进来时 PTE 是 RO，不标脏；
   - 可写 VMA 上的读 fault（`write_fault=false` 但 `prot.is_writeable`）也会装可写 PTE，
     经 `note_writable_map` 标脏（这是 D0-1 的「首次 writable 映射」）；
   - 写 fault 同样经过统一 `ummu_chunk_map` 出口覆盖。
   - **实现进度（2026-12-17 S1 部分）**：`content_host_ops::note_writable_map` 槽与
     `ummu_chunk_map` 的可写 PTE 成功落表后的调用已落地；`ummu_chunk_map_req` 新增显式
     `host_off`，`ummu_faultin_page` / `vfs_inode_premap_resident` /
     `vfs_private_premap_resident` 已填该字段（默认 handler 的读/写 fault 经
     `ummu_faultin_page` 覆盖）。`mprotect` 转可写回调与 bdev host 的具体实现仍待做。

**路径 B —— 「PTE dirty bit 扫描」补抓后续写**：

用户拿到可写 PTE 后，后续 store 不触发 #PF，内核只能在同步/回写前扫描：

1. **新增 `AddressSpace` API（规划默认命名；2026-12-17 S1 部分已按此形状落地）**：
   ```cpp
   /* 扫描 [vpn, vpn+npages) 的 4K PTE：
    *   · 只处理 present 的 4K 叶子 PTE（大页返回 -EOPNOTSUPP / 跳过并报错，由调用方决定）；
    *   · 若 PTE.dirty==1：清 D 位写回 PTE，记录该 vpn 到 out_vpns（批量，满 cap 停止并
    *     通过 cursor 续扫）；返回实际记录数；
    *   · 写 PTE 与发布 AS TLB epoch 在 AS 写锁内；出锁后对已清 D 的范围执行
    *     invalidate_low_half_range（本地 invlpg + 跨核 shootdown 等 ACK）；
    *   · 不分配页表、不改 present/ppn/权限/占用账目。 */
   int scan_clear_pte_dirty(uint64_t vpn, uint64_t npages,
                               uint64_t* out_vpns, uint32_t cap,
                               uint64_t* cursor, uint32_t* out_count);
   ```
   - **清 D 后必须失效 TLB**：x86 处理器可能把 D 位缓存进 TLB；若只改内存 PTE 不失效，
     后续写可能不回写 PTE，脏位就丢了。`invalidate_low_half_range` 已有本地/远端定向
     shootdown 实现，直接复用；调用方必须是线程态 IF=1（SHADOW 路径满足），不得持任何
     IF=0 自旋锁。
   - 批量游标避免为整盘（audit 映射可能数百 MB~GB）分配巨型位图/数组；批量大小固定栈/
     小缓冲（例如 32/64 vpn），扫完一段继续。
   - **实现进度（2026-12-17 S1 部分）**：接口与实现已在 `AddresSpace.h` /
     `AddresSpace_lowhalf.cpp` 落地：AS 写锁内只扫描/清 D 并记录 vpn（不分配、不发 IPI），
     出锁后按连续区间调 `invalidate_low_half_range`；大页返回
     `BAD_VMENTRY_CANT_SPLIT`；已通过 `kernel.elf` 编译，真实页表/TLB 路径待 TCG/KVM 验证。
2. **VFS/UMMU 侧 `mark_dirty_from_ptes(host, off_lo, off_hi)`**（尚未实现）：
   - 在 `host.lock` 内快照落在 `[off_lo, off_hi)` 所有绑定的
     `(AddressSpace*, binding vbase/host_off/bytes, interval 指针)`（只拷值，不调 AS）；
   - 放 `host.lock`，逐个 binding 求交后调用 `AddressSpace::scan_clear_pte_dirty`；
   - 对返回的每个脏 vpn，换算回 host offset：
     `host_off + ((vpn << 12) - binding.vbase)`，再在 `host.lock` 内用
     `page_index.find_with_key(off, &found_key)` 找到 chunk（要求覆盖该页且为
     RESIDENT/非 BORROWED），置 `kDirty`（此时只对确实查到且映射到的 chunk 标）；
   - 不持 `host.lock` 调 AS；与 `ummu_host_unmap_range` 同样采用「锁内快照、锁外 AS、
     回锁更新」两段式，不新增 `host.lock → AddressSpace::lock` 嵌套边；
   - 并发/竞态边界沿用 0.2.2 现有口径（单进程/单用户线程模型 + `i_rwsem`/AS 锁；
     若 msync 与 munmap 并发，按现有 unmap 快照边界处理，见 §8 风险）。
3. **`msync`/`fsync`/`close`/`evict` 流程必须先走路径 B**：
   - `msync`：对 bdev `MAP_SHARED` 命中区间的 host 偏移范围先 `mark_dirty_from_ptes`；
   - `fsync`/`close`：设备全范围（`[0, i_size)`）先扫 PTE D；
   - `evict` 某 chunk：若 chunk 有映射（`map_count > 0` 或 host.rmap 有交集），先针对该
     chunk 对应 host offset 扫其所有映射 PTE 的 D 位（可复用 per-chunk helper），再决定
     clean/dirty。

### 3.2 回写协议（`sync` / `evict` 钩子契约）

**新增 `content_host_ops` 末尾字段**（带页偏移，因 chunk 已去自描述化）：

```cpp
/* 可选：同步回写 off 处的这一块 chunk（必须在无 host.lock、无线程自旋锁、可睡眠
 * 上下文调用；调用方已按协议 pin 住 c 且置好 kWriteback，本回调只做块 I/O 并把
 * 页内容写到背衬；失败返回负 errno，由调用方按协议恢复 kDirty）。
 * 不得反向重入 host.lock；不得释放 chunk/物理帧；可从回调里再次取 host.lock
 * 做短状态查询，但不得持锁跨 I/O。 */
int (*sync)(content_host_t* h, uint64_t off, chunk* c);

/* 可选：回收 off 处的这一块 chunk（0.2.3 kswapd 调用；0.2.2.5 只提供实现与
 * 直接宿主测试，不启动驱逐循环）。语义：
 *   · 调用方无 host.lock；kWriteback/pin_count>1/BORROWED 等不可回收时应拒绝；
 *   · 干净页：摘树/释放帧；脏页：先按 sync 协议回写，成功后再丢弃；
 *   · 失败不得先丢帧/先破坏数据（R-09 顺序）。 */
int (*evict)(content_host_t* h, uint64_t off, chunk* c);
```

- `evict` 与 `sync` 都在 `off` 上工作；实现内部用 `off` 调用 kblk 计算 LBA，不从 chunk
  反推偏移。若未来有单 chunk 多页 order，`off` 为 chunk 基址，页数 `1<<order`（0.2.2.5
  bdev 一律 order=0）。
- **回写驱动（通用辅助，放 `inode_host.cpp` 或独立 VFS 页缓存写回文件）**：
  1. 传入 host 区间 `[off_lo, off_hi)`；
  2. 先做 §3.1 的 PTE D 扫描标脏；
  3. 在 `host.lock` 内收集候选 chunk：`RESIDENT && real_address!=0 && kDirty &&
     !kWriteback`；对每个候选：`clear_flag(kDirty)`、`add_flag(kWriteback)`、
     `pin_count++`，记录 `(off, chunk*)` 到锁外小批次（避免持锁做 I/O/分配）；
  4. 放锁，逐个调用 `host->ops->sync(h, off, c)`（或 `evict` 流程中先 sync 再丢）；
  5. 成功：回 `host.lock` 清 `kWriteback`、`pin_count--`（若在写回期间又有新写把
     `kDirty` 置回，不动它，留待下次回写）；失败：回 `host.lock` 清 `kWriteback`、
     **恢复 `kDirty`**（合并写回期间可能有的新脏位）、`pin_count--`，记录首错；
  6. 循环直到区间扫描完（或失败返回 `-EIO`）；写回过程中 `chunk` 的 `pin` 防止被释放/
     换出，`kWriteback` 防止重入同一页。
- **写回期间并发写**：
  - 清 `kDirty` 在 I/O 前、锁内完成；I/O 期间 `write()` 拷页并置 `kDirty`，或用户 store
    在已清 D+TLB 失效的 PTE 上重新置 D（下次扫描发现），两者都不会丢脏；
  - 页内存与 DMA 并发读写的撕裂：本跳不做 per-page 睡眠等待；脏位保留保证下一次同步
    会写回最终内容；文档记录为 0.2.2.5 已知边界（若需要严格一致可后续加页锁等待，
    但不得在锁内睡眠）。
- **`evict` 干净/脏路径**（0.2.2.5 实现、0.2.3 施压）：
  - 跳过 `kWriteback` / `pin_count != 0` / `kDirty`（或先 sync）/ BORROWED；
  - 干净页：`host.lock` 内从 page_index 摘除（erase(off)）、置清理后锁外回收帧；
  - 脏页：按上述 sync 协议先写回成功转干净，再走丢弃；失败不丢；
  - 释放帧用 `FreePagesAllocator::free(pa, 4096, exact=true)`（与 inode_host 一致）。

### 3.3 锁纪律（必须与 `LockDiscipline.md` 同 commit 更新）

- 不新增锁类型；沿用：
  - `i_rwsem`（睡眠，bdev 的 read 共享 / write/fsync 独占）；
  - `inode_t::i_lock`（自旋 IF=0，保护 `i_size/i_flags/时间/i_private_files`）；
  - `content_host_t::lock`（即 `inode_t::host.lock`，自旋 IF=0，保护 page_index / rmap /
    refcount / flags / pin_count / map_count）；
  - `AddressSpace::lock`（叶锁，仅在扫描/清除 PTE 期间持；之后锁外做 TLB shootdown）；
  - kblk bio 内部驱动锁只在 kblk 调用内部持，bdev 层不持有 kblk 锁。
- **硬约束**：
  1. 持 `host.lock` / `i_lock`（IF=0 自旋锁）时**禁止**调 kblk（会睡眠）、禁止
     `FreePagesAllocator`/分配、禁止调 `AddressSpace`、禁止 shootdown/IPI；
  2. `sync` / `evict` 回调在**无 host.lock**、可睡眠上下文运行；回调内部可再取
     `host.lock` 做短状态读写但不得持锁跨 I/O；
  3. `scan_clear_pte_dirty` 的 AS 锁段与 TLB shootdown 段两段式（复用
     `invalidate_low_half_range` 既有两阶段），**不得与 host.lock 同持**；
  4. 锁序边（沿用既有，新增路径必须遵守）：
     `i_rwsem > host.lock`、`i_lock > host.lock`、`vm.lock > host.lock`；
     `i_rwsem → host.lock（快照）→ 放锁 → AddressSpace::lock → 放锁 → I/O wait`；
     禁止 `host.lock → AddressSpace::lock`、禁止 `host.lock → kblk/睡眠`；
  5. `write()`/`fsync()` 下 `i_rwsem` 由 VFS 取（现有 `vfs_read/vfs_write` 只对 REG 取，
     本跳扩展到 `S_IFBLK`）；`msync` 在 SHADOW（IF=1）里执行，按需取 `i_rwsem` 写/共享
     或依赖当前单用户线程边界（实现前与设计方确认是否 `msync` 取 `i_rwsem` 写）。
- 在 `Docs/LockDiscipline.md` §3.2 VFS/UMMU 行登记：
  - bdev host 的 `sync/evict` 锁外可睡眠契约；
  - `scan_clear_pte_dirty` 两段式与 TLB shootdown；
  - bdev 表/设备 pin 锁（如新增 bdev 表锁，用短自旋锁或原子，不得与 host.lock 嵌套）。

---

## 4. VFS / ABI / syscall 接线

### 4.1 设备号与 mknod

- `abi/usercall_abi.h`：
  - 新增 `LINUX_NR_MKNOD = 133`（class 1 SHADOW；Linux `mknod(path, mode, dev)`，
    rdi=path VA, rsi=mode, rdx=dev）；
  - 现有 `vfs_mknod(..., uint32_t rdev)`：syscall 层把 `dev` 截/验为 32-bit 编码
    （超范围 `-EINVAL`）；
  - 新增 `SPARROW_S_ISBLK` 判定辅助。
- `do_mknod`：路径复制（绝对/相对 cwd、view 守卫与 mkdir 同款）→ `vfs_mknod(view, base,
  path, mode, rdev)`；错误语义沿用现有 VFS `mknod`（类型白名单/存在/父目录）。
- `vfs_mknod` 保持“只建节点 inode，不建 bdev 页缓存”；真正的 bdev 解析发生在 open
  （节点可先于设备存在，open 时未注册设备 `-ENODEV`）。`tmpfs_mknod` 不改存储形状；
  `S_IFBLK` inode 不再 publish content_tree（本来目录/设备不 publish）。
- `vfs_open` 放开 `S_IFBLK`：
  - `O_RDONLY/O_WRONLY/O_RDWR` 均可；按 `i_rdev` 解析 bdev inode；
  - 设备节点本身不要被 `vfs_inode_put` 误销毁 bdev inode（bdev 表持引用）；
  - `O_EXCL` 对已有节点仍 `-EEXIST`（VFS 既有）；`O_CREAT` 对设备节点不生效；
  - 文件打开后 `f_inode = bdev_inode`，`f_op = bdev_fops`；
  - `fstat(fd)` 获取 bdev inode 的 `mode=S_IFBLK|perms`、`rdev`、`size=capacity_bytes`、
    `blksize=lbs`。
- `vfs_ioctl` 接线：
  - 现有 `int vfs_ioctl(file_t* f, uint64_t cmd, uint64_t arg)` 签名改/扩为带内核
    staging 的 fops 分派（或保留原函数 + 新增 `vfs_ioctl_user`；实现时选最小侵入）；
  - `BLKSSZGET`（`_IO(0x12,104)`）：向用户缓冲写 `int lbs`（out_len=4）；
  - `BLKGETSIZE64`（`_IOR(0x12,114,size_t)`）：向用户缓冲写 `uint64_t capacity_bytes`
    （容量字节数；x86_64 8 字节，out_len=8）；
  - 其它 cmd（含旧 `BLKGETSIZE`）一律 `-ENOTTY`，全部推迟到 0.2.7；tmpfs 普通文件 →
    `-ENOTTY`（保持 0.2.0 空桩口径）。
  - 同时 `fill_stat` 对 bdev 输出正确 `st_blksize`；audit 两个出口都可用（audit 源码
    仍走 `ioctl(BLKSSZGET)`，不强制它改用 st_blksize）。

### 4.2 mmap 放开块设备

- `usys_mmap::check_file`：允许 `SPARROW_S_ISBLK`（与 REG 同样的读写访问模式检查）；
  目录仍 `-EINVAL`，CHR/FIFO/SOCK 仍 `-ENODEV`。
- `do_mmap` 文件背衬分支：
  - `MAP_SHARED`：直接绑 bdev inode host（与 tmpfs 普通文件同一路径）；
    `host_off=offset`、`bytes=align_up(length)`；`range_page_ok` 照旧不按 `i_size`
    截断（允许映射超过 capacity 末尾，访问越界页在 fault 时按 `off >= i_size` 拒绝 →
    #PF kill，SIGBUS 下位替代）；
  - `MAP_PRIVATE`：仍走 `private_file_t`；其源读经 `vfs_inode_read_kernel` 直接 kblk
    bounce，不回填 bdev 缓存（按 C9）；写私有副本不回写设备。
- `mmap` flags 白名单新增 `USER_MAP_NORESERVE`（Linux 值 `0x4000`）：
  - 接受并无实际操作（0.2 没有 overcommit 记账）；可用于 anon/file；未知位仍 `-EINVAL`；
  - 记入 `uabi_versioning_draft` 的 0.2.2.5 兼容增补记录。
- `mprotect`：
  - 现有文件背衬 `protect_low_half_range` 已支持；本跳对 `S_IFBLK` 同样放行；
  - 新增：`mprotect` 把 bdev shared 映射段改为**可写**时，调用 `note_writable_map`/按
    range 给 resident bdev chunks 标 `kDirty`（D0-1 首次可写映射路径）；改只读不需要
    扫脏（msync 会扫 PTE D）。

### 4.3 msync(26)（新增）

- ABI：
  - `LINUX_NR_MSYNC = 26`（class 1 SHADOW；rdi=addr, rsi=length, rdx=flags）；
  - 常量：`MS_ASYNC=1`, `MS_INVALIDATE=2`, `MS_SYNC=4`；
  - 参数校验：`addr` 页对齐、`length > 0`、flag 白名单且 `MS_SYNC`/`MS_ASYNC` 至少一个、
    `MS_INVALIDATE` 允许组合；否则 `-EINVAL`；长度/地址溢出 `-ENOMEM`。
- 行为（规划默认）：
  - 遍历当前进程 VM intervals 与 `[addr, addr+length)` 的交集；未映射区间——Linux 对
    完全未映射返回 `-ENOMEM`（若范围内无任何 interval）/ 跨若干 VMA 合法；本跳按
    「整段必须被已知 VMA 覆盖到页粒度，否则 `-ENOMEM`」处理（实现时以 interval 表查交集）。
  - 对每个 binding：
    - `host.klass == CONTENT_BLOCK` 且映射为 `MAP_SHARED`（bdev host）：计算对应的
      host offset 区间，先 `mark_dirty_from_ptes`，再走回写驱动 sync 该范围（等价于
      `vfs_inode_writeback_range(bdev_ino, host_lo, host_hi)`）；`MS_SYNC` 等待完成；
    - `CONTENT_INODE`（tmpfs）无回写：no-op（返回成功）；
    - `CONTENT_PRIVATE_FILE` / `CONTENT_ANON`：no-op（私有映射无回写）；
  - `MS_ASYNC`：**已确认（2026-12-17）**：本跳没有异步回写 worker，`MS_ASYNC` 按同步完成
    回写后返回 0（语义强于异步、结果安全）；
  - `MS_INVALIDATE`：**已确认（2026-12-17）**：在同步回写完成后，对 bdev 范围内干净
    resident 页调用 `evict` 丢弃（脏页失败/未同步完成不得丢）；tmpfs/private 不做。
- 锁/上下文：`msync` 在 SHADOW（IF=1）执行；**已确认（2026-12-17）取 `i_rwsem` 写独占**，
  串行同 inode 的 write/fsync（fault/mmap 不取 i_rwsem，另由 PTE 扫描/AS 锁保护）；
  锁外发 kblk I/O；禁止持 `host.lock` 调 `AddressSpace`。

### 4.4 fsync(74) / close 回写

- `vfs_fsync` 已透传 `f_op->fsync`；bdev 实现：
  1. 全设备范围（或 `i_size`）先 PTE D 扫描标脏；
  2. 走回写驱动写回所有 dirty chunks；
  3. 调 `block_device::flush()`（设备支持时）；返回首错 `-EIO` 或 0。
- `close` 回写：
  - **已确认（2026-12-17）**：只在 `f_count` **完全归 0**（最后一个引用释放）时执行回写；
    dup/共享引用未归零时不回写（避免重复刷盘）；
  - 接入点在 `vfs_fd_close` / `vfs_fd_close_all` 放掉 `fd_lock` 后、`vfs_file_put` 前调用
    可选 `f_op->release`（`file_t` 强引用仍有效；bdev 实现 = 上述 fsync 流程，无设备时
    no-op）；错误作为 `close()` 返回值透传（进程收尸路径 best-effort 记录）。
  - tmpfs/console 等 `release=nullptr` 无行为变化。
- `vfs_file_put` 不承担睡眠回写（可能在 mmap 错误路径等上下文调用）；`release` 只在显式
  close/收尸路径调，避免在任意锁内引入睡眠。

### 4.5 文件类型与 VFS 数据面小改

- `vfs_open.cpp`：
  - `open_locked` 对 `S_IFBLK` 走 `bdev_open_node`；非 REG 的 `O_TRUNC` 规则见 §2.5；
  - `vfs_read/vfs_write` 取 `i_rwsem` 的类型判定从 `SPARROW_S_ISREG` 扩为
    `REG || BLK`；
  - `truncate_inode` / `fallocate_inode` 维持拒绝非 REG。
- `fill_stat`：对 `S_IFBLK` 输出 `st_size=capacity_bytes`、`st_blksize=lbs`，
  `st_blocks` 按容量 4K 页数*8（或沿用公式，不强制变更）。
- `vfs_ioctl`：分派 `f_op->ioctl`；无回调或未知 cmd `-ENOTTY`。
- `inode_host` 通用慢路径：`readpage_paddr` 优先；成功后置 `kUptodate`；其余行为不变。

---

## 5. audit 探针移植与节点路径

### 5.1 运行时形态（2026-12-17 设计方确认）

- 禁止带入 libc/libc++/STL（R17、宪法 §3.1）；**直接复用 master 已合并的
  `userland-runtime-wheels`（0.1 runtime）**，不再单独造 `audit-rt` 垫片：
  - 使用 `userland/0.1` 的 `_start`/atexit、`mem*`/`str*`、格式化输出轮子
    （`user_printf.h`：`uprintf`/`ueprintf` 等，支持浮点）、TLS/errno、线程/同步封装；
  - `userland/0.1` 自有的 `boot_blob_praser` 副本（`include/boot_blob_praser.hpp` +
    `runtime/boot_blob_praser.cpp`，与内核源字节一致）用于读配置 blob；
  - audit 需要的容器/arena 仍按有界、不链系统 libc 的方式提供（不引入 std 库）。
- **audit 输出口径（已确认）**：audit **中途进度与最终报告全部输出到 printf**
  （经 0.1 输出轮子写 stdout → 串口）；不再规划额外报告文件供 host diff。host/guest
  比对直接抓串口输出摘要（`[AUDIT]...`）。
- 系统调用面（实际 audit 用到）：`open/openat`, `fstat`, `lseek`, `pread`,
  `mmap`, `munmap`, `close`, `ioctl(BLKSSZGET)`（容量可用 `lseek(SEEK_END)` 或
  `ioctl(BLKGETSIZE64)`）；输出走 0.1 runtime 的 `write`/串口。
  **注意**：现有 0.2.2.5 已接 `openat/read/fstat/lseek/pread/mmap/munmap/close/fsync`；
  `ioctl`（仅 `BLKSSZGET` + `BLKGETSIZE64`）与 `MAP_NORESERVE` 按 §4 补；`pread` 已是
  现成 syscall（draft §14 第 12 条可更新）。
- `audit_image.cpp` 移植改动：
  1. `open(path, O_RDONLY)` 目标为 `/dev/...` 块设备节点；**具体打开哪个设备由配置文件
     blob 决定**：userland 通过 `boot_blob_praser` 读配置 blob（源配置由
     `boot_cfg_blob_builder` 编译打包进 initramfs，与 `mmap_cow_mt` 管线同源）；运行仍由
     SCRIPT/uexec 等脚本入口发起；
  2. `fstat` 判 `S_ISBLK`；逻辑块大小优先 `ioctl(BLKSSZGET)`，若失败回退
     `st_blksize`（或直接用 `st_blksize`，两出口都在本跳实现）；
  3. `dev_bytes`：`lseek(SEEK_END)` 或 `ioctl(BLKGETSIZE64)`；
  4. **mmap 改为 `PROT_READ, MAP_SHARED`**（必要时保留 `MAP_NORESERVE`，本跳已接受）：
     - 理由：0.2.2 的 `MAP_PRIVATE` 绑定 `private_file_t`，其源读走 `read_kernel` 且 C9
       禁止回填源页缓存；若 audit 仍用 `MAP_PRIVATE`，验收测到的不是 bdev address_space
       的 fault/页缓存，而是私有文件宿主。`MAP_SHARED|PROT_READ` 直接绑 bdev inode host，
       与 `pread` 共享同一页缓存，才真正验证「fault → 块 I/O → 页框」；
     - 只读 `MAP_SHARED` 不需要 fd 写权限，O_RDONLY 合法。
  5. audit 输出：保持 `[AUDIT][SUM]`/verdict 摘要与 `--trace` 可裁剪；中途和最终全部经
     printf/0.1 输出轮子写 stdout（串口可抓取），host 侧同版本 audit 跑同一镜像比对摘要
     逐项一致。
- **guest 设备节点从哪来（2026-12-17 设计方确认）**：
  - 在 `kthread_ymir` 的 NORMAL 启动路径中、`nvme_parallel_init_all()` 之后新增一个
    专门函数（规划名 `bdev_create_dev_nodes()`），扫描所有已就绪 NVMe namespace 及其
    GPT 分区，在 VFS 里创建 `/dev` 目录和块设备节点：
    - 整盘 namespace：`/dev/nvmexny`（例：`/dev/nvme0n1`）；
    - GPT 分区：`/dev/nvmexnypz`（例：`/dev/nvme0n1p1`，`z` = GPT 分区序号/项序号）；
  - 实现路径：对每个 NS 静态 `bdev_register` 整盘 `gendisk`；用现有 `kblk::gpt::parse`
    读 GPT 分区项，按 `open_window` 建分区窗口并各自注册 bdev entry；再通过 VFS
    `vfs_mkdir("/dev")` + `vfs_mknod(..., S_IFBLK, rdev)` 建立节点（节点 inode 仅存
    `i_rdev`，打开时解析到共享 bdev inode）；**不导出 GPT GUID/PARTUUID/Type GUID
    元信息、不做热插拔/分区重扫**（0.2.7）；
  - uelf 测试程序通过系统调用（open/fstat/ioctl/mmap/msync 等）验证内核功能；打开哪个
    文件由配置 blob 指定（见上），脚本只负责运行入口；
  - 机器磁盘/镜像路径与具体盘属 `real_mechain_test` 机器事实，不进 kernel 仓（§7.8）。

### 5.2 验收口径（对应 `vfs_0_2_draft.md` §11）

- 好盘：audit 在 guest 上 `pass`（exit 0），与 host audit 报告关键摘要（inodes/nodes/
  leaves/recs、各 BAD 计数、verdict）逐项一致；
- 变异盘：块位图翻位 / dentry magic 损坏 / 位图自述位损坏等变异镜像，guest audit 命中
  对应 BAD，与 host audit 一致，不崩溃、不 PANIC；
- 懒加载：整盘 mmap 后 `fpa_pages`/paged cache 占用量与 audit 实际触页量同阶，
  **触页数 ≪ 设备总页数**（R14）；audit 只读不产生 dirty/回写；
- 读写 mmap：测试程序 `mmap(MAP_SHARED, PROT_READ|PROT_WRITE)` → 写页 → `msync(MS_SYNC)` →
  `pread`/另一映射/重开设备读回一致；文件写后 `fsync`/`close` 重读一致；
- 无 `msync` 时不回写（脏页留在缓存，重读从缓存命中看到新值；掉电/丢弃后未同步数据
  不保证——0.2.2.5 不做掉电恢复）。

---

## 6. 验证与测试规划

### 6.1 宿主单测（无真实 NVMe，用 `kblk_fake_disk.h`）

新增（如 `tests/host/bdev_host_test.cpp` + Makefile target `run_bdev_host`）：

| 用例 | 覆盖 |
|---|---|
| B-H01 注册/查找/最小生命周期 | `bdev_register` 分配 rdev、`bdev_lookup_inode` 同一设备多次返回同一 bdev inode；两个 mknod 节点指向同一设备共享页缓存；测试收尾只有在无引用/脏页时才允许注销（完整 unregister/online/offline 生命周期推迟 0.2.7） |
| B-H02 fault/命中 | 空缓存 `read` 触发一次 fake disk read；再次读同页不新增 `issued_cnt`；`readpage` 失败不插 chunk、不置 `kUptodate`、不泄漏帧 |
| B-H03 读改写/边界 | 部分页 `write` 先读后改（fake disk 读到原始内容再覆盖局部，盘上其余字节保持）；跨容量短读/短写；起点越界 `-ENOSPC`；LBS 512/4K 的 LBA 换算正确；LBS=8K 注册/打开拒绝 |
| B-H04 首次 writable 映射标脏 | 调 `note_writable_map`/模拟 `ummu_chunk_map` 可写路径后 chunk 置 `kDirty`；只读映射不置；未触页 mmap 绑定不产生 dirty |
| B-H05 PTE D 扫描补抓 | 用可注入的假 AS/PTE 表（或内核内测）：已映射可写 PTE 上第二次写（不经过 note_writable_map）后扫描，D=1 的 vpn 被记录、D 位清 0、TLB 失效被调用；host 对应 offset 的 chunk 被置 `kDirty`；无 D 不误标；批量 cursor/多页边界 |
| B-H06 回写状态机 | dirty chunk → 回写前 pin/kWriteback、清 dirty → fake disk `issued_cnt+1`、写入 LBA/内容正确；成功后 kWriteback 清、pin 回到 0；失败恢复 kDirty、清 kWriteback、pin 回到 0 且返回 `-EIO`；写回期间新写置 dirty 不被清掉 |
| B-H07 evict | 干净页丢弃后帧/树/计数回收、再次 fault 重读一致；脏页 evict 先 sync 再丢；`kWriteback`/`pin_count>0` 跳过；失败不丢帧 |
| B-H08 msync 区间/标志 | msync 只扫/回写命中 bdev 区间；只读映射 dirty 扫描；非 bdev/private no-op；非法 flags/未对齐 `-EINVAL`；`MS_ASYNC` 默认同步完成 |
| B-H09 fsync/close | fsync 回写全设备 + 调 fake disk `flush`（若支持）；`f_op->release`/close 最后引用回写，dup 引用未归零不重复刷；无 flush 支持时不报错 |
| B-H10 ioctl/fstat | `BLKSSZGET` 返回 lbs；`BLKGETSIZE64` 返回容量字节数（`uint64_t capacity_bytes`）；未知 cmd（含旧 `BLKGETSIZE`）`-ENOTTY`；`st_blksize/st_size/st_rdev` 正确 |
| B-H11 chunk flags 不变量 | 新增消费者不触碰保留位；`raw_meta` 保留 `[24:63]=0`；flags 操作不破坏 order/state；`kDetached` 现有测试仍绿；**无 `kLocked`**（已删除，flags 保留 bit 5..11） |
| B-H12 bdev 观测计数 | 只读计数器在 fake disk/宿主路径递增正确：readpage/load 请求数、page cache 命中数、writeback 次数/字节/失败数、dirty chunk 当前数、msync/fsync 次数等；失败路径计数不误增 |

### 6.2 内核/用户态 TCG KVM（SCRIPT 前端）

- 新增 SCRIPT `bdev_smoke.txt`（或拆 `vfs_bdev_smoke.txt`）：
  1. 启动后由 `kthread_ymir` 的 `bdev_create_dev_nodes()` 自动生成 `/dev/nvmexny` 与
     `/dev/nvmexnypz`；uelf 从配置 blob（`boot_blob_praser`）读取要打开的设备路径，
     `fstat` 检查 `S_IFBLK`、size、blksize、rdev；
  2. `ioctl(BLKSSZGET)` 返回预期 lbs、`ioctl(BLKGETSIZE64)` 返回预期容量字节数；
     `open` bad rdev → `-ENODEV`；未知 ioctl（含旧 `BLKGETSIZE`）→ `-ENOTTY`；
  3. 用户程序读设备页（`pread`）并核对 bdev 观测计数（readpage/hit 增加）、写页 →
     `fsync`/`close` → 重开读回；用 kshell 观测命令查看计数器变化；
  4. `mmap(MAP_SHARED, PROT_READ|PROT_WRITE)` 写 → `msync(MS_SYNC)` → 重读/另一映射一致；
  5. **PTE D 扫描专项**：第一次写 → msync → 清脏后**直接写映射地址**（不再经 syscall）→
     确认不 msync 时重读旧值/新值行为符合缓存命中（同一页缓存可见），msync 后回写落盘
     一致；验证清 D + TLB 失效后第二次写仍能被下一次 msync 抓到；
  6. 越容量 mmap 访问 → 预期 #PF kill（vec=14, status=142）不 PANIC；
  7. `truncate/fallocate` bdev 拒绝；`O_TRUNC` 拒绝；
  8. 多映射/多线程共享 bdev 页缓存读写可见（可复用 mmap_mt 风格轻量用例）；
  9. 回归既有 `vfs_smoke/tmpfs_smoke/vfs_mmap_*`、0.2.2 CoW 矩阵、mmap_mt smoke。
- 宿主机/启动：沿用 `scripts/build_image.sh` + `dev_tools/kshell-ci/run-script.sh`（stock
  QEMU，SCRIPT frontend=4）；需要带一块测试盘/镜像时按 real_mechain_test 机器配置与
  initramfs 配置注入（机器事实不写 kernel 仓）；若不依赖真实盘，也可用 fake gendisk
  的 kernel 内置测试设备（若需要再立项，默认优先真实 NVMe/QEMU 盘）。
- 每个切片过：`scripts/build_image.sh` EXIT=0、FPU vector check 0 命中、TCG/KVM SCRIPT
  `status=OK failed=0`、无 PANIC、既有宿主单测全绿。

### 6.3 audit 验收

- host/guest 双跑同一 good 镜像、同一 mutated 镜像，逐项比对摘要；
- 记录 audit 触页数与 `fpa_pages` 变化，确认远小于整盘页数；
- audit 对写脏/回写无副作用（只读映射不产生 `kDirty`、不调 writeback）；
- 若 audit 通过 `MAP_SHARED|PROT_READ` 绑定 bdev host，可用观测/测试确认页缓存命中后
  不再发第二笔块 I/O（例如对同一区域二次遍历或 fake/计数观测）。

---

## 7. 实现切片（WBS，每跳可编译 + 过门禁）

> 纪律：一次交互一个逻辑变更；重构/功能不混；每个切片独立 commit（message 记录设计
> 方反馈与验证），不 push。以下是规划，施工前每切片再确认任务书。

| 切片 | 内容 | 主要产出 | 依赖/门禁 |
|---|---|---|---|
| **S0 契约收口** | 本规划评审；确认 §8 待拍板项；更新 `content_tree_draft.md`/`LockDiscipline.md` 的接口漂移记录（不改历史草案正文） | 文档 + 拍板记录 | 设计方审阅 |
| **S1 状态位与宿主接口**（**部分完成 2026-12-17**：scan API + `note_writable_map` 公共出口已落地，见 §1.3；余项待做） | 消费 `kDirty/kWriteback/kUptodate/kAccessed` 约定（无 `kLocked`）；`content_host_ops` 追加 `sync(h,off,c)` / `evict(h,off,c)` / `note_writable_map(h,off,c,pages)`（末尾追加保持旧初始化）；通用 inode host 慢路径支持 `readpage_paddr`、置 `kUptodate`；`AddressSpace::scan_clear_pte_dirty`（AS 锁内清 D + 锁外 TLB 失效）；UMMU helper `mark_dirty_from_ptes` 与回写驱动 helper；宿主单测（B-H04/H05/H06/H11 的接口层） | `host.h`、`vfs_types.h`、`AddresSpace.h/.cpp`、`ummu` helper、`inode_host.cpp`、`tests` | 必须有可编译宿主测试；改锁序同步 `LockDiscipline.md`；scan 真实页表路径需后续内核/TCG 验证 |
| **S2 bdev 核心** | 全局 bdev 表（侵入链 `bdev_entry_t` 注册/查找/dev_t 注册时冻结/pin-unpin）；`gendisk` 基类侵入节点；`bdev_inode_t`（`inode_t` + `CONTENT_BLOCK` + bdev 私有 I/O 字段）+ 伪 sb 生命周期；`bdev_host_ops`（load_or_found / sync / evict / range_ok / release）；`readpage_paddr` → kblk read；`read/write` 页缓存路径（部分页 RMW、边界、LBS 校验）；`ffsync` 回写+flush；`ioctl` 回调（仅 `BLKSSZGET` + `BLKGETSIZE64`）；最小只读 bdev 观测计数器（B-H12）；用 `fake_gendisk` 宿主单测 B-H01..H03/H06..H10/H12 | `src/include/fs/bdev/*`、`src/fs/bdev/*.cpp`、CMake 新 OBJECT 库（按模块化纪律）、`tests/host/bdev_host_test.cpp` + Makefile | S1；`build_image.sh` 可编；宿主单测全绿 |
| **S3 VFS/syscall 接线** | `vfs_mknod` 节点接线（不改 tmpfs 形状）+ `do_mknod(133)`；`vfs_open` 解析 `S_IFBLK` 到 bdev inode；`vfs_read/vfs_write` 扩 `S_IFBLK` 取 `i_rwsem`；`fill_stat` LBS/size；`vfs_ioctl` + `do_ioctl(16)`（仅 `BLKSSZGET` + `BLKGETSIZE64`）；`usys_mmap::check_file` 放 `S_IFBLK` + `USER_MAP_NORESERVE`；`mprotect` bdev writable 标脏；`do_msync(26)` + `vfs` 区间回写；`f_op->release` close 接线；ABI 头/文档更新 | `vfs_types.h`、`open.cpp`、`file.h`、`fd_table.cpp`、`syscall.cpp`、`usercall_abi.h`、`mmap_validate.h`、文档 | S2；宿主 VFS/bdev 单测；ABI layout 测试；TCG 基础 open/read/mmap/ioctl/msync smoke |
| **S4 NVMe 注册与 `/dev` 节点夹具** | `NVMe_Controller` 侵入链节点与活动控制器链表（保留 `node_array` 探测数组）；NVMe namespace ready 后静态 `bdev_register`（gendisk 入链 + 最小 pin/unpin 回调）；`kthread_ymir` 新增 `bdev_create_dev_nodes()`：对所有 NVMe NS 及 GPT 分区分派 rdev、通过 VFS 创建 `/dev/nvmexny` 与 `/dev/nvmexnypz` 块设备节点；bdev 观测计数器（必做：readpage/cache hit/writeback/dirty 等）及对应 kshell 观测命令（规划名 `bdevstat`）；NVMe offline pin 防呆验证；**不做**通用设备发现/元信息导出/GPT GUID 导出/热插拔/分区重扫（0.2.7） | NVMe init 接线、bdev 表 glue、`src/arch/x86_64/boot/kthread_ymir.cpp`、VFS `/dev` 节点创建、kshell 观测命令 | S3；TCG/KVM 能用真实盘读页/写回；无 PANIC；计数器可在 kshell 读取 |
| **S5 audit 移植与验收**（**已完成 2026-12-17**，验证见 §9；真实机矩阵待设计方放行） | 复用 master 已合并的 0.1 runtime 轮子（printf/字符串/TLS/线程同步/自有 `boot_blob_praser`），不另造 audit-rt；`audit_image.cpp` 改 `MAP_SHARED|PROT_READ` + `ioctl`/`st_blksize`，输出全走 printf；配置 blob 指定打开的设备路径；`audit` guest app 构建打包；SCRIPT `bdev_audit_smoke`；good/mutated 镜像比对；触页懒加载观测；mmap 写→msync→重读一致专项；全回归 + FPU 检查 | guest audit app、SCRIPT、real_mechain_test 侧机器配置/镜像（不在 kernel 仓）、验证记录 | S3/S4；验收矩阵 §5.2 全绿；draft 记录本跳结论（不升 spec，待冷却） |

### 7.1 切片禁止事项

- S1 不接任何 VFS syscall / 不改变 tmpfs 行为（除 flags/uptodate 不变量与既有测试兼容）；
- S2 不接 syscall、不改 `vfs_open`；只做 bdev 宿主与 kblk 页缓存；
- S3 不实现主动驱逐/kswapd/swap；`evict` 只在 host ops/host test 可调；
- 不提前做完整 `/dev` 自动树、`/proc`、RavenFS、swap、`fork`；0.2.2.5 的 `/dev` 只允许 `kthread_ymir` 启动静态创建 `/dev/nvmexny` 与 `/dev/nvmexnypz`；
- 不提前做任何 0.2.7 的块设备身份/归属/生命周期体系：sysfs/uevent、NVMe Identify 元信息导出、GPT PARTUUID/Type GUID/Disk GUID 等身份元信息导出、`by-*` 软链、热插拔/namespace 增删/容量变更事件、分区表重扫；
- 不实现 `BLKSSZGET`/`BLKGETSIZE64` 之外的块设备 ioctl（含旧 `BLKGETSIZE`）；
- 不把机器路径/MAC/序列号/镜像名写进 kernel 仓（§7.8 宪法）。

---

## 8. 风险、止损与已确认口径

### 8.1 风险（补充 `vfs_0_2_draft.md` §13）

| # | 风险 | 止损 |
|---|---|---|
| B-R1 | 把「首次 writable 映射」退化成「mmap 整窗保守标脏」 | 代码审阅只允许在具体 chunk 装入可写 PTE/写入后置 `kDirty`；测试断言 mmap 后未触页 dirty=0 |
| B-R2 | PTE D 扫描清 D 未失效 TLB → 第二次写丢脏 | `scan_clear_pte_dirty` 必须调用 `invalidate_low_half_range` 等 ACK；B-H05/B-05 专项必须覆盖「msync 后直接写映射→再次 msync」 |
| B-R3 | 持 `host.lock`/`i_lock` 调 kblk/AS 睡眠或死锁 | 按 §3.3 两段式；代码审阅 + LockDiscipline 登记；伪磁盘 `hold` 场景单测验证不持锁等待 |
| B-R4 | 回写 I/O 期间新写/新脏被清掉 | clear dirty 在 I/O 前、锁内快照；成功只清 writeback 不清新 dirty；B-H06 注入并发写 |
| B-R5 | 两个 mknod 节点/两次 open 各有页缓存 | 强制全局 bdev inode 共享；B-H01 断言同 gendisk 同 `host`/tree |
| B-R6 | audit 继续 `MAP_PRIVATE` 测不到 bdev 页缓存 | 移植时强制 `MAP_SHARED|PROT_READ`（或明确设计方另行拍板），验收用页缓存命中/触页数作证 |
| B-R7 | `MAP_SHARED` 写裸页与 DMA 并发撕裂 | 本跳记录已知边界；脏位保留保证最终同步一致；若验收对此敏感再上页等待（不加睡眠于锁内） |
| B-R8 | 设备 offline/shutdown 拆掉有脏页/mapping 的 gendisk | bdev inode 持控制器 `fs_pin`；offline 被拒；unregister 检查引用/脏页 |
| B-R9 | audit 偷偷带入 libc/STL 变成 1.0 前置 | 复用 0.1 runtime 轮子；构建脚本严格检查链接符号/头文件；只许自有 runtime + syscall shim（R17） |
| B-R10 | 0.2.2.5 顺手做 kswapd/主动驱逐，与 0.2.3 混跳 | S2 只交付 `evict` 实现与可调测试；无后台线程、无水位触发（R18） |
| B-R11 | 4K 页缓存与设备 LBS 不对齐导致读写错页 | 注册/打开时要求 `lbs <= 4096 && 4096 % lbs == 0`，否则拒绝；测试覆盖 512/4K/8K 拒绝 |
| B-R12 | `msync` 走 class 2 BLOCK 的 IF=0 分支时睡眠 panic/死锁 | `msync`/`mknod`/`ioctl` 统一 class 1 SHADOW；ABI 表/分发器同改 |
| B-R13 | 0.2.2.5 顺手扩成设备信息/生命周期大工程（sysfs、NVMe Identify 元信息、GPT GUID/分区重扫、热插拔、unregister 全生命周期），拖垮数据面主线 | D0-3 硬边界：ioctl 只做 `BLKSSZGET` + `BLKGETSIZE64`；`/dev` 只做 kthread_ymir 启动静态建 NVMe NS/GPT 分区节点；其余身份元信息/生命周期全部 0.2.7；review 发现越界即拆出 |

### 8.2 设计方已确认口径（2026-12-17 回答）与仍留待 0.2.7 的边界

**已确认（按设计方回答落入正文）：**

1. **`msync` flags**：`MS_ASYNC` 本跳按同步完成回写后返回（没有异步 worker）；
   `MS_INVALIDATE` 在同步回写完成后丢弃 bdev 范围内干净 resident 页（脏页失败/未同步
   不丢）；`msync` 取 `i_rwsem` 写独占（串行同 inode 的 write/fsync）。见 §4.3。
2. **`close` 回写接入点**：确认只在 `f_count` 完全归 0（最后引用）时触发回写；
   dup/共享引用未归零不刷盘。接入 `f_op->release`；收尸路径 best-effort。见 §4.4。
3. **audit 运行时/输出**：直接复用 master 已合并的 0.1 runtime 轮子（printf/字符串/
   TLS/线程同步/自有 `boot_blob_praser`），不再另造 `audit-rt`；audit 中途进度与最终
   报告全部输出到 printf（stdout → 串口），不另写报告文件。见 §5.1。
4. **guest 设备节点夹具**：在 `kthread_ymir` 中加函数，启动时为所有 NVMe NS 与 GPT 分区
   创建 `/dev/nvmexny`、`/dev/nvmexnypz` 块设备节点；uelf 通过系统调用测内核；打开哪个
   设备由配置 blob 指定，userland 用 `boot_blob_praser` 解析（配置源经
   `boot_cfg_blob_builder` 编译打包），脚本只负责运行入口。见 §5.1。仅静态节点，不含
   GPT GUID 元信息导出/热插拔/重扫（0.2.7）。
5. **`kLocked`**：从 chunk flags 中**删除**（已改 `src/include/ummu/chunk.h` 与布局测试；
   其余 flags 位顺次收紧为 kDirty=bit0/kWriteback=bit1/kUptodate=bit2/kAccessed=bit3/
   kDetached=bit4，保留 bit5..11）；页/树互斥由已存在的 `content_host_t::lock` /
   content_tree 锁 + `state`/`kWriteback`/pin 承担，不设 per-chunk 锁位。见 §2.4/§3.2。
6. **bdev 观测计数与 kshell**：必须加最小只读计数器（readpage/load、cache hit/miss、
   writeback 次数/字节/错误、dirty chunk 数、msync/fsync 次数等）；必须加对应 kshell
   观测命令（规划名 `bdevstat`，或并入现有 bdev/nvme 子命令）。见 §6.1/§6.2/WBS S2/S4。
7. **dev_t 编码 / bdev 表落点（最小口径，D0-5）**：设计方原话：「首先是尾巴的 dev_t 编码 /
   bdev 表落点（最小口径）我同意作为0.2.2.5的临时凑合方案」。确认：① 0.2.2.5 采用「全局
   bdev 表 + 共享 bdev inode + 伪 bdevfs sb」；② `major/minor` 现在按 Linux 风格编码冻结，
   minor 在 `bdev_register` 注册时单调分配并冻结，不随链位置/下标/指针变化；③ bdev 表归
   VFS 侧 `src/include/fs/bdev/` + `src/fs/bdev/`（具体文件名以施工为准，不放 `src/block`）；
   ④ D0-4 侵入链布局（§2.1.1）与 minor 注册时冻结不变；完整设备注册表/发现/命名/生命周期
   归属仍推迟 0.2.7，本跳不为它提前冻结外部 ABI。**此方案为 0.2.2.5 临时凑合方案，非 0.2.7
   最终生命周期体系**。见 §2.1/§2.1.1（D0-5）。

**仍待确认**：无（0.2.2.5 范围已收口）；完整设备注册表/发现/命名/生命周期归属等留待
0.2.7 再拍板，不阻塞 0.2.2.5 施工。

---

## 9. S5 验证记录（2026-12-17；draft，未升 spec）

### 9.1 切片状态

| 切片 | 状态 | 证据/备注 |
|---|---|---|
| S1 PTE D 扫描/回写 helper + writable map 钩子 | 已完成 | `run_writable_map_hook_host` 18/0；`run_s1_host_state` 221/0；S5 真实盘 PTE D 专项通过 |
| S2 bdev 核心 | 已完成 | `run_bdev_host` 401/0（S5 追加 bdev `host_ref` 0→1 回归 2 项）；`run_bdev_nvme_fixture_host` 118/0 |
| S3 VFS/syscall 接线 | 已完成 | `run_bdev_vfs_host` 147/0；`ubdev_vfs_smoke` TCG OK；真实盘 `ubdev_rw_smoke` TCG OK |
| S4 NVMe `/dev` 节点与 `bdevstat` | 已完成 | `ubdev_node_smoke` TCG OK（`nvme0n1`/`nvme0n1p1`）；S5 再次回归 OK |
| S5 audit 移植与 guest 验收 | 已完成（本地 TCG；真实机待放行） | 见 §9.2–§9.5 |

### 9.2 本轮新增/修改的工程面

- **guest audit app**：`userland/0.1/apps/audit/`（`src/audit_*.cpp` 由
  `../ravenfs/audit` 逻辑同构移植；`include/audit_lib.h` + `src/audit_lib.cpp`
  提供自有 mmap 匿名堆/`a_vector`/`a_string`/`a_hash_set`/XXH64，不链
  libc/libc++/STL；`deps/{disk_struct_v2.0.h,magics.h,ravenfs/rc.hpp}` 为
  ravenfs 契约头字节副本；复用 0.1 runtime + 自有 `boot_blob_praser`）。
  `audit_image` 改为 `openat(O_RDONLY)` 块设备 + `fstat S_ISBLK` + LBS
  `ioctl(BLKSSZGET)`（失败回退 `st_blksize`）+ 容量 `lseek(SEEK_END)`（失败回退
  `BLKGETSIZE64`/`st_size`）+ `mmap(PROT_READ, MAP_SHARED|MAP_NORESERVE)`。
  输出全走 0.1 `user_printf`（stdout）；`--trace`/`-v` 不提供，`AUDIT_TRACE`
  编译期 no-op，目标 ELF 无 `[TRACE]`/`--trace` 字符串。`check_elf.sh` +
  `check_no_libc.sh` 作为 POST_BUILD 门禁（`check_no_libc.sh` 查无 DT_NEEDED/
  PT_INTERP/未定义符号/禁用标准头/`std::`/trace 字符串）。
- **配置 blob 管线**：`configs/audit.cfg`（机器无关 QEMU 模板：
  `audit.device=/dev/nvme1n1`、`bdev.test.device=/dev/nvme1n1`）；
  `scripts/build_image.sh --audit-cfg <abs>` 生成 `var/audit.cfg.blob`；
  `configs/initramfs_config.json` 装到 `/tests/audit.cfg.blob`、`/tests/audit`、
  `ubdev_rw_smoke`、`ubdev_nosync_writer/reader`、`ubdev_eof_kill` 及 4 个
  SCRIPT；`scripts/kshell/{bdev_audit_smoke,bdev_rw_smoke,bdev_nosync_observe,
  bdev_eof_kill}.txt`（永不含 `--trace`）。正式钥匙使用说明见
  `Docs/SparrowOS_user_call/uelf_boot_cfg_key_value_draft.md`。
- **QEMU 测试盘挂载**：`dev_tools/kshell-ci/run-script.sh` 新增通用参数
  `--test-disk FILE --test-disk-lbs 512|4096`（环境变量 `TEST_DISK`/
  `TEST_DISK_LBS`）：raw 模板只读，经 qcow2 overlay 挂为第二块 NVMe
  （`/dev/nvme1n1`）；不写任何机器路径/机器事实。
- **验收脚本**：`dev_tools/kshell-ci/verify_bdev_audit.py` 核对
  `##SCRIPT_DONE## status=OK failed=0`、无 PANIC/USER-FAULT、`[wait] reaped` exit、
  host/guest `[AUDIT]` 行逐项一致、bdevstat 只读计数器（dirty/writeback/msync/
  fsync=0）与 `readpage_requests` 远小于设备总页数。
- **本轮验收必需的内核 bug 修复（非 bdev 语义扩张）**：
  1. `src/ummu/ummu.cpp::host_ref`：bdev 共享 inode（`CONTENT_BLOCK`）与
     `CONTENT_INODE` 一样由 VFS 表持引用、`host.refcount` 初值 0；原实现只放
     `CONTENT_INODE`，导致 bdev 首次 `MAP_SHARED` `ummu_bind` 被拒 →
     `mmap` 返回 `-ENOMEM`。现允许 `CONTENT_BLOCK` 0→1（宿主单测回归见
     `bdev_host_test` BH01）。
  2. `src/vfs/inode_host.cpp::vfs_inode_premap_resident`：同路径 pre-map 允许
     `CONTENT_BLOCK`（bdev 页缓存与 inode 页缓存共用 inode_t/host）。
  3. `src/user/proc_report.cpp::proc_report_dump_std_file`（原 `uexec.cpp::dump_std_file`）：旧实现按 511 B `vfs_read` 块直接
     `out.print`，>511 B 用户输出（audit 摘要约 1.3 KB）在半行处被切成日志记录，
     串口在断点插入 `[NOTICE] ` 前缀并补换行，撕开 `[AUDIT]` 行；改为按完整行
     切记录（单行 ≤511 B），不改变短输出格式。
  无锁序/锁类型改动；无 ABI 变更。未改 bdev 数据路径/回写/ioctl 语义。
- **测试镜像（`/tmp` 生成，不提交）**：`../ravenfs/build_v20/mkfs/mkfs.ravenfs
  --v2.0` 生成 64 MiB good；三类变异：块位图翻位（清 FS block 0 位 →
  `UNPROT`/`unprotected=1`）、dentry magic 损坏（根 dentry 块首字节翻转 →
  `BTREE magic`/`btree=1`）、位图自述位损坏（清 bitmap 自述块对应位 →
  `BM_TAIL`/`bitmap_bad=1`）。host audit 对 good exit 0 PASS，三类变异 exit 1
  HAS_ERROR。

### 9.3 TCG（stock QEMU，`run-script.sh --mode tcg`）验收证据

图像构建：`scripts/build_image.sh --initramfs-config <repo>/configs/initramfs_config.json`
（kernel.elf 重新编译；FPU vector check 0 命中；userland 全量含 audit POST_BUILD
ABI/no-libc 门禁全绿）。

1. **good 镜像**（`--test-disk good.img --test-disk-lbs 4096
   --script /scripts/bdev_audit_smoke.txt`）：
   - `##SCRIPT_DONE## ... status=OK lines=16 cmds=7 failed=0 unknown=0 parse_err=0`；
   - `[uexec] reaped tid=11 exit=0`，`termination kind=exited status=0`，无
     PANIC/USER-FAULT；
   - host audit（`../ravenfs/build_v20/audit/audit good.img`，默认无 trace）与
     guest 串口 `[AUDIT]` 16 行**逐项一致**（仅路径标签归一化）：
     `[SUM] inodes=1 nodes=1 inner=0 leaves=1 recs=0`、
     `errors=0 warnings=0 ...`、`BLOCK owned=67 alloc=72 unprotected=0 leaked=0`、
     `INODE owned=1 alloc=1 ... xor_available=1`、
     `[VERDICT] PASS exit=0`；
   - `bdevstat`（uexec 后）：`registered_devices=3, dirty_chunks=0,
     load_requests=11, cache_hits=3, cache_misses=8, readpage_requests=8,
     readpage_failures=0, writeback_attempts=0, writeback_pages=0,
     writeback_bytes=0, fsync_calls=0, release_calls=1, msync_calls=0,
     evict_attempts=0`；
   - 懒加载：readpage_requests=8 / 设备总页数 16384（64MiB/4K，**0.05%**）；
     FPA 观测：uexec 前 `free~=4228980736 used~=62132224`，uexec 后
     `free~=4228882432 used~=62230528`（增量约 24 页，含页表/进程收尾与 bdev
     页缓存 8 页）；`reaped fpa_pages=1032465->1032442 delta=-23`（与触页量同阶，
     ≪ 16384 页）。readonly 无 dirty/writeback。
2. **三类变异镜像**：同一脚本/同一配置，guest 与 host 摘要逐项一致（含各自
   `[AUDIT][E]...` 与 SUM 计数），verdict 均 `HAS_ERROR exit=1`，uexec
   reaped exit=1，无 PANIC/崩溃；bdevstat 同样 `dirty=0/writeback=0/
   readpage_requests=8`。
   - 块位图翻位：`UNPROT: 块 0 可达但位图暗`，`BLOCK ... unprotected=1`；
   - dentry magic：`BTREE magic: tree=dentry inum=0 blk=0 magic 不符`，
     `btree=1`；
   - 位图自述位：`BM_TAIL: 块位图自述段 [...] 非全 1`，`bitmap_bad=1`
     （SUM errors=1，`alloc=71`）。
3. **只读 / 无 msync / 跨进程页缓存**（`--script /scripts/bdev_nosync_observe.txt`，
   16 MiB 空盘 4K LBS）：
   - `ubdev_nosync_writer`（open→mmap shared RW→close fd（页未触）→写映射→
     exit，无任何 bdev fd 可触发 release）：`UBDEV_NOSYNC_WRITER_DIRTY
     offset=65536`，uexec exit=0；随后 `bdevstat`：`dirty_chunks=1,
     load_requests=1, cache_misses=1, readpage_requests=1,
     writeback_attempts=0, writeback_pages=0, writeback_bytes=0,
     msync_calls=0, fsync_calls=0, release_calls=1, msync_calls=0`。证明无 msync
     不回写（脏页只留页缓存）。
   - `ubdev_nosync_reader`（另一进程 open O_RDONLY→pread 同页）：命中页缓存
     读回新值 `UBDEV_NOSYNC_CACHE_HIT_OK`，exit=0；收尸 close/release 后
     `bdevstat`：`dirty_chunks=0, writeback_attempts=1, writeback_pages=1,
     writeback_bytes=4096, release_calls=2`，且 `load_requests=5,
     cache_hits=4, readpage_requests=1`（同页重复访问只 1 次 readpage，其余命中
     页缓存）。
4. **mmap 读写 / msync / PTE D / mprotect 专项**（`bdev_rw_smoke`，空盘 16 MiB，
   LBS 4096 与 512 各跑一遍）：
   - 两档均输出 `UBDEV_RW_NODE ... lbs=4096` / `lbs=512`、
     `UBDEV_RW_OK_A mmap_msync_readback`、
     `UBDEV_RW_OK_B write_fsync_evict_reload`、
     `UBDEV_RW_OK_C pte_d_scan_second_write_caught`、
     `UBDEV_RW_OK_D mprotect_writable_dirty`、`UBDEV_RW_SMOKE_OK`，
     uexec reaped exit=0，`SCRIPT_DONE status=OK failed=0`，无 PANIC；
   - 覆盖：`O_TRUNC` `-EINVAL`、`ftruncate` `-EINVAL`、`fallocate` `-ENODEV`；
     MAP_SHARED RW 写→`msync(MS_SYNC)`→pread/第二只读映射/重开 fd 一致；
     `pwrite`+`fsync`→`msync(MS_SYNC|MS_INVALIDATE)` 驱逐后 pread 从盘重读一致；
     PTE D 专项（首次映射写→msync 清脏/清 D+TLB 失效→直接写映射地址（无
     syscall）→pread 命中缓存见新值→下次 msync 必须靠 PTE D 扫到并回写→
     MS_INVALIDATE 驱逐后从盘读到新值，若 D/TLB 有错会读回旧值失败）；
     mprotect R→RW 写→msync→驱逐后盘上一致。
   - 4096 跑 `bdevstat`：`load_requests=38, cache_hits=31, cache_misses=7,
     readpage_requests=7, writeback_attempts=5, writeback_pages=5,
     writeback_bytes=20480, writeback_failures=0, fsync_calls=1,
     release_calls=2, msync_calls=7, dirty_chunks=0`（同区域多次读写 31 次命中
     页缓存、仅 7 次 readpage）。
5. **越容量 mmap 访问 kill 负例**（`bdev_eof_kill`，空盘 16 MiB）：
   - `UBDEV_EOF_ARMED off=16773120 size=16777216`；
   - `[uexec] tid=11 state=zombie exit=142`，
     `termination tid=11 kind=fault vec=14(PF) err=0x4 addr=0x12000 status=142`，
     `reaped tid=11 exit=142`；`SCRIPT_DONE status=OK failed=0`；无 PANIC。
6. **回归**（同一镜像，TCG）：
   - `ubdev_node_smoke`：`UBDEV_NODE_SCAN whole=nvme0n1 part=nvme0n1p1`、
     `UBDEV_NODE_SMOKE_OK`、reaped exit=0、SCRIPT OK；
   - `ubdev_vfs_smoke`：`UBDEV_VFS_SMOKE_OK`、exit=0、SCRIPT OK；
   - `vfs_smoke`：`UVFS_OK` + `UVFS_PERSIST_OK`、exit=0、SCRIPT OK；
   - `ucrt_selftest`：三模式 `UCRT_SELFTEST_OK mode=1/2/3`、exit=0/7/3、SCRIPT OK；
   - 宿主单测：`run_bdev_host` 401/0、`run_bdev_vfs_host` 147/0、
     `run_bdev_nvme_fixture_host` 118/0、`run_s1_host_state` 221/0、
     `run_s3a_borrow_host` 223/0、`run_s3b_cow_host` 215/0、
     `run_s4_closeout_host` 485/0、`run_tmpfs_host` 3129/0、
     `run_vfs_host` 342/0、`run_writable_map_hook_host` 18/0；
   - `./userland/0.1/build.sh` 全量绿（严格 ELF ABI + audit no-libc/no-trace 门禁）；
   - `dev_tools/fpu-vector-check/check.sh build/kernel/kernel.elf`：命中 0 条向量指令。

可复跑核对命令（good 示例；变异把 host 输出/expect-exit 换掉即可）：

```sh
mkdir -p /tmp/s5 && truncate -s 64M /tmp/s5/good.img
../ravenfs/build_v20/mkfs/mkfs.ravenfs -f --v2.0 /tmp/s5/good.img
../ravenfs/build_v20/audit/audit /tmp/s5/good.img > /tmp/s5/host_good.txt
dev_tools/kshell-ci/run-script.sh --mode tcg --script /scripts/bdev_audit_smoke.txt   --test-disk /tmp/s5/good.img --test-disk-lbs 4096   --work var/s5work/audit_good --tag good
python3 dev_tools/kshell-ci/verify_bdev_audit.py   --serial var/s5work/audit_good/good.serial   --host-out /tmp/s5/host_good.txt --expect-exit 0
```

### 9.4 遗留（本切片内明确未做/待观察）

- 真实机矩阵（LpVice / PSLaptop 特别是 WD SN5000 超大盘）**本轮未执行**
  （安全红线：不重启/不部署/不写真实盘），准备方案见 §9.5；需设计方放行。
- 0.2.2.5 无主动驱逐：bdev 页缓存在 audit 进程退出后仍保留已触页 chunk（本测试
  8 页常驻；`fpa_pages delta=-23`）；大盘若元数据极多，常驻页数与 FPA 会按实际
  触页量增长，运行前后需用 `meminfo`/`bdevstat` 观测（真实机 runbook 有列出）。
- PSLaptop SN5000 超大盘边界：映射长度走 u64、页偏移按 4K；`lseek(SEEK_END)`
  返回有符号 `long`（实际容量远小于 2^63 B）；audit 自身 shadow 位图内存 ≈
  `total_blocks/8 × 2`（`shadow_blk`+`shadow_name`，如 TB 级盘为百 MiB 量级），
  且 heap 用匿名 mmap 按需增长（不依赖 brk）。真实机执行前需按机器容量评估
  内存/时间，严禁 `--trace`。
- 上述 `uexec::dump_std_file` 按行切记录修复与 `host_ref`/premap 修复尚无独立
  长冷却；随 S5 一起进入 draft→spec 冷却观察。
- `real_mechain_test/scripts/build_sparrow_image.sh` 尚未转发 `--audit-cfg`（test
  侧待办；本轮禁止改该仓）。接口说明见
  `Docs/SparrowOS_user_call/uelf_boot_cfg_key_value_draft.md` §4.6。

### 9.5 LpVice / PSLaptop（WD SN5000）真实机只读矩阵 — 待执行 runbook（本轮仅准备）

> 机器事实（设备路径、卷 UUID、容量、序列号）只在 `real_mechain_test`
> `machines/<machine>/machine.json` / `docs/`；kernel 仓不写死任何真实路径。
> 执行前必须拿到设计方另行放行；本轮不 ssh、不部署、不重启、不写盘。

1. **配置注入**：在 `real_mechain_test/machines/<m>/` 准备机器专属
   `audit.cfg`：
   ```
   audit.device = <该机 RavenFS 卷的块设备节点，取自 machine.json ravenfs.device>
   ```
   **不要**写 `bdev.test.device`（或不要运行任何 rw/写测试 app）；只运行
   `/tests/audit` 只读入口。构建时把该 cfg 经 kernel
   `scripts/build_image.sh --audit-cfg <abs>` 打入 `/tests/audit.cfg.blob`
   （test 侧 `build_sparrow_image.sh` 需先补 `--audit-cfg` 透传；见 §4.6）。
   LpVice 目标为 `real_mechain_test/machines/lpvice/machine.json` 的
   `ravenfs.device`（kernel 永不挂载的 RavenFS 卷）；PSLaptop 目标为
   `WD SN5000` 超大盘对应卷/分区（具体设备见 test 仓该机 profile/报告）。
2. **运行形态**：SCRIPT 只放有限命令，例如：
   ```
   bdevstat
   bdevstat reset
   nvme list
   meminfo
   uexec /tests/audit 60000000
   bdevstat
   meminfo
   ```
   （timeout 需按真实卷目录规模放大；只抓串口默认摘要，**禁止 `--trace`**。）
   `audit` 仅 `open(O_RDONLY)`、`fstat S_ISBLK`、`mmap(PROT_READ,
   MAP_SHARED|MAP_NORESERVE)`，不调用 msync/fsync/写；预期 `bdevstat`
   `dirty_chunks=0`、`writeback_attempts=0`、`writeback_pages/bytes=0`、
   `fsync_calls=0`、`msync_calls=0`；`[AUDIT][VERDICT]` 与 host audit 对同一
   卷（需在受控只读镜像或同卷离线副本上）核对。
3. **大盘预期与观测**：
   - 只触页量 ≈ 元数据实际需要的块数（SB/位图/根/ inode 面/fr/备份 SB +
     目录/文件元数据块），应远小于总页数（QEMU 64MiB：8/16384 页）；
   - 观测 `meminfo` 前后 FPA `free/used`、`uexec reaped fpa_pages=... delta`、
     `bdevstat readpage_requests/cache_hits/cache_misses/dirty_chunks/writeback*`；
   - 总页数边界：设备容量由 `lseek(SEEK_END)`/`BLKGETSIZE64` 取 u64 字节，
     页号/长度用 u64；单次 mmap 跨度为整个设备容量，要求 ≤ 用户低半区边界的
     可用 VA 洞（128 TiB 级），且只建 VMA/binding，不预建页表/不预分配页框（R14）；
   - 内存/PFA：audit shadow 位图 ≈ `total_blocks/8 × 2` 字节（匿名 mmap 按需增长）；
     bdev 页缓存无主动驱逐，退出后已触页 chunk 常驻（本 QEMU 实测 8 页）；超大
     盘若目录树极大，触页数与常驻页会上升，需在真机先看 `meminfo`/`bdevstat`
     趋势，若接近内存压力需停下等 0.2.3 驱逐/设计方决策，不得在真机上带
     `--trace`（数百 MB 日志 + 巨量触页/耗时风险）。
4. **安全红线**：不写真实盘/ESP、不部署、不重启、不改 `real_mechain_test` 仓；
   真实机执行另行放行并由 test 仓记录实验报告/结果（§7.8）。
