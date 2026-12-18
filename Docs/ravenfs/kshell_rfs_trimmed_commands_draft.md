# kshell `rfs_trimmed` 文件系统测试命令 — 设计草案 v2.2

> 状态：**draft**（2026-11-07 立 v1；v2 按设计方审核意见修订；v2.1 拍板 P3/P10；
> v2.2 按设计方 2026-11-07 反馈新增**卷租约 / 句柄钉 / `mount_by_uuid`** 三项机制，
> 以支撑 kernel 日志层复用本命令的盘符与句柄表）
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
| **D2** | 起点是 `NVMe_Controller::node_array`：控制器有 UNINIT / READY / … 等多种状态，块设备随之有"可用/不可用"。命令面必须如实反映这个差异。 |
| **D3** | `mount` 在**块设备**（`block_device` 窗口：整盘 或 GPT 分区）之上尝试挂载，成功后获得一个**盘符**（`A:`–`Z:`，允许多个并存）。 |
| **D4** | `umount` 按盘符卸载；盘符回收。 |
| **D5** | 挂载后的 open **就是** `ravenfs_entity_t::open()`（返回 `living_file_t`），不另造打开语义。 |
| **D6** | kshell 侧把文件句柄压成**一个 u64 数字**；数字背后是"盘符 + 路径快照"，映射表由**本命令**持有。 |
| **D7** | 后续动词（read / write / truncate / punch_hole / lseek …）统一形如「动词 + 句柄 + 参数」。 |
| **D8** | 本节命令是**测试脚手架**，不是内核 FS 服务：唯一使用者 = kshell 线程。 |
| **D9**（v2） | **状态归属是命令，不是系统**：26 个盘符、1024 个句柄都是 `rfs_trimmed` 这条命令自己的上限；**所有盘符共用同一张句柄表**。将来 rfs 完全体、FAT 等按同样公式上 kshell 时，各自拥有独立的一套，互不共享。 |
| **D10**（v2） | **挂载目标 = `block_device` 窗口**：一块盘上可能有多个 RavenFS 分区，也存在 RavenFS 占满整盘的情况，两种都必须能挂。 |
| **D11**（v2.1） | **盘符空间按命令隔离**：`rfs_trimmed` 自己的 26 个字母，与将来 FAT / rfs 完全体等命令的 26 个字母**互不共享、互不冲突**。主命令名一眼可分，作用域就是命令名。 |
| **D12**（v2.1） | **设备选择器只有两种拼法**：`<gendisk>`（整盘）与 `<gendisk>p<N>`（GPT 分区）。不接受别名/模糊匹配。 |
| **D13**（v2.2） | **卷租约 / 句柄钉**：外部消费者（当前只有 `kshell_log`）可以 `volume_hold()` / `handle_hold()`；被持有的卷 `umount`（含 `--force`）拒绝，被钉的句柄 `close` 拒绝。租约的取得与释放属**消费者策略**，本命令只提供机制与诊断可见性。 |
| **D14**（v2.2） | **`mount_by_uuid` 机制**：按 RavenFS volume UUID 找窗口并挂载，**全内核只有这一份实现**；消费者不再自己枚举 gendisk / GPT / 读 SB。 |
| **D15**（v2.2） | **契约边界不变**：`rfs_trimmed` 仍只是 FS 测试脚手架；日志层复用它的 `state`/`handles`，但"何时挂载/卸载、何时 drain"由 kshell 日志策略决定（见 `kernel_rfs_logging_requirements_draft.md` D15）。 |

---

## 1. 起跑线：设备侧现状（事实，非设计）

### 1.1 控制器状态（`NVMe::ctrl_state_t`）

| 状态 | 对 FS 命令面的含义 |
|---|---|
| `UNINIT` | 未初始化。无 BAR / 无队列 / 无 gendisk 可用 → **只可看，不可挂**。 |
| `ENABLING` | 迁移中。挂载一律拒绝（迁移可能失败）。 |
| `READY` | 唯一允许挂载的状态；gendisk 的 limits 此时有效。 |
| `OFFLINING` / `SHUTTING_DOWN` | 迁移中，正在拆资源 → 拒绝一切 I/O 与挂载。 |
| `SHUTDOWN` | 已写 SHN，资源保留但设备已关 → 不可挂；已挂载卷置 `DEAD`。 |
| `FAULT` | 控制器故障 → 不可挂；已挂载卷置 `DEAD`。 |

访问方式（只读）：`NVMe_Controller::node_array[i].controller` + `get_state()`；
`node_array == nullptr` / `controllers_count == 0` 是合法的"没有控制器"。

### 1.2 块设备的两级视图（v2 修订）

```
NVMe_gendisk（一个 namespace，整盘坐标）
   ├── whole()                → block_device{start=0, nr=capacity}
   └── open_window(...)       → block_device{start, nr}   ← GPT 分区 = 一个窗口
```

- **枚举整盘**：`ctrl->get_ns_count()` → `ctrl->get_gendisk(j)`
  （**j 是 0-based 数组下标，不是 nsid**）；名字 `gendisk::name()` = `"nvme<ctrl>n<nsid>"`。
- **枚举分区**：`kblk::gpt::parse(disk->whole(), t, st)`（`src/include/.../gpt.h`，
  kernel 侧只读解析器，已存在）→ `t.entries[i]` 给出 `[first_lba, last_lba]`。
  没有 GPT（`parse` 失败）就是"只有整盘窗口"。
- **窗口名字**：`block_device::name_` 必须指向**生命周期覆盖窗口使用者**的字符串
  （见 `block_device.hpp` 注释）→ 由卷槽自带 `char name[32]`（如 `"nvme2n1p1"`）。

RavenFS 的额外判据（对**窗口**而言）：

- `world_base_lba * lbs == 4096`（trimmed 驱动契约：盘面 FS_block 恒 4096B）；
- 分区窗口的 SB 从**窗口起点**算起（分区被 mkfs 过 → SB 在分区第 0 字节）；
- 整盘挂载时 SB 在整盘第 0 字节。两者在驱动眼里没有区别，都是"设备字节 0"。

### 1.3 指针 / 生命周期风险（设计必须兜住的事）

`nvme offline` 会删 SQ/CQ、释放 BAR；`gendisk` 与所有窗口随之失效。因此：

- 挂载时**在控制器上钉住**（`try_pin_fs()`）；有钉时 `offline/shutdown` 被驱动拒绝
  （`reason=fs_mounted`，已落地，见 `Docs/Drivers/NVMe/ctrl_lifecycle_draft.md` §3.4）；
- 每次 FS I/O 前复查 `ctrl->get_state() == READY`，不是就地把卷置 `DEAD` 并拒绝 I/O。

---

## 2. 分层（谁调谁）

```
┌───────────────────────────────────────────────────────────────┐
│ rfs_trimmed_kshell.cpp     kshell 命令面：分词 / 动词分派 / 打印 │
│                           顶层命令 SAFE；写盘动词内部 confirm     │
├───────────────────────────────────────────────────────────────┤
│ rfs_trimmed_state          ★ 本命令的命令级全局状态（见 §4.0）    │
│   · 盘符表 volume_slot[26]                                      │
│   · 挂载/卸载、状态机与互锁                                      │
├───────────────────────────────────────────────────────────────┤
│ rfs_trimmed_handles        ★ 句柄表 handle_slot[1024]（所有盘符共用）│
│   · generation + slot 编码、stale 检测、open/close 记账           │
│   · 动词转发（entity 方法直接由命令层调用，句柄表只负责生命周期）   │
├───────────────────────────────────────────────────────────────┤
│ ravenfs_entity_t           裁剪版 FS 核心（平台中立，已存在）      │
│   open/read/write/pread/pwrite/truncate/punch_hole/lseek/sync    │
│   mkdir/close                                                    │
├───────────────────────────────────────────────────────────────┤
│ kfs_blkdev                  ★ blk::device 适配器（新写）          │
│   把 **一个 block_device 窗口**包成 init 方言的 blk::device       │
├───────────────────────────────────────────────────────────────┤
│ kblk::bio → NVMe            既有块层（不改）                      │
├───────────────────────────────────────────────────────────────┤
│ rfs_platform_kernel         ★ rfs 平台四钩子（新写）              │
│   dma_alloc/free（FPA + PHYACC）· log（printk）· time（CMOS+RTC） │
└───────────────────────────────────────────────────────────────┘
```

两条硬边界：

1. 命令层**不直接**碰 `blk::device` / `ravenfs_entity_t` 的内部；全部经状态层。
2. 状态层**不解析路径**：路径原样交给 `entity.open()`（它只认"卷内绝对路径"）。

---

## 3. 前置件（先于命令，可各自单独提交）

### P-A `ravenfs_module` 注入 kernel.elf

`src/init/ravenfs/CMakeLists.txt` 的 `ravenfs_module` 是平台中立 OBJECT 库，
当前只注入 init.elf / panic.elf。kernel 侧需要：

- 根 `CMakeLists.txt` 把 `$<TARGET_OBJECTS:ravenfs_module>` 加进 kernel.elf；
- **不加** `-DPRINT_OUT`，不引入 EFI 依赖；
- 平台 TU 不进该库（它属于各镜像），kernel 侧另写一份（P-B）。

> 风险点：库内若用了 `new/delete`，kernel 侧走 `out_surfaces.cpp` 的全局
> `operator new`（kpoolmemmgr）。需要一次"kernel 里跑通 mount+读写"的实测确认。

### P-B `rfs_platform_kernel.cpp`（4 个钩子）

| 钩子 | kernel 实现 |
|---|---|
| `platform_dma_alloc` | `FreePagesAllocator::alloc(size 向上取页, BUDDY_ALLOC_DEFAULT_FLAG, page_state_t::kernel_pinned, kurd)` → `PHYACC_VA(pa)`；返回前清零，`pa == INVALID_ALLOC_BASE` 视为失败 |
| `platform_dma_free` | `FreePagesAllocator::free(pa, size)`；无效值 no-op |
| `platform_log` | `klog::vprintkv2` → `printk`（不要直写串口） |
| `platform_time_now` | `cmos_rtc` 读墙钟 + 亚秒源；贴 `wall_clock_point_t` 契约（秒与纳秒同一次采样） |

纪律（与 init 版一致）：单线程、不重试、失败只表示"没拿到"、回滚归调用方。
**分配必须在可睡眠上下文**（kshell 线程 OK；中断上下文禁止）。

### P-C `kfs_blkdev`（`blk::device` over 一个 `kblk::block_device` 窗口）

```cpp
// 一个 kfs_blkdev = 一个 block_device 窗口（整盘或 GPT 分区均可）
class kfs_blkdev final : public blk::device {
    kblk::block_device win_;          // 值类型：{disk, start_lba, nr_lbas, name}
public:
    const char* name() const override;              // 窗口名（卷槽持有）
    uint32_t logical_block_size() const override;   // win_.disk()->get_limits().logical_block_size
    uint64_t block_count()       const override;    // win_.nr_lbas()
    uint32_t dma_alignment()     const override;    // limits.dma_alignment (NVMe=MPS)
    uint64_t max_transfer_bytes()const override;    // limits.max_hw_bytes
    bool flush_supported()       const override;    // limits.flush_supported
    bool discard_supported()     const override;    // limits.discard_supported
    result read (uint64_t lba, uint64_t count, uint64_t pa) override;   // lba 相对窗口
    result write(uint64_t lba, uint64_t count, uint64_t pa) override;
    result flush() override;
    result discard(uint64_t lba, uint64_t count) override;
    result write_zeroes(uint64_t lba, uint64_t count) override;
};
```

- 窗口的 `read/write` 已在块层做**坐标平移**（`lba + start_lba`），适配器只管转发；
- `kblk::pbuf_t{pa, count*lbs}` → 构造 `kblk::bio` → `wait()` → 映射状态；
  契约天然对齐：RavenFS 的 `pa` 本来就要求物理连续 + 对齐（平台 DMA scratch 分片）；
- 状态映射（`kblk::status` → `blk::status`）：`ok→ok`、`out_of_range→out_of_range`、
  `io_error→io_error(detail)`、`not_ready→not_ready`、`rejected→unsupported`、
  `no_resource→no_resource`、`bad_param→bad_param`、其余 `→internal`；
- `flush`：`bio(op::flush, 0, 0)`；`limits.flush_supported == false` → `unsupported`；
- **不改块层**：适配器只用 `gendisk` / `block_device` 的公开面。

### P-D 命令支持模块

建议形态（目录名待拍板，见 §14 P1）：

```
src/fs/rfs_kshell/              （实际目录；新目录已由 PM 代行批准）
  CMakeLists.txt                → OBJECT 库 rfs_kshell_module
  rfs_platform_kernel.cpp       P-B
  rfs_blkdev_kblk.{h,cpp}       P-C
  rfs_trimmed_state.{h,cpp}     §4 §7（卷表 / mount / umount）
  rfs_trimmed_handles.{h,cpp}   §5（1024 句柄表）
  rfs_trimmed_kshell.cpp        §6 命令面 + 帮助文本
```

注入点：`kshell_v2::register_builtin_commands()` 里加一行
`extern void register_rfs_trimmed_kshell_v2_commands();`（与 blk/mem 同法）。

**编译依赖**：GPT 分区窗口用 `kblk::gpt`（`src/block/gpt.h`）——它不在
`src/include/` 下（`blk` 命令是靠"引号包含先搜源文件目录"才 include 到的）。
新模块需要在自身 `CMakeLists.txt` 里显式
`target_include_directories(... PRIVATE ${CMAKE_SOURCE_DIR}/src/block)`，
不要复制一份解析器（GPT 只允许一份 CRC/端序实现）。

---

## 4. 命令级全局状态（不是"系统单例"）

### 4.0 归属（v2 明确）

- 这套表**属于 `rfs_trimmed` 这条命令**，是它的模块级全局状态（`static` 于命令模块）。
- 上限是**命令自己的**配额：**最多 26 个盘符、最多 1024 个句柄**，
  **所有盘符共用同一张句柄表**（不是每卷一张）。
- 盘符空间**按命令隔离**（D11）：`rfs_trimmed` 的 `A:` 与将来 `fat` 的 `A:` 是两个
  互不相干的命名空间，**不共享、不互斥**；主命令名就是作用域，一眼可分。
- 之所以不写成"系统单例"：将来 rfs 完全体、FAT 等要照同一公式上 kshell 时，
  每个命令有自己的盘符池 / 句柄表 / 状态机，**互不共享、互不影响**。
- 因此代码里叫 `rfs_trimmed_state`（或 `rfs_trimmed` 命名空间下的静态表），
  不引入全局 "fs registry" 之类的系统级对象。

### 4.1 盘符槽

```cpp
enum class vol_state : uint8_t { free = 0, mounted, dead };

struct volume_slot {
    vol_state  state;
    char       letter;              // 'A'..'Z'（free 时为 0）
    char       win_name[32];        // 窗口名，块层 name_ 指向它（生命周期=槽）
    char       disk_name[16];       // "nvme2n1"（整盘名，诊断口径）
    int32_t    part_index;          // -1 = 整盘；>0 = GPT 分区序号
    uint32_t   ctrl_idx;            // node_array 下标（仅诊断；不作为身份）
    uint16_t   pcie_seg; uint8_t bus, dev, func;   // BDF 快照（诊断/重挂对照）
    kblk::block_device win;         // ★ 挂载目标（值拷贝，含 start/nr/name 指针）
    uint64_t   capacity_lbas; uint32_t lbs;        // 几何快照（窗口单位）
    uint32_t   fs_version;          // SB 里的 version（v2.0 = 0）
    char       label[49];           // SB label（probe 读出，展示用）
    char       uuid[37];            // SB uuid 文本（展示用；机器数据不入代码）
    kfs_blkdev*         dev;        // 适配器；placement new 到槽内存储
    ravenfs_entity_t*   fs;         // placement new 到槽内存储
    uint32_t   open_handles;        // 该卷当前打开的句柄数（umount 门禁）
    uint8_t    hold_owner;          // 0=无租约；1=kshell_log（有租约时 umount 拒绝）
};
```

**构造纪律**：`ravenfs_entity_t` / `kfs_blkdev` 都有虚函数或非平凡构造，
一律 **placement new 到槽内静态存储**（禁全局 C++ 构造，宪法 §3.4）；
卸载时显式析构并清零槽。槽数组只允许 POD 静态零初始化。

### 4.2 规则

1. 盘符池 `A:`–`Z:`（26 个，**命令级配额**）。`mount` 不给 `as` → 取**最小空闲字母**。
2. **同一窗口**不允许挂两次（按 `disk_name + start_lba + nr_lbas` 判定）→ `already_mounted`。
3. **同一整盘的不同分区允许分别挂载**（v2 修订）：判据是窗口**区间不重叠**；
   与已挂卷区间相交 → `window_overlap`（同一块盘两个写者 = 撕裂）。
   整盘窗口与任何分区窗口天然相交 → 整盘挂载时该盘所有分区都不可再挂，反之亦然。
4. 并发挂载上限 `kMaxMountedVolumes`（建议 4，见 §14 P5）：每卷常驻 ≈ 1 MiB
   DMA scratch + SB/位图窗 + 句柄表；26 个字母只是命名池，不是内存预算。
5. `umount` 有打开句柄 → 拒绝并列出句柄（`--force` 语义见 §14 P6）。
6. 卷处于 `dead`（控制器掉线）→ 只允许 `umount --force`（尽力 close + sync 失败容忍）。
7. **有租约的卷不允许卸载**（D13）：普通与 `--force` 都拒绝，reason `volume_held`，
   detail 带 owner 名（如 `owner=kshell_log`）。`--force` 不能覆盖外部租约——它只覆盖
   "本命令自己打开的句柄"。
8. 有租约的卷仍可正常读写；租约只挡"卸载"和"关闭被钉句柄"，不影响 `read/write/sync`。

### 4.3 为什么盘符不是身份

盘符是**会话命名**（给人用），不写盘、不持久化、重启即失效。
卷身份仍是 SB 里的 UUID；显示 UUID 只是便于人眼比对（机器专属真值归 `real_mechain_test`）。

### 4.4 按 UUID 挂载（v2.2 机制，D14）

```cpp
// 返回与 mount_volume 同构；成功时盘符/窗口名/几何都从实际命中窗口来。
mount_result mount_volume_by_uuid(const char* uuid_text, char letter = 0);
```

语义：

1. 枚举顺序与 `list` 完全一致（控制器序 → 命名空间序 → 整盘 / GPT 分区窗口）；
2. 每个候选**只读** probe SB（不写、不建目录），UUID 文本按规范格式比较 16 字节；
3. 命中后复用 `mount_volume()` 的完整挂载顺序（几何 → 重叠 → 字母 → 容量 → pin →
   entity 构造），**不另写一份挂载逻辑**；
4. 无命中 → `no_such_uuid`；多个命中 → 取枚举序第一个并在 detail 标 `first_of=N`
   （正常盘面不该出现，出现要能看见）；
5. 只读 probe 仍遵守 §7.2 的失败 reason（`probe_io` / `probe_magic` / `unsupported_lbs`）；
6. 消费者侧（kshell_log）在调用前先做配置层守卫：目标 UUID == panic 目标 → 不调用。

**为什么不是主命令**：它不是给人日常敲的动词，是给日志层用的机制入口；`mount <dev>`
仍是主路径，不增加 `mount --uuid` 语法（避免两套选择器）。S1 期保留一个**诊断动词**
`rfs_trimmed mount_uuid <uuid> [as X:]`，专门让 CI 在日志层上线前把这个机制测绿；
S2 冷却后可下架（下架不影响 `mount_volume_by_uuid` 的机制身份）。

---

## 5. 句柄模型（u64）

### 5.1 编码

```
handle = (generation << 10) | slot_index        // slot_index ∈ [0, 1024)
handle == 0                                     // 无效/保留
```

- `slot_index` 10 位 = **1024 个句柄上限**（命令级配额，所有盘符共用）；
- `generation`：槽被复用时 `+1`。旧数字再次使用 → `stale_handle`，**不会误伤新文件**；
- 对外就是一个十进制 u64（`rfs_trimmed stat 1025`）；
- 选择"索引 + 代次"而不是"纯自增 id + 红黑树"：查找 O(1)、无堆、无锁；
  代次解决 ABA。

### 5.2 槽定义

```cpp
struct handle_slot {
    uint32_t generation;
    bool     in_use;
    uint8_t  vol;               // volume_slot 下标（0..25）
    uint8_t  hold_owner;        // 0=无钉；1=kshell_log（close 拒绝）
    living_file_t file;         // ★ entity.open 的结果，原样保存
    char     path[192];         // 打开时的卷内绝对路径快照（诊断/回显）
};
```

要点：

1. **不复制 `living_file_t` 的语义**：它就是 `entity.open()` 的返回值（弱句柄
   `{fs, d_ino, err}`）；状态层只保存它并原样回传。`err != 0` 的句柄不会入表。
2. `path` 只用于显示/校验；动词时不参与定位（路径在 open 时已一次性解析）。
3. 一个 u64 句柄 = 一个 `(卷, inode)`；entity 本身已保证"同一 inode 只能一个打开句柄"
   （重复 open → `-RC_ERR_BUSY`），状态层不重复实现该规则。
4. 句柄**不带**别的动词状态：`lseek` 只调用 `entity.lseek()`，游标住在 entity 的
   文件表里（`file_t::cursor`），kshell 不另存副本（避免两份游标分叉）。
5. 句柄表 **1024 项、所有盘符共用**；满了 → `handle_table_full`，不扩容。
6. **被钉句柄**（`hold_owner != 0`）只有持有者能关：命令面 `close` 报 `handle_held`；
   `handles` 输出带 `hold=` 字段，便于人眼确认日志句柄在哪。

### 5.3 生命周期

```
open  → 若 slot 空闲: generation++ (从 1 起) → 入表 → 返回 handle
close → 若 hold_owner != 0: 拒绝（handle_held）；否则 entity.close(file) → 清槽 → 卷 open_handles--
umount(卷) → 有租约直接拒绝（volume_held，含 --force）；否则先拒有句柄；--force 逐个 close → 再析构 entity → unpin
控制器 DEAD → 句柄保留为"不可用"（动词一律报 dead_volume）；有租约时 umount --force 仍拒绝
```

- `handles_close_vol()` **跳过** `hold_owner != 0` 的槽，并计入 `failed_closes`；
  调用方（umount --force）遇到租约根本不会走到这里。
- 租约/钉的 owner 编号由 `rfs_trimmed` 定义（当前 `0=none`、`1=kshell_log`）；
  新消费者必须先在表里登记 owner，不允许直接写魔数。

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
| `list` | `rfs_trimmed list` | 控制器 → gendisk → 窗口（整盘 / 各 GPT 分区）全景：状态 / 名字 / lbs / 容量 / 可挂否 / 已挂盘符 | — | 否 |
| `vol` | `rfs_trimmed vol` | 已挂载卷表：盘符 / 窗口名 / 整盘名+分区 / label / uuid / 句柄数 / **租约 owner** | — | 否 |
| `mount` | `rfs_trimmed mount <dev> [as X:]` | 可挂闸门 → probe SB（只读）→ pin 控制器 → placement new entity | ✅（挂载会写 SB 时间戳） | **是** |
| `mount_uuid` | `rfs_trimmed mount_uuid <uuid> [as X:]` | 按 volume UUID 枚举窗口 → 命中后走 `mount` 同一顺序；无命中 `no_such_uuid`（S1 诊断动词，v2.2） | ✅ | **是** |
| `umount` | `rfs_trimmed umount <X:> [--force]` | close 门禁 → entity 析构（提交 + sync）→ unpin → 回收盘符 | ✅ | **是** |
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
| `handles` | `rfs_trimmed handles` | 句柄表快照（handle / 盘符 / 路径 / 卷 / **钉 owner**） | — | 否 |

`stat` 的 size 实现：`cur = lseek(h,0,cur)` → `size = lseek(h,0,end)` →
`lseek(h,cur,set)`（entity 没有 statfs/stat 接口，v0 用游标换算；**会短暂改动游标**，
失败要还原）。

### 6.3 设备选择器（v2 修订：窗口，不是整盘）

```
<dev> := <gendisk>            // 整盘窗口（RavenFS 占满整盘）
       | <gendisk>p<N>        // GPT 第 N 个分区窗口，N 从 1 起，与 GPT 项序号一致
```

- `<gendisk>` 就是 `gendisk::name()`（如 `nvme2n1`），必须**回查当前枚举**，
  不允许"名字看起来对"就挂；找不到 → `no_such_disk`。
- `pN`：先 `kblk::gpt::parse(disk->whole(), ...)`，再按 `entry.index == N` 找；
  没有 GPT / 没有该项 → `no_such_part`；GPT 头或项数组 CRC 坏 → `bad_gpt`。
- **只此一种格式**（D12）：不接受 `:N` 别名、不接受只给分区号（`p1`）；
  解析失败一律 `bad_device_spec`，不做模糊匹配。
- 窗口名由卷槽生成（`snprintf(slot.win_name, "%s%s%u", disk, "p", N)`），
  生命周期 = 槽，满足块层 `name_` 的指针约束。
- 预留（不做，见 §14 P9）：`<dev>@<lba>:<count>` 直接给原始窗口（无分区表时调试用）。

### 6.4 参数解析

- 数字：`token_to_uint64`（自动 dec/hex/bin），见 `shell/kshell_commands.h`。
- 盘符：单字母 + `:`，大小写不敏感输入、规范化为大写。
- 路径：以 `/` 开头的卷内绝对路径，原样交给 entity（**命令层不拼盘符**）。

### 6.5 缓冲区策略

- 一个模块级静态缓冲 `kIoBytes = 64 KiB`（BSS，不堆、不占栈）。
- 单次动词的 `len` 上限 = `kIoBytes`，超出报 `too_large`（提示分次）；
  这是**命令层策略**，不是 FS 上限。
- `read` 打印上限 `kDumpBytes = 4096`：每行 16 字节 hex + ASCII。
- `write` 不要求用户给内容：确定性图案足以验证"写入 ≠ 原始值"和回读一致性。

### 6.6 输出约定

- 全部走 `exec_log_slice::print`（不要 `printk` 直连），保持"一次命令 = 一个原子输出"，
  CI 直接读切片。
- 错误行要**自成一体**：动词 + 原因 + 关键参数，例：
  `[ERROR] rfs_trimmed mount: refused: nvme2n1p1: bad_gpt (header crc mismatch)`
- 成功行给可机读字段：
  `[INFO] rfs_trimmed open: handle=1025 vol=B win=nvme2n1p1 d_ino=7 path=/a.txt size=0`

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
| `bad_device_spec` | 选择器不是 `<gendisk>` 或 `<gendisk>p<N>`（不做模糊匹配）；或 `mount_uuid` 的字母参数非法 |
| `bad_uuid` | `mount_uuid` 的 UUID 文本不是规范 8-4-4-4-12 或为全零（v2.2） |
| `no_such_disk` | 选择器的整盘名在枚举里找不到 |
| `no_such_part` | 指定了 `pN`，但 GPT 里没有该项 |
| `bad_gpt` | GPT 头/项数组结构非法或 CRC 不匹配 |
| `ctrl_not_ready` | 控制器状态 != READY（附当前状态名） |
| `disk_not_ready` | limits 未填 / capacity == 0 / max_hw == 0 |
| `unsupported_lbs` | `world_base_lba * lbs != 4096` |
| `already_mounted` | 同一窗口已占盘符（附盘符） |
| `window_overlap` | 与已挂卷窗口区间相交（同盘整盘/分区冲突） |
| `letter_busy` | 显式 `as X:` 该字母已用 |
| `too_many_volumes` | 达到 `kMaxMountedVolumes` |
| `pin_failed` | `try_pin_fs()` 失败（控制器已不在 READY） |
| `probe_io` | 读窗口 SB 失败（附 `blk::status`） |
| `probe_magic` / `probe_version` | SB magic / version 不符（附读到的值） |
| `mount_rc_<NAME>` | entity 构造返回正数 `RC_ERR_*`，原名透传 |
| `no_such_uuid` | `mount_volume_by_uuid` 枚举完所有窗口都没有该 UUID（v2.2） |
| `volume_held` | 目标卷有外部租约（`hold_owner != 0`）；`umount` 普通/`--force` 都拒绝，detail 带 owner（v2.2） |

失败必须**零副作用**：不占盘符、不占句柄、不放着 pin、不留半构造对象（槽清零）。

### 7.3 动词失败 reason

| reason | 触发 |
|---|---|
| `bad_handle` | 句柄不是合法编码（0 / generation 0 / 参数解析失败） |
| `stale_handle` | 编码合法，但槽已释放或 generation 不匹配（槽复用后旧句柄） |
| `dead_volume` | 卷的控制器已非 READY（掉线）；动词不碰 FS/块对象，只允许 `umount --force` |
| `volume_gone` | 盘符不存在 / 未挂载（句柄所属卷已回收） |
| `bad_device_spec` | `<X:path>` 拼法非法（字母、`:`、路径首字符 `/` 任一不符） |
| `path_too_long` | `<X:path>` 拼法合法，但命令层路径缓冲只有 191 字节（不含 NUL） |
| `too_large` | 单次 I/O `len > kIoBytes`（64 KiB，BSS 静态缓冲） |
| `bad_len` | 长度/图案参数解析失败（`byte` 只收 1..255） |
| `bad_offset` | 偏移参数解析失败（或 `seek` 的 whence 不是 `set\|cur\|end`；当前词法器不接受负偏移） |
| `handle_table_full` | 1024 槽全占（不扩容；open 刚拿到的 entity 句柄会立刻 close） |
| `handles_open` | 普通 `umount` 时该卷仍有打开句柄；`detail = count=N`，命令层另行列前几个句柄 |
| `rc_<NAME>` | entity 返回负 `RC_ERR_*`，取符号名（复用 `rc_name`），如 `rc_BUSY` |
| `handle_held` | 句柄被外部钉住（`hold_owner != 0`），`close` 拒绝；detail 带 owner（v2.2） |

`stat` 的 size 不是 FS 提供的新接口：`cur = lseek(h,0,cur)` →
`size = lseek(h,0,end)` → `lseek(h,cur,set)` 还原游标；任一步失败打 `rc_<NAME>`，
游标尽力还原到进入时的位置（草案 §6.2 同款换算）。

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

1. `mount` 顺序：**先 `try_pin_fs()`，失败即拒挂**；成功后才 probe SB / 构造 entity；
   任何失败路径都要 `unpin_fs()`。
2. `umount` 顺序：close 全部句柄 → entity 析构（提交 + sync）→ **最后** `unpin_fs()`。
3. 卷处于 `dead`（控制器已被外部拆解）→ 只允许 `umount --force`；unpin 仍要执行
   （计数下溢只报错不改账，见驱动侧契约）。

命令层职责退化为**可读性**：`nvme offline` 被拒时打印
`refused: FS still mounted (pin=N); umount it first, nothing was torn down`。
`nvme list` 增加 `pin` 列，CI 直接断言计数。

**租约 ≠ pin（v2.2）**：两把锁在不同层，不能互相替代——

| | pin（`fs_pin_count`） | 租约（`hold_owner`） |
|---|---|---|
| 层 | 驱动 / 控制器 | 命令会话 / 卷表 |
| 挡什么 | `nvme offline` / `nvme shutdown` 拆除设备 | `rfs_trimmed umount`（含 `--force`） |
| 谁释放 | `umount` 最后一步 `unpin_fs()` | 持有者显式 `volume_release()` |

日志层的正确姿势：挂载成功后先 `volume_hold`，再开文件；关机收尾先 drain/commit，
**先 release 再 umount**；`nvme` 的拆除由 umount 内部的 unpin 自然放行。

驱动侧完整顺序（pin 侧二次读状态、拆除侧 CAS 后复查）见
`Docs/Drivers/NVMe/ctrl_lifecycle_draft.md` §3.4 —— 本文不重复，只引用。

---

## 9. 并发、锁与上下文

| 约束 | 说明 |
|---|---|
| 单线程 | 全部 FS 调用只在 kshell 线程；命令状态**无锁**。 |
| 可睡眠 | `bio::wait()` 会睡眠（调度器等待队列）→ 禁止在 IRQ / 持自旋锁 / IF=0 下调用。 |
| 中断 | 挂载与读写期间 IF 保持开启；不碰 `enable_interrupt_guard`。 |
| 堆 | entity 内部 `new/delete` + 平台 DMA 分配 → 必须可睡眠上下文。 |
| 扩展条件 | 若将来 kshell 多线程/多前端并发，本命令状态需整体加一把锁并写入 `Docs/LockDiscipline.md`（本批不做）。 |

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
| **TR-01** | `list` 必须如实反映控制器状态、gendisk 可用性、GPT 分区窗口（无 GPT 时说明）。 |
| **TR-02** | `mount` 必须依次过：控制器 READY → 窗口可解析 → gendisk 就绪 → lbs 契约 → 窗口不重叠 → 字母可用 → 容量上限 → pin。任一不过 → 具名 reason，零副作用。 |
| **TR-03** | `mount` 前 probe 只读读窗口 SB（magic/version/label/uuid），不写盘。 |
| **TR-04** | 盘符 `A:`–`Z:`（本命令 26 个配额），自动取最小空闲；`as X:` 可指定；`umount` 回收。 |
| **TR-05** | 同一窗口不允许两个挂载；同一整盘的不同分区允许同时挂载，但区间相交必须拒绝。 |
| **TR-06** | `open` 必须直接调用 `ravenfs_entity_t::open()`，句柄压缩为 u64（gen+slot）。 |
| **TR-07** | 句柄表 **1024 项、命令级、所有盘符共用**、无锁；槽复用必须换 generation，旧句柄报 `stale_handle`。 |
| **TR-08** | `read/write/pread/pwrite/seek/trunc/punch` 只准转调 entity 对应方法，不自造语义。 |
| **TR-09** | 任何写盘动词执行前必须 `confirm_subcommand()` 二次确认；拒绝时零写入。 |
| **TR-10** | `mount` 必须先 `try_pin_fs()` 成功才允许 probe/构造；任何失败路径必须 `unpin_fs()`；`umount` 最后一步才放钉。有钉时 `offline/shutdown` 必须被驱动拒绝。 |
| **TR-11** | 挂载卷的控制器掉线 → 卷置 `dead`，所有动词拒绝且不访问已释放资源。 |
| **TR-12** | 所有输出走 `exec_log_slice`；错误行含动词 + reason + 关键参数。 |
| **TR-13** | 不在 IRQ / 自旋锁 / IF=0 上下文调用 FS；命令状态无锁。 |
| **TR-14** | 单次 I/O ≤ `kIoBytes`（64 KiB，BSS 静态缓冲）；超出报 `too_large`。 |
| **TR-15** | 命令可被 kshell CI 无人工驱动（纯文本输入/输出，无交互式补全依赖）。 |
| **TR-16**（v2） | 状态表属于本命令：不引入系统级 FS registry；新 FS 命令自带独立表。 |
| **TR-17**（v2.2） | 提供 `mount_volume_by_uuid()`；按 UUID 找窗口/读 SB 只允许这一份实现，挂载顺序复用 `mount_volume()`。 |
| **TR-18**（v2.2） | 提供卷租约 `volume_hold/release` 与句柄钉 `handle_hold/release`；有租约的 `umount`（含 `--force`）必须拒绝，被钉句柄的 `close` 必须拒绝。 |
| **TR-19**（v2.2） | 租约/钉状态必须在 `vol` / `handles` 输出里可见（owner 名，不输出魔数）。 |

---

## 12. 验收

| # | 验收 | 判据 |
|---|---|---|
| A1 | 设备全景 | `list` 与 `nvme list`/`blk list/ gpt` 的控制器的状态、ns、容量、分区一致 |
| A2 | 不可挂场景 | 控制器 UNINIT / offline 后 `mount` → `ctrl_not_ready`，不 panic、不写盘 |
| A3 | 整盘挂载 | `mount nvme4n1` → 得到 `A:`；`vol` 显示 label/uuid/容量 |
| A4 | 分区挂载 | `mount nvme0n1p1`（blktest p2 之类）→ probe 失败报 `probe_magic`，不 panic；换真 RFS 分区 → 成功 |
| A5 | 同盘双分区 | 同一整盘的两个 RFS 分区各挂一个盘符；整盘再挂 → `window_overlap` |
| A6 | 重复挂载 | 同窗口再挂 → `already_mounted`；显式 `as A:` → `letter_busy` |
| A7 | open/句柄 | `open A:/t.txt` → u64 句柄；`stat` 显示 path/d_ino/size；`handles` 可见 |
| A8 | 写读一致 | `write <h> 8192 0x5A` → `seek <h> 0 set` → `read <h> 8192` 全 0x5A |
| A9 | 定位语义 | `pwrite <h> 4096 4096 0xA5` 后 `pread` 两段不同；游标不动 |
| A10 | 空洞 | `trunc <h> 16384` → `seek/read` 空洞读零；`punch` 后区间读零且 size 不变 |
| A11 | 卸载门禁 | 有打开句柄时 `umount` 拒绝并列出句柄；`close` 后可 `umount` |
| A12 | 重挂持久 | `write` → `close` → `sync` → `umount` → 重挂 → `open` → `read` 一致 |
| A13 | 生命周期互锁 | 有挂载时 `nvme offline 4` 被拒（`fs_mounted`）；`umount` 后 offline 成功 |
| A14 | 掉线语义 | 强制把控制器置非 READY（测试钩子/后续手段）→ 卷 `dead`，动词拒绝且无越界访问 |
| A15 | CI 可跑 | 上述用例写成 `dev_tools/kshell-ci` 命令清单，全绿 |
| A16 | 内存 | 挂 1 卷 / 挂 4 卷各一次 `meminfo`，增量与 §4.2 的预估同量级 |
| A17 | 按 UUID 挂载（v2.2） | `mount_volume_by_uuid` 命中唯一卷 → 得到盘符；无命中 → `no_such_uuid`；坏 SB → 对应 probe reason；全程只读探测 |
| A18 | 卷租约 / 句柄钉（v2.2） | 持租约后 `umount X:` 与 `umount X: --force` 均 `volume_held`；钉住句柄后 `close` → `handle_held`；release 后两者恢复 |
| A19 | 拒绝零副作用（v2.2） | 被租约拒绝的 umount 不关句柄、不动 entity、unpin 计数不变；`vol` / `nvme list` 前后一致 |

---

## 13. 里程碑

| 阶段 | 产出 | 退出条件 |
|---|---|---|
| **M0** | P-A + P-B：`ravenfs_module` 进 kernel.elf + 平台四钩子 | kernel.elf 可编译，`platform_*` 被引用不报缺符号 |
| **M1** | P-C：`kfs_blkdev`（窗口版）+ 一个内部自测入口（读窗口 SB 打印 magic） | TCG 下整盘与分区两种窗口都能读出 `RAVENFS` |
| **M2** | 命令状态骨架 + `list`（含 GPT 分区）/ `vol` | A1/A2（只读部分） |
| **M3** | `mount` / `umount` + 窗口选择器 + probe + 盘符 + pin | A3/A4/A5/A6/A11/A13 |
| **M4** | 句柄表 + `open` / `close` / `handles` / `stat` | A7 |
| **M5** | `read` / `write` / `pread` / `pwrite` / `seek` | A8/A9 |
| **M6** | `trunc` / `punch` / `sync` / `mkdir` | A10/A12 |
| **M7** | CI 用例集（含分区/整盘/冲突场景） | A15 |
| **M8** | 掉线语义 + 内存实测 | A14/A16 |

> 每一跳独立可编译、可跑 TCG（宪法 §7.4）；M1 之前的"死代码"进 kernel.elf
> 必须至少被一条命令引用，否则拆到 M2 一起提交。

---

## 14. 待拍板

| # | 问题 | 建议 |
|---|---|---|
| **P1** | 代码目录：`src/fs/rfs_kshell/`？还是并入既有 `src/block/` 旁？ | 新目录 `src/fs/rfs_kshell/`；新目录需设计方批准（宪法 §2.1） |
| **P2** | `rfs_trimmed` 的 `module_code` | 先复用 `VFS=5`；若要独立 FS 码，请设计方编号后我再生成枚举 |
| **P3** | 分区选择器拼法 | **已定（D12）**：只用 `nvme2n1p1`；不接受 `:N` 别名、不接受只给分区号 |
| **P4** | `open` 的"不存在即创建"语义（entity 现状） | v0 保留并在帮助里写明；将来可拆 `open`（只开）/ `create`（建），需要 entity 先暴露只查不建的能力 |
| **P5** | 并发挂载上限 | 4（≈4 MiB scratch 常驻），不足再加；26 个字母只作命名池 |
| **P6** | `umount --force` 是否本批做 | 做，但仅用于 `dead` 卷与明确 `--force`；普通卸载仍拒绝有句柄的情况 |
| **P7** | `read` 的 hexdump 上限 | 4 KiB（再多就刷屏，CI 也不需要）；完整内容校验靠 `write`+比对而非打印 |
| **P8** | `rfs_trimmed` 是否加别名 `rfs` | 先不加：名字越短越容易被误当成稳定接口 |
| **P9** | 是否支持 `<dev>@<lba>:<count>` 原始窗口 | 暂不做；等真的遇到"无 GPT 但需要偏移"的盘再加 |
| **P10** | 未来 FAT/rfs-full 命令与 `rfs_trimmed` 的盘符空间是否共享 | **已定（D11）**：不共享，各自 26 个盘符独立；主命令名一眼可分 |

---

## 15. 风险

| # | 风险 | 处理 |
|---|---|---|
| R1 | `ravenfs_module` 在 kernel 上下文假设不成立（堆 / 时间 / 日志） | M0 先只做 mount + 读 SB，最小面验证；不一次接全命令 |
| R2 | `bio::wait()` 在 kshell 线程睡眠导致的时序问题 | 只允许 kshell 线程调用；CI 用魔法断点同步，天然串行 |
| R3 | 控制器掉线留下悬垂 gendisk/窗口 | TR-10/TR-11：驱动拒绝 offline；dead 卷一律拒绝 I/O |
| R4 | 1 MiB scratch × 多卷吃内存 | `kMaxMountedVolumes = 4`，`meminfo` 实测（A16） |
| R5 | `entity.open` 的创建语义被误当"只打开" | 帮助文本 + 确认门；P4 留拆分口 |
| R6 | 命令层与日志层之后互相污染 | S1 冻结后，日志层走独立 `rfs_log_backend`（v7 §3），**不复用命令层** |
| R7 | `RC_ERR_*` 与 KURD 两套编码混用 | 命令面文本化；KURD 失败只用于参数/注册错 |
| **R8**（v2） | 同盘多卷的窗口区间算错（LBA 单位不一致） | 窗口/分区/容量统一用 `logical_block_size` 单位；GPT 项本身是 LBA 单位，直接可用 |
| **R9**（v2） | 窗口 `name_` 悬垂（块层要求指针生命周期覆盖使用者） | 窗口名由**卷槽**持有（`char win_name[32]`），槽在卷卸载后清零前不释放 |
| **R10**（v2） | 多命令各自维护盘符池，未来误以为全局互斥 | 明确"命令名即作用域"（P10）；不建系统级 registry |

---

## 16. 与日志草案（v7.2）的衔接

- 本文件 = **S1**。S1 的门槛是 §12 的 A1–A19 全绿 + 冷却。
- 冻结后只把 `ravenfs_entity_t` 的调用子集收成 `rfs_log_backend`（open/append/sync/close）。
- **日志层复用本文件的 `state` / `handles`（D13/D15）**：日志卷占一个盘符、日志文件占一个
  句柄、两者挂租约/钉；但**不调用命令层的动词 handler、不依赖文本输出格式**。
  换言之：共享的是机制与表，不是 CLI 语义。
- 按 UUID 找卷走 `mount_volume_by_uuid()`（D14），日志层不复制枚举/probe。
- 本文件的 `kfs_blkdev` 与 `rfs_platform_kernel` 是两者共用的地基 —— 所以它们必须
  先于日志层稳定，这也正是"先脚手架后固化"的意义。

---

## 变更记录

| 日期 | 变更 |
|---|---|
| 2026-11-07 | v1 立文：定 `rfs_trimmed` 单顶层命令 + 动词分派；盘符 A–Z；u64 句柄（generation+slot）；盘符表/句柄表；四前置件；`nvme offline` 互锁；M0–M8 里程碑。 |
| 2026-11-07 | **v2 按设计方审核意见**：①取消"单例"措辞——26 盘符 / 1024 句柄是本**命令**的配额，所有盘符共用一张句柄表；状态归属命令，未来 FAT / rfs 完全体各自独立一套（D9/§4.0/TR-16/P10/R10）；②挂载目标从"gendisk 整盘"改为 **`block_device` 窗口**——支持整盘 RavenFS 与同盘多分区，新增 `pN` 选择器、GPT 枚举、窗口重叠拒绝（D10/§1.2/§4.2/§6.3/TR-05/§7.2/A4/A5/R8/R9）。 |
| 2026-11-07 | **v2.2 拍板 + 机制落地**：①`rfs_trimmed` 提供卷租约 `volume_hold/release` 与句柄钉 `handle_hold/release`；有租约的 `umount`（含 `--force`）报 `volume_held`，被钉句柄的 `close` 报 `handle_held`（D13）；②新增 `mount_volume_by_uuid()` 机制，并在 S1 期保留诊断动词 `rfs_trimmed mount_uuid <uuid> [as X:]`（D14）；③`vol` / `handles` 输出新增 `hold=` 字段（TR-19）；④新增验收 A17–A19 与执行计划 §4.5（V22-01–09）。 |
