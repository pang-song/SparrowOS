# 环境注入：顶层实体注入「回调表」范式（草案）

> 最终版 — 2026-11-15
> 状态：**draft，未落地**。适用范围**不限于 RavenFS**：这是 SparrowOS 内所有
> 「需要宿主能力、但核心必须世界中立」的顶层实体的统一注入方式。
> 设计方 2026-11-15 定调：*"以后的环境注入都走顶层实体注入环境结构体以及一大堆
> 回调的方式，这个范式极大可能会被迁移。"*

---

## 0. 一句话

**顶层实体（entity）构造时注入一个只读的 `env` 能力表；核心不再链接任何
`platform_*` 符号，也不再 include 任何世界头文件。**

“环境是实例的属性”，不是“可执行文件的属性”。

---

## 1. 为什么废弃符号注入

现状（`rfs_platform.h`）是四个自由函数，每个世界提供一个实现 TU，靠链接期符号
绑定。它能跑，但有四个结构性问题：

| # | 问题 | 具体后果 |
|---|---|---|
| 1 | 环境绑定在**可执行文件**上 | 一个镜像只能有一套环境：kshell 不能同时挂两个卷且各用不同预算/日志落点；宿主一个测试二进制不能跑两套后端 |
| 2 | 每个测试 TU 必须定义全套符号 | 无法按实例注入“第 5 次分配失败”；两套 mock 互相污染 |
| 3 | 分配失败走 `operator new` | init `__builtin_trap()`、panic `heap_halt()`、kernel `panic_v2()`；**“挂载时堆不够”= 打停机器**，不是错误码 |
| 4 | 依赖不可见 | 读 `rfs::mount` 看不出它要页、要堆、要时钟；加一个钩子要改 5 个 TU |

第 3 条是当前真实缺陷：`entity.cpp:62` 的 `new rfs::mount()`。

### 1.1 这笔债是怎么来的（时间线）

| 日期 | commit | 事件 | 当时应该做什么 |
|---|---|---|---|
| 2026-10-28 | `52ef7a7` | `rfs_platform.h` 随 W1 挂载基线出生，**只有 init.elf 一个世界** | N=1 时四个自由函数是合理选择，无需苛责 |
| 2026-10-31 | `228140c` | panic.elf 成为第二个世界 | **N=2 是唯一强制重审点**；实际只是又加了一个 TU |
| 2026-11-07 | `014e8e3` | kernel.elf 成为第三个世界 | 再错过一次；仍然只加 TU |
| 2026-11-15 | —— | 分配器要动态增长、要 2 TiB、要故障注入 | 注入面已经是硬需求，机制却还是 N=1 的 |

结果：4 个能力 × 4 份实现（init / panic / kernel / host），53 个核心调用点绑在
链接期符号上；`new rfs::mount()` 的 OOM 仍是 `trap / halt / panic`。

### 1.2 防止复发：两条硬规则

1. **N=2 规则**：任何注入面（平台钩子、日志出口、分配器、时钟）出现**第二个实现**
   时，必须停下来重审机制，而不是复制第二个 TU。N=1 时哪种写法都能跑，N=2 是唯一
   的强制检查点。
2. **架构门禁**：CI / 构建脚本断言核心 TU 里不出现 `platform_`（兼容层除外）。
   机制的退化必须让构建红，而不是靠 code review 的记忆。

---

## 2. 范式

```
                世界层（init.elf / panic.elf / kernel.elf / host）
                          │  工厂：env_init() / env_panic() / env_kernel()
                          │  返回 static const env（或栈上临时 env）
                          ▼
            ┌──────────── rfs_env_t（只读能力表，POD）────────────┐
            │ void* ctx                                          │
            │ pages_alloc / pages_free      （页框，带 PA）        │
            │ bulk / meta : rfs_mem_source  （只要 VA 的内存源）   │
            │ log / now                     （世界出口）           │
            └────────────────────────────────────────────────────┘
                          │ 构造时注入（一个指针）
                          ▼
                顶层实体（ravenfs_entity_t / 未来的 blk_entity_t …）
                          │ 内部存一份 const rfs_env_t*
                          ▼
                核心（mount / io / 分配器核心）
                          │ 只调 env->fn(env->ctx, ...)
                          ▼
                绝不再出现 platform_* 符号
```

### 三条铁律

1. **能力表不是状态垃圾桶**：env 只放 ops + 一个 `ctx`。所有状态放 `ctx`，或由
   被注入方自己持有。env 成员只增不减，≤ 8 项。
2. **只读、静态、按指针传**：工厂返回 `const rfs_env_t*`；构造后不改字段。
3. **可能失败的能力必须能失败**：返回 `bool` / `nullptr`；**绝不在回调里
   trap / halt / panic**。回滚责任在调用方。

### 2.1 本仓库已有的三种注入方式（2026-11-16 盘点）

| 范式 | 代表 | 耦合方式 | 多实例 | 多世界 | 失败语义 |
|---|---|---|---|---|---|
| **符号注入** | `rfs::platform_dma_alloc/free/log/time_now` | 链接期符号 | **否**（每镜像一份） | 每世界一个 TU | 可失败 |
| **虚接口注入**（ABC + 派生） | `nvme::platform`、`e1000e::platform`、`r8169::platform`、`timing::raw_time_counter` | 类型（基类） | **是**（controller 存 `platform*`） | init / kernel / panic 各一份派生 | 可失败 |
| **回调表注入**（本草案） | 拟用于 `rfs` | 数据（POD 函数指针） | 是 | 工厂返回 `static const env` | 可失败 |

事实核对：

- NVMe：`nvme::init_platform`（init）、`panic_platform`（panic）；kernel 用另一套
  `NVMe_Controller`，不走这份驱动。
- r8169：`r8169::init_platform`（init）、`r8169::kernel_platform`（kernel）。
- e1000e：只有 `e1000e::init_platform`（init）。
- 三者都把 `platform&` / `platform*` 存进 controller（`host_` / `plat_`），
  所以**多实例注入在驱动层已经成立**。

结论：

1. **驱动层不是符号注入**，已经是数据耦合的虚接口；`rfs` 是唯一的符号注入。
2. **不要**把驱动压平成 `rfs_env_t`：它们需要 `map_mmio/unmap_mmio/delay_us/
   fine_counter/timebase` 这类强类型、驱动专属能力，ABC 是合适的工具。
3. 真正该统一的是**公共能力的类型定义**。当前存在的重复：
   - 3 份 `struct dma_buffer`（nvme / e1000e / r8169）+ 1 份 `rfs::dma_mem`；
   - 3 份 `enum class log_level` + `rfs` 的 `platform_log`；
   - 2 份 `scan_platform` 的 `log` 签名逐字重复（`panic_nvme.cpp` 注释自己写了
     “两个基类的 log 签名逐字相同，一个 override 同时满足两边”）。
   应抽成一套 `sys_*_ops` 公共定义，让 `rfs_env_t` 与驱动平台**共用类型**，
   而不是每种方言各写一遍。
4. 驱动只提供 `dma_alloc`（物理连续）是**对的**：DMA 缓冲必须物理连续。
   FS 需要的是“只要 VA”的 `bulk` / `meta`，两类不能合并成同一个 `alloc`。

### 2.2 驱动为什么不改成回调表（2026-11-16 决策）

设计方问：*"虚函数本质也是函数指针，但函数指针直观啊"* —— 对 ABI 而言是的，
但两者**契约的归属**不同：

| | 虚接口（ABC） | 回调表（POD） |
|---|---|---|
| 分发表归属 | **每类型**一份 vtable，绑定在对象上 | **每实例**一份数据，可复制 |
| 部分覆写 | 需要为每种组合派生一个新类 | `cand = *real; cand.meta.alloc = fail_nth;` |
| 运行时拼装 | 只能换对象 | 可以逐字段替换/装饰 |
| 契约可见性 | 要翻 2–3 个基类头 | 一个结构体字面量列全 |
| 强类型/override 检查 | **有** | 无（漏填成员 = null，运行期才炸） |
| 调用点可读性 | `plat.dma_alloc(...)` | `env->pages.alloc(env->ctx, ...)` |

结论：

1. **回调表的优势集中在两处**：① 工厂里一眼看全契约；② 按实例**部分覆写**
   （故障注入）。这两点对 FS 成立，对驱动不成立——驱动的三个世界是固定手写的，
   没有运行时拼装需求。
2. **驱动的债是类型重复，不是分派方式**：3 份 `dma_buffer` + 1 份 `rfs::dma_mem`、
   3 份 `log_level`、2 份 `scan_platform::log` 签名。先把这些收成
   `sys_dma_buffer` / `sys_log_level` 一份定义即可，**不要**重写驱动。
3. **不要造全能 `sys_env_t`**：把 `map_mmio` / `delay_us` / `fine_counter` /
   `timebase` 塞进去就是 god-struct。驱动专属能力留在自己的 ABC 里。
4. 将来若出现**第四个驱动**，或驱动需要按实例注入失败做单测，再引入
   `sys_env_t` 作为**公共子表**（`platform` 内嵌/返回它），而不是压平整个接口。
5. 性能不是理由：vtable 间接调用 ~2 ns，相对 MMIO 的百纳秒级可忽略。

### 反模式（评审时直接打回）

- 把配置（容量、超时、策略）塞进 env —— 那是入参，不是能力；
- env 里放 `void*` 万能字段给业务乱用；
- 回调返回 `void` 然后内部 `halt`；
- 工厂返回**栈上** env（生命周期短于实体）；
- 核心保留“env == nullptr 就用全局默认”的后门（等于没注入）。

---

## 3. 契约

### 3.1 内存：两类，别混

| 源 | 语义 | 用途 | 失败 |
|---|---|---|---|
| `pages_alloc(bytes, align_log2)` | 页粒度、**物理连续**、清零、返回 `{va, pa, bytes}` | DMA scratch、需要 PA 的场景 | `false` |
| `bulk` (`rfs_mem_source`) | 只要 VA、大块、可跨页 | 位图副本、分配器 slab | `nullptr` |
| `meta` (`rfs_mem_source`) | 只要 VA、小对象、对齐 | mount、slice 数组、控制块 | `nullptr` |

`rfs_mem_source` 的形状（分配器核心只认这个，不认识 `rfs_env_t`）：

```cpp
struct rfs_mem_source {
    void*  ctx;
    void*  (*alloc)(void* ctx, uint64_t bytes, uint64_t align);
    void   (*free)(void* ctx, void* p, uint64_t bytes);
};
```

对齐参数 `align` 是字节数，必须是 2 的幂；`pages_alloc` 用 `align_log2`（与
`FreePagesAllocator::alloc` / `page_allocator_v2` 的口径一致，省一次换算）。

### 3.2 所有权与生命周期

- **谁 alloc 谁 free**；实体析构必须把自己拿到的全部归还（含 slab）。
- env 本身不持有内存；它指向的静态状态由世界层保证活到进程结束。
- 实体可以保存 `const rfs_env_t*`，但**不得**保存工厂返回值的副本（POD 指针除外）。

### 3.3 线程

env 回调**不承诺线程安全**；串行化由调用方负责（FS 用 `fr > extent > slice` 锁序）。
如果某个回调内部要加锁，它必须处在锁序的最底层，并在文档里写明。

### 3.4 日志与时间

- `log(ctx, fmt, ...)`：varargs；允许格式化；不要求可重入；成员必须带
  `__attribute__((format(printf, 2, 3)))` 保住编译期格式检查。
- `now(ctx, wall_clock_point_t*)`：一次调用 = 一个相干瞬间；`posix_s == 0` = 无时钟。

### 3.5 ABI

树内静态链接，暂不做版本号；但字段**只允许尾部追加**，不重排。若将来跨镜像/插件，
再加 `uint32_t abi_version` 与 `uint32_t struct_size`（放在最前）。

---

## 4. RavenFS 的落点（第一个迁移对象）

### 4.1 头文件

```
src/include/init/ravenfs/rfs_env.h      ← 新：POD + 函数指针，世界中立
src/include/init/ravenfs/rfs_platform.h ← 保留，降级为兼容层（薄适配器）
```

`rfs_env.h` 只 include `<stdint.h>` 与 `util/wall_clock.h`，**不** include
`FreePagesAllocator` / `page_allocator_v2` / `kpoolmemmgr` / `printk`。

### 4.2 驱动签名

```cpp
ravenfs_entity_t(blk::device* dev, const rfs_env_t* env, int* res);
```

`dev` 是**借入的设备**，`env` 是**借入的能力表**；两者的生命周期都必须覆盖实体。
`env == nullptr` → `RC_ERR_STATE`（不设默认环境）。

### 4.3 各世界工厂

| 世界 | 工厂 | pages / bulk 来源 | meta 来源 | log / now |
|---|---|---|---|---|
| init.elf | `rfs_env_init()` | `page_allocator_v2` | `init_heap::alloc`（2 MiB） | `init_printk` / `init_time_now` |
| panic.elf | `rfs_env_panic()` | `panic_pmem_alloc` | panic 堆（16 MiB） | panic 控制台 / `panic_time_now` |
| kernel.elf | `rfs_env_kernel()` | `FreePagesAllocator`（`kernel_pinned`） | `kpoolmemmgr_t::kalloc/kfree` | `printk` / `ktime` |
| host 测试 | `rfs_env_host()` | `aligned_alloc` | `malloc` | `printf` / `CLOCK_REALTIME` |

工厂返回 `static const rfs_env_t`，`ctx` 可为 `nullptr`。

### 4.4 迁移阶段（每阶段独立可编译、可测）

| 阶段 | 内容 | 风险 |
|---|---|---|
| E1 | `rfs_env.h` + 四工厂；`entity/mount/io` 收 `const rfs_env_t*`；log / now / pages 走 env；旧 `platform_*` 留薄适配器 | 70 余处机械替换；一次提交内完成，避免半迁移 |
| E2 | 分配器核心吃 `env->bulk`；fr / blk_slice / extent 改**可增长 slab 池**（见 allocator draft §5.3） | 锁内增长、失败面、锁序 |
| E3 | `mount` / `iplane` / `dentry` 的 `new[]` → `env->meta`；`new rfs::mount()` → placement new | 失败面从 trap 变成 `RC_ERR_STATE` |
| E4 | ~~锁进 env~~ → **不做**：锁走链接期钩子（§5，2026-11-18 定案） | 无 |

E1 期间允许 `platform_*` 与 `env` 并存；**E1 结束时**，核心 TU 里不允许再有
`platform_*` 调用（用 `grep` 做验收）。

---

## 5. 锁：**不进 env**，保持链接期钩子（2026-11-18 定案）

`kmutex` / `krwlock` 需要**真实存储**，而 `blk_slice` 要求每片内联一把，不能靠
一次分配。三种候选：

| 方案 | 做法 | 代价 |
|---|---|---|
| a | env 给 `alignas(64) uint8_t storage[128]` + ops 表 | env 里出现存储几何；每个世界（含每个宿主测试）都要填一张表 |
| b | **链接期钩子**：本层给存储，每个镜像链接恰好一份实现 TU | 按世界分叉，但只在锁这一处；漏 TU 是链接期错误 |
| c | 锁对象走 `env->meta_alloc` | 每片多一次分配 + 多一个失败面；片锁在 init 期拿，可接受 |

**定为 b**（设计方 2026-11-18：*"还是维持 b，因为有睡眠锁的环境可难找，恐怕 b
钩子更友好"*）。

理由：

1. 锁与 heap 不同 —— 它要「对象存储 + 就地构造」，env 表只能把存储几何
   （bytes/align）或 `create/destroy` 句柄塞进来，两者都不比链接期钩子简单。
2. 有可睡眠锁的世界只有 kernel；init / panic / 宿主测试都在给「没有锁」写样板，
   注入面的收益接近零。
3. 失败形态：env 表漏填 = 运行期空指针、静默退化；钩子漏 TU = 链接期未定义符号。
   后者才守得住「kernel 不会静默用空锁」。

落地：`src/include/init/ravenfs/rfs_lock.h` 给 `rfs_mutex` / `rfs_rwlock` 的
固定字节存储与钩子声明；实现分四份（init/panic = no-op、kernel = kmutex/krwlock、
宿主 = std 锁），**不得进 `ravenfs_module`**（kernel.elf 也链它）。详见
`Docs/ravenfs/allocator_port_wheels_draft.md` §7。

---

## 6. 迁移到其他子系统的检查清单

- [ ] 该子系统的**顶层实体**是谁？构造参数里已经有 `dev` / `ctx` 吗？
- [ ] 它现在 include 了哪些世界头？逐个映射成 ops（页 / 堆 / 日志 / 时间 / 中断 / DMA）。
- [ ] 哪些是**状态**（→ `ctx`），哪些是**能力**（→ ops）？
- [ ] 每个可能失败的 ops，失败面在哪里回滚？有没有中途 `halt`？
- [ ] 析构是否把 alloc 全还清？有没有“进程结束再说”的泄漏？
- [ ] 有没有隐藏全局状态（静态变量、单例、符号）？有就先拆。
- [ ] 测试能否**按实例**注入失败（例如第 N 次 alloc 返回 null）？

---

## 7. 验收（E1 完成时）

1. `grep -rn "platform_" src/init/ravenfs src/fs/rfs_kshell/rfs_trimmed_state.cpp`
   只剩兼容层与注释；
2. 三个世界 + 宿主自测用各自的 `rfs_env_*()` 工厂，同一份核心 `.o` 链接通过；
3. 宿主测试能构造“第 N 次 meta_alloc 失败”的 env，`ravenfs_entity_t` 返回
   `RC_ERR_STATE` 而不是 trap；
4. 同一测试进程内可同时存在两个实体，各用不同 env（单元测试断言互不干扰）；
5. freestanding 编译：核心 TU 不因 `rfs_env.h` 引入宿主头。

---

## 8. 未决

1. ~~锁方案 a / b / c~~ → 已定案 b（§5）。
2. `rfs_page_mem` 与现有 `rfs::dma_mem` 是否直接合并（建议合并并更名，避免两套同形结构）。
3. env 是否允许 `ctx == nullptr`（建议允许，要求各回调自己处理）。
4. 是否现在就把 `abi_version` / `struct_size` 放进去（当前倾向前，但会破坏“纯函数指针表”的干净感）。
5. `env` 的所有权：世界层静态 vs 实体复制一份（当前倾向静态 + 借用）。
