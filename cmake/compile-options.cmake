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

# ── 优化档：只有 Debug(-O0) / Release(-O2) 两档，Release 就是 O2 ──────────
#
# 必须先清空 CMake 内置的配置档，否则下面的 -O2 会被覆盖：
#   CMake 自带 CMAKE_{C,CXX}_FLAGS_RELEASE = "-O3 -DNDEBUG"，而编译命令的
#   拼装顺序是 <CMAKE_*_FLAGS> <CMAKE_*_FLAGS_<CONFIG>> —— 内置档排在后面，
#   「最后出现的优化档获胜」。于是 -DCMAKE_BUILD_TYPE=Release 实际产出
#   -O3 -DNDEBUG，任何标称 "O2 档" 的测试其实跑在 O3 上，矩阵数据不可信。
#   （曾据此误判，见 Docs/Debug/BUG_mmio_optimized_away_draft.md §2.1）
#   清空后，本文件的 -O2 成为 Release 的唯一优化档。
#
# 其他内置档一起清空并显式拒绝：不留 RELWITHDEBINFO(-O2 -g -DNDEBUG) /
# MINSIZEREL(-Os) 这类"看起来能用"的暗档，选错就报错，不静默降级。
#
# 断言口径 —— **静态断言在任何档位、任何构建下都必须验**：
#   本树没有运行期 assert()（扫描全树 57 处命中全是 static_assert）。
#   static_assert 是编译期常量求值，不受 -O 档位影响，也不受 NDEBUG 影响
#   （NDEBUG 只控制 <cassert> 里的运行期 assert）。所以这里**不注入
#   -DNDEBUG**：它在本树是空操作，留着只会让后来人误以为"关了断言"。
#   将来若真的引入运行期断言，必须单独一笔设计其开关，不许顺手挂 NDEBUG。
foreach(_cfg RELEASE MINSIZEREL RELWITHDEBINFO)
    set(CMAKE_C_FLAGS_${_cfg}   "" CACHE STRING "由 cmake/compile-options.cmake 接管" FORCE)
    set(CMAKE_CXX_FLAGS_${_cfg} "" CACHE STRING "由 cmake/compile-options.cmake 接管" FORCE)
endforeach()
unset(_cfg)

# 调试信息与优化档**解耦**：-g -gdwarf-4 两个档位都带。
# 理由：事后分析（Docs/Postmortem）靠的就是 kernel.elf 里的 DWARF 与 CFI。
# 早先 Release 只有 -O2，产出的 kernel.elf 连 .debug_info 都没有——真机 dump
# 拿回来无法符号化，等于把整条 postmortem 链路锁死在 Debug 档上。
# 代价只是文件尺寸变大；这些段不进任何 PT_LOAD，一字节 DRAM 都不占。
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    message(STATUS "Building in DEBUG mode (-O0, with debug info)")
    set(CMAKE_C_FLAGS   "${CMAKE_C_FLAGS}   -g -O0 -gdwarf-4")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -g -O0 -gdwarf-4")
elseif(CMAKE_BUILD_TYPE STREQUAL "Release")
    message(STATUS "Building in RELEASE mode (-O2, with debug info)")
    set(CMAKE_C_FLAGS   "${CMAKE_C_FLAGS}   -O2 -g -gdwarf-4")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -O2 -g -gdwarf-4")
else()
    # 只认 Debug / Release。别的名字（含 RelWithDebInfo / MinSizeRel /
    # 空串）一律拒绝，避免"以为在测某档、其实被测档是内置默认"。
    message(FATAL_ERROR
        "不支持的 CMAKE_BUILD_TYPE='${CMAKE_BUILD_TYPE}'；"
        "本工程只接受 Debug(-O0) 与 Release(-O2)。")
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

# 语言标准：显式旗标是唯一来源，不再设 CMAKE_C_STANDARD / CMAKE_C_EXTENSIONS。
# 为什么：本工程最低 CMake 3.15，旧版不认 C_STANDARD=23；同时声明 C11 与
# -std=c23 会让生成器参数顺序决定最终标准，可能把 C23 静默降级为 gnu11。
set(CMAKE_C_FLAGS   "${CMAKE_C_FLAGS}   -std=c23")
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -std=c++23")
set(CMAKE_KEEP_BUILD_FILES ON)
