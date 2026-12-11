# i8042 业务初始化后移为 kthread 草案

> 状态：draft（设计方已拍板方向，待审核后实现）
> 日期：2026-12-11
> 现行代码：`src/arch/x86_64/core_hardwares/i8042/i8042.cpp`
> 关联文档：`Docs/i8042_controller_upgrade_design.md`
> 本文覆盖上述文档 §12.4 / §12.6 / §12.8 的「i8042 失败 → init_fatal」语义；
> 其它初始化时序（自检 / CTR / XLATE / flush / LED 编码）仍沿用原文档，不重复。

---

## 1. 设计方已确认的决策（2026-12-11）

1. **失败语义 = 降级**。i8042 缺失或初始化失败时，只记录日志并继续启动；
   禁止 `init_fatal::halt` / `panic_v2`。实体机可以没有 i8042。
2. **IRQ1 放置 = 轮转（round-robin）**，不是随机抽签。
3. **bring-up 线程不 pin；LED worker 也不 pin**。两者都随调度器走，
   不绑 IRQ 目标核；ACK 捕获按跨核安全设计（§5）。
4. **`require.i8042` 彻底退役**。保留键名解析但不产生任何副作用，
   避免旧 boot.cfg 因未知键解析失败。
5. **接受缺 i8042 时控制器超时带来的启动延迟**；本跳不加 ACPI 快速探测。
6. **实体机缺 i8042 且前端本应落 SCREEN 时，不再继续降级**：霸占屏幕，
   中英文提示并停机（§6.4）。

---

## 2. 分层边界

| 预调度（BSP，单线程，无调度器） | 调度后（kthread） |
|---|---|
| ACPI / DMAR / IOAPIC / LAPIC / IDT / 向量管理器 | i8042 控制器自检、CTR 稳定读写、强制 XLATE、flush |
| 页表、FPA、kpool、时钟 | 事件环分配与映射、订阅等待队列 |
| `main_router` 构造、全局 PCIe 容器 | 选择 IRQ CPU、分配向量、注册 IOAPIC RTE |
| panic 基础设施 | LED worker、初始 LED 全灭、`i8042_present` 发布 |

依据：NVMe 已在 `nvme_parallel_init_all()` 中验证上述内存/映射/线程原语在
调度后可用；`create_first_kthread()` 在让 ymir 运行前会等待 AP 到岗戳，
所以 ymir 里做 IRQ 放置时 AP 已经在线。

目标：`kinit.cpp` 只保留「机制初始化 → 跳入线程运行时」，不再调用
`i8042_init()`。

---

## 3. 线程模型与启动顺序

### 3.1 线程模型

- ymir spawn 一个**一次性 bring-up 线程**（`i8042_bringup`）。
- 该线程完成控制器、事件环、队列、IRQ、初始 LED 后 spawn 常驻 LED worker，
  然后返回退出。
- ymir 用 `zombie_observe` 轮询该线程，死亡后 `raw_analyze` 判成败、
  `release_kthread` 收尸，再 spawn kshell 前端。
- LED worker 是常驻线程，不参与 zombie 轮询；它由 bring-up 线程负责启动。

这样 `zombie_observe` 的语义干净：**bring-up 完成 = 线程退出**；LED 服务
不混进 bring-up 生命周期。

### 3.2 bring-up 线程内部顺序（必须遵守）

```
1. 控制器自检 / CTR / 强制 XLATE / flush
2. 事件环 FPA 分配 + 可写视图 + 只读别名（别名失败可退可写环）
3. analyzed 订阅等待队列（new task_wait_queue）
4. 轮转选目标 CPU；out_interrupt_vec_alloc_by_apicid(target_apicid)
5. main_router->irq_regist(1, flag)          // 最后才解 RTE 掩码
6. i8042_present = true                      // 对消费者而言“可用”
7. 初始 LED 全灭（best-effort，失败只记日志）
8. spawn LED worker（不 pin；入口 seen=0）
9. 返回 KURD
```

关键点：

- **RTE 最后解掩码**。在环、队列、`i8042_present` 就绪之前，中断不得进入。
- 初始 LED 在 spawn worker **之前**做；worker 入口 `seen=0`，随后会补上
  这段时间内因锁键触发的 LED 请求，不会把 Caps/Num 灯的最终状态覆盖掉。
- LED worker 启动失败不应把 `i8042_present` 打回 false：键盘输入仍可用，
  LED 只是降级。日志要能区分 `controller_ok` 与 `ready`。
- 若 4/5 失败：不启动 worker，`i8042_present` 保持 false，返回 error。

### 3.3 ymir 的启动流水线

```cpp
uint64_t i8042_tid = spawn_i8042_bringup();   // launch_pid=0 仅初始落点；affinity=0 允许迁移（不 pin）
nvme_parallel_init_all();                     // 与 i8042 并行
wait_i8042_zombie(i8042_tid);                 // observe_zombie + release
spawn_kshell_frontend();
```

- i8042 与 NVMe 并行，键盘仍在 shell 之前就绪。
- i8042 失败只打印 `[i8042] bringup failed; degraded`，照常 spawn shell。
- 若 bring-up 线程迟迟不退出：控制器命令本身有超时上限，最终会返回；
  CI 以「末行 `RESULT=KSHELL` + 无 PANIC」兜底。本跳不引入额外 watchdog。

---

## 4. IRQ 放置：确定性轮转

### 4.1 候选集

对每个 `processor_id p ∈ [0, logical_processor_count)`：

```
apicid = tran_get_x2apic_id(p);
可用条件：
  apicid != 0xFFFFFFFF
  apicid <= 0xFF                          // IOAPIC RTE destination 只有 8 bit
  tran_get_processor_id(apicid) == p      // 防未初始化 GS 槽（slot=0 会伪装成 APIC 0）
  g_gs_by_apicid[apicid] != nullptr
```

`tran_get_x2apic_id()` 对未填槽会读出 0，不能单独作为有效性判据，必须用
`tran_get_processor_id(apicid) == p` 反查确认。

### 4.2 轮转规则

- 使用现成但一直未使用的 `legacy_rotate_interrupt_alloc_id` 作游标，
  在 `__atomic_fetch_add` 下自增（或后续统一进 `interrupt_manage_lock`）。
- 候选顺序：`1, 2, ..., n-1, 0`（多核时优先非 BSP，BSP 兜底）。
- 没有可用候选（例如所有 APIC ID > 255，或只有 BSP 且 BSP 也超 8 bit）：
  记录失败并降级，不为 i8042 强行注册一个错误目标。
- 只做**静态放置**，本跳不做运行期 IRQ 迁移。

### 4.3 分配与注册

- 向量必须分配在**目标 CPU 的 token 表**上：
  `out_interrupt_vec_alloc_by_apicid(&token, target_apicid, &kurd)`。
  不能再用 `out_interrupt_vec_alloc(..., fast_get_processor_id())`，因为
  bring-up 线程不再 pin 到目标核。
- RTE 写入 `target_apicid = tran_get_x2apic_id(target_pid)`，不再用
  `query_x2apicid()`（那只代表当前核）。
- 启动日志固定输出：`irq=1 vec=%u cpu=%u apicid=%u`，便于 CI/实机断言。
- 分配成功后若 RTE 注册失败（当前 `irq_regist` 恒返回 success，但保留检查），
  用 `out_interrupt_vec_free(vec, target_pid)` 回收向量再返回失败。

---

## 5. 跨核 ACK 捕获与 LED 并发

LED worker 不 pin，`cmd_kbdled` 也可能从任意 kshell 核调用
`i8042_set_leds`；IRQ 又固定在轮转选出的目标核。因此以下共享量必须原子化：

| 共享量 | 建议类型 | 说明 |
|---|---|---|
| `i8042_ack_capture_active` | `u32ka` / `atomic_scalar_t<bool>` | 命令方 release 置位；IRQ acquire 读取 |
| `i8042_ack_received` | `u32ka` | IRQ release 置位；命令方 acquire 轮询 |
| `i8042_ack_slot` | `u8ka` | IRQ 在 `ack_received` 之前写；acquire 保证可见 |
| `i8042_led_busy` | `u32ka` | `cmpxchg_strong(0,1)` 获取；release 清零；忙则返回 false |
| `i8042_led_dirty` / `pending_mask` | `u32ka` / `u8ka` | 与 `publish_seq` 的 release/acquire 配对即可，但显式原子更清楚 |

`i8042_led_worker_main` 入口改为 `seen = 0`（或先检查 `i8042_led_dirty`），
避免「IRQ 已开、worker 尚未启动」窗口内的请求被 `seen = 当前 seq` 跳过。

`outb/inb` 自带编译器 `"memory"` 屏障；跨核可见性由上述原子操作的
release/acquire 保证。

---

## 6. 失败语义与状态标志

### 6.1 降级，不 fatal

`i8042_bringup` 返回 `KURD_t`；ymir：

- `error_kurd(raw_analyze(raw))` → `pr_warn("[i8042] bringup failed; degraded")`；
- 不调用 `init_fatal` / `panic_v2`；
- 照常 spawn kshell 前端。

`require.i8042` 的 boot fatal 分支**彻底退役**：键名仍可解析，但不再驱动任何
halt/panic 行为（旧 boot.cfg 不会因为该键变成解析错误）。`Docs/i8042_kshell_ci_tests.md`
的 T5「缺 i8042 → boot fatal」需要改为「缺 i8042 → 降级启动、无 PANIC」；
实体机另有 §6.4 的霸屏提示路径。

### 6.2 状态标志

- `i8042_controller_ok`（新增，诊断用）：控制器自检/CTR 初始化成功。
- `i8042_present`（沿用，语义收紧）：**完整管线就绪**（环、队列、IRQ 已注册）。
  `kshell_v2_screen_frontend()` 现有的 `!i8042_present` 门保持不变。
- `i8042_set_leds()` 继续以 `i8042_present` 为门；初始 LED 在置 true 之后执行。

这样避免「控制器在、IRQ 没注册」时 SCREEN 前端误判键盘可用。

### 6.3 顺带修正的错误处理

以下问题与搬迁同文件、但属于独立 bug，建议单独 commit：

- `vec == 0xff` 现在只写 `//panic` 后继续，必须返回 error；
- `main_router->irq_regist()` 的 KURD 现在没检查，必须检查；
- `i8042_init()` 末尾无条件 `return KURD_t()`，必须按实际结果返回。

### 6.4 实体机缺 i8042：霸屏提示并停机

**触发条件（必须同时满足）：**

- `g_env == ENV_BARE_METAL`；
- `!i8042_present`（完整管线未就绪）；
- 前端选择链本应落 `SCREEN`：显式 `kshell.frontend=1`，或默认 `SCRIPT` /
  `SPDB_NET` 路径失败后按现有规则会退到 `SCREEN`；
- `UEFI_inherited_gop_fb != nullptr`（有屏可霸占，且 `shell_screen` 能渲染）。

显式 `kshell.frontend=0`（NONE）、或 `SCRIPT` / `SPDB_NET` / `CI_MAGICBP`
本身可用的场景不触发。无 GOP 时无屏可霸占，保持现有降级链。

**实现位置：**

- `kshell_v2_frontends` 增加一个内部选择结果（例如 `SCREEN_NO_KEYBOARD`
  sentinel，或 `select()` 的 out-param），让 `spawn_kshell_frontend()` 能区分
  「显式 NONE」与「SCREEN 被 i8042 卡住」。
- `kshell_v2_screen.cpp` 新增
  `[[noreturn]] void kshell_v2_screen_no_keyboard_halt();`
  - 复用工厂的字体/几何组装：`UNIFONT_CELL_H` + `unifont_plane0` +
    `unifont_width`，构造独立的 `shell_screen_t`（不用键盘前端工厂，
    因为该工厂的 `!i8042_present` 门会直接失败）；
  - `clear_screen` 后按 UTF-8 打印中英双语（`shell_screen_t::print`，
    `scroll=true`）；
  - 打印完释放局部 screen 对象（FB 像素保留），`broadcast_halt()` 停其它 CPU，
    BSP `cli; hlt` 循环；
  - 若 `shell_screen_t` 构造失败（FB 几何装不下一个字 / `new` 失败）：
    用 `pr_err` 打英文，仍然停机，不再继续降级。
- `spawn_kshell_frontend()` 收到 sentinel 时调用上述函数，**绝不**继续走
  `CI_MAGICBP` / `NONE` 降级。

**文案（UTF-8，中英双语）：**

```
未检测到 i8042 键盘，kshell 无法启动。
请长按电源键关机，并在下次启动前准备好 PS/2 键盘。

No i8042 keyboard detected. kshell cannot start.
Please hold the power button to power off, then connect a PS/2 keyboard
before the next boot.
```

这里不是 panic：不打印 panic 现场、不重启、不返回 kshell 启动链；
机器停在提示画面，等待用户长按电源键。

---

## 7. 建议提交拆分（bisect-safe）

1. `i8042: make ACK capture and LED busy cross-CPU safe`
   - 纯硬化：volatile → 原子、worker `seen=0`；不改行为。
2. `i8042: move business init into a kthread gated by ymir`
   - `launch_pid=0`、`affinity=0`（不 pin，仅初始落点 BSP）；`kinit.cpp` 删除调用；
   - `require.i8042` fatal 分支退役，改为降级；
   - 状态标志拆分、初始 LED/spawn 顺序调整。
3. `i8042: place IRQ1 on a round-robin non-BSP CPU`
   - 候选过滤、`legacy_rotate_interrupt_alloc_id`、`by_apicid` 分配、
     RTE target、启动日志；LED worker 保持不 pin。
4. `i8042: fail on vector/IOAPIC registration error`
   - 独立 bugfix，不与搬迁混。
5. `kshell: bare-metal no-i8042 notice and halt`
   - 选择链 sentinel + `kshell_v2_screen_no_keyboard_halt()` + 中英双语文案；
   - 依赖第 2 跳的 `i8042_present` = 完整管线就绪语义。

前两跳在单核 TCG 即可验证；第三跳需要 `-smp 2+` 观察目标核与键盘/LED 回归；
第五跳主要是实机验收（TCG 的 `g_env` 不是 bare metal，不会触发霸屏）。

---

## 8. 验证计划

| 场景 | 期望 |
|---|---|
| TCG `-smp 1` | i8042 bring-up 线程正常退出；`irq=1 cpu=0 apicid=...`；shell 可输入 |
| TCG `-smp 4` | `irq=1 cpu=1..3`（轮转，非 BSP）；`kbdinject` / `kbdmon` 正常 |
| `kbdled caps on/off/toggle` | LED 计数 ok 增长；Caps 灯跟随 |
| TCG 缺 i8042（QEMU 去 PS/2） | 无 PANIC；`[i8042] bringup failed; degraded`；启动继续 |
| 实机缺 i8042（bare metal + GOP） | 霸屏中英双语提示，停 AP + BSP hlt；不进入 kshell |
| 实机缺 i8042 + `kshell.frontend=0` | 不霸屏，按显式 NONE 处理 |
| 实机缺 i8042 + SCRIPT 可用 | 不霸屏，SCRIPT 前端照常运行 |
| 回归 | NVMe init、kshell 前后端、kpool sweeper 不受影响 |

串口锚点仍是 `##KSH_READY##`；判绿同时看 `RESULT=KSHELL` 与 `REASON=MATCH`。

---

## 9. 本跳不做

- 运行期 IRQ 迁移 / 动态负载均衡；
- 用 DMAR interrupt remapping 支持 x2APIC ID > 255（现有 remap 分支是旧代码）；
- ACPI PNP 快速探测 i8042 是否存在（缺设备时仍走控制器超时探测）；
- 无 GOP 时的霸屏；无屏可霸占，保持现有降级链；
- 为无键盘机器新增串口 / SPDB 替代前端（霸屏提示不是新前端）；
- pin bring-up 线程或 LED worker；
- 修改扫描码解析 / 事件环语义；
- 改动选择链里与 i8042 无关的其它降级规则。
