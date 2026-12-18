# /boot.cfg 三端统一（草案）

> 状态：**draft（已落地，待冷却）** —— 两跳代码提交已通过编译 + TCG 验证，
> 但尚未经历冷却期，仍按 draft 对待，不是契约
> 日期：2026-11-06
> 后续：2026-11-07 线格式改为 `boot_cfg_blob` v1，且 `BOOT_CFG_SCHEMA` 停止扩张；
> 见 §十（本节之前的"文本"口径只作历史）。
> 范围：第一改 —— 统一 init / kernel / panic 三端对 `/boot.cfg` 的读取来源与解析代码
> 关联：`Docs/text_config_syntax_draft.md`（语法本体，不变）

---

## 〇、设计方拍板（本轮）

1. **三端统一**：init.elf / kernel.elf / panic.elf 看到的是同一份 `/boot.cfg`
   清洗态文本，使用**同一套** schema、解析器、落地代码与 `boot_cfg_t` 布局。
2. **Phase 2.5 解包**：init 在 initramfs 原位锚定之后，立刻把 `/boot.cfg`
   **解包**到一段**按实际文件大小动态分配**的物理页里。
3. **全局唯一事实**：这段解包区是运行期唯一配置事实源；init / kernel / panic
   都只从它读。bbs 只交它的**物理地址 + 实际字节数**，不再交任何解析结果
   （包括 v9 的二进制卷 UUID）。
4. **不写死大小**：分配尺寸来自 `initramfs_lookup()` 返回的真实 `size`，
   不得用「固定 2 页 / 固定 8192 字节」之类的假设。
5. **不在 initramfs 原地读**：initramfs 内文件是首尾相接的打包数据，任何
   「按固定上限从原地读」的路径都可能越过文件边界、把相邻文件的内容读进来
   —— 这是信息泄露，也是三端读到的字节可能不一致的根源。

---

## 一、为什么必须解包，而不是原地放指针

| 方案 | 问题 |
|------|------|
| bbs 存 initramfs 内文件的原 PA | initramfs 生命周期不归任何一端；文件首尾相接，读取方稍有不慎就跨过边界；三端共享的「唯一事实」实际受整个镜像布局牵制 |
| 固定大小拷贝（如 2 页 / 8192B） | 与真实文件大小脱钩：尾部未初始化字节会暴露给读取方与全量转储；文件变大时静默截断，变小时浪费页 |
| **按实际 size 解包到专属页**（本方案） | 尺寸来自 `initramfs_lookup`；拷贝精确、尾部清零；页状态独立、生命周期明确；三端只认这一个 PA |

`TEXT_CFG_MAX_BYTES = 8192` 是**解析语法的合法上限**（`text_cfg.h`），不是
分配尺寸。解包时用它做合法性闸门：`size > TEXT_CFG_MAX_BYTES` = 拒绝，
不分配、不读；合法时严格按 `size` 分配与拷贝。

---

## 二、目标数据流

```
configs/boot.cfg.default（tracked 默认值，带注释）
        │  首次 clone / 手动删除时复制到 var/boot.cfg（存在则不覆盖）
        ▼
var/boot.cfg（本地/实机覆盖，带上注释；.gitignore 的 /var/）
   │ 构建期 initramfs-builder：去注释 / 规范化 / 按 key 字节序排序
   ▼
initramfs.img 内 /boot.cfg（清洗态，纯文本）
   │
   │  init Phase 2.5：
   │    initramfs_lookup("/boot.cfg") → (pa_in_img, size)
   │    npg = ceil(size / 4096)                  ← 按实际大小，不写死
   │    pa = page_allocator_v2::free_ram_explore(npg, 12)
   │    pages_set({pa, npg*4096}, panic_property)
   │    copy 精确 size 字节；末页剩余字节清零
   │    g_boot_cfg_pa / g_boot_cfg_size = 唯一事实记录
   │
   ├─ init.elf：直接从解包区解析（owner = INIT）
   ├─ Phase 4：bbs->boot_cfg_pa / boot_cfg_size 写入
   │
   ├─ kernel.elf：panic_v2_bbs() → bbs->boot_cfg_pa
   │              → PHYACC_VA(pa) → 同一套解析（owner = KERNEL）
   │
   └─ panic.elf：bbs 自指校验后 → vbase + boot_cfg_pa
                  → 同一套解析（owner = PANIC）
                  → panic_rfs / panic_dump 消费解析结果
```

`boot_cfg_t` 的每个实例仍落在各映像自己的 `.bss`（同名不同实例）；
「共享数据」指**同一份文本字节 + 同一份 schema + 同一份代码 + 同一套类型布局**，
不是跨地址空间的同一块可写结构体。

---

## 三、解包区（风水宝地）的落点与生命周期

### 3.1 分配时机

`init_boot_cfg_load()` 内部，Phase 2.5：

- 前置：`initramfs_mark_used()` 已完成、`page_allocator_v2::init()` 已可用
  （当前调用点 `src/init/init_init.cpp:660-666` 满足）。
- 先 `initramfs_lookup()` 拿文件 VA 与真实 `size`；
- `size == 0` 或文件缺失 → `PA = 0`，三端全部走编译期默认；
- `size > TEXT_CFG_MAX_BYTES` → 视为非法，`PA = 0`，不分配（打印 warn）；
- 合法 → `free_ram_explore(npg, 12)` 拿连续物理页；失败 → `PA = 0`，init
  自身也**不解析**（保持三端一致，而不是 init 有配置、kernel/panic 没有）。

### 3.2 页状态

`pages_set({pa, npg * 0x1000}, page_state_t::panic_property)`：

- `panic_property` 在 `panic_pmem` 的禁止分配表里，kernel / panic 的页分配器
  都不会回抢；
- pure view 来自 UEFI 内存图（`pages_alloc.cpp`），不按页状态过滤，因此这段
  仍会被铺进 panic 物理访问窗；
- 语义上它确实是 panic 世界要长期读取的资产，用 `panic_property` 不需要新增
  页状态枚举。

### 3.3 拷贝与清零

- 只拷贝 `size` 字节，不拷贝 initramfs 中紧随其后的任何字节；
- 末页 `[size, npg*0x1000)` 清零，避免把上一任页内容带进三端读取范围与
  全量转储；
- 拷贝完成后，init 自己的解析也**只读这块解包区**，不再读 initramfs 原地。

### 3.4 Phase 4 交接前的覆盖性检查

Phase 4 已铺好 panic 物理访问窗（`map_ram_window` / `pure_view`）后：

```cpp
if (cfg_pa == 0 || cfg_size == 0 ||
    !window_covers(pure_view, pure_count, cfg_pa, align_up(cfg_size, 0x1000))) {
    bbs->boot_cfg_pa   = 0;
    bbs->boot_cfg_size = 0;
    // 打一行 warn；panic 侧按"未配置"降级
}
```

kernel 侧读取前同样校验 `pa + size <= bbs->dram_top`，越界即按未配置处理，
绝不拿一个不可信 PA 去解码。

---

## 四、bbs ABI v10

`panic_bbs_t` 尾部变化：

```cpp
// ── v10：三端共享的 /boot.cfg 清洗态文本位置 ──
// Phase 2.5 解包出来的专属页；运行期唯一事实源。
// 0 = 未提供（缺失 / 非法 / 分配失败），三端一律走编译期默认。
phyaddr_t boot_cfg_pa;
uint32_t  boot_cfg_size;      // 实际字节数（0..TEXT_CFG_MAX_BYTES）
uint32_t  boot_cfg_reserved;  // 对齐保留，写 0
```

- 删除 v9 的 `panic_dump_volume_uuid[16]`：panic 自己从文本解析
  `panic.dump.target_volume_uuid`；bbs 不再交解析结果。
- `PANIC_BBS_VERSION` 9 → 10。
- v9 的 16 字节字段与 v10 的 `pa + size + reserved` 同为 16 字节，尾部偏移
  不变；`panic_stack_top` 等既有 `offsetof` 断言不受影响，但版本号仍必须
  严格 +1（语义已变）。

---

## 五、共享代码布局

### 5.1 新增：`src/utils/boot_cfg_core.cpp`

无平台依赖、无输出、无资产表、无堆：

```cpp
// 解析 + 按 schema 落地。所有键的 apply 分支只在这里存在一份。
// owner_mask 决定本映像消费哪些键（其余计 foreign）。
uint32_t boot_cfg_apply_text(const char* text, uint32_t size,
                             uint8_t owner_mask,
                             boot_cfg_t* out, boot_cfg_stat* stat);
```

- 内部持有静态 `text_cfg_view`（约 1.6 KiB），解析静默；
- `owner_mask` 命中：按 schema 类型解释，成功 `applied++`，失败 `invalid++`；
- 未命中：`foreign++`；
- schema 不存在：`unknown++`；
- `text_cfg_parse(..., require_sorted = true)` 的整份拒绝语义不变。

### 5.2 三端 loader 只保留「来源解析」

| 映像 | 文件 | 来源 | 入口 |
|------|------|------|------|
| init | `src/init/util/init_boot_cfg.cpp` | Phase 2.5 解包区（`g_boot_cfg_pa` 的窗口 VA） | `init_boot_cfg_load(ramfs_va)`：查文件 → 解包 → `boot_cfg_apply_text(..., INIT, ...)` |
| kernel | `src/arch/x86_64/boot/boot_cfg.cpp` | `panic_v2_bbs()->boot_cfg_pa` → `PHYACC_VA` | `boot_cfg_load()` → `boot_cfg_apply_text(..., KERNEL, ...)` |
| panic | `src/panic/panic_boot_cfg.cpp`（新增） | bbs 自指校验后的 `vbase + boot_cfg_pa` | `panic_boot_cfg_load(const panic_bbs_t*, vaddr_t vbase)` → `boot_cfg_apply_text(..., PANIC, ...)` |

三端都不再各自维护 `apply_entry` 的键分支；新增键只在 core 加一处。

### 5.3 构建

新增 OBJECT 库 `boot_cfg_core_module`（`src/utils/CMakeLists.txt`）：

```
boot_cfg_core.cpp + text_cfg.cpp
freestanding_module_flags
```

注入 init.elf / kernel.elf / panic.elf，保证三端是同一批 `.o`，而不是三次
独立编译（避免优化选项/宏差异带来行为漂移）。init 现有的
`text_cfg.cpp` 源文件条目随之移除；kernel 同步移除。

### 5.4 键归属调整

- `panic.dump.target_volume_uuid`：`BOOT_CFG_OWNER_INIT` → `BOOT_CFG_OWNER_PANIC`。
- init 不再解析它、不再在 Phase 4 做文本 → 二进制转换；看到它只计 `foreign`。
- `panic_rfs::probe()` / `panic_dump::run()` 改读 `panic_boot_cfg` 的解析结果，
  不再读 `bbs->panic_dump_volume_uuid`。
- `BOOT_CFG_OWNER_PANIC` 的注释从「预留」改为正式启用。

### 5.5 「共享数据」的边界

本方案共享的是：**文本字节、schema、解析/落地代码、`boot_cfg_t` 布局**。
每个映像仍只落地自己 owner 的键（既有 `foreign` 语义不变），因此三端各自的
`boot_cfg_t` 里只有自己关心的字段非默认。这是有意的：避免一个映像去解释
不属于它的键、把非法值计入自己的 `invalid`。
设计方已确认：**保持「只落地自己 owner 的键」**。三端统一只负责数据与代码
（同一份文本、同一套 schema/解析/落地），各自业务层消费什么键不强行拉平。
若将来要求三端落地完全相同的 `boot_cfg_t`，core 只需把 `owner_mask` 从
「是否落地」改成「是否计数」，语义另议。

---

## 六、失败语义（保持 fail-safe）

| 情形 | 解包区 | init | kernel | panic |
|------|--------|------|--------|-------|
| 文件缺失 / 空 | PA=0 | 默认 | 默认 | 默认 |
| size > 8192 | PA=0 | 默认 + warn | 默认 | 默认 |
| 分配失败 | PA=0 | 默认 + warn | 默认 | 默认 |
| 解析整份失败（dup / unsorted / charset…） | 有 PA | `status=err_*`，默认 | 同左 | 同左 |
| 单键类型错 | 有 PA | 丢该键，`invalid++` | 同左 | 同左 |
| Phase 4 覆盖性检查失败 | PA 清零 | 已解析的 init 仍按自己结果运行 | 默认 | 默认 |

---

## 七、提交拆分（每跳可编译）—— 已落地

1. **refactor：抽出 `boot_cfg_core`**（纯搬家，不改行为）
   init / kernel 的 `apply_entry` 合并进 core；两端仍从原入口取文本。
   这一跳结束后 `g_boot_cfg` / `g_init_boot_cfg` 的取值与现在逐键一致。
   提交：`32d9fee boot_cfg: 抽出三端共享的解析/落地核心`。
2. **feat：配置交接切到「文本 + PA」**（一个接口变更，必须原子完成）
   - bbs v10：删 `panic_dump_volume_uuid[16]`，加
     `boot_cfg_pa / boot_cfg_size / boot_cfg_reserved`；
   - init：Phase 2.5 动态解包、记录 PA/size，Phase 4 写 bbs；
   - kernel：`boot_cfg_load()` 改读 bbs PA；
   - panic：新增 `panic_boot_cfg`，`panic_rfs` / `panic_dump` 改读解析结果。
   三端共享同一份线格式，字段一删一加必须在同一跳切换，否则 v9/v10
   混用会读到语义不同的字节。按宪法 §7.1「同一接口签名改多处 = 一个 commit」
   处理，不拆成不可编译的中间态。
   提交：`d778f48 boot_cfg: 三端统一从 Phase 2.5 解包区读文本（bbs v10）`。
3. **docs：同步** `text_config_syntax_draft.md`、`panic_rfs_draft.md`、
   `panic_postmortem_arch_draft.md`、`text_cfg.h` 注释与本草案状态。

---

## 八、验证

- **构建**：`cmake --build build/kernel`（g++）零错误；源码内
  `make kernel.elf init.elf panic.elf ksymbols initramfs` 产物落源码根。
- **TCG 正常启动**（2026-11-06 实测）：
  - init：`boot.cfg: unpack pa=0x303000 size=844 pages=1`，
    `status=ok applied=19 foreign=6`（panic 键开始计 foreign）；
  - kernel：`status=ok applied=5 foreign=20`；
  - 25 键的归属与 schema 一致。
- **panic 冒烟**（`panic.mvp=1`，临时改 boot.cfg 后已恢复）：
  - panic 日志 `boot.cfg: pa=0x303000 size=844 status=ok applied=1
    foreign=24 unknown=0 invalid=0`；
  - `panic_rfs: mounted ns[2]`，证明文本 → UUID → 卷命中链路通；
  - 把该键删掉时 `panic_boot_cfg_target_uuid()` 返回 false，
    `panic_rfs` 打 `off (... unset)`，不 halt。
- **边界**：
  - 删除 `/boot.cfg` → 三端全部默认，`status=empty`；
  - 手工把镜像里的文本改成乱序 → 三端 `err_unsorted`，全部默认；
  - 构造 > 8192 字节文件 → 拒绝解包、warn、默认。
- **内存账本**：解包页状态为 `panic_property`；kernel 启动后该段不被
  FPA 分配；panic `mem:` 行里 `panic_property` 页数包含它。

---

## 九、设计方确认（已拍板）

1. **不抹 initramfs 里的原 `/boot.cfg`**：抹掉没有收益；运行期已无人读它，
   抹掉反而要牵动 initramfs 资产/校验语义。
2. **三端只落地自己 owner 的键**：各自业务层消费什么是业务层的事；
   unification 只负责数据与代码的统一（同一文本、同一 schema、同一 core）。
3. **不加 CRC**：第一改不着急；损坏由 `text_cfg` 的语法/排序校验暴露，
   位翻转属于更后面的独立议题。

---

## 十、后续演化（2026-11-07）：blob v1 + schema 停止扩张

> 本节只记后续事实，不回溯改写上文；上文是"文本 + schema 落地"那一跳的历史口径。

1. **线格式已换为 `boot_cfg_blob` v1**：镜像内是 `/boot.cfg.blob`；解析器是
   `src/include/boot_blob_praser.hpp`，三端落地入口是 `boot_cfg_apply_blob()`。
   上文 §二 的"清洗态文本"与 §五 的 `boot_cfg_apply_text` 仅作历史口径。
2. **`BOOT_CFG_SCHEMA` 停止扩张**（设计方 2026-11-07）：它是原语
   （`find_by_key` / `get_uuid` / `get_int`）不完善时期的过渡层。**新键不再登记
   schema**，消费方在使用点现场查：

   ```cpp
   blob_praser cfg((boot_cfg_blob_header*)va, &rc);
   blob_uuid u{};
   if (blob_praser::get_uuid(cfg, "kshell_log.target_uuid", &u)) { ... }
   ```

   - value 以 `'\n'` 结束、**不是 NUL 结尾**；
   - 只判存在用 `find_by_key()`，解析交给 `get_uuid` / `get_int`；
   - 值非法 / 缺失 / blob 校验失败由消费方自己给出具名拒绝状态。
3. **旧 schema 保留、不拆**：现有键与 `boot_cfg_t` / `boot_cfg_report()` 不动；
   不做的只是"为新键加 schema 行 + apply 分支"。
4. **代价**：新键不出现在 `boot_cfg_report()` 的 applied / foreign / invalid 统计里；
   这是接受的代价。需要可见性时由消费方在自己的状态输出里报（例如 `log status`
   的 `blob_status` / `guard_keys`）。
