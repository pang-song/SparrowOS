#!/usr/bin/env bash
#
# userland/0.0/build.sh —— 0.0 世代单独构建入口（人类快速迭代用）
#
# 真正的构建定义在 userland/CMakeLists.txt + userland/0.0/CMakeLists.txt；
# 本脚本只是「只刷 userland、不碰 kernel」的便捷入口，不取树锁、
# 不写 out/human、不调 scripts/build_image.sh。
#
# 全量镜像构建（kernel + userland + initramfs）走 scripts/build_image.sh，
# 它会在同一把树锁内调用同一个 CMake 工程，保证打包的永远是刚编出来的产物。
#
# 环境变量：
#   SPARROW_USERLAND_OPT  覆盖优化档（默认 -O0；压测可传 -O2）
#   BUILD_DIR             覆盖构建目录（默认 <repo>/build/userland-0.0）
#   CMAKE_BIN             覆盖 cmake 可执行（默认 cmake）
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd "$here/../.." && pwd)
build_dir=${BUILD_DIR:-$repo/build/userland-0.0}
CMAKE_BIN=${CMAKE_BIN:-cmake}

configure_args=(
    -G Ninja
    -S "$repo/userland"
    -B "$build_dir"
    -DCMAKE_CXX_COMPILER=/usr/bin/g++
    -DSPARROW_USERLAND_GENS=0.0
)
if [ -n "${SPARROW_USERLAND_OPT:-}" ]; then
    configure_args+=("-DSPARROW_USERLAND_OPT=$SPARROW_USERLAND_OPT")
fi

"$CMAKE_BIN" "${configure_args[@]}" >/dev/null
exec "$CMAKE_BIN" --build "$build_dir"
