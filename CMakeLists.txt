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

# Initramfs builder target
add_subdirectory(build_utils/initramfs_builder)
# 添加gnu-efi作为外部项目
include(ExternalProject)
ExternalProject_Add(
    gnu-efi
    SOURCE_DIR ${CMAKE_SOURCE_DIR}/outsbmodules/gnu-efi
    CONFIGURE_COMMAND ""  # 跳过 configure 阶段
    BUILD_COMMAND make    # 调用 make 编译
    INSTALL_COMMAND ""     # 不安装
    BUILD_IN_SOURCE TRUE   # 在源目录构建
)

# =====================================================
# PlayOS UEFI Bootloader (EDK2)
# =====================================================
set(PLAYOSLOADER_DIR    ${CMAKE_SOURCE_DIR}/../edk2/PlayOSLoaderPkg)
set(PLAYOSLOADER_OUT
    ${PLAYOSLOADER_DIR}/BUILD/DEBUG_GCC5/X64/PlayOSLoaderPkg.efi)

# 计算 edk2 根目录相对 cmake 源目录的路径（用于 source edksetup.sh）
get_filename_component(EDK2_DIR ${CMAKE_SOURCE_DIR}/../edk2 ABSOLUTE)

# 用 add_custom_command 将 bootloader 的输出与源文件绑定
add_custom_command(
    OUTPUT  ${PLAYOSLOADER_OUT}
    COMMAND ${CMAKE_SOURCE_DIR}/build_bootloader.sh ${EDK2_DIR}

    COMMENT "Building PlayOS UEFI bootloader"
    WORKING_DIRECTORY ${EDK2_DIR}
)

add_custom_target(playos_loader
    DEPENDS ${PLAYOSLOADER_OUT}
)

add_custom_target(kernel_resources
)

add_dependencies(kernel_resources playos_loader)

add_custom_target(ksymbols
    COMMAND ${CMAKE_BINARY_DIR}/symbols_dumper
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    DEPENDS ${CMAKE_BINARY_DIR}/symbols_dumper
    COMMENT "Generating kernel symbols table"
)
add_custom_target(initramfs 
    COMMAND ${CMAKE_BINARY_DIR}/build_utils/initramfs_builder/initramfs-builder initramfs_config.json
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    DEPENDS ${CMAKE_BINARY_DIR}/build_utils/initramfs_builder/initramfs-builder
    COMMENT "Building initramfs image"
)
add_dependencies(ksymbols symbols_dumper init.elf kernel.elf)

add_dependencies(kernel_resources initramfs) 
add_dependencies(initramfs ksymbols panic.elf)

# =====================================================
# src_loc — 源码位置定位码解码表（纯宿主产物，不进映像）
# =====================================================
# 遍历 src/，对每个源文件算 hash44(绝对路径)，产出排序的 srcloc.json。
# 供宿主编译侧 build_utils/src_loc_decode.py 二分还原出错点 path:line。
# 独立于 kernel_resources/initramfs 依赖链（迭代开发期手动 make srcloc 即可）。
add_executable(src_loc_dumper
    build_utils/src_loc_dumper.cpp
)
set_target_properties(src_loc_dumper PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
)
target_compile_definitions(src_loc_dumper PRIVATE
    PJ_ROOT_PATH="${CMAKE_SOURCE_DIR}"
)
add_custom_target(srcloc
    COMMAND ${CMAKE_BINARY_DIR}/src_loc_dumper
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    DEPENDS ${CMAKE_BINARY_DIR}/src_loc_dumper
    COMMENT "Generating src_loc decode table (srcloc.json)"
)

add_library(json_praser 
    user_utils/json_configs_prase.cpp
)
target_include_directories(json_praser PRIVATE
     "/usr/include"
)

# 获取gnu-efi构建目录路径
ExternalProject_Get_Property(gnu-efi SOURCE_DIR)
set(GNU_EFI_SOURCE_DIR ${SOURCE_DIR})

# gnu-efi 头文件接口（纯头文件，不链接 lib）
add_library(gnu_efi_headers INTERFACE)
target_include_directories(gnu_efi_headers INTERFACE
    "${GNU_EFI_SOURCE_DIR}/inc"
    "${GNU_EFI_SOURCE_DIR}/inc/x86_64"
)

# gnu-efi 完整接口（头文件 + lib，仅 init.elf 需要）
add_library(gnu_efi_iface INTERFACE)
target_link_libraries(gnu_efi_iface INTERFACE
    gnu_efi_headers
    ${GNU_EFI_SOURCE_DIR}/x86_64/lib/libefi.a
    ${GNU_EFI_SOURCE_DIR}/x86_64/gnuefi/libgnuefi.a
)

add_subdirectory(src/memory)
add_subdirectory(src/arch/x86_64/core_hardwares)
add_subdirectory(src/arch/x86_64/Processor)
add_subdirectory(src/arch/x86_64/Interrupts)
add_subdirectory(src/firmware)
add_subdirectory(src/scheduler)

add_executable(symbols_dumper
    build_utils/ksymbols_dumper.cpp
)

# 为 symbols_dumper 设置项目根路径编译宏
target_compile_definitions(symbols_dumper PRIVATE
    PJ_ROOT_PATH="${CMAKE_SOURCE_DIR}"
)

# 定义通用源文件
set(SRC_COMMON
 #USERMODE需要替换成对应的标准库
    src/utils/util.cpp
    src/utils/kintrin.cpp
    src/os_error_definitions.cpp
    src/utils/bitmap.cpp
    src/utils/lock.cpp
    src/arch/x86_64/boot/panic_frame.cpp
    src/utils/kptrace.cpp
    src/utils/arch/x86_64/intel_cpuid.cpp
)

# 内核可执行文件
add_executable(kernel.elf
    src/arch/x86_64/boot/panic_frame.cpp
    src/arch/x86_64/boot/kinit.cpp
    src/arch/x86_64/boot/kthread_ymir.cpp
    src/arch/x86_64/boot/shutdown.cpp
    src/arch/x86_64/boot/basic_init.cpp
    src/arch/x86_64/boot/exec_env_prepare.cpp
    src/arch/x86_64/boot/info_pkg_link.cpp
    src/arch/x86_64/boot/asset_table.cpp
    src/arch/x86_64/boot/platform_facts.cpp
    src/KImage_Introspection.cpp
    src/utils/kcirclebufflogMgr_v2.cpp
    src/utils/init_printk.cpp
    src/utils/printk.cpp
    src/utils/boot_cfg.cpp
    src/utils/text_cfg.cpp
    src/init/initramfs_lookup.cpp
    src/init/init_fatal.cpp
    src/utils/vprintkv2.cpp
    src/utils/debug_tmp_ring_buff.cpp
    src/utils/exec_log_slice.cpp
    src/utils/kshell_v2.cpp
    src/utils/kshell_v2_help_texts.cpp
    src/utils/kshell_v2_ci.cpp
    src/utils/kshell_v2_frontends.cpp
    src/utils/kshell_v2_screen.cpp
    src/utils/unifont_embed.cpp
    src/utils/vfb.cpp
    src/utils/shell_screen.cpp
    src/utils/debug_cap.cpp
    src/arch/x86_64/boot/kernel_entry.asm
    src/arch/x86_64/boot/ap_init_pemode_exceptions.asm
    src/arch/x86_64/boot/panic_v2.cpp
    src/arch/x86_64/boot/panic_window_check.cpp
    src/arch/x86_64/boot/panic_trampoline.asm
    src/arch/x86_64/panic_processor_resources_shift.asm
    src/arch/x86_64/wheels.asm
    src/utils/int128_div.cpp
    src/arch/x86_64/time.cpp
    src/utils/textConsole.cpp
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
    $<TARGET_OBJECTS:Scheduler_module>
    ${SRC_COMMON}
    src/utils/vm_interval_pages.cpp    # vm_interval::to_pages_info（三世界共用）
    src/tests/kthreads/key_board_listen.cpp
    $<TARGET_OBJECTS:NVMe_module>
    src/arch/x86_64/boot/mem_init.cpp
    src/utils/BuddyControlBlock_foundation.cpp
    src/utils/BCB_fnd_DeepFirst.cpp 
)
add_executable(init.elf
    src/init/init_init.cpp
    src/init/init_v4_adopt.cpp
    src/init/phase_3a.cpp
    src/init/phase_3b.cpp
    src/init/phase_4_panic_prepare.cpp
    src/init/kernel_mmu.cpp
    src/init/kernel_mmu_platform_init.cpp   # init 平台：page_allocator_v2 + 物理窗口
    src/utils/vm_interval_pages.cpp         # vm_interval::to_pages_info（三世界共用）
    src/init/page_allocator_v2.cpp
    src/init/occupied_property_table.cpp
    src/init/init_asset_registry.cpp
    src/init/init_entry.asm
    src/init/Interrupts/Sysdef_exception_entries.asm
    src/init/Interrupts/exceptions_handler.cpp
    src/init/init_heap_v3.cpp
    src/init/init_heap_new.cpp
    src/init/core_hardwares/init_gop.cpp
    src/init/core_hardwares/nvme_prp.cpp
    src/init/core_hardwares/nvme_controller.cpp
    src/init/core_hardwares/nvme_io.cpp
    src/init/core_hardwares/nvme_init_env.cpp
    src/init/core_hardwares/nvme_pci_scan.cpp   # ACPI/PCIe 探查（init/panic 共用）
    src/init/core_hardwares/gpt.cpp              # GPT 只读解析（init/panic 共用）
    src/init/core_hardwares/partition_device.cpp # GPT 分区块设备视图（init/panic 共用）
    src/init/core_hardwares/e1000e_probe.cpp    # e1000e 硬件契约探针（第一跳）
    src/init/core_hardwares/e1000e_init_env.cpp # e1000e init 平台 + PCIe 定位
    src/init/core_hardwares/e1000e_controller.cpp # e1000e 单队列 TX/RX 控制器
    src/init/core_hardwares/e1000e_pch_bringup.cpp # e1000e I219/PCH 生命周期（ich8lan.c）
    src/init/core_hardwares/e1000e_tx_hello.cpp # e1000e 第一帧 TX 冒烟
    src/init/util/textConsole.cpp
    src/init/pages_alloc.cpp
    src/init/initramfs_lookup.cpp
    src/init/util/printk.cpp
    src/init/util/bsp_identity.cpp
    src/init/util/ring_log.cpp
    src/init/util/init_boot_cfg.cpp
    src/utils/text_cfg.cpp                  # 纯文本键值配置解析（与 kernel 同一份）
    src/init/util/leave_with_log.cpp
    src/init/util/leave_with_log_sink.cpp
    src/init/util/ring_log_text.cpp            # 环 → 可读文本（sink 的文本形态）
    src/utils/fullmemdump.cpp                 # 全量物理 RAM → vmcore（init/panic 共用一份）
    src/init/util/smbios_scan.cpp
    src/init/rowhammer/rh_config.cpp
    src/init/rowhammer/rowhammer_attack.cpp
    src/init/util/init_time.cpp
    src/utils/cmos_rtc.cpp                  # CMOS 只读（init/panic 共用一份）
    src/utils/uuid.cpp                      # UUID 文本/二进制（init/panic 共用一份）
    src/utils/crc32.cpp                     # CRC32：RavenFS SB/fr + GPT（init/panic 共用一份）
    src/init/ravenfs/rfs_platform_init.cpp
    src/init/ravenfs/rfs_volume.cpp            # 裸设备 → 整盘/GPT 分区认卷（init/panic 共用）
    src/init/ravenfs/rfs_io.cpp
    src/init/ravenfs/rfs_mount.cpp
    src/init/ravenfs/rfs_iplane.cpp
    src/init/ravenfs/rfs_nameplane.cpp
    src/init/ravenfs/rfs_alloc.cpp
    src/init/ravenfs/rfs_dentry.cpp
    src/init/ravenfs/rfs_file.cpp
    src/init/ravenfs/rfs_extent.cpp
    src/init/ravenfs/entity.cpp
    src/init/util/stack_trace.cpp
    src/init/util/hpet_early.cpp
    src/init/init_fatal.cpp
    src/utils/vprintkv2.cpp
    src/utils/kcirclebufflogMgr_v2.cpp
    src/utils/util.cpp
    src/arch/x86_64/Processor/early_bsp_resources.cpp 
    src/arch/x86_64/Processor/gs_complex_load_gdt_tss.cpp
    src/arch/x86_64/Processor/runtime_processor_regist.asm
    src/arch/x86_64/wheels.asm
    src/init/info_fill.cpp
    $<TARGET_OBJECTS:serial_module>
)

# =====================================================
# kernel.elf
# =====================================================
target_link_libraries(kernel.elf PRIVATE
    gnu_efi_headers
    kspace_base_flags x86_kflags cpp_macro nasm_flags
)
target_link_options(kernel.elf PRIVATE ${KERNEL_LINK_OPTS})
# SCREEN 前端/字体 blob：.incbin 绝对路径（font_packer 产物，与 host 测试同源）
target_compile_definitions(kernel.elf PRIVATE
    UNIFONT_BLOB_DIR="${CMAKE_SOURCE_DIR}/src/tests/assets"
)

# ─────────────────────────────────────────────────────
# WRAITH 验收 · 测试分支（默认关）
#   打开 ⇒ kthread_ymir.cpp 编译进测试线程树 + 截停闸门；
#   见 src/include/boot/kthread_ymir.h 与 Tools/wraith/。
# ─────────────────────────────────────────────────────
option(KTHREAD_TEST_SCENARIO "Build SparrowOS with the WRAITH kthread test scenario" OFF)
if(KTHREAD_TEST_SCENARIO)
    target_compile_definitions(kernel.elf PRIVATE KTHREAD_TEST_SCENARIO)
endif()

# =====================================================
# init.elf
# =====================================================
target_link_libraries(init.elf PRIVATE
    gnu_efi_iface
    kspace_base_flags x86_kflags cpp_macro nasm_flags
)
# RavenFS 公共盘面头：由 ravenfs-dkms（pkgrel>=2）安装到 /usr/include/ravenfs/，
# 直接走系统默认 include 路径（#include <ravenfs/...>）。
# 构建前置：本机升级安装该包（/usr/include/ravenfs/disk_struct_v2.0.h 存在）。
target_link_options(init.elf PRIVATE ${INIT_LINK_OPTS})

# ── init.elf 的 GPR-only 纪律解除（2026-10-31 设计方拍板）──
#   init.elf 是一次性 BSP 的独舞：不换上下文、不调度、不保存/恢复任何寄存器
#   状态，跑完就把控制权交出去。所以「只用通用寄存器（-mgeneral-regs-only）」
#   这条纪律在这里没有保护对象，反而挡住向量化等正经手段。
#
#   做法：只给 init.elf 追加 -msse2（把 xmm 打开）；x86_kflags 里的
#   -mgeneral-regs-only 原样保留，kernel.elf 继续受它约束 —— 那里真有上下文
#   切换，纪律必须留着。实测两种书写顺序都能打开 xmm（先 -mgeneral-regs-only
#   后 -msse2 也生效），这里写在后面只是让意图更好读。
#
#   配套前提（缺一不可）：init_entry.asm 在 call init_main 之前自证并打开
#   FPU/SSE（clts / CR0.EM=0 / CR4.OSFXSR|OSXMMEXCPT=1 / fninit），
#   bsp 横幅把 CR0/CR4 这几位打进日志第一屏 —— 否则"固件换版把 OSFXSR 清了"
#   这种事会表现成 init 在第一条 SSE 指令上静默死掉，无从排查。
#
#   刻意不打开 AVX：ymm 需要 XCR0 的 YMM 位，固件通常只给了 x87+SSE 两位，
#   动了就要自己 xsetbv，风险与收益不成比例。
target_compile_options(init.elf PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-msse2>
    $<$<COMPILE_LANGUAGE:C>:-msse2>
)

# =====================================================
# panic.elf
# =====================================================
# 独立二进制：由 init.elf 在 boot 期装载（打包进 initramfs.img），
# kernel.elf 只负责发动（填 bbs 遗言 + 跳低半蹦床）。
add_executable(panic.elf
    src/panic/main.cpp
    src/panic/panic_printk.cpp
    src/panic/panic_heap.cpp                 # 16MiB 堆 + panic 侧 operator new/delete
    src/panic/panic_pmem.cpp
    src/panic/panic_mmu.cpp                  # panic 平台：panic_pmem + bbs 物理窗
    src/panic/panic_stack.cpp                # 两段栈：起始小栈 + 大业务栈（申请/映射/涂色）
    src/panic/panic_time.cpp                 # 只读时间源：RTC / TSC(三端) / HPET
    src/panic/panic_nvme.cpp                 # NVMe：panic 平台 + 找盘 + 全部裸 NS
    src/panic/panic_rfs.cpp                  # RavenFS：按 bbs UUID 找卷 + 只读挂载
    src/panic/panic_dump.cpp                 # 全量内存转储（DRAM → .vmcore）
    src/utils/fullmemdump.cpp                # 转储执行体（与 init.elf 同一份）
    src/panic/rfs_platform_panic.cpp         # RavenFS 平台钩子（panic 世界）
    src/init/ravenfs/rfs_volume.cpp          # 裸设备 → 整盘/GPT 分区认卷（与 init.elf 同一份）
    src/init/ravenfs/rfs_io.cpp              # FS 核心（与 init.elf 同一份）
    src/init/ravenfs/rfs_mount.cpp
    src/init/ravenfs/rfs_iplane.cpp
    src/init/ravenfs/rfs_nameplane.cpp
    src/init/ravenfs/rfs_alloc.cpp
    src/init/ravenfs/rfs_dentry.cpp
    src/init/ravenfs/rfs_file.cpp
    src/init/ravenfs/rfs_extent.cpp
    src/init/ravenfs/entity.cpp
    src/init/core_hardwares/nvme_controller.cpp  # 驱动本体（与 init.elf 同一份）
    src/init/core_hardwares/nvme_io.cpp          # 分片/边界（同上）
    src/init/core_hardwares/nvme_prp.cpp         # PRP1/PRP2（同上）
    src/init/core_hardwares/nvme_pci_scan.cpp    # ACPI/PCIe 找盘（同上）
    src/init/core_hardwares/gpt.cpp               # GPT 只读解析（同上）
    src/init/core_hardwares/partition_device.cpp # GPT 分区块设备视图（同上）
    src/utils/cmos_rtc.cpp                   # CMOS 只读（init/panic 共用一份）
    src/utils/uuid.cpp                       # UUID 文本/二进制（init/panic 共用一份）
    src/utils/crc32.cpp                      # CRC32：RavenFS SB/fr + GPT（init/panic 共用一份）
    src/init/init_heap_v3.cpp                # 堆算法（与 init.elf 同一份）
    src/init/kernel_mmu.cpp                  # 与 init.elf 同一份 mmu_root/mmu_partition
    src/utils/vm_interval_pages.cpp          # vm_interval::to_pages_info（三世界共用）
    src/panic/backend_serial.cpp
    src/panic/backend_screen.cpp
    src/panic/entry.asm
    src/utils/vprintkv2.cpp          # 三世界共用的唯一 formatter（零依赖、freestanding）
    src/utils/shell_screen.cpp       # 文本前端（UTF-8/全半角/滚动），与 kernel 同一份源码
    src/arch/x86_64/core_hardwares/x86_arch/primitive_gop.cpp  # RawFB_t 像素落地
    src/arch/x86_64/wheels.asm       # ksetmem_* / ksystemramcpy（RawFB_t 的内存原语）
    $<TARGET_OBJECTS:serial_module>
)
target_link_libraries(panic.elf PRIVATE
    kspace_base_flags x86_kflags cpp_macro nasm_flags
)
target_link_options(panic.elf PRIVATE ${PANIC_LINK_OPTS})
