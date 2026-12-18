# 构建入口重构设计草案（打包出 CMake，配置进 var/）

> 草案 — 2026-11-26
> 状态：待设计方审核；未动代码
> 参与：设计方（决策）、AI（方案整理）

---

## 一、问题

`make kernel_resources` 现在是“编译 + 打包”的混合入口，问题不在名字，在职责：

1. `initramfs` / `boot_cfg_blob` 是 CMake custom target，配置路径相对
   `CMAKE_SOURCE_DIR`、输出路径由 `initramfs_config.json` 的 `out_put_path`
   决定 → **configure 阶段就把“从哪读、往哪写”钉死**。
2. `boot_cfg_local` 在 configure 时往源码树写 `var/boot.cfg`。
3. 结果：worktree / 外部树 / CI 想换配置或换输出，只能改入库文件或污染源码根。
   工作区里 `initramfs_config.json` 的未提交改动（删 HZK24）就是现场证据。

`Docs/initramfs/initramfs_mkconfig.md` 早已定下纪律：**变体走 CLI，不改入库
config**。本次进一步收紧：**builder 不再提供任何隐式默认，路径全部由
`build.sh` 合成为绝对路径后显式传入**。

## 二、目标 / 非目标

目标：

- CMake 只产字节，不再负责组装 initramfs；
- 两个宿主 builder **没有默认路径**：输入、输出、`PROJECT_ROOT` 缺失或非绝对
  一律报错；
- `initramfs_config.json` 删除 `out_put_path` key，输出只能由 `--out` 给；
- `scripts/build_image.sh` 负责解析配置、合成绝对路径、创建输出目录；
- 人类默认路径零变化（`initramfs.img` 仍在源码根，TCG/KVM 工具不用改）；
- 本机 / 实机数据留在 `var/`（gitignore），不进内核仓；
- 打包清单（契约）仍然入库、可追溯。

非目标：

- 不改 blob / initramfs 的**字节格式**；
- 不在构建脚本里注入 `kshell.frontend` 语义；
- 不改 CI 的运行期隔离纪律（只动副本）；
- 不为 builder 保留“方便缺省”。想省事就在 `build.sh` 层省，不在工具层猜。

## 三、分层职责

| 层 | 职责 |
|---|---|
| CMake | 只产出字节：`kernel.elf` / `init.elf` / `panic.elf` / `ksym_kernel.ksym`（target `ksym_kernel`） / `initramfs-builder-v2` / `boot_cfg_blob_builder`；聚合入口 target `materials`（`playos_loader` 除外，单独共享锁） |
| `scripts/build_image.sh` | 解析配置 → 合成绝对路径 → 调 blob builder → 调 initramfs builder → 回读校验 → 打印产物路径 |

CMake 中移除：`kernel_resources`、`initramfs`、`boot_cfg_local`、`boot_cfg_blob`
四个 target。保留宿主工具可执行文件与 `ksym_kernel` 生成目标；打包所需字节由 `materials` 聚合目标一键并行产出。

> 决定：`kernel_resources` **直接删除**，不保留兼容别名。同批更新所有调用点。

## 四、目录与真值（决定：configs 真值 + var 覆盖）

```
configs/                         # 入库，唯一真值（保守默认）
  boot.cfg.default
  initramfs_config.json          # 打包清单 = 契约（不再含 out_put_path）
  kshell/boot.txt                # 默认空脚本
  kshell/smoke.txt               # CI 冒烟脚本
var/                             # .gitignore，本机 / 本次实验
  boot.cfg                       # 缺失时从 configs/boot.cfg.default 生成
  initramfs_config.json          # 缺失时从 configs/ 生成；改了 = 本机变体
  kshell/*.txt                   # 可选覆盖
```

解析优先级：**显式参数 > `var/` > `configs/`**。`build.sh` 负责物化 `var/`
并把它解析成绝对路径；builder 本身不参与这套优先级。

- 新 clone 自动落地 `var/`，可直接构建；
- 本机改动落 `var/`，不进 git；
- 真正的打包内容变更改 `configs/` 并提交；
- 脚本发现 `var/` 与 `configs/` 基线不一致时打印一行 warning（提示是否应提交）。

kshell 脚本：默认脚本入库（`configs/kshell/` 或继续 `scripts/kshell/`），
`var/kshell/` 只放本次运行覆盖。理由：它不是机器事实，是镜像内容的一部分。

## 五、脚本契约

```
scripts/build_image.sh --boot-cfg <abs> --initramfs-config <abs> \
                       --out-dir <abs> [--no-build]

默认（human，TCG/KVM）：
  boot.cfg        = var/boot.cfg            （缺失则 configs/boot.cfg.default）
  initramfs 配置  = var/initramfs_config.json（缺失则 configs/initramfs_config.json）
  out-dir         = <repo>/out/human        （三大件统一落这里）

固定量（不提供选项）：
  build dir       = <repo>/build/kernel        （固定，不可覆盖）
  generator       = Ninja                   （固定；configure 时显式 -G Ninja）
  输出            = <out-dir>/PlayOSloader.efi
                    <out-dir>/initramfs.img
                    <out-dir>/init.elf
                    （固定文件名，三大件）
```

实现约束：

- 脚本 `set -euo pipefail`，每步打印实际解析后的绝对路径；
- 脚本内部只调用严格版 builder，参数形态固定为：

  ```
  boot_cfg_blob_builder --in <abs input.cfg> --out <abs output.blob>

  initramfs-builder --config <abs config.json> \
                    --root   <abs repo root> \
                    --out    <abs image path>
  ```

- `initramfs-builder` 只有这三个参数，没有 `--file` / `--var` / 位置参数。
  想换某个文件的来源，就换一份完整 config（`--initramfs-config`）；
- `--kshell-script` 不做糖；CI / 实机若要用别的脚本，提供一份指向该脚本的
  config 即可；
- 输出目录由脚本创建；builder 不负责 `mkdir -p`；
- 三大件先写临时名，全部成功后 `rename` 到最终名（原子发布）；
- human 的 `out-dir` 固定为 `out/human/`；TCG/KVM/VMtest 等消费者统一改读
  这里的 `initramfs.img` / `init.elf`，`kernel.elf` 读 `build/kernel/kernel.elf`；
- 构建 generator 固定 Ninja；`build/kernel/` 不存在时由脚本执行
  `cmake -G Ninja -S . -B build/kernel -DCMAKE_CXX_COMPILER=/usr/bin/g++`；
  脚本启动前检查 `ninja` 是否存在，缺了直接报错；
- 打包后回读校验（对齐外部管的做法），至少确认镜像内 `/boot.cfg.blob`
  等于本次生成的 blob。

### 5.1 `initramfs-builder`：只留三个参数

目标接口：

```
initramfs-builder --config <abs config.json>
                  --root   <abs PROJECT_ROOT>
                  --out    <abs output image>
```

- 其它一切 CLI 选项作废：无 `--file`、无 `--var`、无位置参数；除
  `-h/--help` 外不接受任何其它开关，出现未知选项直接报错；
- `--config` / `--root` / `--out` 三必填，且都必须是绝对路径；
- 删除“PROJECT_ROOT 缺省 = config 所在目录”的推导；
- 删除 `--file` 的“替换某个 dest 的源”机制；
- config schema 一并收紧为：

  ```json
  {
    "files": [
      { "dest_path": "/kernel.elf", "src": "${PROJECT_ROOT}/kernel.elf" }
    ]
  }
  ```

  - 删除 `out_put_path`（输出只认 `--out`）；
  - 删除 `variables`（`PROJECT_ROOT` 只认 `--root`）；
  - 删除 `src_base` / `src_relative_path`，合并为单个 `src`；
  - 删除 `canonical`（当前无配置使用；boot.cfg 走预构建 blob）；
  - `src` 展开后必须是绝对路径，否则报错。

- 移除 `canonical` 后，`initramfs-builder` 不再依赖 `src/boot_cfg_praser/text_cfg.cpp`；
  `host_tools/initramfs_builder/CMakeLists.txt` 同步去掉该源文件。

> 影响：`real_mechain_test/scripts/build_sparrow_image.sh` 与
> `real_mechain_test/tools/initramfs_extra.py` 都要改成新 schema（`src` 单字段）
> 和 `--config/--root/--out` 调用形态；属外部仓改动。

### 5.2 `boot_cfg_blob_builder`：严格化

目标接口：

```
boot_cfg_blob_builder --in <abs input.cfg> --out <abs output.blob>
```

改动：

- 输入、输出都强制，且必须是绝对路径；少给、多给、相对路径都报错；
- 不再接受位置参数（与 `initramfs-builder` 统一为命名参数）；
- 删除 `var/boot.cfg` → `var/boot.cfg.blob` 的缺省行为；
- 不自动创建输出父目录（由 `build.sh` 负责）；
- 其余解析 / 校验逻辑不动。

### 5.3 并发构建禁令与锁

纪律：**同一项目目录树，同一时刻只允许一个构建在跑**。理由：固定
`build/kernel/`、源码根发布路径、共享 loader 之后，并行构建没有安全的隔离面。

实现：

- 树锁：`<repo>/.build.lock`，`flock -n`，**fail-fast**，不等待；
- 锁范围：`cmake configure` → `cmake --build build/kernel --target materials` → blob → 打包 → 三大件发布，
  整段持有；
- loader 共享锁：`PlayOSloader.efi` 来自 `../edk2`，它是多个 worktree 共享的
  兄弟目录。构建 `playos_loader` 时额外持 `<edk2>/.sparrow-loader.lock`
  （`flock -n`），避免两棵树在 `edk2/BUILD` 里互踩；
- 加锁顺序固定为**先树锁、后共享锁**；因为 fail-fast，不存在等待环；
- 若 `outsbmodules/gnu-efi` 也跨树共享，同样给它一把共享锁；若每树独立
  submodule，则树锁已够；
- `build.sh`、CI 包装脚本必须走同一套锁；
  裸 `cmake --build` / 裸 `make` 属“专家模式”，不保证互斥，文档明确写死；
- 拿不到锁时打印持有者提示（锁文件路径 + 当前树），非 0 退出，不重试；
- Ninja 只是生成器选择，不改变锁语义：Ninja 在单次构建内部并行，树锁保证
  同一时刻只有一次构建；两者不冲突。

## 六、CI / 实机路径（决定：前端不在构建脚本注入）

脚本不提供 `ci-magicbp` / `ci-script` 枚举，也不认 `kshell.frontend`。
前端选型写在 boot.cfg 里：

- CI：`scripts/build_image.sh --boot-cfg <abs ci.cfg>
  --initramfs-config <abs ci_config.json> --out-dir <abs work>`
  （`<ci.cfg>` 里写 `kshell.frontend=3` 或 `4` + 脚本键；CI config 指向自己的
  脚本源。可入库为 `configs/boot.cfg.ci` + `configs/initramfs_config.ci.json`，
  也可由 CI 临时生成）；
- 实机：由 `real_mechain_test` 合并 `configs/boot.cfg.default` +
  `machines/<m>/machine.json` 产出最终 boot.cfg 与完整 config，再显式传入
  kernel 仓的 `--boot-cfg` / `--initramfs-config` / `--out-dir`。
  机器隐私只在外部仓。
- 外部仓若绕过 `build.sh` 直接调 builder，也必须自己合成绝对路径，并遵守
  “三参数、无覆盖”的接口。
- 现有 `run-ci.sh` 的“复制镜像 + 后补 frontend”仍可作为运行期隔离手段；
  是否改为构建期吃 `configs/boot.cfg.ci`，另开一笔。

## 七、删除 / 迁移清单

CMake：

- `CMakeLists.txt`：删 `kernel_resources`、`initramfs`、`boot_cfg_local`、
  `boot_cfg_blob` 及相应 `add_dependencies`；
- `cmake/ensure_boot_cfg.cmake`：若无其他引用则删除；
- 保留 host tools 的 `add_executable` 与 `ksym_kernel`；
- 构建目录固定为 `build/kernel/`，generator 固定 Ninja；`build/kernel` 不存在时由
  `build.sh` 负责
  `cmake -G Ninja -S . -B build/kernel -DCMAKE_CXX_COMPILER=/usr/bin/g++`；
- `host_tools/src_loc_dumper.cpp`：`PJ_ROOT_PATH` 从源码根改到
  `CMAKE_BINARY_DIR`（读 `build/kernel/kernel.elf` 与 `build/kernel/init.elf`，
  写 `build/kernel/ksymbols.bin`），否则固定构建目录后找不到输入；
- `.gitignore` 增加 `/.build.lock`（以及 loader 共享锁若落在本仓）。

Config / 文档：

- `initramfs_config.json`：从仓库根移到 `configs/`，按新 schema 重写
  （`files[].{dest_path, src}`，删除 `variables` / `out_put_path` /
  `src_base` / `src_relative_path` / `canonical`）；
  产物路径改指 `build/kernel/kernel.elf`、`build/kernel/ksymbols.bin`、
  `build/kernel/panic.elf`；
  工作区里已有的 **HZK24 删除属有意变更，已作为独立 commit 先行提交**，
  搬家时带上该结果即可；
- `Docs/initramfs/initramfs_mkconfig.md` 与 `example_config.json`：
  同步改成新 schema，CLI 一节改为“只有 `--config/--root/--out`，全部绝对”；
- `Docs/text_config_syntax_draft.md`：删掉“`canonical: keyvalue` 旧纯文本
  构建路径”的引用（该模式一并移除）；
- `configs/boot.cfg.default` 保持为入库基线，`var/boot.cfg` 由脚本物化。

调用点：

- （旧 `onekey_local_test.sh` 已删除，直接走 `scripts/build_image.sh` 管线）
  （同时处理其中的 `git pull`，违反本地 git 纪律）；
- `Docs/CONSTITUTION.md`：
  - §1.2：构建入口固定 `build/kernel/`，TCG 读
    `build/kernel/kernel.elf` + `out-dir/init.elf` / `out-dir/initramfs.img`；
  - §1 新增“同树单构建 + `flock -n` fail-fast”纪律；
  - §八：构建入口改为 `scripts/build_image.sh`，`make kernel_resources` 删除；
- `dev_tools/tcg-trace/tcg-trace.sh`、`dev_tools/kvm-run/kvm-run.sh`：
  `kernel.elf` 改读 `$REPO_ROOT/build/kernel/kernel.elf`；
  `init.elf` / `initramfs.img` 默认改读 `$REPO_ROOT/out/human/`；
- `dev_tools/kshell-ci/run-ci.sh`、`dev_tools/kshell-ci/run-script.sh`：
  默认 `initramfs.img` / `init.elf` 改读 `$K/out/human/`；
- 工作区兄弟脚本（不在本仓提交，需同步改）：
  - `../VMtest.sh`：`ROOTFS_SRC` / `INIT_SRC` 改指
    `kernel/out/human/initramfs.img` / `kernel/out/human/init.elf`；
  - `../VMtest-nosudo.sh`：同上；
  - `../installandtestonthismechain.sh`：`WhereInitramfs` / `WhereInit` 同上；
- `README.md`、`src/init/CMakeLists.txt`、`src/panic/CMakeLists.txt` 中的
  `make kernel_resources` 提示文本；
- 外部 `real_mechain_test` 的 `build_sparrow_image.sh`：
  位置参数改成 `--config`，`--out` 改成 `--out-dir`，并保证所有路径绝对。

## 八、遗留待确认

1. `configs/boot.cfg.default` 里的两个真实卷 UUID
   （`kshell_log.target_uuid`、`panic.dump.target_volume_uuid`）是否算
   §7.8 的机器事实。建议入库默认清空/占位，真实值进 `var/` 或机器 profile。
2. `configs/boot.cfg.ci` 是否入库，还是由 CI 每次生成。

## 九、建议落地顺序（每步可编译）

1. 严格化两个 builder（三必填 / 绝对路径 / 删 `out_put_path`），同时把
   `CMakeLists.txt` 里 `initramfs` target 的调用改成新接口，保持
   `make initramfs` 暂时可用；
2. 加 `scripts/build_image.sh`：固定 `build/kernel/` + Ninja、`flock -n` 树锁、
   `configs/` 基线 + `var/` 物化、`--out-dir out/human` 三大件发布；
   `ksymbols_dumper` 的根路径改到 `build/kernel/`；
3. 删除 CMake 的四个 target，更新 `CONSTITUTION`、TCG/KVM/CI 的
   `kernel.elf` 与 `out/human` 路径，以及 `../VMtest.sh` 等兄弟脚本；
4. loader 共享锁接入；CI / 外部仓迁移；UUID 清理单独一笔。
