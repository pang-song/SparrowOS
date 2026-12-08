cmake_minimum_required(VERSION 3.15)

# userland/CMakeLists.txt —— SparrowOS 用户态独立 CMake 工程
#
# 为什么独立成工程、不并入顶层 kernel CMake（2026-12-08 设计方拍板）：
#   · 顶层 cmake/compile-options.cmake 的全局假设是 kernel 专属的：
#     -mcmodel=large（高半区寻址）、-g -O0/-O2 由 CMAKE_BUILD_TYPE 绑定。
#     userland 并入就得每个 target 反向 override，属于「隐式耦合 + 静默生效」。
#   · userland 的优化档希望与 kernel 解耦（kernel Debug=-O0 压测时，
#     userland 可能仍要 -O2）。独立工程天然各管各的。
#   · 宪法 §1.4「两 ELF 世界」：两个 freestanding 世界本来就该有两套构建，
#     共享的只有头文件（src/include 的 ABI 常量）与 g++ 工具链。
#
# 世代（generation）按目录分层：userland/<gen>/CMakeLists.txt。
# 世代之间的差异（FPU/libc/TLS 是否解禁）体现在各自的 flags INTERFACE 库里。
project(SparrowUserland LANGUAGES CXX)

# 仓库根（userland 的上一级）：与 kernel 共享 src/include 的 UABI 头。
get_filename_component(SPARROW_REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)

# 宪法 §1.2 的口径延续到用户态镜像：只认 g++。
if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    message(FATAL_ERROR
        "userland 只允许 g++（GNU）；当前编译器 = ${CMAKE_CXX_COMPILER_ID}")
endif()

# freestanding：不链 CMake 默认的 -lstdc++ / -lm；
# libgcc 由各 target 显式 target_link_libraries(... gcc) 追加（顺序才对）。
set(CMAKE_CXX_STANDARD_LIBRARIES "")

# 世代选择：分号分隔，如 "0.0" 或 "0.0;0.1"。
# build_image.sh 用环境变量 SPARROW_USERLAND_GENS 覆盖，不写死在这里。
set(SPARROW_USERLAND_GENS "0.0;0.1" CACHE STRING
    "要构建的用户态世代（分号分隔），每个名字对应 userland/<gen>/CMakeLists.txt")

# 优化档与 kernel 解耦：kernel 走 CMAKE_BUILD_TYPE，userland 走这个开关。
# 默认 -O0 与 0.0 世代此前的隐式档一致（改默认值会改变被测产物，不静默换）。
set(SPARROW_USERLAND_OPT "-O0" CACHE STRING
    "用户态优化档，独立于 CMAKE_BUILD_TYPE（压测可传 -O2）")

foreach(_gen IN LISTS SPARROW_USERLAND_GENS)
    if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${_gen}/CMakeLists.txt")
        message(FATAL_ERROR
            "userland 世代 '${_gen}' 不存在：缺 ${_gen}/CMakeLists.txt")
    endif()
    add_subdirectory("${_gen}")
endforeach()
