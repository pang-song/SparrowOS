# `rfs_trimmed` 落地执行计划（M1 / M2）

> 状态：**draft / 执行基线**（2026-11-07）
> 上位设计：`kshell_rfs_trimmed_commands_draft.md`（v2.1，命令面契约）
> 本文只写**怎么推进、怎么验、谁来验**，不改上位设计的语义。
> 冲突时以 v2.1 草案为准；本文只补充"执行口径"。

---

## 0. 角色与团队隔离（硬纪律）

| 角色 | 职责 | 禁止 |
|---|---|---|
| **PM**（Raven/我） | 拆里程碑、派单、裁决、复核结论、提交 commit | 不在测试未跑前宣布通过 |
| **编码组** | 只写生产代码 + 必要注释 | 不写测试判定、不改测试脚本、不给自己判 PASS |
| **测试组** | 只写/跑 CI 用例、记录原始输出、判 PASS/FAIL | **不改生产代码**；发现 bug 只出报告 |
| **复核组** | 只读代码/文档，按契约挑问题 | 不边审边改 |

- 编码组与测试组必须是**不同的 subagent 会话**；测试组拿到的是 merge 前的树 + 已构建产物。
- 测试失败 → 测试组只交"用例编号 + 期望 + 实际 + 原始日志片段"；由编码组修，测试组复跑。
- PM 在每一轮结束后决定：接受 / 返工 / 缩小范围。

---

## 1. PM 先拍板的执行级决策（设计方可随时否决）

| # | 决策 | 理由 |
|---|---|---|
| E1 | 新目录 `src/fs/rfs_kshell/`，OBJECT 库 `rfs_kshell_module` | 与 `src/block/` 分离；FS 命令不复用块层命令模块。**新目录按宪法 §2.1 属设计方权限，此处为 PM 代行，设计方一句话可改。** |
| E2 | `module_code` 复用 `VFS=5` | 现表无独立 FS 码；不自造编号（宪法 §3.2）。 |
| E3 | `kMaxMountedVolumes = 4` | 4 卷 ≈ 4 MiB scratch；刚好支撑"M1 复杂挂载"与"第 5 个拒绝"用例。 |
| E4 | `umount --force` 本批做；`read` hexdump 上限 4 KiB；不加 `rfs` 别名；不支持 `@lba:count` | 沿用 v2.1 §14 的建议值。 |
| E5 | `open` 保留"不存在即创建"（entity 现状），帮助文本写明 | P4 拆分留到后续。 |
| E6 | 盘符/句柄表是 `rfs_kshell` 模块静态状态，**不加锁**（单线程 kshell） | v2.1 D9/§9。 |
| E7 | 新增测试盘 `rfs-multi.img`：4Kn GPT，p1–p4 为独立 RavenFS v2.0 卷，p5 非 RFS | 覆盖"同盘多分区"与"非 RFS 负例"；整盘 RFS 用现有 `rfs-kernel.img`。 |
| E8 | ~~kshell 线程私有栈 64 KiB（16 页）~~ **已撤回（2026-11-07，设计方否决）**；kshell 恢复默认 16 KiB，其余 kthread 不变 | 原判断把症状当根因：不是栈分配器少给页，而是 `rfs::inode_read`/`inode_write` 把 **8 KiB inode 片**（`uint8_t piece[piece_bytes]`）放在栈上，与 `mount::boot` 4.2 KiB、`fr_allocator::load` 4.2 KiB 叠加后耗尽 16 KiB。按设计方口径，块暂存一律走 `platform_dma_alloc`：`io::piece_`（8K）与 `io::page_`（4K）随挂载各分配一次，inode RMW 直接对设备 PA 读写；栈不再放大。`stack_alloc` 的账目实测正确：4 页可用 + 1 页 guard。 |

---

## 2. 测试夹具（fixture）

CI 设备表（`dev_tools/kshell-ci/run-ci.sh`）在本轮新增第 6 块盘：

| serial | 镜像 | 形态 | 用途 |
|---|---|---|---|
| `beefdead` | `efi_ci.img` | ESP | 引导 |
| `deadbeef` | `arch-root.qcow2` | Linux root | 复用 |
| `cafed00d` | `ravenfs-data.img` | 32GiB **整盘** RFS 4Kn | 不用于本命令（留给 init/panic） |
| `0xdead0004` | `blktest.img` | 4GiB GPT 512e；p1 swap / p2 预填 0x5A / p3 空 | 负例：非 RFS 分区、512e 几何 |
| `0xdead0005` | `rfs-kernel.img` | 8GiB **整盘** RFS v2.0 4Kn，label `kernel_log` | M1 整盘正例；M2 读写正例 |
| `0xdead0006` | `rfs-multi.img`（新） | GPT 4Kn；p1–p4 = 512MiB RFS v2.0；p5 = 128MiB 非 RFS | 同盘多分区、重叠、容量上限 |

`rfs-multi.img` 由 `~/PS_git/OS_pj_uefi/mk-rfs-multi-ns.sh` 生成（本仓外，同
`mk-rfs-kernel-ns.sh` 的归属）；raw 模板不被 guest 直写，CI 走 qcow2 overlay。

期望名字（供测试断言）：

```
nvme4n1        整盘 2097152 lbas（8GiB / 4096），label=kernel_log
nvme5n1p1..p4  各 131072 lbas（512MiB），label=rfs_p1..p4
nvme5n1p5      32768 lbas（128MiB），非 RFS（首 4K 全零）
```

> 实际容量以 fixture 脚本输出为准；测试脚本从 `list`/`vol` 读取后比对，不硬编码
> 除"分区数/标签/相对大小"之外的值。

---

## 3. 稳定输出契约（测试组据此做黑盒断言）

命令层只能输出以下**可机读字段**（顺序固定，允许前置 `[INFO]/[ERROR]`）：

```
[INFO] rfs_trimmed mount: ok letter=%c win=%s label=%s uuid=%s lbs=%u lbas=%llu
[INFO] rfs_trimmed mount_uuid: ok letter=%c win=%s label=%s uuid=%s lbs=%u lbas=%llu
[INFO] rfs_trimmed umount: ok letter=%c win=%s
[INFO] rfs_trimmed umount: open handle=%llu vol=%c path=%s
[INFO] rfs_trimmed umount: open ... (%u more)
[INFO] rfs_trimmed umount: force closed=%u failed=%u
[INFO] rfs_trimmed vol: %c win=%s label=%s uuid=%s handles=%u hold=%s state=%s
[INFO] rfs_trimmed open: ok handle=%llu vol=%c win=%s d_ino=%llu path=%s size=%lld
[INFO] rfs_trimmed close: ok handle=%llu
[INFO] rfs_trimmed handles: open=%u
[INFO] rfs_trimmed handles: handle=%llu vol=%c hold=%s path=%s
[INFO] rfs_trimmed stat: handle=%llu vol=%c path=%s d_ino=%llu size=%lld cursor=%lld state=%s
[INFO] rfs_trimmed read: ok handle=%llu bytes=%lld
[INFO] rfs_trimmed pread: ok handle=%llu bytes=%lld
[INFO] rfs_trimmed write: ok handle=%llu bytes=%lld
[INFO] rfs_trimmed pwrite: ok handle=%llu bytes=%lld
[INFO] rfs_trimmed seek: ok handle=%llu cursor=%lld
[INFO] rfs_trimmed trunc: ok handle=%llu size=%lld
[INFO] rfs_trimmed punch: ok handle=%llu off=%llu len=%llu
[INFO] rfs_trimmed mkdir: ok win=%s path=%s
[INFO] rfs_trimmed sync: ok win=%s
[INFO]   0x%08llx: <16 bytes hex> |<ASCII>|     ← read/pread 的续行，无 rfs_trimmed 前缀
[ERROR] rfs_trimmed <verb>: <selector-or-handle>: <reason>[ (<detail>)]
```

- `mount` 失败必须是**单行**，`%s` 为设备选择器原文，`reason` 取 v2.1 §7.2 的具名值。
- hexdump 是**续行**（最多 4096 B / 256 行），断言时必须把它和上一行 `read: ok` 视为同一命令块。
- `umount --force` 只有在真的关过句柄时才多打一行 `force closed/failed`。
- 零副作用断言靠"随后 `vol` / `nvme list` 的 pin 列不变"完成，不靠隐含行为。
- 所有输出走 `exec_log_slice::print`，一次命令 = 一个输出块。

---

## 4. 里程碑 M1 —— 挂载/卸载/独占/生命周期闸门

### 4.1 编码范围

必须交付：

1. `ravenfs_module` 注入 `kernel.elf`（`$<TARGET_OBJECTS:ravenfs_module>`）。
2. `rfs_platform_kernel.cpp`：4 钩子（FPA+PHYACC / `klog::vprintkv2`+`printk` / CMOS RTC 墙钟）。
3. `kfs_blkdev`：`blk::device` over **一个** `kblk::block_device` 窗口（整盘或分区）。
4. `rfs_trimmed_state`：26 盘符槽 + 4 卷上限 + 窗口重叠判定 + pin/unpin 配对。
5. 命令面：`list` / `vol` / `mount` / `umount [--force]`。
6. kshell 注册 + 帮助文本；`nvme` 生命周期互锁由已落地的 `fs_pin_count` 提供，命令层只打印拒绝原因。
7. `run-ci.sh` 接入第 6 块盘（serial `0xdead0006`，4Kn）。

**M1 明确不做**：句柄表、`open/close/read/write/...`（留给 M2，避免一个 commit 混两件事）。

### 4.2 M1 黑盒测试矩阵

一次启动内按顺序执行；每条都记录原始输出。`C` = 需确认（CI 回 `yes`）。

| ID | 前置 | 命令 | 期望 |
|---|---|---|---|
| M1-01 | 干净启动 | `rfs_trimmed list` | 含 `nvme4n1` 整盘；`nvme5n1p1..p5` 五项；`nvme3n1p1..p3`；无挂载标记 |
| M1-02 | 空 | `rfs_trimmed vol` | 空表（表头可有一行，不含 `win=`） |
| M1-03 | 空 | `rfs_trimmed mount nvme4n1` (C) | `ok letter=A win=nvme4n1 label=kernel_log lbs=4096 lbas=2097152` |
| M1-04 | M1-03 | `rfs_trimmed mount nvme4n1` (C) | `already_mounted`；`vol` 仍只有 A: |
| M1-05 | M1-03 | `rfs_trimmed umount A:` (C) + remount `as C:` (C) + `umount C:` (C) | 卸载 `ok`；重挂 `letter=C`；再卸载让 A/B/C 全部空闲 |
| M1-06 | M1-05（C: 仍占用时） | `rfs_trimmed mount nvme5n1p1 as C:` (C) | `letter_busy`；无状态变化 |
| M1-07 | M1-05 结束后（A/B/C 空闲） | `rfs_trimmed mount nvme5n1p1` (C) | `ok letter=A`（最小空闲字母） |
| M1-08 | M1-07 | `rfs_trimmed mount nvme5n1p2` / `p3` (C) | 分别 `ok`，字母 B、C；三个 `vol` 行 label 各不相同；控制器 5 `pin=3`（**每卷一钉**，不是每控制器一钉） |
| M1-09 | M1-08 | `rfs_trimmed mount nvme5n1p5` (C) | `probe_magic`；`vol` 仍 3 卷；下一合法挂载仍可用 A/B/C 中空位 |
| M1-10 | M1-08 | `rfs_trimmed mount nvme5n1p99` (C) | `no_such_part`；零副作用 |
| M1-11 | M1-08 | `rfs_trimmed mount nvme5n1` (C) | `window_overlap`（与已挂 p1..p3 相交）；**不得**变成 `probe_magic` |
| M1-12 | M1-03 之后（可另起一轮） | `rfs_trimmed mount nvme4n1p1` (C) | `bad_gpt`（整盘 RFS 无 GPT） |
| M1-13 | 空 | `mount` 非法选择器：`nvme5n1:1` / `p1` / `nvme5n1p0` / `nvme5n1px` / `nosuchdisk` | 前四个 `bad_device_spec`；最后一个 `no_such_disk`；全部零副作用 |
| M1-14 | M1-08（3 卷） | 再挂 `nvme4n1` = 第 4 卷 (C)，然后挂 `nvme5n1p4` (C) | 第 4 卷 `ok`；第 5 个 `too_many_volumes`；`vol` 恰 4 行 |
| M1-15 | 有 4 卷 | `nvme offline 4` (C) | `fs_mounted` + `pin=1`；`nvme list` 状态仍 `READY`；4 卷仍在 |
| M1-16 | M1-15 | 再执行一次合法只读/挂载动作（如 `vol`、`mount nvme5n1p5`） | 控制器未被破坏：`vol` 正常、`probe_magic` 正常返回（闸门拒绝零副作用） |
| M1-17 | M1-15 | `nvme shutdown 4` (C) | `fs_mounted`（reason 7）；状态仍 READY |
| M1-18 | 有卷 | `rfs_trimmed umount` 全部字母 (C) | 每个 `ok`；`vol` 空；`nvme list` 第 4 块盘 `pin=0` |
| M1-19 | M1-18 | `nvme offline 4` (C) | 成功（不再被拒）；`nvme list` 状态 `UNINIT` |
| M1-20 | M1-19 | `rfs_trimmed mount nvme4n1` (C) | `ctrl_not_ready`；零副作用 |
| M1-21 | M1-20 | `nvme online 4` (C) + `mount nvme4n1` (C) | 恢复 `READY` 后挂载成功 |
| M1-22 | 空 | `rfs_trimmed umount Z:` (C) | `volume_gone`；零副作用 |
| M1-23 | 挂 `nvme5n1p1` | `nvme offline 5` (C) | `fs_mounted`，pin=1，状态 READY |
| M1-24 | 空 | `nvme offline 5` (C)（无挂载对照） | 成功；随后 `nvme online 5` 恢复 |

补充（必测，放在 M1-08 后）：**同盘不同分区可并行挂载**已由 M1-08 覆盖；
**整盘与分区互斥**由 M1-11 覆盖（分区先挂 → 整盘被 `window_overlap` 拒）。

### 4.3 M1 退出条件

- `make kernel_resources` 零错误；`readelf -SW kernel.elf | grep .ltext` 为空。
- 测试组矩阵 **全部 PASS**，且至少重复一轮（同一命令清单）结果一致。
- `dev_tools/tcg-trace/tcg-trace.sh --timeout 120` 至少一次 `RESULT=KSHELL`。
- 复核组无 blocker（Major 必须修，Minor 记录到 M2 待办）。
- PM 复看 diff：无越界改动、无测试脚本混入生产代码、`run-ci.sh` 只新增盘。

### 4.4 M1 验收记录（2026-11-07）

| 项 | 结果 |
|---|---|
| 黑盒矩阵 | **31/31 PASS**，6 boots，wall 150s（`dev_tools/kshell-ci/cases/rfs_m1_blackbox.sh`） |
| 覆盖 | 枚举 / 整盘挂载 / 重复挂载 / 无 GPT / 盘符 busy / 同盘三分区 / 非 RFS / 不存在分区 / 整盘重叠 / 非法选择器 / 4 卷上限 / offline+shutdown 闸门 / 拒绝后仍可挂载 / offline 后 ctrl_not_ready / online 恢复 / shutdown 终态 |
| 零副作用 | 每个负例同时断言 `vol` 行数与 `nvme list` 的 `pin` 列不变 |
| TCG | `RESULT=KSHELL`（`--tag rfs-m1`） |
| 复核 | 无 blocker；已修 M-1（list 非 READY 不发 I/O）、M-2（rfs_volume 拆分）、m-1（双层 `[ERROR]`）、m-2（`bad_letter`）、m-3（GPT reason）、m-6（大小写 P） |
| 栈 | **事故与更正（2026-11-07）**：16 KiB 栈在 mount 链上触底，最初按 E8 把 kshell 临时加到 64 KiB；设计方指出应先查“哪个分配没做对”，并明确块暂存应走 `platform_dma_alloc` 而非 `new[]`/栈。复核结论：`stack_alloc(4)` 账目正确（4 页可用 + 1 页 guard，CR2 恰在 guard 末字节 = 真的用满 16 KiB）；真正错的是 `rfs::inode_read/inode_write` 的 8 KiB inode 片放在栈上。改为 `io::piece_`（DMA）后 E8 撤回，kshell 恢复 16 KiB。 |

### 4.5 v2.2 机制增量（mount_uuid / 租约 / 句柄钉）

| ID | 前置 | 命令/动作 | 期望 |
|---|---|---|---|
| V22-01 | 干净启动 | `rfs_trimmed mount_uuid <rfs-kernel 的 UUID>` (C) | `ok letter=A win=nvme4n1 label=kernel_log uuid=<同一 UUID>` |
| V22-02 | V22-01 | `rfs_trimmed vol` | 该行带 `hold=none` |
| V22-03 | V22-01 | 同 UUID 再挂 | `already_mounted`；零副作用 |
| V22-04 | 干净 | `mount_uuid 11111111-1111-4111-8111-111111111111` | `no_such_uuid` |
| V22-05 | 干净 | `mount_uuid not-a-uuid` | `bad_uuid`；不弹二次确认前就拒绝 |
| V22-06 | 已挂 | `mount_uuid <uuid> as Z:` | `letter=Z`（显式字母仍生效） |
| V22-07 | 持租约（由日志层/测试钩子置位） | `umount X:` 与 `umount X: --force` | 均 `volume_held (owner=kshell_log)`；`vol` / `pin` 不变 |
| V22-08 | 持租约 + 钉句柄 | `close <h>` | `handle_held (owner=kshell_log)`；句柄仍在 `handles` |
| V22-09 | release 后 | `umount X:` | `ok`；`vol` 少一行；`pin` 减 1 |

> V22-07/08 在日志层落地前没有 CLI 入口；本轮先随日志层 S2 的联调用例一起跑，
> 不阻塞 V22-01–06（机制本体已可编译 + TCG 冒烟）。

---

## 5. 里程碑 M2 —— 句柄与读写业务

### 5.1 编码范围

在 M1 的卷表之上增加：

- 句柄表：1024 项、**所有盘符共用**、`generation + slot` 编码、stale 检测。
- `open` / `close` / `handles` / `stat`。
- `read` / `pread` / `write` / `pwrite` / `seek` / `trunc` / `punch` / `mkdir` / `sync`。
- 64 KiB 静态 I/O 缓冲；`len > kIoBytes` → `too_large`。
- 卷 `dead` 语义（控制器已非 READY 时拒绝一切动词）；`umount --force` 清句柄。

### 5.2 M2 黑盒测试矩阵（复杂挂载 = 4 卷）

前置：挂 `nvme4n1`=A、`nvme5n1p1`=B、`nvme5n1p2`=C、`nvme5n1p3`=D（正好 4 卷）。

| ID | 命令/动作 | 期望 |
|---|---|---|
| M2-01 | `open A:/m2_a.txt`、`open B:/m2_b.txt`、`open C:/m2_c.txt` | 三个不同 handle；`handles` 3 行；`stat` 各自 path 正确 |
| M2-02 | 同一路径再 `open B:/m2_b.txt` | `rc_BUSY`（entity 规则）；不新增句柄 |
| M2-03 | `write hA 8192 0x5A`、`write hB 4096 0xA5` | 各返回写入字节数；两卷数据互不影响 |
| M2-04 | `seek hA 0 set` + `read hA 8192` | 读回 8192；hexdump 全 `5a`（前 4 KiB 足够断言） |
| M2-05 | `seek hB 0 set` + `read hB 4096` | 全 `a5`；且 A 的内容未变 |
| M2-06 | `pwrite hA 4096 4096 0x33`；`pread hA 0 4096` 与 `pread hA 4096 4096` | 第一段仍 `5a`，第二段 `33`；`stat` 游标未动 |
| M2-07 | `seek hA 0 end`；再 `write hA 4096 0xC3` | 末尾追加；`stat` size 增加 4096 |
| M2-08 | `read hA 65537`（>64 KiB） | `too_large`；游标不变 |
| M2-09 | `trunc hA 16384`；`seek hA 0 set` + `read hA 16384` | 读回 16384；尾部按语义为空洞/零 |
| M2-10 | `punch hA 4096 4096`；`seek hA 4096 set` + `read` 该区间 | 读零；size 不变 |
| M2-11 | `mkdir A:/m2dir`（两次） | 第一次 `ok`，第二次幂等 `ok` |
| M2-12 | `close hA` → `sync A:` | `ok`；`umount A:` 后重挂 `as A:`，`open A:/m2_a.txt` + `read` | 内容与 M2-06/07 后一致（持久化） |
| M2-13 | 有 4 卷且至少 3 句柄 | `nvme offline 4` / `shutdown 4` (C) | 均 `fs_mounted`；`nvme list` 状态 READY、pin=4（每卷两钉） |
| M2-14 | M2-13 之后 | 对 A/B/C 各做一次 `write` + `seek` + `read` | 全部成功且内容正确（**闸门拒绝后正常 IO 不被影响**） |
| M2-15 | 有打开句柄时 `umount B:` (C) | 拒绝，列出未关闭句柄；卷仍 mounted |
| M2-16 | `close` B 的句柄后 `umount B:` (C) | `ok`；`vol` 少一行；`nvme list` pin 减 1 |
| M2-17 | 重新挂 B 后 `umount B: --force`（无句柄） | `ok`（force 与普通卸载等价路径） |
| M2-18 | 打开句柄后直接 `umount --force` | `ok`；句柄全部失效（后续动词 `stale_handle`/`volume_gone`），pin 归零 |
| M2-19 | `open A:/m2_a.txt` 两次（第二次前先 close）后，用旧 handle 操作 | `stale_handle`，不得误伤新句柄 |
| M2-20 | `handles` 上限（可选压力） | 打开到 1024 后第 1025 个 → `handle_table_full`；close 后可复用 |

### 5.3 M2 退出条件

- M1 矩阵回归全 PASS（不得因 M2 改动退化）。
- M2 矩阵全 PASS；原始日志留档。
- 复核组重点检查：句柄 ABA、pin/unpin 配对、umount 与析构顺序、`dead` 卷越界访问、
  `kIoBytes` 边界、`RC_ERR_*` 与 reason 映射。
- `make kernel_resources` + `tcg-trace RESULT=KSHELL`。

### 5.4 M2 验收记录（2026-11-07）

| 项 | 结果 |
|---|---|
| 句柄/IO 矩阵 | **11/11 PASS**（`m2_io`：复杂 4 卷挂载、1024/1025/1026 三卷句柄共存、rc_BUSY、写读图案、pwrite/pread 游标、末尾追加、too_large、trunc/punch、mkdir/sync、handles_open、卸载重挂持久化） |
| 闸门矩阵 | **5/5 PASS**（`m2_gate`：offline/shutdown `fs_mounted`、拒绝后正常 IO、写 0x77 读回、close/重开持久化、`umount --force` 清句柄、旧 handle `stale_handle`、重挂数据仍在） |
| M1 回归 | **31/31 PASS**（M2 构建上重跑 M1 A–F 全组） |
| 栈复测（E8 撤回后） | kshell 恢复默认 16 KiB 后重跑全量：**47/47 PASS**，7 boots / 80 s，无 `#PF`。改前 static 最坏链 `mount_volume`+`mount::boot`+`inode_read` = 15.2 KiB（触 guard）；改后 `inode_read` **8 B**、`inode_write` **64 B**，可达最坏链 `mount_volume`+`mount::boot`+`fr_allocator::load` ≈ 3 KiB。4K/8K 块暂存全部归 `io`（`page_`/`piece_`，`platform_dma_alloc`，每卷一份），栈上不再有块缓冲；写路径仍有 4K 级 bounce（`rfs_file` 的 zero/direct/suffix），不在 mount 链上，16 KiB 有余量。 |
| DMA 化复测（2026-11-07） | `io::page_`(4K)/`io::piece_`(8K) 改 `platform_dma_alloc` 后：M2 **16/16 PASS**（`m2_io` 11 + `m2_gate` 5；按设计方要求本轮 M1 掠过）、宿主自测 `w2/w3/w4/w5/w6/w75` 全 PASS（ASan+UBSan）、`tcg-trace --tag rfs-dma` → `RESULT=KSHELL`。块缓冲归属纪律写在 `rfs_internal.h` 的 `io` 类注释。 |
| 卷生命周期回写（2026-11-07） | `mount::write_lifecycle`：挂载写 `latest_mount_time` + `system_mount_counter++`（必要时 `abnormal_shutdown_counts++`）；卸载写 `latest_umount_time`、`latest_syn_time` 对齐同刻、累计 `system_mount_time_accumulate`。规则/纪律见 `Docs/init_init/trimmed_ravenfs_port_draft.md` §W7.7。宿主 `selftest <fresh64MiB.img> life` 全 PASS；M1 挂载黑盒 `m1_ab` **11/11 PASS**（本轮只测 M1）；panic.elf TCG 全量转储 → 卸载 → `panic_rfs: unmounted (dma pages returned=260)`，sbinfo `system_mount=2 次/24 秒`、`0 warn`。 |
| TCG | `RESULT=KSHELL`（`--tag rfs-m2`；E8 撤回后 `--tag rfs-16k-r1/r2`） |
| 复核 | 无 blocker；已修 M-1（§3 输出契约补全）、M-2（矩阵 M2-10/12/13 修正）、m-1（handle 42 位别名）、m-2（代次回绕）、m-3（force closed/failed 行）、m-5（`path_too_long`）、m-9（草案结构同步） |
| 已知限制 | CI 邮箱 `OUT_MAX=16 KiB` 会截断 4 KiB hexdump（256 行）；断言以 `read: ok bytes=` + 可见前缀为准。`handle_table_full` 需 1024 个同时打开的不同文件，未纳入本轮（记录为可选压力）。 |

---

## 6. CI 执行口径（测试组必读）

```sh
cd ~/PS_git/OS_pj_uefi
# 0) 先杀干净旧 QEMU（否则 qcow2 写锁失败）
pgrep -af qemu-system | grep -v pgrep
# 1) 构建（g++ 路径）
make -C kernel kernel_resources
# 2) 起 CI VM（后台；patched QEMU + gdb 桩）
QEMU_BIN=~/PS_git/qemu/build/qemu-system-x86_64 kernel/dev_tools/kshell-ci/run-ci.sh Debug &
# 3) gdb 驱动（必须保持 stdin 打开；< /dev/null 会在首个 STOP 后 detach）
sleep 240 | KSHELL_CI_CMDS=<case-file> KSHELL_CI_CONFIRM=yes \
  gdb -q -ex "set confirm off" -ex "target remote :1234" \
      -ex "add-symbol-file kernel/kernel.elf 0xFFFF800000000000" \
      -ex "source kernel/dev_tools/kshell-ci/kshell_ci_driver.py" 2>&1 | tee <log>
```

- 一条命令 = 一行；`exit` 收尾；gdb 之后会挂在 `continue`，用 `timeout` 收。
- 需确认的命令由 driver 回 `KSHELL_CI_CONFIRM`；本轮统一 `yes`。
- 断言只读 gdb 打印的 `----- kshell run output (N recs) -----` 块与 `[LEVEL]` 行。
- 每个用例的**前置状态**必须在清单里显式建立（挂载/卸载/online），不依赖上一轮残留。
- 若某轮启动即 PANIC：先看 `RESULT`，按既有 AP 启动竞态处理（复跑），但必须记录。

---

## 7. 提交计划（PM 控制）

| 顺序 | commit 主题 | 内容 |
|---|---|---|
| 1 | docs/ravenfs: M1/M2 执行计划与测试夹具 | 本文 + 夹具说明 |
| 2 | build: ravenfs 核心注入 kernel.elf + kernel 平台钩子 | M0，可编译即可 |
| 3 | fs/rfs_kshell: rfs_trimmed M1（list/vol/mount/umount） | 代码 + 帮助 + run-ci 新盘 |
| 4 | 测试脚本：M1 黑盒矩阵 | 只含测试脚本/日志说明 |
| 5 | fs/rfs_kshell: rfs_trimmed M2（句柄 + 读写动词） | 代码 + 帮助 |
| 6 | 测试脚本：M2 黑盒矩阵 | 同上 |

- 每个 commit 单独可编译；测试失败不提交"通过"结论。
- 本文与代码同轮更新（输出契约变更必须同步 §3）。
