#include "debug/kptrace.h"
#include "abi/os_error_definitions.h"
#include "abi/asset_names.h"
#include "abi/src_loc.h"
#include "boot/asset_view.h"
#include "init/init_fatal.h"
#include "init/initramfs_lookup.h"
#include "log/init_printk.h"
#include "memory/FreePagesAllocator.h"
#include "memory/main_phyaddr_access_window.h"

// 符号表服务：直接解释 abi/ksym_file.h 的 v2 布局。
// 所有指针都指向 ksym_private_init() 拷入的 kernel_persisit 私有连续页，
// 查表本身无分配、无锁（表在 bring-up 完成后不再变化）。

phyaddr_t ksymmanager::phybase;
vaddr_t ksymmanager::virtbase;
const ksym_file_head_t* ksymmanager::head;
const main_table_entry_t* ksymmanager::table;
const uint64_t* ksymmanager::name_offsets;
uint32_t ksymmanager::entry_count;

namespace {

// kernel .bss 静态私有描述（零初始化 POD，不依赖任何全局 C++ 构造）。
// 生命周期 = 整机；pages 标 kernel_persisit，panic 世界也不会回收。
struct ksym_private_file_t {
    phyaddr_t pbase;    // 私有区间物理基址（4K 对齐）
    uint64_t  bytes;    // 原始文件字节数（未页对齐）
    vaddr_t   vbase;    // 经主窗口映射的 VA（PHYACC_VA(pbase)）
    uint32_t  state;    // 0 = 未就绪，1 = 已校验就绪
    uint32_t  reserved;
};

static ksym_private_file_t s_ksym_private = {};

// [off, off+bytes) 必须完全落在文件字节数 limit 内。
bool span_ok(uint64_t off, uint64_t bytes, uint64_t limit)
{
    return off <= limit && bytes <= limit - off;
}

}  // namespace

int ksymmanager::bind(vaddr_t vbase, uint64_t mapped_bytes, uint64_t exact_bytes)
{
    if (vbase == 0 || mapped_bytes < KSYM_FILE_HEAD_BYTES) return -1;
    if (exact_bytes < KSYM_FILE_HEAD_BYTES || exact_bytes > mapped_bytes) return -1;

    const auto* h = reinterpret_cast<const ksym_file_head_t*>(vbase);
    if (h->magic != KSYM_FILE_MAGIC) return -1;
    if (h->version != KSYM_FILE_VERSION) return -1;
    if (h->head_size != KSYM_FILE_HEAD_BYTES) return -1;
    // 文件自称的长度不能超过实际拷入的字节数；实际拷贝又不得超过页对齐区间。
    if (h->file_size < KSYM_FILE_HEAD_BYTES || h->file_size > exact_bytes) return -1;
    if (h->file_size > mapped_bytes) return -1;

    const uint64_t limit = h->file_size;
    const uint64_t n = h->symbol_count;
    const uint64_t u = h->unique_name_count;

    // entry_count 是 uint32_t：表本身也不该有 40 亿条符号。
    if (n > 0xFFFFFFFFull) return -1;
    // 先按元素尺寸挡住乘法溢出，再判区间。
    if (n > limit / KSYM_MAIN_ENTRY_BYTES) return -1;
    if (!span_ok(h->symbol_table_off, n * KSYM_MAIN_ENTRY_BYTES, limit)) return -1;
    if (u > limit / sizeof(uint64_t)) return -1;
    if (!span_ok(h->name_offsets_off, u * sizeof(uint64_t), limit)) return -1;
    if (!span_ok(h->name_order_off, n * sizeof(uint64_t), limit)) return -1;
    if (!span_ok(h->name_blob_off, h->name_blob_size, limit)) return -1;
    if (h->build_id_size != 0 && !span_ok(h->build_id_off, h->build_id_size, limit))
        return -1;

    const uint8_t* base = reinterpret_cast<const uint8_t*>(vbase);
    head = h;
    table = reinterpret_cast<const main_table_entry_t*>(base + h->symbol_table_off);
    name_offsets = reinterpret_cast<const uint64_t*>(base + h->name_offsets_off);
    entry_count = static_cast<uint32_t>(n);
    return 0;
}

int ksymmanager::init_private(phyaddr_t pbase, vaddr_t vbase,
                              uint64_t exact_bytes, uint64_t mapped_bytes)
{
    if (pbase == 0 || vbase == 0) return -1;
    if (bind(vbase, mapped_bytes, exact_bytes) != 0) return -1;
    phybase = pbase;
    virtbase = vbase;
    return OS_SUCCESS;
}

void ksym_private_init()
{
    if (s_ksym_private.state == 1) return;

    // ① 从资产视图找到原始 initramfs 镜像（movable：{base_ppn, size}）。
    //     boot-only：本函数在 basic_init 的 mem_init() 后立即调用一次（早于
    //     B4 initramfs_release）；成功后 state==1 幂等短路，B4 之后资产悬垂
    //     （dangling after B4 release），不得再进入本路径。
    const asset_view_entry* e = asset_find(asset_names::initramfs);
    if (!e || !e->data || e->kind != ASSET_KIND_MOVABLE_FILE ||
        e->desc_size != sizeof(movable_file_entry_t)) {
        init_printk("[ksym] initramfs movable asset missing/invalid");
        init_fatal::halt(SRC_LOC());
    }
    const movable_file_entry_t ramfs =
        *reinterpret_cast<const movable_file_entry_t*>(e->data);
    if (ramfs.base_ppn == 0 || ramfs.size == 0) {
        init_printk("[ksym] initramfs descriptor empty");
        init_fatal::halt(SRC_LOC());
    }
    const phyaddr_t ramfs_pa = ramfs.base_ppn << 12;
    const vaddr_t   ramfs_va = static_cast<vaddr_t>(PHYACC_VA(ramfs_pa));
    const auto* hdr = reinterpret_cast<const initramfs_header_v1*>(ramfs_va);

    // ② 镜像为 v2（header.version == 1），initramfs_lookup 走 v2 inode/dentry
    //    树路径查找（B6 起 v0 分支已退役）；返回值与 hdr 同址空间 = 内核窗口 VA。
    //    资产 .size 已是真实 file_size（Phase 2.5 校验用值），下方边界检查以它为
    //    上界；Phase 2.5 已在 init 世界全量校验过整图 checksum/树结构。
    //    本函数只在 mem_init() 后、B4 initramfs_release 前调用一次，随后把
    //    /ksym_kernel.ksym 复制进独立 kernel_persisit 私有区间；B4 释放原始镜像
    //    后符号表服务不再依赖它，也不经过 VFS 或 ksymbols 资产。
    uint64_t file_bytes = 0;
    const uint64_t file_va =
        initramfs_lookup(hdr, "/ksym_kernel.ksym", &file_bytes);
    if (file_va == 0 || file_bytes == 0) {
        init_printk("[ksym] /ksym_kernel.ksym not found in initramfs");
        init_fatal::halt(SRC_LOC());
    }
    // 文件范围必须完整落在 initramfs 资产描述内（坏元数据 fail-closed）。
    if (file_va < ramfs_va ||
        file_va - ramfs_va > ramfs.size ||
        file_bytes > ramfs.size - (file_va - ramfs_va)) {
        init_printk("[ksym] /ksym_kernel.ksym out of initramfs asset bounds");
        init_fatal::halt(SRC_LOC());
    }
    if (file_bytes > (~0ULL - 0xFFFULL)) {
        init_printk("[ksym] bad ksym size 0x%lx", (unsigned long)file_bytes);
        init_fatal::halt(SRC_LOC());
    }
    const uint64_t aligned_bytes = (file_bytes + 0xFFFULL) & ~0xFFFULL;

    // ③ 独立连续物理页：必须 kernel_persisit（D5/§8 — 不得标 kernel_file_property
    //    或 user_file；panic 回收序把前者当可晚回收临时文件）。精确页分配，
    //    页面数与页对齐后的字节数严格匹配。
    KURD_t ak{};
    const phyaddr_t pbase = FreePagesAllocator::alloc(
        aligned_bytes, BUDDY_ALLOC_EXACT, page_state_t::kernel_persisit, ak);
    if (pbase == 0 || pbase == FreePagesAllocator::INVALID_ALLOC_BASE ||
        error_kurd(ak)) {
        init_printk("[ksym] private alloc failed: bytes=0x%lx pages=%lu",
                    (unsigned long)aligned_bytes,
                    (unsigned long)(aligned_bytes >> 12));
        init_fatal::halt(SRC_LOC());
    }
    const vaddr_t vbase = static_cast<vaddr_t>(PHYACC_VA(pbase));

    // ④ 拷贝原始文件字节，并清零末页尾部（file_bytes 未必 4K 对齐）。
    __builtin_memcpy(reinterpret_cast<void*>(vbase),
                     reinterpret_cast<const void*>(file_va), file_bytes);
    if (aligned_bytes > file_bytes) {
        __builtin_memset(reinterpret_cast<void*>(
                             static_cast<uintptr_t>(vbase + file_bytes)),
                         0, aligned_bytes - file_bytes);
    }

    // ⑤ 填 .bss 私有结构 + 完成 v2 文件头/表边界校验并绑定查询指针。
    s_ksym_private.pbase    = pbase;
    s_ksym_private.bytes    = file_bytes;
    s_ksym_private.vbase    = vbase;
    s_ksym_private.reserved = 0;
    if (ksymmanager::init_private(pbase, vbase, file_bytes, aligned_bytes) != 0) {
        init_printk("[ksym] private image validation failed: bytes=0x%lx",
                    (unsigned long)file_bytes);
        init_fatal::halt(SRC_LOC());
    }
    s_ksym_private.state = 1;
    init_printk("[ksym] private ready: pbase=0x%lx vbase=0x%lx bytes=0x%lx entries=%u",
                (unsigned long)pbase, (unsigned long)vbase,
                (unsigned long)file_bytes,
                (unsigned)ksymmanager::get_entry_count());
}

const ksym_file_head_t* ksymmanager::get_header()
{
    return head;
}

const main_table_entry_t* ksymmanager::get_entry(uint32_t index)
{
    if (!table || index >= entry_count) return nullptr;
    return &table[index];
}

const char* ksymmanager::name_of_name_id(uint64_t name_id)
{
    if (!head || name_id >= head->unique_name_count) return nullptr;
    const uint64_t off = name_offsets[name_id];
    if (off >= head->name_blob_size) return nullptr;
    return reinterpret_cast<const char*>(head) + head->name_blob_off + off;
}

bool ksymmanager::lookup_near(vaddr_t addr, ksym_hit& out)
{
    if (!table || entry_count == 0) return false;
    // 地址低于主表首条：没有可用的"前置符号"。
    if (addr < table[0].entry_vaddr) return false;

    // 二分最后一个 entry_vaddr <= addr 的引索。
    uint32_t lo = 0;
    uint32_t hi = entry_count;   // 半开区间 [lo, hi)
    while (lo + 1 < hi) {
        const uint32_t mid = lo + (hi - lo) / 2;
        if (table[mid].entry_vaddr <= addr) lo = mid;
        else hi = mid;
    }

    const main_table_entry_t& e = table[lo];
    out.name = name_of_name_id(e.name_id);
    if (!out.name) return false;
    out.vaddr = e.entry_vaddr;
    out.size = e.sym_size;
    out.type = e.sym_type;
    out.visibility = e.sym_visibility;
    return true;
}

const char* ksymmanager::name_at(vaddr_t addr)
{
    ksym_hit hit;
    if (!lookup_near(addr, hit)) return nullptr;
    if (hit.vaddr != addr) return nullptr;
    return hit.name;
}

phyaddr_t ksymmanager::get_phybase()
{
    return phybase;
}

vaddr_t ksymmanager::get_virtbase()
{
    return virtbase;
}

uint32_t ksymmanager::get_entry_count()
{
    return entry_count;
}
