# postmortem —— 转储事后分析工具集
#
# 为什么是独立 CMake 工程：根工程是 freestanding 内核构建（-nostdlib / 禁 libc），
# 本工具相反（宿主 libc/libstdc++ 读文件）。两套编译选项不能共处一个 target 树。
#
# 依赖：只有内核源码树里的 ABI 头（src/include/abi/*，保证盘上结构只有一份定义）。
# libipt（stage 4 PT 全解）**不是**本工程的构建依赖 —— 缺它时 pm-pt 只做 triage。
#
#   cmake -S dev_tools/postmortem -B build-postmortem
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

# ── pm-pt：PT 全解（stage 4 的 decode 半段） ──────────────────────────
# 需要 Intel libipt。它不在发行版里（pacman / AUR 都没有），所以本机自己构建，
# 用 -DLIBIPT_ROOT=<目录> 或环境变量 LIBIPT_ROOT 指过去。
# ⚠ 绝对路径不进仓库：找不到就只是不构建 pm-pt，其它阶段照跑。
# LIBIPT_ROOT 指向 libipt 的**构建目录**（源码树 build 之后：
# include/intel-pt.h 是生成物，lib/libipt.so.2 在那）。装到系统前缀时也可以指前缀。
find_path(LIBIPT_INCLUDE_DIR intel-pt.h
    HINTS ${LIBIPT_ROOT} $ENV{LIBIPT_ROOT}
    PATH_SUFFIXES include libipt/include)
find_library(LIBIPT_LIBRARY ipt
    HINTS ${LIBIPT_ROOT} $ENV{LIBIPT_ROOT}
    PATH_SUFFIXES lib build)
if(LIBIPT_INCLUDE_DIR AND LIBIPT_LIBRARY)
    message(STATUS "libipt: ${LIBIPT_LIBRARY}")
    add_executable(pm-pt pm-pt.cpp)
    target_include_directories(pm-pt PRIVATE
        "${SPARROWOS_KERNEL_ROOT}/src/include" "${LIBIPT_INCLUDE_DIR}")
    target_link_libraries(pm-pt PRIVATE "${LIBIPT_LIBRARY}")
    target_compile_options(pm-pt PRIVATE -Wall -Wextra -Wno-missing-field-initializers)
    target_compile_definitions(pm-pt PRIVATE HAVE_LIBIPT=1)
else()
    message(STATUS "libipt 未找到（-DLIBIPT_ROOT=... 或环境变量 LIBIPT_ROOT）→ 跳过 pm-pt")
endif()
