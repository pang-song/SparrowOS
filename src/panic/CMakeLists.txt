# src/panic/CMakeLists.txt
# =====================================================
# panic.elf —— 独立二进制，由 init.elf 在 boot 期装载（打包进 initramfs.img），
# kernel.elf 只负责发动（填 bbs 遗言 + 跳低半蹦床）。
#
# 结构：panic 世界私有 TU + 平台钩子（rfs_platform_panic.cpp）+ 与 init.elf
# 完全同一批的平台中立模块 .o（nvme_boot / block / ravenfs / boot_mm /
# boot_util / serial）。同源同编译选项，两个世界只是换平台实现。
# =====================================================

add_executable(panic.elf
    # 入口 / 后端
    ${CMAKE_CURRENT_SOURCE_DIR}/entry.asm
    ${CMAKE_CURRENT_SOURCE_DIR}/main.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/backend_serial.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/backend_screen.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/panic_printk.cpp

    # 资源：堆 / 物理窗 / 页表 / 栈 / 时间
    ${CMAKE_CURRENT_SOURCE_DIR}/panic_heap.cpp    # 128MiB 堆 + panic 侧 operator new/delete
    ${CMAKE_CURRENT_SOURCE_DIR}/panic_pmem.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/panic_mmu.cpp     # panic 平台：panic_pmem + bbs 物理窗
    ${CMAKE_CURRENT_SOURCE_DIR}/panic_stack.cpp   # 两段栈：起始小栈 + 大业务栈
    ${CMAKE_CURRENT_SOURCE_DIR}/panic_time.cpp    # 只读时间源：RTC / TSC(三端) / HPET

    # 启动期配置（bbs 交 PA + size；解析走三端共享 core）
    ${CMAKE_CURRENT_SOURCE_DIR}/panic_boot_cfg.cpp

    # 取证：NVMe → RavenFS → 全量转储
    ${CMAKE_CURRENT_SOURCE_DIR}/panic_nvme.cpp    # panic 平台 + 找盘 + 全部裸 NS
    ${CMAKE_CURRENT_SOURCE_DIR}/panic_rfs.cpp     # 按 bbs UUID 找卷 + 只读挂载
    ${CMAKE_CURRENT_SOURCE_DIR}/panic_dump.cpp    # DRAM → .vmcore
    ${CMAKE_CURRENT_SOURCE_DIR}/rfs_platform_panic.cpp  # RavenFS 平台钩子（panic 世界）
    # RavenFS 锁钩子（panic 与 init 同一份 no-op 源码，各编一份 .o；
    # 不进 ravenfs_module，理由见 rfs_lock.h）
    ${CMAKE_SOURCE_DIR}/src/init/ravenfs/rfs_lock_nop.cpp

    # 文本落地（与 kernel 同一份源码）
    ${CMAKE_SOURCE_DIR}/src/console/shell_screen.cpp      # UTF-8/全半角/滚动
    ${CMAKE_SOURCE_DIR}/src/arch/x86_64/core_hardwares/x86_arch/primitive_gop.cpp
    ${CMAKE_SOURCE_DIR}/src/arch/x86_64/core_hardwares/x86_arch/shutdown_x86.cpp
    ${CMAKE_SOURCE_DIR}/src/console/unifont_embed.cpp      # shutdown_x86 的 banner 字体
    ${CMAKE_SOURCE_DIR}/src/arch/x86_64/wheels.asm      # ksetmem_* / memmove

    # ── 平台中立模块（与 init.elf 同一批 .o）──
    $<TARGET_OBJECTS:nvme_boot_module>
    $<TARGET_OBJECTS:block_module>
    $<TARGET_OBJECTS:ravenfs_module>
    $<TARGET_OBJECTS:ravenfs_volume_module>
    $<TARGET_OBJECTS:boot_mm_module>
    $<TARGET_OBJECTS:boot_util_module>
    $<TARGET_OBJECTS:boot_cfg_view_module>  # blob 只读解析 + knob_* 助手（三端同源）
    $<TARGET_OBJECTS:serial_module>
)

target_link_libraries(panic.elf PRIVATE
    kspace_base_flags x86_kflags cpp_macro nasm_flags
    gcc            # libgcc：必须在对象之后（见 cmake/link-options.cmake 注释）
)
target_link_options(panic.elf PRIVATE ${PANIC_LINK_OPTS})
set_property(TARGET panic.elf APPEND PROPERTY LINK_DEPENDS "${PANIC_LINK_SCRIPT}")

# unifont_embed.cpp 用 .incbin 绝对路径（与 kernel.elf 同一份定义）。
target_compile_definitions(panic.elf PRIVATE
    UNIFONT_BLOB_DIR="${CMAKE_SOURCE_DIR}/src/console/assets"
)

# ── 产物落点：回到拆分前的路径 ───────────────────────
# initramfs 配置用 `${PROJECT_ROOT}/build/kernel/panic.elf` 打包。
# 目标搬进子目录后默认输出会变成 <build>/src/panic/panic.elf，
# 所以统一钉回 CMAKE_BINARY_DIR：
#   · 固定构建目录 build/kernel/ → build/kernel/panic.elf；
#   · 不再有源码内构建路径（宪法 §1.2 / §1.6）。
set_target_properties(panic.elf PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)
