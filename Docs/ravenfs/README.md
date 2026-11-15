# RavenFS 在 kernel 仓的「指针」——真值不在此处

> 立此说明 2026-09-19。**本目录不再存放 RavenFS 设计文档副本**——副本必漂移。
> 本文件只做两件事：**① 指向唯一权威；② 记录 kernel 侧现状**。

## ① 源真值（唯一权威）——独立仓库,面向原型开发

    /home/PS/PS_git/OS_pj_uefi/ravenfs/

| 内容 | 路径（相对 ravenfs/） |
|------|----------------------|
| 磁盘布局（**当前版**） | `Docs/disk_layout_v1.1.md` |
| 结构真值 | `include/disk_struct_v1.1.hpp` |
| 工具链五目标 | `Docs/raven_toolchain.md` |
| 开发路线 | `Docs/plan.md` |
| 用户态原型（上帝类） | `juvenile_god/` + `include/ravenfs/` |
| 用例 | `tests/`（pwrite/pread/punch/truncate/extent/dentry/name_heap/audit…） |
| 校验器（fsck-lite,只读） | `juvenile_god/audit.cpp`（`audit_inode`） |

**教训**：`disk_layout_v0/v1` 与 `raven_toolchain` 曾在本目录留副本 → 与真值漂移（kernel 的 v1 停在 06-25，ravenfs 已 v1.1）。
**规则**：以后要引 RavenFS,一律**引路径**,不在本目录复制内容。

## ② kernel 侧现状（2026-09-19）

- **本目录已清理**：`disk_layout_v0.md`、`disk_layout_v1.md`（旧副本）、`raven_toolchain.md`（重复副本）**已移除**（git history 可取回）。
- **`src/include/ravenfs/disk_struct.h` 已移除**：v1 旧结构,且**全仓无人 include**(死代码)。结构真值一律以 ravenfs 仓库的 `disk_struct_v1.1.hpp` 为准。
- **内核侧 RavenFS 移植 = 空**（`ravenfs/sparrowos/` 仍是占位,其 CMakeLists 里的 PIE/`.kmod_meta` 方案已随 kmods 决策作废）。
- **移植的性质 = 环境移植,不是算法移植**：算法已在用户态原型实现并测试（`pwrite/pread/punch_hole/truncate` 四接口,commit `96e0c44`）；内核侧要补的是**垫片层**（分配器 / 容器 / I/O 后端 / 去 libc·mmap）。
- 排期见本目录 `spdb_roadmap.md`。
- **移植决策台账**见本目录 `porting_decisions.md`（2026-09-25 立）：把「原型 → 可堪一用 fs 命令」之间的
  设计迷雾落成逐条决策（已定 / 待定 / 阻塞），一点一点定。
- **分配器移植前置调研**见本目录 `allocator_port_wheels_draft.md`（2026-11-15 立）：
  `fs_allocator.hpp` 翻译进内核缺哪些轮子（侵入式红黑树 / 元素池 / 锁）、
  内存预算怎么给（挂载期一次性 HCB、不改 init 映像 ABI）、锁怎么用
  （`Scheduler/sleep_sync.h` 的 `kmutex`/`krwlock`）。
- **trimmed 驱动缺陷台账**见本目录 `trimmed_dirty_volume_defects_draft.md`（D1–D4）。

## ⚠️ 不要再做的事
- 不要把 kernel 侧当 RavenFS **结构/布局真值**——真值在 `ravenfs/`。
- 不要在本目录**重建设计文档副本**（会再次漂移）。
