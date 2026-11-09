# toolchain.cmake — 工具链发现与汇编器配置
# =============================================
# NASM assembler
find_program(NASM_EXECUTABLE nasm)
if(NOT NASM_EXECUTABLE)
    message(FATAL_ERROR "NASM assembler not found!")
endif()

# 启用 NASM 语言支持
enable_language(ASM_NASM)
set(CMAKE_ASM_NASM_SOURCE_FILE_EXTENSIONS asm)
set(CMAKE_ASM_NASM_COMPILER ${NASM_EXECUTABLE})
set(CMAKE_ASM_NASM_FLAGS "-f elf64")
set(CMAKE_ASM_NASM_COMPILE_OBJECT
    "<CMAKE_ASM_NASM_COMPILER> <FLAGS> -I${CMAKE_CURRENT_SOURCE_DIR}/src/ -I${CMAKE_CURRENT_SOURCE_DIR}/src/arch/x86_64/boot/ -gdwarf -o <OBJECT> <SOURCE>")

# 通用定义
add_definitions(-D_GNU_SOURCE)
