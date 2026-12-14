#pragma once
#include "memory/memory_base.h"
#include "abi/kernel_identity.h"   // kernel_identity_t（v11：转储 note 的镜像身份）
#include "abi/boot_salt.h"         // boot_salt_t（v12：启动盐，panic 转储名）
#include "bl_to_init_abi.h" 

// panic BBS（big blackboard / 黑板）—— init.elf 预建、kernel 填遗言、panic.elf 消费。
// magic：panic.elf 入口自校验（mismatch = 不可信，fail-closed 停机）。
// version：布局版本；改字段顺序/含义必须 +1。
constexpr uint64_t PANIC_BBS_MAGIC   = 0x50414E4943424253ULL;   // "PANICBBS"
// v2：新增 kernel_dot_matrix_width_base / cell_matrix_arena（屏幕与字库交接）。
// v3：低半恒等窗由 init 铺满可 dump RAM；交接 mem_map 条目数、free 区间描述符
//     与纯洁物理视图（panic 世界据此重建页框账本）。
// v4：删除 cell_matrix_arena —— panic.elf 的页框 MM 已就绪，cell_matrix 由
//     panic 侧自己向 panic_pmem 要页；init 不再预分配屏幕矩阵。
// v5：删除 panic_img_paddr_access_img —— 物理访问只认 panic_img_paddr_access_window
//     （区间自带 vpn/ppn/npages，表现力覆盖"基址 + 范围 + 缓存属性"）。
//     panic.elf 入口只收一个 arg0 = bbs 的 panic 世界 VA
//     （= window.vbase() + bbs_pa）；vbase 由 panic.elf 从 bbs 自指反解，
//     此后一切物理访问都是 `window.vbase() + pa`。低端除蹦床页外无恒等映射。
// v6：交接 panic partition 的**完整建表配方**（锚点槽 / arena / 封印 / 台账）。
//     panic.elf 用与 init.elf 同一份 mmu_root/mmu_partition（平台回调换成
//     panic_pmem）在自建 CR3 上原样重建 P4，之后运行时新增映射（NVMe BAR…）
//     走同一套 map()；init 的区间映射日志与 panic 的重建日志可逐条对账。
// v7：新增 hpet_mmio_pa —— panic 世界只读时间源（RTC/TSC/HPET）里 HPET 的
//     MMIO 物理基址。设备基址事实上固定（0xFED00000），但 panic 不猜：
//     init 已经用 XSDT 找过一次，交接同一次解析结果，避免两边选到不同表项。
// v8：新增 xsdt_pa —— panic 的 NVMe 找盘要自己走 ACPI（MCFG/ECAM、DMAR），
//     同样不猜：init Phase 1a 的 XSDT 解析结果（g_init_xsdt_pbase）原样交接。
//     交接的是"表在哪"，不是"解出什么"：PCIe 枚举/BAR 探测与 init 共用同一份
//     nvme_pci_scan 实现，两边结论天然一致。
// v9：新增 panic_dump_volume_uuid[16] —— panic 全量内存转储的目标卷身份。
//     init Phase 4 把 /boot.cfg 的 `panic.dump.target_volume_uuid`（36 字符文本）
//     解析成 16 字节二进制写在这里；panic.elf 拿每个裸 NVMe namespace 的首块
//     RavenSuperblock.uuid 与它比对，第一个匹配的挂载。全零 = 未配置。
//     （v10 已删除该字段：三端统一从清洗态文本解析，不再交接解析结果。）
// v10：三端共享 /boot.cfg 清洗态文本。init Phase 2.5 按**实际文件大小**解包
//      到专属物理页（page_state_t::panic_property），bbs 只交 PA + 实际字节数；
//      init / kernel / panic 使用同一套 text_cfg + boot_cfg_core 解析。
//      panic 自己从文本读 `panic.dump.target_volume_uuid`，不再依赖二进制 UUID。
// v11：新增 kernel_id —— 这次跑的 kernel.elf 的镜像身份（build_id + 四段源
//      字节 FNV-1a，`kernel_identity_t`）。init Phase 4 从 phase_3a 登记的资产
//      原样搬进来；panic / kernel 转储时再原样搬进 SPARROW note 的
//      `kernel_id` 字段。谁都不许自己"重新算一次"：这三处一旦分叉，事后就
//      没法判断是哪一环在说谎。
constexpr uint32_t PANIC_BBS_VERSION = 12;

// 页框账本的空闲区间描述符。与 page_frame_state_mgr 的内部 interval 同形，
// 但**只保留 panic 侧需要的字段**：
//   base               区间物理基址（来自纯洁视图 freeSystemRam 条目）
//   numof4kbpgs        区间页数
//   baseidx_in_memmap  区间首页在 mem_map[] 里的下标
//   pure_idx           该区间对应纯物理视图的下标（panic 侧做交叉校验）
struct interval_t {
    phyaddr_t base;               // 经全局 phymem_segments 解析（纯洁视图逐字拷贝）
    uint64_t numof4kbpgs;
    uint64_t baseidx_in_memmap;
    uint64_t pure_idx;
};

// mem_view_flags 位定义。
//   LOW_WINDOW : init 已把全部“可 dump RAM”以 WB 映射进 panic 的物理访问窗
//                （VA = window.vbase() + PA，vbase 非 0）；panic 可以安全地按
//                这条式子读任何 RAM 段（dump / 账本）。（位名沿用历史，语义
//                是"窗已铺好"，不再是低端恒等。）
//   LEDGER     : pages_arr_base / pages_arr_entries / interval 描述符已填好，
//                panic 可以重建页框账本并分配页。
//   MMU        : panic_partition_* 已填好（锚点槽 / arena / 台账导出 / CRC），
//                panic 可以复用 kernel_mmu 的 mmu_root/mmu_partition 重建 P4。
constexpr uint32_t PANIC_MEM_VIEW_LOW_WINDOW = 1u << 0;
constexpr uint32_t PANIC_MEM_VIEW_LEDGER     = 1u << 1;
constexpr uint32_t PANIC_MEM_VIEW_MMU        = 1u << 2;

// panic_partition_flags 位定义（v6）。
//   SEALED : init 侧 P4 在预铺完成后已 seal()；panic 重建后同样 seal()，
//            运行期新增映射一律走"另开分区/临时窗口"，不回写这张成品表。
constexpr uint32_t PANIC_PARTITION_SEALED = 1u << 0;
struct panic_bbs_t{//这是一个由init.elf分配并准备，填写绝大部分字段的数据结构，占一个4k页，并且在pages_arr里面必须以一个专门的类型占地
    uint64_t magic;                 ///< PANIC_BBS_MAGIC
    uint32_t version;               ///< PANIC_BBS_VERSION
    uint32_t logical_processor_count;
    uint32_t whistle_blowser_x2apic_id;
    uint32_t pages_arr_segs_count;
    uint32_t COM1_port_addr;//0~0xffff有效，大于等于0x10000无效
    // kernel.elf 四段物理区间：下标 = abi/sparrowos_vmcore.h 的 SPARROWOS_KSEG_*
    //（TEXT/DATA/RODATA/BSS）。init Phase 4 从资产树查表填写；panic 转储时
    // 原样搬进 SPARROW note 的 kintervals，让外部解析器能最小找到内核。
    // 全零 = 该段未知（资产缺失），不影响 panic 的任何映射。
    vm_interval kernel_4_sges[4];
    // 物理访问窗（唯一口径）：panic 世界访问物理地址 pa 一律用
    // `panic_img_paddr_access_window.vbase() + pa`。
    //   pbase() = 0，byte_cnt() = dram_top（物理侧 [0, dram_top)）；
    //   vbase() 由 init.elf **运行期**选定（1GB 对齐、非 0、贴在 64TB 映像下方），
    //   绝不铺低端恒等窗 —— panic 世界只有蹦床页（0x80000）是 VA==PA。
    // panic.elf 入口的 arg0 = vbase() + bbs_pa（自指：从 arg0 处的 bbs 读出 vbase）。
    vm_interval panic_img_paddr_access_window;
    vaddr_t panic_img_entry_addr;
    phyaddr_t panic_table_root;
    vaddr_t   panic_stack_top;      ///< panic.elf **起始小栈**栈顶（栈 PT_LOAD 最高 VA；
                                    ///< 蹦床切表后先装它）。业务阶段的大栈由 panic
                                    ///< 自己在 MMU 就绪后建、在 entry.asm 里切过去，
                                    ///< 不需要 init 预知（见 Docs/Panic/panic_postmortem_arch_draft.md §4）。
    // ── v3：页框账本 / 物理访问窗交接（全部排在 panic_stack_top 之后）──
    uint64_t  pages_arr_entries;    ///< mem_map 条目数（1B/页，见 pages_arr_base）
    uint64_t  phymem_segments_off;  ///< 纯物理视图数组在本 bbs 页内的字节偏移
    uint32_t  phymem_segments_count;///< 纯物理视图条目数（0 = 不可用）
    uint32_t  mem_view_flags;       ///< PANIC_MEM_VIEW_* 位；物理访问窗是否可读的依据
    uint64_t  dram_top;             ///< 可 dump RAM 的物理上界（窗的物理侧 [0, dram_top)）
    phyaddr_t GS_complex_base;      ///< GS 复合体物理基址
    phyaddr_t pages_arr_base;
    uint64_t segs_descriptor_off;//指向interval_t的数组，偏移是基于头部的偏移
    bootinfo_graphic_info_t screen;
    vm_interval gop;//init.elf得事先映射好
    phyaddr_t kernel_dot_matrix_base;//通过物理地址借用kernel.elf的.rodata里面塞进去的字符点阵文件
    // 全/半角位图：unifont_width 的 PA（1 bit/码点，8 KiB）。缺了它 CJK 只能按半角画
    // （右半截断），所以它和 font_bitmaps 一起交接，不靠"字库后面紧跟着"这种假设。
    phyaddr_t kernel_dot_matrix_width_base;
    char will[512];//发起panic者最后的遗言，从0开始最多512字节，超过自动截断
    // ── v6：panic partition 重建配方（init 怎么建，panic 就怎么建）──
    // 语义：panic.elf 用 init/kernel_mmu.h 的同一套类，在自建 CR3 上走
    //   adopt 根(panic_table_root) → mark_foreign(256,511) → claim 同名槽
    //   → 逐条 adopt 台账 → set_arena → seal
    // 页表页/窗口由 panic 平台回调提供（panic_pmem + bbs 物理窗）。
    uint16_t  panic_partition_slot_lo;      ///< P4 锚点下界（PML4 槽号，闭区间）
    uint16_t  panic_partition_slot_hi;      ///< P4 锚点上界（PML4 槽号，闭区间）
    uint32_t  panic_partition_flags;        ///< PANIC_PARTITION_* 位
    uint32_t  panic_partition_entries;      ///< 导出台账条目数
    uint32_t  panic_partition_ledger_off;   ///< vm_interval[] 在本 bbs 页内的字节偏移
    uint32_t  panic_partition_reserved;
    vaddr_t   panic_partition_arena_base;   ///< P4 arena 起点（4K 对齐）
    vaddr_t   panic_partition_arena_limit;  ///< P4 arena 上界（exclusive）
    // 台账指纹（FNV-1a 64，覆盖 panic_partition_entries 条 vm_interval 的原始字节）。
    // panic 侧重建后重算并比对：相等 = 两边台账逐字节一致（验收用）。
    uint64_t  panic_partition_ledger_crc;
    // ── v7：HPET MMIO 物理基址（panic 只读时间源之一）──
    // ACPI HPET 表的 Base_Address，4K 对齐；0 = init 没找到 HPET 表。
    // 语义是"init 已按 UC 映射并启用过的那颗 HPET"：panic 只读 GCAP_ID /
    // GEN_CONFIG / MAIN_CNT，绝不写 GEN_CONFIG（不启停、不清零），因此这个
    // 字段交接的是"读哪里"，不是"怎么初始化"。
    phyaddr_t hpet_mmio_pa;
    // ── v8：ACPI XSDT 物理基址（panic 自己找 NVMe 用的表根）──
    // init Phase 1a 解析一次定格（g_init_xsdt_pbase）；0 = 没有 ACPI 2.0。
    // panic 侧只读这张表（MCFG/DMAR），不写、不重建；PCIe 枚举本身与 init
    // 共用 nvme_pci_scan.cpp，所以"哪颗盘、BAR 多大"两边不会有第二个答案。
    phyaddr_t xsdt_pa;
    // ── v10：/boot.cfg.blob 解包区（三端唯一事实源）──
    // init Phase 2.5 按 initramfs_lookup 返回的实际 size 动态解包到专属物理页，
    // 这里只交接「在哪 + 多长」：
    //   · boot_cfg_pa   = 解包区物理基址；0 = 未提供（缺失/非法/分配失败）
    //   · boot_cfg_size = 实际字节数（不是页大小；0 = 未提供）
    // panic 用与 init/kernel 同一套 blob_praser + boot_cfg_core 解析，不再接收
    // 任何已解析结果（v9 的二进制卷 UUID 已删除）。
    phyaddr_t boot_cfg_pa;
    uint32_t  boot_cfg_size;
    uint32_t  boot_cfg_reserved;   // 对齐保留，写 0
    // ── v11：kernel.elf 镜像身份（phase_3a 资产原样搬入）──
    // 语义：**这是 init 加载的那份 kernel.elf 的自述**，不是转储者现算的。
    // 全零 / kernel_identity_is_usable() 为假 = 未知（老 init 或资产缺失）。
    // 落点：panic / kernel 的 fullmemdump 原样搬进 note.kernel_id，离线工具
    // 用它校验候选 kernel.elf（见 Docs/Postmortem/postmortem_automation_draft.md §4）。
    kernel_identity_t kernel_id;
    // ── v12：本次启动的冻结盐（init Phase 1a 生成）──
    // panic 转储用它命名：`Panic_<salt>.vmcore`，与 Linux vmcore 一眼区分；
    // 撞名时对盐做 Base32 +1（boot_salt_b32_plus）。全零 = 未提供（退回旧命名）。
    boot_salt_t boot_salt;
};