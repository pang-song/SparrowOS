# NVMe 控制器生命周期（offline / shutdown）设计草案

> **状态**：草案 / 状态机、offline、shutdown 第一跳已落地（其余回收项待补）
> **日期**：2026-11-07
> **范围**：kernel.elf 的 `NVMe_Controller` 生命周期；init.elf / panic.elf 共用驱动只记录跨映像契约
> **规范依据**：NVM Express Base Specification Rev 2.2 §3.5.1 / §3.6 / §3.6.1 / §3.6.3 / §3.7.2、Figure 41 / 42 / 85
> **相关代码**：`src/include/arch/x86_64/core_hardwares/NVMe/base.h`、`NVMe_surface.h`、`NVMe_init_and_shutdown.cpp`、`NVMe_init_thread.cpp`、`src/init/core_hardwares/nvme_controller.cpp`、`src/panic/panic_nvme.cpp`

---

## 0. 冻结的决策

| # | 决策 | 说明 |
|---|------|------|
| 1 | `ctrl_state_t` 增加 `CTRL_OFFLINING` / `CTRL_SHUTTING_DOWN` / `CTRL_SHUTDOWN` | 前两者是瞬态；`SHUTDOWN` 是 kernel.elf 内的终态；`FAULT` 保留但 kernel.elf 不建模 |
| 2 | `offline` **不写 SHN** | 关闸 → 排空 → 删队列 → Controller Reset（EN=0）→ 释放资源 → `UNINIT`；允许 kernel.elf 重新 `device_init` |
| 3 | `shutdown` 按 §3.6.1 标准策略 | 关闸 → 排空（5s 硬上限）→ 删 I/O SQ/CQ → `CC.SHN=01b` → 等 `SHST=10b && ST=0 && !CFS`；**不写 EN=0** |
| 4 | `shutdown` 的 SHN 完成等待按规范 | `max(RTD3E, 1s)`；不压到 5s |
| 5 | `shutdown` 保留主机资源 | 关机不关心内存泄漏；`CTRL_SHUTDOWN` 下 kernel.elf **不允许复活** |
| 6 | 跨映像允许并鼓励复活 | panic.elf 有自己的驱动与状态机，不受 kernel.elf `CTRL_SHUTDOWN` 约束 |
| 7 | panic.elf 复活失败即放弃 | 不做复杂重试；后续 bug 复现时再打印相关 MMIO 并分析初始化失败原因 |
| 8 | 所有外部 IO 只允许在 `CTRL_READY` 提交 | 提交路径必须在 `sq_lock` 临界区内复查，不能只做锁外 `state` 判断 |

---

## 1. 三层状态，不要混为一谈

| 层 | 状态 | 谁解释 |
|---|---|---|
| kernel.elf 软件状态 | `ctrl_state_t` | kernel.elf 驱动 |
| 硬件状态 | `CC.EN` / `CC.SHN` / `CSTS.RDY` / `CSTS.ST` / `CSTS.SHST` / `CSTS.CFS` | NVMe 规范 |
| 跨映像 | 硬件状态 + PCIe 拓扑 | init.elf / panic.elf 各自重建，不继承 kernel.elf 的软件状态 |

关键结论：

- kernel.elf 的 `CTRL_SHUTDOWN` 只是**本映像内的 latch**，不等于硬件不可复活；
- panic.elf 只认硬件寄存器，按 §3.6.1 的复活路径重新初始化；
- `offline` 结束于 `UNINIT`，硬件被 Controller Reset 到可重新 initial 的状态，kernel.elf 内允许 `device_init`。

---

## 2. kernel.elf 状态机

源文件：`Docs/Drivers/NVMe/ctrl_state_machine.mmd`（渲染图同名 `.png`）。
代码枚举：`NVMe::ctrl_state_t`（`base.h`），`CTRL_` 前缀。

```
UNINIT --device_init--> ENABLING --init ok--> READY --offline--> OFFLINING --reclaim done--> UNINIT
                          └--init fail--> UNINIT        \
                                                         --shutdown--> SHUTTING_DOWN --SHST/timeout/CFS--> SHUTDOWN
UNINIT --offline--> UNINIT
UNINIT --shutdown--> SHUTDOWN
SHUTDOWN --shutdown--> SHUTDOWN
```

| 当前状态 | 操作 | 目标状态 | 代码落点 |
|---|---|---|---|
| `UNINIT` | `device_init` | `ENABLING` → `READY` | `device_init` CAS + `second_stage_init` store READY |
| `UNINIT` | `offline` | `UNINIT` | 幂等 NOOP/OK |
| `UNINIT` | `shutdown` | `SHUTDOWN` | 软件 latch；硬件未由本映像 enable，无 SHN 可写 |
| `ENABLING` | 初始化失败 | `UNINIT` | `device_init` 回滚状态位（资源回收下一跳收口） |
| `READY` | `offline` | `OFFLINING` → `UNINIT` | 不写 SHN；允许再次 `device_init` |
| `READY` | `shutdown` | `SHUTTING_DOWN` → `SHUTDOWN` | 写 SHN，保留主机资源，kernel.elf 内禁止复活 |
| `OFFLINING` / `SHUTTING_DOWN` | 另一个 `offline`/`shutdown` | 拒绝 | `busy`（CAS 失败），避免并发拆除 |
| `SHUTDOWN` | `shutdown` | `SHUTDOWN` | 幂等自环 |
| `SHUTDOWN` | `device_init` / `offline` | 拒绝 | 终态 latch；**没有 offline 出边** |
| `FAULT` | — | — | kernel.elf 不建模（无入度/出度），枚举值留给 init.elf |

不变量：

- `READY` 时所有资源（admin/IO 队列、admin buffer、HMB、MSI-X、BAR 映射）均已就绪；
- `SHUTDOWN` 时硬件已按规范进入 shutdown complete，主机资源可以还在；
- 进入 `UNINIT` 前必须所有“可回收资源”已释放；
- `state` 只能经原子读写访问。

---

## 3. 外部 IO 闸门

### 3.1 原子状态

`NVMe_surface.h` 的 `state` 改为只经 `__atomic_*` 访问：

```cpp
static NVMe::ctrl_state_t load_state(const NVMe::ctrl_state_t* p) {
    return (NVMe::ctrl_state_t)__atomic_load_n((const uint8_t*)p, __ATOMIC_ACQUIRE);
}
static void store_state(NVMe::ctrl_state_t* p, NVMe::ctrl_state_t v) {
    __atomic_store_n((uint8_t*)p, (uint8_t)v, __ATOMIC_RELEASE);
}
```

迁移用 CAS（`READY → OFFLINING`）保证同一控制器只有一个拆除者。

### 3.2 提交类别：用 qid 区分，不引入 `submit_ctx_t`

| 入口 | 调用者 | 是否受 READY 闸门约束 |
|---|---|---|
| `try_cmd_submit(qid >= 1)` | 块层 `try_queue_one`（多线程外部 I/O） | **是** |
| `try_cmd_submit(0)` / `cmd_submit_and_process(0, …)` | `device_init`、`offline`/`shutdown` 内部的 Delete SQ/CQ / HMB / Set Features、kshell 诊断 | 否 |

外部检查必须在 `sq_lock` 内（锁外快检可能已经过时）：

```cpp
spinlock_interrupt_about_guard l(sq.sq_lock);
if (qid != 0 && NVMe::load_ctrl_state(&state) != NVMe::CTRL_READY)
    return false;
```

旧 BlockDevice 同步路径删除后，`cmd_submit_and_process` 只剩 Admin（qid 0）
调用者；它已在函数入口拒绝 `qid != 0`，防止将来有人拿同步接口绕过闸门。

### 3.3 关闸与封口

`offline`/`shutdown` 开头：

```cpp
if (!NVMe::cas_ctrl_state(&state, NVMe::CTRL_READY, NVMe::CTRL_OFFLINING)) {
    if (NVMe::load_ctrl_state(&state) == NVMe::CTRL_UNINIT) return noop_ok;
    return busy;                       // 并发拆除 / 终态
}

// 逐 SQ 拿一次锁：保证“已过快检、还没进临界区”的提交者，
// 之后一定能在锁内看到非 READY。
seal_submission();
```

从封口完成起，不再有新的外部命令进入 SQ。封口只复用 `sq_lock`，不新增锁序。

`aer_submit` 目前是死路径；将来启用时必须同样过闸门（它当前直接写 SQ，绕过 `try_cmd_submit`）。

### 3.4 FS 挂载钉住（`fs_pin_count`，2026-11-07）

外部还有一类使用者比 bio 活得更久：**已挂载的文件系统**。它在控制器上持有
namespace 的 `gendisk`，并会反复发 I/O；一旦 `offline`/`shutdown` 拆掉队列与
BAR，这个使用者立刻悬垂，且**无法在提交路径上拒绝**（它拿到的是块层对象，
不是命令）。所以在控制器上放一本引用计数账：

```cpp
uint32_t fs_pin_count;                       // 原子读写；只在 READY 时可 +1

bool try_pin_fs();                           // 挂载者：钉住
void unpin_fs();                             // 卸载者：放钉（下溢只报错，不改账）
uint32_t get_fs_pin_count() const;           // 诊断/闸门共用口径
```

**顺序（唯一正确写法，双方都按这个来）**：

```
pin 侧： 读 state == READY → fs_pin_count++ → 再读 state == READY？
                                         ├─ 是 → 钉住成功
                                         └─ 否 → fs_pin_count--，失败返回
拆除侧： fs_pin_count != 0 → 拒绝
        CAS(READY → OFFLINING/SHUTTING_DOWN)
        再查 fs_pin_count != 0 → 回滚状态 → 拒绝（此时新 pin 已不可能成功）
```

两侧夹逼保证：要么 pin 先成功、拆除方看得到计数；要么拆除先成功、pin 方第二读
看到非 READY 并回滚。中间不需要新锁，也不与 `sq_lock` 嵌套。

拒绝时的 KURD：`nvme offline` → `NVMe_events::Offline` + `reason=fs_mounted(1)`；
`nvme shutdown` → `NVMe_events::Shutdown` + `reason=fs_mounted(7)`。
**拒绝发生在 CAS 之前**，所以控制器状态与盘面都保持原样（零副作用）。

> 归属：计数只说「有人钉着」，不说是谁；谁钉的由挂载者（`rfs_trimmed` 的卷表）
> 负责。`nvme pin/unpin <idx>` 是诊断桩，与将来挂载共用同一本账，用于在 FS 层
> 落地前就能验证这条防呆链路。

---

## 4. 排空判据

`flying_slots` 只表示“主机槽位未被提交方 reap”，不是设备完成判据。需要三个计数器：

| 计数器 | +1 | -1 | 判据用途 |
|---|---|---|---|
| `device_inflight` | `try_cmd_submit` 成功 | `cq_interrupt_handler` 处理到该 CQE | 设备不再读 SQ/PRP、不再写 CQ |
| `host_inflight` | `try_cmd_submit` 成功 | `release_cmd` | 是否还有线程会摸 `sqs[]` |
| `bios_inflight` | `gendisk::submit` | `gendisk::wait` 完成 | 是否还有 `bio` 引用 `gendisk/NSs/prp_table` |

释放顺序：

1. `device_inflight == 0` → 可安全 Delete SQ/CQ、释放 ring；
2. `host_inflight == 0` → 可安全释放 `sqs[] / cqs[]`（含每 cid 等待位 `waiters[]`）；
3. `bios_inflight == 0` → 可安全 `delete[] gendisks / NSs / prp_table`。

超时后若 `host_inflight` 或 `bios_inflight` 不为 0：

- **不得释放** `sqs` / `gendisks`（等待者醒来会摸已释放内存）；
- `offline` 可以选择“标记 FAULT 并故意泄漏”，或先发布失败完成并唤醒等待者，再等 grace period；
- `shutdown` 保留资源，本来就不释放，直接进入 `SHUTDOWN`。

### 4.1 5 秒硬上限

- 排空使用**一个绝对 deadline**（`ktime::get_microsecond_stamp()`），不是 `delete_io_sq` 现在的“每 bit 500ms”；
- 单控制器排空 ≤ 5s；提前归零就提前往下走；
- `nvme_parallel_offline_all` 的画板超时必须大于单控制器预算 + 收尸时间，不能继续用 5s。

### 4.2 强制下

排空超时后：

```
跳过优雅 Delete SQ/CQ
  → CC.SHN（仅 shutdown 路径）
  → EN=0
  → 等 CSTS.RDY=0（有界）
  → PCI command.BusMaster=0
  → mask MSI-X
  → 释放主机资源（offline）
  → 返回 FAIL(drain_timeout)
```

若 `EN=0` 后 `RDY` 仍不落 0，或 `CSTS.CFS=1`：

- `state = CTRL_FAULT`；
- **不释放 DMA 页**（设备可能仍在 DMA）；
- 明确报错，不假装干净。

---

## 5. `offline` 顺序（不写 SHN）

```
1. CAS READY → OFFLINING（UNINIT 直接 NOOP/OK；其余状态拒绝）
2. 逐 SQ 封口（seal_submission）
3. 排空 device_inflight（≤5s）              ← 待落地（当前由 delete_io_sq 逐槽兜底）
4. 排空 host_inflight / bios_inflight       ← 待落地
5. Delete 所有 I/O SQ（lifecycle 提交）
6. Delete 所有 I/O CQ
7. HMB disable（若已启用）
8. Controller Reset：单笔 CC（EN=0, SHN=0）→ 等 RDY=0
9. PCI command.BusMaster=0                   ← 已落地（释放宿主页之前）
10. mask 所有 MSI-X
11. 释放 admin ring / admin buffer / HMB / sqs / cqs / prp_table / gendisks
    （sqs/cqs 按**分配长度**归还，不用 io_queue_init 收缩后的 sq_count/cq_count）
12. BAR unmap（`Kspace_phyaddr_direct_unmap` + 清 head_regs/doorbells/MSI-X 指针）← 已落地
13. msix_vec_free
14. state = UNINIT

回收失败不提前返回：记录第一条错误，继续还完能还的资源，最后把错误交回去。
```

要点：

- **不写 SHN**；CLR 足以让设备回到可重新 initial 的状态；
- 第 8 步 EN=0 与 SHN=0 必须**同一笔**写：若继承来的 SHN=1，单独清 EN 会
  顺带触发一次 controller shutdown（这正是旧 `offline` 的 bug）。
- 所有 `FreePagesAllocator::free` / `msix_vec_free` / `Kspace_phyaddr_direct_unmap` 的返回值都要汇总进最终 KURD。

---

## 5.1 `shutdown` 顺序（写 SHN，按 §3.6.1）

```
1. CAS READY → SHUTTING_DOWN（UNINIT 直达 SHUTDOWN；SHUTDOWN 幂等自环；其余拒绝）
2. 逐 SQ 封口（seal_submission）
3. 排空 device_inflight（≤5s，提前归零提前走）   ← 待落地
4. 排空 host_inflight / bios_inflight（不释放资源，只等） ← 待落地
5. Delete 所有 I/O SQ（lifecycle 提交；设备侧删除）
6. Delete 所有 I/O CQ
7. CC.SHN = 01b（不碰 EN）
8. 等 CSTS.SHST=10b && CSTS.ST=0 && !CSTS.CFS
   等待预算 = max(RTD3E, 1s)（规范口径；不压到 5s）
9. state = CTRL_SHUTDOWN（主机资源保留，包括 ring / BAR / MSI-X）
```

已落地：步骤 1、2、5、6、7、8、9；`io_queue_free()` 的 `delete_io_sq` 目前
逐槽 500ms 兜底等待，真实的 `device_inflight` 计数器留给下一跳。

注意：

- **第 7 步之后不要写 EN=0**；Controller Reset 会破坏“ready to be powered off”并可能拖慢 shutdown；
- 第 5/6 步当前复用 `io_queue_free()`，它同时释放 I/O ring 页与 MSI-X 向量；
  admin ring / `sqs[]` / `cqs[]` / BAR / MSI-X 表**全部保留**，这正是 shutdown 与
  offline 的区别（后者会继续释放到可以重新 `device_init`）；
- 若 `SHST=01b` 后超时：仍进入 `CTRL_SHUTDOWN` 并返回 `shst_timeout`；主机资源保留，设备交给断电或 panic.elf；
- 若 `CFS=1`：直接记失败，进入 `CTRL_SHUTDOWN`（或按策略 `FAULT`），不再等。

---

## 6. `device_init` 与“继承来的硬件 shutdown”

虽然 kernel.elf 内不允许复活自己的 `CTRL_SHUTDOWN`，但 boot 时可能继承别的映像留下的硬件状态：

- init.elf 的 `leave_with_log` 路径会 `env.shutdown()`（`src/init/util/leave_with_log.cpp:331`）；
- 上一次 kernel.elf `nvme shutdown` 后重启，RAM 是新的，state=`UNINIT`，硬件可能仍是 `SHST=10b`；
- panic.elf 交回 kernel.elf 同理。

因此 `device_init` 从 `UNINIT` 进入时，先按硬件状态处理：

```
if (CSTS.ST == 1) {
    // NSSD：需要 NSSR；kernel.elf 可拒绝或尝试 NSSR
}
if (CSTS.SHST == 10b) {
    if (CC.EN == 1) {
        // 纯 CLR：EN=0 与 SHN=0 必须同一笔
        write CC: EN=0, SHN=0;
        wait RDY=0;                  // CLR 会在 ST=0 时把 SHST 清 00
    }
    // EN=0：保留 SHST=10b，交给 enable 时用“单笔 EN=1 + SHN=0”复活
}
if (CSTS.SHST == 01b) {
    // shutdown in progress：有界等待 → 10b 走上面 / 00 正常继续
}
// 然后按 §3.5.1：
// 写 AQA/ASQ/ACQ → CC 配置 → EN=1 + SHN=0（同一笔）→ 等 RDY=1
// → Identify Controller → 建 I/O 队列
```

`CTRL_SHUTDOWN` 直接拒绝 `device_init`，不进入上面的硬件复活逻辑。

---

## 7. 跨映像：panic.elf 复活

### 7.1 原则

- **允许且鼓励复活**；全量内存转储的价值高于一切；
- panic.elf 不认 kernel.elf 的软件状态，只读硬件寄存器 + PCIe 拓扑；
- 复活失败就放弃该控制器（返回 false / 记日志），不做过多的重试和兜底；
- 后续 bug 复现时，再打印相关 MMIO 并分析初始化失败原因。

### 7.2 复活矩阵

| 继承状态 | 动作 |
|---|---|
| `SHST=00b, ST=0`，`EN=1, RDY=1` | 可 CLR（EN=1→0, SHN=0）后 §3.5 全量 init；CLR 会 abort 在飞 IO，dump 目标应为专用区域 |
| `SHST=10b, ST=0`，`EN=1` | 写 `EN=0, SHN=0` 同一笔（纯 CLR）→ 等 RDY=0 → §3.5 init |
| `SHST=10b, ST=0`，`EN=0` | 单笔写 `EN=1, SHN=0`，控制器清 `SHST=00b`；然后 §3.5 init |
| `SHST=01b` | 有界等待 → 10b 走上面；仍 01b 则 CLR 重试；再失败放弃 |
| `ST=1`（NSSD） | 需要 NSSR；`CAP.NSSRS=1` 可尝试，否则放弃 |
| `CFS=1` | CLR 后重试；仍失败换下一台控制器 |

### 7.3 现存 bug（必须修）

`src/init/core_hardwares/nvme_controller.cpp:316-338` 的 `reset_controller()`：

```cpp
cc.value = regs_->controller_configuration;
if (cc.field.EN != 0) {
    cc.field.EN = 0;
    regs_->controller_configuration = cc.value;   // SHN 可能还是 1
    ...
}
```

规范（CC.SHN）：EN 从 1 清到 0 时如果 SHN=1，会**同时触发 Controller Reset 和一次新的 controller shutdown**。这正好破坏“kernel.elf shutdown → panic.elf 复活”的主路径。

修复：

- `reset_controller()`：EN 1→0 的那一笔同时 `SHN=0`，确保是纯 CLR；
- `enable_controller()`：EN=1 的那一笔同时 `SHN=0`（规范要求同笔）；
- 写完 `EN=1` 后校验 `SHST` 是否回到 `00b`，否则显式 revive 重试一次，再失败放弃。

`src/init/core_hardwares/nvme_controller.cpp:227-237` 的 `shutdown()` 也有同型问题：SHN=1 后清 EN 没有同笔清 SHN。

### 7.4 主机资源

kernel.elf `shutdown` 保留的主机资源是 kernel.elf 虚拟地址空间里的对象，panic.elf 不复用：

- panic.elf 用 `panic_pmem` 重新分配 ring；
- BAR 用 `panic_mmu_map_mmio` 重新映射；
- kernel.elf 的已分配页只是“不要踩”的已用页。

---

## 8. 资源回收清单（`offline`）

| # | 资源 | 现状 | 要求 |
|---|---|---|---|
| 1 | `sqs` 主窗口页 | 只在 READY 路径释放 | 按已分配标志释放；失败路径也回收 |
| 2 | `cqs` 主窗口页 | 同上 | 同上 |
| 3 | `prp_table` | `delete[]` | 释放前销毁在飞 PRP |
| 4 | `NSs` / `gendisks` | `delete[]` | 先确认 `bios_inflight == 0` |
| 5 | admin SQ/CQ ring | 释放 | 检查 `sqs[0].sq_ring` / `cqs[0].cq_ring` |
| 6 | admin buffer | 释放 | 检查 `vpn != 0` |
| 7 | HMB | disable + 释放 | 检查 `hmb_buffer.vbase() != 0` |
| 8 | MSI-X 向量 | `msix_vec_free` | 逐个释放；mask 全部 entry |
| 9 | BAR 映射 | ✅ 已释放 | `Kspace_phyaddr_direct_unmap`，随后清 head_regs/doorbells/MSI-X 指针 |
| 10 | PCI `command` | ✅ 已清 BusMaster | 在释放任何宿主页之前做 |
| 11 | `node_array` / 控制器对象 | 保留 | 设计方口径：offline 后 `node_array` 不变，作为全局索引定位结构 |
| 12 | `controllers_count` / `node_array` 指针 | 保留 | 同上；`nvme online` 复用同一对象重新 `device_init` |

---

## 9. CI 与泄漏检测

### 9.1 命令语义

| 命令 | 硬件动作 | kernel.elf 后状态 | 能否复活 |
|---|---|---|---|
| `nvme online` | `device_init`：pre_init（重映射 BAR）+ §3.5 全量初始化 + 建 I/O 队列 | `READY` | —（READY 幂等 NOOP；`SHUTDOWN` 拒绝） |
| `nvme offline` | 关闸 → 排空 → 删队列 → CLR → 释放资源（含 BAR unmap / BusMaster=0） | `UNINIT` | ✅ |
| `nvme shutdown` | 关闸 → 排空 → 删队列 → SHN → 等 SHST/ST | `CTRL_SHUTDOWN` | ❌ kernel.elf；✅ panic.elf / 重启 |

命令形式（2026-11-07 落地）：

```text
nvme online   <all|idx|[seg:]bus:dev.func>
nvme offline  <all|idx|[seg:]bus:dev.func>
nvme shutdown <all|idx|[seg:]bus:dev.func>
nvme pin      <idx>          # 诊断桩：模拟 FS 挂载钉住
nvme unpin    <idx>
```

- `seg:` 可省略（省略时只按 bus/dev/func 匹配；多段命中则报错要求消歧）；
- BDF 必须是完整 `dev.func`（拒绝按总线批量，避免误伤同总线设备）；
- 顶层 `nvme` 仍注册为 SAFE（list/regs 只读）；`offline`/`shutdown` 在 handler
  内走 `confirm_subcommand("nvme offline"/"nvme shutdown")`，`online` 不需确认。
| `shutdown`（全局） | 先 `nvme shutdown all`，再广播 AP，BSP `rt_shutdown()` | 机器退出 | — |
| `pcie tree` | 只读拓扑 | — | — |

### 9.2 泄漏判定

- **只用 `nvme offline` 判泄漏**；`nvme shutdown` 故意保留主机资源，不能用于此；
- 主判据：驱动本地 live 计数归零
  `dma_pages_live / dma_bytes_live / bar_maps_live / msix_vecs_live / heap_bytes_live / ns_arrays_live`；
- 辅助判据：FPA `alloc_count - free_count` 前后一致（仅在系统静默时有意义）；
- 采样点在打印之前，避免 `exec_log_slice::print` 的堆分配污染；
- `shutdown` 的终局输出必须走串口直写，不能依赖 kshell 切片（没有下一轮 magic halt）。

### 9.3 用例

1. `nvme offline all` → 所有 live 计数归零；
2. `blk list` → 不再显示 READY；不崩；
3. 再 `nvme offline all` → 幂等 NOOP；
4. `nvme shutdown` + `nvme offline` → 资源归零，但 `blk` 显示 SHUTDOWN；
5. `nvme shutdown` 后 panic → panic.elf 尝试复活；失败则降级到串口/屏幕（当前不做额外兜底）。

---

## 10. 已定的 KURD 拓扑与未决项

### 10.1 `NVMe_events::Shutdown`（已落地到头文件）

`src/include/arch/x86_64/core_hardwares/NVMe/base.h`：

| reason | 值 | 语义 |
|---|---:|---|
| `not_ready` | 0 | 控制器不在 `CTRL_READY` |
| `busy` | 1 | 另一个 `offline` / `shutdown` 正在进行 |
| `drain_timeout` | 2 | 排空 5s 硬上限超时 |
| `io_queue_delete_fail` | 3 | Delete I/O SQ/CQ 失败 |
| `shst_timeout` | 4 | 等 `SHST=10b && ST=0` 超时 |
| `controller_fatal` | 5 | `CSTS.CFS=1` |
| `controller_disable_timeout` | 6 | 强制下 `EN=0` 后 `RDY` 未落 0 |
| `fs_mounted` | 7 | 有已挂载 FS 钉住控制器（`fs_pin_count != 0`），防呆拒绝 |

事件码 `Shutdown = 15`；`Offline = 0xff` 保持不变。

`Offline` 事件现在有最小 reason 拓扑（§3.4 落地时新增）：

| reason | 值 | 语义 |
|---|---:|---|
| `fs_mounted` | 1 | 有已挂载 FS 钉住控制器，拒绝拆除且零副作用 |

### 10.2 未决项

1. ~~**命令形式**~~：已定（见 §9.1）：`all|<idx>|[seg:]bus:dev.func`，BDF 必须完整
   `dev.func`，省略 `seg` 时按 bus/dev/func 匹配、多命中报错。
2. **`node_array`**：已按设计方口径确定 offline 后**不变**（它是暂时的全局索引定位结构）。
3. **panic.elf 的 MMIO 诊断**：暂不做，等 bug 复现再补。
4. **`Offline` 事件的 reason 拓扑**：`Offline = 0xff` 目前只有 §3.4 引入的
   `fs_mounted(1)`；其余失败（非法状态迁移）仍返回 `wrong_kurd()`（无 reason 细分）。
   若以后 kshell 需要区分 `busy` / `not_ready`，由设计方编排 reason 后再补。
5. **排空计数器**：`device_inflight / host_inflight / bios_inflight` 尚未加入，
   `offline` / `shutdown` 目前依赖 `delete_io_sq` 的逐槽 500ms 兜底；
   `help nvme` 已在 offline 条目里写明这一点，不假装已有 5s 硬上限。
6. **`device_init` 失败路径的资源回收**：仍只回滚状态位（与 offline 共用同一套
   资源清单，留待统一收口）；当前 `nvme online` 失败后再次 online 可能泄漏。

---

## 11. 建议 commit 序列

1. ✅ `nvme: 引入生命周期状态机（OFFLINING / SHUTTING_DOWN / SHUTDOWN）与原子闸门`
   —— 已落地：enum、原子 load/store/CAS、`qid != 0` 闸门、`device_init` 迁移、
   `offline` 不写 SHN、`shutdown` 按 §3.6.1、EN/SHN 同笔修复、并行关机改走 shutdown
2. ⏳ `nvme: offline 排空计数与 5s deadline（device_inflight / 4.2 强制下）` —— 未落地
3. ✅ `nvme: offline 资源回收补全（BAR unmap / BusMaster / 分配长度归还 / 错误汇总）`
   —— 已落地；`device_init` 失败路径回收仍待统一收口
4. ✅ `nvme: kshell 新增 nvme online / offline / shutdown` —— 已落地
5. `pcie: kshell 新增 pcie tree（输出 sink 化，修非 0 起始段）`
6. `kshell: 新增全局 shutdown（DANGEROUS）`
7. `init/panic: reset_controller / enable_controller 的 SHN/EN 同笔修复`
8. `ci: shutdown 终局标记与泄漏统计`

锁相关改动（新增原子状态、SQ 封口、计数器）必须在同一 commit 内同步 `Docs/LockDiscipline.md`。
