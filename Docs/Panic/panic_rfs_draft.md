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

- ✅ 目标卷身份：`/boot.cfg` 新键 → boot_cfg → bbs v9 二进制 16B
- ✅ 找卷：遍历**裸 NVMe namespace**，首块 SB 三连判（magic/version/uuid）
- ✅ 挂载：`ravenfs_entity_t` 构造（SB → 几何 → 位图自检 → inode 数据面 → root inode）
- ❌ 还没做：写路径（dump 文件）、dump 落点策略、写多少/怎么切

边界原则沿用时间源与 NVMe 那两条：**能复用的一律复用，能降级的绝不 halt**。

---

## 2. 交接链（谁把 UUID 交给谁）

```
initramfs_config.json
  "panic.dump.target_volume_uuid": "5c9c74b8-…"      ← 36 字符文本
        │  initramfs_builder（键名→id 用 boot/boot_cfg.h 的唯一注册表）
        ▼
/boot.cfg  (BOOT_CFG_KEY_PANIC_DUMP_TARGET_UUID = 12, type=STR)
        │  init_boot_cfg → g_init_boot_cfg.panic_dump_target_uuid[37]
        │  init Phase 4：utils/uuid::parse_text() → 16 字节
        ▼
bbs v9  panic_dump_volume_uuid[16]   （全零 = 未配置）
        │  panic.elf 读 bbs
        ▼
panic_nvme 裸 NS 列表 → 首块 SB.uuid 比对 → 第一个命中的挂载
```

为什么**新开一个键**而不复用 `init.leave_with_log.target_partition_uuid`：
日志落盘与 panic 转储是两条独立链路，共用一个键会让"改一条"必然连坐另一条
（例如想把 panic 转储换到另一块盘，不该顺带改掉日志落点）。

为什么 bbs 交**二进制**而不是 37 字节文本：bbs 只有一页（v9 之后
`pure_off=0x3b0`、`iv_off=0x5d8`，还要给纯物理视图和区间描述符留地方），
而且 panic 的取证路径不该再跑一遍文本解析——解析口径只留 `utils/uuid` 一份。

---

## 3. 找卷判据：裸 NS + SB 三连判 + 挂载成功

与 init.elf 的 `find_ravenfs_uuid` **同口径**，只是不经过 `nvme::init_env`：

1. 只用 `NVMe_controller` 直接吐出来的 `blk::device*`（`panic_nvme::namespace_at`），
   **不看分区表**（没有 GPT/MBR 解析，裸 NS 就是候选）。
2. 读 LBA0 起 4 KiB（512e 读 8 块，4Kn 读 1 块）当 `RavenSuperblock`。
3. 判 `magic[0] == RFS_SB_MAGIC_W0`、`version == RAVENFS_VERSION`、
   `uuid[16]` 与 bbs 逐字节相等。
4. 命中即 `new ravenfs_entity_t(dev, &rc)`；`rc != 0` 只说明"这块盘自称是那个卷
   但结构坏了"，继续试下一个候选 —— 一个坏卷不该挡住后面的好卷。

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
- SB 探测缓冲：64 KiB（覆盖 512B..64KiB 逻辑块），一次分配扫完所有 NS；
  命中/不命中都只**拿指针读头部字段**，不把 4 KiB 的 `RavenSuperblock` 拷到栈上。
- FS 的 DMA scratch：1 MiB（`rfs_io` 的阶梯回退 512K/256K/64K 仍在）。
- 全部来自 `panic_pmem`（物理连续 + 物理窗清零），失败只降级。

**栈：16 KiB → 64 KiB（`src/panic/panic.ld`）**。这不是"顺手调大"，是一次
真事故的修正，账目如下（2026-10-31 TCG panic.mvp=1）：

| 项 | 字节 | 出处 |
|---|---|---|
| `main` 自身帧 + 调用开销 | ~300 | `panic_main` |
| `panic_rfs::probe` 帧 | 4224 | 当时栈上有 `RavenSuperblock sb{}`（**已改成只拿指针**） |
| `rfs::mount::boot` 帧 | 4552 | `sub $0x11c8`：`RavenSuperblock tmp = sb`（4 KiB）+ 局部量 |
| `rfs::inode_read` 帧 | 8240 | `sub $0x2030`：`uint8_t piece[piece_bytes]`，piece_bytes = **8192** |
| 合计 | ≈17392 | 16 KiB 栈只剩 7232 → **超 1008 B** |

QEMU 日志与这个账对得上：`rsp` 进入 `inode_read` 时是 `0x3bc40`（栈顶 `0x3e000`，
已用 9152），再 `sub $0x2030` → `0x39c10`，落在栈下 4 KiB guard
(`0x39000..0x3a000`) 里，第一条 `mov %rdi,-0x2018(%rbp)` 就 `#PF`
（CR2=0x39c28）→ 栈已不可用 → `#DF` → 三重故障。

**最大的那一笔就是 `inode_read` / `inode_write` 的 8 KiB 片缓冲**：读一个 256B
inode 要先整片读入 8 KiB（32 个 inode 同片），片内再拷 256B。`rfs_extent.cpp`
对 8 KiB 节点的规矩是 `new uint8_t[8192]`（见该文件头），`rfs_mount.cpp` 这两处
留在栈上，于是 16 KiB 栈（MVP 期没有 FS 时定的）被一击打穿。

为什么修法是"抬栈"而不是"把这两处挪到堆"：

- 这份 FS 核心是 init.elf 的同一份源码，init 一直用 64 KiB 栈在跑它 —— panic 16 KiB
  从来就低于这份代码的实际预算，抬到 64 KiB 是**对齐既有的运行条件**，改的是
  panic 自己的链接脚本，不触碰已验证的 init 路径；
- 全链路不止这两处 8K 帧：`file_pread` 8504、`fr_allocator::load` 4392、
  `write_extent_domain` 4328 等一批 4–8 KiB 栈帧在写路径上还会叠加。逐个改堆
  是共享核心的重构（要连带重验 init 的 `leave_with_log`/fullmemdump），不该
  混在"panic 接 FS"这一跳里做；
- 实测高水位（涂栈 + 扫最低脏字节）：本阶段挂载路径 **18944 B**，64 KiB 留了
  ~46 KiB 余量；写路径上线前会用同一手法再量一次。

栈是 `NOLOAD`，从 16 KiB 到 64 KiB 不占文件体积，只改映射范围；guard 两条
ASSERT 仍成立。


---

## 6. 时序（main.cpp）

```
pmem 账本 → 16 MiB 堆 → MMU 重建 → 时间源 → NVMe（全部控制器/裸 NS）
        → RavenFS（按 bbs UUID 找卷 + 只读挂载） → 屏幕 → 遗言 → halt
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

## 9. 待做（下一阶段）

| 项 | 现状 | 说明 |
|---|---|---|
| dump 落点 | 未定 | 预置占位文件（boot 期 truncate）vs panic 现场创建文件；决定前不写盘 |
| 写路径 | 未做 | `entity.pwrite` 已可用；PRP staging 走 `dma_alloc`；注意 16 MiB 堆与 1 MiB scratch |
| 卷满 / 半写 | 未定 | 写到一半没空间时留半形文件还是先算空间；panic 世界不重试 |
| 长名 | 写路径只支持 ≤40B 内联名 | 名字面分配端未移植（`rfs_dentry.h` 已注明） |
| 多卷 | 只挂第一个命中 | 与 init 同口径 |
| 真机 | 未验 | BARE + 真实 NVMe 上跑一轮（KVM/TCG 都验过了） |
