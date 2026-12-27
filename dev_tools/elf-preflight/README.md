# elf-preflight — 启动前 kernel.elf 必检门禁

把 `Docs/CONSTITUTION.md` §1.2（启动验证前必检）与 §3.4.2（结果期向量扫描）
合成一条机器门禁，供 `scripts/run/{run-ci.sh,tcg-trace.sh,human_launch.sh}`
在 `build_image` 之后、任何 VM 启动之前统一调用。

## 它判什么

对同一份 `build/kernel/kernel.elf`（即 initramfs 打包的 `/kernel.elf`）：

1. `readelf -SW` 段表里不得出现 `.ltext` / `.ltext.*` 孤儿段（clang 事故红线）；
2. `nm -n` 里的 `wrmsr_func` 与 `_kernel_Init` 必须存在，且地址落在 `.text`
   输出区间 `[addr, addr+size)` 内；
3. 调用 `dev_tools/fpu-vector-check/check.sh`：反汇编命中 0 条向量寄存器操作数。

只扫 `kernel.elf`；`init.elf` 的合法 SSE2 不在本门禁范围。

## 用法

```sh
dev_tools/elf-preflight/check.sh [kernel.elf]
# 默认 kernel.elf = build/kernel/kernel.elf
```

退出码：`0` 通过；`1` 检查失败（`.ltext` / 符号越界 / 缺少符号 / 向量命中）；
`2` 环境错误（文件缺失、缺 `nm`/`readelf`/`objdump`、工具执行失败）。

环境变量可覆盖 `NM` / `READELF` / `OBJDUMP` / `FPU_CHECK`（交叉工具链或离线测试）。

## 自测

```sh
dev_tools/elf-preflight/selftest.sh
```

用 `as` + `ld` 现场生成替身 ELF（不启动 VM），覆盖正常、`.ltext`、符号越界、
缺少符号、向量指令命中、缺工具、工具执行失败等路径。
