# 首次实机全量内存转储取证记录 —— draft

> 状态：**draft / 一次性取证记录**（2026-10-29）
> 对象：`/mnt/huge_data/sparrowOS_full_mem_5d2c4b12a4ce4d.vmcore`（34,039,923,396 B）
> 触发方式：实机热重启 → 走完整启动链 → `init.elf` 在 `leave_with_log` 之后按
> `/boot.cfg` 的 `init.leave_with_log.dump_full_ram=1` 调 `fullmemdump()`，**非 panic**。
> 本文目的：把「第一轮误判为 Linux 转储 → 经点拨后验证为 SparrowOS 转储」的推理链原地留下，
> 并作为**实机启动链 + RavenFS 落盘闭环跑通**的书面证据。
> 结论分级：`[已证]` / `[待查]` / `[已否]`。本文不承诺长期稳定性，不改任何代码。

---

## 0. 一句话

这份 vmcore 外壳与内容都是 **SparrowOS 自己在实机上产出的**：`init.elf` 的
`fullmemdump()` 按纯物理视图切了 9 段、写成 SparrowOS 的 `.vmcore` 格式、经
RavenFS 落盘。之所以第一眼像「Linux 全量转储」，是因为**热重启不清 DRAM**，
载荷里约 30 GiB 是上一轮 Linux 的残留（内核镜像、cmdline、kworker、页缓存）。
`[已证]`

---

## 1. 第一轮误判：为什么会当成 Linux 转储

先验与「证据」都很像，且当时没有先去看 init 自己的日志：

| 观察 | 当时的解读 | 实际含义 |
|------|-----------|---------|
| PA `0x161efa000` 处整段是 `Linux version 7.2.10-1-vfio (linux-vfio@archlinux) … #2 SMP PREEMPT_DYNAMIC Fri, 23 Oct 2026` 且周围是内核二进制而非文本 | 宿主内核镜像常驻 | 上一轮 Linux 的 `vmlinuz` 解压后镜像没被覆盖 |
| PA `0x126952000` 处 `BOOT_IMAGE=/boot/vmlinuz-linux-vfio root=UUID=68e1fcfe-…` | 宿主内核 cmdline | 同上，`boot_params` 区残留 |
| PA `0x1010ae800` 处成串的 `kworker/1:0H` `ksoftirqd/1` `migration/0` `rcu_preempt` `cgroup.threads` `dm.capacity` | 活的 `task_struct` | 上一轮 Linux 的 task 名/内核对象 |
| 大量 `/home/PS/…`、opencode 会话文本（含本仓的 grep 命令行、旧 dump 的分析记录） | 宿主页缓存 | 上一轮 Linux 的 page cache |

**为什么会这样**：热重启（warm reboot）不会清 DRAM，固件 POST 也只覆盖很小一部分。
上一轮 Linux 的 `free -h` 是 `30Gi / used 7.9Gi / cache 23Gi`，合计约 31 GiB 脏页；
这份 dump 的载荷非零字节数是 **30.06 GiB / 31.7 GiB**（94.8%），数字对得上。`[已证]`

> 教训：**判「这是谁的内存」不能看载荷里有什么，要先看元数据（note + 生产者自己的日志）。**
> 热重启机器的内存永远带着上一个 OS 的尸体。

---

## 2. 反转证据：为什么确定是 SparrowOS 的转储

### 2.1 外壳是 SparrowOS 自己的格式，字段自洽 `[已证]`

```
ELF64 / ET_CORE / EM_X86_64 / e_phoff=0x40 / e_phnum=10 / 无 section 表
phdr[0] = PT_NOTE @0x270, filesz=0x54
phdr[1..9] = PT_LOAD，vaddr=paddr，p_offset 连续，末段 end == 文件长度
note: name="SPARROW\0" type=0x53504D44("SPMD"), descsz=64
desc: magic=SPWFMD01 ver=1
      flags=0x1  → complete=1 / verified=0 / regs=0
      total_bytes=34,039,923,396（== 文件长度，无截断）
      dram_top=0x881800000  segments=9  data_offset=0x2c4
```

`layout_xxh64` 记录 `486a91084ba4c548`，对 `[0, 0x270)`（ehdr + 10 个 phdr）重算**完全一致**，
说明程序头就是 init 当时写下去的那份字节。

### 2.2 init 自己把账本打在 dump 里，并且逐段对得上 `[已证]`

ring_log 缓冲区（PA `0x5DACA000`，2 MiB）里留着本次启动的日志：

```
[INIT] fullmemdump: begin name=sparrowOS_full_mem_5d2c4b12a4ce4d.vmcore keep=9 skip=15 data=32463 MiB top=0x881800000 phnum=10
[INIT] fullmemdump: seg[0] pa=0x0         len=0x9f000     type=os_reserved
[INIT] fullmemdump: seg[1] pa=0x9f000     len=0x1000      type=os_reserved
[INIT] fullmemdump: seg[2] pa=0xa0000     len=0x60000     type=os_reserved
[INIT] fullmemdump: seg[3] pa=0x100000    len=0x63e9b000  type=free
[INIT] fullmemdump: seg[4] pa=0x6489b000  len=0x2e24000   type=free
[INIT] fullmemdump: seg[5] pa=0x686bf000  len=0x5800000   type=acpi_nvs
[INIT] fullmemdump: seg[6] pa=0x6debf000  len=0x140000    type=acpi_reclaim
[INIT] fullmemdump: seg[7] pa=0x6dfff000  len=0x1000      type=free
[INIT] fullmemdump: seg[8] pa=0x101000000 len=0x780800000 type=free
```

与 9 个 `PT_LOAD` 的 `paddr/filesz` **逐字节对得上**（不是"大致相同"）。`keep=9 / skip=15`
等于 `Phase 4` 打出的 `phymem_segments=24`，即 24 段纯视图里丢掉 15 段非 RAM。

### 2.3 段表 = 这台机器的 EFI 内存图 `[已证]`

宿主 `/sys/firmware/memmap` 与本 dump 段边界一致（含 `0x9f000`、`0x63f9b000`、
`0x6489b000`、`0x686bf000` ACPI NVS、`0x6debf000` ACPI tables、`0x6dfff000` 的 4 KiB、
`0x101000000–0x8817fffff` 主区间），`dram_top=0x881800000` 就是本机实装 RAM 上界。

### 2.4 ACPI 表是真实固件内容 `[已证]`

`RSDP @0x6dffe000`（OEM ID `LENOVO`，RSDT `@0x6df2d000`，`length=220`）→ 解析出 **46 张表**
（FACP/APIC/DMAR/MCFG/HPET/LPIT/TPM2/MSDM/PHAT/BGRT + 29 张 SSDT + `UEFI`/`DTPR` 由 `INSYDE`）。
**每一张的表校验和都是 0**（随机损坏几乎不可能全部通过）；MADT 有 48 条 CPU 条目、
lapic base `0xfee00000`。`oem_table_id = "CB-01"`、`UEFI` 表 OEM ID `INSYDE` 且 table id `MTL`
—— 对得上本机（Lenovo 21LE / Meteor Lake）。

---

## 3. 三份映像的落位与逐字节核验 `[已证]`

全部地址取自 init 自己的账本日志，比对方式是 mmap + 按 `p_vaddr/p_paddr` 反推基址后逐字节 diff。

### 3.1 `initramfs.img`

```
[INIT] initramfs in-place: base=0x5c908000 size=0xfa9000     （原位锚定，未搬迁）
[INIT] Phase 3b: initramfs: p=0x5c908000 size=16420864
```

| 项 | 值 |
|----|----|
| PA | `0x5C908000` |
| 文件内偏移 | `0x5C9082C4`（1.446 GiB 处） |
| 比对 | **16,420,253 / 16,420,253 = 100.000%**（对仓库 `initramfs.img`，sha256 `a5af6ffb…`，与 `/boot/esp/initramfs.img` 同源） |

### 3.2 `init.elf`（正在运行的那个世界）

```
[INIT] ledger[0] text   va=0x200000000000 pa=0x5dd4a000 npages=48
[INIT] ledger[1] stack  va=0x200000049000 pa=0x5dcca000 npages=80
[INIT] ledger[2] rodata va=0x2000000ca000 pa=0x5deda000 npages=1a
[INIT] ledger[3] data   va=0x2000000e4000 pa=0x5df66000 npages=3
[INIT] ledger[4] bss    va=0x2000000e7000 pa=0x5d8b1000 npages=419
[INIT] ledger[5] init_main_window va=0x400000000000 pa=0x0 npages=0x881800
```

| 段 | PA | 文件内偏移 | 比对 |
|----|----|-----------|------|
| `.text` | `0x5DD4A000` | `0x5DD4A2C4` | **294,912 / 294,912 = 100%** |
| `.rodata` | `0x5DEDA000` | `0x5DEDA2C4` | **106,496 / 106,496 = 100%** |
| `.data` | `0x5DF66000` | — | 10,729 / 12,288 = 87.31%（运行时全局量被改写，预期） |
| `.bss` | `0x5D8B1000` | — | 非零（已被分配器/日志占用，预期） |
| stack | `0x5DCCA000` | — | 非零 1.0%（调用链已退出，栈几乎全空，预期） |

`init.elf` 与仓库/`/boot/esp` 同源（sha256 `d89f8728…`）。

### 3.3 `kernel.elf`（"溶解加载"后的落点）

```
[INIT] Phase 3a: kernel.elf (transient) at 0x8f4000 size=0xac2200      ← 整份 ELF 先落地
[INIT] Phase 3a: kIMG(transient) 0x8f4000 size=11280896 vaddr_top=0xffff800000e00000
[INIT] Phase 3a: kernel_code:   v=0xffff800000000000 p=0x1400000 sz=0x200000
[INIT] Phase 3a: kernel_data:   v=0xffff800000200000 p=0x1602000 sz=0x1000
[INIT] Phase 3a: kernel_rodata: v=0xffff800000201000 p=0x1604000 sz=0x5ff000
[INIT] Phase 3a: kernel_bss:    v=0xffff800000800000 p=0x2000000 sz=0x600000
```

| 对象 | PA | 文件内偏移 | 比对 |
|------|----|-----------|------|
| 瞬时文件映像（kIMG） | `0x008F4000` | `0x008F42C4` | 11,280,874 / 11,280,896（差 **22 B**，见下） |
| `kernel_code` | `0x01400000` | `0x014002C4` | **2,097,152 / 2,097,152 = 100%** |
| `kernel_data` | `0x01602000` | `0x016022C4` | **4,096 / 4,096 = 100%** |
| `kernel_rodata` | `0x01604000` | `0x016042C4` | **6,287,360 / 6,287,360 = 100%** |
| `kernel_bss` | `0x02000000` | `0x020002C4` | 纯占位（ELF 里 `filesz=0`），无文件内容可比 |

**那 22 B 差异不是损坏，而正是"溶解"的指纹**：加载器把 4 个 LOAD 的 `p_paddr`
改写成了真实物理落点（与上面日志的 `p=` 完全一致）：

```
phdr[4] 文件 paddr=0xffff800000000000 → 内存 0x01400000
phdr[5] 文件 paddr=0xffff800000200000 → 内存 0x01602000
phdr[6] 文件 paddr=0xffff800000201000 → 内存 0x01604000
phdr[7] 文件 paddr=0xffff800000800000 → 内存 0x02000000
```

即：高半区 vaddr 被拍平到低物理地址，`.bss` 只留 6 MiB 空场。这份 dump 是
"溶解加载"最直接的一次现场记录。

### 3.4 旁证：`ksymbols.bin`

```
[INIT] Phase 3b: symtable: p=0x2a00000 size=4502784
```

PA `0x02A00000` 与仓库 `ksymbols.bin`（4,502,784 B）**100% 全等**。

### 3.5 旁证：ring_log 与已提取的 init_log

```
[INIT] Phase 3b: ring_log: obj=0x5d8b9500(40) buff=0x5daca000(2097152)
[INIT] ravenfs sink: log persisted name=init_log_60d1fae1f750b51c.txt size=2097240 xxh64=a708449b4f83b3e8
```

- PA `0x5DACA000` 的 2 MiB 与 `/mnt/huge_data/init_log_60d1fae1f750b51c.txt` 的
  payload（88 B 头之后）一致率 **99.902%**，差异从 `+0x3980` 起 —— 是 sink 落盘之后
  才追加的 `fullmemdump: begin/seg/progress` 行，**预期行为**，不是坏块。
- 该 log 文件在宿主上重算 `xxh64` = `a708449b4f83b3e8`，与 init 当时打的值**一致**
  → 说明 **RavenFS 写盘 + 提取链路本身是可信的**。

> 合计约 40 MB 载荷有外部基准（16.4 MB initramfs + 6.3 MB kernel_rodata +
> 4.5 MB ksymbols + 2 MB ring + 2 MB kernel_code + …），**全部 100% 或可解释差异**。

---

## 4. 段表 → 文件偏移换算

第一个 PT_LOAD 的 `p_offset = 0x2c4`，且各段在文件里**连续无填充**，所以：

```
file_off(pa) = 0x2c4 + pa                     （pa 落在段内时成立）
```

| 段 | PA 范围 | 文件偏移范围 |
|----|---------|-------------|
| seg0 | `0x0 – 0x9f000` | `0x000002c4 – 0x0009f2c4` |
| seg1 | `0x9f000 – 0xa0000` | `0x0009f2c4 – 0x000a02c4` |
| seg2 | `0xa0000 – 0x100000` | `0x000a02c4 – 0x001002c4` |
| seg3 | `0x100000 – 0x63f9b000` | `0x001002c4 – 0x63f9b2c4` |
| seg4 | `0x6489b000 – 0x66dbf000` | `0x63f9b2c4 – 0x66dbf2c4` |
| seg5 | `0x686bf000 – 0x6debf000` | `0x66dbf2c4 – 0x6c5bf2c4` |
| seg6 | `0x6debf000 – 0x6dfff000` | `0x6c5bf2c4 – 0x6c6ff2c4` |
| seg7 | `0x6dfff000 – 0x6e000000` | `0x6c6ff2c4 – 0x6c7002c4` |
| seg8 | `0x101000000 – 0x881800000` | `0x6c7002c4 – 0x7ecf002c4` |

段间空洞（`0x63f9b000–0x6489b000`、`0x66dbf000–0x686bf000`、`0x6e000000–0x101000000`）
不落盘，文件里没有它们的位置。

---

## 5. 唯一未闭合项：`data_xxh64` 对不上 `[待查]`

```
note.desc: layout_xxh64 = 486a91084ba4c548   ← 重算一致
           data_xxh64   = aa4381c681bce500   ← 重算不一致
           flags        = 0x1（complete=1, verified=0, regs=0）
```

对 `[0x2c4, EOF)` 共 34,039,922,688 B 的载荷，**三种独立方式**算出同一个值
`54f6fdb56c7504cf`：

1. 自写的流式 XXH64（公开向量 `""/a/abc` 全过）；
2. `xxhsum -H1`；
3. 把 `src/init/ravenfs/rfs_dentry.cpp` 的 `xxh64_seed0 / xxh64_update / xxh64_digest`
   **原样抠出来**编译，按 fullmemdump 的 1 MiB 分段喂入。

`[已否]` 已排除的假设：

- 哈希实现有 bug —— 三种实现 + 公开向量一致，且 `layout_xxh64` 能对上；
- 文件被截断 / 段偏移错位 —— `total_bytes == 文件长度`，末段 end 正好落在 EOF；
- ELF 布局理解错 —— `layout` 前缀与 `pt_note/phdr` 都逐字节核对过；
- 提取工具把文件改坏 —— 同一轮写出的 `init_log` 在宿主上 `xxh64` 与 init 记录值一致；
- 转储内容整体是假数据 —— initramfs / kernel 四段 / ksymbols 全 100%。

`[待查]` 剩下的解释与线索：

- **`verified=0`**：`leave_with_log.cpp` 里 `pkt.flags = 0`，`FMD_VERIFY` 没开。
  所以「写完 + sync」成立（note 的 `complete` 位在 close+sync 之后才置位，
  实测确实是 `1`），但「落盘字节 == 当时 RAM」**从来没有被验证过**。
- **可疑时间点**：这次写盘期间 inode 171924 发生了数据面迁移，位置卡得很准：

  ```
  rfs_file: tail-blocked ino=171924 old_blocks=257 extra=256 got=146 size=1049284 -> extent
  rfs_file: direct->extent ino=171924 old_blocks=257 new_blocks=513 root=259648798 size=2097860
  ```

  `size=1049284` 恰好等于 `0x2c4 + 0x100000`，即「刚写完低 1 MiB、正要写 PA 0x100000」
  的那一刻。而 ELF 头 / phdr / note / 两个 digest **都在被迁移的头 1 MiB 里**。
- 但头 1 MiB 的 **块 0 已被排除**：`layout_xxh64` 覆盖 `[0,0x270)` 且一致；note 的
  `flags` 由 `0` 改写成 `1`、两个 digest 由 `0` 回填成非零，这些都是迁移**之后**的写，
  实测都落对了。所以嫌疑缩到「头 1 MiB 除块 0 之外的 255 个块」+「其余没有外部基准的载荷」。
- 低 1 MiB 本身**没有可校验锚点**：没有 `0x55AA` 的 VGA option ROM、没有 `_SM3_`、
  没有 `RSD PTR `（纯 UEFI + GOP 机器，ACPI/SMBIOS 都在 `0x6debf000` 那段里，
  而那段校验和全过）。所以这一段目前只能靠"看起来像不像 RAM"判断，不可证。

**下一步（按性价比排序）**：

1. note 增加 **per-segment digest 表**（9×8 B）：坏了能直接定位到第几段，
   而不是只能对 34 GB 二分；
2. `direct->extent` 迁移完成后**立刻回读前 1 MiB 与内存比对**（成本 1 MB），
   这是本次唯一有时间吻合的可疑路径；
3. 需要一次性定论时再开 `FMD_VERIFY`（代价：34 GB 全量回读，2× I/O）。

---

## 6. 复现（宿主侧，只读）

```sh
# 0) 结构
readelf -h  sparrowOS_full_mem_*.vmcore
readelf -lW sparrowOS_full_mem_*.vmcore | head -20
readelf -nW sparrowOS_full_mem_*.vmcore        # SPARROW note

# 1) layout digest（[0,0x270)）
head -c 624 sparrowOS_full_mem_*.vmcore | xxhsum -H1     # → 486a91084ba4c548

# 2) data digest（[0x2c4, EOF)）
tail -c +709 sparrowOS_full_mem_*.vmcore | xxhsum -H1    # → 54f6fdb56c7504cf（≠ note）

# 3) 取映像（以 initramfs 为例，pa=0x5c908000 → 文件偏移 0x5c9082c4）
dd if=sparrowOS_full_mem_*.vmcore of=/tmp/ramfs.bin bs=1M \
   iflag=skip_bytes,count_bytes skip=$((0x5c9082c4)) count=16420253
sha256sum /tmp/ramfs.bin     # 应等于 initramfs.img 的 a5af6ffba57c8da3…
```

---

## 7. 这次取证证明了什么

`[已证]`

1. **实机启动链可以把全量 RAM 写进 RavenFS**：`sink rc=0` → `fullmemdump` 9 段
   → `close`+`sync`（`complete=1`）→ 文件长度/段偏移完全自洽、无截断。
2. **init 的账本日志与产物可以互相印证**：dump 里的 `seg[]` 行 ↔ `PT_LOAD` ↔ EFI memmap
   三方一致；`initramfs`/`kernel`/`ksymbols` 的落位能从日志直接反推出文件偏移。
3. **"溶解加载"是可见的**：kernel.elf 的 4 个 LOAD 的 `p_paddr` 被改写成低物理地址，
   与 Phase 3a 的 `p=` 一一对应。
4. **产物在宿主侧可验证**：拿到外部基准的部分 100% 一致，说明落盘 + 提取不引入系统性失真。

未完成的自我证明只有一项：**整包 34 GB 的"落盘字节 == 当时 RAM"**至今没有任何一次
`verified=1` 背书（见 §5）。在这个前提下，"这份 vmcore 里的一切都能当证据"这句话
只能对**能对上外部基准的部分**成立，对纯 RAM 区段仍要打问号。

---

## 8. 边界 / 未做

- 本文只写事实与复现命令，**不含代码改动**；未跑 TCG（纯文档变更）。
- 提取步骤由设计方在宿主侧手动完成，本文不记录提取工具实现（`rfs_admin` 系列）。
- 载荷共 34 GB，有外部基准的仅约 40 MB；其余部分"看起来像 RAM"不构成证明。
- 文中地址/数值均可在本文 §6 的命令下复现；若二进制重新构建，账本地址会变，
  但 `fullmemdump: begin/seg[]` 日志与 `PT_LOAD` 一一对应的关系不变。
