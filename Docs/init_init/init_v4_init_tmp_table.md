此文档是在~/PS_git/OS_pj_uefi/kernel/Docs/abi/page_table_switch.drawio这个顶层设计之后对init_tmp_table的生命周期以及结构进行设计的文档。
首先这个表是低一半页表，总体结构：
[0,32T)临时蹦床，给uefi_loader从loader跳到init.elf入口处
[32T,128T)活动区，这个地区才是init.elf的mmu可以为所欲为，自由映射的地方
活动区内部结构：[32T,32T+IMG_TOP)整个init.elf在对应ld里面占的位置，进一步结构自己看ld
identical_window：恒等映射窗口，基址1GB对齐，尺寸dram_top（“恒等”仅指 pbase=0，准确形态见下方 D1 补充）
其它区间
图中E1的loader交付的页表要首先确认自己蹦床区内自己能工作，以及交付活动区里面恰好 6 条映射（见下方「补充：映射账本 vmintervals」）：init.elf 的 5 个 PT_LOAD 段 + 一个恒等映射窗口。这 6 条在 init_tmp_table 里【按账本 access_bits 原样铺】——不是“先全权能 RWX、克隆时再收紧”，init 的 walk 全量验收会逐叶子对账 RWX / is_kernel / is_global，两边必须同源（2026-10-27 落地时修正过口径）。所谓“全部权能”指的是 E2 全量深拷贝让 init 在换表后能力不丢，不是每段都 RWX。
E2 的切换是【能力保留】换表：kernel_tmp_table 的低半 P2 = P1 的【全量深拷贝】（映像 5 段、guard 洞、恒等窗口、init 自己映射的 MMIO 段全部带走，绝不合并相邻条目），再加 init 私有的高半 P3。所以 E2 之后 init 的窗口与 MMIO 映射依然有效，`page_allocator_v2` 依赖的窗口照常可用，`g_phy_window_vbase` 自始至终 = arg1、不切换；kernel 窗口只归 kernel 用（kernel 入口的 arg1）。
E2 换表之后【立即】DFS 旧根（init_tmp_table），把它全部页表页（含根页）`pages_set(free)` 释放——P2 是新页表页，旧表已经没人引用，不需要“留着等 kernel BFS 收”（kernel 的 BFS 是从 kernel_tmp_table 出发的，看不到 init_tmp_table）。
kernel 的低半段（0x4000..0x7FFF 的 ap_bootstrap/realmode/IDT 表）【不由 init 负责】：init 只加载 kernel 的 4 个高半段；低半 trampoline 由 kernel.elf 自己从 kimg 找到并装载（`mem_init::load_low_half_segments`）。所以 kernel 里补低半 IDT 的动作（`ap_init_patch_idt_pe`）必须放在那之后、`APs_bringup` 之前，不能放在 `_kernel_Init`——2026-10-27 落地时正是踩了这个坑（CR2=0x6228 #PF）。

补充：kernel_high_half_single_pgtable_partion（2026-10-25 设计方拍板）

· 改名：旧名 kernel_lt_table 废弃。旧名里的“table”总被读成“一张完整的 PML4 根”，
  AI 已经踩过这个坑；新名把三件事写进名字：高半 / 单一（单例）/ 页表分区。
· 本质：它 = PDPT_high_half —— 256 个 PDPT 页 / 1MB 物理连续，不是 PML4 根。
  只有【kernel 稳态根】把它挂在 PML4E[256..511]：kernel_table（E3 之后）与
  任意用户 AddressSpace；kernel_tmp_table（P3 是 init 私有高半）与
  panic_table（高半空，D8 v1 fail-closed）【都不挂】，见
  init_v4_mmu_root_partition_draft.md #5。
· 代码实体：src/include/memory/AddresSpace.h 里的纯静态类 KspacePageTable，
  底层页表原语 —— kspaceUPpdpt（指针）/ kspace_uppdpt_phyaddr（物理基址）/
  high_half_template（PML4E 模板）。所谓“预铺 / 挂载”最终都落到这三个东西上。
· 由此推出的两条硬约束：
  1) 这 1MB 必须是物理连续的一整块（256 页），由 boot 期预铺者一次分配；
  2) PML4E[256..511] 只有这一份所有权 —— 任何根想改内容都必须走 KspacePageTable，
     不许自己另建一张高半 PDPT。

补充：identical_window 的准确形态（回答 D1，2026-10-25 设计方拍板）

· 形态：pbase = 0 的偏移保持窗口 —— VA = vbase + PA，尺寸 = dram_top；
  vbase 1GB 对齐，且必须落在活动区 [32T,128T) 内。
· “identical”指 pbase = 0（偏移不变），不是 vbase = 0：
  DRAM 物理地址不可能在 32T 以上，“VA==PA 的真恒等”与“在活动区”不可兼得，
  这里取后者。蹦床区 [0,32T) 只归 uefi_loader 使用，交付完毕后整体可弃。
· 覆盖范围只有 DRAM [0,dram_top)。MMIO（GOP 帧缓冲、HPET）不在窗口内，
  由 init 认领 init_tmp_table 与 partition 之后、初始化 GOP 之前自行映射
  （D6 已结案：FB 按 WC、HPET 按 UC，各自在活动区挑 VA）。
  ⚠ 线性窗口会顺带把 dram_top 以下的 MMIO 洞也映射成 WB——这不是错，
  但纪律是【任何 MMIO PA 都不许走窗口】，否则 cache 属性就错了。
· 每个世界有且仅有一个窗口，vbase 各不相同：
  init 世界：活动区内，由 uefi_loader 选定，经 arg1 交付；
  kernel 世界：高半，即 Kspace_phyaddr_access_window 资产，由 init phase 3b 建好。
· 窗口基址依然是“运行时值”：不写成编译期常量、不写进 ABI 地址表，
  只是从“隐式推导”改成“由生产者显式交付”（见下一条）。
· 【2026-10-27 修正】E2 之后 init 的窗口【仍在】：P2 是 P1 的全量深拷贝，
  init 的窗口 / MMIO / 映像都带走，`g_phy_window_vbase` 全程 = arg1 不切换。
  kernel 窗口（高半）只给 kernel 用，init 不得改用它（改了反而踩不到自己的东西）。

补充：映射账本 vmintervals（2026-10-27 设计方拍板）

· 内容固定 6 条、严格名字匹配（名字宏见 src/include/abi/bl_to_init_abi.h）：
    text / stack / rodata / data / bss  → init_v4.ld 的 5 个 PT_LOAD
    init_main_window                    → loader 的 [0, dram_top) 窗口
· loader 只允许这 6 条落在活动区。trampoline [0,32T)、页表页、bootinfo 包
  都【不进】账本：trampoline 是 foreign，页表页靠 init DFS 从 CR3 自己发现，
  包经 arg0 直接可读。
· 一个名字 = 一段物理连续 run（1GB / 2MB 大页由 loader 决定，账本只报 4K 粒度）；
  段间 guard 洞不在账本里——“没有映射”就是没有。
· access_bits / cache_strategy = 【实际权限】：loader 按这组位铺 P1 叶子，P2 全量深拷贝原样重铺同一组位；init 的 walk 全量验收逐叶子对账。
  硬准入：is_kernel=1、is_readable=1、is_global=0；access 全零 = 圈地/不映射（深拷贝跳过，trampoline 不走这条）。
· 【映射账本 ≠ 所有权账本】：window 是一张 DRAM 视图，底层页不是 init 的财产，
  绝不能进占用表（occ / mem_map）。init 的所有权登记是另外 4 类：
  5 个映像段（账本的 ppn）+ loaded_files + bootinfo 包（total_size）+ DFS 出来的页表页。

补充：dram_top 字段（2026-10-27 设计方拍板）

· 现状问题：dram_top 一直是【隐式推定】——init 在 basic_allocator::Init 清洗后
  取 freeSystemRam 段的最高末尾；loader 建窗口时则有自己的口径，两边没有任何
  对账机制，差一截就出现“窗口有洞 / kernel 窗口覆盖不到”。
· 新契约：v2 头补一个 `uint64_t dram_top`（见 ABI 头）。
  - loader：ExitBootServices 之后【只读不改】内存表，按 init 的同一口径推算
    最高末尾（freeSystemRam ∪ 会被清洗成 freeSystemRam 的类型，即真 DRAM 上界），
    写进字段；
  - init：basic_allocator::Init 排序清洗后复算同一个值，与字段逐字节相等，
    不等 halt。这是交叉校验，不是第二事实源。
  - 自洽约束：`init_main_window.npages << 12 == dram_top`，且 `vpn<<12 == arg1`。
· 用途：窗口尺寸、kernel 窗口（`align_up(dram_top, 1GB)`）的基准。
· ⚠ 实现前必须核对 `basic_allocator::Init` 里 `pure_view` 在 0x100000000 处的
  截断逻辑（`pages_alloc.cpp:479-484`）：若 init 侧在 4GB 处截断，而 loader
  按全表算，不变量必然对不上——要么两边同口径，要么去掉该截断。

补充：换乘参数 —— arg0 / arg1（回答 D2，取 B-寄存器，2026-10-25 设计方拍板）

两次跨世界跳转统一两个参数，不再是“只给一个基址”：

  arg0 = 重定位后的虚拟地址（在目标世界页表下、落地即可解引用的那个地址）
  arg1 = 窗口基址（目标世界 identical_window 的 vbase）

· uefi_loader -> init.elf
    arg0 = bootinfo 的 VA = init_window_vbase + bootinfo_pa
    arg1 = init_window_vbase
  两个值 loader 都现成：窗口它自己建，bootinfo 物理页它自己分。
  E1 约束不变：跳转前 mov cr3, init_tmp_table；arg0 在该表下可译。

· init.elf -> kernel.elf（phase 4.5 的 iret 帧）
    arg0 = 信息包的 VA = kernel_window_vbase + pkt_pa
    arg1 = kernel_window_vbase
  两个值 init 也都现成：窗口是 phase 3b 建进 kernel 高半的，包是 page_allocator_v2 分的。
  E2 换表后两者都仍然有效（高半经 kernel_high_half_single_pgtable_partion 续命）。

为什么非两个参数不可：
  · 只给 arg0：能读包，但包里的东西全是 PA，读到一个 PA 又不会换算。
  · 只给 arg1：会换算了，但“包在哪”本身还得先换算 —— 而包的位置正是要问的。
  · 两个都给：入口第一句 arg0 直接读包，包内一律 arg1 + 字段值。

消费侧纪律（三个世界同一套）：
  1. 入口第一件事：pkg = arg0，window = arg1，写进本二进制自己的 main_window_vbase。
  2. 一切物理访问：window + pa；一切包内外部物理指针：window + 字段值。
  3. 不许在入口“猜”窗口（走 CR3、扫表、按经验偏移都不行），arg1 是唯一来源。
  4. 包内字段分两类，别混：
       · 外部物理地址（loaded_files[].raw_data / pass_through specify_data /
         gST_ptr / FrameBufferBase / XsdtAddress）—— 保持 PA，不重定位，谁消费谁换算；
       · 包内结构偏移（phymem_segments / properties_table / free_segs_descriptors_table）
         —— 仍由 link_init_to_kernel_header 按 arg0 重链成包内 VA。
     于是包的结构在两个世界完全同构，loader / init 不必逐字段改写。
  5. 映像本体例外：init.elf 自己住在活动区，VA 直接可用；只有“把 &__init_* 当 PA”
     的那几处需要 init_image_pbase + (va - INIT_BASE)。

落到代码的骨架（登记形状，尚未实施）

uefi_loader
  · 破坏性分段加载 init.elf：按 init_v4.ld 的 5 个 PT_LOAD 各自 AllocateAnyPages
    （一次性取整段、按 phdr 落内容、memsz>filesz 清零、guard 洞按 4K 粒度跳过），
    p_paddr 一律忽略；所有分配（映像 5 段 / 页表页 / 包 / loaded files）一律
    EfiBootServicesData
  · 建 init_tmp_table：trampoline [0,32T) + 6 条账本映射（5 段按 PHDR 权限 + 窗口 RW）；
    PML4[256..511] 全空
  · 出包：GetMemoryMap → 逐条展开成 48B 的 EFI_MEMORY_DESCRIPTORX64 再写进包
    （v2 不携带 entry_size，loader 必须做 stride 归一化）；实测 dram_top；
    vmintervals 6 条 + 名字字符串放包尾，total_size 覆盖整包
  · E1：mov cr3, init_tmp_table；rdi = bootinfo_va；rsi = init_window_vbase；jmp e_entry

init.elf
  · _init_entry：删掉自己的 mov cr3（CR3 由 loader 交）；先把 rsi 存进不参与后续
    调用的寄存器 —— 现有代码紧接着用 rsi 传 MSR 值（0x0407050600070106），会直接
    覆盖 arg1；再原样把 (rdi, rsi) 交给 init_main
  · init_main(header_va, window_vbase)：第一句把 window_vbase 写进 init 自己的
    main_window_vbase（与 kernel 侧同名不同体，各二进制各一份），此后 PHYACC_VA 可用，
    且【全程不再切换】（E2 之后窗口仍在，见 P2 全量深拷贝）
  · 入口登记（顺序不可变，且在此之前不得发任何页）：
      basic_allocator::Init(清洗) → dram_top 与包字段对账（不等 halt）
      → occ 登记：账本 5 段的 ppn + loaded_files + 包（total_size）
        + DFS 从 CR3 出发的全部页表页（记 kernel_pgtable，PS 位要处理，
          高半非空即拒绝 adopt）
      → pages_set_from_table → page_allocator_v2::init
  · T1 adopt：只登记不铺页；校验 arg1 / npages / 1GB 对齐 / 活动区内 / 与映像不重叠
    init_va_to_pa：查账本 5 条映像区间（不再有 init_image_pbase）
  · init 侧所有外部物理指针改成 PHYACC_VA(...)：memory_map_ptr、loaded_files[].raw_data、
    gST_ptr / RSDP / XSDT、initramfs；page_allocator_v2 的 mem_map 也走窗口
    FrameBufferBase / HPET 是 MMIO，不走窗口——认领页表后自己按 WC / UC 映射
  · 删掉 phase 3b 的 transient identity_map（[0x1000,dram_top) → 自身 VA）：
    那是 v3 的恒等兜底，v4 由 loader 交来的窗口取代，init_tmp_table 里那一份是唯一通道
  · kernel_mmu 的页表页指针（root_table / pdpt_base / pd_base / pt_base /
    page_table_page_empty / pgallocator::free）全部改成 PHYACC_VA(pa)
  · phase 4.5：P2 = P1 的全量深拷贝（含窗口 / MMIO，guard 不合并）；
    pkt_va = kernel_window_vbase + pkt_pa；arg1 从资产树 “phyaddr_window mem” 取 vbase；
    iret 帧 rdi = pkt_va、rsi = kernel_window_vbase
    mov cr3 之后【立即】DFS 旧根 init_tmp_table，释放其全部页表页（含根页）

kernel.elf
  · _kernel_Init：同样先把 rsi 存起来（现有代码也用 rsi 传 MSR 值）
  · exec_env_prepare(pkg_va, window_vbase)：第一句写 main_window_vbase；
    info_pkg_validate + asset_view_init / page_frame_state_mgr::adopt
    全部走 VA，不再对 PA 解引用（E2 之后包里没有任何 identity 可依靠）
  · 资产消费改为**只读视图**：info_pkg_validate 只校验不改写，asset_view 的
    name/data 指针直接指向包内；不 pour、不深拷贝、无 deal/dispose。
  · 包本身是 page_allocator_v2 的 8 页 transfer_package（非 free，FPA 永不再
    分配），因此**有意常驻**而不是焚包——32KB 换取零堆依赖的资产读取。

以上为已拍板项。D4（页表页账本 → DFS）、D6（MMIO → init 自映射）、A4（loader 快照
字段）、dram_top（补字段）已结案；D1 已以“pbase=0 偏移保持窗口 + arg1 交付”落地。
其余（D3 双世界 arena、D5 预铺/重铺所有权、D7 字段级矩阵的落地、D10–D13）
仍在 init_v4_init_tmp_table_decisions.md，未决。
