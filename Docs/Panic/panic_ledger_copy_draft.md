# panic 页框账本副本（方案 A）设计草案

> 最终版 — 2026-12-09
> 状态：draft。设计方 2026-12-09 拍板「A：把 pages_arr 整份复制到 panic 私有页，
> `g_pages` 指向副本，现有 allocator/journal 尽量原样保留」。
> 本文只写这一笔的设计，不改 fullmemdump / RavenFS / NVMe 的既有语义。

---

## 1. 要解决的问题

`panic_pmem` 现在直接在 init 交接的 `pages_arr`（`page` 数组，1 B/页）上分配：

- `panic_pmem_alloc()` 命中后原地把 `state` 改成 `panic_property`；
- 旧状态只记在 `g_journal[256]` 里，满了只累加 `journal_overflow`。

后果：

1. **崩溃瞬间的页框账本被 panic 自己改写**。事后看 dump 里的 `pages_arr`，
   已经分不清“崩溃时就 free”与“panic 后来借走的”；
2. journal 容量有限，超过 256 个 run 之后无法反解；
3. “账本只读”这条取证不变量没有任何机制保证。

## 2. 决策（A）

`panic_pmem_init_from_bbs()` 在启用账本之前：

1. 对原始 `pages_arr` 算一次 CRC32（崩溃瞬间账本指纹）；
2. 在原始账本里**只读**找一段连续 `free` 页，大小 = `ceil(entries / 4096)` 页
   （`entries` 字节，1 B/页）；
3. 把整份账本 `memmove` 到这段私有页，并逐字节校验拷贝成功；
4. 在**副本**里把这些私有页自身标成 `panic_property`；
5. `g_pages` 指向副本，后续 alloc/free/journal 全部只改副本。

原始 `pages_arr` 从第 1 步之后**一个字节都不再写**，成为只读取证真相。

## 3. 不变量

| # | 不变量 | 验证手段 |
|---|--------|----------|
| 1 | 原始 `pages_arr` 在 `init_from_bbs` 之后不再被写 | 初始化时记录 CRC32；dump 前重算并比较（`panic_pmem_ledger_intact()`） |
| 2 | 副本覆盖全部 `entries` 字节 | `memmove` 后逐字节比较，失败则退回原地模式 |
| 3 | 副本自身占用的页不会被再次分配 | 在副本里把它们标成 `panic_property` |
| 4 | 分配优先级不变 | 仍按 `kOrder` 扫描副本的 `state`；副本初值 = 崩溃瞬间真值 |
| 5 | 原地模式的语义不变 | 找不到足够大的连续 `free` run 时退回现状，并在串口显式说明 |

## 4. bootstrap 的细节

- 只从 `free` 类里找：不为了复制账本去吃 `user_*` / `kernel_file_property` /
  `reserved`，避免在“复制元数据”这一步先破坏证据。
- **从最高区间的低端开始找**：panic 后续游标从低地址向上消费，副本放高地址，
  尽量不切碎低端大 run（128 MiB 堆要连续页）。
- 找不到连续 run（碎片化 / 小内存）→ 不失败：`ledger_copied=0`，继续用原地
  账本，串口打 `off(in-place)`。panic 的打印/转储能力不受影响，只是没有
  “账本只读”保证。
- 副本占用的页在原始账本里仍是 `free`（这是预期的：原始账本保持崩溃瞬间原样），
  但它们在副本里是 `panic_property`，不会被二次分配。

## 5. 成本

| DRAM | `pages_arr`（1 B/页） | 副本 | 说明 |
|---:|---:|---:|---|
| 8 GiB | 2 MiB | 2 MiB | 与账本同大 |
| 64 GiB | 16 MiB | 16 MiB | |
| 1 TiB | 256 MiB | 256 MiB | 需要连续 run，可能退回原地模式 |

副本是“整份 `pages_arr` 的 1:1 拷贝”，不是位图；这是方案 A 的代价，换来
零改动复用现有 allocator/journal，并且原始账本只读。位图 overlay（1 bit/页）
留作后续优化，不在本笔。

## 6. 语义变化

- `panic_pmem_get_stats()->ledger_copied` 表明当前是副本还是原地；
- `panic_pmem_ledger_intact()` 只在副本模式下返回有意义的值；
- `panic_pmem_state_at()` 读的是**panic 当前视图**（副本）；崩溃瞬间原始状态
  仍在 `pages_arr` 物理页里，dump 会原样带出。
- dump 的消费方若要区分“panic 借走的页”，应看副本/`panic_property` 计数，
  不能只看原始 `pages_arr`。

## 7. 验证

- 宿主单测：现有 `panic_pmem_test` 全部保持（纯 `panic_pmem_init` 仍是原地语义），
  test 链接补 `crc32.o`；
- TCG：脚本前端注入 `kvread 0x0 8` 触发 #PF，串口应出现
  `mem: ledger copy=on ...` 与 dump 前 `ledger intact=yes`；
- 小内存/碎片场景：人为构造找不到连续 run 的账本（后续单测或改初值），
  确认退回原地模式且 panic 仍能走完。

## 8. 未决 / 后续

- 1 TiB 级机器的副本大小（256 MiB）与连续分配成功率，是否要 cap + 位图降级；
- `panic_pmem_journal` 是否还需要保留 256 条（副本模式下它只用于报告，
  不再承担“还原原始账本”的正确性职责）；
- 是否把副本物理基址/CRC 写进 dump note，供离线工具判定账本视图。
