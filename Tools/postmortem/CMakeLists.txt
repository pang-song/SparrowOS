# postmortem —— 转储事后分析工具集
#
# 为什么是独立 CMake 工程：根工程是 freestanding 内核构建（-nostdlib / 禁 libc），
# 本工具相反（宿主 libc/libstdc++ 读文件）。两套编译选项不能共处一个 target 树。
#
# 依赖：只有内核源码树里的 ABI 头（src/include/abi/*，保证盘上结构只有一份定义）。
# libipt（stage 4 PT 全解）**不是**本工程的构建依赖 —— 缺它时 pm-pt 只做 triage。
#
#   cmake -S Tools/postmortem -B build-postmortem
#   cmake --build build-postmortem
cmake_minimum_required(VERSION 3.15)
project(sparrowos_postmortem LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

if(NOT DEFINED SPARROWOS_KERNEL_ROOT)
    get_filename_component(SPARROWOS_KERNEL_ROOT
                           "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
endif()

add_executable(pm-dump pm-dump.cpp)

target_include_directories(pm-dump PRIVATE
    "${SPARROWOS_KERNEL_ROOT}/src/include"
)

# memory_base.h 里有历史遗留的聚合初始化，-Wmissing-field-initializers 会刷屏；
# 该告警与工具本身无关，不在这里修内核头。
target_compile_options(pm-dump PRIVATE -Wall -Wextra -Wno-missing-field-initializers)
