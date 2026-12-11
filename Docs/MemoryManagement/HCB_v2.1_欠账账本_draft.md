# HCB v2.1 欠账账本（draft）

> 建立：2026-11-08
> 由来：M2c 全量内存转储首次实机 panic（`#GP`）反查到 `kpool` 位图丢位
> 性质：**draft，不是 spec，也不是事故报告**。这是**账本**：
>   - 事故本身的取证在 `Docs/Debug/BUG_kpool_bitmap_shift64_silent_skip.md`；
>   - 机器事实与原始数据在 `real_mechain_test` 仓；
>   - 本文只记「HCB 这一层还欠什么、怎么算还清」，供以后逐条对账。
> 纪律：每条必须有**判据**（可执行/可复现），否则不算账，只算牢骚。

---

## 0. 一句话

这次不是"HGC 算错了一个数"，而是**这一层长期缺少不变量**：
位图与账本可以静默分叉 451 KB、测试套件在树里编不过、
越界写与元数据损坏都能被吞掉。修掉那一个 UB 只是止血。

---

## 1. 已经还掉的（2026-11-08）

| # | 内容 | commit | 判据 |
|---|---|---|---|
| P1 | `bitmap_set/clear` 的 `batch == 64` mask UB（`1ULL << 64`） | `c49ce76` | `make run_kpool_bitmap`：旧实现 FAIL、新实现 OK |
| P2 | `alloc` 在置位前校验目标 run 全 0 | `c49ce76` | 同上；局限见 D2 的提醒 |
| P3 | HCB 宿主套件复活（引用不存在的 `kpoolmemmgr_HCBv3.cpp`） | `a3057c4` | `make run_kpool_suite` → `0 failure` |
| P4 | `test_next_fit_wrap` 的错误断言（把 next-fit 当 first-fit） | `a3057c4` | 同上；旧代码该条同样 FAIL |

> 提醒：P2 **抓不到本次的 bug 形状**——漏标时那些位本来就是 0，前置校验看不见。
> P1 的回归（`kpool_bitmap_test`）才是这次的真防线。两条要同时存在。

---

## 2. 测试层欠账

### D1 · HCB 套件没有进任何自动入口

- **现状**：`src/tests/test_kpoolmemmgr/` 与 `src/tests/Makefile` 各有一份构建规则
  （曾各自引用已删除的 TU，双份同时失效）；即使现在，也没有任何脚本/CI 目标会跑它。
- **影响**：引擎层（`kpool`）的回归只能靠人想起来。
- **判据**：把 `run_kpool_suite` + `run_kpool_bitmap` 挂进 `Tools/` 下的一键入口，
  并在 §八 的 CI 清单里登记；改坏任一不变量时该入口返回非 0。

### D2 · 断言选错对象：只测"能分配"，不测"记账对不对"

- **现状**：547 行断言里，1 MB 的大分配只检查 `ptr != nullptr`；
  没有任何一条检查"位图里这段是不是全部标成已用"。
- **证据**：旧实现跑该套件，**basic 全绿**；压测才段错误。
- **影响**：假绿。任何"漏标/多标"类缺陷在这套断言下不可见。
- **判据**：每一类分配（小/跨字/大/对齐）都补一组"分配后整段置位、释放后整段清零"。

### D3 · 压测没有不变量，只有"崩没崩"

- **现状**：`test_main.cpp` 的 100 万次随机压测（1 B..1 MB）结束只报
  `ALL CLEAN`，中间不做对账。
- **影响**：能发现"崩了"，不能发现"漂移了"；定位成本差一个数量级。
- **判据**：压测每 N 轮做一次 `popcount(bitmap) == total_bits - free_bit_count`
  与"无重叠分配"检查；失败时打印第一条违约的 `bit_idx/data_size`。

### D4 · 缺"边界位"用例

- **现状**：没有专门覆盖 `bit_idx % 64 == 63`、`need_bits` 跨 1 字 / 2 字 / 354 字、
  以及 `count == 64` 边界的用例。
- **判据**：表驱动用例，覆盖 `bi ∈ {0,1,62,63}` × `bits ∈ {1,2,63,64,65,128,22580}`。

---

## 3. 运行期防线欠账

### D5 · 位图与账本没有对账点（本次 451 KB 漂移就是这样静默的）

- **现状**：`flush_free_count()` 发现 `counted_free != cache_.free_bit_count` 时
  **直接把 cache 改成数出来的值**，不报错、不计数、不留痕。
- **影响**：漂移被"自愈"成看不见；等到出事实已经是内存双重归属。
- **判据**：`kpool selfcheck`（手动/CI）：逐堆比较 popcount 与 cache，
  不一致返回非 0 并列出堆号与差值；`flush_free_count` 至少累加一个
  `stat_desync++` 观测计数。

### D6 · `free()` 无条件信任 `data_meta`

- **现状**：`user_size = meta->data_size`、`align_pad = meta->align_pad_bits`
  直接参与 `run_start = bit_idx - align_pad` 与 `bitmap_clear`。
  若元数据被踩（崩溃现场确实读到过 `align_pad_bits = 0xff00` 这种形状，
  不能排除是数据冒充元数据——恰恰说明元数据没有任何自校验），
  `run_start` 下溢，一次 `bitmap_clear` 可横扫 ~522 KB 位图（跨到邻堆）。
- **判据**：`free` 入口校验
  `data_size != 0 && data_size <= total_size_ && align_pad <= 4095 &&
   run_start + total_bits <= total_bits_`，不满足 → 记账 + 拒绝（或 panic，按调试档位）。

### D7 · `bitmap_set/clear` 不夹紧 `total_bits_`

- **现状**：`bit_idx + count` 越界时直接写 `words[wi]`，会踩到下一个堆的位图。
- **判据**：入口 `count == 0` 直接返回（已加）；`bit_idx + count > total_bits_`
  必须拒绝并报错，不许静默。

### D8 · `kfree` 的失败是静默的

- **现状**：`find_hcb_by_address` 返回空 → `return`；`hcb->free()` 返回非 FATAL
  错误（不属于本堆 / 未对齐 / 双重释放）→ 也只是 `return`。
- **影响**：泄漏与元数据损坏都无声；本次"每个空闲块都可能漏位"也属于这一类。
- **判据**：非 FATAL 失败累加 `stat_free_reject[]` 分类计数，并可由 `selfcheck` 打印。

### D9 · canary 检查实际上没有生效

- **现状（2026-12-11 已还代码）**：`check_canary()` 现在发现 0xFF 被破坏即
  `panic_v2`（与 `kfree` 的 `METADATA_DESTROYED` 同口径，设计方拍板）；
  `free()` 与 `realloc()`（同尺寸/收缩路径重填前）都会调用。
  仍只覆盖「chunk 尾部 8B 取整余量」，抓不到「越进下一 chunk」——这一点两套
  方案一致，见 `kpool_phyacc_directmap_draft.md` §4.4。
- **剩余判据**：补一条宿主 death-test（非 8 对齐尺寸触发 canary → 断言进程退出）；
  主体缺陷已闭合。

### D10 · 等待队列节点在 ISR 里走堆，而堆锁不关中断

- **现状（2026-12-10 已消除）**：ready 队列与等待队列都已改侵入式，`bq_pop_all`
  只摘链、`sched()` 的 ready 出入队只做指针赋值，ISR 内不再有 `new/delete`，
  `hcb_lock` 不再是中断内锁链的一环。
  （历史形态：`Ktemplats::list_doubly<task*>` 的节点是 `new node()`；
  `tx_reap_isr → bq_pop_all → free_node → delete → kfree`，而 `kfree`/`kalloc`
  用不关中断的 spin guard 共用 `hcb_lock`。）
- **影响（历史）**：同核「持锁（IF=1）→ 中断 → ISR 里同堆 kfree」会自旋等自己、
  IF=0 永不返回；异核则完全依赖这把锁本身正确。
- **判据**：中断上下文禁止堆分配/释放（已通过侵入式改造达成）。
  本条与 `Docs/LockDiscipline.md` 联动，改锁必须同步。
- **备注**：这是**纪律债**，不是本次 #GP 的成因（成因是 P1）。

---

## 4. 语义 / 设计欠账

### D11 · next-fit 不复用中间空洞（碎片策略没有成文）

- **现状**：`free()` 不更新 `last_success_idx`；中间空洞要等游标绕回才被复用。
- **影响**：长跑后的碎片形态没定义也没测；本次实验里"每帧 alloc/free 一个节点"
  正好是这种负载。
- **判据**：先定语义（保持 next-fit / 改成 first-fit / 空洞链表），
  再写成 `_spec` 并给一条"空洞复用时机"的测试。

### D12 · `realloc` 与 `align_pad` 的交互没有说明

- **现状**：`realloc` 的原地收缩只清 `[bit_idx+new_bits, bit_idx+old_bits)`，
  不触碰 `align_pad_bits`；`alloc-copy-free` 路径换新块。
- **影响**：行为正确但**没有文档也没有用例**覆盖"带对齐的 realloc"。
- **判据**：补 `align_require_log2 > 3` 的 realloc 用例（收缩/原地扩张/搬迁三条路径）。

### D13 · `HCB_ARENA` 静态划分与堆数量绑定 CPU 数

- **现状（2026-12-11 已销）**：`heap_area` / `heap_area_bitmaps` 两段 VA 占位已删除；
  动态堆 data/bitmap 改为 FPA 物理块 + `PHYACC_VA` 直映射，不再有 256MB/4MB 静态
  VA 划分。堆数量上限改为 `hcb_count < 65535`（uint16 反查表）fail-closed。
  见 `kpool_phyacc_directmap_draft.md` §3.3。
- **剩余判据**：补一条「核数超限 → `multi_heap_enable` 返回失败」的宿主用例。

---

## 5. 文档欠账

| # | 缺什么 | 说明 |
|---|---|---|
| D14 | 位图语义 | `1 bit = 8 B`、`run_start = bit_idx - align_pad`、block 字节 = `roundup8(size+8)` —— 只散在代码里 |
| D15 | `data_meta` 字段 | `align_pad_bits` 的含义/上界、`magic` 预留给谁、`flags` 位编码 |
| D16 | 边界条件 | `batch == 64`、`count == 0`、`bi == 0` 这类边界从没有一页纸写死（这次就栽在这） |
| D17 | 失败语义 | 哪些错误 panic、哪些静默、哪些只记账 —— 没有汇总表 |

---

## 6. 对账表（秋后照这个点）

| # | 主题 | 状态 | 判据入口 |
|---|---|---|---|
| P1–P4 | 止血（见 §1） | ✅ 2026-11-08 | `make run_kpool_bitmap` / `run_kpool_suite` |
| D1 | 套件进自动入口 | ⬜ | 一键脚本返回非 0 |
| D2 | 断言改测不变量 | 🟡 部分（新测试有，旧套件没有） | 用例清单 |
| D3 | 压测内对账 | ⬜ | 压测轮内违约即失败 |
| D4 | 边界位用例 | ⬜ | 表驱动清单 |
| D5 | `kpool selfcheck` | ⬜ | 命令返回非 0 + 打印堆号/差值 |
| D6 | `free` 校验元数据 | ⬜ | 构造坏 meta → 拒绝而非横扫 |
| D7 | 位图越界夹紧 | 🟡（只加了 `count == 0`） | 越界调用必须报错 |
| D8 | `kfree` 失败计数 | ⬜ | 分类统计可读 |
| D9 | canary 真检查 | 🟡 代码已还（2026-12-11，panic 口径） | 非对齐尺寸 death-test 待补 |
| D10 | ISR 禁堆（锁纪律） | ⬜ | `LockDiscipline.md` 同步 + 断言 |
| D11 | next-fit 语义成文 | ⬜ | 先 spec 再测试 |
| D12 | 带对齐的 realloc | ⬜ | 三路径用例 |
| D13 | 堆数量上限 | 🟡 架构已销（2026-12-11，65535 fail-closed） | 超限用例待补 |
| D14–D17 | 文档补齐 | ⬜ | 本目录 `HCB_v2.1_spec` 草案 |

---

## 7. 算清的判据（不是"感觉修好了"）

一条一条勾，全部满足才允许把本账本归档：

1. `make run_kpool_suite` 与 `make run_kpool_bitmap` 都能在干净树里一次编过、跑过；
2. 把 §1 的 P1 手动改回去，**至少两条**用例分别失败（不能只有一条兜住）；
3. `kpool selfcheck` 在长时间压测（≥ 10 分钟混合尺寸）后返回 0；
4. 构造三类坏输入（坏 `data_size` / 坏 `align_pad` / 越界 bit）都能被拒绝且留痕；
5. 中断上下文调用 `kalloc/kfree` 会被断言拦下；
6. 本文件 §6 表里没有 ⬜/🟡。

---

## 8. 与事故的关系（别记错因果）

- **直接原因**：`bitmap_set/clear` 的 `1ULL << 64` UB（P1）。
- **真正的债**：这条 UB 之所以能活这么久、并且活到"451 KB 漂移 + 双重归属 + #GP"，
  是因为 D1（测试没跑）、D2（断言测错对象）、D5（对账被自愈吞掉）三层同时失守。
- **不是这个 bug 的锅**：TX 等待队列的链表逻辑是对的（`m_size=1`、`head=tail` 全自洽）；
  改成侵入式链表也**不能**避免这次崩溃（节点搬进 `task` 后，被覆盖的就是 `task`）。
  侵入式链表该做（D10），但它是纪律债，不是本次的解药。
