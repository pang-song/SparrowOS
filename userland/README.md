# userland/ —— SparrowOS 用户态世界

用户态程序按 **UABI 世代** 分目录，与 kernel 仓的内核代码共享 `src/include`
下的 ABI 常量，但构建完全独立（独立 CMake 工程，不并入顶层 kernel CMake）。

> 0.0 世代已于 2026-12-19 按设计方决定整体删除；当前只保留 0.1 世代。

```
userland/
├── CMakeLists.txt        独立工程入口：世代选择 + 优化档开关
├── tools/check_elf.sh    严格 ELF ABI 自检（CMake POST_BUILD 与 build.sh 共用）
└── 0.1/                  0.1 世代（FPU 解禁）：freestanding，无 libc/TLS 外部依赖
    ├── CMakeLists.txt    本世代 flags INTERFACE 库 + app 清单
    ├── apps/             用户态测试 / 自检 / 压测程序
    ├── include/          程序侧头（user_runtime.h、线程/TLS/futex 等）
    ├── include/abi/      boot_cfg_blob 等 UABI 副本头
    ├── link/user_std.ld  默认链接脚本
    ├── runtime/          公共 runtime：_start / 内存原语 / syscall shim
    └── build.sh          单独刷 userland 的便捷入口（不碰 kernel）
```

## 构建

- **全量镜像**（kernel + userland + initramfs）：`scripts/build_image.sh`。
  userland 在同一把树锁内、initramfs 打包之前重编，镜像里永远是当前源码。
- **只刷 userland**：`userland/0.1/build.sh`（构建目录与产物均在
  `build/userland-0.1/`；与 `scripts/build_image.sh` 共用树锁
  `<repo>/.build.lock`，并发启动时 fail-fast 拒绝）。

## 世代选择与优化档

| 参数 | 默认 | 说明 |
|---|---|---|
| `SPARROW_USERLAND_GENS`（环境变量 / CMake cache） | `0.1` | 分号分隔；每个名字对应 `userland/<gen>/CMakeLists.txt` |
| `SPARROW_USERLAND_OPT`（CMake cache） | `-O0` | 用户态优化档，**独立于** kernel 的 `CMAKE_BUILD_TYPE` |

## 为什么是独立 CMake 工程（2026-12-08 设计方拍板）

顶层 kernel CMake 的全局 `CMAKE_CXX_FLAGS` 是 kernel 专属假设：
`-mcmodel=large`（高半区寻址）、`-g -O0/-O2` 跟随 `CMAKE_BUILD_TYPE`。
userland 并入顶层就得每个 target 反向 override，属于隐式耦合；而
「用户态优化档与内核解耦」又正是需要的能力。独立工程零污染地拿到
CMake 的依赖追踪/增量构建，同时守住「两 ELF 世界」（宪法 §1.4）的边界。

## 何时再动构建方式

出现以下任一情况再改（改动前先写草案，设计方拍板）：

1. 两个以上 app 共享私有库（现在只有一份公共 runtime，够用）；
2. per-app 编译选项开始分化（现在同世代同 flags）；
3. 全量重建明显拖慢迭代；
4. 新的世代需要另一套工具链（如交叉编译）。

届时优先仍是「独立工程 + 按世代 add_subdirectory」，不回头并入顶层 kernel 树。
