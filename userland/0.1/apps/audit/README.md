# userland/0.1/apps/audit — guest RavenFS v2.0 audit（0.2.2.5 S5）

来源：`../ravenfs/audit/`（只读独立校验器）的 guest 移植；逻辑/门判据/报告格式
与 host audit 逐项同构（`[AUDIT][SUM]` / `[AUDIT][VERDICT]` 等）。

## 形态与约束

- 复用 master 0.1 runtime 轮子：`user_printf.h`（`uprintf`/`ueprintf` → fd1 串口
  输出）、`user_string.h`、TLS/errno、`boot_blob_parser` 自有副本；**不造
  audit-rt、不链 libc/libc++/STL**。
- 自有容器/堆/XXH64：`include/audit_lib.h` + `src/audit_lib.cpp`（匿名 mmap
  堆、`a_vector`/`a_string`/`a_hash_set`/`a_sort`、标准 XXH64、输出薄层）。
  注意堆不用 `brk`：整盘文件 mmap 先落地后 brk 增长会与 VMA 冲突（ENOMEM）。
- 盘面契约头副本：`deps/disk_struct_v2.0.h`、`deps/magics.h`、
  `deps/ravenfs/rc.hpp`，字节来自 `../ravenfs/include/`；内核/ravenfs 改契约时
  同步并 `diff -q` 校验。
- **`--trace` 硬禁用**：0.1 uelf 入口无 argv，本 app 不提供/不接受 `--trace` /
  `-t` / `-v`；`AUDIT_TRACE` 宏编译期恒为 no-op（目标 ELF 无 `[TRACE]`/
  `--trace` 字符串）。只输出默认摘要（正常约 1.3 KB），永不打印逐 inode/逐节点
  trace（2TB ≈ 250MB 风险）。构建期 `check_no_libc.sh` 检查无 libc 依赖/无
  禁用标准头/无 `std::`/无 trace 字符串，与 `check_elf.sh` 一起作为 POST_BUILD
  门禁。

## 配置与运行

配置文件：`/tests/audit.cfg.blob`（boot_cfg_blob v1；源 `configs/audit.cfg`，
构建入口 `scripts/build_image.sh [--audit-cfg <绝对路径>]`，产物固定
`var/audit.cfg.blob` 打进 initramfs `/tests/audit.cfg.blob`）。

必需 key：`audit.device=/dev/...`。缺失/损坏/缺键明确失败 exit 2（不静默回退）。
配置 blob 便携说明见 `Docs/SparrowOS_user_call/uelf_boot_cfg_key_value_draft.md`。

运行时（`scripts/kshell/bdev_audit_smoke.txt` 或真机矩阵脚本入口）：

1. `openat(O_RDONLY)` 打开 `/dev/...`；`fstat` 判 `S_ISBLK`；
2. LBS 优先 `ioctl(BLKSSZGET)`，失败回退 `st_blksize`；
3. `dev_bytes` 优先 `lseek(SEEK_END)`，失败回退 `ioctl(BLKGETSIZE64)` / `st_size`；
4. 整盘 `mmap(PROT_READ, MAP_SHARED | MAP_NORESERVE)` 绑定 bdev 页缓存
   （不用 `MAP_PRIVATE` 绕开 `CONTENT_BLOCK` host），触页懒加载；
5. 审计只读：无 dirty、无 writeback；退出码 = verdict（0 pass / 1 HAS_ERROR /
   2 IO/CFG / 3 FAIL_FAST）。

验证入口：host audit（`../ravenfs/build_v20/audit/audit`）与 guest 串口
`[AUDIT]` 行用 `dev_tools/kshell-ci/verify_bdev_audit.py` 逐项核对。
