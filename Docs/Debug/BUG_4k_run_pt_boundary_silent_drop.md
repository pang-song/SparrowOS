# BUG 记录：4K run 跨 PT 边界 → kernel 页表尾块静默丢失 → TCG 启动冻结

> 状态：**已修复，TCG 启动验证通过（2026-10-26）**。§5 记录了接手时的现场核对
> 结果（含一处文档判断的更正），§6 是本次实际走过的验证与日志证据。
> 本文档此后降级为纯历史记录：机制链（§3）是这次 bug 的完整考古，
> 复现/取证方法（§1/§2）留作同类问题模板。
>
> 发现途径：init.elf 新 MMU 框架（mmu_root/mmu_partition）TCG 系统启动测试。

---

## 1. 症状与复现

TCG 启动（`./VMtest-nosudo.sh Debug --headless --timeout 840 --log <file> --scratch`，
工作目录 `/home/PS/PS_git/OS_pj_uefi`）：

- kernel.elf 跑过 `BSP online`（kinit.cpp:174），在 `ap_init_one_by_one()`
  （`APs_bringup` 打印起点）之前的 GS 复杂体初始化循环里 **#PF**：
  - 崩点 `src/arch/x86_64/boot/kinit.cpp:195`：
    `cx = (gs_complex_t*)(conjucnt_GSs.vbase() + i * GS_COMPLEX_STRIDE)`，
    读第 6 个 GS 复杂体的 `stacks_ptr`。
  - #PF 错误码 0（not-present），**CR2 = 0xffff800002c04968**，
    发生在 kernel 自建新根 CR3=0x30a000 上（老根 0x300000 已被
    `bfs_delete_old_pagetable` 回收）。
- `SPDB_FAULT_FREEZE`（`Sysdef_exception_entries.asm`，编译期默认开）把 #PF
  变成串口 `#WF#` + `cli;hlt` 死循环 → 整机冻结，串口永远打不出
  `APs_bringup:`（验收标准 1 永不满足）。QEMU 表现为 4 秒后全线 poll 空转。
- KVM（Release 模式）复现一致，与加速方式无关。

## 2. 取证（gdbstub 走表，对 CR3=0x30a000）

| 资产 | 期望 | 实际 |
|---|---|---|
| `conjucnt_GSs` v=0xffff800002be7000 p=0x2be7000 npg=30（跨 VA 0x2be7000..0x2c05000） | 全 30 页 | `PD[21]→PT(0x308000)` 的 `PTE[0x1e7..0x1ff]` 在位（头 25 页）；**`PD[22]=0` → 尾块 VA 0x2c00000..0x2c05000（5 页）整块缺失** —— 正是 CR2 所在 |
| `hpet_mmio` v=0xffff80003ed00000 p=0xfed00000 npg=1（起止均非 2MB 对齐） | 1 页 | 走表未见（访问到即再炸） |
| kernel 四段 / hdstacks / gop_framebuffer / phy_window | — | 全部正常（对照组） |

`assets_remap`（`src/arch/x86_64/boot/mem_init.cpp:275`）对 gs_complexes(npg=30)
和 hpet_mmio(npg=1) **都打印了成功** —— 漏建还报成功，这是错误面缺失的铁证。

## 3. 机制链（三环节，均已代码级核实）

### 3.1 分解器的 fallthrough 语义（有意设计，不改）

`src/utils/util.cpp`：`vm_interval_to_pages_info(seg_to_pages_info_pakage_t&, VM_DESC)`
（约 :288）与 `vm_interval::to_pages_info()`（:146，init 侧新框架用的同构实现）：

- `congruence_level_2mb` / `_1gb` 分支里，"没有完整大页中段"
  （`_2mb_begin >= _2mb_end` / `_1gb_end <= _1gb_begin`）时 if guard 不成立，
  `break` 在 if 内部 → **`[[fallthrough]]` 落到 `congruence_level_4kb` 分支，
  把整个区间打包成一个 4K 条目，而 `pkg.congruence_level` 字段仍是 1GB/2MB**。
- 因此 pkg 可以给出**横跨多个 PT（2MB）边界的单个 4K run**：
  - gs：2MB 级（v/p 同余 0x1e7000）、无 2MB 中段 → 单 run `{0x2be7000, 30 页}`，
    跨 0x2c00000 边界（头 25 页 + 尾 5 页）。
  - hpet：1GB 级（v/p 同余 0x3ed00000）、无大页中段 → 单 run `{0x3ed00000, 1 页}`。
- 这是**有意设计**（注释掉了 `[[fallthrough]]` 属性），消费端负责切块。

### 3.2 `enable_VMentry` 的 1GB/2MB 分支不切块

`src/memory/arch/x86_64/KspacMapMgr.cpp` `KspacePageTable::enable_VMentry`（:191）：

- `case congruence_level_4kb` 分支对 4K 条目有按 PT 边界切块的 while 循环（正确）；
- 但 `case congruence_level_1gb` 的 `_4KB_SIZE`（:241）和
  `case congruence_level_2mb` 的 `_4KB_SIZE`（:287）**直接整段调 setter，没有切块**。

### 3.3 setter/clear 前置条件从未强制 → 越界静默写飞

`src/memory/arch/x86_64/KspacMapMgr_pagediretct_operate.cpp`：

- `_4lv_pte_4KB_entries_set`（:90）：`for (i < count) pte_arr[pte_index + i] = ...`
  **没有 `pte_index + count <= 512` 检查**。`src/include/memory/AddresSpace.h:361`
  声明处注释明写 `//这里要求的是不能跨页目录边界`——前置条件存在但从未强制。
  跨 PT 时尾块被写到这张 PT 页的**物理邻页**上（可能属于别的页表），
  在正确的页表结构里不可见，却返回 success。
  gs 的 30 页 run 从 PTE[0x1e7] 起：写满 PTE[0x1ef]…[0x1ff]（25 页）后，
  尾 5 页写飞 → 就是 §2 的 `PD[22]=0`。
- `_4lv_pte_4KB_entries_clear`（:458）：同病，`ksetmem_64(&pt_arr[pte_index], 0,
  sizeof(...) * count)` 跨边界会**清飞**物理邻页上的页表项。
- `disable_VMentry` 的 1GB/2MB 分支 `_4KB_SIZE` 同样直接调 clear 不切块
  （其 4kb 分支是逐页清的）。

### 3.4 为什么 init 侧新框架免疫

`src/init/kernel_mmu.cpp` 的 `mmu_partition::map` 对 pkg 的每个条目是
**逐叶调用** `leaf_place(...)`（`for j < seg.num_of_pages`，每次一页），
不存在批量越界问题——同一份分解器，只有 kernel 侧的批量 setter 中招。

## 4. 修复方向（已拍板）

1. `enable_VMentry` / `disable_VMentry` 的 1GB/2MB 分支：4K 条目按 PT（2MB）
   边界切块后再调 setter/clear（与既有 4kb 分支同法；可提辅助 lambda 统一）。
2. `_4lv_pte_4KB_entries_set` / `_4lv_pte_4KB_entries_clear`：加上
   `pte_index + count > 512` 硬校验，违约返回 fail KURD —— 越界必须响亮失败，
   永远不允许静默写飞。
3. **分解器（util.cpp）的 fallthrough 语义不要动。**
4. KURD 纪律：复用既有 reason 码，**不得新增/编排模块错误树枚举**。

## 5. 工作树现场核对（接手 session 的复核结果）

被中断的 subagent 把修复写进工作树后，新 session 逐条核对 §4 的四个方向：

| 文件 | 核对结果 |
|---|---|
| `src/memory/arch/x86_64/KspacMapMgr.cpp` | ✅ `enable_VMentry` 提了 `set_4k_run` 切块 lambda（1GB/2MB/4KB 三分支统一），`disable_VMentry` 提了 `clear_4k_run`（1GB/2MB 两分支接入，4KB 分支本来就是逐页清），注释完整 |
| `src/memory/arch/x86_64/KspacMapMgr_pagediretct_operate.cpp` | ✅ `_4lv_pte_4KB_entries_set` 补了 `pte_index+count>512` 硬校验 + 4K 对齐校验。**更正本文件旧版判断**：`_4lv_pte_4KB_entries_clear` 在 HEAD 里就已经带同款两项校验（`git show HEAD:...` 可证），并不缺 —— 所以 §4 第 2 条的 clear 侧一直是合规的，本次无需再加。这也解释了 §3.3 里 clear 静默清飞的推论只是「如果越界则」的假设：实际 clear 从来不会越界，只是 caller 侧没切块时会直接拿到 FAIL（现在 caller 切块了，所以两者自洽） |
| `REASON_CODE_COUNT_AND_BASEINDEX_OUT_OF_RANGE` / `REASON_CODE_BASE_NOT_ALIGNED` | ✅ 都是 `MEMMODULE_LOCATIONS::KSPACE_MAPPER_EVENTS::COMMON_FAIL_REASONS` 里的**既有公共码**（`AddresSpace.h:101/102`，clear 侧早已在用），未新增/编排任何错误树枚举，符合 §4 第 4 条 |
| `make kernel.elf -j2` | ✅ 编译通过 |
| TCG 启动验证 | ✅ 见 §6（本次补做） |
| `initramfs.img` | ✅ 本次重打（`make initramfs kernel_resources`） |

**另一处现场更正**：subagent 当时「验证虚拟机疑似卡死」并非死机。本 bug 修好后
串口日志会停在 `[AP wake]` 之后，这是**预期静默**，原因有两层：
①`create_first_kthread` 之后 runtime `printk` 绑死 ring sink，不再上 UART（`[AP wake]`
是最后一批 `init_printk`）；
②`boot_cfg.kshell.frontend = 1`（SCREEN 尚未落地）→ 前端选择链降级
`SCREEN → CI_MAGICBP`，stock QEMU 没有魔法断点能力 → 再降 `NONE`，shell 不起，
`kthread_ymir` 落进 `while(true) kthread_sleep(1s)`。
所以判断「是否还活着」只看两件事：有没有 `#WF#`、有没有 `APs_bringup`；
串口里等 `kshell>` 是等不到的（要 §6.2 的 CI 路径才有）。

## 6. 验证（必须全过才算关单）

```bash
cd /home/PS/PS_git/OS_pj_uefi/kernel
make kernel.elf -j2
make initramfs kernel_resources      # 重打 kernel.elf 进 initramfs.img

cd /home/PS/PS_git/OS_pj_uefi
./VMtest-nosudo.sh Debug --headless --timeout 840 \
    --log /tmp/opencode/tcg/tailfix_<tag>.log --scratch
```

- **验收**：串口日志 grep 到 `APs_bringup`（如 `APs_bringup: N APs (ids 1..N)`、
  `APs_bringup: INIT IPI all-excluding-self`）。
- 旁证：日志 `Phase 3a: kernel.elf (transient) at 0x... size=<N>` 的 N 应等于
  `stat -c %s kernel.elf`（确认 guest 加载的是新内核）。
- 任何 `#WF#` 冻结 = 还有别的问题（见 §8 相邻疑点），把卡点日志留档。

> ⏱ **timeout 不要照抄 840**：本 bug 的判据全在 boot 的前 ~0.7s（guest 时间）里，
> 840s 只是「等一个永远不会到来的 `kshell>`」——SCREEN/CI 前端都不上串口（§6.1 的
> 注释）。要么用 60~120s 的短超时只看 `APs_bringup`，要么直接走 §6.2 的 CI 路径一次
> 拿到「真进了 kshell」的证据（主机时间 ~10s）。

### 6.1 本次实测记录（2026-10-26）

日志：`/tmp/opencode/tcg/tailfix_verify1.log`、`tailfix_verify2.log`（两次一致）。

| 验收项 | 结果 |
|---|---|
| 加载的内核是新内核 | ✅ `Phase 3a: done: kIMG(transient) 0x900000 size=11241848`；`stat -c %s kernel.elf` = 11241848（= 0xab8978） |
| 崩点是否越过 | ✅ `BSP online` → GS 复杂体初始化循环（原 #PF 处，`cx->stacks_ptr`）不再触发，顺序进到 `interrupt_log_ring online` → `APs_bringup` |
| 验收标志 | ✅ `APs_bringup: 5 APs (ids 1..5)`、`INIT IPI all-excluding-self`、`SIPI to APIC 1..5` |
| AP 是否真起来 | ✅ `[AP wake] AP1..AP5` 五条全部有有效到岗戳（`arrive_tsc != 0`，BSP 的 5s 兜底没被用上） |
| 冻结信号 | ✅ 全程 `#WF#` 计数 0，也没有 PANIC |
| guest 存活（排除「静默 = 死机」误判） | ✅ QEMU `-d int` 的 `VMresources/fault_log.txt` 里 `Servicing hardware INT=0x20`（定时器）持续增长到 3 万条以上；配合 §5 的 SCREEN 前端说明，串口停在 `[AP wake]` 属预期 |

> 注意：`VMtest-nosudo.sh` 单跑的 `classify()` 只认 `kshell>` / `PANIC`，
> 在 SCREEN 前端（`boot_cfg.kshell.frontend = 1`，且不接补丁 QEMU）下串口永远不会
> 出现 `kshell>`，因此超时退出时会打印 `结果: HANG` —— 这**不是**真 HANG，
> 判定要看上面那张表和 `#WF#` 计数。

### 6.2 「到底进没进 kshell」——魔法断点 CI 路径实测（2026-10-26）

`APs_bringup` 只证明 AP 起来了，不证明 shell 活着（前端 SCREEN 未落地 → 降级
CI_MAGICBP → stock QEMU 能力门再降 NONE，见 §5）。要坐实 shell，走
`Tools/kshell-ci`（配 `Tools/tcg-trace/patches/qemu-ioport80-magic-bp.patch` 的
patched QEMU，全部改副本，不碰人类工件）：

```sh
cd /home/PS/PS_git/OS_pj_uefi
printf 'help\napic\nexit\n' > /tmp/opencode/kshell-ci/cmds.txt
KSHELL_CI_WORK=/tmp/opencode/kshell-ci QEMU_BIN=~/PS_git/qemu/build/qemu-system-x86_64 \
  kernel/Tools/kshell-ci/run-ci.sh Debug &        # 起 VM（-s -S，gdb :1234）

KSHELL_CI_CMDS=/tmp/opencode/kshell-ci/cmds.txt KSHELL_CI_CONFIRM=no \
timeout 200 gdb -q -ex "set confirm off" -ex "target remote :1234" \
  -ex "add-symbol-file kernel/kernel.elf 0xFFFF800000000000" \
  -ex "source kernel/Tools/kshell-ci/kshell_ci_driver.py"
```

实测结果（`/tmp/opencode/kshell-ci/gdb.log`、`serial.log`）：

| 项 | 结果 |
|---|---|
| magic-bp STOP | ✅ 停在 `common_idle()`，即前端在 `get_line` 前写 `outb(0xDB,0x80)` 触发的整机 stop |
| `help` 回执 | ✅ `----- kshell run output (38 recs) -----`，38 条注册表（apic/cpuid/cr/dmap/hpet/kvread/vminfo/phymem/pmap/…） |
| `apic` 回执 | ✅ `APIC mode: x2APIC`、`APIC ID: 4`、`LVT Timer: 0x20` 等 10 条记录 |
| 串口 | ✅ 同样跑到 `APs_bringup` + `[AP wake] AP1..AP5`，`#WF#` 计数 0 |
| 用时 | ✅ 起 QEMU → kshell 出回执约 **10s 主机时间**（TCG），guest 时间 0.72s；后面挂住是收尾等待（见下） |

两个环境坑（本次踩到，记下来省下次）：

- patched QEMU 链接 `libnfs.so.16.2.0`，本机 libnfs 7.0.2 只提供 `libnfs.so.17`。
  不需要 root、不需要动系统库：私有目录软链 + `LD_LIBRARY_PATH` 即可
  （`ln -s /usr/lib/libnfs.so.17.0.2 /tmp/opencode/qemu-libs/libnfs.so.16.2.0`）。
  已验证 qemu 需要的 23 个 `nfs_*` 符号在 `.17` 里全部存在（NFS 后端本次也没用到）。
- gdb 驱动收尾：命令清单末尾的 `exit` 之后 guest 不会再写魔法断点，gdb 会挂在
  `continue` 上等 STOP —— 用 `timeout` 掐掉即可（日志里那条
  `Cannot execute this command while the target is running` 就是这个收尾竞态，
  与内核无关）。

## 7. 边界与纪律

- 只修本 bug：不动 util.cpp 的 fallthrough、不动 init 侧框架
  （src/init/**、src/include/init/**）、不动分解器。
- 修复处的中文注释要保留/补齐（机制：fallthrough 产出跨 PT 的 4K run /
  setter 前置条件 / 历史静默写飞坑）。
- 本地 git 操作 only，禁止 push。（提交时机：设计方在本次会话中明确「修复成功则
  git commit」，故本修复与本文档一起提交，只含这三个文件；工作树里在途的 init_v4
  一批改动不随本 commit 走。）

## 8. 相邻疑点（本次范围外，记录备查）

1. `enable_VMentry` 的 `congruence_level_2mb` 分支 sanity-fail 路径里有显式
   `GMlock.unlock()` 后 `return fail`，而函数顶部持有
   `spinlock_interrupt_about_guard l(GMlock)` —— RAII 会再 unlock 一次，
   疑似双重解锁（本次未触发，未修）。
2. UEFI 加载器加载 init.elf 期报 `AllocatePages failed: 14`（非阻断，bootloader
   侧老问题，与本 bug 无关）。
3. kernel 侧 `KspacePageTable` 的其它调用方（kpoolmemmgr_HCBv2、out_surfaces
   等）同样受益于本次切块修复，但未逐一审计其区间形态。
4. 同族的「前置条件未强制」还剩一处：`_4lv_pdpte_1GB_entries_set` /
   `_4lv_pdpte_1GB_entries_clear` 直接 `for (i < count) kspaceUPpdpt[pdpt_index+i]`，
   **没有** `pdpt_index + count <= 256*512` 校验（对照：`_4lv_pde_2MB_entries_set`
   有 `pde_index + count > 512` 检查）。只有把区间映射到内核高半区顶端才可能踩到，
   本 bug 未走这条路，记录备查。
