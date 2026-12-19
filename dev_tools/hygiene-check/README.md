# dev_tools/hygiene-check — 仓库卫生客观指标常驻检查

对应草案：`Docs/code_hygiene_review_draft.md` §4.4。设计方 2026-12-19 拍板
把可机器判定的客观卫生指标落成常驻脚本。

## 入口

```sh
dev_tools/hygiene-check/check.py            # 检查当前仓库，末行 HYGIENE PASS|FAIL
dev_tools/hygiene-check/selftest.py         # 用临时目录自测检查器本身
```

`scripts/run/run-ci.sh` 在构建前调用本检查作为 preflight。

## 检查项（只读，不改工作树）

| 检查项 | 判据 |
|---|---|
| `src-build-residue` | `src/` 下无 `CMakeFiles/`、`Makefile`、`cmake_install.cmake`、`*.o`、`*.o.d` |
| `src-inc-unique` | `src/` 下 `*.inc` 同名文件只有一份 |
| `userland-no-build-dir` | `userland/` 源码树内无 `build/` 产物目录 |
| `devtools-readme` | 每个 `dev_tools/*/` 有 `README.md`，且有 `dev_tools/README.md` 索引 |
| `devtools-py-syntax` | `dev_tools/**/*.py` 可过 `compile()` 语法检查（不落 `__pycache__`） |
| `devtools-shebang-exec` | 带 `#!` 的 `.py/.sh` 有可执行位 |
| `devtools-no-pycache` | `dev_tools/` 下无 `__pycache__/`、`*.pyc` |
| `devtools-no-machine-path` | 脚本源码内无 `/mnt/huge_data`、`/home/` 硬编码 |
| `src-no-kurd` | `src/**/*.{h,cpp}` 大小写不敏感不得出现 `kurd`（KURD 错误树已退役，防回潮） |
| `src-no-legacy-error-defs` | `src/` 下不得再出现 `os_error_definitions` 文件/引用与旧 `OS_*` 自造错误码宏（不误伤 `OS_KERNEL_*` 物理内存枚举与 `OS_utils`） |

## 依赖与边界

- 只依赖 Python 3 stdlib；不需要 root、QEMU、gdb。
- 只判「客观、可稳定复现」的卫生项；文档新鲜度、TODO 编号、命名风格等
  仍需人工审查（见草案 §3）。
- 未纳入本脚本的项目（如各工具补自测）在草案 P1 中按优先级推进。
