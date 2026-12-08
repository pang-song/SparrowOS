#!/usr/bin/env bash
#
# userland/0.1/build.sh —— 0.1 世代单独构建入口（人类快速迭代用）
#
# 真正的构建定义在 userland/CMakeLists.txt + userland/0.1/CMakeLists.txt；
# 本脚本只是「只刷 0.1、不碰 kernel」的便捷入口，不取树锁、
# 不写 out/human、不调 scripts/build_image.sh。
#
# 全量镜像构建（kernel + userland + initramfs）走 scripts/build_image.sh，
# 由它选择世代（SPARROW_USERLAND_GENS）。
#
# 环境变量：
#   SPARROW_USERLAND_OPT  覆盖优化档（默认 -O0；压测可传 -O2）
#   BUILD_DIR             覆盖构建目录（默认 <repo>/build-userland-0.1）
#   CMAKE_BIN             覆盖 cmake 可执行（默认 cmake）
# 注意：0.1 与 0.0 共用 userland/CMakeLists.txt，但构建目录分开，
# 避免同一个 build 目录被两套世代选择来回改 cache。
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd "$here/../.." && pwd)
build_dir=${BUILD_DIR:-$repo/build-userland-0.1}
CMAKE_BIN=${CMAKE_BIN:-cmake}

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
exec "$CMAKE_BIN" --build "$build_dir"
