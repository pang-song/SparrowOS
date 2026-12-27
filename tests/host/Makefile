CXX = g++
# 宿主测试的所有生成物统一落在 build/hosttests/ 下（仓库根 .gitignore 已忽略 /build/）。
HOST_BUILD_DIR ?= ../../build/hosttests
OBJ_DIR = $(HOST_BUILD_DIR)/obj
BIN_DIR = $(HOST_BUILD_DIR)/bin
HOST_OBJ_DIR = $(OBJ_DIR)/tests/host
SRC_OBJ_DIR = $(OBJ_DIR)/src
HOST_TOOLS_OBJ_DIR = $(OBJ_DIR)/host_tools
BASE_FLAGS = -g -O2 -pthread -I../../src/include -I/usr/include/efi -Wno-return-type -Wno-multichar -Wno-unused-parameter -Werror=class-memaccess
CXXFLAGS = $(BASE_FLAGS) -Wno-unused-variable
VMSTAT_OBJ = $(SRC_OBJ_DIR)/memory/vm_stat.o
LDFLAGS = -lpthread
VFS_PRIV_OBJS = $(SRC_OBJ_DIR)/vfs/private_file.o $(SRC_OBJ_DIR)/vfs/private_file_borrow.o \
                $(SRC_OBJ_DIR)/vfs/private_file_load.o $(SRC_OBJ_DIR)/vfs/private_file_cow.o \
                $(SRC_OBJ_DIR)/vfs/private_file_premap.o

$(HOST_OBJ_DIR)/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c -o $@ $<

$(SRC_OBJ_DIR)/memory/%.o: ../../src/memory/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c -o $@ $<

$(SRC_OBJ_DIR)/utils/%.o: ../../src/utils/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c -o $@ $<

$(SRC_OBJ_DIR)/console/%.o: ../../src/console/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c -o $@ $<

$(SRC_OBJ_DIR)/log/%.o: ../../src/log/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c -o $@ $<

$(SRC_OBJ_DIR)/kshell_v2/%.o: ../../src/kshell_v2/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c -o $@ $<

$(HOST_TOOLS_OBJ_DIR)/%.o: ../../host_tools/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c -o $@ $<

# BCB_16g_stress — 16 GiB / order-22 单 BCB 压测
#   一 BCB = 2^22 页；buddy_way 与 exact_pages 两族流量各占一半（调度表精确 50/50
#   后洗牌），水位 78%~82%、硬上限 86%，水位以上按随机顺序 alloc/free 循环。
#   每 250k op 交叉核对 free_bytes + btree_validation，影子页表逐页查重叠。
BCB16_OBJS = $(HOST_OBJ_DIR)/BCB_16g_stress.o $(HOST_OBJ_DIR)/BCB_16g_stress_stubs.o \
             $(SRC_OBJ_DIR)/memory/FreePagesAllocator_BCB.o $(SRC_OBJ_DIR)/memory/FreePagesAllocator_BCB_exact.o \
             $(SRC_OBJ_DIR)/memory/BCB_fnd_V5.o \
             $(SRC_OBJ_DIR)/utils/os_utils_portable_min.o
$(BIN_DIR)/BCB_16g_stress: CXXFLAGS += -std=c++23
$(BIN_DIR)/BCB_16g_stress: $(BCB16_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(BCB16_OBJS) $(LDFLAGS)

# BCB_fold_stress — fold_up_from_leaves 专项压测
#   穷举 N=0..11 的全部叶位图 + N=0..22 结构化 / 随机形状；每个用例用
#   独立 oracle 重算规范树并逐节点对账，再用 btree_validation 复核账本。
BCB_FOLD_OBJS = $(HOST_OBJ_DIR)/BCB_fold_stress.o $(SRC_OBJ_DIR)/memory/BCB_fnd_V5.o \
                $(SRC_OBJ_DIR)/utils/os_utils_portable_min.o
$(BIN_DIR)/BCB_fold_stress: CXXFLAGS += -std=c++23
$(BIN_DIR)/BCB_fold_stress: $(BCB_FOLD_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(BCB_FOLD_OBJS) $(LDFLAGS)

# BCB_ctor_stress — 构造期批量写叶子位图专项压测
#   N=6..14，图样覆盖全 free / 全脏 / 多档随机密度 / 成簇脏页 / 每字一脏 /
#   整字交错；每个图样构造 BCB 后逐页精确分配，验证「可分配页集合 == 账本
#   free 集合」且 free_bytes / btree_validation 同时成立。
BCB_CTOR_OBJS = $(HOST_OBJ_DIR)/BCB_ctor_stress.o $(HOST_OBJ_DIR)/BCB_16g_stress_stubs.o \
                $(SRC_OBJ_DIR)/memory/FreePagesAllocator_BCB.o $(SRC_OBJ_DIR)/memory/FreePagesAllocator_BCB_exact.o \
                $(SRC_OBJ_DIR)/memory/BCB_fnd_V5.o $(SRC_OBJ_DIR)/utils/os_utils_portable_min.o
$(BIN_DIR)/BCB_ctor_stress: CXXFLAGS += -std=c++23
$(BIN_DIR)/BCB_ctor_stress: $(BCB_CTOR_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(BCB_CTOR_OBJS) $(LDFLAGS)

# printk_ring_test — printk 宿主验收（ring-only 面层：kernel_ring 桩 + 真环）
$(HOST_OBJ_DIR)/printk_ring_test.o: printk_ring_test.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -O0 -c -o $@ $<
PRINTK_OBJS = $(HOST_OBJ_DIR)/printk_ring_test.o $(SRC_OBJ_DIR)/log/printk.o $(SRC_OBJ_DIR)/log/kcirclebufflogMgr_v2.o \
              $(SRC_OBJ_DIR)/log/vprintkv2.o $(SRC_OBJ_DIR)/utils/lock.o
$(BIN_DIR)/printk_ring_test: $(PRINTK_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(PRINTK_OBJS) $(LDFLAGS)

# vprintkv2_test — 核心格式化引擎用户态验收（puts 输出 + 栈缓冲）
# 只依赖 freestanding 核心，无需 lock.o
$(HOST_OBJ_DIR)/vprintkv2_test.o: vprintkv2_test.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -O0 -c -o $@ $<
VK2_OBJS = $(HOST_OBJ_DIR)/vprintkv2_test.o $(SRC_OBJ_DIR)/log/vprintkv2.o
$(BIN_DIR)/vprintkv2_test: $(VK2_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(VK2_OBJS) $(LDFLAGS)

# exec_log_slice_test — kshell_v2 业务日志切片发烟测试（链表 + vprintkv2）
# ../../src/log/exec_log_slice.o 走上面的 ../../src/log/%.o 模式规则（CXXFLAGS）
$(HOST_OBJ_DIR)/exec_log_slice_test.o: exec_log_slice_test.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -O0 -c -o $@ $<
ELS_OBJS = $(HOST_OBJ_DIR)/exec_log_slice_test.o $(SRC_OBJ_DIR)/log/exec_log_slice.o $(SRC_OBJ_DIR)/log/vprintkv2.o
$(BIN_DIR)/exec_log_slice_test: $(ELS_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(ELS_OBJS) $(LDFLAGS)

# ring_v2_test — DmesgRingBuffer_v2 宿主验收（共用资产）
$(HOST_OBJ_DIR)/ring_v2_test.o: ring_v2_test.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -O0 -c -o $@ $<
RINGV2_OBJS = $(HOST_OBJ_DIR)/ring_v2_test.o $(SRC_OBJ_DIR)/log/kcirclebufflogMgr_v2.o $(SRC_OBJ_DIR)/utils/lock.o
$(BIN_DIR)/ring_v2_test: $(RINGV2_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(RINGV2_OBJS) $(LDFLAGS)

# kshell_v2_framework_test — kshell_v2 宿主【框架集成测试】（mock 前端驱动 main_loop）
# 链接件：kshell_v2.o + exec_log_slice.o + kcirclebufflogMgr_v2.o + vprintkv2.o + lock.o
# 命令表登记桩 / now_ts_us / strcmp/strlen_in_kernel 由测试 TU 自提供（不链真实命令文件）
$(HOST_OBJ_DIR)/kshell_v2_framework_test.o: kshell_v2_framework_test.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -O0 -c -o $@ $<
KSV2W_OBJS = $(HOST_OBJ_DIR)/kshell_v2_framework_test.o $(SRC_OBJ_DIR)/kshell_v2/kshell_v2.o $(SRC_OBJ_DIR)/log/exec_log_slice.o \
             $(SRC_OBJ_DIR)/log/kcirclebufflogMgr_v2.o $(SRC_OBJ_DIR)/log/vprintkv2.o $(SRC_OBJ_DIR)/utils/lock.o
$(BIN_DIR)/kshell_v2_framework_test: $(KSV2W_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(KSV2W_OBJS) $(LDFLAGS)

# init_printk_test — init_printk 宿主验收（mmap 文件当 ring buffer + 自实现 now_ts_us）
$(SRC_OBJ_DIR)/init/%.o: ../../src/init/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c -o $@ $<
$(HOST_OBJ_DIR)/init_printk_test.o: init_printk_test.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -O0 -c -o $@ $<
IPK_OBJS = $(HOST_OBJ_DIR)/init_printk_test.o $(SRC_OBJ_DIR)/init/util/printk.o $(SRC_OBJ_DIR)/log/kcirclebufflogMgr_v2.o $(SRC_OBJ_DIR)/log/vprintkv2.o $(SRC_OBJ_DIR)/utils/lock.o
$(BIN_DIR)/init_printk_test: $(IPK_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(IPK_OBJS) $(LDFLAGS)

# ring_bind_test — 复现 init.elf 真实路径 init_ring_bind + init_printk
$(HOST_OBJ_DIR)/ring_bind_test.o: ring_bind_test.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -O0 -c -o $@ $<
RBT_OBJS = $(HOST_OBJ_DIR)/ring_bind_test.o $(SRC_OBJ_DIR)/init/util/ring_log.o $(SRC_OBJ_DIR)/init/util/printk.o $(SRC_OBJ_DIR)/log/kcirclebufflogMgr_v2.o $(SRC_OBJ_DIR)/log/vprintkv2.o $(SRC_OBJ_DIR)/utils/lock.o
$(BIN_DIR)/ring_bind_test: $(RBT_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(RBT_OBJS) $(LDFLAGS)

# ────────────────────────────────────────────────────────────────
# ipi_send_host_test — WP9B-2 returnable_ipi_send slot 原子/超时清理回归
#   被测：../../src/arch/x86_64/Interrupts/x86_ipi_send.cpp（同源）
#   宿主桩覆盖 cmpxchg16b（可注入清槽失败）、x2apic IPI 发送、ktime 等。
# ────────────────────────────────────────────────────────────────
$(HOST_OBJ_DIR)/x86_ipi_send_host.o: ../../src/arch/x86_64/Interrupts/x86_ipi_send.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -std=c++23 -O1 -fno-exceptions -c -o $@ $<
$(HOST_OBJ_DIR)/ipi_send_host_test.o: ipi_send_host_test.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -std=c++23 -O1 -c -o $@ $<
$(BIN_DIR)/ipi_send_host_test: $(HOST_OBJ_DIR)/ipi_send_host_test.o $(HOST_OBJ_DIR)/x86_ipi_send_host.o
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(HOST_OBJ_DIR)/ipi_send_host_test.o $(HOST_OBJ_DIR)/x86_ipi_send_host.o $(LDFLAGS)
run_ipi_send_host: $(BIN_DIR)/ipi_send_host_test
	$(BIN_DIR)/ipi_send_host_test
.PHONY: run_ipi_send_host

# termination_report_host_test — WP 9B-O fault kill 诊断字段 / proc_report 回归
$(SRC_OBJ_DIR)/user/uproc.o: ../../src/user/uproc.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c -o $@ $<
$(SRC_OBJ_DIR)/user/proc_report.o: ../../src/user/proc_report.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c -o $@ $<
TERM_REPORT_OBJS = $(HOST_OBJ_DIR)/termination_report_host_test.o $(SRC_OBJ_DIR)/user/proc_report.o \
                   $(SRC_OBJ_DIR)/user/uproc.o $(SRC_OBJ_DIR)/log/exec_log_slice.o \
                   $(SRC_OBJ_DIR)/log/vprintkv2.o
$(HOST_OBJ_DIR)/termination_report_host_test.o: termination_report_host_test.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -O0 -c -o $@ $<
$(BIN_DIR)/termination_report_host_test: $(TERM_REPORT_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(TERM_REPORT_OBJS) $(LDFLAGS)
run_termination_report_host: $(BIN_DIR)/termination_report_host_test
	$(BIN_DIR)/termination_report_host_test
.PHONY: run_termination_report_host

clean:
	rm -rf $(HOST_BUILD_DIR)
	rm -f *.out.txt *.ppm *.png init_printk_ring.bin
	rm -f printk_ring*.bin printk_ring.txt printk_wrap.*

# shell_screen_host_test — ShellScreen 用户态验收（RawFB_t 直渲 → PPM → PNG）
# 依赖：真源 ../../src/console/shell_screen.cpp + primitive_gop.cpp；shims/ 掩盖内核重量级头；
#       ss_gop_stubs.cpp 补 ksetmem_*；assets/ 由 font_packer.py 生成。
SS_FLAGS = -g -O2 -pthread -Ishims -I../../src/include -I/usr/include/efi \
           -Wno-return-type -Wno-multichar -Wno-unused-parameter -Wno-unused-variable
../../src/console/assets/unifont_plane0.bin:
	python3 ../../src/console/assets/font_packer.py -o ../../src/console/assets
$(HOST_OBJ_DIR)/shell_screen_host_test.o: shell_screen_host_test.cpp ../../src/console/assets/unifont_plane0.bin
	@mkdir -p $(dir $@)
	$(CXX) $(SS_FLAGS) -O0 -c -o $@ $<
$(SRC_OBJ_DIR)/console/shell_screen.o: ../../src/console/shell_screen.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(SS_FLAGS) -c -o $@ $<
$(HOST_OBJ_DIR)/ss_primitive_gop.o: ../../src/arch/x86_64/core_hardwares/x86_arch/primitive_gop.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(SS_FLAGS) -c -o $@ $<
$(HOST_OBJ_DIR)/ss_gop_stubs.o: ss_gop_stubs.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(SS_FLAGS) -c -o $@ $<
SS_OBJS = $(HOST_OBJ_DIR)/shell_screen_host_test.o $(SRC_OBJ_DIR)/console/shell_screen.o $(HOST_OBJ_DIR)/ss_primitive_gop.o $(HOST_OBJ_DIR)/ss_gop_stubs.o
$(BIN_DIR)/shell_screen_host_test: $(SS_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(SS_OBJS) $(LDFLAGS)

# ────────────────────────────────────────────────────────────────
# init_mem_pipeline_test — phase 2 内存管线宿主单测 + 集成测试
#   被测（全链真实 .cpp，不做替身）：
#     ../../src/init/occupied_property_table.cpp   占用声明单
#     ../../src/init/pages_alloc.cpp               basic_allocator
#     ../../src/init/page_allocator_v2.cpp         mem_map 物化 / explore / pages_set
#   物理内存伪造：测试在 main 最前面 MAP_FIXED 保留 [64KB,64MB) 窗口
#     （模块把 phyaddr_t 当指针用，地址不能平移；只有 mem_map 缓冲被真正写入）
#   init 映像符号：--defsym 钉在 32MB。PIE 会给绝对符号加装载基址，故必须
#     -no-pie；再用 -Ttext-segment 把可执行文件挪到 256MB 避开伪造窗口。
#     详见 init_mem_pipeline_test.cpp 头注释。
# ────────────────────────────────────────────────────────────────
IMP_FLAGS   = $(CXXFLAGS) -std=c++23 -fno-pie -include new
IMP_DEFSYMS = -Wl,--defsym=__init_text_start=0x2000000 -Wl,--defsym=__init_heap_end=0x2200000
IMP_LDFLAGS = -no-pie -Wl,-Ttext-segment=0x10000000 $(IMP_DEFSYMS)

$(HOST_OBJ_DIR)/init_mem_pipeline_test.o: init_mem_pipeline_test.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(IMP_FLAGS) -O0 -c -o $@ $<
$(SRC_OBJ_DIR)/init/pages_alloc.o: ../../src/init/pages_alloc.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(IMP_FLAGS) -O0 -c -o $@ $<
$(SRC_OBJ_DIR)/init/page_allocator_v2.o: ../../src/init/page_allocator_v2.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(IMP_FLAGS) -O0 -c -o $@ $<
$(SRC_OBJ_DIR)/init/occupied_property_table.o: ../../src/init/occupied_property_table.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(IMP_FLAGS) -O0 -c -o $@ $<

IMP_OBJS = $(HOST_OBJ_DIR)/init_mem_pipeline_test.o $(SRC_OBJ_DIR)/init/pages_alloc.o $(SRC_OBJ_DIR)/init/page_allocator_v2.o \
           $(SRC_OBJ_DIR)/init/occupied_property_table.o $(SRC_OBJ_DIR)/utils/os_utils_portable_min.o \
           $(HOST_TOOLS_OBJ_DIR)/json_configs_parse.o
$(BIN_DIR)/init_mem_pipeline_test: $(IMP_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(IMP_OBJS) $(LDFLAGS) $(IMP_LDFLAGS)

# 单测入口（原 test_set/ 内存元数据采样已删除，integration 场景随之退役）
run_init_mem_pipeline: $(BIN_DIR)/init_mem_pipeline_test
	$(BIN_DIR)/init_mem_pipeline_test unit

# 跑一遍并导出 PNG（供人/AI 多模态验收）
ss_show: $(BIN_DIR)/shell_screen_host_test
	$(BIN_DIR)/shell_screen_host_test ../../src/console/assets
	magick shell_screen_host_test.ppm shell_screen_host_test.png

.PHONY: clean ss_show run_init_mem_pipeline

# panic_pmem_test — panic 页框级 MM（合成 mem_map，无内核依赖）
$(SRC_OBJ_DIR)/panic/%.o: ../../src/panic/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c -o $@ $<
$(BIN_DIR)/panic_pmem_test: $(HOST_OBJ_DIR)/panic_pmem_test.o $(SRC_OBJ_DIR)/panic/panic_pmem.o $(SRC_OBJ_DIR)/utils/crc32.o
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(HOST_OBJ_DIR)/panic_pmem_test.o $(SRC_OBJ_DIR)/panic/panic_pmem.o $(SRC_OBJ_DIR)/utils/crc32.o $(LDFLAGS)

# gpt_volume_host_test — 512e/4Kn GPT + partition_device + 整盘→GPT 认卷
#   被测：core_hardwares/gpt.cpp、core_hardwares/partition_device.cpp、
#         ravenfs/rfs_volume.cpp（全部是 init.elf / panic.elf 共用源）
GPT_VOL_FLAGS = $(CXXFLAGS) -std=c++23
GPT_VOL_OBJS = $(HOST_OBJ_DIR)/gpt_volume_host_test.o \
               $(SRC_OBJ_DIR)/init/core_hardwares/gpt.o \
               $(SRC_OBJ_DIR)/init/core_hardwares/partition_device.o \
               $(SRC_OBJ_DIR)/init/ravenfs/rfs_volume.o \
               $(SRC_OBJ_DIR)/utils/crc32.o $(SRC_OBJ_DIR)/utils/uuid.o
$(HOST_OBJ_DIR)/gpt_volume_host_test.o: gpt_volume_host_test.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(GPT_VOL_FLAGS) -c -o $@ $<
$(SRC_OBJ_DIR)/init/core_hardwares/gpt.o: ../../src/init/core_hardwares/gpt.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(GPT_VOL_FLAGS) -c -o $@ $<
$(SRC_OBJ_DIR)/init/core_hardwares/partition_device.o: ../../src/init/core_hardwares/partition_device.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(GPT_VOL_FLAGS) -c -o $@ $<
$(SRC_OBJ_DIR)/init/ravenfs/rfs_volume.o: ../../src/init/ravenfs/rfs_volume.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(GPT_VOL_FLAGS) -c -o $@ $<
$(SRC_OBJ_DIR)/utils/crc32.o: ../../src/utils/crc32.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(GPT_VOL_FLAGS) -c -o $@ $<
$(SRC_OBJ_DIR)/utils/uuid.o: ../../src/utils/uuid.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(GPT_VOL_FLAGS) -c -o $@ $<
$(BIN_DIR)/gpt_volume_host_test: $(GPT_VOL_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(GPT_VOL_OBJS) $(LDFLAGS)

run_gpt_volume: $(BIN_DIR)/gpt_volume_host_test
	$(BIN_DIR)/gpt_volume_host_test

.PHONY: run_gpt_volume

# ────────────────────────────────────────────────────────────────
# pcie_type0_bars_test — type-0 BAR 版面探测（宿主，假 ECAM 设备模型）
#   被测：../../src/arch/x86_64/core_hardwares/PCIe/pcie_type0_bars.cpp
#   与 kernel.elf 同一份源；通过 detail::probe_with_ops 注入假配置空间。
#   覆盖：I/O、32 位、64 位（含高半槽）、未实现、未分配、非 type-0、
#         Command 恢复失败、稀疏 mask、>16 MiB。
# ────────────────────────────────────────────────────────────────
PTB_FLAGS = $(CXXFLAGS) -std=c++23
PTB_OBJS = $(HOST_OBJ_DIR)/pcie_type0_bars_test.o \
           $(SRC_OBJ_DIR)/arch/x86_64/core_hardwares/PCIe/pcie_type0_bars.o
$(HOST_OBJ_DIR)/pcie_type0_bars_test.o: pcie_type0_bars_test.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(PTB_FLAGS) -c -o $@ $<
$(SRC_OBJ_DIR)/arch/x86_64/core_hardwares/PCIe/pcie_type0_bars.o: ../../src/arch/x86_64/core_hardwares/PCIe/pcie_type0_bars.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(PTB_FLAGS) -c -o $@ $<
$(BIN_DIR)/pcie_type0_bars_test: $(PTB_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(PTB_OBJS) $(LDFLAGS)

run_pcie_type0_bars: $(BIN_DIR)/pcie_type0_bars_test
	$(BIN_DIR)/pcie_type0_bars_test

.PHONY: run_pcie_type0_bars


# ────────────────────────────────────────────────────────────────
# text_cfg_test — 纯文本键值配置解析（宿主验收）
#   被测：../../src/boot_cfg_parser/text_cfg.cpp —— 与 init.elf / kernel.elf 同一份源。
#   语法：Docs/text_config_syntax_draft.md
#   run_text_cfg        : 常规验收
#   run_text_cfg_asan   : ASan+UBSan 版（随机变异输入查越界）
# ────────────────────────────────────────────────────────────────
TCF_FLAGS = $(CXXFLAGS) -std=c++23 -O1
$(SRC_OBJ_DIR)/boot_cfg_parser/text_cfg.o: ../../src/boot_cfg_parser/text_cfg.cpp ../../src/include/util/text_cfg.h
	@mkdir -p $(dir $@)
	$(CXX) $(TCF_FLAGS) -c -o $@ $<
$(HOST_OBJ_DIR)/text_cfg_test.o: text_cfg_test.cpp ../../src/include/util/text_cfg.h
	@mkdir -p $(dir $@)
	$(CXX) $(TCF_FLAGS) -c -o $@ $<
$(BIN_DIR)/text_cfg_test: $(HOST_OBJ_DIR)/text_cfg_test.o $(SRC_OBJ_DIR)/boot_cfg_parser/text_cfg.o
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $^ $(LDFLAGS)

TCF_ASAN_FLAGS = $(TCF_FLAGS) -g -fsanitize=address,undefined -fno-sanitize-recover=all
TCF_ASAN_OBJS = $(HOST_OBJ_DIR)/text_cfg_test_asan.o \
                $(SRC_OBJ_DIR)/boot_cfg_parser/text_cfg_asan.o
$(HOST_OBJ_DIR)/text_cfg_test_asan.o: text_cfg_test.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(TCF_ASAN_FLAGS) -c -o $@ $<
$(SRC_OBJ_DIR)/boot_cfg_parser/text_cfg_asan.o: ../../src/boot_cfg_parser/text_cfg.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(TCF_ASAN_FLAGS) -c -o $@ $<
$(BIN_DIR)/text_cfg_test_asan: $(TCF_ASAN_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) $(TCF_ASAN_FLAGS) -o $@ $(TCF_ASAN_OBJS) $(LDFLAGS)

run_text_cfg: $(BIN_DIR)/text_cfg_test
	$(BIN_DIR)/text_cfg_test

run_text_cfg_asan: $(BIN_DIR)/text_cfg_test_asan
	$(BIN_DIR)/text_cfg_test_asan

.PHONY: run_text_cfg run_text_cfg_asan

# ────────────────────────────────────────────────────────────────
# abi_layout_test — VFS UABI 布局 / 常量宿主验收（0.2.0 冻结）
#   被测：../../src/include/abi/usercall_abi.h —— 内核与用户空间唯一的契约头。
#   头里 static_assert 管编译期；本测试在运行时把大小/偏移/常量再打印复核，
#   并检 rax 编码往返。纯头文件测试，不链任何内核目标代码。
# ────────────────────────────────────────────────────────────────
ABI_LAYOUT_FLAGS = $(CXXFLAGS) -std=c++23 -O1
$(HOST_OBJ_DIR)/abi_layout_test.o: abi_layout_test.cpp ../../src/include/abi/usercall_abi.h
	@mkdir -p $(dir $@)
	$(CXX) $(ABI_LAYOUT_FLAGS) -c -o $@ $<
$(BIN_DIR)/abi_layout_test: $(HOST_OBJ_DIR)/abi_layout_test.o
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(HOST_OBJ_DIR)/abi_layout_test.o

run_abi_layout: $(BIN_DIR)/abi_layout_test
	$(BIN_DIR)/abi_layout_test

.PHONY: run_abi_layout

# ────────────────────────────────────────────────────────────────
# cpu_mask_util_test — 创建期 CPU 掩码 / kshell 参数语法纯头验收
#   被测：../../src/include/user/cpu_mask.h、../../src/include/user/cmd_arg_util.h
#   纯头文件测试，不链任何内核目标代码。
# ────────────────────────────────────────────────────────────────
CPU_MASK_FLAGS = $(CXXFLAGS) -std=c++23 -O1
$(HOST_OBJ_DIR)/cpu_mask_util_test.o: cpu_mask_util_test.cpp ../../src/include/user/cpu_mask.h ../../src/include/user/cmd_arg_util.h
	@mkdir -p $(dir $@)
	$(CXX) $(CPU_MASK_FLAGS) -c -o $@ $<
$(BIN_DIR)/cpu_mask_util_test: $(HOST_OBJ_DIR)/cpu_mask_util_test.o
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(HOST_OBJ_DIR)/cpu_mask_util_test.o

run_cpu_mask_util: $(BIN_DIR)/cpu_mask_util_test
	$(BIN_DIR)/cpu_mask_util_test

.PHONY: run_cpu_mask_util

# ────────────────────────────────────────────────────────────────
# vfs_host_test — VFS 对象骨架 + 全局 dcache / inode_hash 宿主验收
#   被测：../../src/vfs/{object,dcache,inode_hash}.cpp + ../../src/include/vfs/*.h
#         —— 与 kernel.elf 同一份源。
#   覆盖：inode 宿主偏移 / inode 销毁条件 / dentry 名字+父引用 / file 引用；
#         dcache 桶查找（正项/负项/跨 sb）/ d_drop / dput 归零进 LRU /
#         drain_sb 收尾；inode_hash 增删查与 drain_sb；
#         M1-3：view 初值/refcount、根挂载、umount 释放顺序、path 计数。
#   ../../src/utils/lock.o 提供 spinlock_cpp_t::lock/unlock（dcache/d_lock 要用）。
# ────────────────────────────────────────────────────────────────
VFS_OBJS = $(HOST_OBJ_DIR)/vfs_host_test.o $(HOST_OBJ_DIR)/host_inode_stubs.o $(HOST_OBJ_DIR)/panic_stub.o \
           $(SRC_OBJ_DIR)/vfs/object.o $(SRC_OBJ_DIR)/vfs/inode_host.o $(SRC_OBJ_DIR)/vfs/inode_read.o \
           $(VFS_PRIV_OBJS) \
           $(SRC_OBJ_DIR)/vfs/dcache.o $(SRC_OBJ_DIR)/vfs/inode_hash.o \
           $(SRC_OBJ_DIR)/vfs/view.o $(SRC_OBJ_DIR)/vfs/mount.o $(SRC_OBJ_DIR)/vfs/namei.o $(SRC_OBJ_DIR)/vfs/fd_table.o \
           $(SRC_OBJ_DIR)/vfs/namespace.o $(SRC_OBJ_DIR)/vfs/readdir.o $(SRC_OBJ_DIR)/ummu/ummu.o $(SRC_OBJ_DIR)/ummu/chunk_release.o $(SRC_OBJ_DIR)/utils/lock.o $(VMSTAT_OBJ)

# 头文件依赖用 wildcard：改 super_ops 之类的结构宽度时，旧 .o 必须重编
# （2026-12-13 踩过：只依赖 vfs.h 时 object.o 变宽而 vfs_host_test.o 不重编，
#  旧对象按老布局读函数指针，跑出 segfault）。
VFS_HDRS   = $(wildcard ../../src/include/vfs/*.h)
TMPFS_HDRS = $(wildcard ../../src/include/fs/tmpfs/*.h)
UMMU_HDRS  = $(wildcard ../../src/include/ummu/*.h) ../../src/include/memory/AddresSpace.h

$(SRC_OBJ_DIR)/vfs/%.o: ../../src/vfs/%.cpp $(VFS_HDRS) ../../src/vfs/private_file_internal.h
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -std=c++23 -O1 -c -o $@ $<

$(SRC_OBJ_DIR)/ummu/%.o: ../../src/ummu/%.cpp $(UMMU_HDRS) $(VFS_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -std=c++23 -O1 -c -o $@ $<

$(HOST_OBJ_DIR)/vfs_host_test.o: vfs_host_test.cpp $(VFS_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -std=c++23 -O1 -c -o $@ $<

$(BIN_DIR)/vfs_host_test: $(VFS_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(VFS_OBJS) $(LDFLAGS)

run_vfs_host: $(BIN_DIR)/vfs_host_test
	$(BIN_DIR)/vfs_host_test

.PHONY: run_vfs_host

# ────────────────────────────────────────────────────────────────
# tmpfs_host_test — tmpfs（0.2.0 / M2-1）宿主验收
#   被测：../../src/fs/tmpfs/{super,inode,dir}.cpp + ../../src/include/fs/tmpfs/*.h
#         + ../../src/vfs/{object,dcache,inode_hash,view,mount}.cpp（同一份源码）。
#   覆盖：显式 mount 参数（EINVAL 三连）/ 根挂载 / 根 inode（DIR|0755, nlink=2）
#         / 目录真相（d_off 从 3 起、by_off 顺序、i_size=条目数）/
#         find / EEXIST / ENAMETOOLONG / del 计数回落 / umount 后两表归零。
#   ../../src/utils/lock.o 提供 spinlock_cpp_t::lock/unlock（i_lock / dcache 要用）。
# ────────────────────────────────────────────────────────────────
TMPFS_OBJS = $(HOST_OBJ_DIR)/tmpfs_host_test.o $(HOST_OBJ_DIR)/host_inode_stubs.o $(HOST_OBJ_DIR)/panic_stub.o $(SRC_OBJ_DIR)/fs/tmpfs/super.o $(SRC_OBJ_DIR)/fs/tmpfs/inode.o \
             $(SRC_OBJ_DIR)/fs/tmpfs/dir.o $(SRC_OBJ_DIR)/fs/tmpfs/namei.o $(SRC_OBJ_DIR)/fs/tmpfs/symlink.o \
             $(SRC_OBJ_DIR)/fs/tmpfs/pages.o \
             $(SRC_OBJ_DIR)/vfs/object.o $(SRC_OBJ_DIR)/vfs/inode_host.o $(SRC_OBJ_DIR)/vfs/inode_read.o \
             $(VFS_PRIV_OBJS) \
             $(SRC_OBJ_DIR)/vfs/dcache.o $(SRC_OBJ_DIR)/vfs/namei.o $(SRC_OBJ_DIR)/vfs/open.o \
             $(SRC_OBJ_DIR)/vfs/namespace.o $(SRC_OBJ_DIR)/vfs/inode_hash.o $(SRC_OBJ_DIR)/vfs/view.o $(SRC_OBJ_DIR)/vfs/mount.o \
             $(SRC_OBJ_DIR)/vfs/readdir.o $(SRC_OBJ_DIR)/vfs/cwd.o $(SRC_OBJ_DIR)/ummu/ummu.o $(SRC_OBJ_DIR)/ummu/chunk_release.o $(SRC_OBJ_DIR)/utils/lock.o $(VMSTAT_OBJ)

# 宿主共用桩依赖（H-2 inode host 接线 + 0.2.2 假 AddressSpace）
$(HOST_OBJ_DIR)/host_inode_stubs.o: host_inode_stubs.cpp $(VFS_HDRS) $(UMMU_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -std=c++23 -O1 -c -o $@ $<

$(SRC_OBJ_DIR)/fs/tmpfs/%.o: ../../src/fs/tmpfs/%.cpp $(TMPFS_HDRS) $(VFS_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -std=c++23 -O1 -c -o $@ $<

$(HOST_OBJ_DIR)/tmpfs_host_test.o: tmpfs_host_test.cpp $(TMPFS_HDRS) $(VFS_HDRS) $(UMMU_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -std=c++23 -O1 -c -o $@ $<

$(BIN_DIR)/tmpfs_host_test: $(TMPFS_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(TMPFS_OBJS)

run_tmpfs_host: $(BIN_DIR)/tmpfs_host_test
	$(BIN_DIR)/tmpfs_host_test

.PHONY: run_tmpfs_host

# ────────────────────────────────────────────────────────────────
# premap_resident_host_test — S1 MAP_SHARED 提前映射宿主验收
#   覆盖 inode/private lookup_resident（仅 RESIDENT + pin）、
#   ummu_host_scan_resident（cursor/cap/跳过 BORROWED 非驻留）、
#   vfs_inode_premap_resident + 假 AS（按 binding/i_size 裁剪、map_count、
#   单块失败跳过、pin 配对、免分配/免读盘）。
# ────────────────────────────────────────────────────────────────
PREMARK_OBJS = $(HOST_OBJ_DIR)/premap_resident_host_test.o $(HOST_OBJ_DIR)/host_inode_stubs.o $(HOST_OBJ_DIR)/panic_stub.o \
               $(SRC_OBJ_DIR)/vfs/object.o $(SRC_OBJ_DIR)/vfs/inode_host.o $(SRC_OBJ_DIR)/vfs/inode_read.o \
               $(VFS_PRIV_OBJS) $(SRC_OBJ_DIR)/vfs/dcache.o $(SRC_OBJ_DIR)/vfs/inode_hash.o \
               $(SRC_OBJ_DIR)/ummu/ummu.o $(SRC_OBJ_DIR)/ummu/chunk_release.o $(SRC_OBJ_DIR)/utils/lock.o $(VMSTAT_OBJ)

$(HOST_OBJ_DIR)/premap_resident_host_test.o: premap_resident_host_test.cpp $(VFS_HDRS) $(UMMU_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -std=c++23 -O1 -c -o $@ $<

$(BIN_DIR)/premap_resident_host_test: $(PREMARK_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(PREMARK_OBJS)

run_premap_resident_host: $(BIN_DIR)/premap_resident_host_test
	$(BIN_DIR)/premap_resident_host_test

.PHONY: run_premap_resident_host

# ────────────────────────────────────────────────────────────────
# inode_lifecycle_host_test — 0.2.3 阶段 9C-IV：inode 生命周期根治回归
#   覆盖：host.refcount 指针绑定与统一计数（inode/pure/private）、
#   vfs_inode_try_get 遇 I_FREEING 拒绝与 inode_hash_find 不复活、
#   并发最后归零单次 destroy_inode、ummu_bind 先 ref 后 range_ok 与回滚、
#   private_file_release dispose 失败 fail-fast panic。
# ────────────────────────────────────────────────────────────────
INODE_LIFECYCLE_OBJS = $(HOST_OBJ_DIR)/inode_lifecycle_host_test.o $(HOST_OBJ_DIR)/host_inode_stubs.o $(HOST_OBJ_DIR)/panic_stub.o \
                       $(SRC_OBJ_DIR)/vfs/object.o $(SRC_OBJ_DIR)/vfs/inode_host.o $(SRC_OBJ_DIR)/vfs/inode_read.o \
                       $(VFS_PRIV_OBJS) $(SRC_OBJ_DIR)/vfs/dcache.o $(SRC_OBJ_DIR)/vfs/inode_hash.o \
                       $(SRC_OBJ_DIR)/ummu/ummu.o $(SRC_OBJ_DIR)/ummu/chunk_release.o \
                       $(SRC_OBJ_DIR)/utils/lock.o $(VMSTAT_OBJ)

$(HOST_OBJ_DIR)/inode_lifecycle_host_test.o: inode_lifecycle_host_test.cpp $(VFS_HDRS) $(UMMU_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -std=c++23 -O1 -c -o $@ $<

$(BIN_DIR)/inode_lifecycle_host_test: $(INODE_LIFECYCLE_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(INODE_LIFECYCLE_OBJS) $(LDFLAGS)

run_inode_lifecycle_host: $(BIN_DIR)/inode_lifecycle_host_test
	$(BIN_DIR)/inode_lifecycle_host_test

.PHONY: run_inode_lifecycle_host

# ────────────────────────────────────────────────────────────────
# writable_map_hook_host_test — 0.2.2.5 S1 note_writable_map 公共出口验收
#   覆盖 ummu_chunk_map 可写映射通知（显式 off / chunk pin 保护）、只读不通知、
#   旧 ops 无回调零行为变化；scan_clear_pte_dirty 由 kernel.elf 编译覆盖。
# ────────────────────────────────────────────────────────────────
WMH_OBJS = $(HOST_OBJ_DIR)/writable_map_hook_host_test.o $(HOST_OBJ_DIR)/host_inode_stubs.o \
           $(SRC_OBJ_DIR)/ummu/ummu.o $(SRC_OBJ_DIR)/ummu/chunk_release.o $(SRC_OBJ_DIR)/utils/lock.o $(VMSTAT_OBJ)

$(HOST_OBJ_DIR)/writable_map_hook_host_test.o: writable_map_hook_host_test.cpp $(UMMU_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -std=c++23 -O1 -c -o $@ $<

$(BIN_DIR)/writable_map_hook_host_test: $(WMH_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(WMH_OBJS)

run_writable_map_hook_host: $(BIN_DIR)/writable_map_hook_host_test
	$(BIN_DIR)/writable_map_hook_host_test

.PHONY: run_writable_map_hook_host

# ────────────────────────────────────────────────────────────────
# swap_meta_host_test — 0.2.3 阶段 2 元数据/接口/等待探针/A-D 收割编排
#   覆盖 content_tree 新字段（reclaim_policy/page_seq/page_wait/clock_cursor_off）、
#   content_host_ops::mem_wiring 槽 + 结果结构、content_host_t::page_state、
#   chunk 状态不变量/kAccessed helpers、page_wait 谓词+入队同临界区与
#   content_page_wake_all 时序（bq stub）、fake-AS ummu_harvest_pte_ad 编排
#   （offset 换算/cursor 批次/大页错误归并/零堆分配）。
# ────────────────────────────────────────────────────────────────
SWAP_META_OBJS = $(HOST_OBJ_DIR)/swap_meta_host_test.o $(HOST_OBJ_DIR)/host_inode_stubs.o \
                 $(SRC_OBJ_DIR)/ummu/ummu.o $(SRC_OBJ_DIR)/ummu/chunk_release.o $(SRC_OBJ_DIR)/utils/lock.o $(VMSTAT_OBJ)

$(HOST_OBJ_DIR)/swap_meta_host_test.o: swap_meta_host_test.cpp $(VFS_HDRS) $(UMMU_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -std=c++23 -O1 -c -o $@ $<

$(BIN_DIR)/swap_meta_host_test: $(SWAP_META_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(SWAP_META_OBJS) $(LDFLAGS)

run_swap_meta_host: $(BIN_DIR)/swap_meta_host_test
	$(BIN_DIR)/swap_meta_host_test

.PHONY: run_swap_meta_host

# ────────────────────────────────────────────────────────────────
# swap_core_host_test — 0.2.3 阶段 3 L0：swap 引擎纯逻辑/分配器/区间树
#   被测：swap_internal.h（编码/头/interval 校验排序映射/预分段/槽分配护栏）、
#   BCB_fnd_V5.cpp、gendisk 区间登记树 kblk_gendisk_windows.cpp、chunk 编码。
# ────────────────────────────────────────────────────────────────
SWAP_KBLK_OBJS = $(SRC_OBJ_DIR)/block/kblk_status.o $(SRC_OBJ_DIR)/block/kblk_bio.o \
                 $(SRC_OBJ_DIR)/block/kblk_block_device.o $(SRC_OBJ_DIR)/block/kblk_gendisk_window.o \
                 $(SRC_OBJ_DIR)/block/kblk_gendisk_windows.o $(SRC_OBJ_DIR)/block/kblk_gendisk_split.o \
                 $(SRC_OBJ_DIR)/block/kblk_gendisk_pump.o

SWAP_CORE_OBJS = $(HOST_OBJ_DIR)/swap_core_host_test.o $(HOST_OBJ_DIR)/host_inode_stubs.o $(SRC_OBJ_DIR)/memory/BCB_fnd_V5.o \
                 $(SWAP_KBLK_OBJS) $(SRC_OBJ_DIR)/utils/lock.o \
                 $(SRC_OBJ_DIR)/utils/os_utils_portable_min.o $(VMSTAT_OBJ)

$(HOST_OBJ_DIR)/swap_core_host_test.o: swap_core_host_test.cpp $(VFS_HDRS) $(UMMU_HDRS) kblk_fake_disk.h \
                       ../../src/block/kblk_gendisk_windows.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -std=c++23 -O1 -c -o $@ $<

$(BIN_DIR)/swap_core_host_test: $(SWAP_CORE_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(SWAP_CORE_OBJS) $(LDFLAGS)

$(BIN_DIR)/swap_core_host_test: CXXFLAGS += -std=c++23
run_swap_core_host: $(BIN_DIR)/swap_core_host_test
	$(BIN_DIR)/swap_core_host_test

.PHONY: run_swap_core_host

# ────────────────────────────────────────────────────────────────
# swap_engine_host_test — 0.2.3 阶段 3 L1：swap 引擎宿主验收
#   被测：../../src/ummu/swap.cpp + ummu.cpp + BCB_fnd_V5.cpp + kblk 全链；
#   fixture：swap_fake_disk.h（gate/失败注入/内存背衬）+ host_inode_stubs.cpp
#   （可控 FPA 失败注入/计数/假 AS/等待队列探针）+ 全局 operator new 计数。
# ────────────────────────────────────────────────────────────────
SWAP_ENGINE_OBJS = $(HOST_OBJ_DIR)/swap_engine_host_test.o $(HOST_OBJ_DIR)/host_inode_stubs.o \
                   $(SRC_OBJ_DIR)/ummu/swap.o $(SRC_OBJ_DIR)/ummu/ummu.o $(SRC_OBJ_DIR)/ummu/chunk_release.o \
                   $(SRC_OBJ_DIR)/memory/BCB_fnd_V5.o $(SWAP_KBLK_OBJS) \
                   $(SRC_OBJ_DIR)/utils/lock.o $(SRC_OBJ_DIR)/utils/os_utils_portable_min.o $(VMSTAT_OBJ)

$(HOST_OBJ_DIR)/swap_engine_host_test.o: swap_engine_host_test.cpp $(VFS_HDRS) $(UMMU_HDRS) \
                         swap_fake_disk.h
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -std=c++23 -O1 -c -o $@ $<

$(SRC_OBJ_DIR)/ummu/swap.o: ../../src/ummu/swap.cpp $(UMMU_HDRS) $(VFS_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -std=c++23 -O1 -c -o $@ $<

$(BIN_DIR)/swap_engine_host_test: $(SWAP_ENGINE_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(SWAP_ENGINE_OBJS) $(LDFLAGS)

$(BIN_DIR)/swap_engine_host_test: CXXFLAGS += -std=c++23
run_swap_engine_host: $(BIN_DIR)/swap_engine_host_test
	$(BIN_DIR)/swap_engine_host_test

.PHONY: run_swap_engine_host

# ────────────────────────────────────────────────────────────────
# phase4_release_host_test — 0.2.3 阶段 4 统一释放分派宿主验收
#   覆盖：SWAPPED 解码还槽（不把槽编码当 paddr）、in-flight kOnDma/FAULTING
#   defer 与 page_wait 等待、BORROWED 只归还 borrow 不碰源帧/槽、纯匿名
#   host release/空洞 sweep 通路。
# ────────────────────────────────────────────────────────────────
P4_RELEASE_OBJS = $(HOST_OBJ_DIR)/phase4_release_host_test.o $(HOST_OBJ_DIR)/host_inode_stubs.o \
                  $(SRC_OBJ_DIR)/ummu/chunk_release.o $(SRC_OBJ_DIR)/ummu/swap.o \
                  $(SRC_OBJ_DIR)/ummu/ummu.o $(SRC_OBJ_DIR)/memory/BCB_fnd_V5.o \
                  $(SWAP_KBLK_OBJS) $(SRC_OBJ_DIR)/utils/lock.o \
                  $(SRC_OBJ_DIR)/utils/os_utils_portable_min.o $(VMSTAT_OBJ)

$(HOST_OBJ_DIR)/phase4_release_host_test.o: phase4_release_host_test.cpp $(VFS_HDRS) $(UMMU_HDRS) \
                            swap_fake_disk.h
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -std=c++23 -O1 -c -o $@ $<

$(BIN_DIR)/phase4_release_host_test: $(P4_RELEASE_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(P4_RELEASE_OBJS) $(LDFLAGS)

$(BIN_DIR)/phase4_release_host_test: CXXFLAGS += -std=c++23
run_phase4_release_host: $(BIN_DIR)/phase4_release_host_test
	$(BIN_DIR)/phase4_release_host_test

.PHONY: run_phase4_release_host

# ────────────────────────────────────────────────────────────────
# phase4_swapon_host_test — 0.2.3 阶段 4 swapon 入口/防呆/窗口 claim 验收
#   覆盖 vfs_swapon 路径解析、bdev swapon Linux swap 防呆（拒 RavenFS/ext/
#   ntfs/btrfs）、swap_storage swapon 启用/engine header/status snapshot、
#   gendisk claim 重叠/重复回滚、bdev_unregister claim busy 保护。
# ────────────────────────────────────────────────────────────────
P4_SWAPON_OBJS = $(HOST_OBJ_DIR)/phase4_swapon_host_test.o $(HOST_OBJ_DIR)/host_inode_stubs.o $(HOST_OBJ_DIR)/panic_stub.o \
                 $(SRC_OBJ_DIR)/ummu/chunk_release.o $(SRC_OBJ_DIR)/ummu/swap.o \
                 $(SRC_OBJ_DIR)/ummu/ummu.o $(SRC_OBJ_DIR)/memory/BCB_fnd_V5.o \
                 $(SWAP_KBLK_OBJS) \
                 $(SRC_OBJ_DIR)/fs/bdev/bdev_registry.o $(SRC_OBJ_DIR)/fs/bdev/bdev_host.o \
                 $(SRC_OBJ_DIR)/fs/bdev/bdev_ops.o \
                 $(SRC_OBJ_DIR)/fs/tmpfs/super.o $(SRC_OBJ_DIR)/fs/tmpfs/inode.o \
                 $(SRC_OBJ_DIR)/fs/tmpfs/dir.o $(SRC_OBJ_DIR)/fs/tmpfs/namei.o \
                 $(SRC_OBJ_DIR)/fs/tmpfs/symlink.o $(SRC_OBJ_DIR)/fs/tmpfs/pages.o \
                 $(SRC_OBJ_DIR)/vfs/object.o $(SRC_OBJ_DIR)/vfs/inode_host.o \
                 $(SRC_OBJ_DIR)/vfs/inode_read.o $(VFS_PRIV_OBJS) \
                 $(SRC_OBJ_DIR)/vfs/writeback.o \
                 $(SRC_OBJ_DIR)/vfs/dcache.o $(SRC_OBJ_DIR)/vfs/namei.o $(SRC_OBJ_DIR)/vfs/open.o \
                 $(SRC_OBJ_DIR)/vfs/namespace.o $(SRC_OBJ_DIR)/vfs/inode_hash.o \
                 $(SRC_OBJ_DIR)/vfs/view.o $(SRC_OBJ_DIR)/vfs/mount.o $(SRC_OBJ_DIR)/vfs/readdir.o \
                 $(SRC_OBJ_DIR)/vfs/cwd.o $(SRC_OBJ_DIR)/vfs/fd_table.o \
                 $(SRC_OBJ_DIR)/utils/lock.o $(SRC_OBJ_DIR)/utils/os_utils_portable_min.o $(VMSTAT_OBJ)

$(HOST_OBJ_DIR)/phase4_swapon_host_test.o: phase4_swapon_host_test.cpp $(VFS_HDRS) $(UMMU_HDRS) \
                           $(wildcard ../../src/include/fs/bdev/*.h) $(TMPFS_HDRS) \
                           kblk_fake_disk.h
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -std=c++23 -O1 -c -o $@ $<

$(BIN_DIR)/phase4_swapon_host_test: $(P4_SWAPON_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(P4_SWAPON_OBJS) $(LDFLAGS)

$(BIN_DIR)/phase4_swapon_host_test: CXXFLAGS += -std=c++23
run_phase4_swapon_host: $(BIN_DIR)/phase4_swapon_host_test
	$(BIN_DIR)/phase4_swapon_host_test

.PHONY: run_phase4_swapon_host

# ────────────────────────────────────────────────────────────────
# phase5_mem_wiring_host_test — 0.2.3 阶段5 宿主 mem_wiring + 换出/换入验收
#   覆盖：各宿主 mem_wiring/policy、unmap-first 映射页回收、碎片化多 interval
#   夹具、pure/tmpfs/private swapout→swapin、bdev clean/dirty drop、R2 等待
#   唤醒与 swapin 失败回滚、BORROWED alias 跳过/源页最后回收、零堆分配。
# ────────────────────────────────────────────────────────────────
P5_WIRING_OBJS = $(HOST_OBJ_DIR)/phase5_mem_wiring_host_test.o $(HOST_OBJ_DIR)/host_inode_stubs.o $(HOST_OBJ_DIR)/panic_stub.o \
                 $(SRC_OBJ_DIR)/ummu/chunk_release.o $(SRC_OBJ_DIR)/ummu/swap.o \
                 $(SRC_OBJ_DIR)/ummu/ummu.o $(SRC_OBJ_DIR)/memory/BCB_fnd_V5.o \
                 $(SWAP_KBLK_OBJS) \
                 $(SRC_OBJ_DIR)/fs/bdev/bdev_registry.o $(SRC_OBJ_DIR)/fs/bdev/bdev_host.o \
                 $(SRC_OBJ_DIR)/fs/bdev/bdev_ops.o \
                 $(SRC_OBJ_DIR)/fs/tmpfs/super.o $(SRC_OBJ_DIR)/fs/tmpfs/inode.o \
                 $(SRC_OBJ_DIR)/fs/tmpfs/dir.o $(SRC_OBJ_DIR)/fs/tmpfs/namei.o \
                 $(SRC_OBJ_DIR)/fs/tmpfs/symlink.o $(SRC_OBJ_DIR)/fs/tmpfs/pages.o \
                 $(SRC_OBJ_DIR)/vfs/object.o $(SRC_OBJ_DIR)/vfs/inode_host.o \
                 $(SRC_OBJ_DIR)/vfs/inode_read.o $(VFS_PRIV_OBJS) \
                 $(SRC_OBJ_DIR)/vfs/writeback.o \
                 $(SRC_OBJ_DIR)/vfs/dcache.o $(SRC_OBJ_DIR)/vfs/namei.o $(SRC_OBJ_DIR)/vfs/open.o \
                 $(SRC_OBJ_DIR)/vfs/namespace.o $(SRC_OBJ_DIR)/vfs/inode_hash.o \
                 $(SRC_OBJ_DIR)/vfs/view.o $(SRC_OBJ_DIR)/vfs/mount.o $(SRC_OBJ_DIR)/vfs/readdir.o \
                 $(SRC_OBJ_DIR)/vfs/cwd.o $(SRC_OBJ_DIR)/vfs/fd_table.o \
                 $(SRC_OBJ_DIR)/utils/lock.o $(SRC_OBJ_DIR)/utils/os_utils_portable_min.o $(VMSTAT_OBJ)

$(HOST_OBJ_DIR)/phase5_mem_wiring_host_test.o: phase5_mem_wiring_host_test.cpp $(VFS_HDRS) $(UMMU_HDRS) \
                               $(wildcard ../../src/include/fs/bdev/*.h) $(TMPFS_HDRS) \
                               swap_fake_disk.h swap_fragmented_fixture.h
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -std=c++23 -O1 -c -o $@ $<

$(BIN_DIR)/phase5_mem_wiring_host_test: $(P5_WIRING_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(P5_WIRING_OBJS) $(LDFLAGS)

$(BIN_DIR)/phase5_mem_wiring_host_test: CXXFLAGS += -std=c++23
run_phase5_mem_wiring_host: $(BIN_DIR)/phase5_mem_wiring_host_test
	$(BIN_DIR)/phase5_mem_wiring_host_test

.PHONY: run_phase5_mem_wiring_host

# ────────────────────────────────────────────────────────────────
# phase6_concurrency_host_test — 0.2.3 阶段6 多 AS/多岛并发与 teardown
#   覆盖 R1 快照保活/版本复核、多 AS unmap-first 顺序、确定性屏障
#   munmap/teardown+drain、借用 alias 退休 vs 源换出/换入、共享 tmpfs
#   单 latch page_wait 并发换入（成功/失败唤醒），零分配与碎片化夹具。
# ────────────────────────────────────────────────────────────────
P6_CONC_OBJS = $(HOST_OBJ_DIR)/phase6_concurrency_host_test.o $(HOST_OBJ_DIR)/host_inode_stubs.o $(HOST_OBJ_DIR)/panic_stub.o \
               $(SRC_OBJ_DIR)/ummu/chunk_release.o $(SRC_OBJ_DIR)/ummu/swap.o \
               $(SRC_OBJ_DIR)/ummu/ummu.o $(SRC_OBJ_DIR)/memory/BCB_fnd_V5.o \
               $(SWAP_KBLK_OBJS) \
               $(SRC_OBJ_DIR)/fs/bdev/bdev_registry.o $(SRC_OBJ_DIR)/fs/bdev/bdev_host.o \
               $(SRC_OBJ_DIR)/fs/bdev/bdev_ops.o \
               $(SRC_OBJ_DIR)/fs/tmpfs/super.o $(SRC_OBJ_DIR)/fs/tmpfs/inode.o \
               $(SRC_OBJ_DIR)/fs/tmpfs/dir.o $(SRC_OBJ_DIR)/fs/tmpfs/namei.o \
               $(SRC_OBJ_DIR)/fs/tmpfs/symlink.o $(SRC_OBJ_DIR)/fs/tmpfs/pages.o \
               $(SRC_OBJ_DIR)/vfs/object.o $(SRC_OBJ_DIR)/vfs/inode_host.o \
               $(SRC_OBJ_DIR)/vfs/inode_read.o $(VFS_PRIV_OBJS) \
               $(SRC_OBJ_DIR)/vfs/writeback.o \
               $(SRC_OBJ_DIR)/vfs/dcache.o $(SRC_OBJ_DIR)/vfs/namei.o $(SRC_OBJ_DIR)/vfs/open.o \
               $(SRC_OBJ_DIR)/vfs/namespace.o $(SRC_OBJ_DIR)/vfs/inode_hash.o \
               $(SRC_OBJ_DIR)/vfs/view.o $(SRC_OBJ_DIR)/vfs/mount.o $(SRC_OBJ_DIR)/vfs/readdir.o \
               $(SRC_OBJ_DIR)/vfs/cwd.o $(SRC_OBJ_DIR)/vfs/fd_table.o \
               $(SRC_OBJ_DIR)/utils/lock.o $(SRC_OBJ_DIR)/utils/os_utils_portable_min.o $(VMSTAT_OBJ)

$(HOST_OBJ_DIR)/phase6_concurrency_host_test.o: phase6_concurrency_host_test.cpp $(VFS_HDRS) $(UMMU_HDRS) \
                                $(wildcard ../../src/include/fs/bdev/*.h) $(TMPFS_HDRS) \
                                swap_fake_disk.h swap_fragmented_fixture.h
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -std=c++23 -O1 -c -o $@ $<

$(BIN_DIR)/phase6_concurrency_host_test: $(P6_CONC_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(P6_CONC_OBJS) $(LDFLAGS)

$(BIN_DIR)/phase6_concurrency_host_test: CXXFLAGS += -std=c++23
run_phase6_concurrency_host: $(BIN_DIR)/phase6_concurrency_host_test
	$(BIN_DIR)/phase6_concurrency_host_test

.PHONY: run_phase6_concurrency_host

# ────────────────────────────────────────────────────────────────
# s1_host_state_test — 0.2.2.5 S1 状态位 / PTE D 扫描 / 回写驱动验收
#   覆盖 B-H04（writable map 接口层标脏）、B-H05（fake AS scan_clear_pte_dirty
#   编排：换算/dirty/清 D/TLB/批量 cursor/大页错误）、B-H06（回写状态机）、
#   evict（干净/脏/失败/busy/BORROWED）、B-H11（flags/raw_meta 不变量）、
#   inode_host readpage_paddr 优先 + kUptodate。
# ────────────────────────────────────────────────────────────────
S1HS_OBJS = $(HOST_OBJ_DIR)/s1_host_state_test.o $(HOST_OBJ_DIR)/host_inode_stubs.o $(HOST_OBJ_DIR)/panic_stub.o \
            $(SRC_OBJ_DIR)/vfs/writeback.o $(SRC_OBJ_DIR)/vfs/object.o $(SRC_OBJ_DIR)/vfs/inode_host.o \
            $(SRC_OBJ_DIR)/vfs/inode_read.o $(VFS_PRIV_OBJS) $(SRC_OBJ_DIR)/vfs/dcache.o \
            $(SRC_OBJ_DIR)/vfs/inode_hash.o $(SRC_OBJ_DIR)/ummu/ummu.o $(SRC_OBJ_DIR)/ummu/chunk_release.o $(SRC_OBJ_DIR)/utils/lock.o $(VMSTAT_OBJ)

$(HOST_OBJ_DIR)/s1_host_state_test.o: s1_host_state_test.cpp $(VFS_HDRS) $(UMMU_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -std=c++23 -O1 -c -o $@ $<

$(BIN_DIR)/s1_host_state_test: $(S1HS_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(S1HS_OBJS)

run_s1_host_state: $(BIN_DIR)/s1_host_state_test
	$(BIN_DIR)/s1_host_state_test

.PHONY: run_s1_host_state

# ────────────────────────────────────────────────────────────────
# bdev_host_test — 0.2.2.5 S2 bdev 核心宿主验收
#   被测：../../src/fs/bdev/{bdev_registry,bdev_host,bdev_ops}.cpp
#         + ../../src/vfs core（object/inode_host/writeback/open/mount/...）
#         + ../../src/block/kblk_*.cpp 全链真实源；fake_gendisk（可选内存背衬）
#   覆盖 B-H01..H03/H04接口层/H06..H12（见测试文件头注释）。
# ────────────────────────────────────────────────────────────────
BDEV_HDRS = $(wildcard ../../src/include/fs/bdev/*.h)
$(SRC_OBJ_DIR)/fs/bdev/%.o: ../../src/fs/bdev/%.cpp $(BDEV_HDRS) $(VFS_HDRS) $(UMMU_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -std=c++23 -O1 -c -o $@ $<

$(HOST_OBJ_DIR)/bdev_host_test.o: bdev_host_test.cpp $(BDEV_HDRS) $(VFS_HDRS) $(UMMU_HDRS) kblk_fake_disk.h
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -std=c++23 -O1 -c -o $@ $<

$(SRC_OBJ_DIR)/block/%.o: ../../src/block/%.cpp ../../src/include/block_device.hpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -std=c++23 -O1 -c -o $@ $<

BDEV_KBLK_OBJS = $(SRC_OBJ_DIR)/block/kblk_status.o $(SRC_OBJ_DIR)/block/kblk_bio.o \
                 $(SRC_OBJ_DIR)/block/kblk_block_device.o $(SRC_OBJ_DIR)/block/kblk_gendisk_window.o \
                 $(SRC_OBJ_DIR)/block/kblk_gendisk_windows.o \
                 $(SRC_OBJ_DIR)/block/kblk_gendisk_split.o $(SRC_OBJ_DIR)/block/kblk_gendisk_pump.o
BDEV_SWAP_DEPS = $(SRC_OBJ_DIR)/ummu/swap.o $(SRC_OBJ_DIR)/memory/BCB_fnd_V5.o \
                 $(SRC_OBJ_DIR)/utils/os_utils_portable_min.o
BDEV_TEST_OBJS = $(HOST_OBJ_DIR)/bdev_host_test.o $(HOST_OBJ_DIR)/host_inode_stubs.o $(HOST_OBJ_DIR)/panic_stub.o \
                 $(SRC_OBJ_DIR)/fs/bdev/bdev_registry.o $(SRC_OBJ_DIR)/fs/bdev/bdev_host.o \
                 $(SRC_OBJ_DIR)/fs/bdev/bdev_ops.o $(BDEV_SWAP_DEPS) $(BDEV_KBLK_OBJS) \
                 $(SRC_OBJ_DIR)/vfs/object.o $(SRC_OBJ_DIR)/vfs/inode_host.o $(SRC_OBJ_DIR)/vfs/inode_read.o \
                 $(VFS_PRIV_OBJS) $(SRC_OBJ_DIR)/vfs/writeback.o $(SRC_OBJ_DIR)/vfs/dcache.o \
                 $(SRC_OBJ_DIR)/vfs/namei.o $(SRC_OBJ_DIR)/vfs/open.o $(SRC_OBJ_DIR)/vfs/namespace.o \
                 $(SRC_OBJ_DIR)/vfs/inode_hash.o $(SRC_OBJ_DIR)/vfs/view.o $(SRC_OBJ_DIR)/vfs/mount.o \
                 $(SRC_OBJ_DIR)/vfs/readdir.o $(SRC_OBJ_DIR)/vfs/cwd.o $(SRC_OBJ_DIR)/ummu/ummu.o $(SRC_OBJ_DIR)/ummu/chunk_release.o $(SRC_OBJ_DIR)/utils/lock.o $(VMSTAT_OBJ)

$(BIN_DIR)/bdev_host_test: $(BDEV_TEST_OBJS) $(BDEV_HDRS) kblk_fake_disk.h
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(BDEV_TEST_OBJS) $(LDFLAGS)

run_bdev_host: $(BIN_DIR)/bdev_host_test
	$(BIN_DIR)/bdev_host_test

.PHONY: run_bdev_host

# ────────────────────────────────────────────────────────────────
# bdev_vfs_host_test — 0.2.2.5 S3 VFS/syscall 接线宿主验收
#   被测：bdev 模块 + VFS（open/fd_table/writeback/...）+ tmpfs + ummu +
#         block kblk 真实源；fake_gendisk 内存背衬。
#   覆盖：mknod/open/fstat/read/write/ioctl/msync/close release/mmap 校验。
# ────────────────────────────────────────────────────────────────
$(HOST_OBJ_DIR)/bdev_vfs_host_test.o: bdev_vfs_host_test.cpp $(BDEV_HDRS) $(VFS_HDRS) $(UMMU_HDRS) $(TMPFS_HDRS) kblk_fake_disk.h
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -std=c++23 -O1 -c -o $@ $<

BDEV_VFS_TEST_OBJS = $(HOST_OBJ_DIR)/bdev_vfs_host_test.o $(HOST_OBJ_DIR)/host_inode_stubs.o $(HOST_OBJ_DIR)/panic_stub.o \
                 $(SRC_OBJ_DIR)/fs/bdev/bdev_registry.o $(SRC_OBJ_DIR)/fs/bdev/bdev_host.o \
                 $(SRC_OBJ_DIR)/fs/bdev/bdev_ops.o $(BDEV_SWAP_DEPS) $(BDEV_KBLK_OBJS) \
                 $(SRC_OBJ_DIR)/fs/tmpfs/super.o $(SRC_OBJ_DIR)/fs/tmpfs/inode.o $(SRC_OBJ_DIR)/fs/tmpfs/dir.o \
                 $(SRC_OBJ_DIR)/fs/tmpfs/namei.o $(SRC_OBJ_DIR)/fs/tmpfs/symlink.o $(SRC_OBJ_DIR)/fs/tmpfs/pages.o \
                 $(SRC_OBJ_DIR)/vfs/object.o $(SRC_OBJ_DIR)/vfs/inode_host.o $(SRC_OBJ_DIR)/vfs/inode_read.o \
                 $(VFS_PRIV_OBJS) $(SRC_OBJ_DIR)/vfs/writeback.o $(SRC_OBJ_DIR)/vfs/dcache.o \
                 $(SRC_OBJ_DIR)/vfs/namei.o $(SRC_OBJ_DIR)/vfs/open.o $(SRC_OBJ_DIR)/vfs/namespace.o \
                 $(SRC_OBJ_DIR)/vfs/inode_hash.o $(SRC_OBJ_DIR)/vfs/view.o $(SRC_OBJ_DIR)/vfs/mount.o \
                 $(SRC_OBJ_DIR)/vfs/readdir.o $(SRC_OBJ_DIR)/vfs/cwd.o $(SRC_OBJ_DIR)/vfs/fd_table.o \
                 $(SRC_OBJ_DIR)/ummu/ummu.o $(SRC_OBJ_DIR)/ummu/chunk_release.o $(SRC_OBJ_DIR)/utils/lock.o $(VMSTAT_OBJ)

$(BIN_DIR)/bdev_vfs_host_test: $(BDEV_VFS_TEST_OBJS) $(BDEV_HDRS) kblk_fake_disk.h
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(BDEV_VFS_TEST_OBJS) $(LDFLAGS)

run_bdev_vfs_host: $(BIN_DIR)/bdev_vfs_host_test
	$(BIN_DIR)/bdev_vfs_host_test

.PHONY: run_bdev_vfs_host

# ────────────────────────────────────────────────────────────────
# bdev_nvme_fixture_host_test — 0.2.2.5 S4 分区窗口/命名 helper 宿主验收
#   被测：bdev_registry/bdev_host/bdev_ops/bdev_nodes + VFS core + kblk；
#   fake_gendisk 模拟同一控制器多 NS/分区。
# ────────────────────────────────────────────────────────────────
$(HOST_OBJ_DIR)/bdev_nvme_fixture_host_test.o: bdev_nvme_fixture_host_test.cpp $(BDEV_HDRS) $(VFS_HDRS) $(UMMU_HDRS) kblk_fake_disk.h
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -std=c++23 -O1 -c -o $@ $<

BDEV_FIX_TEST_OBJS = $(HOST_OBJ_DIR)/bdev_nvme_fixture_host_test.o $(HOST_OBJ_DIR)/host_inode_stubs.o $(HOST_OBJ_DIR)/panic_stub.o \
                 $(SRC_OBJ_DIR)/fs/bdev/bdev_registry.o $(SRC_OBJ_DIR)/fs/bdev/bdev_host.o \
                 $(SRC_OBJ_DIR)/fs/bdev/bdev_ops.o $(SRC_OBJ_DIR)/fs/bdev/bdev_nodes.o \
                 $(BDEV_SWAP_DEPS) $(BDEV_KBLK_OBJS) \
                 $(SRC_OBJ_DIR)/vfs/object.o $(SRC_OBJ_DIR)/vfs/inode_host.o $(SRC_OBJ_DIR)/vfs/inode_read.o \
                 $(VFS_PRIV_OBJS) $(SRC_OBJ_DIR)/vfs/writeback.o $(SRC_OBJ_DIR)/vfs/dcache.o \
                 $(SRC_OBJ_DIR)/vfs/namei.o $(SRC_OBJ_DIR)/vfs/open.o $(SRC_OBJ_DIR)/vfs/namespace.o \
                 $(SRC_OBJ_DIR)/vfs/inode_hash.o $(SRC_OBJ_DIR)/vfs/view.o $(SRC_OBJ_DIR)/vfs/mount.o \
                 $(SRC_OBJ_DIR)/vfs/readdir.o $(SRC_OBJ_DIR)/vfs/cwd.o $(SRC_OBJ_DIR)/ummu/ummu.o $(SRC_OBJ_DIR)/ummu/chunk_release.o $(SRC_OBJ_DIR)/utils/lock.o $(VMSTAT_OBJ)

$(BIN_DIR)/bdev_nvme_fixture_host_test: $(BDEV_FIX_TEST_OBJS) $(BDEV_HDRS) kblk_fake_disk.h
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(BDEV_FIX_TEST_OBJS) $(LDFLAGS)

run_bdev_nvme_fixture_host: $(BIN_DIR)/bdev_nvme_fixture_host_test
	$(BIN_DIR)/bdev_nvme_fixture_host_test

.PHONY: run_bdev_nvme_fixture_host

# ────────────────────────────────────────────────────────────────
# inode_private_link_host_test — S2 inode→private_file_t 反指链宿主验收
#   覆盖 create 多条入链/release 幂等摘链/失败不泄漏、inode try_destroy
#   链非空防御、vfs_private_invalidate_borrowed_range 骨架 no-op（owned 页
#   保留、分批 >16 不漏项）、tmpfs truncate 回归无泄漏。
# ────────────────────────────────────────────────────────────────
INODE_PRIV_OBJS = $(HOST_OBJ_DIR)/inode_private_link_host_test.o $(HOST_OBJ_DIR)/host_inode_stubs.o $(HOST_OBJ_DIR)/panic_stub.o \
                  $(SRC_OBJ_DIR)/fs/tmpfs/super.o $(SRC_OBJ_DIR)/fs/tmpfs/inode.o $(SRC_OBJ_DIR)/fs/tmpfs/dir.o \
                  $(SRC_OBJ_DIR)/fs/tmpfs/namei.o $(SRC_OBJ_DIR)/fs/tmpfs/symlink.o $(SRC_OBJ_DIR)/fs/tmpfs/pages.o \
                  $(SRC_OBJ_DIR)/vfs/object.o $(SRC_OBJ_DIR)/vfs/inode_host.o $(SRC_OBJ_DIR)/vfs/inode_read.o \
                  $(VFS_PRIV_OBJS) $(SRC_OBJ_DIR)/vfs/dcache.o $(SRC_OBJ_DIR)/vfs/namei.o $(SRC_OBJ_DIR)/vfs/open.o \
                  $(SRC_OBJ_DIR)/vfs/namespace.o $(SRC_OBJ_DIR)/vfs/inode_hash.o $(SRC_OBJ_DIR)/vfs/view.o $(SRC_OBJ_DIR)/vfs/mount.o \
                  $(SRC_OBJ_DIR)/vfs/readdir.o $(SRC_OBJ_DIR)/vfs/cwd.o $(SRC_OBJ_DIR)/ummu/ummu.o $(SRC_OBJ_DIR)/ummu/chunk_release.o $(SRC_OBJ_DIR)/utils/lock.o $(VMSTAT_OBJ)

$(HOST_OBJ_DIR)/inode_private_link_host_test.o: inode_private_link_host_test.cpp $(TMPFS_HDRS) $(VFS_HDRS) $(UMMU_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -std=c++23 -O1 -c -o $@ $<

$(BIN_DIR)/inode_private_link_host_test: $(INODE_PRIV_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(INODE_PRIV_OBJS)

run_inode_private_link_host: $(BIN_DIR)/inode_private_link_host_test
	$(BIN_DIR)/inode_private_link_host_test

.PHONY: run_inode_private_link_host

# ────────────────────────────────────────────────────────────────
# s3a_borrow_host_test — S3a MAP_PRIVATE 只读借用罩 / BORROWED 生命周期宿主验收
#   覆盖 filtered unmap OWNED/BORROWED/ALL、只读借用建立与 partial/非驻留/
#   写路径回退、premap 只读罩、release/sweep 不 free 源帧、invalidate 保留
#   owned、truncate/punch 接线与 pin/borrow_count 源释放守卫。
# ────────────────────────────────────────────────────────────────
S3A_BORROW_OBJS = $(HOST_OBJ_DIR)/s3a_borrow_host_test.o $(HOST_OBJ_DIR)/host_inode_stubs.o $(HOST_OBJ_DIR)/panic_stub.o \
                  $(SRC_OBJ_DIR)/fs/tmpfs/super.o $(SRC_OBJ_DIR)/fs/tmpfs/inode.o $(SRC_OBJ_DIR)/fs/tmpfs/dir.o \
                  $(SRC_OBJ_DIR)/fs/tmpfs/namei.o $(SRC_OBJ_DIR)/fs/tmpfs/symlink.o $(SRC_OBJ_DIR)/fs/tmpfs/pages.o \
                  $(SRC_OBJ_DIR)/vfs/object.o $(SRC_OBJ_DIR)/vfs/inode_host.o $(SRC_OBJ_DIR)/vfs/inode_read.o \
                  $(VFS_PRIV_OBJS) $(SRC_OBJ_DIR)/vfs/dcache.o $(SRC_OBJ_DIR)/vfs/namei.o $(SRC_OBJ_DIR)/vfs/open.o \
                  $(SRC_OBJ_DIR)/vfs/namespace.o $(SRC_OBJ_DIR)/vfs/inode_hash.o $(SRC_OBJ_DIR)/vfs/view.o $(SRC_OBJ_DIR)/vfs/mount.o \
                  $(SRC_OBJ_DIR)/vfs/readdir.o $(SRC_OBJ_DIR)/vfs/cwd.o $(SRC_OBJ_DIR)/ummu/ummu.o $(SRC_OBJ_DIR)/ummu/chunk_release.o $(SRC_OBJ_DIR)/utils/lock.o $(VMSTAT_OBJ)

$(HOST_OBJ_DIR)/s3a_borrow_host_test.o: s3a_borrow_host_test.cpp $(TMPFS_HDRS) $(VFS_HDRS) $(UMMU_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -std=c++23 -O1 -c -o $@ $<

$(BIN_DIR)/s3a_borrow_host_test: $(S3A_BORROW_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(S3A_BORROW_OBJS)

run_s3a_borrow_host: $(BIN_DIR)/s3a_borrow_host_test
	$(BIN_DIR)/s3a_borrow_host_test

.PHONY: run_s3a_borrow_host

# ────────────────────────────────────────────────────────────────
# s3b_cow_host_test — S3b MAP_PRIVATE 写时 CoW 宿主验收
#   覆盖 chunk_cow_break（BORROWED→owned、owned 命中、直写无 alias、partial
#   尾零、非驻留回退、坏源/越 EOF 回滚不泄漏）、可写 VMA 读借 RO PTE →
#   present 写 fault PTE 替换（disable/cleared → invalidate → enable/pte_new、
#   map_count 对称、TLB 失效）、ummu_ensure_page(for_write) 分派。
# ────────────────────────────────────────────────────────────────
S3B_COW_OBJS = $(HOST_OBJ_DIR)/s3b_cow_host_test.o $(HOST_OBJ_DIR)/host_inode_stubs.o $(HOST_OBJ_DIR)/panic_stub.o \
               $(SRC_OBJ_DIR)/fs/tmpfs/super.o $(SRC_OBJ_DIR)/fs/tmpfs/inode.o $(SRC_OBJ_DIR)/fs/tmpfs/dir.o \
               $(SRC_OBJ_DIR)/fs/tmpfs/namei.o $(SRC_OBJ_DIR)/fs/tmpfs/symlink.o $(SRC_OBJ_DIR)/fs/tmpfs/pages.o \
               $(SRC_OBJ_DIR)/vfs/object.o $(SRC_OBJ_DIR)/vfs/inode_host.o $(SRC_OBJ_DIR)/vfs/inode_read.o \
               $(VFS_PRIV_OBJS) $(SRC_OBJ_DIR)/vfs/dcache.o $(SRC_OBJ_DIR)/vfs/namei.o $(SRC_OBJ_DIR)/vfs/open.o \
               $(SRC_OBJ_DIR)/vfs/namespace.o $(SRC_OBJ_DIR)/vfs/inode_hash.o $(SRC_OBJ_DIR)/vfs/view.o $(SRC_OBJ_DIR)/vfs/mount.o \
               $(SRC_OBJ_DIR)/vfs/readdir.o $(SRC_OBJ_DIR)/vfs/cwd.o $(SRC_OBJ_DIR)/ummu/ummu.o $(SRC_OBJ_DIR)/ummu/chunk_release.o $(SRC_OBJ_DIR)/utils/lock.o $(VMSTAT_OBJ)

$(HOST_OBJ_DIR)/s3b_cow_host_test.o: s3b_cow_host_test.cpp $(TMPFS_HDRS) $(VFS_HDRS) $(UMMU_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -std=c++23 -O1 -c -o $@ $<

$(BIN_DIR)/s3b_cow_host_test: $(S3B_COW_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(S3B_COW_OBJS)

run_s3b_cow_host: $(BIN_DIR)/s3b_cow_host_test
	$(BIN_DIR)/s3b_cow_host_test

.PHONY: run_s3b_cow_host

# ────────────────────────────────────────────────────────────────
# s4_closeout_host_test — S4 mprotect/失效守卫/延迟退休/边界/并发收口
#   覆盖 mprotect 私有可写先撤 BORROWED 保留 owned、延迟退休（pinned
#   BORROWED alias 与 release pending）、多绑定 multi-PTE CoW map_count/TLB、
#   多线程同借用页竞争、punch 借闸与 pinned orphan/源页零化/owned 保留、
#   partial/ELF_TAIL 回退与 100B 尾零边界、refcount 0→get 拒绝与无泄漏。
# ────────────────────────────────────────────────────────────────
S4_CLOSEOUT_OBJS = $(HOST_OBJ_DIR)/s4_closeout_host_test.o $(HOST_OBJ_DIR)/host_inode_stubs.o $(HOST_OBJ_DIR)/panic_stub.o \
                   $(SRC_OBJ_DIR)/fs/tmpfs/super.o $(SRC_OBJ_DIR)/fs/tmpfs/inode.o $(SRC_OBJ_DIR)/fs/tmpfs/dir.o \
                   $(SRC_OBJ_DIR)/fs/tmpfs/namei.o $(SRC_OBJ_DIR)/fs/tmpfs/symlink.o $(SRC_OBJ_DIR)/fs/tmpfs/pages.o \
                   $(SRC_OBJ_DIR)/vfs/object.o $(SRC_OBJ_DIR)/vfs/inode_host.o $(SRC_OBJ_DIR)/vfs/inode_read.o \
                   $(VFS_PRIV_OBJS) $(SRC_OBJ_DIR)/vfs/dcache.o $(SRC_OBJ_DIR)/vfs/namei.o $(SRC_OBJ_DIR)/vfs/open.o \
                   $(SRC_OBJ_DIR)/vfs/namespace.o $(SRC_OBJ_DIR)/vfs/inode_hash.o $(SRC_OBJ_DIR)/vfs/view.o $(SRC_OBJ_DIR)/vfs/mount.o \
                   $(SRC_OBJ_DIR)/vfs/readdir.o $(SRC_OBJ_DIR)/vfs/cwd.o $(SRC_OBJ_DIR)/ummu/ummu.o $(SRC_OBJ_DIR)/ummu/chunk_release.o $(SRC_OBJ_DIR)/utils/lock.o $(VMSTAT_OBJ)

$(HOST_OBJ_DIR)/s4_closeout_host_test.o: s4_closeout_host_test.cpp $(TMPFS_HDRS) $(VFS_HDRS) $(UMMU_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -std=c++23 -O1 -c -o $@ $<

$(BIN_DIR)/s4_closeout_host_test: $(S4_CLOSEOUT_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(S4_CLOSEOUT_OBJS)

run_s4_closeout_host: $(BIN_DIR)/s4_closeout_host_test
	$(BIN_DIR)/s4_closeout_host_test

.PHONY: run_s4_closeout_host

# ────────────────────────────────────────────────────────────────
# initramfs_parser_test — initramfs v2 解析器宿主验收（VFS 0.2.1 B6）
#   被测：../../src/init/initramfs_lookup.cpp —— 与 init.elf / kernel.elf 同一份源。
#   纯解析器无内核依赖：合法 v2 镜像校验/查表、坏镜像逐类拒绝与错误串。
# ────────────────────────────────────────────────────────────────
INITRAMFS_HDRS = $(wildcard ../../src/include/initramfs/*.h) ../../src/include/init/initramfs_lookup.h
$(SRC_OBJ_DIR)/init/initramfs_lookup.o: ../../src/init/initramfs_lookup.cpp $(INITRAMFS_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -std=c++23 -O1 -c -o $@ $<
$(HOST_OBJ_DIR)/initramfs_parser_test.o: initramfs_parser_test.cpp $(INITRAMFS_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -std=c++23 -O1 -c -o $@ $<
$(BIN_DIR)/initramfs_parser_test: $(HOST_OBJ_DIR)/initramfs_parser_test.o $(SRC_OBJ_DIR)/init/initramfs_lookup.o
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $^

run_initramfs_parser: $(BIN_DIR)/initramfs_parser_test
	$(BIN_DIR)/initramfs_parser_test

.PHONY: run_initramfs_parser

# ────────────────────────────────────────────────────────────────
# ns_timer_test — 微观事件计时器（三端共用头 ../../src/include/util/ns_timer.h）
#   假 counter 注入 tick 序列，不依赖真实 TSC，结果逐位可复现。
# ────────────────────────────────────────────────────────────────
NS_TIMER_FLAGS = $(CXXFLAGS) -std=c++23
$(HOST_OBJ_DIR)/ns_timer_test.o: ns_timer_test.cpp ../../src/include/util/ns_timer.h
	@mkdir -p $(dir $@)
	$(CXX) $(NS_TIMER_FLAGS) -c -o $@ $<
$(BIN_DIR)/ns_timer_test: $(HOST_OBJ_DIR)/ns_timer_test.o
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(HOST_OBJ_DIR)/ns_timer_test.o $(LDFLAGS)

run_ns_timer: $(BIN_DIR)/ns_timer_test
	$(BIN_DIR)/ns_timer_test

.PHONY: run_ns_timer

# ────────────────────────────────────────────────────────────────
# kblk_block_device_test — 块层宿主单测（gendisk/bio/block_device 全链真实源）
#   被测：../../src/block/*.cpp（通用块层，零驱动依赖，与 kernel.elf 同一份代码）
#   fake 驱动：kblk_fake_disk.h；单测自带 operator new/delete
#             
#   覆盖：分片数 / count==0 空操作 / flush 单片 / 首错保留 / fail-fast /
#         full 背压 / not_ready / 窗口三态 / bio 不可拷贝（静态断言）/
#         read 语法糖 / wait 自动 submit
# ────────────────────────────────────────────────────────────────
KBLK_OBJS = $(SRC_OBJ_DIR)/block/kblk_status.o $(SRC_OBJ_DIR)/block/kblk_bio.o \
            $(SRC_OBJ_DIR)/block/kblk_block_device.o $(SRC_OBJ_DIR)/block/kblk_gendisk_window.o \
            $(SRC_OBJ_DIR)/block/kblk_gendisk_split.o $(SRC_OBJ_DIR)/block/kblk_gendisk_pump.o
KBLK_TEST_OBJS = $(HOST_OBJ_DIR)/kblk_block_device_test.o \
                 $(HOST_OBJ_DIR)/kblk_block_device_test_b.o $(KBLK_OBJS)
$(HOST_OBJ_DIR)/kblk_block_device_test.o: CXXFLAGS += -std=c++23
$(HOST_OBJ_DIR)/kblk_block_device_test_b.o: CXXFLAGS += -std=c++23
$(HOST_OBJ_DIR)/kblk_block_device_test.o: kblk_block_device_test.cpp kblk_fake_disk.h
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c -o $@ $<
$(HOST_OBJ_DIR)/kblk_block_device_test_b.o: kblk_block_device_test_b.cpp kblk_fake_disk.h
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c -o $@ $<
$(BIN_DIR)/kblk_block_device_test: $(KBLK_TEST_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(KBLK_TEST_OBJS) $(LDFLAGS)

run_kblk_block_device_test: $(BIN_DIR)/kblk_block_device_test
	$(BIN_DIR)/kblk_block_device_test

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

$(HOST_OBJ_DIR)/wheels_host_test.o: wheels_host_test.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(WHEELS_TEST_FLAGS) -c -o $@ $<

$(HOST_OBJ_DIR)/wheels_host_asm.o: ../../src/arch/x86_64/wheels.asm
	@mkdir -p $(dir $@)
	nasm -f elf64 -g -F dwarf -o $@ $<

$(HOST_OBJ_DIR)/wheels_bench_primitive.o: wheels_bench_primitive.asm
	@mkdir -p $(dir $@)
	nasm -f elf64 -g -F dwarf -o $@ $<

$(HOST_OBJ_DIR)/wheels_bench_variants_o0.o: wheels_bench_variants.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(WHEELS_TEST_FLAGS) -O0 -DVBENCH_SUFFIX=_o0 -c -o $@ $<

$(HOST_OBJ_DIR)/wheels_bench_variants_o2.o: wheels_bench_variants.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(WHEELS_TEST_FLAGS) -O2 -DVBENCH_SUFFIX=_o2 -c -o $@ $<

# builtin 组故意不加 -fno-builtin：考察 GCC 把逐字节循环折叠成 mem* 调用后的性能
$(HOST_OBJ_DIR)/wheels_bench_variants_o2b.o: wheels_bench_variants.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(BASE_FLAGS) -std=c++23 -O2 -fno-stack-protector \
	    -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0 \
	    -DVBENCH_SUFFIX=_o2b -c -o $@ $<

WHEELS_TEST_OBJS = $(HOST_OBJ_DIR)/wheels_host_test.o $(HOST_OBJ_DIR)/wheels_host_asm.o $(HOST_OBJ_DIR)/wheels_bench_primitive.o \
                   $(HOST_OBJ_DIR)/wheels_bench_variants_o0.o $(HOST_OBJ_DIR)/wheels_bench_variants_o2.o \
                   $(HOST_OBJ_DIR)/wheels_bench_variants_o2b.o

$(BIN_DIR)/wheels_host_test: $(WHEELS_TEST_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(WHEELS_TEST_OBJS) -ldl

run_wheels_host_test: $(BIN_DIR)/wheels_host_test
	$(BIN_DIR)/wheels_host_test

.PHONY: run_wheels_host_test

# ────────────────────────────────────────────────────────────────
# phase7_pressure_host_test — 0.2.3 阶段 7 R4：水位/压力等待/唤醒不丢
#   被测：../../src/memory/vm_pressure.cpp + host_inode_stubs 的等待队列桩
#   （block_if_equal 真实 cv 阻塞版 + bq_pop_all/flush 探针）。
# ────────────────────────────────────────────────────────────────
P7_PRESSURE_OBJS = $(HOST_OBJ_DIR)/phase7_pressure_host_test.o $(HOST_OBJ_DIR)/host_inode_stubs.o \
                   $(SRC_OBJ_DIR)/memory/vm_pressure.o $(SRC_OBJ_DIR)/memory/vm_stat.o \
                   $(SRC_OBJ_DIR)/utils/lock.o

$(HOST_OBJ_DIR)/phase7_pressure_host_test.o: phase7_pressure_host_test.cpp \
                             ../../src/include/memory/vm_pressure.h
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -std=c++23 -O1 -c -o $@ $<

$(BIN_DIR)/phase7_pressure_host_test: $(P7_PRESSURE_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(P7_PRESSURE_OBJS) $(LDFLAGS)

run_phase7_pressure_host: $(BIN_DIR)/phase7_pressure_host_test
	$(BIN_DIR)/phase7_pressure_host_test

.PHONY: run_phase7_pressure_host

# ────────────────────────────────────────────────────────────────
# phase7_vmstat_host_test — 0.2.3 阶段 7 R5：vm_stat 计数器/更新点/对账
#   被测：chunk.h 的 DMA Writeback 计数、chunk_account.h 的 Cached/Dirty
#   记账、swap.cpp 的 SwapTotal/Free/pswpin/pswpout 与 reconcile、
#   碎片化多 interval swap fixture 的 mem_wiring 回收。
# ────────────────────────────────────────────────────────────────
P7_VMSTAT_OBJS = $(HOST_OBJ_DIR)/phase7_vmstat_host_test.o $(HOST_OBJ_DIR)/host_inode_stubs.o \
                 $(SRC_OBJ_DIR)/ummu/chunk_release.o $(SRC_OBJ_DIR)/ummu/swap.o \
                 $(SRC_OBJ_DIR)/ummu/ummu.o $(SRC_OBJ_DIR)/memory/BCB_fnd_V5.o \
                 $(SWAP_KBLK_OBJS) $(SRC_OBJ_DIR)/utils/lock.o \
                 $(SRC_OBJ_DIR)/utils/os_utils_portable_min.o $(VMSTAT_OBJ)

$(HOST_OBJ_DIR)/phase7_vmstat_host_test.o: phase7_vmstat_host_test.cpp $(UMMU_HDRS) \
                           swap_fake_disk.h swap_fragmented_fixture.h
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -std=c++23 -O1 -c -o $@ $<

$(BIN_DIR)/phase7_vmstat_host_test: $(P7_VMSTAT_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(P7_VMSTAT_OBJS) $(LDFLAGS)

run_phase7_vmstat_host: $(BIN_DIR)/phase7_vmstat_host_test
	$(BIN_DIR)/phase7_vmstat_host_test

.PHONY: run_phase7_vmstat_host

# ────────────────────────────────────────────────────────────────
# phase7_kswapd_host_test — 0.2.3 阶段 7 R4/R5：kswapd 预算/轮转/跳过/停止
#   被测：../../src/ummu/kswapd.cpp + ummu.cpp 的存活链快照扫描 + host_ref
#   保活/dying 闸门 + vm_pressure 水位；假宿主 mem_wiring 模拟回收推进 FPA。
# ────────────────────────────────────────────────────────────────
P7_KSWAPD_OBJS = $(HOST_OBJ_DIR)/phase7_kswapd_host_test.o $(HOST_OBJ_DIR)/host_inode_stubs.o \
                 $(SRC_OBJ_DIR)/ummu/kswapd.o $(SRC_OBJ_DIR)/ummu/ummu.o \
                 $(SRC_OBJ_DIR)/ummu/chunk_release.o \
                 $(SRC_OBJ_DIR)/memory/vm_pressure.o $(SRC_OBJ_DIR)/memory/vm_stat.o \
                 $(SRC_OBJ_DIR)/utils/lock.o

$(SRC_OBJ_DIR)/ummu/kswapd.o: ../../src/ummu/kswapd.cpp $(UMMU_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -std=c++23 -O1 -c -o $@ $<

$(HOST_OBJ_DIR)/phase7_kswapd_host_test.o: phase7_kswapd_host_test.cpp $(UMMU_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -std=c++23 -O1 -c -o $@ $<

$(BIN_DIR)/phase7_kswapd_host_test: $(P7_KSWAPD_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(P7_KSWAPD_OBJS) $(LDFLAGS)

run_phase7_kswapd_host: $(BIN_DIR)/phase7_kswapd_host_test
	$(BIN_DIR)/phase7_kswapd_host_test

.PHONY: run_phase7_kswapd_host

# ────────────────────────────────────────────────────────────────
# phase8_stress_host_test — 0.2.3 阶段 8 硬化/压力验收（宿主）
#   覆盖：混合压力多轮（anon+tmpfs+bdev clean/dirty，碎片化多 interval
#   swap 夹具）、swap 槽耗尽边界与恢复、借用源页最后回收/alias 失效校验、
#   共享 tmpfs 多 AS + teardown 并发屏障、kswapd 周期真实宿主零堆分配与
#   每轮 swap_global_reconcile 对账。
# ────────────────────────────────────────────────────────────────
P8_STRESS_OBJS = $(HOST_OBJ_DIR)/phase8_stress_host_test.o $(HOST_OBJ_DIR)/host_inode_stubs.o $(HOST_OBJ_DIR)/panic_stub.o \
                 $(SRC_OBJ_DIR)/ummu/chunk_release.o $(SRC_OBJ_DIR)/ummu/swap.o \
                 $(SRC_OBJ_DIR)/ummu/ummu.o $(SRC_OBJ_DIR)/memory/BCB_fnd_V5.o \
                 $(SWAP_KBLK_OBJS) \
                 $(SRC_OBJ_DIR)/fs/bdev/bdev_registry.o $(SRC_OBJ_DIR)/fs/bdev/bdev_host.o \
                 $(SRC_OBJ_DIR)/fs/bdev/bdev_ops.o \
                 $(SRC_OBJ_DIR)/fs/tmpfs/super.o $(SRC_OBJ_DIR)/fs/tmpfs/inode.o \
                 $(SRC_OBJ_DIR)/fs/tmpfs/dir.o $(SRC_OBJ_DIR)/fs/tmpfs/namei.o \
                 $(SRC_OBJ_DIR)/fs/tmpfs/symlink.o $(SRC_OBJ_DIR)/fs/tmpfs/pages.o \
                 $(SRC_OBJ_DIR)/vfs/object.o $(SRC_OBJ_DIR)/vfs/inode_host.o \
                 $(SRC_OBJ_DIR)/vfs/inode_read.o $(VFS_PRIV_OBJS) \
                 $(SRC_OBJ_DIR)/vfs/writeback.o \
                 $(SRC_OBJ_DIR)/vfs/dcache.o $(SRC_OBJ_DIR)/vfs/namei.o $(SRC_OBJ_DIR)/vfs/open.o \
                 $(SRC_OBJ_DIR)/vfs/namespace.o $(SRC_OBJ_DIR)/vfs/inode_hash.o \
                 $(SRC_OBJ_DIR)/vfs/view.o $(SRC_OBJ_DIR)/vfs/mount.o $(SRC_OBJ_DIR)/vfs/readdir.o \
                 $(SRC_OBJ_DIR)/vfs/cwd.o $(SRC_OBJ_DIR)/vfs/fd_table.o \
                 $(SRC_OBJ_DIR)/ummu/kswapd.o $(SRC_OBJ_DIR)/memory/vm_pressure.o \
                 $(SRC_OBJ_DIR)/utils/lock.o $(SRC_OBJ_DIR)/utils/os_utils_portable_min.o $(VMSTAT_OBJ)

$(HOST_OBJ_DIR)/phase8_stress_host_test.o: phase8_stress_host_test.cpp $(VFS_HDRS) $(UMMU_HDRS) \
                           $(wildcard ../../src/include/fs/bdev/*.h) $(TMPFS_HDRS) \
                           swap_fake_disk.h swap_fragmented_fixture.h
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -std=c++23 -O1 -c -o $@ $<

$(BIN_DIR)/phase8_stress_host_test: $(P8_STRESS_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(P8_STRESS_OBJS) $(LDFLAGS)

run_phase8_stress_host: $(BIN_DIR)/phase8_stress_host_test
	$(BIN_DIR)/phase8_stress_host_test

.PHONY: run_phase8_stress_host

# rbtree_insert_host_test — RBTree::insert(const T&) 浅拷贝析构回归
$(HOST_OBJ_DIR)/rbtree_insert_host_test.o: rbtree_insert_host_test.cpp ../../src/include/lib/Ktemplats.h
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -std=c++23 -O1 -c -o $@ $<

$(BIN_DIR)/rbtree_insert_host_test: $(HOST_OBJ_DIR)/rbtree_insert_host_test.o
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(HOST_OBJ_DIR)/rbtree_insert_host_test.o $(LDFLAGS)

run_rbtree_insert_host: $(BIN_DIR)/rbtree_insert_host_test
	$(BIN_DIR)/rbtree_insert_host_test

.PHONY: run_rbtree_insert_host

# 兼容旧入口：二进制已移入 $(BIN_DIR)，原名称作为 phony 构建别名保留。
.PHONY: BCB_16g_stress BCB_fold_stress BCB_ctor_stress printk_ring_test vprintkv2_test exec_log_slice_test ring_v2_test kshell_v2_framework_test init_printk_test ring_bind_test ipi_send_host_test termination_report_host_test shell_screen_host_test init_mem_pipeline_test panic_pmem_test gpt_volume_host_test pcie_type0_bars_test text_cfg_test text_cfg_test_asan abi_layout_test cpu_mask_util_test vfs_host_test tmpfs_host_test premap_resident_host_test inode_lifecycle_host_test writable_map_hook_host_test swap_meta_host_test swap_core_host_test swap_engine_host_test phase4_release_host_test phase4_swapon_host_test phase5_mem_wiring_host_test phase6_concurrency_host_test s1_host_state_test bdev_host_test bdev_vfs_host_test bdev_nvme_fixture_host_test inode_private_link_host_test s3a_borrow_host_test s3b_cow_host_test s4_closeout_host_test initramfs_parser_test ns_timer_test kblk_block_device_test wheels_host_test phase7_pressure_host_test phase7_vmstat_host_test phase7_kswapd_host_test phase8_stress_host_test rbtree_insert_host_test
BCB_16g_stress: $(BIN_DIR)/BCB_16g_stress
BCB_fold_stress: $(BIN_DIR)/BCB_fold_stress
BCB_ctor_stress: $(BIN_DIR)/BCB_ctor_stress
printk_ring_test: $(BIN_DIR)/printk_ring_test
vprintkv2_test: $(BIN_DIR)/vprintkv2_test
exec_log_slice_test: $(BIN_DIR)/exec_log_slice_test
ring_v2_test: $(BIN_DIR)/ring_v2_test
kshell_v2_framework_test: $(BIN_DIR)/kshell_v2_framework_test
init_printk_test: $(BIN_DIR)/init_printk_test
ring_bind_test: $(BIN_DIR)/ring_bind_test
ipi_send_host_test: $(BIN_DIR)/ipi_send_host_test
termination_report_host_test: $(BIN_DIR)/termination_report_host_test
shell_screen_host_test: $(BIN_DIR)/shell_screen_host_test
init_mem_pipeline_test: $(BIN_DIR)/init_mem_pipeline_test
panic_pmem_test: $(BIN_DIR)/panic_pmem_test
gpt_volume_host_test: $(BIN_DIR)/gpt_volume_host_test
pcie_type0_bars_test: $(BIN_DIR)/pcie_type0_bars_test
text_cfg_test: $(BIN_DIR)/text_cfg_test
text_cfg_test_asan: $(BIN_DIR)/text_cfg_test_asan
abi_layout_test: $(BIN_DIR)/abi_layout_test
cpu_mask_util_test: $(BIN_DIR)/cpu_mask_util_test
vfs_host_test: $(BIN_DIR)/vfs_host_test
tmpfs_host_test: $(BIN_DIR)/tmpfs_host_test
premap_resident_host_test: $(BIN_DIR)/premap_resident_host_test
inode_lifecycle_host_test: $(BIN_DIR)/inode_lifecycle_host_test
writable_map_hook_host_test: $(BIN_DIR)/writable_map_hook_host_test
swap_meta_host_test: $(BIN_DIR)/swap_meta_host_test
swap_core_host_test: $(BIN_DIR)/swap_core_host_test
swap_engine_host_test: $(BIN_DIR)/swap_engine_host_test
phase4_release_host_test: $(BIN_DIR)/phase4_release_host_test
phase4_swapon_host_test: $(BIN_DIR)/phase4_swapon_host_test
phase5_mem_wiring_host_test: $(BIN_DIR)/phase5_mem_wiring_host_test
phase6_concurrency_host_test: $(BIN_DIR)/phase6_concurrency_host_test
s1_host_state_test: $(BIN_DIR)/s1_host_state_test
bdev_host_test: $(BIN_DIR)/bdev_host_test
bdev_vfs_host_test: $(BIN_DIR)/bdev_vfs_host_test
bdev_nvme_fixture_host_test: $(BIN_DIR)/bdev_nvme_fixture_host_test
inode_private_link_host_test: $(BIN_DIR)/inode_private_link_host_test
s3a_borrow_host_test: $(BIN_DIR)/s3a_borrow_host_test
s3b_cow_host_test: $(BIN_DIR)/s3b_cow_host_test
s4_closeout_host_test: $(BIN_DIR)/s4_closeout_host_test
initramfs_parser_test: $(BIN_DIR)/initramfs_parser_test
ns_timer_test: $(BIN_DIR)/ns_timer_test
kblk_block_device_test: $(BIN_DIR)/kblk_block_device_test
wheels_host_test: $(BIN_DIR)/wheels_host_test
phase7_pressure_host_test: $(BIN_DIR)/phase7_pressure_host_test
phase7_vmstat_host_test: $(BIN_DIR)/phase7_vmstat_host_test
phase7_kswapd_host_test: $(BIN_DIR)/phase7_kswapd_host_test
phase8_stress_host_test: $(BIN_DIR)/phase8_stress_host_test
rbtree_insert_host_test: $(BIN_DIR)/rbtree_insert_host_test
