# kshell-ci — kshell_v2 宿主侧 helper

> 所有 VM 启动统一走 `kernel/scripts/run/{run-ci.sh,tcg-trace.sh,human_launch.sh}`；
> 本目录只保留宿主侧 helper，不再持有任何 QEMU 启动脚本。
> 资源与配置规范见 `Docs/CICD/vm_resources_req.md`。

## 组成

| 文件 | 角色 |
|---|---|
| `initramfs_patch_bootcfg.py` | 后补 initramfs 副本里的 `/boot.cfg.blob`（解析/重打包均校验 FNV-1a 64；`--dump` 可核对） |
| `verify_bdev_audit.py` | S5 guest audit 串口验收核对（good / mutated 共用） |
| `kshell_ci_driver.py` | 旧 magic-bp 前端的宿主 gdb 驱动（协议/历史见 `Docs/CICD/kshell_magic_port.md`） |

## 已退役

旧启动脚本（`run-ci.sh` / `run-script.sh` / `tmpfs_test_e2e.sh` / `run-mmap-mt.sh`）与
依赖它的 `cases/` 旧黑盒矩阵已随「启动脚本收口为脚本目录」清理删除。现在 `scripts/`
是仓库级构建/运行编排的唯一入口。

2026-12-19：`tmpfs_test` 命令删除后，`.tmt` 夹具（`scripts/kshell/tmpfs/0.2.0/*.tmt`、
`scripts/kshell/tmpfs_smoke.txt`）与 `tmpfs_test_spdb.py` 整体退役删除；`run-ci.sh`
改为通用 SPDB 命令面冒烟（`--cmd`，默认 `meminfo`）。

## 旧 magic-bp 驱动提示

`kshell_ci_driver.py` 需要 patched QEMU（`outb(0xDB)` 触发 `vm_stop`）与 gdb 远端桩
（启动脚本可走 `scripts/run/human_launch.sh Debug`，再按 `Docs/CICD/kshell_magic_port.md`
接 gdb）。常见坑：

- `add-symbol-file` 会弹 `(y or n)` → 必须 `-ex "set confirm off"`；
- 被拒的危险命令会产生空 run（`out_bytes=0`），读内存前先判 `out_bytes > 0`；
- 本驱动是交互式 gdb 事件循环，`gdb -batch` 下只会跑完第一条命令即 detach。
