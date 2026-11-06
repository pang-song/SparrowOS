# panic.elf 的 RavenFS（按 UUID 找卷 + 只读挂载）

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
| `platform_dma_free` | `pages_set(free)` | **空实现**（终态不回收） |
| `platform_log` | `init_printk` | `panic_log::printk`（前缀 `rfs: `） |
| `platform_time_now` | `init_time_now` | `panic_time_now`（RTC 锚点 + TSC/HPET，posix_s=0 表示无墙钟） |

状态标记的差别是有意的：init 的 DMA 页以后要还，panic 的页框账本一旦标成
`panic_property` 就不再被后续分配偷走（也不回收），与 `panic_nvme` 的 DMA 页同一口径。

---

## 5. 内存与栈

- 卷对象 + RBTree 节点：panic 堆（16 MiB）。
- SB / GPT 共用探测缓冲：64 KiB（SB 只需 4 KiB；GPT 项数组按块流式读），
  一次分配扫完所有 NS；命中/不命中都只**拿指针读头部字段**，不把 4 KiB 的
  `RavenSuperblock` 拷到栈上。分区视图 16 个走 BSS + placement new，
  不占 panic 小栈。
- FS 的 DMA scratch：1 MiB（`rfs_io` 的阶梯回退 512K/256K/64K 仍在）。
- 全部来自 `panic_pmem`（物理连续 + 物理窗清零），失败只降级。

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
  pmem 账本 → 16 MiB 堆 → MMU 重建 → 申请/映射大栈
[entry.asm 切栈]
[大业务栈 512 KiB]
  时间源 → NVMe（全部控制器/裸 NS）→ RavenFS（按 UUID 找卷 + 只读挂载）
        → 屏幕 → 遗言 → halt
```

RavenFS 必须在 NVMe 之后（消费裸 NS 列表），也就自动满足"MMU 之后"（BAR 映射）
与"时间源之后"（inode 时间戳）。

---

## 7. 只读性

`mount::boot` 全程只读。**真正会写盘的是 `~ravenfs_entity_t()` 里的 sync()**
（位图 → fr/SB → flush）——所以 panic 世界挂上之后**从不析构**，一路用到 halt：
取证路径不该在崩溃后的盘上留下新写入。`panic_rfs::shutdown()` 只服务宿主自测，
注释里写死了这条语义。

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
