# Linux NVMe 错误降级参考 — 对照 SparrowOS 缺口

> **锚点**：`NVMe 降级参考`
> **动机**：0920 巡检发现 SparrowOS NVMe 驱动隐含「**设备永远可靠**」假设 —— 超时路径不回收 slot、
> queue-full 静默覆盖、AER 全是 stub、无命令级 disposition、无控制器 reset。本文以 Linux NVMe host
> 驱动为参照，拆解**当设备不可靠时系统如何逐级降级**，并映射到我们的缺口与落地顺序。
> **参照源码**：`/home/PS/PS_git/custom-kernel/linux-vfio/src/linux-7.2.3/drivers/nvme/host/`
> （行号锚定该树；`pci.c` / `core.c` / `nvme.h` / `fault_inject.c`）
> **关联**：`audit_2026-09-20_submit_complete_path.md`（问题清单）、`command_result_discipline.md`（内部语义）

---

## 0. 一句话结论

Linux 的降级不是「一个超时处理」，而是**一条 5 级的阶梯**，每一级都回答「这一层救不回来时，往哪退」：

```
① 命令级     单条命令失败 → 判定 retry / failover / complete（不改全局状态）
② 超时级     命令迟迟不完成 → abort 探测 → 仍不完成 → 升级为控制器 reset
③ 控制器级   reset：冻结队列 → 停设备 → 重建队列 → 未完成 I/O 透明重投
④ 设备级     队列都建不起来 → 命名空间下线 / 卸载；只留 admin queue 供调查
⑤ 拓扑级     多路径 failover（另一条路接管）；PCIe 热拔/掉链处理
```

关键工程手法：**状态机限定合法迁移** ＋ **请求要么被 requeue 要么被明确终结，绝不悬空** ＋
**故障注入可在真机上主动触发每一级**（`fault_inject.c`）。我们的三个缺口（slot 泄漏 / 静默覆盖 /
无降级）恰好是这条阶梯的 ①②③ 全缺。

---

## 1. Linux 假定的故障清单（不可靠假设）

| 故障形态 | Linux 的应对入口 |
|---|---|
| 命令永不完成（丢完成 / 丢中断） | `nvme_timeout()`（blk-mq 超时回调）+ `nvme_poll_irqdisable()` 补轮询 |
| CQ 完成错乱 / phase 位错位 | 驱动按 phase 逐步消费；超时后整控复位 |
| 控制器致命错误 CSTS.CFS / 子系统复位 NSSRO | `nvme_should_reset()` → 立即 disable + reset |
| PCIe 链路掉 / 设备热拔 | `pci_channel_offline()` → 不 reset、挂起计时器；`pci_dev_is_disconnected()` → DELETING |
| 持久内部错误（AER persistent） | `nvme_handle_aer_persistent_error()` → reset |
| 命名空间增删 / 属性变化 | AEN `NS_CHANGED` → `nvme_queue_scan()` |
| 固件激活 | AEN `FW_ACT_STARTING` → 借 RESETTING 态串行化 + `fw_act_work` |
| 多路径某条路不可达 | ANA / path error → `nvme_failover_req()` |

即：**每一种「设备可能骗你」的方式，都有一个具名入口去处理。**

---

## 2. 逐级机制（带代码锚点）

### ① 命令级 —— disposition 判定（`core.c:403`）

每条完成命令先过 `nvme_decide_disposition()`：

```c
if (status == 0)                                   return COMPLETE;
if (blk_noretry_request(req) || (status & DNR) ||
    retries >= nvme_max_retries)                   return COMPLETE;   // 不再重试，交给上层
if ((status & NVME_SCT_SC_MASK) == SC_AUTH_REQUIRED) return AUTHENTICATE;
if (REQ_NVME_MPATH && (path_error || queue_dying)) return FAILOVER;
return RETRY;
```

要点：
- **DNR（Do Not Retry）位**：设备显式说「别重试了」（如格式错误），驱动就照办 —— 这是设备→驱动的
  **语义通道**，我们目前完全没有消费 `status` 里的 DNR/CRD。
- **重试上限** `nvme_max_retries = 5`（`core.c:65`，模块参数），防无限重试。
- **重试带延迟** `nvme_retry_req()`（`core.c:322`）：读设备给的 **CRD**（Command Retry Delay）字段
  折算 delay，`blk_mq_requeue_request` + `blk_mq_delay_kick_requeue_list` —— 设备说「等 100ms 再来」
  就等 100ms，不空转。
- **错误语义翻译** `nvme_error_status()`（`core.c:281`）把 NVMe status 映射成上层 `blk_status_t`
  （`MEDIUM` / `NOTSUPP` / `NOSPC` / `TRANSPORT`…）：**设备错误要在正确的抽象层表达**，不能一律
  「IOERR」。对应我们的 `command_result_t.status` + KURD 桥接纪律，但我们的消费端还没判 DNR/分级。

### ② 超时级 —— abort 探测 → 升级（`pci.c:1875 nvme_timeout()`）

blk-mq 计时器到点（I/O 30s / admin 60s，`core.c:51-58`）回调，**优先级从低到高**：

```
1. 设备已拔 / 终态          → disable
2. PCIe 离线               → 不动，重设计时器（BLK_EH_RESET_TIMER）
3. CSTS.CFS 或 NSSRO       → nvme_should_reset() 真 → disable + schedule reset
4. 疑似丢中断              → nvme_poll_irqdisable() 手动补轮询，若请求其实已完成 → DONE
5. 正在 CONNECTING/RESETTING → disable / 继续等
6. admin 队列 或 已 abort 过 → 不再 abort，直接 disable + reset
7. 普通 I/O 首次超时        → 发 Abort 命令探测；abort_limit 防风暴；重设计时器
                             ● 第二次仍超时 → 落到第 6 条 → reset
```

设计精髓：
- **先轻后重**：能用一条 Abort 命令确认「设备还活着但卡了一条」就不动全局；确认不了才 reset。
- **admin 队列零容忍**：管理命令卡住 = 控制器状态不可信，直接 reset（`pci.c:1948`）。
- **abort 限流** `abort_limit`：防止超时风暴把 abort 命令本身也打爆。
- **丢失中断是常态**：超时先怀疑中断，主动 poll 一次再下结论。

我们现状：`cmd_submit_and_process` 超时后只 `result_type = timeout` 返回，**既不 abort、也不 reset、
也不回收 slot** —— 即超时在系统里「消失」了，这是最危险的一点。

### ③ 控制器级 —— reset 阶梯（`pci.c:3297 nvme_dev_disable()` / `pci.c:3385 nvme_reset_work()`）

**降级顺序（`nvme_dev_disable`）**：
```
freeze（可能等 in-flight 完成）→ quiesce I/O 队列 → delete I/O 队列 → disable ctrl
→ suspend queues → free IRQ vectors → pci_disable_device → reap pending CQEs
→ cancel tagset + cancel admin tagset（收尾未完成请求）
```

**恢复顺序（`nvme_reset_work`）**：
```
nvme_pci_enable → 分配/初始化 admin queue → CONNECTING → nvme_init_ctrl_finish（重识别）
→ setup_io_queues → 若 online_queues > 1：重建完成队列数、unquiesce、unfreeze（I/O 继续）
                  若 online_queues ≤ 1：!! 降级 !!
```

**关键：未完成 I/O 的归宿（`core.c:536 nvme_cancel_request`）**
- cancel 把请求标 `NVME_SC_HOST_ABORTED_CMD` + `NVME_REQ_CANCELLED` 后完成；
- 回到 disposition：无 DNR、未达 max_retries → **RETRY → requeue**；
- 队列处于 frozen，请求停在 requeue 链表，**reset 完成的 unfreeze 触发重投** → **I/O 跨 reset 存活**；
- 只有队列在销毁（`blk_queue_dying`）或达重试上限才真正失败。

即：**reset 对上层尽量透明**，I/O 不丢，只是变慢；失败是最后手段而非第一步。
这套「freeze/quiesce → cancel → requeue → unfreeze」正是我们缺的骨架。

### ④ 设备级 —— 命名空间降级（`pci.c:3454` 附近）

reset 后若 **I/O 队列建不起来**（`online_queues <= 1`）：
```c
dev_warn(..., "IO queues lost\n");
nvme_mark_namespaces_dead(&dev->ctrl);   // 命名空间标记不可用
nvme_unquiesce_io_queues(&dev->ctrl);
nvme_remove_namespaces(&dev->ctrl);      // 从系统卸载
nvme_free_tagset(dev);
```
- **不 panic、不崩**：设备降级为「只剩 admin queue」，注释明说 `keep it to do further investigation
  or recovery`。
- 恢复后 AEN `NS_CHANGED` / rescan 再把命名空间加回来 —— **降级可逆**。

对照：我们 `CTRL_FAULT` 这个状态枚举存在，但**没有任何路径去设置/消费它**，命名空间一旦初始化成功
就假定永久可用。

### ⑤ 控制器状态机（`core.c:574 nvme_change_ctrl_state()`）

```
NEW → LIVE → RESETTING → CONNECTING → LIVE
                    └→ DELETING → DELETING_NOIO → DEAD
```

- **合法迁移白名单**：非法迁移直接返回 false，调用方据此放弃动作（防状态竞争 / 防重复 reset）。
- 每次迁移 `wake_up_all(&state_wq)`：**等状态的线程被唤醒重判**（管程 idiom，与我们 §1 修复同源）。
- **终态** `nvme_state_terminal()`：DEAD/DELETING 一经进入就按「必死」处理，不再尝试恢复。

### ⑥ AEN 事件驱动（`core.c:4840 nvme_handle_aen_notice()`）

异步事件不是打印完事，而是**触发动作**：
| AEN | 动作 |
|---|---|
| `NS_CHANGED` | `nvme_queue_scan()` 重扫命名空间 |
| `FW_ACT_STARTING` | 借 RESETTING 态串行化 + 调度固件激活 work |
| `ANA` | 调度 multipath 重评估 |
| `PERSIST_INT_ERR` | `nvme_reset_ctrl()` |
| 其它 | 记录，等下一次 AER 重挂 |

我们 `aer_handle_*` 五个 handler 全是 `bsp_kout` 打印 stub —— 事件被观测但**不产生任何动作**，
等于没有 AER。

---

## 3. 测试手法：故障注入（最该抄的一条）

`drivers/nvme/host/fault_inject.c`：
- `nvme_core.fail_request=<interval>,<probability>,<space>,<times>` 启动参数 / debugfs
  `fault_inject` 目录（per-ns / per-ctrl）；
- 可注入**指定 status 码**与 **DNR 位**（`status` / `dont_retry` 两个 debugfs 文件）；
- 配合内核通用 fault-injection 框架，可按概率/间隔**在真机上稳定复现**命令失败路径。

**这正是我们 §5 待办缺的「实验脚手架」**：不用等设备真的抽风，主动往完成路径注入
「永不完成 / 错误 status / 带 DNR」三类故障，做 pre-fix / post-fix A/B（沿用 WRAITH 配方）。
比「推理结案」硬得多。

---

## 4. SparrowOS 现状对照表

| 层 | Linux | SparrowOS 现状 | 缺口等级 |
|---|---|---|---|
| ① 命令级 disposition | DNR/CRD/max_retries/failover | `status` 有字段但消费端不判 DNR；无重试语义 | 中 |
| ② 超时 → abort/升级 | abort 探测 + 二次超时 reset | 超时置 `result_type` 后**就此消失**；不回收 slot | **高** |
| ③ 控制器 reset | disable→reinit→rebuild，I/O 透明重投 | **完全不存在**；`wait_for_ready` 仅初始化期用 | **高** |
| ④ 设备级降级 | ns dead / remove，只留 admin | `CTRL_FAULT` 枚举存在但**无人设置**；ns 假定永久可用 | 高 |
| ⑤ 状态机 | 白名单迁移 + 唤醒重判 | `ctrl_state_t{UNINIT,ENABLING,READY,FAULT}` 无迁移逻辑 | 中 |
| ⑥ AEN | 事件 → 动作 | 五个 handler 全是打印 stub | 中 |
| ⑦ 队列 freeze/quiesce/cancel | 完整原语 | 无 | 高（③的前置） |
| ⑧ 故障注入 | fault_inject 框架 | 无 | 中（测试基建） |
| queue-full | blk-mq tag 耗尽时排队/回压 | `// TODO: queue full handling` → **静默覆盖在飞项** | **高** |
| 超时 slot | 由 tag 生命周期管理 | 超时不 `release_cmd` → slot 永久泄漏 | **高** |

---

## 5. 落地建议（按「先止血、后建制、再降级」排序）

**阶段 0 — 止血（最高优先，对应巡检 §2/§3）**
1. 超时路径**必须** `release_cmd`（error/调试信息另存字段，不占 slot）；
2. queue-full **禁止静默覆盖** —— 要么等 slot、要么报错返回，绝不覆盖在飞命令；
3. §3 消除出锁二次读（让 `block_if_equal` 带出结果）。
> 这三条不做，后面任何降级机制都建在流沙上。

**阶段 1 — 命令级语义（低成本、高回报）**
4. 消费完成条目的 DNR 位；引入 `max_retries` + 带 CRD delay 的 requeue；
5. `status` → 分层错误（区分 medium/not-supp/transport），走既有 `command_result_t`+KURD 桥接。

**阶段 2 — 控制器级骨架**
6. 实现 `ctrl_state_t` 状态机（白名单迁移 + 等待者重判），把 `CTRL_FAULT` 真正用起来；
7. 加队列 `quiesce/freeze/cancel` 原语；实现 `reset_controller()` = disable → reinit → rebuild queues；
8. **未完成命令 cancel 后 requeue**（无 DNR、未达上限）→ I/O 跨 reset 存活。

**阶段 3 — 设备级降级**
9. reset 后若 I/O 队列建不起来 → 命名空间下线（`mark dead` / 从可见列表移除），只留 admin；
10. AEN handler 从 stub 改为**触发动作**（至少 NS_CHANGED→rescan、PERSIST_INT_ERR→reset）。

**阶段 4 — 测试基建（与阶段 1 并行）**
11. 仿 `fault_inject`：注入「丢完成 / 错误 status / 带 DNR」，对每一级降级做 A/B 实验。

**选型提醒**：①③ 的顺序不能反 —— 没有队列 freeze/cancel 原语，reset 期间的在飞命令会变成悬空
指针级风险。先把「请求生命周期」钉死（阶段 0/1），再动 reset。

---

## 6. 关联

- 问题清单：`Docs/Drivers/NVMe/audit_2026-09-20_submit_complete_path.md`
- 内部语义：`Docs/Drivers/NVMe/command_result_discipline.md`
- 下层原语：`src/scheduler/bq_system.cpp`（`block_if_equal` / `pop_all` / `bq_flush_pending`）
- Linux 参照（linux-7.2.3）：`pci.c:1875/3297/3385`、`core.c:281/322/403/574/4840`、`fault_inject.c`
