#pragma once
/**
 * bootinfo_abi.h — uefi_loader ↔ init.elf 交接契约的【唯一事实源】
 *
 * ────────────────────────────────────────────────────────────────────────────
 * 为什么存在这个文件
 * ────────────────────────────────────────────────────────────────────────────
 * 历史上 loader 与 init.elf 各抄了一份 BootInfoHeader/loaded_file_entry，
 * 已经出现漂移（loader 写 version=1、写裸指针，kernel 侧却另立了一份 v2）。
 * 从本文件起，交接契约的结构体、常量、布局断言只允许在这里定义：
 *
 *   - 生产者：edk2/PlayOSLoaderPkg（C，EDK2 工具链）
 *   - 消费者：kernel/src/init + kernel（C++，freestanding）
 *
 * 接线后两侧都必须直接 #include 本文件，禁止再复制结构体定义。
 *
 * 【当前状态 2026-10-27】两侧已接线（loader 的 .inf 用 -I 指向本目录，
 * init 侧经 abi/boot.h 转 include 本文件）：
 *   - loader：edk2/PlayOSLoaderPkg（未跟踪，不入库）已按本契约出 v2 包；
 *   - init：src/init 已按本契约 adopt / 对账 / 全量 walk / 自映射 MMIO；
 *   - v2 的字段集与语义已冻结，改动必须同步改布局断言与本文档。
 * 接线纪律不变：删掉两侧重复定义 + 两侧同时 include，不允许半接。
 *
 * ────────────────────────────────────────────────────────────────────────────
 * 本文件的纪律
 * ────────────────────────────────────────────────────────────────────────────
 *  1. 纯 C99/C11：不得引入 C++ 语法、不得依赖 <Uefi.h> 或 kernel 私有头。
 *  2. 只用定宽整数、定长数组、POD；不得出现 bitfield、enum class、指针成员
 *     的“隐式 ABI 依赖”（嵌套裸指针必须显式标注 PA/VA 语义）。
 *  3. 结构布局由文件末尾的 BOOTINFO_STATIC_ASSERT 锁死；改字段必须同步改断言。
 *  4. 本文件只放 v2；v1 暂留两侧原处，接线时一次性迁移，禁止在这里再抄一份 v1。
 *  5. v2 是 init_v4 的目标契约。2026-10-27 设计方拍板后的状态：
 *     - 已结案：D4（页表页账本 → DFS，包里不记池）、D6（MMIO → init 认领
 *       页表后自映射，FB/HPET 不进包）、A4（loader 快照字段）、dram_top
 *       （补字段，loader 实测 + init 复核不变量）；
 *     - 字段级 PA/VA 矩阵与 E1 入口契约已写进本文件顶部；
 *     - 布局冻结：sizeof(BootInfoHeader_v2) == 104。
 *
 * ────────────────────────────────────────────────────────────────────────────
 * 指针语义（现状，必须与上述 decisions 文档同步）
 * ────────────────────────────────────────────────────────────────────────────
 * v1：包内所有指针都是裸指针；当前 loader 在恒等映射下交付，VA == PA。
 * v2：包头里的“包内指针”一律是 info_offset_t（相对包头起始的字节偏移）。
 * ────────────────────────────────────────────────────────────────────────────
 * E1 入口契约（loader → init.elf，寄存器面）
 * ────────────────────────────────────────────────────────────────────────────
 *  CR3 = loader 建好的 init_tmp_table 根，init 只 adopt、不自建
 *        （_init_entry 里的 mov cr3, root_table 必须删）；PML4[256..511] 为空。
 *  rdi = arg0 = 包的 VA = init_main_window.vbase + bootinfo_pa（该表下可直接解引用）
 *  rsi = arg1 = init_main_window 的 vbase；必须等于
 *        vmintervals[init_main_window].vpn << 12
 *  IF=0、DF=0；GDT / IDT / 栈由 init 自建（栈在映像 .stack 段，_init_entry 切换）。
 *  loader 的代码 / 栈 / 页表只活到 jmp 为止，之后整体可弃；loader 不得返回。
 *  g_phy_window_vbase 自始至终 = arg1：E2 是【能力保留】换表（P2 全量深拷贝
 *  P1），init 的窗口 / MMIO / 映像在 E2 之后依然有效，全局量不切换；
 *  kernel 窗口只归 kernel 用（kernel 入口的 arg1）。
 *
 * ────────────────────────────────────────────────────────────────────────────
 * PA / VA 矩阵（v2 字段的三类语义，禁止混用）
 * ────────────────────────────────────────────────────────────────────────────
 *  ① 包内结构偏移（va = arg0 + offset）：memory_map_ptr / loaded_files /
 *     pass_through_devices / vmintervals_array。
 *  ② 外部物理地址 PA，在 DRAM 窗口内（va = arg1 + pa）：
 *     loaded_files[].raw_data、pass_through_devices[].specify_data、gST_ptr、
 *     ACPI 表（RSDP / XsdtAddress / XSDT Entry[]）、vmintervals 的 ppn。
 *  ③ MMIO 物理地址（【不在】窗口内，禁止 arg1 + pa！）：
 *     gop_info.FrameBufferBase —— 必须先在 init 世界页表里按 WC 单独映射，
 *     再经该 VA 访问；HPET 同理（经 XSDT 拿 PA 后按 UC 映射）。
 *  ④ 生命周期：gST_ptr 指向的 EfiBootServicesData 在 init Phase 1b 的 reclaim
 *     之后即被清洗复用，ACPI 解析必须在 Phase 1b 之前完成。
 *
 * ────────────────────────────────────────────────────────────────────────────
 * loader 分配纪律（字段不承载，但契约写死在这里）
 * ────────────────────────────────────────────────────────────────────────────
 *  · loader 在 ExitBootServices 之前的一切分配（映像 5 段、页表页、本包、
 *    loaded files、临时缓冲）一律 EfiBootServicesData；不要用
 *    EfiRuntimeServicesData / EfiReservedMemoryType（不会被清洗）。
 *  · 清洗之后 init 必须按【所有权账本】重新登记，才允许分配器发页：
 *      5 个映像段（vmintervals 的 ppn）+ loaded_files + 本包（total_size）
 *      + DFS 从 CR3 走出来的全部页表页（含根页，记 kernel_pgtable）。
 *  · 映射账本（vmintervals）≠ 所有权账本（occ / mem_map）。init_main_window
 *    只是“把 DRAM 映射到 arg1 的一张视图”，底层页不是 init 的财产，绝不能
 *    进占用表——否则等于把 [0, dram_top) 整个标成已占用。
 *  · E2 换表后 init 立即 DFS 旧根、释放 P1 的全部页表页（P2 是全量深拷贝，
 *    init 的能力不因此丢失）；E3 的 kernel BFS 只负责 kernel_tmp 的 P2/P3。
 *  · kernel 低半（0x4000..0x7FFF 的 ap_bootstrap/realmode/IDT 表）不在本契约里：
 *    init Phase 3a 在借用 kernel.elf 时把低半 PT_LOAD 与 trampoline 直接拷到固定
 *    物理地址并产出 kernel_low_segments 正式资产；kernel.elf 的
 *    mem_init::load_low_half_segments 只按该资产映射（不再读 ELF/kimg）。
 *    因此 kernel 里任何“补低半 IDT”的动作（ap_init_patch_idt_pe）必须放在
 *    mem_init 之后、APs_bringup 之前，不能放在 _kernel_Init——那时低半还没
 *    映射，写了必 #PF。
 * ────────────────────────────────────────────────────────────────────────────
 */

#include <stdint.h>
#include <stddef.h>

/* ========================================================================== */
/* 常量                                                                        */
/* ========================================================================== */

/* v2 魔数/版本。魔数沿用 v1 的现行值（loader/main.c 的 0x114514）；
 * 若要更换必须设计方拍板。 */
#define BOOTINFO_SIGNATURE_V2   0x114514ULL
#define BOOTINFO_VERSION_V2     2U

/* loaded_file_entry.file_type */
#define LOADED_FILE_ENTRY_TYPE_ELF_REAL_LOAD  0x01U  /* loader 已按 ELF 段铺好；raw_data = NULL */
#define LOADED_FILE_ENTRY_TYPE_BINARY         0x02U  /* 整文件连续驻留；raw_data = PA */
#define LOADED_FILE_ENTRY_TYPE_ELF_NO_LOAD    0x03U  /* 不加载；raw_data = PA，由 init 自行解析 */

/* pass_through_device_info.device_info */
#define PASS_THROUGH_DEVICE_GRAPHICS_INFO     0x0001U

/* v2 的偏移量类型：相对 BootInfoHeader_v2 起始地址的字节偏移。 */
typedef uint64_t bootinfo_offset_t;

/* ========================================================================== */
/* 共用元素类型                                                                */
/* ========================================================================== */

/**
 * UEFI 内存描述符的【规范化 48B 镜像】。
 *
 * ⚠ 48B 是本结构体自己定的，不是 UEFI 的类型尺寸：EDK2 头里
 *   sizeof(EFI_MEMORY_DESCRIPTOR) 在 GCC x64 下是 40。v2 契约【不携带】
 *   memory_map_entry_size，所以 loader 必须按 GetMemoryMap 返回的
 *   DescriptorSize 逐条展开成本结构体再写进包（不是把原始缓冲 memcpy 进包）；
 *   init 侧才能按 48B 直接索引。当前 OVMF 报 48，属观测值，别当保证。
 *
 * Type 保留 EFI_MEMORY_TYPE 的原始数值：
 *   - kernel 内部的 PHY_MEM_TYPE 在 [0, EFI_MAX_MEMORY_TYPE) 与 EFI 数值同值；
 *   - OS 私有类型从 EFI_MAX_MEMORY_TYPE 之后追加。
 * loader 不做类型翻译，直接写 EFI 原值。
 */
typedef struct {
    uint32_t Type;
    uint32_t ReservedA;

    uint64_t PhysicalStart;
    uint64_t VirtualStart;
    uint64_t NumberOfPages;
    uint64_t Attribute;
    uint64_t ReservedB;
} EFI_MEMORY_DESCRIPTORX64;

/**
 * loader 交付的文件条目。
 *
 * file_name：ASCII 的 NUL 结尾路径，最长 255 字节 + NUL。
 *            loader 把非 ASCII 字符替换为 '?'；分隔符沿用 UEFI 的 '\\'，
 *            loader 原样拷贝，不转 '/'。
 * raw_data ：物理地址（PA），语义随 file_type：
 *            - ELF_REAL_LOAD：必须为 NULL（loader 已按段加载，不是连续文件）。
 *              【v4】init.elf 走破坏性分段加载：5 个 PT_LOAD 各自分配、
 *              物理不连续，映像的 VA→PA 只能从 vmintervals 拿，
 *              本字段对 init.elf 没有任何信息量。
 *            - BINARY / ELF_NO_LOAD：指向连续物理页，file_size 字节有效。
 *            - 页对齐与否不作保证；消费侧自行 align_down/align_up。
 *            “是否驻留”由 file_type 决定，不由 raw_data 是否为空推断。
 */
struct loaded_file_entry {
    char     file_name[256];
    uint64_t file_size;
    uint16_t file_type;
    void*    raw_data;          /* PA，见上方语义 */
};

/**
 * 透传设备条目。当前唯一类型是 GRAPHICS_INFO。
 *
 * specify_data：物理地址（PA），指向该设备类型的 payload。
 *   当前 payload 紧跟在 pass_through_devices[] 之后（loader 的布局约定），
 *   类型为 bootinfo_graphic_info_t（32 字节）。
 *   v2 尚未给 payload 配长度字段；新增设备类型前必须先解决这一点。
 * ⚠ payload 自身在包内（DRAM，可用 arg1 窗口访问）；但 payload 里的
 *   FrameBufferBase 是 MMIO、不在窗口内，见顶部 PA/VA 矩阵第 ③ 条。
 */
struct pass_through_device_info {
    uint16_t device_info;
    void*    specify_data;      /* PA，见上方语义 */
};

/**
 * GOP 图形元信息（32 字节）。
 *
 * 与 loader 的 GlobalBasicGraphicInfoType / kernel 的 GlobalBasicGraphicInfoType
 * 必须逐字段同布局；两侧都通过本类型别名使用它，不再各自定义。
 * FrameBufferBase 是【PA】。MMIO 不在 DRAM 窗口内，需单独映射（见 D6）。
 */
typedef struct {
    uint32_t horizentalResolution;
    uint32_t verticalResolution;
    uint32_t pixelFormat;       /* EFI_GRAPHICS_PIXEL_FORMAT 原值 */
    uint32_t PixelsPerScanLine;
    uint64_t FrameBufferBase;   /* PA */
    uint32_t FrameBufferSize;
    uint32_t Reserved0;         /* 显式补齐到 32B，禁止依赖编译器尾填充 */
} bootinfo_graphic_info_t;

/**
 * vm_interval 的 C 语言 ABI 镜像（32 字节）。
 *
 * kernel 的 vm_interval 是 C++ 类型（含方法、pgaccess 位域），不能直接出现在
 * 共享头里；这里用显式字节给出同布局镜像，kernel 侧用 static_assert 锁一致性。
 *
 * vpn / ppn：页框号（地址 >> 12），高 12 bit 是 tag 位，交接时必须为 0。
 * access_bits：pgaccess 的位域展开：
 *              bit0 is_kernel / bit1 is_writeable / bit2 is_readable /
 *              bit3 is_executable / bit4 is_global
 * cache_strategy：cache_strategy_t 原值（UC=0, WC=1, WT=4, WP=5, WB=6, UC-=7）
 *
 * 【注意】共享头禁止位域，因此 consumer 不能把 bootinfo_vm_interval_t*
 * 直接 reinterpret_cast 成 vm_interval*；必须走 boot.h 里的转换函数。
 */
typedef struct {
    uint64_t vpn;
    uint64_t ppn;
    uint64_t npages;
    uint8_t  access_bits;
    uint8_t  cache_strategy;
    uint8_t  Reserved0[6];
} bootinfo_vm_interval_t;

#define BOOTINFO_PG_IS_KERNEL      0x01U
#define BOOTINFO_PG_IS_WRITEABLE   0x02U
#define BOOTINFO_PG_IS_READABLE    0x04U
#define BOOTINFO_PG_IS_EXECUTABLE  0x08U
#define BOOTINFO_PG_IS_GLOBAL      0x10U

/* vmintervals_array[] 的 6 个规范名字（严格匹配，大小写敏感，无前导点）。
 * loader 把名字字符串放包尾，vmintervals_array[i].name 指向它们；
 * init 逐条 strcmp，缺条 / 多条 / 重名 / 名字对不上一律 halt。 */
#define BOOTINFO_IV_NAME_TEXT             "text"
#define BOOTINFO_IV_NAME_STACK            "stack"
#define BOOTINFO_IV_NAME_RODATA           "rodata"
#define BOOTINFO_IV_NAME_DATA             "data"
#define BOOTINFO_IV_NAME_BSS              "bss"
#define BOOTINFO_IV_NAME_INIT_MAIN_WINDOW "init_main_window"
#define BOOTINFO_IV_COUNT                 6U

/**
 * vmintervals_array[] 的元素（40 字节）—— loader 交付的【映射账本】。
 *
 * 这是 init 的 T1 adopt（P1）唯一映射来源，固定 6 条：
 *   text / stack / rodata / data / bss  → init.elf 的 5 个 PT_LOAD（init_v4.ld）
 *   init_main_window                    → loader 的 [0, dram_top) DRAM 窗口
 * loader 只允许这 6 条落在活动区；trampoline [0,32T)、页表页、本包都【不进】
 * 账本（前两者由 init DFS / 窗口自解，本包经 arg0 可读）。
 *
 * name：相对包头的字节偏移，指向 NUL 结尾的 ASCII 名字；0 = 无名字，
 *       6 条都必须非 0（名字集合见上面的 BOOTINFO_IV_NAME_* 宏）。
 *
 * 每条语义：
 *   · 一个名字 = 一段物理连续 run（vpn/ppn/npages 覆盖整段；loader 内部用
 *     1GB / 2MB 大页与否都行，账本只报 4K 粒度）。
 *   · 段间 guard 洞【不在】账本里 —— “没有映射”就是没有，不是“保留”。
 *   · access_bits / cache_strategy 是【实际权限】，不是“先 RWX 后收紧”：
 *     loader 在 init_tmp_table 里就按这组位铺叶子，P2 全量深拷贝时原样重铺
 *     同一组位。init 的 walk 全量验收会逐叶子对账 RWX / is_kernel / is_global，
 *     不一致即 halt（所以两边必须同源，禁止“P1 一律 RWX”）。
 *   · 硬准入（loader 义务，不满足 init adopt 即 halt）：
 *       is_kernel = 1（supervisor）、is_readable = 1、is_global = 0；
 *       5 个映像段与 init_main_window 的 access_bits 不得全零。
 *     access_bits 全零 = 【圈地/不映射】：只进台账、不建页表，深拷贝跳过它。
 *     （trampoline [0,32T) 不走这个表达——它在 PML4[0..63]，由 init 标 foreign。）
 *   · cache_strategy：映像 5 段与窗口都 WB(6)；MMIO 不在账本里，由 init 自映射
 *     （FB 用 WC、HPET 用 UC）。cache 位不一致只告警、不 halt（loader 可能用
 *     PCD/PWT 近似）。
 *   · init_main_window 的目标权限 = 可读可写、不可执行。
 *
 * init_main_window 条目的三条硬约束（init adopt 时逐条校验，不满足即 halt）：
 *   ppn == 0（pbase = 0 的偏移保持窗口）
 *   vpn << 12 == arg1
 *   npages << 12 == dram_top 字段（两侧口径必须自洽）
 *
 * ⚠ 映射账本 ≠ 所有权账本：window 只是“把 DRAM 映射到 arg1 的一张视图”，
 *   它的底层物理页不是 init 的财产，绝不能登记进占用表（occ / mem_map）。
 */
typedef struct {
    bootinfo_vm_interval_t interval;
    bootinfo_offset_t      name;
} bootinfo_vminterval_t;

/* ========================================================================== */
/* v2：init_v4 契约（2026-10-27 冻结，两侧已接线）                              */
/* ========================================================================== */
/*
 * 注：v1 BootInfoHeader 刻意不放进本文件。它目前仍分别活在 kernel/abi/boot.h
 * 与 loader/KernelEntryPointDefinetion.h 里；接线时一次性迁移/删除，避免现在
 * 又多出第三份 v1 定义。
 */

/**
 * v2 头（104 字节）。
 *
 * 语义要点：
 *  - 所有 info_offset_t 字段都是相对【本结构起始地址】的字节偏移；
 *    既不是 PA、也不是 VA，包整体搬到任何地址都仍然有效。
 *  - count 与对应的 offset 必须成对出现：count==0 ⇔ offset==0。
 *  - 偏移指向的数组元素类型是固定的（见各字段注释），不携带元素大小。
 *  - 包由 loader 页对齐分配（AllocateAnyPages, EfiBootServicesData）；
 *    arg0 - arg1 == 包 PA。total_size 覆盖整包（含 vmintervals 的名字字符串），
 *    init 按 [align_down(pa), align_up(pa + total_size)) 登记与回收。
 *  - 包必须落在 init_main_window 的 [0, dram_top) 之内，否则 arg0 在该表下
 *    不可译 —— 这是 loader 的责任。
 *  - memory_map_ptr 指向的数组是 loader 逐条展开的 48B 规范化描述符
 *    （见 EFI_MEMORY_DESCRIPTORX64 注释），不携带 stride。
 *
 * 已拍板的口径（2026-10-27）：
 *  - init_image_pbase 不复存在（破坏性分段加载，映像 PA 只从 vmintervals 拿）；
 *  - init_pgt_pool 不复存在（页表页一律 EfiBootServicesData，init 回收清洗后
 *    DFS 从 CR3 自行登记）；
 *  - MMIO（FB / HPET）不进包，由 init 认领页表后自行映射；
 *  - dram_top 补为字段：loader 在 ExitBootServices 之后【只读不改】内存表，
 *    按 7 类口径实测最高末尾；init 清洗排序后重新推算，两边必须逐字节相等，
 *    不等即 halt（这是 loader ↔ init 的交叉校验，不是第二事实源）。
 */
typedef struct {
    uint64_t signature;                     /* BOOTINFO_SIGNATURE_V2 */
    uint32_t total_size;                    /* 包的字节数，必须 >= sizeof(本结构) */
    uint32_t version;                       /* BOOTINFO_VERSION_V2 */

    uint64_t loaded_file_count;
    bootinfo_offset_t loaded_files;         /* -> struct loaded_file_entry[count] */

    uint64_t memory_map_entry_count;
    bootinfo_offset_t memory_map_ptr;       /* -> EFI_MEMORY_DESCRIPTORX64[count] */

    uint64_t pass_through_device_info_count;
    bootinfo_offset_t pass_through_devices; /* -> struct pass_through_device_info[count] */

    uint64_t gST_ptr;                       /* PA；仅 Phase 1b 之前可用，见顶部 PA/VA 矩阵 ④ */

    uint32_t logical_processor_count;       /* UEFI MP Services 的“总数”，含未启用 CPU */

    uint32_t vmintervals_count;
    bootinfo_offset_t vmintervals_array;    /* -> bootinfo_vminterval_t[count]，必须 == 6 */

    uint32_t uart_base_port;                /* UART 端口基址（权威值，init 必须消费）：
                                             *   0 < port <= 0xFFFF → 合法端口，init 用它初始化串口；
                                             *   port == 0 或 port >= 0x10000 → 本机无串口：
                                             *     串口路径全 no-op（绝不轮询不存在的 LSR），
                                             *     日志只剩 ringlog + 屏幕。
                                             * 0 按“无串口”处理是 fail-safe（固件不会把 COM 放在 0）。
                                             * 生产规则（loader 侧）：① UEFI 配置表 → ACPI SPCR
                                             * （SystemIO + 16550 兼容）优先；② 降级依次探测
                                             * 0x3F8/0x2F8/0x3E8/0x2E8（LSR 非浮空且 THRE=1）；
                                             * ③ 全失败才写 0。
                                             * 消费链：init 定格 → "uart_base scalar" 资产 →
                                             * kernel.elf（禁止任何一侧写死 COM1）。 */

    uint64_t dram_top;                      /* DRAM 实测上界：loader 在 EBS 之后【只读不改】
                                             * 内存表，按【7 类】口径推算最高末尾：
                                             *   ConventionalMemory ∪ LoaderCode/Data ∪
                                             *   BootServicesCode/Data ∪ RuntimeServicesCode/Data
                                             *   （= init 的 reclaim_loader_and_boot_services 清洗集）。
                                             * init 清洗排序后必须复算出同一个值，不等即 halt。
                                             * 用途：校验 init_main_window（npages<<12 == 本字段）
                                             * 与 kernel 窗口的尺寸基准。不是第二事实源。 */
} BootInfoHeader_v2;

/* ========================================================================== */
/* 布局锁                                                                      */
/* ========================================================================== */

#if defined(__cplusplus)
#define BOOTINFO_STATIC_ASSERT(expr, msg) static_assert(expr, msg)
#else
#define BOOTINFO_STATIC_ASSERT(expr, msg) _Static_assert(expr, msg)
#endif

BOOTINFO_STATIC_ASSERT(sizeof(EFI_MEMORY_DESCRIPTORX64) == 48,
                       "v2 内存描述符是 48B 规范化镜像（loader 逐条展开，非 UEFI 原始缓冲）");
BOOTINFO_STATIC_ASSERT(offsetof(EFI_MEMORY_DESCRIPTORX64, PhysicalStart) == 8,
                       "EFI_MEMORY_DESCRIPTORX64.PhysicalStart 偏移漂移");
BOOTINFO_STATIC_ASSERT(offsetof(EFI_MEMORY_DESCRIPTORX64, NumberOfPages) == 24,
                       "EFI_MEMORY_DESCRIPTORX64.NumberOfPages 偏移漂移");

BOOTINFO_STATIC_ASSERT(sizeof(struct loaded_file_entry) == 280,
                       "loaded_file_entry 布局漂移（file_name[256] + padding）");
BOOTINFO_STATIC_ASSERT(offsetof(struct loaded_file_entry, raw_data) == 272,
                       "loaded_file_entry.raw_data 偏移漂移");
BOOTINFO_STATIC_ASSERT(sizeof(struct pass_through_device_info) == 16,
                       "pass_through_device_info 布局漂移");

BOOTINFO_STATIC_ASSERT(sizeof(bootinfo_graphic_info_t) == 32,
                       "gop_info 资产名写死 0x20，图形元信息必须保持 32B");
BOOTINFO_STATIC_ASSERT(sizeof(bootinfo_vm_interval_t) == 32,
                       "bootinfo_vm_interval_t 必须与 kernel vm_interval 同尺寸");
BOOTINFO_STATIC_ASSERT(sizeof(bootinfo_vminterval_t) == 40,
                       "bootinfo_vminterval_t 必须为 40B");

BOOTINFO_STATIC_ASSERT(sizeof(BootInfoHeader_v2) == 104,
                       "v2 BootInfoHeader 布局漂移（改字段必须同步改此断言）");
BOOTINFO_STATIC_ASSERT(offsetof(BootInfoHeader_v2, signature) == 0,  "v2 signature 偏移漂移");
BOOTINFO_STATIC_ASSERT(offsetof(BootInfoHeader_v2, total_size) == 8, "v2 total_size 偏移漂移");
BOOTINFO_STATIC_ASSERT(offsetof(BootInfoHeader_v2, version) == 12,   "v2 version 偏移漂移");
BOOTINFO_STATIC_ASSERT(offsetof(BootInfoHeader_v2, loaded_file_count) == 16, "v2 loaded_file_count 偏移漂移");
BOOTINFO_STATIC_ASSERT(offsetof(BootInfoHeader_v2, loaded_files) == 24,      "v2 loaded_files 偏移漂移");
BOOTINFO_STATIC_ASSERT(offsetof(BootInfoHeader_v2, memory_map_entry_count) == 32, "v2 memory_map_entry_count 偏移漂移");
BOOTINFO_STATIC_ASSERT(offsetof(BootInfoHeader_v2, memory_map_ptr) == 40,         "v2 memory_map_ptr 偏移漂移");
BOOTINFO_STATIC_ASSERT(offsetof(BootInfoHeader_v2, pass_through_device_info_count) == 48, "v2 pass_through count 偏移漂移");
BOOTINFO_STATIC_ASSERT(offsetof(BootInfoHeader_v2, pass_through_devices) == 56,           "v2 pass_through offset 偏移漂移");
BOOTINFO_STATIC_ASSERT(offsetof(BootInfoHeader_v2, gST_ptr) == 64,                "v2 gST_ptr 偏移漂移");
BOOTINFO_STATIC_ASSERT(offsetof(BootInfoHeader_v2, logical_processor_count) == 72, "v2 logical_processor_count 偏移漂移");
BOOTINFO_STATIC_ASSERT(offsetof(BootInfoHeader_v2, vmintervals_count) == 76,       "v2 vmintervals_count 偏移漂移");
BOOTINFO_STATIC_ASSERT(offsetof(BootInfoHeader_v2, vmintervals_array) == 80,       "v2 vmintervals_array 偏移漂移");
BOOTINFO_STATIC_ASSERT(offsetof(BootInfoHeader_v2, uart_base_port) == 88,          "v2 uart_base_port 偏移漂移");
BOOTINFO_STATIC_ASSERT(offsetof(BootInfoHeader_v2, dram_top) == 96,                "v2 dram_top 偏移漂移");
