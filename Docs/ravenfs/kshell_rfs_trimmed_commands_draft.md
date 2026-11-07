# kshell `rfs_trimmed` 文件系统测试命令 — 设计草案 v1

> 状态：**draft**（2026-11-07 立；设计方定方向，AI 出方案）
> 定位：**S1「fs 验证脚手架」的命令面**（见 `kernel_rfs_logging_requirements_draft.md` §3）。
> 不做什么：不做 VFS / 路径树 / 挂载点 / 权限 / 并发；不做日志落盘；不改 RavenFS 算法。
> 真值边界：盘面结构 / 布局在 `../ravenfs/`；驱动契约在
> `src/include/init/trimmed_ravenfs_driver.hpp`；块层契约在 `src/include/block_device.hpp`。
> 本文只定 **kernel.elf 的 kshell 命令层 / 会话层**怎么把这两样接起来。

---

## 0. 设计方已定方向

| # | 决策 |
|---|---|
| **D1** | 初期**不接日志管线**；先做 `rfs_trimmed` 命令族，在 kshell 上手工/CI 验证 fs 驱动。 |
| **D2** | 起点是 `NVMe_Controller::node_array`：控制器有 UNINIT / READY / … 等多种状态，块设备（gendisk）随之有"可用/不可用"。命令面必须如实反映这个差异。 |
| **D3** | `mount` 在**块设备**之上尝试挂载，成功后获得一个**盘符**（`A:`–`Z:`，允许存在多个盘符，但是一个盘符必须只能对应一个挂载的fs实体）。 |
| **D4** | `umount` 按盘符卸载；盘符回收。 |
| **D5** | 挂载后的 open **就是** `ravenfs_entity_t::open()`（返回 `living_file_t`），不另造打开语义。 |
| **D6** | kshell 侧把文件句柄压成**一个 u64 数字**；数字背后是"盘符 + 路径快照"，映射表**单例**，是这个命令下所有已经挂载实体共用的句柄资源。 |
| **D7** | 后续动词（read / write / truncate / punch_hole / lseek …）统一形如「动词 + 句柄 + 参数」。 |
| **D8** | 本节命令是**测试脚手架**，不是内核 FS 服务：唯一使用者 = kshell 线程。 |

---

## 1. 起跑线：设备侧现状（事实，非设计）

### 1.1 控制器状态（`NVMe::ctrl_state_t`）

| 状态 | 对 FS 命令面的含义 |
|---|---|
| `UNINIT` | 未初始化。无 BAR / 无队列 / 无 gendisk 可用 → **只可看，不可挂**。 |
| `ENABLING` | 迁移中。挂载一律拒绝（迁移可能失败）。 |
| `READY` | 唯一允许挂载的状态；gendisk 的 limits 此时有效。 |
| `OFFLINING` / `SHUTTING_DOWN` | 迁移中，正在拆资源 → 拒绝一切 I/O 与挂载。 |
| `SHUTDOWN` | 已写 SHN，资源保留但设备已关 → 不可挂，未卸载的卷必须视为 `DEAD`。 |
| `FAULT` | 控制器故障 → 不可挂；已挂载卷置 `DEAD`。 |

访问方式（只读）：`NVMe_Controller::node_array[i].controller` + `get_state()`；
`node_array == nullptr` / `controllers_count == 0` 是合法的"没有控制器"。

### 1.2 块设备可见性（`NVMe_gendisk`）

- 枚举：`ctrl->get_ns_count()` → `ctrl->get_gendisk(j)`（**j 是 0-based 数组下标，不是 nsid**）。
- 名字：`gendisk::name()` = `"nvme<ctrl>n<nsid>"`（如 `nvme2n1`）—— 命令面的设备选择器用它。
- 可用判据（与 `blk list` 一致，**不另立标准**）：
  ```
  lim.logical_block_size != 0 && gendisk->capacity_lbas() != 0
  && lim.max_hw_bytes != 0 && ctrl->get_state() == READY
  ```
- RavenFS 额外判据：`world_base_lba * logical_block_size == 4096`
  （trimmed 驱动契约：盘面 FS_block 恒 4096B）。4Kn 盘满足；512e 盘由实现换算，
  但 kernel 侧 v0 **只接受 4096 的整数倍关系**，不满足 → `unsupported_lbs`。

### 1.3 指针生命周期风险（设计必须兜住的事）

`nvme offline` 会删 SQ/CQ、释放 BAR 与分配长度；控制器对象本身保留，但
**gendisk 的 limits 与队列不再可用**。因此：

- 挂载成功后，必须**在控制器上钉住**（`try_pin_fs()`）：`nvme offline/shutdown` 见钉即拒；
- 每次 FS I/O 前复查 `ctrl->get_state() == READY`，不是就地把卷置 `DEAD` 并拒绝 I/O；
- 绝不用 gendisk 指针去跨 `offline` 调用（v0 用"拒绝 offline"兜住）。

---

## 2. 分层（谁调谁）

```
┌───────────────────────────────────────────────────────────────┐
│ rfs_trimmed_kshell.cpp     kshell 命令面：分词 / 动词分派 / 打印 │
│                           顶层命令 SAFE；写盘动词内部 confirm     │
├───────────────────────────────────────────────────────────────┤
│ rfs_trimmed_registry       ★ 单例会话层（本文重点）              │
│   · 盘符表 volume_slot[26]                                      │
│   · 句柄表 handle_slot[N]，对外只暴露 u64                        │
│   · 挂载/卸载、open/close、动词转发、状态机与互锁                 │
├───────────────────────────────────────────────────────────────┤
│ ravenfs_entity_t           裁剪版 FS 核心（平台中立，已存在）      │
│   open/read/write/pread/pwrite/truncate/punch_hole/lseek/sync    │
│   mkdir/close                                                    │
├───────────────────────────────────────────────────────────────┤
│ kfs_blkdev                  ★ blk::device 适配器（新写）          │
│   把 kblk::gendisk 的整盘窗口包装成 init 方言的 blk::device       │
├───────────────────────────────────────────────────────────────┤
│ kblk::bio → NVMe            既有块层（不改）                      │
├───────────────────────────────────────────────────────────────┤
│ rfs_platform_kernel         ★ rfs 平台四钩子（新写）              │
│   dma_alloc/free（FPA + PHYACC）· log（printk）· time（CMOS+RTC） │
└───────────────────────────────────────────────────────────────┘
```

两条硬边界：

1. 命令层**不直接**碰 `blk::device` / `ravenfs_entity_t` 的内部；全部经 registry。
2. registry **不解析路径**：路径原样交给 `entity.open()`（它只认"卷内绝对路径"）。

---

## 3. 前置件（先于命令，可各自单独提交）

### P-A `ravenfs_module` 注入 kernel.elf

`src/init/ravenfs/CMakeLists.txt` 的 `ravenfs_module` 是平台中立 OBJECT 库，
当前只注入 init.elf / panic.elf。kernel 侧需要：

- 根 `CMakeLists.txt` 把 `$<TARGET_OBJECTS:ravenfs_module>` 加进 kernel.elf；
- **不加** `-DPRINT_OUT`，不引入 EFI 依赖；
- 平台 TU 不进该库（它属于各镜像），kernel 侧另写一份（P-B）。

> 风险点：库内若用了 `new/delete`，kernel 侧走 `out_surfaces.cpp` 的全局
> `operator new`（kpoolmemmgr）。需要一次"kernel 里跑通 mount+读写"的实测确认，
> 不能假设 init 世界能跑 kernel 就能跑。

### P-B `rfs_platform_kernel.cpp`（4 个钩子）

| 钩子 | kernel 实现 |
|---|---|
| `platform_dma_alloc` | `FreePagesAllocator::alloc(size 向上取页, BUDDY_ALLOC_DEFAULT_FLAG, page_state_t::kernel_pinned, kurd)` → `PHYACC_VA(pa)`；返回前清零（与 init 版同语义），`pa == INVALID_ALLOC_BASE` 视为失败 |
| `platform_dma_free` | `FreePagesAllocator::free(pa, size)`；无效值 no-op |
| `platform_log` | `klog::vprintkv2` → `printk`（不要直写串口） |
| `platform_time_now` | `cmos_rtc` 读墙钟 + 亚秒源；贴 `wall_clock_point_t` 契约（秒与纳秒同一次采样） |

纪律（与 init 版一致）：单线程、不重试、失败只表示"没拿到"、回滚归调用方。
**分配必须在可睡眠上下文**（kshell 线程 OK；中断上下文禁止）。

### P-C `kfs_blkdev`（`blk::device` over `kblk`）

```cpp
// 一个 kfs_blkdev = 一个 gendisk 的整盘窗口（v0 不接分区）
class kfs_blkdev final : public blk::device {
    kblk::gendisk*      disk_;
    kblk::block_device  win_;      // disk_->whole() 的结果，值类型
public:
    const char* name() const override;              // gendisk::name()
    uint32_t logical_block_size() const override;   // limits.logical_block_size
    uint64_t block_count()       const override;    // capacity_lbas()
    uint32_t dma_alignment()     const override;    // limits.dma_alignment (NVMe=MPS)
    uint64_t max_transfer_bytes()const override;    // limits.max_hw_bytes
    bool flush_supported()       const override;    // limits.flush_supported
    bool discard_supported()     const override;    // limits.discard_supported
    result read (uint64_t lba, uint64_t count, uint64_t pa) override;
    result write(uint64_t lba, uint64_t count, uint64_t pa) override;
    result flush() override;
    result discard(uint64_t lba, uint64_t count) override;
    result write_zeroes(uint64_t lba, uint64_t count) override;
};
```

- `read/write`：`kblk::pbuf_t{pa, count*lbs}` → 构造 `kblk::bio` → `wait()` → 映射状态。
  契约天然对齐：RavenFS 的 `pa` 本来就要求物理连续 + 对齐（它用平台 DMA scratch 分片）。
- 状态映射（`kblk::status` → `blk::status`）：`ok→ok`、`out_of_range→out_of_range`、
  `io_error→io_error(detail)`、`not_ready→not_ready`、`rejected→unsupported`、
  `no_resource→no_resource`、`bad_param→bad_param`、其余 `→internal`。
- `flush`：`bio(op::flush, 0, 0)`；`limits.flush_supported == false` → `unsupported`。
- **不改块层**：适配器只用 `gendisk` + `block_device` 的公开面。

### P-D 命令支持模块

建议形态（目录名待拍板，见 §14 P1）：

```
src/fs/ravenfs_kshell/          （新目录，需设计方批准）
  CMakeLists.txt                → OBJECT 库 rfs_kshell_module
  rfs_platform_kernel.cpp       P-B
  rfs_blkdev_kblk.{h,cpp}       P-C
  rfs_trimmed_registry.{h,cpp}  §4 §5 §7
  rfs_trimmed_kshell.cpp        §6 命令面 + 帮助文本
```

注入点：`kshell_v2::register_builtin_commands()` 里加一行
`extern void register_rfs_trimmed_kshell_v2_commands();`（与 blk/mem 同法）。

---

## 4. 盘符表（单例）

### 4.1 槽定义

```cpp
enum class vol_state : uint8_t { free = 0, mounted, dead };

struct volume_slot {
    vol_state  state;
    char       letter;              // 'A'..'Z'（free 时为 0）
    char       dev_name[16];        // "nvme2n1"，挂载时的 gendisk 名（诊断口径）
    uint32_t   ctrl_idx;            // node_array 下标（仅诊断；不作为身份）
    uint16_t   pcie_seg; uint8_t bus, dev, func;   // BDF 快照（诊断/重挂对照）
    uint64_t   capacity_lbas; uint32_t lbs;        // 挂载时的几何快照
    uint32_t   fs_version;          // SB 里的 version（v2.0 = 0）
    char       label[49];           // SB label（probe 读出，展示用）
    char       uuid[37];            // SB uuid 文本（展示用；机器数据不入代码）
    kfs_blkdev*         dev;        // 适配器；指向槽内静态存储
    ravenfs_entity_t*   fs;         // placement new 到槽内静态存储
    uint32_t   open_handles;        // 该卷当前打开的句柄数（umount 门禁）
};
```

**构造纪律**：`ravenfs_entity_t` / `kfs_blkdev` 都有虚函数或非平凡构造，
一律用 **placement new 到槽内静态存储**（禁全局 C++ 构造，宪法 §3.4）；
卸载时显式 `~ravenfs_entity_t()` 并清零槽。槽数组本身只允许 POD 静态零初始化。

### 4.2 规则

1. 盘符池 `A:`–`Z:`（26 个）。`mount` 不给 `as` → 取**最小空闲字母**。
2. 同一 `gendisk` 不允许挂两次（按 `dev_name + ctrl_idx + BDF` 判定）→ `already_mounted`。
3. 同一个 gendisk 上**允许多个盘符**吗？——**不允许**（v0）。理由：块层窗口与
   entity 的分配器账本都是按整盘维护，同盘两个挂载 = 两个写者 = 必然撕裂。
4. 并发挂载上限 `kMaxMountedVolumes`（建议 4，见 §14 P5）：每卷常驻 ≈ 1 MiB
   DMA scratch + SB/位图窗 + 句柄表，26 卷会吃掉 ~26 MiB。
5. `umount` 有打开句柄 → 拒绝并列出句柄（`--force` 语义见 §14 P6）。
6. 卷处于 `dead`（控制器掉线）→ 只允许 `umount --force`（尽力 close + sync 失败容忍）。

### 4.3 为什么盘符不是身份

盘符是**会话命名**（给人用），不写盘、不持久化、重启即失效。
卷身份仍是 SB 里的 UUID；显示 UUID 只是便于人眼比对（机器专属真值归 `real_mechain_test`）。

---

## 5. 句柄模型（u64）

### 5.1 编码

```
handle = (generation << 10) | slot_index        // slot_index < 1024
handle == 0                                     // 无效/保留
```

- `generation`：槽被复用时 `+1`。旧数字再次使用 → `stale handle`，**不会误伤新文件**。
- 对外就是一个十进制 u64（`rfs_trimmed stat 1025`）。
- 选择"索引 + 代次"而不是"纯自增 id + 红黑树"：查找 O(1)、无堆、无锁；
  代次解决 ABA。

### 5.2 槽定义

```cpp
struct handle_slot {
    uint32_t generation;
    bool     in_use;
    uint8_t  vol;               // volume_slot 下标（0..25）
    living_file_t file;         // ★ entity.open 的结果，原样保存
    char     path[192];         // 打开时的卷内绝对路径快照（诊断/回显）
    uint64_t opened_at_us;      // 仅诊断
};
```

要点：

1. **不复制 `living_file_t` 的语义**：它就是 `entity.open()` 的返回值（弱句柄
   `{fs, d_ino, err}`）；registry 只保存它并原样回传。`err != 0` 的句柄不会入表。
2. `path` 只用于显示/校验（`open A:/a/b.txt` 时的路径快照）；动词时不参与定位。
3. 一个 u64 句柄 = 一个 `(卷, inode)`；entity 本身已保证"同一 inode 只能一个打开句柄"
   （重复 open → `-RC_ERR_BUSY`），registry 不重复实现该规则。
4. 句柄**不带**别的动词状态：`lseek` 只调用 `entity.lseek()`，游标住在 entity 的
   文件表里（`file_t::cursor`），kshell 不另存一份副本（避免两份游标分叉）。
5. 句柄上限 `kMaxOpenHandles`（建议 32）；满了 → `handle_table_full`，不扩容。

### 5.3 生命周期

```
open  → 若 slot 空闲: generation++ (从 1 起) → 入表 → 返回 handle
close → entity.close(file) → 清槽（in_use=false）→ 卷 open_handles--
umount(卷) → 先拒绝（有句柄）；--force 时逐个 close → 再析构 entity
控制器 DEAD → 句柄保留为"不可用"（动词一律报 dead_volume），umount --force 清场
```

---

## 6. 命令面

### 6.1 为什么是一个顶层命令

命令表按 name 注册进红黑树，每个名字是永久节点；FS 测试动作会长期增加，
所以学 `blk`：**一个顶层 `rfs_trimmed`，首 token 分派动词**。

顶层登记 `SAFE` + `need_confirm=false`；**写盘/改状态动词在 handler 内自查
`kshell_v2::confirm_subcommand("rfs_trimmed <verb>")`**（与 `blk wt` 同一路径）。

帮助文本走既有机制：在 `kshell_v2_help_texts.cpp` 的表里补一条 `"rfs_trimmed"`
（usage 列全部动词 + 示例，detail 写盘符/句柄/确认语义）；注册时由
`kshell_v2_help_lookup(name)` 回填，不在命令表里硬塞长字符串。

### 6.2 语法总表

| 动词 | 语法 | 语义 | 写盘 | 需确认 |
|---|---|---|---|---|
| `list` | `rfs_trimmed list` | 控制器 → gendisk 全景：状态 / 名字 / lbs / 容量 / max_hw / 可挂否 / 已挂盘符 | — | 否 |
| `vol` | `rfs_trimmed vol` | 已挂载卷表：盘符 / dev / BDF / label / uuid / 句柄数 | — | 否 |
| `mount` | `rfs_trimmed mount <dev> [as X:]` | 可挂闸门 → probe SB（只读）→ placement new entity | ✅（挂载会写 SB 时间戳） | **是** |
| `umount` | `rfs_trimmed umount <X:> [--force]` | close 门禁 → entity 析构（提交 + sync）→ 回收盘符 | ✅ | **是** |
| `open` | `rfs_trimmed open <X:path>` | `entity.open()`；**存在则打开、不存在则创建**（见 §14 P4） | ✅（创建时） | **是** |
| `close` | `rfs_trimmed close <h>` | `entity.close()` → 释放句柄 | ✅ | 否 |
| `read` | `rfs_trimmed read <h> <len>` | 顺序读（动游标）；打印 hexdump + ASCII，超 4 KiB 只打前 4 KiB | — | 否 |
| `pread` | `rfs_trimmed pread <h> <off> <len>` | 定位读（不动游标） | — | 否 |
| `write` | `rfs_trimmed write <h> <len> [byte]` | 顺序写确定性图案（默认 0x5A，1..255 循环） | ✅ | **是** |
| `pwrite` | `rfs_trimmed pwrite <h> <off> <len> [byte]` | 定位写，同图案 | ✅ | **是** |
| `seek` | `rfs_trimmed seek <h> <off> [set\|cur\|end]` | `entity.lseek()`；打印新游标 | — | 否 |
| `trunc` | `rfs_trimmed trunc <h> <size>` | `entity.truncate()` | ✅ | **是** |
| `punch` | `rfs_trimmed punch <h> <off> <len>` | `entity.punch_hole()` | ✅ | **是** |
| `mkdir` | `rfs_trimmed mkdir <X:path>` | `entity.mkdir()`（幂等） | ✅ | 否（幂等且不删数据） |
| `sync` | `rfs_trimmed sync <X:>` | `entity.sync()`（位图 → fr 快照 → SB → flush） | ✅ | 否 |
| `stat` | `rfs_trimmed stat <h>` | 打印 path / d_ino / 当前游标 / 文件大小 / 卷状态 | — | 否 |
| `handles` | `rfs_trimmed handles` | 句柄表快照（handle / 盘符 / 路径 / 卷） | — | 否 |

`stat` 的 size 实现：`cur = lseek(h,0,cur)` → `size = lseek(h,0,end)` →
`lseek(h,cur,set)`（entity 没有 statfs/stat 接口，v0 用游标换算；**会短暂改动游标**，
失败要还原）。

### 6.3 参数解析

- 数字：`token_to_uint64`（自动 dec/hex/bin），见 `shell/kshell_commands.h`。
- 盘符：单字母 + `:`，大小写不敏感输入、规范化为大写。
- 设备：`gendisk::name()`（如 `nvme2n1`）或 `c<ctrl>n<ns>`；解析后必须**回查枚举**
  （不允许"名字看起来对"就挂）。
- 路径：以 `/` 开头的卷内绝对路径，原样交给 entity（**命令层不拼盘符**）。

### 6.4 缓冲区策略

- 一个模块级静态缓冲 `kIoBytes = 64 KiB`（BSS，不堆、不占栈）。
- 单次动词的 `len` 上限 = `kIoBytes`，超出报 `too_large`（提示分次）；
  这是**命令层策略**，不是 FS 上限。
- `read` 打印上限 `kDumpBytes = 4096`：每行 16 字节 hex + ASCII。
- `write` 不要求用户给内容：确定性图案足以验证"写入 ≠ 原始值"和回读一致性。

### 6.5 输出约定

- 全部走 `exec_log_slice::print`（不要 `printk` 直连），保持"一次命令 = 一个原子输出"，
  CI 直接读切片。
- 错误行要**自成一体**：动词 + 原因 + 关键参数，例：
  `[ERROR] rfs_trimmed mount: refused: ctrl=2 state=UNINIT (need READY)`
- 成功行给可机读字段：`[INFO] rfs_trimmed open: handle=1025 vol=B d_ino=7 path=/a.txt size=0`

---

## 7. 状态机与失败 reason

### 7.1 卷

```
        mount                     umount
free ─────────► mounted ─────────────────► free
                  │  ▲
      I/O 报错/控制器掉线   （不可恢复）
                  ▼  │
                dead ──umount --force──► free
```

### 7.2 `mount` 失败 reason（全部具名，打印原文，不改全局状态）

| reason | 触发 |
|---|---|
| `no_ctrl` | `node_array == nullptr` / 空表 |
| `no_such_disk` | 选择器在枚举里找不到 |
| `ctrl_not_ready` | 控制器状态 != READY（附当前状态名） |
| `disk_not_ready` | limits 未填 / capacity == 0 / max_hw == 0 |
| `unsupported_lbs` | `world_base_lba * lbs != 4096` |
| `already_mounted` | 同一 gendisk 已占盘符（附盘符） |
| `letter_busy` | 显式 `as X:` 该字母已用 |
| `too_many_volumes` | 达到 `kMaxMountedVolumes` |
| `probe_io` | 读 SB 失败（附 `blk::status`） |
| `probe_magic` / `probe_version` | SB magic / version 不符（附读到的值） |
| `mount_rc_<NAME>` | entity 构造返回正数 `RC_ERR_*`，原名透传 |

失败必须**零副作用**：不占盘符、不占句柄、不留半构造对象（构造失败后槽清零）。

### 7.3 动词失败 reason

`bad_handle` / `stale_handle` / `dead_volume` / `volume_gone`（盘符不存在）/
`rc_<NAME>`（entity 返回负 `RC_ERR_*`）/ `too_large`。

---

## 8. 与 `nvme` 生命周期命令的互锁（已在驱动层落地）

`nvme offline` / `nvme shutdown` 会拆掉卷脚下的队列与 BAR。防呆**住在控制器里**，
不在命令层（否则内核内部任何 offline 路径都绕得过去）：

```
NVMe_Controller::fs_pin_count            // 原子引用计数
  try_pin_fs()  ← mount 成功路径调用（仅 READY 可钉）
  unpin_fs()    ← umount 全流程结束时调用
  offline()/shutdown()：计数非 0 → 拒绝，reason=fs_mounted，零副作用
```

对挂载者的要求：

1. `mount` 顺序：**先 `try_pin_fs()`，失败即拒挂**；成功后才 probe SB / 构造 entity。
   pin 失败 → `ctrl_not_ready`（此时已保证不会与 offline 竞态）。
2. `umount` 顺序：close 全部句柄 → entity 析构（提交 + sync）→ **最后** `unpin_fs()`。
   entity 还活着时不能放钉。
3. mount 失败的所有路径都要 `unpin_fs()`（包括 probe 失败、entity 构造失败）。
4. 卷处于 `dead`（控制器已被外部拆解）→ 只允许 `umount --force`；此时 unpin 仍要执行
   （计数下溢只报错不改账，见驱动侧契约）。

命令层职责退化为**可读性**：`nvme offline` 被拒时打印
`refused: FS still mounted (pin=N); umount it first, nothing was torn down`。
`nvme list` 增加 `pin` 列，CI 直接断言计数。

驱动侧完整顺序（pin 侧二次读状态、拆除侧 CAS 后复查）见
`Docs/Drivers/NVMe/ctrl_lifecycle_draft.md` §3.4 —— 本文不重复，只引用。

---

## 9. 并发、锁与上下文

| 约束 | 说明 |
|---|---|
| 单线程 | 全部 FS 调用只在 kshell 线程；registry **无锁**。 |
| 可睡眠 | `bio::wait()` 会睡眠（调度器等待队列）→ 禁止在 IRQ / 持自旋锁 / IF=0 下调用。 |
| 中断 | 挂载与读写期间 IF 保持开启；不碰 `enable_interrupt_guard`。 |
| 堆 | entity 内部 `new/delete` + 平台 DMA 分配 → 必须可睡眠上下文。 |
| 扩展条件 | 若将来 kshell 多线程/多前端并发，registry 需整体加一把锁并写入 `Docs/LockDiscipline.md`（本批不做）。 |

---

## 10. 错误模型

- 每个 handler 返回 `KURD_t`；但**FS 错误先翻译成文本**打到切片里，人读优先。
- `RC_ERR_*` 是盘侧/驱动域；**不直接**塞进 KURD reason（两套编码不同域）。
  v0：命令执行"跑完了"就返回成功 KURD，业务失败体现在切片文本 + 退出语义；
  CI 以文本断言。
- 需要 `KURD_t` 失败返回的场景：命令注册失败、参数解析失败（沿用 kshell 现有
  `kurd_fail(R_INVALID_PARAM)` 风格）。
- 待拍板：`rfs_trimmed` 的 `module_code`（现表里只有 `VFS=5`，没有独立 FS 码）。

---

## 11. 需求（草案编号）

| # | 需求 |
|---|---|
| **TR-01** | `list` 必须如实反映控制器状态与 gendisk 可用性（不可用要写原因）。 |
| **TR-02** | `mount` 必须依次过：控制器 READY → gendisk 就绪 → lbs 契约 → 未重复挂载 → 字母可用 → 容量上限。任一不过 → 具名 reason，零副作用。 |
| **TR-03** | `mount` 前 probe 只读读 SB（magic/version/label/uuid），不写盘。 |
| **TR-04** | 盘符 `A:`–`Z:`，自动取最小空闲；`as X:` 可指定；`umount` 回收。 |
| **TR-05** | 同一 gendisk 不允许两个挂载（v0）。 |
| **TR-06** | `open` 必须直接调用 `ravenfs_entity_t::open()`，句柄压缩为 u64（gen+slot）。 |
| **TR-07** | 句柄表定长、单例、无锁；槽复用必须换 generation，旧句柄报 `stale_handle`。 |
| **TR-08** | `read/write/pread/pwrite/seek/trunc/punch` 只准转调 entity 对应方法，不自造语义。 |
| **TR-09** | 任何写盘动词执行前必须 `confirm_subcommand()` 二次确认；拒绝时零写入。 |
| **TR-10** | `mount` 必须先 `try_pin_fs()` 成功才允许 probe/构造；任何失败路径必须 `unpin_fs()`；`umount` 最后一步才放钉。有钉时 `offline/shutdown` 必须被驱动拒绝。 |
| **TR-11** | 挂载卷的控制器掉线 → 卷置 `dead`，所有动词拒绝且不访问已释放资源。 |
| **TR-12** | 所有输出走 `exec_log_slice`；错误行含动词 + reason + 关键参数。 |
| **TR-13** | 不在 IRQ / 自旋锁 / IF=0 上下文调用 FS；registry 无锁。 |
| **TR-14** | 单次 I/O ≤ `kIoBytes`（64 KiB，BSS 静态缓冲）；超出报 `too_large`。 |
| **TR-15** | 命令可被 kshell CI 无人工驱动（纯文本输入/输出，无交互式补全依赖）。 |

---

## 12. 验收

| # | 验收 | 判据 |
|---|---|---|
| A1 | 设备全景 | `list` 与 `nvme list`/`blk list` 的控制器的状态、ns、容量一致 |
| A2 | 不可挂场景 | 控制器 UNINIT / offline 后 `mount` → `ctrl_not_ready`，不 panic、不写盘 |
| A3 | 挂载 | `mount nvme4n1` → 得到 `A:`；`vol` 显示 label/uuid/容量 |
| A4 | 重复挂载 | 同盘再挂 → `already_mounted`；显式 `as A:` → `letter_busy` |
| A5 | open/句柄 | `open A:/t.txt` → u64 句柄；`stat` 显示 path/d_ino/size；`handles` 可见 |
| A6 | 写读一致 | `write <h> 8192 0x5A` → `seek <h> 0 set` → `read <h> 8192` 全 0x5A |
| A7 | 定位语义 | `pwrite <h> 4096 4096 0xA5` 后 `pread` 两段不同；游标不动 |
| A8 | 空洞 | `trunc <h> 16384` → `seek/read` 空洞读零；`punch` 后区间读零且 size 不变 |
| A9 | 卸载门禁 | 有打开句柄时 `umount` 拒绝并列出句柄；`close` 后可 `umount` |
| A10 | 重挂持久 | `write` → `close` → `sync` → `umount` → 重挂 → `open` → `read` 一致 |
| A11 | 生命周期互锁 | 有挂载时 `nvme offline 4` 被拒；`umount` 后 offline 成功 |
| A12 | 掉线语义 | 强制把控制器置非 READY（测试钩子/后续手段）→ 卷 `dead`，动词拒绝且无越界访问 |
| A13 | CI 可跑 | 上述用例写成 `Tools/kshell-ci` 命令清单，全绿 |
| A14 | 内存 | 挂 1 卷 / 挂 4 卷各一次 `meminfo`，增量与 §4.2 的预估同量级 |

---

## 13. 里程碑

| 阶段 | 产出 | 退出条件 |
|---|---|---|
| **M0** | P-A + P-B：`ravenfs_module` 进 kernel.elf + 平台四钩子 | kernel.elf 可编译，`platform_*` 被引用不报缺符号 |
| **M1** | P-C：`kfs_blkdev` + 一个内部自测入口（读 SB 打印 magic） | TCG 下能读出 `RAVENFS` magic 与 version |
| **M2** | registry 骨架 + `list` / `vol` | A1/A2（只读部分） |
| **M3** | `mount` / `umount` + probe + 盘符 | A3/A4/A9（不含句柄） |
| **M4** | 句柄表 + `open` / `close` / `handles` / `stat` | A5 |
| **M5** | `read` / `write` / `pread` / `pwrite` / `seek` | A6/A7 |
| **M6** | `trunc` / `punch` / `sync` / `mkdir` | A8/A10 |
| **M7** | `nvme` 互锁 + CI 用例集 | A11/A13 |
| **M8** | 掉线语义 + 内存实测 | A12/A14 |

> 每一跳独立可编译、可跑 TCG（宪法 §7.4）；M1 之前的"死代码"进 kernel.elf
> 必须至少被一条命令引用，否则拆到 M2 一起提交。

---

## 14. 待拍板

| # | 问题 | 建议 |
|---|---|---|
| **P1** | 代码目录：`src/fs/ravenfs_kshell/`？还是并入既有 `src/block/` 旁？ | 新目录 `src/fs/rfs_kshell/`；新目录需设计方批准（宪法 §2.1） |
| **P2** | `rfs_trimmed` 的 `module_code` | 先复用 `VFS=5`；若要独立 FS 码，请设计方编号后我再生成枚举 |
| **P3** | 设备选择器语法 | 首选 `gendisk::name()`（`nvme2n1`），另接受 `c<ctrl>n<ns>`；不引入盘符式 `X:` 别名 |
| **P4** | `open` 的"不存在即创建"语义（entity 现状） | v0 保留并在帮助里写明；将来可拆 `open`（只开）/ `create`（建），需要 entity 先暴露只查不建的能力 |
| **P5** | 并发挂载上限 | 4（≈4 MiB scratch 常驻），不足再加；26 个字母只作命名池 |
| **P6** | `umount --force` 是否本批做 | 做，但仅用于 `dead` 卷与明确 `--force`；普通卸载仍拒绝有句柄的情况 |
| **P7** | `read` 的 hexdump 上限 | 4 KiB（再多就刷屏，CI 也不需要）；完整内容校验靠 `write`+比对而非打印 |
| **P8** | 是否为 `rfs_trimmed` 加别名 `rfs` | 先不加：名字越短越容易被误当成稳定接口 |

---

## 15. 风险

| # | 风险 | 处理 |
|---|---|---|
| R1 | `ravenfs_module` 在 kernel 上下文假设不成立（堆 / 时间 / 日志） | M0 先只做 mount + 读 SB，最小面验证；不一次接全命令 |
| R2 | `bio::wait()` 在 kshell 线程睡眠导致的时序问题 | 只允许 kshell 线程调用；CI 用魔法断点同步，天然串行 |
| R3 | 控制器掉线留下悬垂 gendisk | TR-10/TR-11：先拒绝 offline；dead 卷一律拒绝 I/O |
| R4 | 1 MiB scratch × 多卷吃内存 | `kMaxMountedVolumes = 4`，`meminfo` 实测（A14） |
| R5 | `entity.open` 的创建语义被误当"只打开" | 帮助文本 + 确认门；P4 留拆分口 |
| R6 | 命令层与日志层之后互相污染 | S1 冻结后，日志层走独立 `rfs_log_backend`（v7 §3），**不复用命令层** |
| R7 | `RC_ERR_*` 与 KURD 两套编码混用 | 命令面文本化；KURD 失败只用于参数/注册错 |

---

## 16. 与日志草案（v7）的衔接

- 本文件 = **S1**。S1 的门槛是 §12 的 A1–A14 全绿 + 冷却。
- 冻结后只把 `ravenfs_entity_t` 的调用子集收成 `rfs_log_backend`（open/append/sync/close），
  **日志层不 include 本文件的命令层**；命令层可以继续留着做诊断。
- 本文件的 `kfs_blkdev` 与 `rfs_platform_kernel` 是两者共用的地基 —— 所以它们必须
  先于日志层稳定，这也正是"先脚手架后固化"的意义。

---

## 变更记录

| 日期 | 变更 |
|---|---|
| 2026-11-07 | v1 立文：定 `rfs_trimmed` 单顶层命令 + 动词分派；盘符 A–Z；u64 句柄（generation+slot）；单例盘符表/句柄表；四前置件（ravenfs 注入 kernel / 平台钩子 / `kfs_blkdev` / 命令模块）；`nvme offline` 互锁；M0–M8 里程碑。 |
