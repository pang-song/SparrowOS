# i8042 控制器升级设计（完整初始化时序 + 可用 LED；保持 Set1 输出）

> 状态：draft（先审阅后实现）
> 参考实现：Linux 7.2.3
> - `drivers/input/serio/i8042.c`
> - `drivers/input/serio/libps2.c`
> - `drivers/input/keyboard/atkbd.c`
> - `include/linux/i8042.h`
>
> 现行代码：`src/arch/x86_64/core_hardwares/i8042/i8042.cpp`、`i8042.h`

## 1. 背景与目标

kshell_v2 已解耦前/后端，下一步要新建 i8042+GOP 前端（历史记录 + 行编辑）。该前端会
要求驱动层不再是「投机取巧」——当前 i8042 基本是**蹭固件状态**：只读一次 CTR、置
KBIE 位写回，其余（翻译、键盘使能、typematic、Set2、LED 全灭）全靠 BIOS 铺好。

本次目标：

1. 补全 **控制器级初始化时序**（冲刷 / 自检 / CTR 稳定读写 / 键盘口使能）。
2. 补全 **键盘设备级初始化**——但**仍只到 Set2→Set1 翻译这一个模式**，不做分支。
3. 提供**真正可用**的 **LED 切换**（Caps/Num/Scroll 跟随锁键，且支持外部命令翻转）。

约束（用户明确）：

- **保留当前扫描码模式**：主机侧永远只见 Set1（由控制器 `XLATE` 位翻译）。
  `feed_scancode_byte()` 及其下游（事件环 / text_input / char 管线）语义**不动**。
- **初始化只到该模式**：不引入 AUX / MUX / Set3 / nontranslated 分支。
- 中断路径仍不许阻塞。

## 2. 现状诊断（逐条对照 Linux）

| # | 现状（现行 `i8042.cpp`） | 问题 | Linux 对应 |
|---|--------------------------|------|-----------|
| D1 | `i8042_interrupt_enable()` 只「读 CTR → 置 bit0(KBIE) → 写回」 | 未清 `KBDDIS(bit4)`、未确认 `XLATE(bit6)`、无自检/冲刷；完全依赖 BIOS 已把键盘置于「使能+翻译+Set2+typematic」 | `i8042_controller_init()`：两次稳定读 CTR → 置 KBDDIS/清 KBDINT → keylock 检查 → 处理 XLATE → 回写 → `i8042_flush()` |
| D2 | 无控制器自检 | 无法判断控制器是否活着 | `i8042_controller_selftest()`：`0xAA` → 期望 `0x55`，重试 5 次 |
| D3 | 无 `0xAE`(KBD_ENABLE) | 键盘口可能仍被 BIOS 禁用 | `i8042_enable_kbd_port()`：CTR 清 KBDDIS + 置 KBDINT |
| D4 | `wait_until_out_buff_ready()` 判据 `(status & 0x3)==0` | **语义反了**：等的是"输入+输出缓冲都空"，随后却 `inb(0x60)` 读数据；若 ACK 尚未到达，会立刻判"就绪"并读到脏字节 | `i8042_wait_read()`：等 **OBF=1**（`~status & I8042_STR_OBF`） |
| D5 | 等待循环 `100000×inb`，无 `udelay`、无失败返回 | 忙等耗时不确定；失败静默继续 | 循环 `I8042_CTL_TIMEOUT(10000)` × `udelay(50)`，超时返回 `-1` |
| D6 | 无通用命令引擎 | 每条命令各写各的 | `i8042_command(param, cmd)`：命令字 bit8-11=期望读字节数、bit12-15=待写字节数 |
| D7 | 中断入口 `inb(0x60)` **无条件读** | 不查 OBF；不查 parity/timeout/AUX 位；键盘命令的 ACK(`0xFA`) 会被当扫描码吞掉 | `i8042_interrupt()`：查 `I8042_STR_OBF / AUXDATA / PARITY / TIMEOUT`，ACK 走 suppress 逻辑 |
| D8 | LED：仅 init 时 `raw=0; led_set()` 一次；锁键翻转只改软件位（`apply_key_state_to_modifiers`），**从不下发硬件** | 灯不会亮/灭；`led_set()` 本身又踩 D4 | `atkbd_set_leds()`（`0xED`+mask + ACK 校验）+ workqueue 延迟 |

结论：现状能工作纯粹因为 BIOS 已铺好路；LED 是**死代码**（`i8042_kshell.cpp` 甚至打印
"LED indicators are NOT maintained by the system"）。

## 3. 关键决策：扫描码模式保持不变

- **不做**键盘侧 Set1 切换。保持控制器 `XLATE=1`：键盘内部维持 **Set2**，控制器翻译成
  **Set1** 交给主机——与 `atkbd_select_set()` 在 translated 下直接 `return 2` 一致。
- 初始化里**只强制** `I8042_CTR_XLATE` 置 1（若 BIOS 关了翻译就打开），
  **永不**发 `0xF0 0x01`（那会让主机看到"Set1 再翻译"的乱码）。
- 因此 `feed_scancode_byte` 及整条事件/字符管线**零改动**，本次仅是"把前置时序补健壮 + 点亮 LED"。

## 4. 分层设计

```
L4  LED 子系统        i8042_led_worker + i8042_set_leds(mask)
L3  键盘设备级        i8042_kbd_write / typematic / set_leds
L2  控制器级          flush / selftest / controller_init / enable_kbd_port
L1  命令引擎          i8042_command(param, encoded_cmd)
L0  端口原语          read/write status/data/command + wait_read/wait_write
```

**L0 端口原语**（新，替换现 `wait_until_in_buff_clear/out_buff_ready`）

```cpp
static uint8_t i8042_read_status();          // inb(0x64)
static uint8_t i8042_read_data();            // inb(0x60)
static void    i8042_write_data(uint8_t);    // outb(v,0x60)
static void    i8042_write_command(uint8_t); // outb(v,0x64)
static bool    i8042_wait_write();           // 等 IBF=0，超时 10000×50us
static bool    i8042_wait_read();            // 等 OBF=1，超时 10000×50us
```

> 延时用 `ktime::microsecond_polling(50)`（Linux `udelay(50)` 对应物）。

**L1 命令引擎**：移植 Linux 命令字编码（bit8-11 read、bit12-15 write）。

```cpp
#define I8042_CMD_CTL_RCTR    0x0120
#define I8042_CMD_CTL_WCTR    0x1060
#define I8042_CMD_CTL_TEST    0x01aa
#define I8042_CMD_KBD_ENABLE  0x00ae
#define I8042_CMD_KBD_DISABLE 0x00ad
#define I8042_RET_CTL_TEST    0x55
static bool i8042_command(uint8_t* param, uint16_t cmd);
```

**L2 控制器级**

- `i8042_flush()`：最多冲 16 字节（`I8042_CTL_BUFFER_SIZE`，注意与事件环的
  `i8042_buffer_max_size=256` 不是一回事，命名要区分）。
- `i8042_controller_selftest()`：`0xAA`→`0x55`，重试 5 次。
- `i8042_controller_init()`：两次稳定读 CTR（最多 10 次）→ 置 `KBDDIS`、清 `KBDINT` →
  keylock(STR bit4) 检查 → **强制 `XLATE=1`** → `WCTR` → `flush`。
- `i8042_enable_kbd_port()`：CTR 清 `KBDDIS` + 置 `KBDINT` → `WCTR`。

**L3 键盘设备级**

- `i8042_kbd_write(uint8_t)`：`wait_write` 后写 `0x60`（键盘命令的**数据**通道）。
- `i8042_kbd_typematic(rate,delay)`：`0xF3`（可选，保固件默认亦可）。
- `i8042_set_leds(uint8_t mask)`：`0xED` + mask，**逐字节校验 ACK**。

**L4 LED 子系统**：见第 6 节。

## 5. 初始化时序（新 `i8042_init()`，对照 Linux）

| 步 | 动作 | 期望 / 失败策略 |
|----|------|-----------------|
| 1 | `i8042_flush()` | 清残留 |
| 2 | `i8042_controller_selftest()` | `0xAA`→`0x55`；失败是否致命**由 boot.cfg 指标决定**（见第 12 节）：显式要求 i8042 输入 → boot fault；否则警告后继续 |
| 3 | `i8042_controller_init()` | 稳定读 CTR；KBDDIS+清 KBDINT；keylock 检查；`XLATE` 强制=1；WCTR；flush |
| 4 | `i8042_enable_kbd_port()` | 清 KBDDIS + 置 KBDINT；CTR 回写 |
| 5 | （可选）typematic `0xF3` | 失败不影响主流程 |
| 6 | `i8042_set_leds(0)` | 全灭；验证 ACK 通路 |
| 7 | 建 `i8042_scancode/analyzed/char` 队列 + IOAPIC IRQ1 注册 | 保留现有逻辑 |
| 8 | 启动 `i8042_led_worker` + `i8042_char_subscriber_init()` | 依赖 `GlobalKernelStatus>=SCHEDUL_READY` |

> ⚠️ 时序依赖：`ktime::microsecond_polling` 要求时钟已注册（HPET/TSC），
> `i8042_init()` 必须排在时钟就绪之后；LED worker 需要调度器就绪。

## 6. LED 命令与 ACK 抑制（本次核心难点）

`0xED` 序列：写 `0xED` → 等 ACK(`0xFA`) → 写 mask → 等 ACK。

**问题**：ACK 从 `0x60` 出来，正常会走 IRQ → `i8042_cpp_enter` → 被当扫描码吞掉
（现 `feed_scancode_byte` 里虽有 `if(byte==0xFA||0xFE||0x00) return;` 兜底，但它不分
"命令 ACK"还是"设备自发字节"，且不告知命令等待方）。

**方案（学 `i8042_suppress_kbd_ack`）**：

- 命令期间置全局 `i8042_ack_capture` 状态；中断入口先判状态：
  - **capture 中**：字节交给命令等待方（写 `ack_slot` + 置位），**不喂** parser；
  - **否则**：正常 `feed_scancode_byte`。
- ACK 语义：`0xFA`=ACK；`0xFE`=NAK/重发（重试当前字节，最多 3 次）；`0xFC`=ERR。
- 用 `i8042_lock`（自旋）串行化，整体超时 `I8042_CTL_TIMEOUT`。
- **备选（更简但更粗）**：命令期间清 CTR.KBIE 关键盘中断，纯轮询读 ACK，完了再开。
  缺点：改 CTR 本身也要走命令引擎（鸡生蛋），且窗口内丢按键。

推荐 **ACK 抑制**方案（Linux 式），不依赖改 CTR、窗口内不丢键。

## 7. 中断路径改造

```cpp
extern "C" uint64_t i8042_cpp_enter(interrupt_token_t* token){
    uint8_t status = inb(0x64);
    if(!(status & 0x01)) return 0;              // OBF 未置：无数据
    uint8_t data = inb(0x60);
    if(status & (0x80 | 0x40)){ /* PARITY|TIMEOUT */ i8042_parser_error_count++; return 0; }
    if(status & 0x20) return 0;                 // AUXDATA：KBD-only，忽略
    if(i8042_ack_capture_active){ i8042_deliver_ack(data); return 0; }
    feed_scancode_byte(data);
    return 0;
}
```

## 8. 明确不做（与"只初始化到那一个模式"一致）

AUX/mouse 口、MUX、Set3、nontranslated、PnP/ACPI 探测(`i8042-acpipnpio.h`)、平台 quirk 表、
`i8042_install_filter`、suspend/resume reset、`i8042_bypass_aux_irq_test`。

## 9. 代码落点与分阶段实施

| 文件 | 改动 |
|------|------|
| `src/include/arch/x86_64/core_hardwares/i8042.h` | 新增 `i8042_ctrl` 常量命名空间（命令/状态/CTR 位）、L0 原语声明、LED API |
| `.../i8042/i8042.cpp` | 重写 wait / 命令引擎 / flush / selftest / controller_init / enable_kbd_port + ISR |
| `.../i8042/i8042_led.cpp`（新） | `i8042_set_leds` + `i8042_led_worker`（或并入 `i8042.cpp`） |
| `.../i8042/i8042_kshell.cpp` | 加 `kbdled` 命令；删「LED 不受维护」说明 |
| `.../i8042/CMakeLists.txt` | 若新增源文件需登记 |

分阶段（每阶段可独立编译/验证）：

- **P1** L0 端口原语 + 修 `wait_read/wait_write`（先修 D4/D5，行为风险最低）
- **P2** 命令引擎 + flush + selftest
- **P3** controller_init / enable_kbd_port + ISR 状态检查
- **P4** LED 命令 + ACK 抑制 + 软件锁键联动
- **P5** LED worker + `kbdled` kshell 命令
- **P6**（可选）typematic / keyboard id

> 进度（2026-09-19）：**P1–P5 已落地**。P1/P2/P3：端口原语+wait 修正 / 命令引擎+flush+selftest /
> controller_init+enable_kbd_port+ISR 状态检查。P4：`i8042_set_leds` + ACK 捕获（中断入口
> `i8042_ack_capture_active` 接管 ACK，不喂 parser）。P5：`i8042_request_led` + LED worker
> （spawn 挂 `kthread_ymir`，需 SCHEDUL_READY）+ 锁键跟随 + `kbdled` 命令。事件环与 char 环改用
> **FPA 分配 + 只读别名**（不再对 `.bss` 符号做 `v_to_phyaddrtraslation` 反查）。剩 P6（typematic/id）。

## 10. 测试清单

1. `kbdled` 手动切 caps/num/scroll；先 QEMU/TCG 验控制器自检，后物理机。
2. 物理按 Caps/Num/Scroll → 灯跟随（真灯只在物理机；QEMU 用抓 `0xFA` 验时序）。
3. 自检失败注入（拔键盘 / TCG）→ 不 panic。
4. 快速连打：按键与 LED 序列互不吞字节（ACK 抑制正确性）。
5. 回归：`kbdstatus` 的事件/字符计数与现基线一致。

## 11. 风险

- **XLATE 强制**：物理机 BIOS 通常已翻译，置位幂等；异常 BIOS 若非翻译，强制开启会把
  主机侧恢复为 Set1（正是我们要的），但需真机验证。
- **时钟可用性**：`microsecond_polling` 依赖 HPET/TSC 已注册 → init 顺序敏感。
- **调度器就绪**：LED worker 依赖 `GlobalKernelStatus>=SCHEDUL_READY`。

## 12. 失败策略：boot.cfg 两类键（行为控制 / 硬性要求）+ init_fatal

> **2026-11 更新**：`/boot.cfg` 的线格式已从二进制 blob 改为纯文本键值
> （见 `Docs/text_config_syntax_draft.md`）。本节下面的 `BOOT_CFG_KEY_*`
> 编号与 `apply_record` 形状**已作废**；键名 `require.i8042`、A/B 两类的
> 失败语义、`init_fatal` 出口仍然有效。新的注册表是
> `boot_cfg.h` 的 `BOOT_CFG_SCHEMA{name,type,owner}`。
>
> **2026-12-11 更新（覆盖 §12.4 / §12.6 / §12.8 的失败语义）**：i8042 业务初始化
> 已后移为调度器就绪后的一次性 kthread（见 `Docs/i8042_post_sched_bringup_draft.md`）。
> 失败一律**降级**，不再 `init_fatal` / `panic_v2`；`require.i8042` **彻底退役**
> （键名仍可解析，但无任何 halt/panic 副作用）。实体机缺 i8042 且前端本应落
> SCREEN 时改为霸屏提示并停机（见新草案 §6.4）。下面 §12.4/§12.6 的决策树
> 仅作为历史记录保留。

### 12.1 两类键（用户明确区分）

boot.cfg 的键分**两类**，语义与失败策略**完全不同**：

| 类别 | 内容举例 | 语义 | 不满足时 |
|------|----------|------|----------|
| **A. 行为控制** | `log_uart`/`log_gop`、`ymir_mode`、`kshell_frontend` | 偏好 / override，描述「想怎么跑」 | fail-safe：降级 / 保持编译期默认，**绝不 halt** |
| **B. 硬性要求** | `require_i8042`、`require_gop` … | 本次启动的**硬指标**，显式声明「必须成立」 | **boot fault（收尸）** |

**要点：要求是显式声明的，不从行为控制派生。** `frontend=screen` 只是「想用屏幕」，
i8042 缺了就按 A 类降级；只有写了 `require_i8042=1`，i8042 失败才 fault。

> 也因此 `kshell_v2_frontends.cpp` 的「无条件降级」是对的（A 类，降级即预期），不用改。

### 12.2 简单设计：就是 key-value，不上位图

用户明确：**不要位图抽象，key-value 就是最好的设计**。

- key：`require.i8042`（与现有键一致的**英语句点**分隔；C++ 枚举标识符才用下划线 `BOOT_CFG_KEY_REQUIRE_I8042`）；
- value：bool（0/1）。

```cpp
enum : uint16_t {
    // A. 行为控制  0x0001..0x00FF（现有）
    BOOT_CFG_KEY_LOG_UART = 1, ... BOOT_CFG_KEY_KSHELL_FRONTEND = 5,
    // B. 硬性要求  0x0100..
    BOOT_CFG_KEY_REQUIRE_I8042 = 0x0100,   // 表名 "require_i8042"
    BOOT_CFG_KEY_REQUIRE_GOP   = 0x0101,
    // 新增一律往后追加
};
```

### 12.3 boot_cfg_t：一个要求一个 bool，不用位图

```cpp
struct boot_cfg_t {
    // A. 行为控制
    bool        log_uart, log_gop;
    ymir_mode_t ymir;
    uint8_t     kshell_frontend;
    // B. 硬性要求（一个要求一个 bool；不进 blob，只在 kernel 内存）
    bool        require_i8042;
    bool        require_gop;
    // ...
};
```

`apply_record`：`case BOOT_CFG_KEY_REQUIRE_I8042: g_boot_cfg.require_i8042 = (value != 0); return 1;`

### 12.4 失败出口：init_fatal（不新造 boot_fault）

用户明确：**这种失败在跳入 `create_first_kthread` 之前，直接 `init_fatal` 就行**。
故**不新增** `boot_fault`/`boot_requirement` 头；直接复用现有 `init/init_fatal.h`：

- 把它的注释/归属从「init.elf 专用」**放宽为「boot 阶段通用」（init.elf + kernel 启动期）**；
- 实现不变（UART 裸写 LOC → cli/hlt，自包含、不依赖 kout）。

> 归因仍与 Panic 严格分野：拥持久运行时的 kernel 阶段才叫 Panic；跳入 kthread 前的
> boot 阶段只有一种结局——收尸。

### 12.5 新增/改动文件

| 文件 | 性质 | 内容 |
|------|------|------|
| `src/include/boot/boot_cfg.h` | 改 | 键 id 加 B 段；表加 `require_*`；`boot_cfg_t` 加 `bool require_i8042` … |
| `src/arch/x86_64/boot/boot_cfg.cpp` | 改 | `apply_record` 加 B 段 case |
| `src/include/init/init_fatal.h` | 改（注释） | 归属放宽为「boot 阶段通用」 |
| `src/arch/x86_64/core_hardwares/i8042/i8042.h/.cpp` | 改 | `i8042_probe()`/`i8042_init()` 返回 `KURD_t` |
| `src/arch/x86_64/boot/kinit.cpp` | 改 | 调用点：失败 → `require_i8042 ? init_fatal::halt(SRC_LOC()) : 降级继续` |

### 12.6 检查点决策树

```
KURD_t r = i8042_init();               // flush / selftest / controller_init / enable
if (error_kurd(r)) {
    if (g_boot_cfg.require_i8042) {
        init_printk("[i8042] required by boot.cfg but init failed — boot fatal");
        init_fatal::halt(SRC_LOC());   // [[noreturn]]
    }
    init_printk("[i8042] absent/failed; not required — degraded");
    // 降级：订阅者空转（无生产者，publish_seq 恒 0），不挂等
}
```

### 12.7 A 类降级目标：先降到 magic_port

用户指示：

- 目标是把老 kshell **替掉**（老 kshell 暂不谈）；
- `kshell_v2` 的**魔法断点前端**是目标形态（用户自己用时也加载 gdb 驱动）；
- 所以 **A 类降级先暂时降到 `kshell_frontend = CI_MAGICBP(3)`**；
- 待 kshell_v2 新（屏幕）前端就位，再把编译期默认从 magic_port 换成新前端。

→ 即：`BOOT_CFG_DEFAULT.kshell_frontend` 暂定 3（`none=0` → magic_port），
前端选择链里的「降级落点」也指向 `CI_MAGICBP`（能力不在时再退老 kshell）。

### 12.8 已确认（已落地）

1. **键名** = `require.i8042`（英语句点，与现有一致）。**2026-12-11 起退役**：
   仍可解析，但不再驱动任何失败出口。
2. **失败出口** = ~~`init_fatal`（不新造 `boot_fault`）~~ → **2026-12-11 改为降级**：
   只记录 `[i8042] bringup failed; degraded`，继续启动。
3. **降级落点** = `CI_MAGICBP`；`BOOT_CFG_DEFAULT.kshell_frontend` 已改为 `3`。
   （当前默认已是 SCRIPT；实体机缺 i8042 的霸屏路径见新草案 §6.4。）
