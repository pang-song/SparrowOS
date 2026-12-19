# M-7T 用户态说明：7 线程 AVX-512 GEMM 压测

> **历史提示（2026-12-18，跳 4）**：kshell `uexec` 命令已退役，由 `run <path> [args...] [--mt_cpu_mask 0x<hex>]` + `wait <tid> <max_us>` 取代；本文中的 `uexec` 命令/日志/内部函数名属于当时的历史记录（含已删除的源码路径与 `uexec_assert.py`），现行设计见 `Docs/SparrowOS_user_call/kshell_archipelago_multiproc_draft.md`。

> 2026-12-10，用户态侧（与内核 `thread_spawn` 并行开发）。这是简短实施说明，
> 不是契约；契约在 `spawn_thread_process_draft.md` 与 `abi/usercall_abi.h`。

## 产物

- 程序：`userland/0.1/apps/uthreads_avx512/main.cpp` → `userland/0.1/build/uthreads_avx512`
- shim：`userland/0.1/runtime/thread_spawn.cpp` + `userland/0.1/include/user_thread.h`
  （`int $227`，rax=`SPARROW_NR_THREAD_SPAWN`（纯 nr 0x1020），rdi=&ctx，rsi=0）
- 打包：`configs/initramfs_config.json` 的 `/tests/uthreads_avx512` 与
  `/scripts/uthreads_avx512.txt`
- 脚本：`scripts/kshell/uthreads_avx512.txt`（SCRIPT 前端；`fpu` → `uexec` → `fpu`）

## 程序形状

- leader（t=0）spawn 6 个 worker（t=1..6），然后自己也跑同样循环，共 7 条流。
- 每条流：worker 用 `mmap` 拿 256 KiB 用户栈；leader 复用进程初始用户栈
  （独立映射，不与 worker 共享）。A/B/C 工作区各自 `mmap`，128×128 fp64。
- `sparrow_thread_ctx`：rip=入口 trampoline，rsp=栈顶（16 对齐），fd/gs=0，
  其余 GPR=0，rdi=逻辑线程号，flags/reserved=0，cpu_mask=0（2026-12-15 追加，
  结构 176 B）；`int 227` 返回值 >0 才算成功。
- trampoline 先 `andq $-16,%rsp`，再把 rdi 原样作为第一个实参 `call` 进 C++。
- 12 秒：`nanosleep(20 ms × 3)` 校准 TSC，之后每秒一段 TSC 1 s 的连续 GEMM
  忙循环；校准失败退化为固定批量 GEMM + `nanosleep(1 s)`。
- 日志（固定可解析）：
  `[t=<id>] sec=<1..12> checksum=0x<8 hex>\n`，最后 `[t=<id>] done\n`。
- 每条流用该线程栈上的小 buffer 格式化后 `write(1)`；不造用户态锁，靠内核
  per-process `out_ring` 自旋锁串行化。
- 收尾 `exit(60)`（**不是** exit_group），每条流独立退出。

## 构建 / 校验

- `userland/0.1/build.sh` 通过；POST_BUILD 的 `check_elf.sh` 判绿。
- `readelf -lW`：2 个 PT_LOAD、无 PT_INTERP；`readelf -dW`：无动态段。
- `objdump -d`：matmul 生成 `vfmadd231pd ... %zmm`（`-mavx512f` 生效）。

## 待落地

- 内核 `thread_spawn` / thread 级 `exit` 落地前，程序 spawn 返回 `-ENOSYS`，
  输出 `[t=0] spawn_err idx=1 rc=-38` 后 leader 以退出码 3 收场（预期中间态）。
- 实机（LpVice i5-1135G7）与 SpDB 验收未做；TCG/KVM 的 XCR0 只到 0x7，
  执行 zmm 会 #UD，不在那里验收（同 `ufpu_stress`）。
