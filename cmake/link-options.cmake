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

# 各目标链接脚本
set(KERNEL_LINK_OPTS
    ${COMMON_ELF_LINK_OPTS}
    -Wl,--build-id=sha1
    -T${CMAKE_SOURCE_DIR}/kld.ld
)

# init.elf 用 v4 布局（5 PT_LOAD、基址 32T、guard 洞不在任何 PT_LOAD 内）。
# 老脚本 init.ld 原样保留在盘上（v3 世界：恒等映射、基线 0x101000000），
# 但不再被构建引用——改链接行为只认这里。
set(INIT_LINK_OPTS
    ${COMMON_ELF_LINK_OPTS}
    -T${CMAKE_SOURCE_DIR}/init_v4.ld
)

# panic.elf：固定地址（64TB）非 PIE，五段 + 显式 guard 洞。
set(PANIC_LINK_OPTS
    ${COMMON_ELF_LINK_OPTS}
    -T${CMAKE_SOURCE_DIR}/src/panic/panic.ld
)

# Debug 附加链接标志
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    list(APPEND KERNEL_LINK_OPTS -g)
    list(APPEND INIT_LINK_OPTS   -g)
endif()
