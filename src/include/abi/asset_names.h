#pragma once
#include <stdint.h>

// ════════════════════════════════════════════════════════════════
// asset_names — 资产全名常量表（ABI 稳定层，init/kernel 双世界共用）
//
// 多arg name 语法："<arg0> <arg1>..."（arg0=本名/树键，arg1=路由类型）。
// 本表是资产全名的**单一来源**：
//   - 生产方（phase_3a / phase_3b / init_init）引用全名常量登记资产
//   - 消费方（mem_init 全局遍历 / exec_env_prepare 认领）引用同一常量检索
// 避免字符串字面量散落多处、改名漏同步。命名空间即本名，常量值即全名。
//
// inline constexpr：编译期常量，零运行时构造（不违反"禁止全局 C++ 构造"纪律），
// 跨 TU ODR 安全，落在 .rodata。
// ════════════════════════════════════════════════════════════════

namespace asset_names {

    // ── phase_3a：kernel.elf 四段 + 低半段描述 + 字库元数据 + kernel 身份 ──
    inline constexpr const char* kernel_code   = "kernel_code mem";
    inline constexpr const char* kernel_data   = "kernel_data mem";
    inline constexpr const char* kernel_rodata = "kernel_rodata mem";
    inline constexpr const char* kernel_bss    = "kernel_bss mem";
    // kernel_low_segments（blob 0x108）：低半 PT_LOAD（ap_bootstrap_* +
    //   panic_trampoline）的 vaddr/paddr/npages/flags 描述。Phase 3a 已把内容
    //   拷到固定物理地址；kernel mem_init 只据此映射。布局见 abi/boot.h。
    inline constexpr const char* kernel_low_segments = "kernel_low_segments blob 0x108";
    // kernel_font_meta（blob 0x28）：unifont_plane0 / unifont_width 的物理地址、
    //   字节数与有效性。Phase 3a 在归还借用 ELF 缓冲前提取；Phase 4 只做覆盖
    //   校验并填 bbs。布局见 abi/boot.h。
    inline constexpr const char* kernel_font_meta = "kernel_font_meta blob 0x28";
    // kernel_build_id_struct（blob）：kernel.elf 的身份指纹 = NT_GNU_BUILD_ID
    //   + 四段源字节 FNV-1a + 文件长度。布局见 abi/kernel_identity.h。
    //   为什么必须由 init 交接而不是事后回读：build-id 在 PT_NOTE 段，不是
    //   PT_LOAD，init 只搬四段的话它永远进不了 DRAM；Phase 3a 的借用缓冲在
    //   函数结束前就归还（不可跨世界留下）。
    //   ⚠ 名字里写死的 0x70 必须与 kernel_identity.h 的 static_assert 一致。
    inline constexpr const char* kernel_build_id_struct = "kernel_build_id_struct blob 0x70";
    // boot_salt（blob）：这次启动的冻结盐（Crockford Base32 × 20）。
    //   生产者 = init Phase 1a（boot_salt_publish）；消费者 = kernel 日志后端
    //   （kshell_log/kglog 文件名）与 panic_bbs（panic 转储名）。
    //   布局见 abi/boot_salt.h。⚠ 名字里的 0x30 必须等于 sizeof(boot_salt_t)。
    inline constexpr const char* boot_salt = "boot_salt blob 0x30";

    // ── phase_3b：九资产 ──
    inline constexpr const char* pages_arr       = "pages_arr movable";
    // ring_log（blob）：日志环转生凭证 = DmesgRing_handoff（见 abi/kring_soul.h）。
    //   size 0x20 = sizeof(DmesgRing_handoff)（对象区物理基址 + 缓冲区物理基址）。
    //   ⚠ 名字里写死的尺寸必须与 kring_soul.h 的 static_assert 一致。
    inline constexpr const char* ring_log        = "ring_log blob 0x20";
    // initramfs（movable）：原始镜像原位引用。boot-only：启动早期消费者 =
    //   kshell_view max_pages 预算 / ksym_private_init / B3 溶解；B4
    //   initramfs_release() 归还原始页后，本资产静态条目仍留在 asset view，
    //   但其指向的物理页已悬垂（dangling after B4 release）——任何运行期
    //   路径都不得再读该资产。
    inline constexpr const char* initramfs       = "initramfs movable";
    inline constexpr const char* gop_framebuffer = "gop_framebuffer mem";
    inline constexpr const char* hpet_mmio       = "hpet_mmio mem";
    inline constexpr const char* gs_complexes    = "gs_complexes mem";
    inline constexpr const char* hdstacks        = "hdstacks mem";
    inline constexpr const char* phyaddr_window  = "phyaddr_window mem";
    
    // ── init_init ──
    // gop_info（blob）：GOP 图形元信息 = GlobalBasicGraphicInfoType。
    //   size 0x20 = sizeof(GlobalBasicGraphicInfoType)（见 primitive_gop_types.h static_assert）。
    //   ⚠ 名字里写死的尺寸必须与该 static_assert 一致。
    inline constexpr const char* gop_info        = "gop_info blob 0x20";
    inline constexpr const char* xsdt_pbase        = "xsdt_pbase scalar";
    // uart_base（scalar）：UART 端口基址（uint64，0 = 无串口）。
    //   loader 包字段 → init 定格到 g_uart_base_port → 这里序列化给 kernel；
    //   kernel 在 exec_env_prepare 的资产表 pour 之后立刻认领，早于任何串口输出。
    //   kernel.elf 不允许再写死 COM1 0x3F8。
    inline constexpr const char* uart_base        = "uart_base scalar";

    // ── init Phase 0：固件自述的平台事实（SMBIOS 快照，逐字段一条）──
    // 数据宿主 = abi/platform_facts.h 的 platform_facts_t（init .bss 暂存，
    //   Phase 4 序列化进包；kernel 认领后拷进自己的 .bss）。
    // ⚠ 名字里写死的尺寸必须与 platform_facts.h 的容量常量 static_assert 一致。
    //   改成一条大 blob 会毁掉"消费方只读自己那几个字段"的可维护性，别再合并。
    inline constexpr const char* machine_fw_vendor  = "machine_fw_vendor blob 0x18";
    inline constexpr const char* machine_fw_version = "machine_fw_version blob 0x18";
    inline constexpr const char* machine_fw_date    = "machine_fw_date blob 0x0c";
    inline constexpr const char* machine_vendor     = "machine_vendor blob 0x18";
    inline constexpr const char* machine_model      = "machine_model blob 0x20";
    inline constexpr const char* machine_version    = "machine_version blob 0x28";
    inline constexpr const char* machine_sku        = "machine_sku blob 0x40";
    inline constexpr const char* machine_serial     = "machine_serial blob 0x28";
    inline constexpr const char* machine_uuid       = "machine_uuid blob 0x10";
    inline constexpr const char* board_vendor       = "board_vendor blob 0x18";
    inline constexpr const char* board_model        = "board_model blob 0x18";
    // 采集自证：没有这两条，"字段为空"和"根本没读到"分不清。
    inline constexpr const char* smbios_version     = "smbios_version scalar";
    inline constexpr const char* smbios_flags       = "smbios_flags scalar";
    // DRAM 阵列（Type 16）。dram_max_capacity 保持 SMBIOS 原始单位 KB。
    inline constexpr const char* dram_ecc_type      = "dram_ecc_type scalar";
    inline constexpr const char* dram_max_capacity  = "dram_max_capacity scalar";
    inline constexpr const char* dram_slot_count    = "dram_slot_count scalar";
    // DRAM 模组（Type 17）：一颗一条，槽位进名字（空槽靠 flags 位标记，名字不留洞）。
    inline constexpr const char* dram_module0 = "dram_module0 blob 0xac";
    inline constexpr const char* dram_module1 = "dram_module1 blob 0xac";
    inline constexpr const char* dram_module2 = "dram_module2 blob 0xac";
    inline constexpr const char* dram_module3 = "dram_module3 blob 0xac";
    inline constexpr const char* dram_module4 = "dram_module4 blob 0xac";
    inline constexpr const char* dram_module5 = "dram_module5 blob 0xac";
    inline constexpr const char* dram_module6 = "dram_module6 blob 0xac";
    inline constexpr const char* dram_module7 = "dram_module7 blob 0xac";
    // 槽位序 = 注册序；生产方（init）与消费方（kernel）共用这一张表。
    inline constexpr const char* dram_module[] = {
        dram_module0, dram_module1, dram_module2, dram_module3,
        dram_module4, dram_module5, dram_module6, dram_module7,
    };
    inline constexpr uint32_t dram_module_count = sizeof(dram_module) / sizeof(dram_module[0]);

    // ── 全名总表（mem_init 全局遍历用；注册序 = 数组序）──
    inline constexpr const char* all[] = {
        kernel_code, kernel_data, kernel_rodata, kernel_bss,
        kernel_low_segments, kernel_font_meta,
        kernel_build_id_struct,
        boot_salt,
        pages_arr, ring_log, initramfs,
        gop_framebuffer, hpet_mmio, gs_complexes, hdstacks, phyaddr_window,
        gop_info,
        xsdt_pbase,
        uart_base,
        machine_fw_vendor, machine_fw_version, machine_fw_date,
        machine_vendor, machine_model, machine_version, machine_sku,
        machine_serial, machine_uuid,
        board_vendor, board_model,
        smbios_version, smbios_flags,
        dram_ecc_type, dram_max_capacity, dram_slot_count,
        dram_module0, dram_module1, dram_module2, dram_module3,
        dram_module4, dram_module5, dram_module6, dram_module7,
    };
    inline constexpr uint32_t all_count() {
        return sizeof(all) / sizeof(all[0]);
    }
}
