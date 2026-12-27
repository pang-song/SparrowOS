# link-options.cmake — 链接选项
# =============================================

# 内核 / init 共享链接选项
#
# ⚠️ libgcc 不在这里：`-lgcc` 写在 target_link_options 里会被 CMake 放在
# **所有对象文件之前**，静态库不会被回扫 ⇒ `__udivti3`（以及将来的
# __divti3/__multi3 等）会报 undefined。libgcc 是**允许**的（宪法 §3.4），
# 前提是它真的链进去：三个 ELF 各自在 target_link_libraries 里带 `gcc`
# （CMake 会把 -lgcc 摆在对象之后）。
set(COMMON_ELF_LINK_OPTS
    -nostdlib
    -fno-use-cxa-atexit
    -static
    -Wl,--wrap=__stack_chk_fail
)

# -T 只传路径；各目标的 LINK_DEPENDS 复用同一路径，脚本变更才会触发重链。
set(KERNEL_LINK_SCRIPT "${CMAKE_SOURCE_DIR}/src/kld.ld")
set(KERNEL_LINK_OPTS
    ${COMMON_ELF_LINK_OPTS}
    -Wl,--build-id=sha1
    "-T${KERNEL_LINK_SCRIPT}"
)

# init.elf 的链接脚本由 src/init/CMakeLists.txt 自行管辖
# （init.elf 只认 src/init/init_v4.ld；旧 init.ld 已删除）。

# panic.elf：固定地址（64TB）非 PIE，五段 + 显式 guard 洞。
set(PANIC_LINK_SCRIPT "${CMAKE_SOURCE_DIR}/src/panic/panic.ld")
set(PANIC_LINK_OPTS
    ${COMMON_ELF_LINK_OPTS}
    "-T${PANIC_LINK_SCRIPT}"
)

# Debug 附加链接标志
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    list(APPEND KERNEL_LINK_OPTS -g)
endif()
