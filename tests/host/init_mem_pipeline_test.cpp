// ════════════════════════════════════════════════════════════════
// init_mem_pipeline_test — phase 2 内存管线的宿主单测 + 集成测试
//
// 被测三件（全部链真实 .cpp，不做替身）：
//   occupied_property_table   占用声明单（append-only、重叠即失败）
//   basic_allocator           EFI 描述符 → 冻结 pure view / pages_alloc / 回灌
//   page_allocator_v2         mem_map 物化 / free_ram_explore / pages_set
//
// ── 为什么要伪造物理内存 ──────────────────────────────────────────
// 这三个模块把 phyaddr_t 直接当指针解引用（mem_map = (page*)buf_phys），
// 没有"物理内存访问器"这一层。所以宿主侧必须让物理地址真的可写。
//   · 实际被物理写入的只有 mem_map 缓冲（1MB 起、约 total_pages 字节 ≤10.2MB）；
//     声明区间（映像/header/文件）只被登记进账本，模块从不写它们。
//   · 因此只在 main 最开始 MAP_FIXED 保留 [64KB, 64MB) 一个小窗口，地址不做平移
//     ——低 1MB 规则、pages_alloc 从 1MB 起扫、对齐语义全都是真的。
//   · 不能铺满整个物理空间：MAP_FIXED 大范围会覆盖 glibc 之后 mmap 出来的 arena
//     （实测 ASLR 开启时 arena 落在 1GB，被盖掉后 malloc 立刻报 invalid size）。
// 0 .. 0x10000 没有映射：按设计那里只有 IVT/BDA，冻结视图会把低 1MB 整段排除，
// 谁也不会往那里写。真写了就是 SIGSEGV —— 那正是"低 1MB 保护失效"的信号。
//
// ── init 映像符号 ────────────────────────────────────────────────
// page_allocator_v2::init 用 __init_text_start/__init_heap_end 校验"映像已被声明"。
// 本测试用 -Wl,--defsym 把这对符号钉在 32MB（模拟 freeSystemRam 区域）。
// 注意：绝对符号在 PIE 下会被装载基址偏置（实测 93TB），所以本测试必须 -no-pie；
// 而 -no-pie 默认可执行文件在 4MB，正好落在伪造窗口里 —— 因此链接时用
// -Wl,-Ttext-segment=0x10000000 把可执行文件挪到 256MB，窗口 [64KB,64MB) 里就只剩
// 我们自己的匿名页。
//
// ── 场景（每条一个进程：page_allocator_v2 是纯静态单例，只能 init 一次）──
//   ./init_mem_pipeline_test unit                    表 + basic_allocator 单测
//   ./init_mem_pipeline_test integ <json>            全管线
//   ./init_mem_pipeline_test neg_no_image <json>     漏声明 init 映像 → 必须 -7
//   ./init_mem_pipeline_test neg_no_nav <json>       漏回灌导航     → 必须 -6
//
// 编译/运行：cd tests/host && make run_init_mem_pipeline
// ════════════════════════════════════════════════════════════════

#include "init/pages_alloc.h"
#include "init/page_allocator_v2.h"
#include "init/occupied_property_table.h"
#include "init/init_linker_symbols.h"
#include "init/util/printk.h"          // 宿主桩必须与真实签名一致
#include "init/init_v4_adopt.h"
#include "uutils/json_parsers.h"
#include "util/OS_utils.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdarg>
#include <cstdint>
#include <cerrno>
#include <new>
#include <sys/mman.h>

// ════════════════════════════════════════════════════════════════
// 宿主桩
// ════════════════════════════════════════════════════════════════
// init heap → malloc：被测模块只用全局 new/delete（init_heap_v3 不参与本测试）。
void* operator new(size_t n)          { void* p = malloc(n ? n : 1); if (!p) abort(); return p; }
void* operator new[](size_t n)        { return ::operator new(n); }
void  operator delete(void* p) noexcept            { free(p); }
void  operator delete(void* p, size_t) noexcept    { free(p); }
void  operator delete[](void* p) noexcept          { free(p); }
void  operator delete[](void* p, size_t) noexcept  { free(p); }

// 近期 src/init 引入的全局账本单例（本测试只测内存管线，不需要真实值，给零初值桩）
init_ledger_t g_init_ledger = {};
vaddr_t g_phy_window_vbase = 0;

// init_printk → stdout（保持真实签名，走真实格式化入口的声明）
void init_printk(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("[INIT] ", stdout);
    vfprintf(stdout, fmt, ap);
    fputc('\n', stdout);
    va_end(ap);
}

// align_up/align_down 的真实实现在 utils/util.cpp（拖进大量内核依赖），宿主侧按语义补
uint64_t align_up(uint64_t v, uint64_t a)   { return (v + a - 1) & ~(a - 1); }
uint64_t align_down(uint64_t v, uint64_t a) { return v & ~(a - 1); }

// ════════════════════════════════════════════════════════════════
// 断言
// ════════════════════════════════════════════════════════════════
static int g_fail = 0;
static int g_check = 0;

static void ck(bool ok, const char* fmt, ...)
{
    g_check++;
    if (ok) return;
    va_list ap;
    va_start(ap, fmt);
    fputs("  FAIL: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    g_fail++;
}

static const char* type_name(PHY_MEM_TYPE t)
{
    switch (t) {
        case freeSystemRam: return "freeSystemRam";
        case EFI_RESERVED_MEMORY_TYPE: return "Reserved";
        case EFI_LOADER_CODE: return "LoaderCode";
        case EFI_LOADER_DATA: return "LoaderData";
        case EFI_BOOT_SERVICES_CODE: return "BootServicesCode";
        case EFI_BOOT_SERVICES_DATA: return "BootServicesData";
        case EFI_ACPI_MEMORY_NVS: return "ACPIMemoryNVS";
        case EFI_ACPI_RECLAIM_MEMORY: return "ACPIReclaim";
        case EFI_RUNTIME_SERVICES_CODE: return "RuntimeCode";
        case EFI_RUNTIME_SERVICES_DATA: return "RuntimeData";
        case EFI_MEMORY_MAPPED_IO: return "MMIO";
        case OS_MEMSEG_HOLE: return "Hole";
        case OS_RESERVED_MEMORY: return "OsReserved";
        case OS_KERNEL_DATA: return "KernelData";
        default: return "?";
    }
}

// ════════════════════════════════════════════════════════════════
// 物理内存伪造
// ════════════════════════════════════════════════════════════════
// 伪造窗口：[64KB, 64MB)。只覆盖被物理写入的 mem_map 缓冲（≤10.2MB @1MB），
// 以及声明用的映像/header/file 地址（它们只进账本，不写）。
static uint64_t g_phys_lo = 0;
static uint64_t g_phys_hi = 0;
static constexpr uint64_t PHYS_WINDOW_END = 0x4000000ULL;   // 64MB

// 必须在任何 C++ 分配之前调用：此时 [64KB,64MB) 里还没有任何宿主映射，
// 之后 glibc 的 mmap arena 会自动避开这段（它们本来也在 0x7f.. 一带）。
static bool reserve_physical_window()
{
    const uint64_t lo = 0x10000ULL;                  // mmap_min_addr 典型值
    const uint64_t hi = PHYS_WINDOW_END;
    void* p = mmap((void*)(uintptr_t)lo, hi - lo, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (p == MAP_FAILED) {
        fprintf(stderr, "mmap [0x%lx,0x%lx) 失败：%s\n",
                (unsigned long)lo, (unsigned long)hi, strerror(errno));
        return false;
    }
    if ((uintptr_t)p != lo) {
        fprintf(stderr, "mmap 未落在期望地址：got 0x%lx want 0x%lx\n",
                (unsigned long)(uintptr_t)p, (unsigned long)lo);
        return false;
    }
    g_phys_lo = lo;
    g_phys_hi = hi;
    return true;
}

// ════════════════════════════════════════════════════════════════
// 工具
// ════════════════════════════════════════════════════════════════
static const phymem_segment* g_view   = nullptr;
static uint64_t              g_view_n = 0;

static uint64_t free_pages_in(const phymem_segment* v, uint64_t n)
{
    uint64_t pages = 0;
    for (uint64_t i = 0; i < n; i++)
        if (v[i].type == freeSystemRam) pages += v[i].size >> 12;
    return pages;
}

static const phymem_segment* find_seg(const phymem_segment* v, uint64_t n, phyaddr_t start)
{
    for (uint64_t i = 0; i < n; i++)
        if (v[i].start == start) return &v[i];
    return nullptr;
}

static bool seg_contains(const phymem_segment* v, uint64_t n, phyaddr_t pa)
{
    for (uint64_t i = 0; i < n; i++)
        if (pa >= v[i].start && pa < v[i].start + v[i].size) return true;
    return false;
}

static EFI_MEMORY_DESCRIPTORX64* make_descs(const phymem_segment* v, uint64_t n)
{
    EFI_MEMORY_DESCRIPTORX64* d =
        (EFI_MEMORY_DESCRIPTORX64*)calloc(n, sizeof(EFI_MEMORY_DESCRIPTORX64));
    for (uint64_t i = 0; i < n; i++) {
        d[i].Type          = v[i].type;
        d[i].PhysicalStart = v[i].start;
        d[i].NumberOfPages = v[i].size >> 12;
        d[i].Attribute     = 0;
    }
    return d;
}

// mem_map 的"消费者视角"读取：按 free_segs + pure view 反推下标。
// 和 kernel 侧 all_pages_arr 的解析方式一致（索引式，不重定位）。
static bool mm_state_of(phyaddr_t pa, page_state_t& out)
{
    const free_seg_descriptor_t* segs = page_allocator_v2::get_free_segs();
    const uint64_t seg_n = page_allocator_v2::get_free_segs_count();
    const page* mm = (const page*)(uintptr_t)page_allocator_v2::get_mem_map_pbase();
    if (!mm || !segs) return false;

    for (uint64_t i = 0; i < seg_n; i++) {
        const phymem_segment& s = g_view[segs[i].in_pure_memview_idx];
        if (pa < s.start || pa >= s.start + s.size) continue;
        const uint64_t idx = segs[i].baseidx_in_memmap + ((pa - s.start) >> 12);
        out = mm[idx].state;
        return true;
    }
    return false;
}

// ════════════════════════════════════════════════════════════════
// 场景 1：unit —— occupied_property_table + basic_allocator 单测
// ════════════════════════════════════════════════════════════════
static void test_property_table()
{
    printf("── occupied_property_table 单测 ──\n");
    occupied_property_table t;

    ck(t.m_tree.empty(), "新表应为空");
    ck(t.regist(0x100000, 0x1000, page_state_t::init_tmp_use_mem) == 0, "regist 基本用法");
    ck(!t.m_tree.empty(), "regist 后非空");

    // 入参校验：free / 0 / 未对齐 / 溢出
    ck(t.regist(0x200000, 0x1000, page_state_t::free) == -1, "state==free 必须拒绝（free 不是声明）");
    ck(t.regist(0x200000, 0, page_state_t::reserved) == -1, "size==0 必须拒绝");
    ck(t.regist(0x200800, 0x1000, page_state_t::reserved) == -1, "base 未 4K 对齐必须拒绝");
    ck(t.regist(0x200000, 0x1800, page_state_t::reserved) == -1, "size 未 4K 对齐必须拒绝");
    ck(t.regist(0xFFFFFFFFFFFFF000ULL, 0x2000, page_state_t::reserved) == -1,
       "base+size 回绕必须拒绝");

    // 重叠：三种形态都要拒绝，且不得部分写入
    ck(t.regist(0x100000, 0x1000, page_state_t::reserved) == -1, "完全重叠必须拒绝");
    ck(t.regist(0x0FF000, 0x2000, page_state_t::reserved) == -1, "左侧跨叠必须拒绝");
    ck(t.regist(0x100800, 0x2000, page_state_t::reserved) == -1, "右侧跨叠必须拒绝");
    ck(t.m_tree.size() == 1, "被拒绝的 regist 不得留下任何节点");

    // 相邻 / 分离都合法（不要求合并，只要求不重叠）
    ck(t.regist(0x101000, 0x1000, page_state_t::init_tmp_use_mem) == 0, "相邻不同节点合法");
    ck(t.regist(0x300000, 0x3000, page_state_t::kernel_persisit) == 0, "分离节点合法");
    ck(t.m_tree.size() == 3, "应有 3 个节点");

    // 有序性 + 节点内容
    uint64_t prev_end = 0, n = 0;
    for (auto it = t.m_tree.cbegin(); it != t.m_tree.cend(); ++it, ++n) {
        ck(it->base() >= prev_end, "迭代必须 base 升序且不重叠");
        ck((it->base() & 0xFFF) == 0, "节点 base 必须 4K 对齐");
        ck((it->size() & 0xFFF) == 0, "节点 size 必须 4K 对齐");
        ck(it->state != page_state_t::free, "表内节点不得是 free");
        prev_end = it->end();
        if (n == 0) ck(it->base() == 0x100000 && it->pg_cnt == 1, "首节点内容正确");
        if (n == 2) ck(it->base() == 0x300000 && it->pg_cnt == 3, "末节点内容正确");
    }
    ck(n == 3, "遍历节点数 = 3");

    // 析构必须回收所有节点（RBTree 自身无析构）：能跑完且不 double-free 即通过
    {
        occupied_property_table tmp;
        for (uint64_t i = 0; i < 256; i++)
            ck(tmp.regist(0x1000000 + i * 0x1000, 0x1000, page_state_t::reserved) == 0,
               "批量 regist #%lu", (unsigned long)i);
        ck(tmp.m_tree.size() == 256, "批量注册 256 节点");
    }   // ← 析构在此
    printf("  表节点析构：256 节点已回收（无崩溃/无泄漏断言依赖）\n");
}

// 合成 EFI 表：覆盖 sort / fill_holes / reclaim / merge / 低 1MB 落账
static bool test_basic_allocator()
{
    printf("── basic_allocator 单测（合成 EFI 表）──\n");

    EFI_MEMORY_DESCRIPTORX64 descs[] = {
        { .Type = freeSystemRam,             .PhysicalStart = 0x000000, .NumberOfPages = 0x9F },
        { .Type = EFI_RESERVED_MEMORY_TYPE,  .PhysicalStart = 0x09F000, .NumberOfPages = 0x01 },
        { .Type = OS_MEMSEG_HOLE,            .PhysicalStart = 0x0A0000, .NumberOfPages = 0x60 },
        { .Type = EFI_LOADER_CODE,           .PhysicalStart = 0x100000, .NumberOfPages = 0x10 },
        { .Type = EFI_LOADER_DATA,           .PhysicalStart = 0x110000, .NumberOfPages = 0x10 },
        { .Type = EFI_BOOT_SERVICES_CODE,    .PhysicalStart = 0x120000, .NumberOfPages = 0x10 },
        { .Type = EFI_BOOT_SERVICES_DATA,    .PhysicalStart = 0x130000, .NumberOfPages = 0x10 },
        { .Type = EFI_RESERVED_MEMORY_TYPE,  .PhysicalStart = 0x140000, .NumberOfPages = 0x10 },
        { .Type = freeSystemRam,             .PhysicalStart = 0x150000, .NumberOfPages = 0x20 },
    };
    const uint16_t n = (uint16_t)(sizeof(descs) / sizeof(descs[0]));

    ck(basic_allocator::Init(descs, n) == 0, "Init 成功");

    uint64_t vn = 0;
    phymem_segment* v = basic_allocator::get_pure_memory_view(&vn);
    ck(v != nullptr && vn > 0, "pure view 非空");

    // 不变量：升序、无空洞（fill_memory_holes 之后必然首尾相接）
    uint64_t prev_end = 0;
    for (uint64_t i = 0; i < vn; i++) {
        ck(v[i].start >= prev_end, "pure view 升序不重叠");
        ck(v[i].start == prev_end || i == 0, "pure view 段间无空洞（第 %lu 段）", (unsigned long)i);
        ck(v[i].size % 0x1000 == 0, "pure view 段长为页整数倍");
        prev_end = v[i].start + v[i].size;
    }

    // 低 1MB 必须在冻结视图里就被排除（硬件事实，不是分配策略）
    for (uint64_t i = 0; i < vn; i++)
        ck(!(v[i].type == freeSystemRam && v[i].start < 0x100000),
           "低 1MB 不得出现 freeSystemRam（第 %lu 段 @0x%lx）",
           (unsigned long)i, (unsigned long)v[i].start);

    // Loader/BootServices 必须已被回收，并与相邻空闲段合并成 [0x100000,0x140000)
    const phymem_segment* merged = find_seg(v, vn, 0x100000);
    ck(merged && merged->type == freeSystemRam && merged->size == 0x40000,
       "Loader/BootServices 已回收并合并且 [0x100000,0x140000)（实际 %s 0x%lx）",
       merged ? type_name(merged->type) : "null", merged ? (unsigned long)merged->size : 0);
    for (uint64_t i = 0; i < vn; i++)
        ck(v[i].type != EFI_LOADER_CODE && v[i].type != EFI_LOADER_DATA &&
           v[i].type != EFI_BOOT_SERVICES_CODE && v[i].type != EFI_BOOT_SERVICES_DATA,
           "回收后不得残留 Loader/BootServices 类型（第 %lu 段）", (unsigned long)i);
    // Reserved 段必须原样保留，不得被合并/吞噬
    const phymem_segment* keep = find_seg(v, vn, 0x140000);
    ck(keep && keep->type == EFI_RESERVED_MEMORY_TYPE && keep->size == 0x10000,
       "非空闲段之间的 Reserved 不得被合并");

    // pages_alloc：单光标自 1MB 起 first-fit
    ck(basic_allocator::pages_alloc(0x1000) == 0x100000, "pages_alloc 从 1MB 起 first-fit");
    ck(basic_allocator::pages_alloc(0x1000, 16) == 0x110000,
       "pages_alloc 遵守 64KB 对齐（0x101000 之后的下一个 64KB 界）");

    // 原始 pages_set 只按区间匹配、不看类型 → 段外一律 -1
    ck(basic_allocator::pages_set({0x170000, 0x1000}, PHY_MEM_TYPE::OS_KERNEL_DATA) == -1,
       "pages_set 对段外区间返回 -1");
    ck(basic_allocator::pages_set({0x138000, 0x1000}, PHY_MEM_TYPE::OS_KERNEL_DATA) == 0,
       "pages_set 在 freeSystemRam 内成功");
    ck(basic_allocator::pages_set({0x138800, 0x1000}, PHY_MEM_TYPE::OS_KERNEL_DATA) == -1,
       "pages_set 对未对齐区间返回 -1");

    // 回灌守卫：声明区间整段落在非 freeSystemRam 时必须拒绝（否则会改写固件类型）
    {
        occupied_property_table occ;
        ck(occ.regist(0x9F000, 0x1000, page_state_t::reserved) == 0, "登记 Reserved 段");
        ck(basic_allocator::pages_set_from_table(occ) == -1,
           "回灌必须拒绝落在非 freeSystemRam 的声明");
    }
    {
        occupied_property_table occ;
        ck(occ.regist(0x100000, 0x200000, page_state_t::reserved) == 0,
           "登记超出内存表末尾的声明 [1MB,3MB)");
        ck(basic_allocator::pages_set_from_table(occ) == -1,
           "回灌必须拒绝越界声明（否则会静默漏标）");
    }
    {
        // 合法声明 → 回灌成功；效果只能从 pages_alloc 观察：
        // pure view 是冻结快照，pages_set 改的是 EFI 链表，视图不会变（这正是契约）。
        occupied_property_table occ;
        ck(occ.regist(0x150000, 0x20000, page_state_t::init_tmp_use_mem) == 0,
           "登记合法声明 [1.3125MB,1.4375MB)");
        ck(basic_allocator::pages_set_from_table(occ) == 0, "回灌合法声明成功");
        phyaddr_t p = basic_allocator::pages_alloc(0x10000);
        ck(p != ~0ull && !(p < 0x170000 && p + 0x10000 > 0x150000),
           "pages_alloc 跳过已回灌区间（got 0x%lx）", (unsigned long)p);
        const phymem_segment* frozen = find_seg(v, vn, 0x150000);
        ck(frozen && frozen->type == freeSystemRam,
           "pure view 是冻结快照：回灌不得改写它（这是穿越下标契约的前提）");
    }
    return g_fail == 0;
}

// ════════════════════════════════════════════════════════════════
// 场景 2：integ / neg_* —— 完整 phase 2 管线
// ════════════════════════════════════════════════════════════════
static constexpr uint64_t HDR_BASE  = 0x1000000ULL;   // 16MB
static constexpr uint64_t HDR_SIZE  = 0x100000ULL;
static constexpr uint64_t FILE_BASE = 0x1400000ULL;   // 20MB
static constexpr uint64_t FILE_SIZE = 0x300000ULL;

static bool in_declared(phyaddr_t pa)
{
    const uint64_t img_lo = align_down((uint64_t)&__init_text_start, 0x1000);
    const uint64_t img_hi = align_up((uint64_t)&__init_heap_end, 0x1000);
    return (pa >= img_lo && pa < img_hi) ||
           (pa >= HDR_BASE && pa < HDR_BASE + HDR_SIZE) ||
           (pa >= FILE_BASE && pa < FILE_BASE + FILE_SIZE);
}

static int run_integ(const char* json, bool declare_image, bool navigate)
{
    printf("── integ: %s (image=%d nav=%d) ──\n", json, (int)declare_image, (int)navigate);

    uint64_t seg_n = 0;
    phymem_segment* segs = load_and_parse_memory_map(json, seg_n);
    if (!segs || seg_n == 0) { fprintf(stderr, "JSON 解析失败：%s\n", json); return 1; }

    uint64_t max_end = 0;
    for (uint64_t i = 0; i < seg_n; i++) {
        const uint64_t e = segs[i].start + segs[i].size;
        if (e > max_end) max_end = e;
    }
    const uint64_t img_lo = align_down((uint64_t)&__init_text_start, 0x1000);
    const uint64_t img_hi = align_up((uint64_t)&__init_heap_end, 0x1000);
    ck(img_lo == 0x2000000ULL && img_hi == 0x2200000ULL,
       "defsym 注入的映像符号 = [32MB,34MB)（实际 [0x%lx,0x%lx)）",
       (unsigned long)img_lo, (unsigned long)img_hi);

    printf("  输入表：%lu 段，物理上界 0x%lx；伪造窗口 [0x%lx,0x%lx)\n",
           (unsigned long)seg_n, (unsigned long)max_end,
           (unsigned long)g_phys_lo, (unsigned long)g_phys_hi);

    EFI_MEMORY_DESCRIPTORX64* descs = make_descs(segs, seg_n);
    ck(basic_allocator::Init(descs, (uint16_t)seg_n) == 0, "basic_allocator::Init");

    g_view = basic_allocator::get_pure_memory_view(&g_view_n);
    ck(g_view != nullptr && g_view_n > 0, "pure view 非空");
    ck(seg_contains(g_view, g_view_n, img_lo), "init 映像落在 freeSystemRam 内");

    // ── phase 2c：声明单 ──
    occupied_property_table occ;
    if (declare_image) {
        ck(occ.regist(img_lo, img_hi - img_lo, page_state_t::init_tmp_use_mem) == 0,
           "regist init 映像");
        ck(occ.regist(HDR_BASE, HDR_SIZE, page_state_t::init_tmp_use_mem) == 0,
           "regist BootInfoHeader");
        ck(occ.regist(FILE_BASE, FILE_SIZE, page_state_t::init_tmp_use_mem) == 0,
           "regist loaded file");
    } else {
        // 漏声明映像：init 必须自己发现
        ck(occ.regist(HDR_BASE, HDR_SIZE, page_state_t::init_tmp_use_mem) == 0, "regist header");
        ck(occ.regist(FILE_BASE, FILE_SIZE, page_state_t::init_tmp_use_mem) == 0, "regist file");
    }

    if (navigate) {
        // ── phase 2d：回灌（给 pages_alloc 导航）──
        ck(basic_allocator::pages_set_from_table(occ) == 0, "pages_set_from_table");
    } else {
        // 漏回灌：把 [1MB,2MB) 声明占用但故意不告诉 EFI 链表 →
        // pages_alloc 一定从 1MB 起挖到这块，init 的 3b 自检必须抓住。
        ck(occ.regist(0x100000, 0x100000, page_state_t::reserved) == 0,
           "neg_no_nav: 登记 [1MB,2MB) 且不回灌");
    }

    // ── phase 2e：建账 + 物化 ──
    const int r = page_allocator_v2::init(occ);

    if (!declare_image) {
        ck(r == -7, "漏声明 init 映像时 init 必须返回 -7（实际 %d）", r);
        return g_fail;
    }
    if (!navigate) {
        ck(r == -6, "缓冲撞声明时 init 必须返回 -6（实际 %d）", r);
        return g_fail;
    }
    ck(r == 0, "page_allocator_v2::init 成功（实际 %d）", r);
    if (r != 0) return g_fail;

    // ── 账本不变量 ──
    const uint64_t view_free_pages = free_pages_in(g_view, g_view_n);
    const uint64_t total   = page_allocator_v2::total_page_count();
    const uint64_t free    = page_allocator_v2::free_page_count();
    const uint64_t buf_p   = align_up(total, 0x1000) >> 12;
    const uint64_t img_p   = (img_hi - img_lo) >> 12;
    const uint64_t decl_p  = (HDR_SIZE >> 12) + (FILE_SIZE >> 12) + img_p + buf_p;

    ck(total == view_free_pages, "mem_map 覆盖页数 == 视图 freeSystemRam 页数（%lu vs %lu）",
       (unsigned long)total, (unsigned long)view_free_pages);
    ck(free + decl_p == total, "free + 已声明 == total（%lu + %lu vs %lu）",
       (unsigned long)free, (unsigned long)decl_p, (unsigned long)total);

    // 缓冲必须在映射范围内，且状态是 kernel_persisit
    const phyaddr_t buf = page_allocator_v2::get_mem_map_pbase();
    ck(buf >= g_phys_lo && buf + (buf_p << 12) <= g_phys_hi,
       "mem_map 缓冲落在伪造窗口内（0x%lx + %lu 页）", (unsigned long)buf,
       (unsigned long)buf_p);
    ck(buf + (buf_p << 12) <= HDR_BASE,
       "mem_map 缓冲必须落在首个声明区间之前（0x%lx + %lu 页 < 0x%lx）",
       (unsigned long)buf, (unsigned long)buf_p, (unsigned long)HDR_BASE);

    page_state_t st;
    ck(mm_state_of(img_lo, st) && st == page_state_t::init_tmp_use_mem, "映像首页 = init_tmp");
    ck(mm_state_of(img_hi - 0x1000, st) && st == page_state_t::init_tmp_use_mem, "映像末页 = init_tmp");
    ck(mm_state_of(HDR_BASE, st) && st == page_state_t::init_tmp_use_mem, "header 首页 = init_tmp");
    ck(mm_state_of(FILE_BASE + FILE_SIZE - 0x1000, st) && st == page_state_t::init_tmp_use_mem,
       "file 末页 = init_tmp");
    ck(mm_state_of(buf, st) && st == page_state_t::kernel_persisit, "缓冲首页 = kernel_persisit");

    // 全量扫描：非 free 页数必须恰好等于已声明页数（多一处就是漏/错标）
    {
        const page* mm = (const page*)(uintptr_t)buf;
        uint64_t nonfree = 0;
        for (uint64_t i = 0; i < total; i++)
            if (mm[i].state != page_state_t::free) nonfree++;
        ck(nonfree == decl_p, "非 free 页数 == 已声明页数（%lu vs %lu）",
           (unsigned long)nonfree, (unsigned long)decl_p);
    }

    // free_segs 不变量（kernel 侧解析契约）
    {
        const free_seg_descriptor_t* fs = page_allocator_v2::get_free_segs();
        const uint64_t fsn = page_allocator_v2::get_free_segs_count();
        uint64_t expect_iv = 0;
        for (uint64_t i = 0; i < g_view_n; i++)
            if (g_view[i].type == freeSystemRam) expect_iv++;
        ck(fsn == expect_iv, "free_segs 条数 == 视图 freeSystemRam 段数（%lu vs %lu）",
           (unsigned long)fsn, (unsigned long)expect_iv);

        uint64_t prev_base = 0, prev_idx = 0;
        for (uint64_t i = 0; i < fsn; i++) {
            const phymem_segment& s = g_view[fs[i].in_pure_memview_idx];
            ck(s.type == freeSystemRam, "free_segs[%lu] 指向的视图段必须是 freeSystemRam",
               (unsigned long)i);
            ck(s.start > prev_base || i == 0, "free_segs base 单调递增");
            ck(fs[i].baseidx_in_memmap == prev_idx || i == 0,
               "free_segs baseidx 连续（= 前段页数累加）");
            prev_base = s.start;
            prev_idx  = fs[i].baseidx_in_memmap + (s.size >> 12);
        }
    }

    // ── free_ram_explore ──
    {
        phyaddr_t prev = 0;
        for (int k = 0; k < 8; k++) {
            phyaddr_t p = page_allocator_v2::free_ram_explore(1);
            ck(p != 0, "explore #%d 必须成功", k);
            ck((p & 0xFFF) == 0, "explore 返回页对齐");
            ck(!in_declared(p), "explore 不得交出已声明页（0x%lx）", (unsigned long)p);
            ck(p > prev, "explore 单调推进（0x%lx > 0x%lx）", (unsigned long)p, (unsigned long)prev);
            prev = p;
        }
        phyaddr_t a = page_allocator_v2::free_ram_explore(4, 21);
        ck(a != 0 && (a & ((1ULL << 21) - 1)) == 0, "explore 遵守 2MB 对齐（0x%lx）",
           (unsigned long)a);
    }

    // ── pages_set 参数校验与状态写入 ──
    ck(page_allocator_v2::pages_set({HDR_BASE, 0}, page_state_t::free) == -1, "size==0 必须拒绝");
    ck(page_allocator_v2::pages_set({HDR_BASE + 0x800, 0x1000}, page_state_t::free) == -1,
       "未对齐必须拒绝");
    {
        // 跨空洞：视图里相邻的 freeSystemRam 之间不存在（已被合并/隔断），
        // 取一个必然跨越非 free 段的区间 → 覆盖不足必须 -1
        phyaddr_t hole = 0;
        for (uint64_t i = 0; i + 1 < g_view_n; i++)
            if (g_view[i].type != freeSystemRam) { hole = g_view[i].start; break; }
        if (hole) {
            ck(page_allocator_v2::pages_set({hole, 0x1000}, page_state_t::reserved) == -1,
               "落在非 freeSystemRam 的 pages_set 必须 -1（0x%lx）", (unsigned long)hole);
        }
    }
    {
        // 归还：声明单早就析构了，此时"归还"只作用于 mem_map
        const uint64_t before = page_allocator_v2::free_page_count();
        ck(page_allocator_v2::pages_set({FILE_BASE, FILE_SIZE}, page_state_t::free) == 0,
           "pages_set 归还 loaded file");
        ck(page_allocator_v2::free_page_count() == before + (FILE_SIZE >> 12),
           "归还后 free 计数增加 %lu", (unsigned long)(FILE_SIZE >> 12));
    }

    printf("  total=%lu free=%lu buf=0x%lx declared=%lu\n",
           (unsigned long)total, (unsigned long)free, (unsigned long)buf,
           (unsigned long)decl_p);
    return g_fail;
}

// ════════════════════════════════════════════════════════════════
int main(int argc, char** argv)
{
    if (argc < 2) {
        fprintf(stderr,
            "用法: %s unit | integ <json> | neg_no_image <json> | neg_no_nav <json>\n",
            argv[0]);
        return 2;
    }
    const char* scen = argv[1];

    // 必须最先执行：任何 C++ 分配之前把物理窗口占住（见头注释）
    if (!reserve_physical_window()) return 1;

    if (strcmp(scen, "unit") == 0) {
        test_property_table();
        test_basic_allocator();
    } else if (argc >= 3) {
        const char* json = argv[2];
        if      (strcmp(scen, "integ") == 0)        run_integ(json, true,  true);
        else if (strcmp(scen, "neg_no_image") == 0) run_integ(json, false, true);
        else if (strcmp(scen, "neg_no_nav") == 0)   run_integ(json, true,  false);
        else { fprintf(stderr, "未知场景：%s\n", scen); return 2; }
    } else {
        fprintf(stderr, "场景 %s 需要 <json> 参数\n", scen);
        return 2;
    }

    printf("%s: %d checks, %d failed\n", g_fail ? "FAIL" : "PASS", g_check, g_fail);
    return g_fail ? 1 : 0;
}
