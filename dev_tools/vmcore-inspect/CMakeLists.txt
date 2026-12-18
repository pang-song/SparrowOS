# vmcore-inspect —— 宿主侧 ELF core 解析器（独立于内核构建）
#
# 为什么要独立 CMake 工程而不是塞进根 CMakeLists：
#   根工程是 freestanding 内核构建（-nostdlib / -ffreestanding / 禁 libc），
#   本工具恰好相反（用 libc/libstdc++ 读文件、格式化输出）。两者的编译选项
#   不能共处一个 target 树（早年的 symbols_dumper 就是硬塞进来的历史例外，
#   已随旧 ksymbols.bin 一起删除）；本工具单独成树。
#
# 唯一依赖：内核源码树里的 ABI 头（src/include/abi/sparrowos_vmcore.h 及它
# 引到的 memory/memory_base.h），保证盘上结构只有一份定义。
#
#   cmake -S dev_tools/vmcore-inspect -B build/vmcore-inspect
#   cmake --build build/vmcore-inspect
#   ./build/vmcore-inspect/vmcore-inspect foo.vmcore
cmake_minimum_required(VERSION 3.15)
project(vmcore_inspect LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

# 默认假设本目录是 <kernel>/dev_tools/vmcore-inspect；可用 -DSPARROWOS_KERNEL_ROOT=...
# 指定内核源码根（worktree / 交叉取头时用）。
if(NOT DEFINED SPARROWOS_KERNEL_ROOT)
    get_filename_component(SPARROWOS_KERNEL_ROOT
                           "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
endif()

add_executable(vmcore-inspect vmcore-inspect.cpp)

target_include_directories(vmcore-inspect PRIVATE
    "${SPARROWOS_KERNEL_ROOT}/src/include"
)

target_compile_options(vmcore-inspect PRIVATE -Wall -Wextra)
