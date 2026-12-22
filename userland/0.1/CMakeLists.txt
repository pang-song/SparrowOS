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

# 测试专用：mmap_mt 系列不使用 FPU/向量寄存器（也不依赖 0.1 懒分配 xsave
# 区做上下文切换压力），在公共 0.1 flags 之后追加 GPR-only 覆盖 -mavx2。
add_library(ul_${GEN_TAG}_gpr_flags INTERFACE)
target_compile_options(ul_${GEN_TAG}_gpr_flags INTERFACE
    $<$<COMPILE_LANGUAGE:CXX>:-mgeneral-regs-only>)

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

# ── 一个用户程序 = 自己的 main + 公共 runtime ─────────────────────
# ul01_app(<name> <src> [<linker-script>])
#   第三个参数可选：自定义链接脚本；默认复用 0.1 的 link/user_std.ld
#   （标准页对齐布局，0.0 已抛弃）。
function(ul01_app name src)
    set(_tgt ul_${GEN_TAG}_${name})
    if(ARGC GREATER 2)
        if(ARGC GREATER 3)
            message(FATAL_ERROR "ul01_app(${name}): too many arguments")
        endif()
        set(_ld_script ${ARGV2})
    else()
        set(_ld_script ${UL_LINK_DIR}/user_std.ld)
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
    # 严格 ELF ABI 自检：构建即验收，失败 = 构建失败（与 0.0 同一份判据）。
    add_custom_command(TARGET ${_tgt} POST_BUILD
        COMMAND ${SPARROW_REPO_ROOT}/userland/tools/check_elf.sh
                $<TARGET_FILE:${_tgt}>
        COMMENT "strict ELF ABI check: ${name}")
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

# LpVice 专用 AVX-512 烤机：公共 0.1 flags 带 -mno-avx512f（TCG/KVM 的
# XCR0=0x7），且 INTERFACE flags 在命令行上排在 target 选项之后，直接
# 追加 -mavx512f 会被它重新关掉。这里给这个 target 单独一套 flags。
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

function(ul01_app_avx512 name src)
    set(_tgt ul_${GEN_TAG}_${name})
    add_executable(${_tgt} ${src} $<TARGET_OBJECTS:ul_${GEN_TAG}_runtime>)
    target_link_libraries(${_tgt} PRIVATE ul_${GEN_TAG}_avx512_flags gcc)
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
    add_custom_command(TARGET ${_tgt} POST_BUILD
        COMMAND ${SPARROW_REPO_ROOT}/userland/tools/check_elf.sh
                $<TARGET_FILE:${_tgt}>
        COMMENT "strict ELF ABI check: ${name}")
endfunction()

ul01_app_avx512(ufpu_stress apps/ufpu_stress/ufpu_stress.cpp)

# M-7T（2026-12-10）：7 线程 AVX-512 GEMM 压测，LpVice 实机 + SpDB。
#   · 依赖内核 thread_spawn（nr 0x1020，class 1 SHADOW）与 thread 级 exit(60)；
#     内核未落地时 spawn 返回 -ENOSYS，程序按退出码 3 收场（构建不受影响）。
#   · 沿用 ul01_app_avx512：本 target 单独开 -mavx512f/-mavx512dq/-mavx512vl，
#     这是对 0.1 公共 -mno-avx512f 的显式例外（理由见 target 头注与源文件头注）。
ul01_app_avx512(uthreads_avx512 apps/uthreads_avx512/main.cpp)

# M3：8 线程 AVX2 GEMM + mmap/munmap churn 30s 烤机（KVM 权威验收）。
# 公共 0.1 flags 已是 -mavx2 -mno-avx512f -mprefer-vector-width=256。
ul01_app(uthreads_avx2_stress apps/uthreads_avx2_stress/main.cpp)

# M-7T 线程地基冒烟（TCG/KVM 可跑，不含 AVX-512）：
#   leader + 2 worker 共享 AS；leader 先 exit；最后一个 worker 退出后进程才
#   zombie。用于回归 1:N 创建 + exit 线程语义 + 收尸，不依赖 zmm。
ul01_app(uthreads_smoke apps/uthreads_smoke/main.cpp)

# 2026-12-15：线程创建期 CPU 掩码 + IA32_TSC_AUX/RDPID 取当前核验收
# （Docs/SparrowOS_user_call/thread_cpu_mask_getcpu_draft.md §5.2）：
#   8 核 pin worker（k=0..7）+ mask=0 + 负例（高位/未知 flags）+ 主线程
#   uexec --mt_cpu_mask 0x3f 归属校验；全过 MT_AFF_ALL_OK，失败 exit(5)。
ul01_app(umt_aff_getcpu apps/umt_aff_getcpu/main.cpp)

# 0.1 组终止验收（4 线程）：
#   · u4_exitgroup：actor 调 exit_group(7) → 全组陪葬，进程 exit=7/kind=exited；
#   · u4_fault    ：actor 执行 ud2(#UD) → 全组陪葬，进程 exit=134/kind=fault；
#   · u4_pfault   ：actor 先首触懒分配页（ummu 决议 resume），再写 NULL 触发
#                   #PF(vec=14) → 全组陪葬，进程 exit=142/kind=fault。
ul01_app(u4_exitgroup apps/u4_exitgroup/main.cpp)
ul01_app(u4_fault apps/u4_fault/main.cpp)
ul01_app(u4_pfault apps/u4_pfault/main.cpp)
ul01_app(u4_ummukill apps/u4_ummukill/main.cpp)

# futex 0.1（Docs/SparrowOS_user_call/futex_0_1_draft.md +
# futex_pc_acceptance_draft.md）：
#   ufutex_smoke —— WAIT/WAKE 原语级 7 场景冒烟（含 clear_child_tid join）；
#   upc_futex    —— 1 进程 2 线程 + 用户态 futex 信号量的生产者/消费者验收。
# 内核侧 futex 未落地时调用返回 -ENOSYS，程序按自身失败码收场；构建不受影响。
ul01_app(ufutex_smoke apps/ufutex_smoke/main.cpp)
ul01_app(upc_futex apps/upc_futex/main.cpp)

# 实机 ms 档：同一份源码 + -DPC_PROFILE_MS（10/15/1000ms，P 超时 20ms）。
# 供 LpVice / KVM 的 ms 级表演；TCG 默认档仍是 upc_futex（100/150/3000）。
ul01_app(upc_futex_ms apps/upc_futex/main.cpp)
target_compile_definitions(ul_0_1_upc_futex_ms PRIVATE PC_PROFILE_MS)

# 0.2.0.1 VFS 用户态闭环（Docs/vfs/vfs_0.2.0.1_vfs_usercall.md §5）：
#   uvfs       —— 程序 A：openat("/u.txt", O_CREAT|O_RDWR|O_TRUNC) → 写 hello
#                 → lseek → read 回 → fstat size=5 → close → UVFS_OK；
#   uvfs_check —— 程序 B：**另一个进程**只读 openat("/u.txt") → read 5 字节
#                 → fstat size=5 → close → UVFS_PERSIST_OK。
# 内核六个 syscall 未落地时 openat 返回 -ENOSYS，程序按 exit(3) 收场；构建不受影响。
ul01_app(uvfs apps/uvfs/main.cpp)
ul01_app(uvfs_check apps/uvfs_check/main.cpp)

# 0.2.0.2 VFS 用户态自测（vfs_0.2.0.2_usercall_draft.md §7 J2 / D-h）：
#   uvfs_ns —— 唯一程序，按 S1..S4 分段；J2 落 S1，J3 落 S2，J4 落 S3。
#   2026-12-14 P2：默认脚本已切页对齐 user_std.ld（.data 跟随 .text 页数），
#   原 per-app 的 uvfs_ns_relaxed.ld 已删除，本程序走默认 std。
#   内核新 nr 未落地时返回 -ENOSYS，程序按 exit(5) 收场；构建不受影响。
ul01_app(uvfs_ns apps/uvfs_ns/main.cpp)

# 2026-12-14 P1：user_mem 同步补页验收（Docs/SparrowOS_user_call/
# user_mem_faultin_draft.md）。程序不 touch 匿名 mmap 就让内核 read/getcwd
# 写入；另测未映射指针 / 只读映射写目标 → -EFAULT 不 PANIC。
ul01_app(ufaultin apps/ufaultin/main.cpp)

# 0.2.2 第 3 步：文件背衬 MAP_PRIVATE + munmap/mprotect 文件背衬 + sweep 收口
# （Docs/vfs/vfs_0.2.2_tmpfs_mmap.md §4.2 分组 A/C）。
#   ummap_file       —— 主通过程序（T-MM-02/03/06/07/11/12/13/14/10① + mprotect 文件背衬）；
#   ummap_trunc_kill —— T-MM-10② 截断后访问未播种被截页 → #PF kill 独立条目；
#   ummap_eof_kill   —— D7/R-02 越 EOF 整页访问 → #PF kill 独立条目。
ul01_app(ummap_file apps/ummap_file/main.cpp)
ul01_app(ummap_trunc_kill apps/ummap_trunc_kill/main.cpp)
ul01_app(ummap_eof_kill apps/ummap_eof_kill/main.cpp)
# 0.2.2 第 4 步：文件背衬 MAP_SHARED 验收（绑定 inode 页缓存）
#   · ummap_shared_eof_kill        —— T-MM-09 shared 越 EOF 访问 #PF kill；
#   · ummap_shared_offset_kill     —— T-MM-09 shared offset>=i_size 访问 kill；
#   · ummap_shared_trunc_reuse_kill—— T-MM-10②③/LF-07 truncate 后物理帧复用安全。
ul01_app(ummap_shared_eof_kill apps/ummap_shared_eof_kill/main.cpp)
ul01_app(ummap_shared_offset_kill apps/ummap_shared_offset_kill/main.cpp)
ul01_app(ummap_shared_trunc_reuse_kill apps/ummap_shared_trunc_reuse_kill/main.cpp)
# S1 MAP_SHARED 提前映射验收（MP-01）：写 128 页 resident → mmap shared →
# 立即逐字节读一致。SCRIPT 配合 excstat reset/读计数给出无逐页 #PF 证据。
ul01_app(ummap_shared_premap apps/ummap_shared_premap/main.cpp)
# S3a MAP_PRIVATE 只读借用罩验收：源页 resident → 只读 MAP_PRIVATE 借用；
# partial 尾页回退 + 写 VMA 旧私有复制路径回归。
ul01_app(ummap_private_borrow apps/ummap_private_borrow/main.cpp)
# S3b MAP_PRIVATE 写时 CoW 验收：借用页写 fault/user_mem 写触发 CoW、
# 直写未映射页、稀疏回退、多 VMA、源 truncate 后 CoW 页保留；kill 用例独立条目。
ul01_app(ummap_cow_smoke apps/ummap_cow_smoke/main.cpp)
ul01_app(ummap_cow_trunc_kill apps/ummap_cow_trunc_kill/main.cpp)
# S4 收口矩阵：mprotect 私有可写先撤借用/保留 owned、punch/truncate D4、
# 多 VMA、partial 尾零、unlink+close/munmap/进程退出无泄漏。
ul01_app(ummap_s4_smoke apps/ummap_s4_smoke/main.cpp)
ul01_app(ummap_s4_exit apps/ummap_s4_exit/main.cpp)

# 2026-12-15：单进程多线程 file-backed mmap + 跨核 TLB shootdown 验收
# （Docs/SparrowOS_user_call/mmap_mt_smp_tlb_shootdown_test_draft.md）。
#   mmap_mt —— 经 VFS 读 /tests/mmap_mt.cfg.blob 取测试参数。
#
# 2026-12-17：boot_blob_parser 及 boot_cfg_blob/text_cfg 头在 userland/0.1
# 下建自有副本（include/abi/boot_cfg_blob.h、include/boot_blob_parser.hpp、
# include/util/text_cfg.h、runtime/boot_blob_parser.cpp），不再直接编译内核
# src/ 源；userland/0.1/include 在 include 搜索顺序中位于 src/include 之前，
# 头解析到 0.1 副本。副本内容应与内核源保持字节一致：内核修改解析器/格式时
# 必须同步这三份头与 .cpp（diff -q 校验）。
add_library(ul_${GEN_TAG}_boot_blob_parser OBJECT
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime/boot_blob_parser.cpp)
target_link_libraries(ul_${GEN_TAG}_boot_blob_parser PRIVATE ul_${GEN_TAG}_flags)

add_executable(ul_${GEN_TAG}_mmap_mt
    apps/mmap_mt/main.cpp
    $<TARGET_OBJECTS:ul_${GEN_TAG}_runtime>
    $<TARGET_OBJECTS:ul_${GEN_TAG}_boot_blob_parser>)
target_link_libraries(ul_${GEN_TAG}_mmap_mt PRIVATE ul_${GEN_TAG}_flags gcc)
target_link_options(ul_${GEN_TAG}_mmap_mt PRIVATE
    -nostdlib -static -no-pie
    -Wl,--build-id=none
    -Wl,-z,max-page-size=0x1000
    -Wl,-z,noseparate-code
    -T${UL_LINK_DIR}/user_std.ld)
set_target_properties(ul_${GEN_TAG}_mmap_mt PROPERTIES
    OUTPUT_NAME mmap_mt
    RUNTIME_OUTPUT_DIRECTORY ${UL_OUT_DIR}
    LINK_DEPENDS ${UL_LINK_DIR}/user_std.ld)
add_custom_command(TARGET ul_${GEN_TAG}_mmap_mt POST_BUILD
    COMMAND ${SPARROW_REPO_ROOT}/userland/tools/check_elf.sh
            $<TARGET_FILE:ul_${GEN_TAG}_mmap_mt>
    COMMENT "strict ELF ABI check: mmap_mt")

# 跨核 TLB kill 类场景：每个独立 uexec 进程，正确内核期望 #PF fault142
# （termination kind=fault vec=14(PF) status=142 + reaped exit=142）。
ul01_app(ummap_mt_trunc_kill apps/ummap_mt_trunc_kill/main.cpp)
ul01_app(ummap_mt_mprotect_kill apps/ummap_mt_mprotect_kill/main.cpp)
ul01_app(ummap_mt_munmap_kill apps/ummap_mt_munmap_kill/main.cpp)
target_link_libraries(ul_${GEN_TAG}_mmap_mt PRIVATE ul_${GEN_TAG}_gpr_flags)
target_link_libraries(ul_${GEN_TAG}_ummap_mt_trunc_kill PRIVATE ul_${GEN_TAG}_gpr_flags)
target_link_libraries(ul_${GEN_TAG}_ummap_mt_mprotect_kill PRIVATE ul_${GEN_TAG}_gpr_flags)
target_link_libraries(ul_${GEN_TAG}_ummap_mt_munmap_kill PRIVATE ul_${GEN_TAG}_gpr_flags)

# 2026-12-15：mmap CoW（BORROWED/写时复制/失效/延迟退休）+ ELF PT_LOAD
# private_file 只读预映射改革压测（单进程 6 worker，panic hunt 主程序）。
# 复用 userland/0.1 自有的 boot_blob_parser 副本与 configs/mmap_cow_mt.cfg 管线。
add_executable(ul_${GEN_TAG}_mmap_cow_mt
    apps/mmap_cow_mt/main.cpp
    $<TARGET_OBJECTS:ul_${GEN_TAG}_runtime>
    $<TARGET_OBJECTS:ul_${GEN_TAG}_boot_blob_parser>)
target_link_libraries(ul_${GEN_TAG}_mmap_cow_mt PRIVATE
    ul_${GEN_TAG}_flags gcc ul_${GEN_TAG}_gpr_flags)
target_link_options(ul_${GEN_TAG}_mmap_cow_mt PRIVATE
    -nostdlib -static -no-pie
    -Wl,--build-id=none
    -Wl,-z,max-page-size=0x1000
    -Wl,-z,noseparate-code
    -T${UL_LINK_DIR}/user_std.ld)
set_target_properties(ul_${GEN_TAG}_mmap_cow_mt PROPERTIES
    OUTPUT_NAME mmap_cow_mt
    RUNTIME_OUTPUT_DIRECTORY ${UL_OUT_DIR}
    LINK_DEPENDS ${UL_LINK_DIR}/user_std.ld)
add_custom_command(TARGET ul_${GEN_TAG}_mmap_cow_mt POST_BUILD
    COMMAND ${SPARROW_REPO_ROOT}/userland/tools/check_elf.sh
            $<TARGET_FILE:ul_${GEN_TAG}_mmap_cow_mt>
    COMMENT "strict ELF ABI check: mmap_cow_mt")

# 2026-12-22 阶段9：群岛 swap 压力程序（swap_islands）。
#   一个进程 = 一个岛（多线程）：anon + tmpfs MAP_SHARED + private CoW/file
#   混合压力；配合 kshell run/wait/kill 与真实 swap storage 使用。压测主循环
#   需要 -O2（公共 0.1 默认 -O0 会把 4K 页 pattern 填充放大一个数量级）。
ul01_app(swap_islands apps/swap_islands/main.cpp)
# 公共 ul_0_1_flags 自带 -O0（排在后面）；单独建一个链在其后的 -O2
# interface 把优化档盖回 -O2（FLAGS 顺序：target options → flags → o2）。
add_library(ul_${GEN_TAG}_o2_flags INTERFACE)
target_compile_options(ul_${GEN_TAG}_o2_flags INTERFACE
    $<$<COMPILE_LANGUAGE:CXX>:-O2>)
target_link_libraries(ul_${GEN_TAG}_swap_islands PRIVATE ul_${GEN_TAG}_o2_flags)

# 2026-12-17 W2：格式化输出轮子自检（用户态 TCG app，SCRIPT 入口 scripts/kshell/uprintf_selftest.txt）
ul01_app(uprintf_selftest apps/uprintf_selftest/main.cpp)

# 2026-12-17 W3：字符串/内存原语自检（SCRIPT 入口 scripts/kshell/ustring_selftest.txt）
ul01_app(ustring_selftest apps/ustring_selftest/main.cpp)

# 2026-12-17 W4：统一 _start / 析构自检（SCRIPT 入口 scripts/kshell/ucrt_selftest.txt）
# 同一份 main.cpp + globals.cpp 编三变体：正常返回、u_exit(7)、裸 user_exit(3)。
ul01_app(ucrt_selftest apps/ucrt_selftest/main.cpp)
target_sources(ul_${GEN_TAG}_ucrt_selftest PRIVATE apps/ucrt_selftest/globals.cpp)
ul01_app(ucrt_selftest_exit7 apps/ucrt_selftest/main.cpp)
target_sources(ul_${GEN_TAG}_ucrt_selftest_exit7 PRIVATE apps/ucrt_selftest/globals.cpp)
target_compile_definitions(ul_${GEN_TAG}_ucrt_selftest_exit7 PRIVATE UCRT_MODE=2)
ul01_app(ucrt_selftest_raw3 apps/ucrt_selftest/main.cpp)
target_sources(ul_${GEN_TAG}_ucrt_selftest_raw3 PRIVATE apps/ucrt_selftest/globals.cpp)
target_compile_definitions(ul_${GEN_TAG}_ucrt_selftest_raw3 PRIVATE UCRT_MODE=3)

# 2026-12-17 W5：TLS 运行时 + errno 自检（SCRIPT 入口
# scripts/kshell/utls_runtime_selftest.txt）；tls_vars.cpp 作为第二翻译单元
# 验证跨 TU 的 .tdata/.tbss 与 thread_local 构造/析构。
ul01_app(utls_runtime_selftest apps/utls_runtime_selftest/main.cpp)
target_sources(ul_${GEN_TAG}_utls_runtime_selftest PRIVATE
    apps/utls_runtime_selftest/tls_vars.cpp)

# 2026-12-17 W6：线程/同步封装 + __cxa_guard_* 自检（SCRIPT 入口
# scripts/kshell/usync_selftest.txt）；-fthreadsafe-statics 已解禁。
ul01_app(usync_selftest apps/usync_selftest/main.cpp)

# 2026-12-17 S3：块设备 VFS/syscall 接线冒烟（mknod/ioctl/msync/MAP_NORESERVE/
# mprotect；不依赖真实盘，S4 接 /dev 节点前先验 syscall 面）。
ul01_app(ubdev_vfs_smoke apps/ubdev_vfs_smoke/main.cpp)
# 2026-12-17 S4：NVMe /dev 节点 + bdevstat 冒烟（依赖 bdev_create_dev_nodes）。
ul01_app(ubdev_node_smoke apps/ubdev_node_smoke/main.cpp)

# 2026-12-17 S5：guest audit app（RavenFS v2.0 独立只读校验器移植）
#   · 复用 0.1 runtime 轮子（printf/string/TLS/errno）、自有 boot_blob_parser 副本；
#   · 容器/堆/XXH64 自持（apps/audit/include/audit_lib.h + src/audit_lib.cpp），
#     不链 libc/libc++/STL；盘面契约头复制在 apps/audit/deps/（来源 ../ravenfs/include，
#     字节一致）；
#   · 配置由 /tests/audit.cfg.blob 的 audit.device key 指定；--trace 硬禁用；
#   · POST_BUILD 跑严格 ELF ABI 检查 + 无 libc/STL 符号与头文件检查。
set(AUDIT_APP_DIR ${CMAKE_CURRENT_SOURCE_DIR}/apps/audit)
add_executable(ul_${GEN_TAG}_audit
    ${AUDIT_APP_DIR}/src/audit_main.cpp
    ${AUDIT_APP_DIR}/src/audit_lib.cpp
    ${AUDIT_APP_DIR}/src/audit_types.cpp
    ${AUDIT_APP_DIR}/src/audit_image.cpp
    ${AUDIT_APP_DIR}/src/audit_report.cpp
    ${AUDIT_APP_DIR}/src/audit_inode_plane.cpp
    ${AUDIT_APP_DIR}/src/audit_dfs.cpp
    ${AUDIT_APP_DIR}/src/audit_entry.cpp
    $<TARGET_OBJECTS:ul_${GEN_TAG}_runtime>
    $<TARGET_OBJECTS:ul_${GEN_TAG}_boot_blob_parser>)
target_include_directories(ul_${GEN_TAG}_audit PRIVATE
    ${AUDIT_APP_DIR}/include
    ${AUDIT_APP_DIR}/deps)
target_link_libraries(ul_${GEN_TAG}_audit PRIVATE ul_${GEN_TAG}_flags gcc)
target_link_options(ul_${GEN_TAG}_audit PRIVATE
    -nostdlib -static -no-pie
    -Wl,--build-id=none
    -Wl,-z,max-page-size=0x1000
    -Wl,-z,noseparate-code
    -T${UL_LINK_DIR}/user_std.ld)
set_target_properties(ul_${GEN_TAG}_audit PROPERTIES
    OUTPUT_NAME audit
    RUNTIME_OUTPUT_DIRECTORY ${UL_OUT_DIR}
    LINK_DEPENDS ${UL_LINK_DIR}/user_std.ld)
add_custom_command(TARGET ul_${GEN_TAG}_audit POST_BUILD
    COMMAND ${SPARROW_REPO_ROOT}/userland/tools/check_elf.sh
            $<TARGET_FILE:ul_${GEN_TAG}_audit>
    COMMAND ${AUDIT_APP_DIR}/check_no_libc.sh
            $<TARGET_FILE:ul_${GEN_TAG}_audit>
    COMMENT "strict ELF ABI + no-libc check: audit")

# 2026-12-17 S5：真实块设备读写 / PTE D / 无 msync 观测 / 越容量 kill app。
# 均通过 /tests/audit.cfg.blob 读设备路径（键 bdev.test.device），因此链接自有
# boot_blob_parser 对象副本。
function(ul01_app_blob name src)
    set(_tgt ul_${GEN_TAG}_${name})
    add_executable(${_tgt} ${src}
        $<TARGET_OBJECTS:ul_${GEN_TAG}_runtime>
        $<TARGET_OBJECTS:ul_${GEN_TAG}_boot_blob_parser>)
    target_link_libraries(${_tgt} PRIVATE ul_${GEN_TAG}_flags gcc)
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
    add_custom_command(TARGET ${_tgt} POST_BUILD
        COMMAND ${SPARROW_REPO_ROOT}/userland/tools/check_elf.sh
                $<TARGET_FILE:${_tgt}>
        COMMENT "strict ELF ABI check: ${name}")
endfunction()

ul01_app_blob(ubdev_rw_smoke apps/bdev_rw_smoke/main.cpp)
ul01_app_blob(ubdev_nosync_writer apps/ubdev_nosync_writer/main.cpp)
ul01_app_blob(ubdev_nosync_reader apps/ubdev_nosync_reader/main.cpp)
ul01_app_blob(ubdev_eof_kill apps/ubdev_eof_kill/main.cpp)
