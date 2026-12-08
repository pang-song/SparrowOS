# userland/0.0/CMakeLists.txt —— 0.0 世代（UMMU）用户程序
#
# 世代属性（不是 userland 全局属性）：
#   · freestanding C++，-mgeneral-regs-only —— kernel 未解禁 FPU/GS/FS；
#   · 无 libc / TLS / 动态链接，全部静态链接 + 严格 ELF ABI
#     （Docs/SparrowOS_user_call/user_program_profile_v0.0_draft.md）。
# 0.1 解禁 FPU/libc 后是另一套 flags，另建 userland/0.1/，互不影响。

# target 名前缀：目录名 "0.0" 带点，直接拼进 target 名会散进生成器，
# 统一用 ul_0_0_ 前缀，源目录/输出路径保持真实的 0.0。
set(GEN_TAG "0_0")

# ── 本世代公共编译选项 ────────────────────────────────────────────
add_library(ul_${GEN_TAG}_flags INTERFACE)
target_compile_options(ul_${GEN_TAG}_flags INTERFACE
    $<$<COMPILE_LANGUAGE:CXX>:
    -std=c++23
    -ffreestanding -nostdlib -static
    -fno-exceptions -fno-rtti
    -fno-threadsafe-statics -fno-use-cxa-atexit
    -fno-stack-protector -fno-PIC
    -mgeneral-regs-only
    -fno-asynchronous-unwind-tables -fno-unwind-tables
    -Wall -Wextra
    ${SPARROW_USERLAND_OPT}
    >)
target_include_directories(ul_${GEN_TAG}_flags INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${SPARROW_REPO_ROOT}/src/include)

# ── 公共 runtime：_start / 内存原语 / syscall shim ────────────────
# OBJECT 库只编一次，各 app 用 $<TARGET_OBJECTS:...> 注入（与 kernel 的
# 模块化纪律同构，但这里是用户态世界，不碰 kernel 的 OBJECT 库）。
add_library(ul_${GEN_TAG}_runtime OBJECT runtime/runtime.cpp)
target_link_libraries(ul_${GEN_TAG}_runtime PRIVATE ul_${GEN_TAG}_flags)

# 产物固定落 <gen>/build/：configs/initramfs_config.json 引用的就是这里，
# 换 CMake 不动打包路径（也便于人类直接跑单个程序）。
set(UL_OUT_DIR ${CMAKE_CURRENT_SOURCE_DIR}/build)

# ── 一个用户程序 = 自己的 main + 公共 runtime ─────────────────────
# ul00_app(<name> <src> [<linker-script>])
#   第三个参数可选：自定义链接脚本，默认 link/user.ld（严格 4K 对齐版）。
#   验收「非页对齐 FileSiz/MemSiz」的程序显式传 link/user_unpadded.ld。
function(ul00_app name src)
    set(_tgt ul_${GEN_TAG}_${name})
    if(ARGC GREATER 2)
        if(ARGC GREATER 3)
            message(FATAL_ERROR "ul00_app(${name}): too many arguments")
        endif()
        set(_ld_script ${ARGV2})
    else()
        set(_ld_script ${CMAKE_CURRENT_SOURCE_DIR}/link/user.ld)
    endif()
    add_executable(${_tgt} ${src} $<TARGET_OBJECTS:ul_${GEN_TAG}_runtime>)
    target_link_libraries(${_tgt} PRIVATE ul_${GEN_TAG}_flags gcc)
    target_link_options(${_tgt} PRIVATE
        -nostdlib -static -no-pie
        -Wl,--build-id=none
        -Wl,-z,max-page-size=0x1000
        -Wl,-z,noseparate-code
        -T${_ld_script})
    set_target_properties(${_tgt} PROPERTIES
        OUTPUT_NAME ${name}
        RUNTIME_OUTPUT_DIRECTORY ${UL_OUT_DIR}
        LINK_DEPENDS ${_ld_script})
    # 严格 ELF ABI 自检：构建即验收，失败 = 构建失败（不产出半成品）。
    add_custom_command(TARGET ${_tgt} POST_BUILD
        COMMAND ${SPARROW_REPO_ROOT}/userland/tools/check_elf.sh
                $<TARGET_FILE:${_tgt}>
        COMMENT "strict ELF ABI check: ${name}")
endfunction()

ul00_app(uhello     apps/uhello/uhello.cpp)
ul00_app(nanosleep  apps/nanosleep/nanosleep.cpp)

# 同一份 ufault.cpp 编四个程序，各触发一种 ring3 异常（#PF / #UD / #DE / #GP）。
ul00_app(ufault_pf  apps/ufault/ufault.cpp)
target_compile_definitions(ul_${GEN_TAG}_ufault_pf PRIVATE UF_KIND=1)
ul00_app(ufault_ud  apps/ufault/ufault.cpp)
target_compile_definitions(ul_${GEN_TAG}_ufault_ud PRIVATE UF_KIND=2)
ul00_app(ufault_de  apps/ufault/ufault.cpp)
target_compile_definitions(ul_${GEN_TAG}_ufault_de PRIVATE UF_KIND=3)
ul00_app(ufault_gp  apps/ufault/ufault.cpp)
target_compile_definitions(ul_${GEN_TAG}_ufault_gp PRIVATE UF_KIND=4)

# 用户栈懒补页 / 零初始化验收（配合 8 MiB 栈区间 + #PF 懒分配）。
ul00_app(ustack apps/ustack/ustack.cpp)

# 非页对齐 FileSiz/MemSiz 验收：改用 link/user_unpadded.ld，故意产出
# 非 4K 对齐的 RW PT_LOAD，验证部分文件页零填充 + BSS 匿名零页。
ul00_app(ucompat apps/ucompat/ucompat.cpp ${CMAKE_CURRENT_SOURCE_DIR}/link/user_unpadded.ld)

# 「只保 congruence」验收：p_offset / p_vaddr 都不页对齐但同余，
# 验证段首 delta、边界页零填充、BSS 匿名零页（link/user_congruent.ld）。
ul00_app(ucongruent apps/ucongruent/ucongruent.cpp ${CMAKE_CURRENT_SOURCE_DIR}/link/user_congruent.ld)
