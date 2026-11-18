# compile-options.cmake — 全局编译选项
# =========================================

# 构建类型默认 Debug
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE "Debug"
        CACHE STRING "Choose the type of build (Debug or Release)" FORCE)
endif()

# 代码模型（仅 CXX）
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -mcmodel=large")

# 「用清零代替构造」是静默 UB：类型一旦长出非平凡成员（如 f3885a9 后的
# locked_list，vptr 只在构造函数里写），memset 之后再使用就是 vptr=0 跳飞。
# 提成 error，逼调用方改成构造（placement new / 正确初值）。
#
# 覆盖面：只对「编译器看得到类型」的 memset 生效（memset / __builtin_memset
# 的实参是指向具体类型的对象/指针）。ksetmem_8(void*, ...) 把类型擦掉了，
# 编译器无从判断——所以结构体清零一律写 __builtin_memset(&obj, 0, sizeof obj)，
# 裸字节区（FPA 页、DMA ring、位图数组）才继续用 ksetmem_8。
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Werror=class-memaccess")

# Debug / Release 模式（只加到 C/CXX 变量上，不污染 ASM_NASM）
#
# 调试信息与优化档**解耦**：-g -gdwarf-4 两个档位都带。
# 理由：事后分析（Docs/Postmortem）靠的就是 kernel.elf 里的 DWARF 与 CFI。
# 早先 Release 只有 -O2，产出的 kernel.elf 连 .debug_info 都没有——真机 dump
# 拿回来无法符号化，等于把整条 postmortem 链路锁死在 Debug 档上。
# 代价只是文件尺寸变大；这些段不进任何 PT_LOAD，一字节 DRAM 都不占。
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    message(STATUS "Building in DEBUG mode")
    set(CMAKE_C_FLAGS   "${CMAKE_C_FLAGS}   -g -O0 -gdwarf-4")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -g -O0 -gdwarf-4")
else()
    message(STATUS "Building in RELEASE mode (with debug info)")
    set(CMAKE_C_FLAGS   "${CMAKE_C_FLAGS}   -O2 -g -gdwarf-4")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -O2 -g -gdwarf-4")
endif()

# CFI 落到 .debug_frame，不落 .eh_frame（两个档位都生效）
#
# 为什么：gcc 默认把 CFI 写进 `.eh_frame`，而 `.eh_frame` 是 SHF_ALLOC——
# 它必须进某个 PT_LOAD 才有合法地址，于是被 kld.ld 折进 `.rodata`，段名随之
# 消失；gdb 是按**段名**找 CFI 的（`.eh_frame` / `.eh_frame_hdr` /
# `.debug_frame`），名字一丢就等于一份 CFI 都没有。
# `.debug_frame` 是 SHF_ALLOC=0：只进文件、不进映像，init 的"四个命名段"
# 加载器零改动、不占 DRAM，段名原样保留，gdb 直接认。
# 将来若要做**内核内** CFI 回溯（panic 现场自己 unwind），那时才需要把
# `.eh_frame` 独立成段并让 init 多搬一段——那是契约级改动，单独一笔。
set(CMAKE_C_FLAGS   "${CMAKE_C_FLAGS}   -fno-asynchronous-unwind-tables")
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fno-asynchronous-unwind-tables")

# 语言标准
set(CMAKE_C_FLAGS   "${CMAKE_C_FLAGS}   -std=c23")
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -std=c++23")
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_EXTENSIONS ON)
set(CMAKE_KEEP_BUILD_FILES ON)
