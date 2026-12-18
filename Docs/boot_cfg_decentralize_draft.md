# boot.cfg 去中心化（弑 g_boot_cfg）设计草案

> 草案 — 2026-12-11
> 性质：`_draft.md`（HISTORIAN.md 口径）——讨论期唯一记录载体，允许随意覆盖，
> **不是契约**。过 编译 + 测试 + 冷却 三关后才改名 `_spec.md`。
> 前置文档：`Docs/boot_cfg_three_world_unification_draft.md`（文本 → blob v1 的沿革）
> 决策记录：见本仓 commit message（设计方反馈原文 + 修正理由）

---

## 一、动机（设计方 2026-12-11）

现行默认路径是**绕路**：为了取一个旋钮，要把一堆风马牛不相及的字段融进一个
`boot_cfg_t` 大结构体，再经 `BOOT_CFG_SCHEMA` 查表、`apply_entry` 落地、
消费方读全局字段。设计方判定这不符合直觉。

**目标：完全去中心化。** 每个模块要查旋钮时：

1. 现场拿字符串 key 调 `find_by_key()`；
2. 现场看返回的 value 字符串地址（指向 blob 内部，`'\n'` 结尾、非 NUL）；
3. 现场自己解析 + 现场自己给默认值 + 现场自己做范围校验。

`g_boot_cfg` / `boot_cfg_t` / `BOOT_CFG_DEFAULT` / `BOOT_CFG_SCHEMA` /
`boot_cfg_core.cpp::apply_entry` 全部拆除。`boot_cfg_report()` 整行删除。

### 设计方拍板（2026-12-11，三问三答）

| # | 问题 | 拍板 |
|---|------|------|
| 1 | 编译期默认值放哪 | **就地写在消费点**。一个旋钮的类型 / 范围 / 默认 / 语义全在唯一的读取处，无从漂移 |
| 2 | `boot_cfg_report()` 统计行 | **整行删掉**。三端各自在消费点报自己的键状态，启动期不再有统一汇总行 |
| 3 | 改动节奏 | **四段式系列 commit**（见 §六），每跳可编译、可跑 TCG |

---

## 二、并发安全审计（2026-12-11）

设计方要求：blob 上盘后只读，每个世界放一个已构造的 `blob_praser`，
适时构造、自己解析；只读性质 ⇒ 不需要锁。**若现在的 `blob_praser`
做不到并发安全就要整改**——原始数据完全静态，必须做到。

### 审计结论：查询路径本身已经是干净的

| 检查项 | 结果 | 证据 |
|---|---|---|
| 全局可变状态 | **零** | `boot_blob_praser.cpp` namespace 内只有 `constexpr` 与纯函数；`fnv1a64` 仅作 `validate` 内局部变量（:133 / :142） |
| 类内 `mutable` / static 数据成员 | **无** | `boot_blob_praser.hpp:124-134` 全是普通成员 |
| 查询接口 const 性 | **全 const** | `find_by_key(const char*) const`、`entry_at(...) const`、`count() const`、`ok() const`；`get_int` / `get_uuid` 吃 `const blob_praser&` |
| 构造是否写 blob | **不写** | `validate` 内 `const boot_cfg_blob_header& h = *base;`（:100）之后纯读 |
| blob 字节写者 | **仅 init 单线程一次** | `init_boot_cfg.cpp:85-88` `memmove` + 尾部清零；页标 `panic_property`，此后再无写者 |

⇒ **N 个核并发 `find_by_key` 同一个已构造实例 = 安全，确实不需要锁。**

---

## 三、整改四项（R1–R4）

共享已构造实例之前，必须先做这四条。

### R1 — 删掉 `char* find_by_key(char*)` 非 const 重载（真隐患）

- 位置：`boot_blob_praser.hpp:68` / `boot_blob_praser.cpp:246`
- 问题：返回指向 blob 内部的 `char*`，而 blob 页是 **RW RAM**（不是只读映射），
  调用方写得进去。共享实例下，一个写者 = 全体读者的数据竞争。
- 事实：**全仓零使用者**——所有调用点 key 都是 `const char*`，走 const 重载。
- 处置：删除。顺带消掉 `boot_cfg_core.cpp:278` 的 `const_cast`。

### R2 — 构造函数 / `validate()` 改吃 const 指针

- 位置：`blob_praser(const boot_cfg_blob_header*, int*)`、`validate(const boot_cfg_blob_header*, ...)`
- 问题：实现里从没写过 blob，但**签名允许写**——「只读」目前是注释承诺，
  不是编译期保证。
- 处置：全部 const 化；成员 `file` 一并改 `const uint8_t*`。
  于是解析器**只持有指向 blob 的 const 指针**，连误写都做不到。

### R3 — `check_res` 声明序垫底 + 构造时机纪律（唯一真正的并发风险）

- 问题：`check_res` 在类里**声明第一个**（`hpp:125`），但**赋值在构造函数体
  最后一行**（`cpp:91`）。靠 x86 TSO「后写的 store 后可见」成立，但这是**碰巧**：
  编译器理论上能把 `check_res = rc` 重排到 `file_bytes = fb` 前面（两者独立、
  都是普通 store）。发布瞬间读者可能看到 `check_res == ok` 却读到旧的 `key_count`。
- 处置（两层，缺一不可）：
  - **代码层**：`check_res` 挪到类的**最后一个成员**，让「状态就绪」在声明序上
    真的垫底；
  - **纪律层**：**构造发生在单线程 boot 点，之后才发布**。

| 世界 | 构造点 | 单线程？ |
|---|---|---|
| init | `init_boot_cfg_load()`（`src/init/init_init.cpp:661`） | ✅ |
| kernel | `boot_cfg_load()`（`src/arch/x86_64/boot/exec_env_prepare.cpp:108`） | ✅ 远早于 AP bring-up |
| panic | `panic_boot_cfg_load()`（`src/panic/main.cpp:206`） | ✅ panic.elf 是 BSP 独舞、从不启 AP（`src/panic/` 内无 start_ap/smp 路径）；即使 kernel 侧 AP 仍在跑，它们执行的是 kernel 镜像、读的是早已加载完成的 `g_boot_cfg`，与 panic 实例无交集 |

AP / 线程都是这些点之后才存在的，「构造完成 → 发布指针 → 后面才有多核」
天然是 happens-before，**不需要任何原子操作或锁**。

### R4 — `#PF` 趟雷不能落到查询点

- 构造函数故意把整段 `file_bytes` 读一遍（`cpp:131-138`，注释写明
  「映射缺页就在这里 #PF」）。
- 若按字面的「适时构造 = 首次查询时构造」，这个 #PF 会落在中断上下文 /
  panic 半路 / 两个 AP 同时首次查询——那才是真麻烦。
- 处置：**「适时」的定义 = boot 点构造一次，查询点只读。** 趟雷留在单线程、
  映射刚就绪的时刻。

---

## 四、落地形状

### 4.1 每端一个已校验视图

```cpp
// 每端一个 .cpp
namespace {
// .bss 生内存（宪法 §3.4 禁全局 C++ 构造函数）
alignas(blob_praser) static uint8_t g_cfg_store[sizeof(blob_praser)];
}
const blob_praser* g_cfg_view = nullptr;   // 最后发布

void boot_cfg_open(...) {                   // 单线程 boot 点调一次
    int rc = 0;
    auto* p = new (g_cfg_store) blob_praser(hdr, &rc);
    g_cfg_stat.status = (uint8_t)rc;        // 失败也发布：p->ok()==false → find 恒 nullptr
    g_cfg_view = p;                         // ← 唯一发布点，必须在最后
}
```

- 先例：`src/utils/vfb.cpp:40 / 186` 一模一样的 `.bss + placement new`。
- ⚠️ `-fno-threadsafe-statics`（宪法 §1.3）→ **不能**用函数内
  `static blob_praser x(...)`（会引 `__cxa_guard`）。必须显式 bring-up，
  与 `NVMe_Controller::pre_init` / `kpoolmemmgr_t::Init` 同一路数。

### 4.2 并发契约（写进 `boot_blob_praser.hpp` 头注）

1. blob 字节在构造之后只读；唯一写者是 init 解包期的单线程 `memmove`，
   发生在任何构造之前。
2. `g_cfg_view` 非空 ⇒ 该实例已**完整构造**（构造点单线程，发布在最后）。
3. `find_by_key()` 返回值指向窗内只读字节，映射由 `panic_property` 页 +
   全局 `main_window_vbase`（`PHYACC_VA`）保证恒在；**不得跨窗口重映射缓存**。
4. 查询接口全 const、无 static 可变状态 ⇒ 多核并发读共享实例安全，无需锁。

### 4.3 消费点形状

```cpp
// 冷旋钮：现场查、现场解析，默认值就地
int mode = 1;                                    // 默认值 = 消费点自己的一行
if (const char* v = cfg_view()->find_by_key("panic.dump")) {
    int x = 0;
    if (blob_praser::get_int(*cfg_view(), "panic.dump", &x) && x <= 1) mode = x;
}
```

三个薄助手兜住「类型 / 范围校验散落」的代价（避免每个消费点手写有界比较）：

```cpp
bool knob_bool(const char* key, bool dflt);
int  knob_int (const char* key, int dflt, int lo, int hi);   // 越界/缺失 → dflt
bool knob_token(const char* key, const char* const* allowed, int n, int* out);
```

### 4.4 热旋钮的两种形态（都不是中心化）

高频路径（每 printk / 每中断）读的旋钮，按「是否值得引入模块私有可变状态」二选一：

- **init 侧 `init_printk`**：保留 `init_printk_set_uart/gop` 的 push 形态——
  在 `init_boot_cfg_load()` 里 `knob_bool` 一次、推进 printk 模块的私有 flag。
  这是模块私有缓存（§4.4 原口径），不是中心化。
- **kernel 侧 `init_printk`**：采用**每行现场查询** `log.uart` / `log.gop`。
  单次 `find` ≈ 5 次比较，被 UART/GOP 的 I/O 淹没；换来的是**零共享可变状态**
  ——无需缓存、无需发布协议、天然无锁，这正是去中心化要去掉的负担。

判据：缓存与否看「省下的比较」是否值得「多一个共享可变状态」。I/O 密集的路径
不值得，纯计算密集且调用极频繁的才考虑模块私有 flag。

---

## 五、连带账（已知代价，接受）

1. **`owner` 概念消失**。`BOOT_CFG_OWNER_INIT/ KERNEL / PANIC` 原本是记账装置
   （不是安全边界——三端读的是同一份 blob）。拆除后谁都能查任何键，
   「这键是谁的」不再有登记。例如 `panic.dump.target_volume_uuid`
   由谁读谁自己负责。
2. **`boot_cfg_report()` 拍板删除**。`applied / foreign / unknown / invalid`
   四个计数器随 schema 一起消失；`status`（`err_magic` / `err_file_checksum`
   这类）也并入各消费点自己的状态输出（如 `log status` 的 `blob_status`）。
3. **schema 里登记的 25 个键**全部改为消费点现场查，键名本身不变
   （`configs/boot.cfg.default` 不动）。
4. **`boot_cfg_core.cpp` 整文件删除**（`apply_entry` / `token_is` / `parse_sink`
   / `copy_path` 这些类型解释助手随之消失，语义上移到各消费点）。

### 已知但本系列不改（拆改分离，§7.2）

- `value_begin_of_record()`（`cpp:388-395`）无界扫描 `while (*p != '=' && *p != '\0')`，
  与有界的 `key_len_until_equal()` 不对称。当前由 `check_res == ok` 前置条件
  兜住（构造期 `validate_key_records` 已保证每条记录有 `'='`）。
  属防御性缺口，非并发问题，**不掺进本系列**。

---

## 六、四段式系列 commit（宪法 §7）

| 段 | 内容 | 判据 |
|---|---|---|
| ① | **整改 `blob_praser` 本身**：R1 删 `char*` 重载、R2 const 化、R3 `check_res` 垫底 + 头注并发契约。零行为变化 | g++ 编译零错 + TCG `RESULT=KSHELL` |
| ② | **加三端 `g_cfg_view` + `knob_*` 助手**（只增不改，旧路径照跑） | 同上，`boot_cfg_report()` 仍在 |
| ③ | **逐世界迁移消费点**：init → kernel → panic 三个 commit，每迁完一个世界删掉该世界的 `g_*_boot_cfg` 读点 | 每跳编译 + TCG |
| ④ | **拆除**：删 `BOOT_CFG_SCHEMA` / `boot_cfg_t` / `BOOT_CFG_DEFAULT` / `boot_cfg_core.cpp` / `boot_cfg_report()` | 同上 + `kshell-ci/run-script.sh` 一轮只读 CI |

**顺序理由**：先整改原语（①）→ 再引入新通路（②）→ 再搬家（③）→ 最后拆旧（④）。
符合 §7.2「重构不掺功能、功能不掺重构」：①② 是纯新增/纯整改，③ 是纯搬家，
④ 是纯拆除。任何一跳失败可单独 revert，不连带丢别的改动。

**未坐实项**：无。（panic 世界已坐实：`panic.elf` 是 BSP 独舞、从不启 AP。）

---

## 七、验证

### 段①（2026-12-11）

- `cmake --build build/kernel` 零错误，`kernel.elf` + `init.elf` 链接成功。
- `scripts/build_image.sh` 成功产出 `out/human/` 三大件。
- `dev_tools/tcg-trace/tcg-trace.sh --stop-on 'PANIC|##KSH_READY##|#WF#'`：
  `RESULT=KSHELL REASON=MATCH`（5 s 命中 `##KSH_READY##`）。
- 行为未变：本次 `boot.cfg` 为 `log.uart=0`，故内核 `boot_cfg_report()`
  汇总行本就不入串口；init 解包行 `boot.cfg: unpack pa=0x303000 size=619`
  照常出现，blob 校验 / 落地路径与改造前一致。
- 另修一跳：`fpu_xstate.h` 缺 `arch/x86_64/abi/base.h` include（2907cdc 遗漏），
  单独一笔修复（见 git log），与本系列解耦。

### 段②（2026-12-11）

- 新增 `blob_praser::find(key, &value, &len)`：有界返回 value 切片（不含 `'\n'`），
  不依赖 NUL，是去中心化消费点的主入口。
- 新增 `boot/boot_cfg_view.h` + `boot_cfg_view.cpp`（`boot_cfg_view_module`，
  三端同链）：`knob_bool / knob_int(cfg,key,lo,hi,&out) / knob_token`。
  失败一律返回 false 且不写 `*out`——默认值仍归消费点。
- 三端各挂一份已校验只读视图（`.bss` + placement new，构造点 = 各自 load 入口）：
  - kernel `boot_cfg_view()`（`src/arch/x86_64/boot/boot_cfg.cpp`）
  - init `init_boot_cfg_view()`（`src/init/util/init_boot_cfg.cpp`）
  - panic `panic_boot_cfg_view()`（`src/panic/panic_boot_cfg.cpp`）
- 旧路径照跑：三端仍调 `boot_cfg_apply_blob()`（段②临时双解析，段④拆除）。
  先做 `file_bytes` 越界检查再构造，避免构造期趟雷越界。
- 验证：`cmake --build build/kernel` 零错误（`kernel.elf` / `init.elf` / `panic.elf`
  全链成功）；`scripts/build_image.sh` 成功；TCG `RESULT=KSHELL REASON=MATCH`。

### 段③（2026-12-11，逐世界迁移消费点）

**③-1 init 世界**：`leave_with_log.cpp` / `init_boot_cfg.cpp` 不再读
`g_init_boot_cfg`，改 `init_boot_cfg_view()` + `knob_bool` / `find()`。
- `init.leave_with_log` / `.dump_full_ram` / `.row_hammer_attackt_reasearch`
  现场 `knob_bool`（默认 false）；`.target_partition_uuid` 现场 `find()` 取切片、
  按 36 字符上限拷贝（不再假设 NUL）。
- `init.uart` / `init.log.gop` 改为「有键才覆盖」：无键保持 printk 模块的编译期
  初值 `INIT_LOG_UART` / `INIT_LOG_GOP`（旧 baked 默认恒 true 会冲掉它）。
- 顺手修正 stale 注释：init 不消费 `panic.dump.target_volume_uuid`。
- 验证：编译零错误；TCG `RESULT=KSHELL REASON=MATCH`。本配置 `leave_with_log=0`，
  实测走的是「knob_bool 命中 0 → 早退」分支（键存在时取值链路已覆盖）。

**③-2 kernel 世界**：全部消费点不再读 `g_boot_cfg`，改 `boot_cfg_view()` + `knob_*`。
- `kshell_v2_script.cpp`：`kshell.script.*` 在工厂构造时一次性解析并固化进 `script_ctx`
  （路径进模块私有静态缓冲 `s_path`、新增 `job_wait_ms` 字段）；运行期每行命令只读
  ctx，不再查 blob。
- `kshell_v2_frontends.cpp`：`kshell.frontend` 现场 `knob_int(0,4)`，默认 4。
- `spdb_frontend.cpp`：三键互锁改现场取值；driver / MAC 用 `knob_text` 进本地缓冲；
  handshake 的 retries / timeout 现场 `knob_int`。
- `init_printk.cpp`（每次打印都读 log.uart/log.gop）：采用**每行现场查询**而非模块
  私有缓存——单次二分查找被 UART/GOP 的 I/O 淹没，且避免重新引入共享可变状态
  （这正是去中心化要去掉的东西；deviation 记于 §4.4）。
- `pt_blackbox.cpp` / `local_processor_manage.cpp` / `kinit.cpp` / `kthread_ymir.cpp`：
  一次性读点，现场 `knob_int` / `knob_bool`。
- 验证：编译零错误（kernel/init/panic 全链）；TCG `RESULT=KSHELL REASON=MATCH`。
  本配置 `kshell.frontend=1`（screen）、`ymir.mode=0`（NORMAL），实测覆盖
  frontend 选择 / ymir 分支 / log 后端三条主链路。

**③-3 panic 世界**：`panic_boot_cfg.cpp` 的两个访问器改为现场查询。
- `panic_boot_cfg_target_uuid()`：现场 `find("panic.dump.target_volume_uuid")`
  取切片 → 有界拷进本地缓冲 → `uuid::parse_text`（blob 的 value 非 NUL 结尾）。
- `panic_boot_cfg_dump_mode()`：现场 `knob_int("panic.dump",0,1)`，默认 0。
- 验证：编译零错误、`panic.elf` 链接成功；TCG `RESULT=KSHELL REASON=MATCH`
  （本次不触发 panic，故 panic 运行期路径为「编译+链接」覆盖；两个访问器只是
  已由 init/kernel 实测过的 `knob_*` / `find` 语义的薄包装）。

**panic 运行期实证（2026-12-11，空指针注入）**：用 SCRIPT 前端跑
`kvread 0 8` 触发 kernel #PF → `panic_v2` → panic.elf，串口实测：

```
boot.cfg: pa=0x303000 size=796 dump=0
rfs: finding 5fadc092-6eec-4020-a955-d4a00711776c among 5 raw namespace(s)
rfs: nvme2n1: bs=4096 magic=1 version=0 uuid_match=1 ... mounted
panic_dump: off (panic.dump=0)
panic_rfs: unmounted (dma pages returned=259)
```

即 `panic_boot_cfg_target_uuid()`（`find` 36 字符 UUID → 本地缓冲 → `uuid::parse_text`）
与 `panic_boot_cfg_dump_mode()`（`knob_int`）均在真实 panic 世界跑通；UUID 命中真实
RavenFS 卷。测试用临时把 `panic.dump` patch 成 0（否则会触发全量 8 GiB 转储），
脚本与 initramfs 改动均未入库，验证后已还原。


### 段④（2026-12-11，拆除）

- 删除 `src/utils/boot_cfg_core.cpp`（`apply_entry` / schema 落地整条链）。
- `boot/boot_cfg.h` 收敛为「枚举 + 文本上限常量 + `boot_cfg_view()` / `boot_cfg_load()`」；
  删除 `BOOT_CFG_SCHEMA` / `boot_cfg_key_spec` / `BOOT_CFG_VAL_*` / `BOOT_CFG_OWNER_*` /
  `boot_cfg_t` / `BOOT_CFG_DEFAULT` / `boot_cfg_stat` / `boot_cfg_apply_blob` /
  `boot_cfg_status_name` / `boot_cfg_report`。
- 三端 load 入口只保留「构造并发布视图」：`boot_cfg_load` / `init_boot_cfg_load` /
  `panic_boot_cfg_load` 返回 1/0（视图就绪与否）。
- `rfs_log_backend.cpp` 改为复用 `boot_cfg_view()`，不再各自 new 一份 blob_praser
  （消灭最后一处重复解析）。
- CMake：`boot_cfg_core_module` 与 `boot_cfg_view_module` 合并为后者
  （`boot_blob_praser.cpp` + `boot_cfg_view.cpp`），三端各删一行 core_module。
- `text_cfg.cpp` 退出三端镜像（宿主 `boot_cfg_blob_builder` 仍用它，不受影响）。
- 验证：`cmake --build build/kernel` 零错误（kernel/init/panic 全链，kernel.elf 体积
  从 ~17.48 MB 略降）；`scripts/build_image.sh` 成功；TCG `RESULT=KSHELL REASON=MATCH`；
  `dev_tools/kshell-ci/run-script.sh --script /scripts/smoke.txt` → `status=OK cmds=7 failed=0`。

**系列收束**：四段全部落地，`g_boot_cfg` / `boot_cfg_t` / schema / report 已不存在；
旋钮访问 = 现场 `boot_cfg_view()` + `knob_*`，一行一个旋钮（键名 + 默认 + 范围）。






