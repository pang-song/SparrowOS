#!/bin/sh
# build.sh —— 编译 dram_probe（host 侧用户态程序，只需 gcc + libc）
set -e
cd "$(dirname "$0")"
${CC:-gcc} -O2 -Wall -Wextra -o dram_probe  dram_probe.c -pthread
${CC:-gcc} -O2 -Wall -Wextra -o mchbar_dump mchbar_dump.c
echo "built: $(pwd)/dram_probe, $(pwd)/mchbar_dump"
