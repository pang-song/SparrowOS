# spdb-tester —— SpDB 数据链路 tester / SUT（宿主工具）
#
# 为什么是独立 CMake 工程：根工程是 freestanding 内核构建（-nostdlib / 禁 libc），
# 本工具相反（宿主 libc 走 AF_PACKET）。两套编译选项不能共处一个 target 树。
# 与 dev_tools/postmortem 同一口径。
#
#   cmake -S dev_tools/spdb-tester -B build-spdb-tester
#   cmake --build build-spdb-tester
#
# 产物：build-spdb-tester/spdb-tester
cmake_minimum_required(VERSION 3.15)
project(sparrowos_spdb_tester LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

add_executable(spdb-tester spdb_tester.cpp)

# 头文件与实现同目录，不用额外 include 路径；_GNU_SOURCE 也由源文件自证。
target_compile_options(spdb-tester PRIVATE -Wall -Wextra)

# 运行时需要 CAP_NET_RAW（AF_PACKET 原始套接字）：
#   sudo build-spdb-tester/spdb-tester --iface <if>
# 或者一次性给能力（比 setuid root 的权限面小）：
#   sudo setcap cap_net_raw,cap_net_admin+ep build-spdb-tester/spdb-tester
