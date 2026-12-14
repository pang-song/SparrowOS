# user_mem 同步补页（P1）设计草案

> 草案 — 2026-12-14
> **这是 draft，不是契约。** 未过冷却，随时可被设计方一句话覆盖。
> 决策上下文在 git log；本文件只写本次定下的语义与边界。
>
> 关联：
> - `Docs/SparrowOS_user_call/tls_fs_gs_0_1_draft.md` §7 / §12.6（`user_mem` 第一版边界）
> - `Docs/SparrowOS_user_call/vfs_0.2.0.2_usercall_draft.md` §9(e)（用户缓冲纪律）
> - `src/include/user/user_mem.h`、`src/user/user_mem.cpp`
> - `src/include/ummu/ensure.h`、`src/ummu/ummu.cpp`
> - `src/user/ummu_fault_default.cpp`（#PF 默认 handler）

---

## 0. 设计方拍板与范围

设计方 **2026-12-14** 拍板：用户内存拷贝不能继续靠用户态 `pre_touch` /
`uabi_touch_cstr` 裱糊，必须由内核在 copy 路径上同步补页。

本版只做 **P1：内核 `user_mem` 补页**；**P2（默认链接脚本页对齐）未做**。

---

## 1. 语义

`user_mem::read_span` / `write_span` 逐页 walk 用户页表：

1. PTE 存在 → 按原口径（present + US；写另要求 RW）拷贝；
2. PTE 缺失 → 调 `ummu_ensure_page(p, page_align(va), for_write)` 同步补页，
   成功后重试一次 walk；
3. 补页失败或重试仍失败 → `-EFAULT`（不 panic、不 kill）。

补页复用 #PF 的同一套核心：`chunk_load_or_found`（get-or-fill + pin）→
几何裁剪 → `ummu_chunk_map`（写页表 + map_count 记账 + 解 pin）。该核心从
`ummu_fault_default`（`[[noreturn]]`）抽成可返回 `KURD_t` 的
`ummu_faultin_page`，输入为锁内快照值。

---

## 2. 错误矩阵

| 情形 | 结果 |
|------|------|
| PTE 缺失，VMA 命中且 `interval->fault != nullptr` | 补页后重试拷贝 |
| 真·未映射 VA（无 interval） | `-EFAULT` |
| 命中 interval 但 `fault == nullptr`（不可缺页 VMA） | `-EFAULT` |
| 命中 interval 但落不进任何 binding | `-EFAULT` |
| 写方向：VMA prot 不可写（只读映射） | `-EFAULT`，不补页 |
| 写方向：PTE 已存在但 RW=0 | `-EFAULT` |
| chunk 分配失败 / 几何异常 | `-EFAULT`（VMM + 34 + event 8） |
| `n == 0` / 地址越出 `USER_VA_ARENA_TOP` / 溢出 | `-EFAULT`（既有口径不变） |

---

## 3. strict 边界

`read_u64` / `write_u64` **保持 strict，不补页**。它们服务于不可分配上下文：

- futex 的 expected 读取（原子 load，不能触发补页/睡眠/分配）；
- `clear_child_tid` 退出写等进程收尾路径。

普通用户缓冲（路径串、read/write/getdents 数据缓冲、stat/statfs 输出结构体）
一律走 `read_span` / `write_span`，不再需要用户态 touch。

---

## 4. 并发快照与 host pin 口径

`ummu_ensure_page` 的步骤：

1. `p` / `p->vm` / `p->as` 为空 → `-EFAULT`；
2. `vm->lock` **读锁**内：`find_by_vaddr(page_align(vaddr))` → 无 interval /
   `fault == nullptr` → `-EFAULT`；`find_binding` → 无 binding → `-EFAULT`；
   快照 `host / host_off / bytes / vbase / vend / prot`，并 `ummu_host_get(host)`
   取一个非绑定引用保活；
3. 出锁：写方向且 `prot` 不可写 → 放 host、`-EFAULT`；
4. **回锁校验**：同一 VA 仍命中同一 binding（`vbase / host / host_off /
   bytes / vend` 全一致），否则放 host、`-EFAULT`；
5. 出锁：调 `ummu_faultin_page`；放 host；返回 KURD。

为什么不持 vm 锁补页：`chunk_load_or_found` 可能分配、`ummu_chunk_map` 会取
`AddressSpace::lock`；把 `process_vm_table.lock` 带进这条链会引入未登记的
`vm.lock > AS.lock` 锁序。快照 + 出锁与 #PF 快照路径同构，**不新增锁、不改
锁序**。

不 UAF 的依据：host 由 `ummu_host_get` 引用计数保活，即使 interval / binding
在锁外被 munmap 摘除，host 对象与 chunk 树仍存活。回锁校验之后再并发 munmap
的极窄窗口里，最多在已拆除的 `AddressSpace` 上补一页（对象仍存活），该残留页
随 `AddressSpace` 销毁回收，不会形成野指针。

---

## 5. 用户态兜底删除

- `userland/0.0/runtime/runtime.cpp`：删除 `uabi_touch_cstr` 及 13 个 cstring
  shim 的调用；
- `userland/0.1/apps/uvfs_ns/main.cpp`：删除 `touch_str` / `kstr` / `pre_touch`
  及其调用（保留「写回缓冲填哨兵」等数据初始化，只为判定内容）；
- `userland/0.1/apps/uvfs/main.cpp`：删除 `pre_touch` 及其调用；
- 新增 `/tests/ufaultin` 验收程序（a/c/d/e）+ SCRIPT 脚本 `/scripts/ufaultin.txt`。
  （b）「路径串落在 `.text` 第二页」由 `vfs_smoke` 的 `uvfs` / `uvfs_check`
  两进程 `exit=0` 覆盖。

---

## 6. P2 未做

默认链接脚本仍按既有布局；P2「默认链接脚本页对齐」不在本版。本次也不改
`uvfs_ns` 的 4 段定位与 per-app 链接脚本。

---

## 7. 验证

本版实测（2026-12-14，TCG）：

| 项 | 结果 |
|----|------|
| `scripts/build_image.sh` | EXIT=0 |
| TCG `--stop-on '##KSH_READY##'` | `RESULT=KSHELL` + `REASON=MATCH` |
| `vfs_smoke`（uvfs / uvfs_check） | `RESULT=OK`，两进程 `exit=0` |
| `vfs_ns_smoke` S1–S4 + ALL_OK | `RESULT=OK failed=0` |
| `tmpfs_smoke` / `user_0_0_0` / `console_ring_0_1` / `uthreads_smoke` | 全部 `failed=0` |
| 新增 `ufaultin` | `RESULT=OK`，串口 `UFAULTIN_PASS`，exit=0，无 PANIC |
| `Tools/fpu-vector-check/check.sh` | 命中 0 条 |
| 宿主 `run_abi_layout` / `run_vfs_host` / `run_tmpfs_host` | 全 PASS |
| SPDB `.tmt` 10 套（basic/data/errors/path/namespace/churn/cwd/getdents/prune/rename） | 全部 `RESULT=PASS failed=0` |

宿主单测说明：`user_mem` / `ummu_ensure_page` 依赖 `AddressSpace`、PHYACC、
`FreePagesAllocator` 与 `process`，未进 `src/tests` 的宿主链接集，因此本版以
TCG 的 `vfs_smoke` / `vfs_ns_smoke` / `ufaultin` 实测覆盖，不另造宿主桩。
