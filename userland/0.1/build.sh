#!/usr/bin/env bash
#
# userland/0.1/build.sh —— 0.1 世代单独构建入口（人类快速迭代用）
#
# 真正的构建定义在 userland/CMakeLists.txt + userland/0.1/CMakeLists.txt；
# 本脚本只是「只刷 0.1、不碰 kernel」的便捷入口，遵守与
# scripts/build_image.sh 相同的树锁 <repo>/.build.lock（flock -n，fail-fast；
# 锁序只涉及树锁，不取 loader 共享锁），不写 out/human、不调 build_image.sh。
#
# 全量镜像构建（kernel + userland + initramfs）走 scripts/build_image.sh，
# 由它选择世代（SPARROW_USERLAND_GENS）。build_image.sh 内部直接配置
# build/userland，不调用本脚本——不存在已持锁下的嵌套 flock；若将来改为
# 调用本脚本，必须先处理已持锁复用，不能再获取同一把树锁。
#
# 环境变量：
#   SPARROW_USERLAND_OPT  覆盖优化档（默认 -O0；压测可传 -O2）
#   BUILD_DIR             覆盖构建目录（默认 <repo>/build/userland-0.1）
#   CMAKE_BIN             覆盖 cmake 可执行（默认 cmake）
# 注意：0.1 与 0.0 共用 userland/CMakeLists.txt，但构建目录分开，
# 避免同一个 build 目录被两套世代选择来回改 cache。
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd "$here/../.." && pwd -P)
build_dir=${BUILD_DIR:-$repo/build/userland-0.1}
CMAKE_BIN=${CMAKE_BIN:-cmake}

# ── 树锁：与 scripts/build_image.sh 同一把 <repo>/.build.lock ──────────
# 两者虽用不同 CMake 构建目录，但 link 输出固定落 build/userland-0.1/*，
# 且打包会读取这批 ELF；同一时刻只允许一个入口写本树构建产物。
mkdir -p "$repo"
exec {lock_fd}>"$repo/.build.lock"
if ! flock -n "$lock_fd"; then
    echo "userland/0.1/build.sh: error: 另一构建正持有 $repo/.build.lock；本树同一时刻只允许一个构建" >&2
    exit 1
fi
trap 'flock -u "$lock_fd" 2>/dev/null || true' EXIT

configure_args=(
    -G Ninja
    -S "$repo/userland"
    -B "$build_dir"
    -DCMAKE_CXX_COMPILER=/usr/bin/g++
    -DSPARROW_USERLAND_GENS=0.1
)
if [ -n "${SPARROW_USERLAND_OPT:-}" ]; then
    configure_args+=("-DSPARROW_USERLAND_OPT=$SPARROW_USERLAND_OPT")
fi

"$CMAKE_BIN" "${configure_args[@]}" >/dev/null
"$CMAKE_BIN" --build "$build_dir"
