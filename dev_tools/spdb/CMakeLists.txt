# =============================================================================
# dev_tools/spdb —— SpDB tester 侧工具集（宿主 libc / C++23）
#
# 为什么是独立 CMake 工程：根工程是 freestanding 内核构建（-nostdlib / 禁 libc），
# 本工具相反（宿主 libc / AF_PACKET / unix socket）。两套编译选项不能共处
# 一个 target 树；与 dev_tools/spdb-tester、dev_tools/postmortem 同一口径。
#
#   cmake -S dev_tools/spdb -B /tmp/build-spdb
#   cmake --build /tmp/build-spdb -j
#
# 产物：spdbd、spdb-run、spdb-tail、spdb-status、spdb-emu
#
# 帧格式唯一真值 = 内核头 src/include/net/spdb/spdb_frame_common.h，
# 本工程通过 include 路径直接引用，**不复制偏移/常量**。
# =============================================================================
cmake_minimum_required(VERSION 3.15)
project(sparrowos_spdb LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

# 公共配置：头文件根（本目录 + 内核 src/include）。所有产物共用。
add_library(spdb_common INTERFACE)
target_include_directories(spdb_common INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src/include)
target_compile_options(spdb_common INTERFACE -Wall -Wextra)

add_executable(spdbd      daemon/spdbd.cpp)
add_executable(spdb-run   cli/spdb_run.cpp)
add_executable(spdb-tail  cli/spdb_tail.cpp)
add_executable(spdb-status cli/spdb_status.cpp)
add_executable(spdb-emu   emu/spdb_emu.cpp)

target_link_libraries(spdbd       PRIVATE spdb_common)
target_link_libraries(spdb-run    PRIVATE spdb_common)
target_link_libraries(spdb-tail   PRIVATE spdb_common)
target_link_libraries(spdb-status PRIVATE spdb_common)
target_link_libraries(spdb-emu    PRIVATE spdb_common)

# 运行时权限说明（写在注释里，不自动执行）：
#   AF_PACKET 后端需要 CAP_NET_RAW / CAP_NET_ADMIN：
#     sudo setcap cap_net_raw,cap_net_admin+ep <build>/spdbd
#   QEMU socket 后端（qemu: / qemu-listen:）完全不需要特权。
#   spdb-run / spdb-status / spdb-emu 永不碰网卡，永远不需要特权。
