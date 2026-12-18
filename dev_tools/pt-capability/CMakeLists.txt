# pt-capability —— 逐逻辑处理器枚举 Intel PT 能力
#
# 为什么独立 CMake 工程：与 dev_tools/vmcore-inspect 同理由 —— 根工程是
# freestanding 内核构建（-nostdlib / 禁 libc），本工具反过来要用 libc 的
# sched_setaffinity / sched_getcpu。两者不能共处一个 target 树。
#
# 本工具不依赖内核头：它是「观测硅片」的尺子，判据直接抄 SDM Table 36-11 /
# 36-12。故意不与 src/include/arch/x86_64/intel_processor_trace.h 共用常量，
# 免得两边一起抄错还互相印证。
#
#   cmake -S dev_tools/pt-capability -B build-pt-capability
#   cmake --build build-pt-capability
#   ./build-pt-capability/pt-capability
cmake_minimum_required(VERSION 3.15)
project(pt_capability LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

add_executable(pt-capability pt-capability.cpp)

target_compile_options(pt-capability PRIVATE -Wall -Wextra)
