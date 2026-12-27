#CMakeLists.txt

cmake_minimum_required(VERSION 3.15)
project(Kernel LANGUAGES C CXX)

# =====================================================
# 模块化配置（拆分自根 CMakeLists）
include(cmake/toolchain.cmake)       # 工具链：NASM 发现、汇编器配置
include(cmake/compile-options.cmake) # 全局编译选项：标准、debug/release 模式
include(cmake/link-options.cmake)    # 链接选项：链接脚本、通用链接标志
include(cmake/interface-flags.cmake) # INTERFACE 库：可复用编译选项分组
# =====================================================

# 全局头文件路径（根 cmake 所有目标共享）
include_directories("${CMAKE_SOURCE_DIR}/src/include")

# 构建链必需宿主工具（boot_cfg_blob_builder / initramfs_builder / ksym /
# src_loc / json_parser）统一由 host_tools/CMakeLists.txt 管辖。
add_subdirectory(host_tools)

# gnu-efi 4.0.3：make -f 从子模块读规则，TOPDIR 下生成 x86_64/。
# 默认目标还从 TOPDIR 取头文件和链接脚本，故在构建树中链接 inc/、gnuefi/。
# lib/Makefile 会在源码旁生成 ms_va_print.c；先在对象目录备好这份副本，
# 让 make 在搜索 VPATH 前就找到它，避免写入子模块。
include(ExternalProject)
set(GNU_EFI_SOURCE_DIR "${CMAKE_SOURCE_DIR}/outsbmodules/gnu-efi")
set(GNU_EFI_BINARY_DIR "${CMAKE_BINARY_DIR}/gnu-efi")
set(GNU_EFI_LIBS
    "${GNU_EFI_BINARY_DIR}/x86_64/lib/libefi.a"
    "${GNU_EFI_BINARY_DIR}/x86_64/gnuefi/libgnuefi.a"
)
ExternalProject_Add(
    gnu-efi
    SOURCE_DIR "${GNU_EFI_SOURCE_DIR}"
    BINARY_DIR "${GNU_EFI_BINARY_DIR}"
    CONFIGURE_COMMAND ${CMAKE_COMMAND} -E create_symlink <SOURCE_DIR>/inc <BINARY_DIR>/inc
              COMMAND ${CMAKE_COMMAND} -E create_symlink <SOURCE_DIR>/gnuefi <BINARY_DIR>/gnuefi
    BUILD_COMMAND ${CMAKE_COMMAND} -E make_directory <BINARY_DIR>/x86_64/lib
          COMMAND ${CMAKE_COMMAND} -E copy_if_different
                  <SOURCE_DIR>/lib/va_print.c <BINARY_DIR>/x86_64/lib/ms_va_print.c
          COMMAND make -s -f <SOURCE_DIR>/Makefile TOPDIR=<BINARY_DIR> ARCH=x86_64
    BUILD_ALWAYS TRUE  # 让上游 make 判断增量，避免 ExternalProject 的完成戳遮住源码变化
    BUILD_BYPRODUCTS ${GNU_EFI_LIBS}
    INSTALL_COMMAND ""
)

# =====================================================
# PlayOS UEFI Bootloader (EDK2)
# =====================================================
set(PLAYOSLOADER_DIR    ${CMAKE_SOURCE_DIR}/../edk2/PlayOSLoaderPkg)
set(PLAYOSLOADER_OUT
    ${PLAYOSLOADER_DIR}/BUILD/DEBUG_GCC5/X64/PlayOSLoaderPkg/PlayOSLoaderPkg/DEBUG/PlayOSLoaderPkg.efi)

# 计算 edk2 根目录相对 cmake 源目录的路径（用于 source edksetup.sh）
get_filename_component(EDK2_DIR ${CMAKE_SOURCE_DIR}/../edk2 ABSOLUTE)

# 用 add_custom_command 将 bootloader 的输出与源文件绑定
add_custom_command(
    OUTPUT  ${PLAYOSLOADER_OUT}
    COMMAND ${CMAKE_SOURCE_DIR}/scripts/build_bootloader.sh ${EDK2_DIR}

    COMMENT "Building PlayOS UEFI bootloader"
    WORKING_DIRECTORY ${EDK2_DIR}
)

add_custom_target(playos_loader
    DEPENDS ${PLAYOSLOADER_OUT}
)

# ── 内核符号表（ksym v2，kernel-only）──────────────────────────
# 产物 build/kernel/ksym_kernel.ksym，格式见 src/include/abi/ksym_file.h。
# 只提取 kernel.elf；init.elf 不参与（内核侧不该解析到 init 地址）。
add_custom_target(ksym_kernel
    COMMAND ${CMAKE_BINARY_DIR}/ksym_producer
            --input-file  ${CMAKE_BINARY_DIR}/kernel.elf
            --output-file ${CMAKE_BINARY_DIR}/ksym_kernel.ksym
    DEPENDS ksym_producer kernel.elf
    COMMENT "Generating ksym_kernel.ksym (v2, kernel-only)"
)

# boot.cfg / initramfs 的装配已全部移出 CMake：
#   · var/ 物化、blob 生成、镜像打包、三大件发布 → scripts/build_image.sh
#   · CMake 只保留可执行目标与 ksym_kernel / playos_loader 两个产物型 target。

# gnu-efi 头文件接口（纯头文件，不链接 lib）
add_library(gnu_efi_headers INTERFACE)
target_include_directories(gnu_efi_headers INTERFACE
    "${GNU_EFI_SOURCE_DIR}/inc"
    "${GNU_EFI_SOURCE_DIR}/inc/x86_64"
)

# gnu-efi 完整接口（头文件 + lib，仅 init.elf 需要）
add_library(gnu_efi_iface INTERFACE)
add_dependencies(gnu_efi_iface gnu-efi)
target_link_libraries(gnu_efi_iface INTERFACE
    gnu_efi_headers
    ${GNU_EFI_LIBS}
)

add_subdirectory(src/memory)
add_subdirectory(src/arch/x86_64/core_hardwares)
add_subdirectory(src/net)
add_subdirectory(src/arch/x86_64/Processor)
add_subdirectory(src/arch/x86_64/Interrupts)
add_subdirectory(src/firmware)
add_subdirectory(src/scheduler)
add_subdirectory(src/ummu)
add_subdirectory(src/user)          # User_module: int 227 dispatcher + mmap/munmap/exit
add_subdirectory(src/vfs)           # Vfs_module：VFS core + tmpfs 后端
# 三端共用模块：boot_cfg_view_module（boot_cfg_parser）与 boot_util_module
# （utils，跨世界叶子编组）。必须早于 kernel.elf，后者直接引用
# $<TARGET_OBJECTS:boot_cfg_view_module>。
add_subdirectory(src/boot_cfg_parser)
add_subdirectory(src/utils)

# 内核可执行文件
# rfs_kshell_module 先定义（kernel.elf 直接引用其 OBJECT 文件）；同目录下的
# ravenfs_module / block_module 由后面的 add_subdirectory 定义，生成表达式在
# generate 阶段解析，顺序不影响。
add_subdirectory(src/fs/rfs_kshell)
add_subdirectory(src/fs/tmpfs)
add_subdirectory(src/fs/bdev)   # Bdev_module：0.2.2.5 S2 块设备宿主核心（VFS 侧）

add_executable(kernel.elf
    src/arch/x86_64/boot/panic_frame.cpp
    src/arch/x86_64/boot/kinit.cpp
    src/arch/x86_64/boot/kthread_ymir.cpp
    src/arch/x86_64/boot/shutdown.cpp
    src/arch/x86_64/boot/basic_init.cpp
    src/arch/x86_64/boot/exec_env_prepare.cpp
    src/arch/x86_64/boot/info_pkg_link.cpp
    src/arch/x86_64/boot/asset_view.cpp
    src/arch/x86_64/boot/platform_facts.cpp
    src/KImage_Introspection.cpp
    src/log/kcirclebufflogMgr_v2.cpp
    src/log/init_printk.cpp
    src/log/printk.cpp
    src/arch/x86_64/boot/boot_cfg.cpp
    $<TARGET_OBJECTS:boot_cfg_view_module>
    src/init/initramfs_lookup.cpp
    src/init/init_fatal.cpp
    src/log/vprintkv2.cpp
    src/debug/fullmemdump.cpp     # 三世界共用执行体：kernel.elf 侧由 rfs_trimmed dump 调用
    src/log/debug_tmp_ring_buff.cpp
    src/log/exec_log_slice.cpp
    src/kshell_v2/kshell_v2.cpp
    src/kshell_v2/kshell_env_commands.cpp
    src/vfs/kshell_cwd.cpp
    src/vfs/kshell_fs_commands.cpp
    src/user/kshell_proc_commands.cpp
    src/kshell_v2/kshell_v2_help_texts.cpp
    src/kshell_v2/kshell_v2_ci.cpp
    src/kshell_v2/kshell_v2_frontends.cpp
    src/kshell_v2/kshell_v2_screen.cpp
    src/kshell_v2/kshell_v2_script.cpp
    src/console/unifont_embed.cpp
    src/console/shell_screen.cpp
    src/debug/debug_cap.cpp
    src/arch/x86_64/boot/kernel_entry.asm
    src/arch/x86_64/boot/ap_init_pemode_exceptions.asm
    src/arch/x86_64/boot/panic_v2.cpp
    src/arch/x86_64/boot/panic_window_check.cpp
    src/arch/x86_64/boot/panic_trampoline.asm
    src/arch/x86_64/panic_processor_resources_shift.asm
    src/arch/x86_64/wheels.asm
    src/utils/int128_div.cpp
    src/arch/x86_64/time.cpp
    src/console/textConsole.cpp
    src/memory/mem_kshell_commands.cpp
    src/arch/x86_64/Processor/early_bsp_resources.cpp
    src/arch/x86_64/exec_env_detect.cpp   
    $<TARGET_OBJECTS:serial_module>
    $<TARGET_OBJECTS:i8042_module>
    $<TARGET_OBJECTS:PCIe_module>
    $<TARGET_OBJECTS:x86_arch_module>
    $<TARGET_OBJECTS:Processor_module>
    $<TARGET_OBJECTS:Interrupts_module>
    $<TARGET_OBJECTS:firmware_module>
    $<TARGET_OBJECTS:Mem_module>
    $<TARGET_OBJECTS:kemalloc_module>
    $<TARGET_OBJECTS:Scheduler_module>
    $<TARGET_OBJECTS:Ummu_module>
    $<TARGET_OBJECTS:User_module>
    $<TARGET_OBJECTS:Vfs_module>
    $<TARGET_OBJECTS:Tmpfs_module>
    $<TARGET_OBJECTS:Bdev_module>

    # kernel 底座（原 SRC_COMMON —— 名字已废：它从来只服务 kernel.elf）
    #   · src/utils/util.cpp 在 init.elf 的清单里另编一份（两边都要，但 init
    #     侧不经过这里）；其余 6 个只有 kernel.elf 用；
    #   · panic.elf 一个都不用；
    #   · src/arch/x86_64/boot/panic_frame.cpp 归上面的 boot 组，不再重复列。
    src/utils/util.cpp
    src/utils/kintrin.cpp
    src/utils/bitmap.cpp
    src/utils/lock.cpp
    src/debug/kptrace.cpp
    src/arch/x86_64/Processor/intel_cpuid.cpp

    src/memory/vm_interval_pages.cpp    # vm_interval::to_pages_info（三世界共用）
    src/tests/kthreads/key_board_listen.cpp
    src/tests/swap_runtime_test.cpp
    $<TARGET_OBJECTS:NVMe_module>
    $<TARGET_OBJECTS:e1000e_kernel_module>
    $<TARGET_OBJECTS:r8169_kernel_module>
    $<TARGET_OBJECTS:spdb_net_module>
    $<TARGET_OBJECTS:Block_module>
    # RavenFS 裁剪版核心（平台中立）。平台四钩子由 rfs_kshell_module 提供。
    # 只注入核心：rfs_volume.cpp（裸设备扫卷 + init 方言 GPT/分区视图）拆到
    # ravenfs_volume_module，只给 init.elf / panic.elf。kernel.elf 的认卷是
    # kblk::gendisk 窗口，不需要第二份 init 世界 GPT 解析器。
    $<TARGET_OBJECTS:ravenfs_module>
    $<TARGET_OBJECTS:rfs_kshell_module>
    src/arch/x86_64/boot/mem_init.cpp
    src/memory/BCB_fnd_V5.cpp
)

# =====================================================
# kernel.elf
# =====================================================
target_link_libraries(kernel.elf PRIVATE
    gnu_efi_headers
    kspace_base_flags x86_kflags cpp_macro nasm_flags
    gcc            # libgcc：必须在对象之后（见 cmake/link-options.cmake 注释）
)
target_link_options(kernel.elf PRIVATE ${KERNEL_LINK_OPTS})
set_property(TARGET kernel.elf APPEND PROPERTY LINK_DEPENDS "${KERNEL_LINK_SCRIPT}")
# SCREEN 前端/字体 blob：.incbin 绝对路径（font_packer 产物，与 host 测试同源）
target_compile_definitions(kernel.elf PRIVATE
    UNIFONT_BLOB_DIR="${CMAKE_SOURCE_DIR}/src/console/assets"
)

# ─────────────────────────────────────────────────────
# WRAITH 验收 · 测试分支（默认关）
#   打开 ⇒ kthread_ymir.cpp 编译进测试线程树 + 截停闸门；
#   见 src/include/boot/kthread_ymir.h 与 dev_tools/wraith/。
# ─────────────────────────────────────────────────────
option(KTHREAD_TEST_SCENARIO "Build SparrowOS with the WRAITH kthread test scenario" OFF)
if(KTHREAD_TEST_SCENARIO)
    target_compile_definitions(kernel.elf PRIVATE KTHREAD_TEST_SCENARIO)
endif()

# =====================================================
# init.elf / panic.elf —— 各自的世界，各自的子档
# =====================================================
# 两个镜像装的是同一批「平台中立模块」的 .o，只是各自换平台实现 TU：
#   · 中立模块先定义（OBJECT 库，按需注入）；
#   · 再进 init.elf / panic.elf 自己的子档（源文件清单 + 平台钩子）。
add_subdirectory(src/block)                 # Block_module（kernel.elf 世界的块层：gendisk/bio）
add_subdirectory(src/init/core_hardwares)   # nvme_boot / block / r8169 / init_gop
add_subdirectory(src/init/ravenfs)          # ravenfs_module（平台中立 FS 核心）
add_subdirectory(src/init)                  # boot_mm_module + init.elf
add_subdirectory(src/panic)                 # panic.elf

# =====================================================
# materials —— CMake 只产字节：打包所需的全部构建材料
# =====================================================
# 供 scripts/build_image.sh 一次性并行构建；loader（playos_loader）不在内，
# 它依赖兄弟仓 ../edk2 且需要单独持有 loader 共享锁。
#   kernel.elf / init.elf / panic.elf
#   ksym_kernel（依赖 ksym_producer + kernel.elf → ksym_kernel.ksym）
#   initramfs-builder-v2 / boot_cfg_blob_builder（构建期宿主工具）
add_custom_target(materials
    DEPENDS
        kernel.elf
        init.elf
        panic.elf
        ksym_kernel
        initramfs-builder-v2
        boot_cfg_blob_builder
    COMMENT "Building kernel materials (images + ksym + host builders)"
    VERBATIM
)
