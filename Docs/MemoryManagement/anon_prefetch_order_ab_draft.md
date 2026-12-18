# anon 缺页预取 order：策略与 #PF A/B 验收（草案）

> 最终版 — 2026-12-12
> 性质：`_draft.md`（机制 + 验收方法；实测数字会随内核/机器变化，只作趋势证据）

---

## 1. 策略

anon（`pure_mem_t`）缺页慢路径不再固定补 1 页，而是 **order 3→0 试探**：

| 约束 | 判据 | 降级原因 |
|---|---|---|
| 窗口右界 | `base + 2^(12+order) ≤ align_up(window_size, 4K)` | PT_LOAD / BSS 尾部余量不足 |
| 邻块 | 页索引 `[base, base+2^order 页)` 内无 entry | 相邻 chunk 禁止交集 |
| 物理 | FPA `exact_alloc` 能给出 2^order 连续页 | 碎片 / 水位 |

- `base = off & ~(2^(12+order)-1)`：chunk 基址按块对齐，一定覆盖故障页；
- 页索引键单位是 **4 KiB 页号**，`chunk.order` 就是覆盖页数（`2^order`）。
  H1.5-e 之前键是字节偏移，多 order entry 的覆盖范围会错成 `2^order` 字节；
- 映射由 `ummu_fault_default` 按 **PD 边界分段** 一次映完整块（`pte_4kb` 单次 ≤512 项、
  不跨 2 MiB PD）；块内其余页顺带预取；
- 撤映射（munmap / teardown）同样按 PD 分段；`disable_low_half_vm_interval` 的
  4K 清理路径改成 **未映射页跳过、缺失上级页返回成功**（zap 幂等），
  以容忍「多页 chunk 里某页先被 munmap」留下的洞。

## 2. A/B 方法（同一内核、同一二进制，只切策略）

测试钩子：`ummu_order_max <0..18>`（kshell，WARNING 级，仅测试用）：

- A 臂：`ummu_order_max 0` → 逐页补页（旧行为）；
- B 臂：`ummu_order_max 3` → 32 KiB 预取（默认）。

计数锚点：`excstat` 的 `[14] Page Fault ... user=N`，由异常入口硬自增，
不依赖日志是否被读；两臂都先 `excstat reset`。

探路程序：`/tests/upf_order`（`userland/0.0/apps/upf_order`）：
mmap 32 MiB anon，**每 4 KiB 只碰首字节一次**；随后整段回扫末字节，
验证块内“搭便车”页确实为零、预取没有越界写。

脚本：

- `scripts/kshell/ummu_pf_order_a.txt`
- `scripts/kshell/ummu_pf_order_b.txt`

运行（TCG，stock QEMU）：

```sh
./scripts/build_image.sh --initramfs-config "$PWD/configs/initramfs_config.json" \
                         --out-dir "$PWD/out/utest"
INITRAMFS=$PWD/out/utest/initramfs.img INIT_ELF=$PWD/out/utest/init.elf \
  dev_tools/kshell-ci/run-script.sh --script /scripts/ummu_pf_order_b.txt
```

> 注意 `var/initramfs_config.json` 是本机覆盖（未入库）；若它没打包
> `/tests/upf_order` 与脚本，guest 会一直等脚本路径，必须用 `configs/` 版本。

## 3. 一次 TCG 采样（趋势证据，不是绝对指标）

| 臂 | anon 页（obs） | vec14 user | 说明 |
|---|---|---|---|
| A（order=0） | 8194 | 8195 | 32 MiB 逐页补 |
| B（order=3） | 8201 | 1027 | 约 **1/8**，与 8 页/块一致 |

- 8192 页区域：A ≈ 8192 + 启动噪声；B ≈ 1024 + 启动噪声；
- B 的 anon 页略多（8201 vs 8194）来自跨 PD/尾部的降级块与块对齐覆盖，
  属预期（预取块可能覆盖故障页之前的页）。

## 4. 已知边界

- **chunk 不拆分**：多页 chunk 内某页被部分 munmap 时，chunk 记录仍覆盖整块；
  当前靠「zap 幂等」保证撤映射不报错，但不回收块内空洞对应的物理页，
  也不保证块基址落在空洞时 sweep 的判定绝对安全（v0 的 host_off 恒 0，
  实际只影响“空洞在块头部且尾部仍有绑定”的冷门组合）。
  真正细粒度回收要等 chunk 拆分 / 按页映射位图，见 content_tree_draft R10。
- **order 上限是测试钩子**：生产默认 3；调到 6 以上会触发 2 MiB/1 GiB 同余拆分，
  当前 PTE 统计（`vm_map_stats_t::pte_new`）只记 4K 项，map_count 会漏账，
  等大页进入用户映射时再补。
