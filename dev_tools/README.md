# dev_tools/ — 开发 / 验证 / 取证工具索引

> 设计方 2026-12-19 拍板：五项低引用工具（`net-mtu`、`dram-probe`、
> `incidence`、`pt-capability`、`mmio-asm-assert`）已删除，需要时从 git 历史恢复。
> 卫生客观指标常驻检查见 `hygiene-check/`。

| 工具 | 用途 | 入口 | 非 stdlib 依赖 | 自测 | 状态 |
|---|---|---|---|---|---|
| `elf-preflight` | 启动前 `kernel.elf` 必检（`.ltext` 红线 + 符号区间 + 向量扫描） | `check.sh [kernel.elf]` | 无（shell + binutils） | `selftest.sh` | 主干（三条启动入口调用） |
| `fpu-vector-check` | 扫描 `kernel.elf` 向量寄存器指令（FPU 纪律闸门） | `check.sh <kernel.elf>` | 无（shell） | 无（由 `elf-preflight/selftest.sh` 覆盖） | 主干（构建/CI 门禁） |
| `hygiene-check` | 仓库卫生客观指标检查 | `check.py` | 无 | `selftest.py` | 主干（`run-ci.sh` preflight） |
| `kshell-ci` | kshell CI 宿主侧 helper（bootcfg 补丁、bdev audit 核对、旧 gdb 驱动） | 见子目录 README | `kshell_ci_driver.py` 需 `gdb` 模块；其余 stdlib | 无（待补） | 专项（`run-ci` 不再调用） |
| `logtext` | `init_log_<salt>.txt` 环形日志解码 | `logtext.py` | 无 | `selftest.py` | 专项 |
| `postmortem` | 崩溃/pmsg 事后渲染与 pmcore 工具 | `run.sh` / 子目录 README | 无 | `selftest.py` | 主干（取证） |
| `spdb` | 三端同源远程控制（spdbd / spdb-run / spdb-emu） | `CMakeLists.txt` + `selftest.sh` | g++/CMake | `selftest.sh` | 主干（`run-ci.sh` 构建） |
| `spdb-tester` | SPDB 对端测试器 | `CMakeLists.txt` + `selftest.sh` | g++/CMake | `selftest.sh` | 专项 |
| `tcg-trace` | QEMU TCG 时序取证、QMP/vmcore 辅助；离线判定/结果行契约回归 | `scripts/run/tcg-trace.sh` 调用 | python3 / QEMU / patched QEMU 视用法 | `test-results.sh` / `test-output-contract.sh`（不启动 QEMU） | 主干（`tcg-trace.sh` 调用） |
| `vmcore-inspect` | vmcore 检视工具 | `CMakeLists.txt` | g++/CMake | 无（待补） | 专项 |
| `wraith` | 调度器截停后栈检查 | `stackcheck.sh` | python3 | 无（待补） | 专项 |
