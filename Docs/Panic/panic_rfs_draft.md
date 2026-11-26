# panic.elf 的 RavenFS（按 UUID 找卷 + 挂载；数据面只读，生命周期字段回写）

> 状态：draft — 2026-10-31 落地；TCG + KVM（panic.mvp=1）均已挂上同一个卷。
> 尚未过冷却，不升 spec。
> 代码：`src/panic/panic_rfs.cpp` / `src/include/panic/panic_rfs.h`；
> 平台钩子：`src/panic/rfs_platform_panic.cpp`；
> FS 核心：`src/init/ravenfs/*.cpp`（与 init.elf 同一份，一行不抄）。

---

## 1. 目标与边界

panic.elf 的全量内存转储要**落成一个 RavenFS 文件**，所以 panic 世界必须
自己认盘、自己挂卷。这一阶段只做"认得出、挂得上"：

- ✅ 目标卷身份：`/boot.cfg` 新键 → bbs v10 解包区 PA → panic 自己解析文本
- ✅ 找卷：遍历**裸 NVMe namespace**，首块 SB 三连判（magic/version/uuid）
- ✅ 挂载：`ravenfs_entity_t` 构造（SB → 几何 → 位图自检 → inode 数据面 → root inode）
- ❌ 还没做：写路径（dump 文件）、dump 落点策略、写多少/怎么切

边界原则沿用时间源与 NVMe 那两条：**能复用的一律复用，能降级的绝不 halt**。

---

## 2. 交接链（谁把 UUID 交给谁）

```
boot.cfg（仓库根，源形态，带注释）
  panic.dump.target_volume_uuid = 5c9c74b8-…      ← 36 字符文本
        │  initramfs_builder：去注释 + 按键字节序排序（不认识键名）
        ▼
initramfs 内 /boot.cfg（打包形态，纯文本）
        │  init Phase 2.5：按实际 size 解包到专属物理页
        ▼
bbs v10  boot_cfg_pa + boot_cfg_size   （0 = 未配置）
        │  panic.elf 用与 init/kernel 同一套 core 解析文本
        ▼
panic.dump.target_volume_uuid → utils/uuid::parse_text() → 16 字节
        ▼
panic_nvme 裸 NS 列表 → 首块 SB.uuid 比对 → 第一个命中的挂载
```

为什么**新开一个键**而不复用 `init.leave_with_log.target_partition_uuid`：
日志落盘与 panic 转储是两条独立链路，共用一个键会让"改一条"必然连坐另一条
（例如想把 panic 转储换到另一块盘，不该顺带改掉日志落点）。

为什么 bbs 交 **PA + size** 而不是二进制 UUID：三端统一从同一份清洗态文本
解析，bbs 不再承载任何已解析结果。解包区由 Phase 2.5 按实际文件大小动态
分配，bbs 只有一页（还要给纯物理视图和区间描述符留地方），放地址与长度即可。
文本解析口径只有 `boot_cfg_core + text_cfg` 一份，UUID 转 16 字节仍只走
`utils/uuid` 一份。

---

## 3. 找卷判据：裸 NS → 整盘卷 → GPT 分区卷 → 挂载成功

与 init.elf 的 `find_ravenfs_uuid` **走同一份实现**
（`src/init/ravenfs/rfs_volume.cpp`），只是不经过 `nvme::init_env`：

1. 候选来自 `panic_nvme::namespace_at` 的裸 `blk::device*`。
2. 每个裸 NS **先按整盘卷**探测：读 LBA0 起 4 KiB（512e 读 8 块，4Kn 读 1 块）
   当 `RavenSuperblock`，判 `magic[0] == RFS_SB_MAGIC_W0`、`version ==
   RAVENFS_VERSION`、`uuid[16]` 与 bbs 逐字节相等。
3. 不命中则解析 GPT（LBA1 头 + 项数组 CRC32），逐分区构造
   `blk::partition_device`，再按同一套三连判。
4. 命中即 `new ravenfs_entity_t(dev, &rc)`；`rc != 0` 只说明"这块盘自称是那个卷
   但结构坏了"，继续试下一个候选 —— 一个坏卷不该挡住后面的好卷。

512e 注意：NVMe 的 `dma_alignment`（MPS）通常是 4096，而 LBS 是 512。
GPT 头在设备 LBA1，只读 1 块 = 512B 会被驱动判 `bad_param`；`gpt::read_table`
把“头/项数组”的每次读都补齐到 `dma_alignment`，CRC 仍只覆盖实际字节。

为什么"挂载成功"才是最终判据：magic + uuid 只证明身份声明，几何 / 位图不变量 /
inode 数据面 / root inode 都得靠 mount 逐项验；能挂上才说明后面的写路径有可用的
盘上结构。

---

## 4. 平台钩子（panic 世界）

契约见 `src/include/init/ravenfs/rfs_platform.h`，四个函数：

| 钩子 | init.elf | panic.elf |
|---|---|---|
| `platform_dma_alloc` | `page_allocator_v2::free_ram_explore` + `PHYACC_VA`，mark=dma | `panic_pmem_alloc` + `vbase + pa`，mark=**panic_property** |
| `platform_dma_free` | `pages_set(free)` | `panic_pmem_free`（按 journal 还原改标前状态；转储后的卸载手续里归还 scratch） |
| `platform_log` | `init_printk` | `panic_log::printk`（前缀 `rfs: `） |
| `platform_time_now` | `init_time_now` | `panic_time_now`（RTC 锚点 + TSC/HPET，posix_s=0 表示无墙钟） |

状态标记的差别是有意的：init 的 DMA 页以后要还，panic 的页框账本标成
`panic_property`（与 `panic_nvme` 的 DMA 页同一口径）。panic 不再是"终态不回收"：
转储结束后的卸载手续会把 RavenFS 的 scratch 还给 `panic_pmem`（按 journal 还原到
分配前的状态），panic_property 上只剩 `panic_nvme` 自己的长期占用。

---

## 5. 内存与栈

- 卷对象 + RBTree 节点：panic 堆（128 MiB）。
- SB / GPT 共用探测缓冲：64 KiB（SB 只需 4 KiB；GPT 项数组按块流式读），
  一次分配扫完所有 NS；命中/不命中都只**拿指针读头部字段**，不把 4 KiB 的
  `RavenSuperblock` 拷到栈上。分区视图 16 个走 BSS + placement new，
  不占 panic 小栈。
- FS 的 DMA scratch：1 MiB（`rfs_io` 的阶梯回退 512K/256K/64K 仍在）+ 4K 页 + 8K 片。
- 全部来自 `panic_pmem`（物理连续 + 物理窗清零），失败只降级；**转储后的卸载手续
  会逐项归还**（`panic_pmem_free`），探测用的 64 KiB 缓冲在找卷结束时就已归还。

### 5.1 栈：跑在大业务栈上（512 KiB，上下有洞）

RavenFS 只在 `panic_stack_big_active()` 为真时运行 —— 见
`Docs/Panic/panic_postmortem_arch_draft.md` §4「两段式执行官」。这里只记"为什么它必须在大栈上"：

2026-10-31 第一次接 RFS 时 panic 只有 16 KiB 栈，TCG 直接三重故障。
QEMU 日志与反汇编对出来的账目：

| 项 | 字节 | 出处 |
|---|---|---|
| `panic_main` 自身帧 + 调用开销 | ~300 | 当时的单函数入口 |
| `panic_rfs::probe` 帧 | 4224 | 当时栈上有 `RavenSuperblock sb{}`（**已改成只拿指针**） |
| `rfs::mount::boot` 帧 | 4552 | `sub $0x11c8`：`RavenSuperblock tmp = sb`（4 KiB）+ 局部量 |
| `rfs::inode_read` 帧 | 8240 | `sub $0x2030`：`uint8_t piece[piece_bytes]`，piece_bytes = **8192** |
| 合计 | ≈17392 | 16 KiB 栈只剩 7232 → **超 1008 B** |

`rsp` 进 `inode_read` 时是 `0x3bc40`（栈顶 `0x3e000`，已用 9152），再
`sub $0x2030` → `0x39c10`，落在栈下 4 KiB guard 空洞里，第一条
`mov %rdi,-0x2018(%rbp)` 就 `#PF`（CR2=0x39c28）→ 栈不可用 → `#DF` → 三重故障。

最大的那一笔是 `inode_read` / `inode_write` 的 8 KiB 片缓冲（读一个 256B inode
要先整片读入 8 KiB）。`rfs_extent.cpp` 对 8 KiB 节点的规矩是
`new uint8_t[8192]`，`rfs_mount.cpp` 这两处留在栈上 —— 于是"16 KiB 小栈"被
一击打穿。现在业务阶段整体搬到 512 KiB 大栈（实测挂载路径高水位 14768 B），
不再靠调 `.stack` 常量兜底；共享核心里的 8 KiB 片缓冲是否挪堆，另立重构批次。

## 6. 时序（main.cpp）

```
[起始小栈 16 KiB]
  pmem 账本 → 128 MiB 堆 → MMU 重建 → 申请/映射大栈
[entry.asm 切栈]
[大业务栈 512 KiB]
  时间源 → NVMe（全部控制器/裸 NS）→ RavenFS（按 UUID 找卷 + 挂载）
        → 屏幕 → 遗言 → 全量转储 → **RavenFS 卸载手续** → halt
```

RavenFS 必须在 NVMe 之后（消费裸 NS 列表），也就自动满足"MMU 之后"（BAR 映射）
与"时间源之后"（inode 时间戳）。

---

## 7. 读写边界（2026-11-07 修订）

- **校验阶段只读**：`mount::boot` 的 SB 三连验 / 几何 / 位图流式自检 / inode 数据面 /
  root inode 全部只读。
- **挂载收据**：校验通过后写一次 Primary SB 的卷生命周期字段（`latest_mount_time`、
  `system_mount_counter`、必要时 `abnormal_shutdown_counts`）——这是"我来过"的记录，
  与 Linux ko 同口径；规则见 `trimmed_ravenfs_port_draft.md` §W7.7。
- **转储**：`open → truncate(0) → pwrite → close → sync`，与 init 同一套路径。
- **卸载手续**（`main` 在 dump 之后调用 `panic_rfs::shutdown()`）：entity 析构做
  兜底提交 + `sync`；`mount::shutdown` 写干净卸载收据（`latest_umount_time`，
  并把 `latest_syn_time` 对齐到同一时刻）→ 拆分配器 → `platform_dma_free` 把
  1 MiB scratch + 4K 页 + 8K 片 + 分配器窗口页还给 `panic_pmem`。
- 旧说法"panic 挂上之后从不析构、一个字节都不写"作废：panic-in-panic（向量桩）
  仍然直接 halt，但正常取证主线会走完卸载再 halt。

---

## 8. 验收（2026-10-31）

TCG（`panic.mvp=1`，`/tmp/opencode/tcg/prfs2/trace.serial`）：

```
rfs: finding 5c9c74b8-ee5b-4c6a-a14c-fcf07cd255fd among 3 raw namespace(s)
rfs: nvme0n1: bs=512  magic=0 version=0 uuid_match=0
rfs: nvme1n1: bs=512  magic=0 version=0 uuid_match=0
rfs: nvme2n1: bs=4096 magic=1 version=0 uuid_match=1
rfs: ravenfs: mounted dev=nvme2n1 lbs=4096 world_base_lba=1 total_blocks=8388607
              bitmap_start=8388351 bitmap_blocks=256 inode_base=2 inode_pieces=32
              inodes=1024 root_dentry=0
rfs: ravenfs: inode data plane mode=direct extents=1 pieces=32
rfs: ravenfs: root inode type=4 link_count=2 size=53
rfs: mounted nvme2n1 (uuid=5c9c74b8-… blocks=8388607 world_base_lba=1)
panic_rfs: mounted ns[2] version=0 blocks=8388607 world_base_lba=1 bs=4096
```

KVM（`/tmp/opencode/tcg/kvm_prfs/kvmtest.serial`）：同一卷、同一结论
（root inode size=55，卷内容与 TCG 镜像略有差异，属预期）。

回归：TCG 普通启动 `RESULT=KSHELL`（panic.mvp=0）；两轮 panic 全篇无
`PANIC-IN-PANIC` / `#PF` / `#GP`；`initramfs.img` 已恢复 `panic.mvp=0`。

---

## 9. 写路径与落点（2026-11-01 已落地）

### 9.1 落点：panic 现场 open 创建

在"boot 期预置占位文件"和"panic 现场创建"之间选了后者（理由见
`panic_postmortem_arch_draft.md` §5）：走 init sink 验证过的同一条
`open → truncate(0) → pwrite → close → sync` 路径；名字
`sparrowOS_full_mem_<14hex>.vmcore`（恰好 40B 内联名），撞旧文件换盐重试 8 次。

**不考虑分区表**这条从头贯彻：卷定位只比对裸 NVMe namespace 首块的
`RavenSuperblock.uuid`，`world_base_lba` 由 SB 自己给出（4Kn 整盘一个 FS）。

### 9.2 写路径（panic 世界）

| 环节 | 实现 | 说明 |
|---|---|---|
| 数据源 | 物理访问窗 `g_pa_window_vbase + pa` 直读 | 不额外拷贝；1 MiB 一片 |
| 落盘 | `ravenfs_entity_t::pwrite` | 内部经 DMA scratch 分片（挂载时 1 MiB 已就位），按设备 LBS 切 NVMe 命令 |
| 提交 | `close`（inode 唯一提交点）+ `sync`（位图 → fr → SB → flush） | 与 init 同一套语义 |
| 完成印章 | SPARROW note 最后写 | note 有效 = 完成；半形文件可判定 |
| 栈 | 大业务栈 512 KiB | 实测业务阶段高水位 14.7 KiB（挂载）+ 写路径再加 4.3 KiB 级帧 |

### 9.3 边界与未做

| 项 | 现状 | 说明 |
|---|---|---|
| 卷满 | 写到一半失败 → 留半形文件 | panic 世界不重试、不预计算空间；note 未写 = 不完整 |
| 长名 | 只支持 ≤40B 内联名 | 名字面分配端未移植；自动名恰好 40B |
| 多卷 | 只挂第一个命中 | 与 init 同口径；挂载失败继续试下一个候选 |
| 失败清理 | 不做 unlink | 盐化名字保证不覆盖旧转储 |
| 真机 | 未验 | BARE + 真实 NVMe 上跑一轮（KVM/TCG 都验过了） |

---

## 10. 2026-11-07 补丁：dma_free 接线 + 转储后卸载手续

设计方指出的三件事（原文要点）：① panic.elf 的 `platform_dma_free` 没接好；
② panic.elf 也要在转储后走卸载手续；③ trimmed FS 驱动必须维护卷生命周期字段
（`system_mount` 次数/时长、`latest_mount` / `latest_umount`，`latest_syn` 写最后
一次 `latest_umount`）。

落地：

| 项 | 改动 | 文件 |
|---|---|---|
| `platform_dma_free` | 新增 `panic_pmem_free(pa, pages)`：按 journal 还原改标前状态、把 journal 条目标成 freed（重复 free 是 no-op）；`platform_dma_free` 反算页数后转调 | `src/panic/panic_pmem.{h,cpp}` / `src/panic/rfs_platform_panic.cpp` |
| 探测缓冲 | `panic_rfs::probe()` 的 64 KiB 缓冲在找卷结束（命中/不命中）即归还 | `src/panic/panic_rfs.cpp` |
| 卸载手续 | `panic_dump::run()` 之后调用 `panic_rfs::shutdown()`：entity 提交 + sync → mount 写干净卸载收据 → DMA scratch 归还；串口打印归还页数 | `src/panic/main.cpp` / `src/panic/panic_rfs.cpp` |
| 卷生命周期 | `mount::write_lifecycle`（挂载/卸载各一次）+ `mount_start_s` | `src/init/ravenfs/rfs_mount.cpp` / `rfs_internal.h` |

TCG 验收（`RAVENFS_NS=.../ravenfs-data-rfsport.img`）：

```
rfs: fullmemdump: persisted name=sparrowOS_full_mem_ceba509230632c.vmcore size=8589395132 ...
panic_dump: rc=0 name=... bytes=8589393920 segs=16 ...
panic_rfs: unmounted (dma pages returned=260)
```

sbinfo（同一镜像，改前 `latest_* = never(0)`、`system_mount = 0 次`）：

```
latest_mount   : 2026-11-07 20:51:04 (1794055864)
latest_syn     : 2026-11-07 20:51:28 (1794055888)
latest_umount  : 2026-11-07 20:51:28 (1794055888)
abnormal_shutdown_counts: 0
system_mount   : 2 次 / 24 秒
state          : 干净卸载历史（latest_umount ≥ max(latest_mount, latest_syn)）
checks: 12 ok, 0 bad, 0 warn
```

`panic.dump=0` 的降级路径同样验过（`unmounted (dma pages returned=259)`，少 1 页 =
没有数据面读写时位图窗口页尚未惰性分配）。M1 挂载黑盒回归 `m1_ab` **11/11 PASS**。
