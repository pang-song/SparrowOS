# src/init/CMakeLists.txt
# =====================================================
# init.elf —— UEFI 世界的一次性 BSP：探硬件 → 建页表 → 装 panic.elf
# → 加载 kernel.elf → 交权。
#
# 本档只装两类东西：
#   1. boot_mm_module —— init.elf 与 panic.elf 共用的内存核心
#      （堆算法 + 页表算法；平台差异在 kernel_mmu_platform_init.cpp
#        与 src/panic/panic_mmu.cpp，不在这里）
#   2. init.elf 私有的 init-only 源码
#
# 平台中立模块（nvme_boot / block / ravenfs / boot_util / serial）由根
# CMakeLists 在本子目录之前先行 add_subdirectory 定义，这里只按名字注入。
# =====================================================

# ── init/panic 共用的内存核心 ─────────────────────────
# init_heap_v3：堆算法本体（panic_heap.cpp 用同一份算法搭 16MiB 堆）
# kernel_mmu  ：mmu_root / mmu_partition（panic 世界复用同一份实现）
add_library(boot_mm_module OBJECT
    ${CMAKE_SOURCE_DIR}/src/init/init_heap_v3.cpp
    ${CMAKE_SOURCE_DIR}/src/init/kernel_mmu.cpp
)

target_include_directories(boot_mm_module PRIVATE
    ${CMAKE_SOURCE_DIR}/src/include
)

target_link_libraries(boot_mm_module PRIVATE freestanding_module_flags)

# ── init.elf ─────────────────────────────────────────
add_executable(init.elf
    # 生命周期主干
    ${CMAKE_CURRENT_SOURCE_DIR}/init_entry.asm
    ${CMAKE_CURRENT_SOURCE_DIR}/init_init.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/init_v4_adopt.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/phase_3a.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/phase_3b.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/phase_4_panic_prepare.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/info_fill.cpp

    # 页表 / 物理内存（平台侧）
    ${CMAKE_CURRENT_SOURCE_DIR}/kernel_mmu_platform_init.cpp  # page_allocator_v2 + 物理窗口
    ${CMAKE_CURRENT_SOURCE_DIR}/page_allocator_v2.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/occupied_property_table.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/pages_alloc.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/init_asset_registry.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/init_heap_new.cpp             # init 侧 operator new

    # 异常 / 中断
    ${CMAKE_CURRENT_SOURCE_DIR}/Interrupts/Sysdef_exception_entries.asm
    ${CMAKE_CURRENT_SOURCE_DIR}/Interrupts/exceptions_handler.cpp

    # init 世界输出 / 日志 / 时间 / 配置
    ${CMAKE_CURRENT_SOURCE_DIR}/util/textConsole.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/util/printk.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/util/bsp_identity.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/util/ring_log.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/util/ring_log_text.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/util/init_boot_cfg.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/util/leave_with_log.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/util/leave_with_log_sink.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/util/init_time.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/util/hpet_early.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/util/smbios_scan.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/util/boot_salt.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/util/stack_trace.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/initramfs_lookup.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/init_fatal.cpp
    ${CMAKE_SOURCE_DIR}/src/utils/util.cpp
    # 环锁原语：kcirclebufflogMgr_v2.cpp 的 write_record/snapshot_valid 需要
    # spinlock_cpp_t + spinlock_interrupt_about_guard（lock.cpp）。init.elf 此前
    # 不用任何自旋锁，故本 TU 是新增依赖；与 kernel.elf 共用同一份实现。
    ${CMAKE_SOURCE_DIR}/src/utils/lock.cpp
    ${CMAKE_SOURCE_DIR}/src/log/kcirclebufflogMgr_v2.cpp

    # 平台钩子（本世界实现，核心 TU 在共享 OBJECT 库里）
    ${CMAKE_CURRENT_SOURCE_DIR}/ravenfs/rfs_platform_init.cpp
    # 锁钩子（init/panic 共用 no-op 源码；**不进 ravenfs_module**：kernel.elf
    # 也链该库，放进去会与 kmutex 实现撞符号）。见 rfs_lock.h 头注释。
    ${CMAKE_CURRENT_SOURCE_DIR}/ravenfs/rfs_lock_nop.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/core_hardwares/nvme_init_env.cpp  # NVMe init 平台 + 找盘

    # ── 文本打印层（与 kernel.elf / panic.elf 同一份）──
    ${CMAKE_SOURCE_DIR}/src/console/unifont_embed.cpp
    ${CMAKE_SOURCE_DIR}/src/console/shell_screen.cpp
    ${CMAKE_SOURCE_DIR}/src/arch/x86_64/core_hardwares/x86_arch/primitive_gop.cpp

    # 处理器 / 内存原语
    ${CMAKE_SOURCE_DIR}/src/arch/x86_64/Processor/early_bsp_resources.cpp
    ${CMAKE_SOURCE_DIR}/src/arch/x86_64/Processor/gs_complex_load_gdt_tss.cpp
    ${CMAKE_SOURCE_DIR}/src/arch/x86_64/Processor/runtime_processor_regist.asm
    ${CMAKE_SOURCE_DIR}/src/arch/x86_64/wheels.asm

    # ── 平台中立模块（同一批 .o 也注入 panic.elf）──
    $<TARGET_OBJECTS:nvme_boot_module>   # 轮询 NVMe 驱动本体
    $<TARGET_OBJECTS:block_module>       # GPT + 分区视图
    $<TARGET_OBJECTS:ravenfs_module>     # RavenFS 核心
    $<TARGET_OBJECTS:ravenfs_volume_module> # 裸设备/GPT 认卷（init 方言）
    $<TARGET_OBJECTS:boot_mm_module>     # 堆 + 页表算法
    $<TARGET_OBJECTS:boot_util_module>   # CMOS/UUID/CRC32/fullmemdump/vm_interval/vprintkv2
    $<TARGET_OBJECTS:boot_cfg_view_module> # blob 只读解析 + knob_* 助手（三端同源）
    $<TARGET_OBJECTS:serial_module>      # 三端共用轮询串口

    # ── init 私有子系统 ──
    $<TARGET_OBJECTS:init_gop_module>
)

target_link_libraries(init.elf PRIVATE
    gnu_efi_iface
    kspace_base_flags x86_kflags cpp_macro nasm_flags
    gcc            # libgcc：必须在对象之后（见 cmake/link-options.cmake 注释）
)

# unifont_embed.cpp 用 .incbin 绝对路径（与 kernel.elf / panic.elf 同一份 blob）。
target_compile_definitions(init.elf PRIVATE
    UNIFONT_BLOB_DIR="${CMAKE_SOURCE_DIR}/src/console/assets"
)
# RavenFS 公共盘面头：由 ravenfs-dkms（pkgrel>=2）安装到 /usr/include/ravenfs/，
# 直接走系统默认 include 路径（#include <ravenfs/...>）。
# 构建前置：本机升级安装该包（/usr/include/ravenfs/disk_struct_v2.0.h 存在）。
# init.elf 用 v4 布局（5 PT_LOAD、基址 32T、guard 洞不在任何 PT_LOAD 内）。
# init.elf 只认本目录下的 init_v4.ld（链接脚本由本文件管辖）。
set(INIT_LINK_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/init_v4.ld")
set(INIT_LINK_OPTS
    ${COMMON_ELF_LINK_OPTS}
    "-T${INIT_LINK_SCRIPT}"
)
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    list(APPEND INIT_LINK_OPTS -g)
endif()
target_link_options(init.elf PRIVATE ${INIT_LINK_OPTS})
set_property(TARGET init.elf APPEND PROPERTY LINK_DEPENDS "${INIT_LINK_SCRIPT}")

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
#   范围：只覆盖 init.elf 自己编译的 TU。$<TARGET_OBJECTS:...> 注入的模块
#   在各自 OBJECT 库里已按 freestanding_module_flags 编好（GPR-only），
#   不受这条影响 —— 它们要同时能进 panic.elf。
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

# ── 产物落点：回到拆分前的路径 ───────────────────────
# 目标从根 CMakeLists 搬进子目录后，默认输出会变成 <build>/src/init/init.elf。
# 统一钉到 CMAKE_BINARY_DIR：
#   · 固定构建目录 build/kernel/ → build/kernel/init.elf；
#   · TCG/KVM 与 build_image.sh 读 build/kernel/init.elf，
#     发布时再拷到 out/human/init.elf（宪法 §1.2 / §1.6）。
set_target_properties(init.elf PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)
