# kshell-ci — kshell_v2 的「魔法断点 + gdb」CI 前端（宿主侧驱动）

配对 guest 侧前端：`src/include/util/kshell_v2_ci.h` / `src/utils/kshell_v2_ci.cpp`。

## 原理

- guest 侧 `get_line` 每次取输入前调用断点锚点 `kshell_v2_ci_magic_point()`。
- host 用 gdb 在该符号上下断点；**每次断点 = 一次往返**：
  1. 若 `g_kshell_v2_ci_mailbox.out_ready`，读走 `out_area`（一次命令运行的整片输出）并清位；
  2. 写 `in_line` + `in_ready`（没有更多命令则写 `in_abort`）；
  3. 自动继续。
- 因输出单元是「一次命令运行」（`emit_one_run`），**一次 stop 交付一整片日志**。

## 用法

```sh
# 命令清单（每行一条）
printf 'help\ncpuinfo\npcie_BDFs\n' > /tmp/cmds.txt
export KSHELL_CI_CMDS=/tmp/cmds.txt

gdb -q \
  -ex "target remote :1234" \
  -ex "add-symbol-file out/kernel.elf 0xFFFF800000000000" \
  -ex "source Tools/kshell-ci/kshell_ci_driver.py"
```

`add-symbol-file` 的加载基址 = `KImgvbase`（`PAGE_LEVEL_4 = 0xFFFF800000000000`，见 `kld.ld`）。

## 注意

- **每次 stop 必须回应**（写输入或 abort）——否则 guest 会在 `get_line` 打转、反复命中断点。
- 输出为文本行 `[LEVEL] body`；`out_count` 给记录条数。序列化上限 16 KiB，超出截断。
- `kshell_ci_driver.py` 为**骨架**，字段偏移从 gdb 类型表推导；未经真机端到端验证。
- ymir 侧接线：`pkg.func_raw = (uint64_t)kshell_v2::main_loop; pkg.args[0] = (uint64_t)kshell_v2_ci_frontend();`
