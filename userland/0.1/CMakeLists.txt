# userland/0.1/CMakeLists.txt —— 0.1 世代（FPU 解禁）用户程序
#
# 世代属性（不是 userland 全局属性）：
#   · freestanding C++，**去掉 -mgeneral-regs-only** —— 0.1.0 内核解禁
#     FPU/SSE/AVX2（XCR0 至少 0x7）。这是与 0.0 唯一的语义分野：
#     0.0 的 flags 把向量寄存器彻底挡住，这里放开并按 -mavx2 生成。
#   · -mavx2 是项目硬地板（Docs/SparrowOS_user_call/fpu_0_1_0_roadmap_draft.md
#     §3）：AVX-512 不静态编译（-mno-avx512f），向量宽度锁 256
#     （-mprefer-vector-width=256），保证跨 TCG / KVM / 裸机三档行为一致。
#   · 仍然无 libc / 动态链接：0.1 自建 runtime（userland/0.1/runtime +
#     include + link/user_std.ld）；0.0 已完全抛弃，本世代不引用
#     userland/0.0/ 下任何文件（userland_runtime_wheels_draft.md §2/§4.3）。
#
# 若直接 `cmake -S userland/0.1`（不经 userland/CMakeLists.txt），下面两个
# 变量没有定义：给出与顶层一致的默认值，让独立配置也可行。经顶层配置时
# 它们已存在，这两段不生效。cmake_minimum_required 放在这里只为独立配置
# （子目录里声明版本是合法且局部的；经顶层配置时与顶层一致）。

cmake_minimum_required(VERSION 3.15)

if(NOT DEFINED SPARROW_REPO_ROOT)
    get_filename_component(SPARROW_REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
endif()
if(NOT DEFINED SPARROW_USERLAND_OPT)
    set(SPARROW_USERLAND_OPT "-O0" CACHE STRING
        "用户态优化档（独立配置 userland/0.1 时的默认值）")
endif()
if(NOT DEFINED CMAKE_CXX_COMPILER_ID OR CMAKE_CXX_COMPILER_ID STREQUAL "")
    project(SparrowUserlandGen01 LANGUAGES CXX)
endif()

# target 名前缀：目录名 "0.1" 带点，直接拼进 target 名会散进生成器，
# 统一用 ul_0_1_ 前缀，源目录/输出路径保持真实的 0.1。
set(GEN_TAG "0_1")

# 0.1 自有的链接脚本目录（0.0 已抛弃，不再复用）。
set(UL_LINK_DIR ${CMAKE_CURRENT_SOURCE_DIR}/link)

# ── 本世代公共编译选项 ────────────────────────────────────────────
add_library(ul_${GEN_TAG}_flags INTERFACE)
target_compile_options(ul_${GEN_TAG}_flags INTERFACE
    $<$<COMPILE_LANGUAGE:CXX>:
    -std=c++23
    -ffreestanding -nostdlib -static
    -fno-exceptions -fno-rtti
    -fno-stack-protector -fno-PIC
    -mavx2 -mno-avx512f -mprefer-vector-width=256
    -fno-asynchronous-unwind-tables -fno-unwind-tables
    -Wall -Wextra
    ${SPARROW_USERLAND_OPT}
    >)
# 头文件搜索顺序：0.1 自有 runtime/轮子头 + kernel 的 UABI 常量。
target_include_directories(ul_${GEN_TAG}_flags INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${SPARROW_REPO_ROOT}/src/include)

# ── 公共 runtime：_start / 内存原语 / syscall shim ────────────────
# 0.1 自建：crt0.cpp（入口）、syscall_abi.cpp（全部 user_* shim）、
# string.cpp（内存/字符串原语）与 0.1 私有 shim；不再引用 0.0。
add_library(ul_${GEN_TAG}_runtime OBJECT
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime/crt0.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime/exit.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime/syscall_abi.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime/string.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime/printf.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime/assert.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime/arch_prctl.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime/thread_spawn.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime/futex.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime/cpu_id.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime/tls.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime/thread_ctrl.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime/sync.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime/guard.cpp)
target_link_libraries(ul_${GEN_TAG}_runtime PRIVATE ul_${GEN_TAG}_flags)

# 产物固定落仓库统一构建树 build/userland-0.1/（宪法 §1.7：
# 编译中间树统一 build/，不在源码树内落产物）。
set(UL_OUT_DIR ${SPARROW_REPO_ROOT}/build/userland-0.1)

# 测试专用编译标志 interface（在公共 0.1 flags 之后追加）：
#   · gpr_flags：mmap_mt / mmap_cow_mt / ummap_kill 的显式压力测试不依赖
#     0.1 懒分配 xsave 区做 FPU 上下文切换，保持 GPR-only；
#   · avx512_flags：LpVice 专用 AVX-512 烤机/线程压测，单独一套 flags
#     （-mavx512f/dq/vl），不使用公共 -mno-avx512f；
#   · o2_flags：swap_islands 压测主循环需 -O2 覆盖公共默认 -O0。
add_library(ul_${GEN_TAG}_gpr_flags INTERFACE)
target_compile_options(ul_${GEN_TAG}_gpr_flags INTERFACE
    $<$<COMPILE_LANGUAGE:CXX>:-mgeneral-regs-only>)

add_library(ul_${GEN_TAG}_avx512_flags INTERFACE)
target_compile_options(ul_${GEN_TAG}_avx512_flags INTERFACE
    $<$<COMPILE_LANGUAGE:CXX>:
    -std=c++23
    -ffreestanding -nostdlib -static
    -fno-exceptions -fno-rtti
    -fno-stack-protector -fno-PIC
    -mavx512f -mavx512dq -mavx512vl -mprefer-vector-width=512
    -fno-asynchronous-unwind-tables -fno-unwind-tables
    -Wall -Wextra
    -O3
    >)
target_include_directories(ul_${GEN_TAG}_avx512_flags INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${SPARROW_REPO_ROOT}/src/include)

add_library(ul_${GEN_TAG}_o2_flags INTERFACE)
target_compile_options(ul_${GEN_TAG}_o2_flags INTERFACE
    $<$<COMPILE_LANGUAGE:CXX>:-O2>)

# 0.1 自有 boot_cfg_blob 解析器副本（与内核源字节一致；仅 blob 配置读取者链接）。
add_library(ul_${GEN_TAG}_boot_blob_parser OBJECT
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime/boot_blob_parser.cpp)
target_link_libraries(ul_${GEN_TAG}_boot_blob_parser PRIVATE ul_${GEN_TAG}_flags)

# ── 统一用户程序 target 构造器 ────────────────────────────────────
# ul01_app(<name> <src>
#     [SOURCES <extra src>...]
#     [FLAGS <extra interface target>...]      # 追加在公共 0.1 flags 之后
#     [NO_DEFAULT_FLAGS]                       # 只用 FLAGS（如 avx512）
#     [DEFINES <name[=value]>...]
#     [INCLUDE_DIRS <dir>...]
#     [EXTRA_OBJECTS <object target expr>...]  # 如 $<TARGET_OBJECTS:...>
#     [POST_CHECK <script>])                   # 额外自检脚本，参数=产物路径
function(ul01_app name src)
    cmake_parse_arguments(ARG
        "NO_DEFAULT_FLAGS"
        "POST_CHECK"
        "SOURCES;FLAGS;DEFINES;INCLUDE_DIRS;EXTRA_OBJECTS"
        ${ARGN})

    set(_tgt ul_${GEN_TAG}_${name})
    add_executable(${_tgt}
        ${src}
        ${ARG_SOURCES}
        ${ARG_EXTRA_OBJECTS}
        $<TARGET_OBJECTS:ul_${GEN_TAG}_runtime>)

    set(_link_flags)
    if(NOT ARG_NO_DEFAULT_FLAGS)
        list(APPEND _link_flags ul_${GEN_TAG}_flags)
    endif()
    list(APPEND _link_flags ${ARG_FLAGS} gcc)
    target_link_libraries(${_tgt} PRIVATE ${_link_flags})

    if(ARG_DEFINES)
        target_compile_definitions(${_tgt} PRIVATE ${ARG_DEFINES})
    endif()
    if(ARG_INCLUDE_DIRS)
        target_include_directories(${_tgt} PRIVATE ${ARG_INCLUDE_DIRS})
    endif()

    target_link_options(${_tgt} PRIVATE
        -nostdlib -static -no-pie
        -Wl,--build-id=none
        -Wl,-z,max-page-size=0x1000
        -Wl,-z,noseparate-code
        -T${UL_LINK_DIR}/user_std.ld)

    set_target_properties(${_tgt} PROPERTIES
        OUTPUT_NAME ${name}
        RUNTIME_OUTPUT_DIRECTORY ${UL_OUT_DIR}
        LINK_DEPENDS ${UL_LINK_DIR}/user_std.ld)

    # 严格 ELF ABI 自检：构建即验收，失败 = 构建失败。
    if(ARG_POST_CHECK)
        add_custom_command(TARGET ${_tgt} POST_BUILD
            COMMAND ${SPARROW_REPO_ROOT}/userland/tools/check_elf.sh
                    $<TARGET_FILE:${_tgt}>
            COMMAND ${ARG_POST_CHECK} $<TARGET_FILE:${_tgt}>
            COMMENT "strict ELF ABI check: ${name}")
    else()
        add_custom_command(TARGET ${_tgt} POST_BUILD
            COMMAND ${SPARROW_REPO_ROOT}/userland/tools/check_elf.sh
                    $<TARGET_FILE:${_tgt}>
            COMMENT "strict ELF ABI check: ${name}")
    endif()
endfunction()

# 0.1.0 三个 FPU 测试程序（Docs/SparrowOS_user_call/fpu_0_1_0_roadmap_draft.md §3）：
#   ufpu_nm —— 首次 SSE/AVX2（触发 #NM 懒分配）→ 多轮 nanosleep → 校验累加器；
#   ufpu_mf —— x87 未屏蔽除零 → 期望 vec16(#MF) 斩杀；
#   ufpu_xm —— SSE 未屏蔽 0/0 → 期望 vec19(#XM) 斩杀。
ul01_app(ufpu_nm apps/ufpu_nm/ufpu_nm.cpp)
ul01_app(ufpu_mf apps/ufpu_mf/ufpu_mf.cpp)
ul01_app(ufpu_xm apps/ufpu_xm/ufpu_xm.cpp)

# 0.1 TLS（Docs/SparrowOS_user_call/tls_fs_gs_0_1_draft.md §4.2）：
#   utls_sel  —— FS/GS 的 SET/GET + %fs:0/%gs:0 魔数 + 跨 nanosleep；退出码自报选择子；
#   utls_nofs —— 负例 N1：不设 base 直接碰 %fs:0，期望被 #PF 斩杀（不是 exit）。
ul01_app(utls_sel apps/utls_sel/utls_sel.cpp)
ul01_app(utls_nofs apps/utls_nofs/utls_nofs.cpp)

# LpVice 专用 AVX-512 烤机与 7 线程 AVX-512 GEMM。
#   · ufpu_stress：单线程 AVX-512 烤机（LpVice P3 专用，不在 TCG/KVM 跑）；
#   · uthreads_avx512：7 线程 AVX-512 GEMM 压测（LpVice 实机 + SpDB）。
ul01_app(ufpu_stress apps/ufpu_stress/ufpu_stress.cpp
    NO_DEFAULT_FLAGS FLAGS ul_${GEN_TAG}_avx512_flags)
ul01_app(uthreads_avx512 apps/uthreads_avx512/main.cpp
    NO_DEFAULT_FLAGS FLAGS ul_${GEN_TAG}_avx512_flags)

# M3：8 线程 AVX2 GEMM + mmap/munmap churn 30s 烤机（KVM 权威验收）。
ul01_app(uthreads_avx2_stress apps/uthreads_avx2_stress/main.cpp)

# M-7T 线程地基冒烟（TCG/KVM 可跑，不含 AVX-512）：
#   leader + 2 worker 共享 AS；leader 先 exit；最后一个 worker 退出后进程才
#   zombie。用于回归 1:N 创建 + exit 线程语义 + 收尸，不依赖 zmm。
ul01_app(uthreads_smoke apps/uthreads_smoke/main.cpp)

# 2026-12-15：线程创建期 CPU 掩码 + IA32_TSC_AUX/RDPID 取当前核验收
# （Docs/SparrowOS_user_call/thread_cpu_mask_getcpu_draft.md §5.2）。
ul01_app(umt_aff_getcpu apps/umt_aff_getcpu/main.cpp)

# 0.1 组终止验收（4 线程）：exit_group / #UD / #PF(ummu resume→kill)。
# 原 u4_ummukill 无脚本引用，已按精简调研删除（u4_terminate 覆盖其余三项）。
# Astra red-team 0.1 UABI harness (authorized local worktree only).
ul01_app(astra_hijack apps/astra_hijack/main.cpp)

ul01_app(u4_exitgroup apps/u4_exitgroup/main.cpp)
ul01_app(u4_fault apps/u4_fault/main.cpp)
ul01_app(u4_pfault apps/u4_pfault/main.cpp)

# futex 0.1（Docs/SparrowOS_user_call/futex_0_1_draft.md +
# futex_pc_acceptance_draft.md）：
#   ufutex_smoke —— 原语边界冒烟（保留 upc_futex 未覆盖的超时/计数/哈希/对齐）；
#   upc_futex    —— 1 进程 2 线程 + 用户态 futex 信号量的生产者/消费者验收；
#   upc_futex_ms —— 同源实机 ms 档（-DPC_PROFILE_MS）。
ul01_app(ufutex_smoke apps/ufutex_smoke/main.cpp)
ul01_app(upc_futex apps/upc_futex/main.cpp)
ul01_app(upc_futex_ms apps/upc_futex/main.cpp DEFINES PC_PROFILE_MS)

# 0.2.0.1 VFS 用户态闭环（Docs/vfs/vfs_0.2.0.1_vfs_usercall.md §5）：
#   uvfs       —— 程序 A：openat/create/write/lseek/read/fstat/close；
#   uvfs_check —— 程序 B：另一个进程只读 openat("/u.txt") 验证跨进程存活。
ul01_app(uvfs apps/uvfs/main.cpp)
ul01_app(uvfs_check apps/uvfs_check/main.cpp)

# 0.2.0.2 VFS 用户态自测（vfs_0.2.0.2_usercall_draft.md §7 J2 / D-h）。
ul01_app(uvfs_ns apps/uvfs_ns/main.cpp)

# 2026-12-14 P1：user_mem 同步补页验收。
ul01_app(ufaultin apps/ufaultin/main.cpp)

# 0.2.2 文件背衬 mmap 验收：S1~S4 非 kill 场景合并为 ummap_suite <case>。
#   file / private_borrow / cow_smoke / s4_smoke / s4_exit / shared_premap
# 仍由脚本逐条独立 uexec 调用（excstat 观测要求每次只跑一个场景）。
ul01_app(ummap_suite apps/ummap_suite/main.cpp
    SOURCES
        apps/ummap_suite/cases/file.cpp
        apps/ummap_suite/cases/private_borrow.cpp
        apps/ummap_suite/cases/cow_smoke.cpp
        apps/ummap_suite/cases/s4_smoke.cpp
        apps/ummap_suite/cases/s4_exit.cpp
        apps/ummap_suite/cases/shared_premap.cpp)

# 0.2.2 / 跨核 TLB 负例：全部 #PF kill 场景合并为 ummap_kill <case>。
#   trunc / eof / shared_eof / shared_offset / shared_trunc_reuse / cow_trunc /
#   mt_trunc / mt_mprotect / mt_munmap
# 每个场景仍须独立进程（终点是进程被斩杀）；GPR-only 覆盖与 mmap_mt 一致。
ul01_app(ummap_kill apps/ummap_kill/main.cpp
    SOURCES
        apps/ummap_kill/cases/trunc.cpp
        apps/ummap_kill/cases/eof.cpp
        apps/ummap_kill/cases/shared_eof.cpp
        apps/ummap_kill/cases/shared_offset.cpp
        apps/ummap_kill/cases/shared_trunc_reuse.cpp
        apps/ummap_kill/cases/cow_trunc.cpp
        apps/ummap_kill/cases/mt_trunc.cpp
        apps/ummap_kill/cases/mt_mprotect.cpp
        apps/ummap_kill/cases/mt_munmap.cpp
    FLAGS ul_${GEN_TAG}_gpr_flags)

# 2026-12-15：单进程多线程 file-backed mmap + 跨核 TLB shootdown 验收
# （Docs/SparrowOS_user_call/mmap_mt_smp_tlb_shootdown_test_draft.md）。
# 配置经 VFS 读 /tests/mmap_mt.cfg.blob；GPR-only。
ul01_app(mmap_mt apps/mmap_mt/main.cpp
    FLAGS ul_${GEN_TAG}_gpr_flags
    EXTRA_OBJECTS $<TARGET_OBJECTS:ul_${GEN_TAG}_boot_blob_parser>)

# 2026-12-15：mmap CoW（BORROWED/写时复制/失效/延迟退休）+ ELF PT_LOAD
# private_file 只读预映射改革压测（单进程 6 worker，panic hunt 主程序）。
ul01_app(mmap_cow_mt apps/mmap_cow_mt/main.cpp
    FLAGS ul_${GEN_TAG}_gpr_flags
    EXTRA_OBJECTS $<TARGET_OBJECTS:ul_${GEN_TAG}_boot_blob_parser>)

# 2026-12-22 阶段9：群岛 swap 压力程序（swap_islands）。
ul01_app(swap_islands apps/swap_islands/main.cpp
    FLAGS ul_${GEN_TAG}_o2_flags)

# 2026-12-17 W2/W3/W4/W5/W6：runtime 轮子自检。
ul01_app(uprintf_selftest apps/uprintf_selftest/main.cpp)
ul01_app(ustring_selftest apps/ustring_selftest/main.cpp)
# W4：统一 _start / 析构自检；原 3 变体合并为单二进制，argv[1]=1/2/3 选 mode。
ul01_app(ucrt_selftest apps/ucrt_selftest/main.cpp
    SOURCES apps/ucrt_selftest/globals.cpp)
# W5：TLS 运行时 + errno 自检；tls_vars.cpp 作第二 TU 验证跨 TU TLS。
ul01_app(utls_runtime_selftest apps/utls_runtime_selftest/main.cpp
    SOURCES apps/utls_runtime_selftest/tls_vars.cpp)
# W6：线程/同步封装 + __cxa_guard_* 自检。
ul01_app(usync_selftest apps/usync_selftest/main.cpp)

# 2026-12-17 S3/S4：块设备 VFS/syscall 接线与 /dev 节点冒烟。
ul01_app(ubdev_vfs_smoke apps/ubdev_vfs_smoke/main.cpp)
ul01_app(ubdev_node_smoke apps/ubdev_node_smoke/main.cpp)

# 2026-12-17 S5：guest audit app（RavenFS v2.0 独立只读校验器移植）。
set(AUDIT_APP_DIR ${CMAKE_CURRENT_SOURCE_DIR}/apps/audit)
ul01_app(audit ${AUDIT_APP_DIR}/src/audit_main.cpp
    SOURCES
        ${AUDIT_APP_DIR}/src/audit_lib.cpp
        ${AUDIT_APP_DIR}/src/audit_types.cpp
        ${AUDIT_APP_DIR}/src/audit_image.cpp
        ${AUDIT_APP_DIR}/src/audit_report.cpp
        ${AUDIT_APP_DIR}/src/audit_inode_plane.cpp
        ${AUDIT_APP_DIR}/src/audit_dfs.cpp
        ${AUDIT_APP_DIR}/src/audit_entry.cpp
    EXTRA_OBJECTS $<TARGET_OBJECTS:ul_${GEN_TAG}_boot_blob_parser>
    INCLUDE_DIRS ${AUDIT_APP_DIR}/include ${AUDIT_APP_DIR}/deps
    POST_CHECK ${AUDIT_APP_DIR}/check_no_libc.sh)

# 2026-12-17 S5：真实块设备读写 / PTE D / 无 msync 观测 / 越容量 kill app。
# 均通过 /tests/audit.cfg.blob 读设备路径（键 bdev.test.device）。
ul01_app(ubdev_rw_smoke apps/bdev_rw_smoke/main.cpp
    EXTRA_OBJECTS $<TARGET_OBJECTS:ul_${GEN_TAG}_boot_blob_parser>)
ul01_app(ubdev_nosync_writer apps/ubdev_nosync_writer/main.cpp
    EXTRA_OBJECTS $<TARGET_OBJECTS:ul_${GEN_TAG}_boot_blob_parser>)
ul01_app(ubdev_nosync_reader apps/ubdev_nosync_reader/main.cpp
    EXTRA_OBJECTS $<TARGET_OBJECTS:ul_${GEN_TAG}_boot_blob_parser>)
ul01_app(ubdev_eof_kill apps/ubdev_eof_kill/main.cpp
    EXTRA_OBJECTS $<TARGET_OBJECTS:ul_${GEN_TAG}_boot_blob_parser>)
