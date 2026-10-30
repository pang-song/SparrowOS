# link-options.cmake — 链接选项
# =============================================

# 内核 / init 共享链接选项
set(COMMON_ELF_LINK_OPTS
    -nostdlib
    -fno-use-cxa-atexit
    -static
    -lgcc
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
