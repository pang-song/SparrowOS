#include "debug/kptrace.h"
#include "abi/os_error_definitions.h"

// 符号表服务：直接解释 abi/ksym_file.h 的 v2 布局。
// 所有指针都指向映射好的只读资产，查表本身无分配、无锁（表在 bring-up
// 完成后不再变化；relocate 只在转生路径调用）。

phyaddr_t ksymmanager::phybase;
vaddr_t ksymmanager::virtbase;
const ksym_file_head_t* ksymmanager::head;
const main_table_entry_t* ksymmanager::table;
const uint64_t* ksymmanager::name_offsets;
uint32_t ksymmanager::entry_count;

namespace {

// [off, off+bytes) 必须完全落在文件字节数 limit 内。
bool span_ok(uint64_t off, uint64_t bytes, uint64_t limit)
{
    return off <= limit && bytes <= limit - off;
}

}  // namespace

int ksymmanager::bind(vaddr_t vbase, uint64_t mapped_bytes)
{
    if (vbase == 0 || mapped_bytes < KSYM_FILE_HEAD_BYTES) return -1;

    const auto* h = reinterpret_cast<const ksym_file_head_t*>(vbase);
    if (h->magic != KSYM_FILE_MAGIC) return -1;
    if (h->version != KSYM_FILE_VERSION) return -1;
    if (h->head_size != KSYM_FILE_HEAD_BYTES) return -1;
    // 文件自称的长度不能超过实际映射的字节数（页对齐之后通常更大）。
    if (h->file_size < KSYM_FILE_HEAD_BYTES || h->file_size > mapped_bytes) return -1;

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

int ksymmanager::Init(vm_interval* entry, uint64_t file_size)
{
    if (!entry) return -1;
    if (bind(entry->vbase(), file_size) != 0) return -1;
    phybase = entry->pbase();
    virtbase = entry->vbase();
    return OS_SUCCESS;
}

int ksymmanager::relocate(vm_interval* new_entry, uint64_t file_size)
{
    if (!new_entry || !new_entry->vbase() || file_size == 0) return -1;
    if (bind(new_entry->vbase(), file_size) != 0) return -1;
    phybase = new_entry->pbase();
    virtbase = new_entry->vbase();
    return OS_SUCCESS;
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
