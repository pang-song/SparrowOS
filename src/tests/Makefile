CXX = g++
BASE_FLAGS = -g -O2 -pthread -I../include -I/usr/include/efi -Wno-return-type -Wno-multichar -Wno-unused-parameter -Werror=class-memaccess
CXXFLAGS = $(BASE_FLAGS) -Wno-unused-variable
LDFLAGS = -lpthread

%.o: %.cpp
	$(CXX) $(CXXFLAGS) -c -o $@ $<

../memory/%.o: ../memory/%.cpp
	$(CXX) $(CXXFLAGS) -c -o $@ $<

../utils/%.o: ../utils/%.cpp
	$(CXX) $(CXXFLAGS) -c -o $@ $<

# Shared objects
SHARED_OBJS = ../memory/mixed_bitmap.o \
              ../os_error_definitions.o \
              ../utils/lock.o ../utils/bitmap.o ../utils/util.o \
              ../utils/os_utils_portable_min.o \
              bsp_kout_stub.o \
              panic_stub.o

# BCB_test
BCB_OBJS = BCB_test.o ../memory/FreePagesAllocator_BCB.o ../utils/BuddyControlBlock_foundation.o ../utils/BCB_fnd_DeepFirst.o $(SHARED_OBJS)
BCB_test: $(BCB_OBJS)
	$(CXX) -o $@ $(BCB_OBJS) $(LDFLAGS)

# test_kpoolmemmgr
#   注意：这里曾经引用 `kpoolmemmgr_HCBv3.cpp`，文件改名成 HCBv2 之后本目标就
#   一直编不过 —— 套件在树里"看着有覆盖"，实际从没跑过（2026-11-08 发现）。
#   现在改成与 kernel.elf 同一份 TU，并接上 run_kpool_suite。
KPOOL_FLAGS = $(BASE_FLAGS) -DTEST_MODE -Wno-unused-variable
KPOOL_SUITE_SRCS = test_kpoolmemmgr/test_main.cpp \
                   ../memory/kpoolmemmgr_HCBv2.cpp \
                   ../os_error_definitions.cpp \
                   panic_stub.cpp
test_kpoolmemmgr.x: $(KPOOL_SUITE_SRCS)
	$(CXX) $(KPOOL_FLAGS) -ffunction-sections -fdata-sections \
	    -o $@ $^ $(LDFLAGS) -Wl,--gc-sections

run_kpool_suite: test_kpoolmemmgr.x
	./test_kpoolmemmgr.x

.PHONY: run_kpool_suite

# BCB_foundation_test
FND_OBJS = BCB_foundation_test.o ../utils/BuddyControlBlock_foundation.o ../utils/BCB_fnd_DeepFirst.o $(SHARED_OBJS)
BCB_foundation_test: $(FND_OBJS)
	$(CXX) -o $@ $(FND_OBJS) $(LDFLAGS)

# BCB_juvenile_test — 幼年/成年态 + 成年仪式
# 测试自身用 -O0 保证源码行级断点精确（库对象仍 -O2）
BCB_juvenile_test.o: BCB_juvenile_test.cpp
	$(CXX) $(BASE_FLAGS) -O0 -Wno-unused-variable -c -o $@ $<
JUV_OBJS = BCB_juvenile_test.o ../utils/BuddyControlBlock_foundation.o ../utils/BCB_fnd_DeepFirst.o $(SHARED_OBJS)
BCB_juvenile_test: $(JUV_OBJS)
	$(CXX) -o $@ $(JUV_OBJS) $(LDFLAGS)

# init_bcb_juvenile_test — plan_and_setup 切分效果（test_set JSON 驱动）
../init/init_bcb_juvenile.o: ../init/init_bcb_juvenile.cpp
	$(CXX) $(CXXFLAGS) -c -o $@ $<
../../user_utils/json_configs_prase.o: ../../user_utils/json_configs_prase.cpp
	$(CXX) $(CXXFLAGS) -c -o $@ $<
init_bcb_juvenile_test.o: init_bcb_juvenile_test.cpp
	$(CXX) $(CXXFLAGS) -O0 -c -o $@ $<
IBJ_OBJS = init_bcb_juvenile_test.o ../init/init_bcb_juvenile.o ../../user_utils/json_configs_prase.o
init_bcb_juvenile_test: $(IBJ_OBJS)
	$(CXX) -o $@ $(IBJ_OBJS) $(LDFLAGS)

# benchmark_triple — 三路对比
BENCH_OBJS = benchmark_triple.o ../utils/BuddyControlBlock_foundation.o $(SHARED_OBJS)
benchmark_triple: $(BENCH_OBJS)
	$(CXX) -o $@ $(BENCH_OBJS) $(LDFLAGS)

# printk_ring_test — printk 宿主验收（file sink + mmap 环，freestanding 风味）
printk_ring_test.o: printk_ring_test.cpp
	$(CXX) $(CXXFLAGS) -O0 -c -o $@ $<
PRINTK_OBJS = printk_ring_test.o ../utils/printk.o ../utils/vprintkv2.o ../utils/lock.o
printk_ring_test: $(PRINTK_OBJS)
	$(CXX) -o $@ $(PRINTK_OBJS) $(LDFLAGS)

# vprintkv2_test — 核心格式化引擎用户态验收（puts 输出 + 栈缓冲）
# 只依赖 freestanding 核心，无需 lock.o
vprintkv2_test.o: vprintkv2_test.cpp
	$(CXX) $(CXXFLAGS) -O0 -c -o $@ $<
VK2_OBJS = vprintkv2_test.o ../utils/vprintkv2.o
vprintkv2_test: $(VK2_OBJS)
	$(CXX) -o $@ $(VK2_OBJS) $(LDFLAGS)

# exec_log_slice_test — kshell_v2 业务日志切片发烟测试（链表 + vprintkv2）
# ../utils/exec_log_slice.o 走上面的 ../utils/%.o 模式规则（CXXFLAGS）
exec_log_slice_test.o: exec_log_slice_test.cpp
	$(CXX) $(CXXFLAGS) -O0 -c -o $@ $<
ELS_OBJS = exec_log_slice_test.o ../utils/exec_log_slice.o ../utils/vprintkv2.o
exec_log_slice_test: $(ELS_OBJS)
	$(CXX) -o $@ $(ELS_OBJS) $(LDFLAGS)

# ring_v2_test — DmesgRingBuffer_v2 宿主验收（共用资产）
ring_v2_test.o: ring_v2_test.cpp
	$(CXX) $(CXXFLAGS) -O0 -c -o $@ $<
RINGV2_OBJS = ring_v2_test.o ../utils/kcirclebufflogMgr_v2.o
ring_v2_test: $(RINGV2_OBJS)
	$(CXX) -o $@ $(RINGV2_OBJS) $(LDFLAGS)

# kshell_v2_framework_test — kshell_v2 宿主【框架集成测试】（mock 前端驱动 main_loop）
# 链接件：kshell_v2.o + exec_log_slice.o + kcirclebufflogMgr_v2.o + vprintkv2.o + os_error_definitions.o
# 命令表登记桩 / now_ts_us / strcmp/strlen_in_kernel 由测试 TU 自提供（不链真实命令文件）
kshell_v2_framework_test.o: kshell_v2_framework_test.cpp
	$(CXX) $(CXXFLAGS) -O0 -c -o $@ $<
KSV2W_OBJS = kshell_v2_framework_test.o ../utils/kshell_v2.o ../utils/exec_log_slice.o \
             ../utils/kcirclebufflogMgr_v2.o ../utils/vprintkv2.o ../os_error_definitions.o
kshell_v2_framework_test: $(KSV2W_OBJS)
	$(CXX) -o $@ $(KSV2W_OBJS) $(LDFLAGS)

# init_printk_test — init_printk 宿主验收（mmap 文件当 ring buffer + 自实现 now_ts_us）
../init/%.o: ../init/%.cpp
	$(CXX) $(CXXFLAGS) -c -o $@ $<
init_printk_test.o: init_printk_test.cpp
	$(CXX) $(CXXFLAGS) -O0 -c -o $@ $<
IPK_OBJS = init_printk_test.o ../init/util/printk.o ../utils/kcirclebufflogMgr_v2.o ../utils/vprintkv2.o
init_printk_test: $(IPK_OBJS)
	$(CXX) -o $@ $(IPK_OBJS) $(LDFLAGS)

# ring_bind_test — 复现 init.elf 真实路径 init_ring_bind + init_printk
ring_bind_test.o: ring_bind_test.cpp
	$(CXX) $(CXXFLAGS) -O0 -c -o $@ $<
RBT_OBJS = ring_bind_test.o ../init/util/ring_log.o ../init/util/printk.o ../utils/kcirclebufflogMgr_v2.o ../utils/vprintkv2.o
ring_bind_test: $(RBT_OBJS)
	$(CXX) -o $@ $(RBT_OBJS) $(LDFLAGS)

# init_asset_registry_test — init 资产树 CRUD 测试（host，g++）
# 依赖 strcmp 系列在测试 TU 内以 host 桩实现（对齐 wheels.asm 语义）
../init/init_asset_registry.o: ../init/init_asset_registry.cpp
	$(CXX) $(CXXFLAGS) -O0 -c -o $@ $<
init_asset_registry_test.o: init_asset_registry_test.cpp
	$(CXX) $(CXXFLAGS) -O0 -c -o $@ $<
IAR_OBJS = init_asset_registry_test.o ../init/init_asset_registry.o
init_asset_registry_test: $(IAR_OBJS)
	$(CXX) -o $@ $(IAR_OBJS) $(LDFLAGS)

clean:
	rm -f BCB_test BCB_foundation_test BCB_juvenile_test benchmark_triple test_kpoolmemmgr.x
	rm -f init_bcb_juvenile_test
	rm -f init_asset_registry_test
	rm -f BCB_test.o BCB_foundation_test.o BCB_juvenile_test.o benchmark_triple.o
	rm -f init_bcb_juvenile_test.o ../init/init_bcb_juvenile.o ../../user_utils/json_configs_prase.o
	rm -f init_asset_registry_test.o ../init/init_asset_registry.o
	rm -f gpt_volume_host_test
	rm -f ../memory/FreePagesAllocator_BCB.o ../memory/mixed_bitmap.o
	rm -f ../memory/kpoolmemmgr_HCBv3.o ../memory/kpoolmemmgr.o
	rm -f ../os_error_definitions.o ../utils/lock.o ../utils/bitmap.o
	rm -f ../utils/util.o ../utils/BuddyControlBlock_foundation.o
	rm -f bsp_kout_stub.o panic_stub.o
	rm -f test_kpoolmemmgr/test_main.o
	rm -f printk_ring_test printk_ring_test.o ../utils/printk.o
	rm -f vprintkv2_test vprintkv2_test.o vprintkv2_test.out.txt ../utils/vprintkv2.o
	rm -f exec_log_slice_test exec_log_slice_test.o ../utils/exec_log_slice.o
	rm -f ring_v2_test ring_v2_test.o ring_v2_test.out.txt ../utils/kcirclebufflogMgr_v2.o
	rm -f kshell_v2_framework_test kshell_v2_framework_test.o ../utils/kshell_v2.o
	rm -f init_printk_test init_printk_test.o init_printk_test.out.txt init_printk_ring.bin ../init/util/printk.o
	rm -f ring_bind_test ring_bind_test.o ../init/util/ring_log.o
	rm -f init_mem_pipeline_test init_mem_pipeline_test.o ../init/pages_alloc.o
	rm -f ../init/page_allocator_v2.o ../init/occupied_property_table.o
	rm -f text_cfg_test text_cfg_test.o ../utils/text_cfg.o text_cfg_test_asan
	rm -f kblk_block_device_test kblk_block_device_test.o kblk_block_device_test_b.o
	rm -f wheels_host_test wheels_host_test.o wheels_host_asm.o wheels_bench_primitive.o
	rm -f wheels_bench_variants_o0.o wheels_bench_variants_o2.o wheels_bench_variants_o2b.o

# shell_screen_host_test — ShellScreen 用户态验收（RawFB_t 直渲 → PPM → PNG）
# 依赖：真源 ../utils/shell_screen.cpp + primitive_gop.cpp；shims/ 掩盖内核重量级头；
#       ss_gop_stubs.cpp 补 ksetmem_*；assets/ 由 font_packer.py 生成。
SS_FLAGS = -g -O2 -pthread -Ishims -I../include -I/usr/include/efi \
           -Wno-return-type -Wno-multichar -Wno-unused-parameter -Wno-unused-variable
assets/unifont_plane0.bin:
	python3 font_packer.py -o assets
shell_screen_host_test.o: shell_screen_host_test.cpp assets/unifont_plane0.bin
	$(CXX) $(SS_FLAGS) -O0 -c -o $@ $<
../utils/shell_screen.o: ../utils/shell_screen.cpp
	$(CXX) $(SS_FLAGS) -c -o $@ $<
ss_primitive_gop.o: ../arch/x86_64/core_hardwares/x86_arch/primitive_gop.cpp
	$(CXX) $(SS_FLAGS) -c -o $@ $<
ss_gop_stubs.o: ss_gop_stubs.cpp
	$(CXX) $(SS_FLAGS) -c -o $@ $<
SS_OBJS = shell_screen_host_test.o ../utils/shell_screen.o ss_primitive_gop.o ss_gop_stubs.o
shell_screen_host_test: $(SS_OBJS)
	$(CXX) -o $@ $(SS_OBJS) $(LDFLAGS)

# ────────────────────────────────────────────────────────────────
# init_mem_pipeline_test — phase 2 内存管线宿主单测 + 集成测试
#   被测（全链真实 .cpp，不做替身）：
#     ../init/occupied_property_table.cpp   占用声明单
#     ../init/pages_alloc.cpp               basic_allocator
#     ../init/page_allocator_v2.cpp         mem_map 物化 / explore / pages_set
#   物理内存伪造：测试在 main 最前面 MAP_FIXED 保留 [64KB,64MB) 窗口
#     （模块把 phyaddr_t 当指针用，地址不能平移；只有 mem_map 缓冲被真正写入）
#   init 映像符号：--defsym 钉在 32MB。PIE 会给绝对符号加装载基址，故必须
#     -no-pie；再用 -Ttext-segment 把可执行文件挪到 256MB 避开伪造窗口。
#     详见 init_mem_pipeline_test.cpp 头注释。
# ────────────────────────────────────────────────────────────────
IMP_FLAGS   = $(CXXFLAGS) -std=c++23 -fno-pie -include new
IMP_DEFSYMS = -Wl,--defsym=__init_text_start=0x2000000 -Wl,--defsym=__init_heap_end=0x2200000
IMP_LDFLAGS = -no-pie -Wl,-Ttext-segment=0x10000000 $(IMP_DEFSYMS)

init_mem_pipeline_test.o: init_mem_pipeline_test.cpp
	$(CXX) $(IMP_FLAGS) -O0 -c -o $@ $<
../init/pages_alloc.o: ../init/pages_alloc.cpp
	$(CXX) $(IMP_FLAGS) -O0 -c -o $@ $<
../init/page_allocator_v2.o: ../init/page_allocator_v2.cpp
	$(CXX) $(IMP_FLAGS) -O0 -c -o $@ $<
../init/occupied_property_table.o: ../init/occupied_property_table.cpp
	$(CXX) $(IMP_FLAGS) -O0 -c -o $@ $<

IMP_OBJS = init_mem_pipeline_test.o ../init/pages_alloc.o ../init/page_allocator_v2.o \
           ../init/occupied_property_table.o ../utils/os_utils_portable_min.o \
           ../../user_utils/json_configs_prase.o
init_mem_pipeline_test: $(IMP_OBJS)
	$(CXX) -o $@ $(IMP_OBJS) $(LDFLAGS) $(IMP_LDFLAGS)

# 全场景一把跑（每条一个进程：page_allocator_v2 是纯静态单例，只能 init 一次）
run_init_mem_pipeline: init_mem_pipeline_test
	./init_mem_pipeline_test unit
	./init_mem_pipeline_test integ ../../test_set/mem.json
	./init_mem_pipeline_test integ ../../test_set/phy_instance_1.json
	./init_mem_pipeline_test integ ../../test_set/phy_instance_2.json
	./init_mem_pipeline_test neg_no_image ../../test_set/mem.json
	./init_mem_pipeline_test neg_no_nav ../../test_set/mem.json

# 跑一遍并导出 PNG（供人/AI 多模态验收）
ss_show: shell_screen_host_test
	./shell_screen_host_test ./assets
	magick shell_screen_host_test.ppm shell_screen_host_test.png

.PHONY: clean ss_show run_init_mem_pipeline

# panic_pmem_test — panic 页框级 MM（合成 mem_map，无内核依赖）
../panic/%.o: ../panic/%.cpp
	$(CXX) $(CXXFLAGS) -c -o $@ $<
panic_pmem_test: panic_pmem_test.o ../panic/panic_pmem.o
	$(CXX) -o $@ panic_pmem_test.o ../panic/panic_pmem.o $(LDFLAGS)

# gpt_volume_host_test — 512e/4Kn GPT + partition_device + 整盘→GPT 认卷
#   被测：core_hardwares/gpt.cpp、core_hardwares/partition_device.cpp、
#         ravenfs/rfs_volume.cpp（全部是 init.elf / panic.elf 共用源）
GPT_VOL_SRCS = ../init/core_hardwares/gpt.cpp \
               ../init/core_hardwares/partition_device.cpp \
               ../init/ravenfs/rfs_volume.cpp \
               ../utils/crc32.cpp ../utils/uuid.cpp
gpt_volume_host_test: gpt_volume_host_test.cpp $(GPT_VOL_SRCS)
	$(CXX) $(CXXFLAGS) -std=c++23 -o $@ $^ $(LDFLAGS)

run_gpt_volume: gpt_volume_host_test
	./gpt_volume_host_test

.PHONY: run_gpt_volume

# e1000e_pch_classify_test — I219/PCH 家族判定 + 契约常量（宿主，无内核依赖）
E1000E_PCH_FLAGS = $(CXXFLAGS) -std=c++23 -Wno-unused-parameter
E1000E_PCH_SRCS  = ../init/core_hardwares/e1000e_controller.cpp \
                   ../init/core_hardwares/e1000e_pch_bringup.cpp
e1000e_pch_classify_test: e1000e_pch_classify_test.cpp $(E1000E_PCH_SRCS)
	$(CXX) $(E1000E_PCH_FLAGS) -o $@ $^ $(LDFLAGS)

run_e1000e_pch_classify: e1000e_pch_classify_test
	./e1000e_pch_classify_test

.PHONY: run_e1000e_pch_classify

# ────────────────────────────────────────────────────────────────
# pcie_type0_bars_test — type-0 BAR 版面探测（宿主，假 ECAM 设备模型）
#   被测：../arch/x86_64/core_hardwares/PCIe/pcie_type0_bars.cpp
#   与 kernel.elf 同一份源；通过 detail::probe_with_ops 注入假配置空间。
#   覆盖：I/O、32 位、64 位（含高半槽）、未实现、未分配、非 type-0、
#         Command 恢复失败、稀疏 mask、>16 MiB。
# ────────────────────────────────────────────────────────────────
PTB_SRCS = ../arch/x86_64/core_hardwares/PCIe/pcie_type0_bars.cpp
pcie_type0_bars_test: pcie_type0_bars_test.cpp $(PTB_SRCS)
	$(CXX) $(CXXFLAGS) -std=c++23 -o $@ $^ $(LDFLAGS)

run_pcie_type0_bars: pcie_type0_bars_test
	./pcie_type0_bars_test

.PHONY: run_pcie_type0_bars

# ────────────────────────────────────────────────────────────────
# r8169_msix_decode_test — MSI-X cap 解码（宿主，纯函数）
#   被测：../arch/x86_64/core_hardwares/r8169/kernel/r8169_msix_decode.cpp
#   与 kernel.elf 同一份源。需要 -DR8169_KERNEL_LAYER（该头有隔离守卫）。
#   可选参数：一个 `lspci -xxx` 风格的真机配置空间文件（真值在
#   real_mechain_test 仓，不在这里）。
# ────────────────────────────────────────────────────────────────
R8169_MSIX_SRCS = ../arch/x86_64/core_hardwares/r8169/kernel/r8169_msix_decode.cpp
r8169_msix_decode_test: r8169_msix_decode_test.cpp $(R8169_MSIX_SRCS)
	$(CXX) $(CXXFLAGS) -std=c++23 -DR8169_KERNEL_LAYER=1 -o $@ $^ $(LDFLAGS)

run_r8169_msix_decode: r8169_msix_decode_test
	./r8169_msix_decode_test

.PHONY: run_r8169_msix_decode

# ────────────────────────────────────────────────────────────────
# r8169_l2_codec_test — L2 纯解码（宿主，无内核依赖）
#   被测：../include/.../r8169/kernel/r8169_l2_codec.h（头内 inline）
#   需要 -DR8169_KERNEL_LAYER（该头有隔离守卫）。
# ────────────────────────────────────────────────────────────────
r8169_l2_codec_test: r8169_l2_codec_test.cpp
	$(CXX) $(CXXFLAGS) -std=c++23 -DR8169_KERNEL_LAYER=1 -o $@ $<

run_r8169_l2_codec: r8169_l2_codec_test
	./r8169_l2_codec_test

.PHONY: run_r8169_l2_codec

# ────────────────────────────────────────────────────────────────
# spdb_memdump_host — SpDB 流 04 发送引擎的宿主闭环（假接收端）
#   被测：../utils/spdb_memdump.cpp —— 与 kernel.elf 同一份源。
#   run_spdb_memdump       : 干净链路（镜像逐字节 + note 字节数对账）
#   run_spdb_memdump_drop  : 丢 seq=0 一次，验证重传与幂等写
#   run_spdb_memdump_storm : 丢 seq=16 八次，验证重传窗口不扩散
#   run_spdb_memdump_limit : limit 在段中间截断 + 丢最后一个短帧
#   run_spdb_memdump_stuck : 洞永远补不上，必须判死（ack_timeout）而不是活锁
#   run_spdb_memdump_neg   : 尺寸协商降级（提议 4000，接收端只能 1500）
#   run_spdb_memdump_refuse: 接收端拒绝尺寸（l2_payload=0）→ no_space
# ────────────────────────────────────────────────────────────────
SPDB_MD_SRCS = ../utils/spdb_memdump.cpp
spdb_memdump_host: spdb_memdump_host.cpp $(SPDB_MD_SRCS)
	$(CXX) $(CXXFLAGS) -std=c++23 -I ../include -o $@ $^

run_spdb_memdump: spdb_memdump_host
	./spdb_memdump_host

run_spdb_memdump_drop: spdb_memdump_host
	./spdb_memdump_host d

run_spdb_memdump_storm: spdb_memdump_host
	./spdb_memdump_host s

run_spdb_memdump_limit: spdb_memdump_host
	./spdb_memdump_host l

run_spdb_memdump_stuck: spdb_memdump_host
	./spdb_memdump_host x

run_spdb_memdump_neg: spdb_memdump_host
	./spdb_memdump_host n

run_spdb_memdump_refuse: spdb_memdump_host
	./spdb_memdump_host r

.PHONY: run_spdb_memdump run_spdb_memdump_drop run_spdb_memdump_storm run_spdb_memdump_limit run_spdb_memdump_stuck run_spdb_memdump_neg run_spdb_memdump_refuse

# ────────────────────────────────────────────────────────────────
# kpool_bitmap_test — kpool 位图"整段置位/清位"的宿主回归
#   被测：../memory/kpoolmemmgr_HCBv2.cpp（与 kernel.elf 同一份源，-DTEST_MODE）
#   历史：batch==64 时 (1ULL<<64) 是 UB，mask 归零，整字被静默跳过 →
#         180KB 的画板在位图里只剩首 2 位 + 尾 50 位 →
#         allocator 把活内存又发一次 → TX 等待队列节点被覆盖 → #GP。
#         复盘：Docs/Debug/BUG_kpool_bitmap_shift64_silent_skip.md
# ────────────────────────────────────────────────────────────────
KPOOL_BITMAP_SRCS = ../memory/kpoolmemmgr_HCBv2.cpp ../os_error_definitions.cpp
kpool_bitmap_test: kpool_bitmap_test.cpp $(KPOOL_BITMAP_SRCS)
	$(CXX) $(KPOOL_FLAGS) -ffunction-sections -fdata-sections \
	    -o $@ $^ -Wl,--gc-sections

run_kpool_bitmap: kpool_bitmap_test
	./kpool_bitmap_test

.PHONY: run_kpool_bitmap

# ────────────────────────────────────────────────────────────────
# text_cfg_test — 纯文本键值配置解析（宿主验收）
#   被测：../utils/text_cfg.cpp —— 与 init.elf / kernel.elf 同一份源。
#   语法：Docs/text_config_syntax_draft.md
#   run_text_cfg        : 常规验收
#   run_text_cfg_asan   : ASan+UBSan 版（随机变异输入查越界）
# ────────────────────────────────────────────────────────────────
TCF_FLAGS = $(CXXFLAGS) -std=c++23 -O1
../utils/text_cfg.o: ../utils/text_cfg.cpp ../include/util/text_cfg.h
	$(CXX) $(TCF_FLAGS) -c -o $@ $<
text_cfg_test.o: text_cfg_test.cpp ../include/util/text_cfg.h
	$(CXX) $(TCF_FLAGS) -c -o $@ $<
text_cfg_test: text_cfg_test.o ../utils/text_cfg.o
	$(CXX) -o $@ $^ $(LDFLAGS)

text_cfg_test_asan: text_cfg_test.cpp ../utils/text_cfg.cpp
	$(CXX) $(TCF_FLAGS) -g -fsanitize=address,undefined \
	       -fno-sanitize-recover=all -o $@ $^ $(LDFLAGS)

run_text_cfg: text_cfg_test
	./text_cfg_test

run_text_cfg_asan: text_cfg_test_asan
	./text_cfg_test_asan

.PHONY: run_text_cfg run_text_cfg_asan

# ────────────────────────────────────────────────────────────────
# ns_timer_test — 微观事件计时器（三端共用头 ../include/util/ns_timer.h）
#   假 counter 注入 tick 序列，不依赖真实 TSC，结果逐位可复现。
# ────────────────────────────────────────────────────────────────
NS_TIMER_FLAGS = $(CXXFLAGS) -std=c++23
ns_timer_test: ns_timer_test.cpp ../include/util/ns_timer.h
	$(CXX) $(NS_TIMER_FLAGS) -o $@ $< $(LDFLAGS)

run_ns_timer: ns_timer_test
	./ns_timer_test

.PHONY: run_ns_timer

# ────────────────────────────────────────────────────────────────
# kblk_block_device_test — 块层宿主单测（gendisk/bio/block_device 全链真实源）
#   被测：../block/*.cpp（通用块层，零驱动依赖，与 kernel.elf 同一份代码）
#   fake 驱动：kblk_fake_disk.h；单测自带 operator new/delete
#             （照 test_kpoolmemmgr/test_main.cpp，否则链接不过）
#   覆盖：分片数 / count==0 空操作 / flush 单片 / 首错保留 / fail-fast /
#         full 背压 / not_ready / 窗口三态 / bio 不可拷贝（静态断言）/
#         read 语法糖 / wait 自动 submit
# ────────────────────────────────────────────────────────────────
KBLK_SRCS = ../block/kblk_status.cpp ../block/kblk_bio.cpp \
            ../block/kblk_block_device.cpp ../block/kblk_gendisk_window.cpp \
            ../block/kblk_gendisk_split.cpp ../block/kblk_gendisk_pump.cpp
kblk_block_device_test: kblk_block_device_test.cpp kblk_block_device_test_b.cpp \
                        kblk_fake_disk.h $(KBLK_SRCS)
	$(CXX) $(CXXFLAGS) -std=c++23 -o $@ kblk_block_device_test.cpp \
	       kblk_block_device_test_b.cpp $(KBLK_SRCS) $(LDFLAGS)

run_kblk_block_device_test: kblk_block_device_test
	./kblk_block_device_test

.PHONY: run_kblk_block_device_test

# ────────────────────────────────────────────────────────────────
# wheels_host_test — wheels.asm 用户态正确性 + 性能对比
#   正确性：独立逐字节参考实现差分 + canary + DF 检查 + guard-page fork
#   性能：wheels-asm / 旧 asm 逐字节原语 / C -O0 / C -O2(no-builtin) /
#         C -O2(builtin，可能折叠成 mem* 调用) / glibc(dlsym)
#   注意：本测试在可执行文件里定义 mem*，宿主 libc 的调用会解析到
#         wheels.asm 的符号；glibc 坐标必须经 dlsym(RTLD_NEXT) 取。
# ────────────────────────────────────────────────────────────────
WHEELS_TEST_FLAGS = $(BASE_FLAGS) -std=c++23 -O2 -fno-builtin -fno-stack-protector \
                    -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0

wheels_host_test.o: wheels_host_test.cpp
	$(CXX) $(WHEELS_TEST_FLAGS) -c -o $@ $<

wheels_host_asm.o: ../arch/x86_64/wheels.asm
	nasm -f elf64 -g -F dwarf -o $@ $<

wheels_bench_primitive.o: wheels_bench_primitive.asm
	nasm -f elf64 -g -F dwarf -o $@ $<

wheels_bench_variants_o0.o: wheels_bench_variants.cpp
	$(CXX) $(WHEELS_TEST_FLAGS) -O0 -DVBENCH_SUFFIX=_o0 -c -o $@ $<

wheels_bench_variants_o2.o: wheels_bench_variants.cpp
	$(CXX) $(WHEELS_TEST_FLAGS) -O2 -DVBENCH_SUFFIX=_o2 -c -o $@ $<

# builtin 组故意不加 -fno-builtin：考察 GCC 把逐字节循环折叠成 mem* 调用后的性能
wheels_bench_variants_o2b.o: wheels_bench_variants.cpp
	$(CXX) $(BASE_FLAGS) -std=c++23 -O2 -fno-stack-protector \
	    -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0 \
	    -DVBENCH_SUFFIX=_o2b -c -o $@ $<

WHEELS_TEST_OBJS = wheels_host_test.o wheels_host_asm.o wheels_bench_primitive.o \
                   wheels_bench_variants_o0.o wheels_bench_variants_o2.o \
                   wheels_bench_variants_o2b.o

wheels_host_test: $(WHEELS_TEST_OBJS)
	$(CXX) -o $@ $(WHEELS_TEST_OBJS) -ldl

run_wheels_host_test: wheels_host_test
	./wheels_host_test

.PHONY: run_wheels_host_test
