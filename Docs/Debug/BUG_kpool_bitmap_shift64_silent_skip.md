# BUG：kpool `bitmap_set/clear` 在 `batch == 64` 时 mask 恒为 0（静默丢位）

> **历史记录（2026-12-12 M4 辞旧）**：涉及旧 kpool bitmap 的代码已删除；
> 本文作为事故复盘保留，现行 kemalloc 的 region 位图有自己的单测。

> 发现：2026-11-08，M2c 首次实机 panic 的取证过程中被反推出来
> 影响：**所有超过 ~504 B 的池分配**（板子、DMA 环、日志缓冲……），不是 r8169 专属
> 性质：已定位到指令级 + 用事故现场数据算术复现；待补宿主回归测试

---

## 1. 一句话

`bitmap_set()` / `bitmap_clear()` 用 `((1ULL << batch) - 1) << bi` 造 mask。
`batch == 64` 时 `1ULL << 64` 是 **UB**；x86-64 的 `shl` 按 64 取模，实际移 0 位，
于是 `(1 - 1) = 0` → **mask = 0**，那一整字被静默跳过：

- `alloc` 只把**首尾两个不满字的边**置 1，中间所有整字仍是 0；
- `free` 同样只清首尾，中间整字永远留 1（这块内存从此不可再分配）。

位图因此与 `cache_.free_bit_count` 悄悄分叉，而两边都不报错。

## 2. 代码（`src/memory/kpoolmemmgr_HCBv2.cpp`）

```cpp
uint64_t batch = end - i;
if (batch > 64 - bi) batch = 64 - bi;
uint64_t mask = ((1ULL << batch) - 1) << bi;   // ← batch==64 时 UB / mask=0
words[wi] |= mask;                             // bitmap_clear 是 &= ~mask
i += batch;
```

反汇编佐证（`kernel.elf`，`_ZN13kpoolmemmgr_t6HCB_v210bitmap_setEmm`）：

```
mov  $0x1,%edx
mov  %eax,%ecx        ; cl = batch
shl  %cl,%rdx         ; 1ULL << batch —— cl=64 时按 64 取模 → 不移
```

## 3. 算术验证（用事故现场的真实几何）

板子 `r8169_board` 是一次 180,632 B 的分配：
`bit_idx = 47742`，`need_bits = 22580`，区间 bits `47742..70321`。

按现有实现逐字模拟：354 个 word 批次，只有

- 首段 `bi=62, batch=2` → 2 位
- 末段 `bi=0, batch=50` → 50 位

合计 **52 位**。vmcore 里实测该分配在位图中恰好只有 **52 位**（首 2 + 尾 50）。
同一份 vmcore 里另外两个堆（hcb[0]：340/340、hcb[48]：91/91）**完全吻合**，
所以不是取证方法的问题，是这个堆的位图真的被这个 bug 削掉了。

`hcb[96]`（板子和所有 TX 等待队列节点都在这 2 MB 里）：

| 项 | 值 |
|---|---|
| 位图实际置位 | 1,508 bits |
| `total_bits - cache_.free_bit_count` | 57,892 bits |
| 缺口 | **56,384 bits = 451 KB** 的活内存被标成"空闲" |

## 4. 后果（为什么最后炸在 TX 等待队列上）

缺口 = 活对象的中段在位图上是"自由"的。于是：

```
大对象 A（>504 B）分配 → 中段位图全 0
  ↓
后一次 kalloc 扫描到 A 的中段 → 认为空闲 → 把新对象 B 放进 A 身体里
  ↓
A 与 B 同时"拥有"同一段内存：谁后写谁赢
```

M2c 的场景正好把这个洞踩爆：

- 画板 `r8169_board` 是 180 KB，中段 22,578 位全是 0；
- dump 线程每帧 `tx_wait` 都要 `new` 一个 24 B 链表节点、ISR 里再 `delete`，
  一次实验 23,102 次进出堆；
- 某个节点被放进"别的对象的中段"，它的 `prev/next/value` 被对方覆盖；
- ISR `tx_reap_isr → bq_pop_all → pop_front_value` 取到被覆盖的 `next`
  （`0xff000000ff000000`，非规范地址）→ `movq $0, (%rax)` → **#GP**。

**所以队列逻辑是无辜的**：`m_size=1`、`head=tail=节点` 都是自洽的，
只是那个节点的内存被第二个主人写烂了。改成侵入式链表**不能**避免这次崩溃
（节点搬进 task 之后，被覆盖的就是 task 结构本身）—— 治本必须先修位图。

## 5. 触发条件（精确）

设 `s = bit_idx % 64`、`n = need_bits`：

- `s + n <= 64`：单字内，正常；
- 跨字且中间出现 `batch == 64`：中间整字丢失。

`need_bits = ceil((size + 8) / 8)`，所以 **`size ≳ 504 B` 必然跨整字**；
更小的对象在对齐不利时也会（例如 `s=63` 时 2 位就跨字）。
`need_bits ≈ 65` 起就一定中招。

反过来 `free` 的漏清会让大块释放后**永久漏掉中段**（位图上一直是"已用"），
`free_bit_count` 却照样加回去 —— 又是一处静默分叉。

## 6. 修法

```cpp
uint64_t mask = (batch == 64) ? ~0ull
                              : (((1ull << batch) - 1) << bi);
```

`batch == 64` 时 `bi` 必然为 0，`~0ull` 就是整字。`bitmap_clear` 同改。

配套的安全网（建议同批落地，否则下次再分叉还是只能靠 vmcore 考古）：

1. `alloc` 在 `bitmap_set` 之前校验目标 run 全为 0（`bitmap_test` 循环），
   失败即 `panic_v2` —— 这是"重复发放"的唯一直接证据点；
2. `get_usage()` 增加一条 `popcount(bitmap) == total_bits - free_bit_count` 的
   自检，并接到 kshell（一条命令看全堆是否漂移）；
3. `bitmap_set/clear` 入口 `count == 0` 直接返回、`bit_idx + count > total_bits_`
   直接报错，禁止越界批次。

## 7. 为什么现在才炸

kpool 的 2 MB 堆在这台机器上长期几乎是空的（本次事故时 8 个在线堆里
只有 hcb[96] 有 83 个活对象）。空堆里 `last_success_idx` 的 next-fit
永远落在真正的空洞上，碰不到大对象的中段。M2c 是第一次在同一个 2 MB 里
**同时**放一个 180 KB 长命对象和两万多次小对象抖动，于是踩中。

这也解释了为什么 M2a（小帧 ping）一直没问题。
