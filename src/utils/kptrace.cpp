#include "debug/kptrace.h"
#include "abi/os_error_definitions.h"
phyaddr_t ksymmanager::phybase;
 vaddr_t ksymmanager::virtbase;
 symbol_entry* ksymmanager::symbol_table;//虚拟地址
uint32_t ksymmanager::entry_count;
uint32_t ksymmanager::entry_size;
int ksymmanager::Init(vm_interval* entry,uint64_t file_size)
{
    phybase = entry->pbase();
    virtbase = entry->vbase();
    symbol_table = (symbol_entry*)virtbase;
    entry_size = file_size;
    entry_count = entry_size/sizeof(symbol_entry);
    return OS_SUCCESS;
}
int ksymmanager::relocate(vm_interval* new_entry,uint64_t file_size)
{
    if (!new_entry || !new_entry->vbase() || file_size == 0)
        return -1;
    phybase    = new_entry->pbase();
    virtbase   = new_entry->vbase();
    symbol_table = (symbol_entry*)virtbase;
    entry_size = file_size;
    entry_count = entry_size/sizeof(symbol_entry);
    return OS_SUCCESS;
}
symbol_entry *ksymmanager::get_entry_near_addr(vaddr_t addr)
{
    // 检查符号表是否有效
    if (!symbol_table || entry_count == 0) {
        return nullptr;
    }

    // 如果地址小于第一个符号的地址，没有符合条件的符号
    if (addr < symbol_table[0].address) {
        return nullptr;
    }

    uint32_t left = 0;
    uint32_t right = entry_count - 1;
    uint32_t result_idx = 0;

    // 二分查找最接近的地址（最后一个满足 symbol_table[i].address <= addr 的索引）
    while (left <= right) {
        uint32_t mid = left + (right - left) / 2;

        if (symbol_table[mid].address <= addr) {
            result_idx = mid;  // 当前是有效候选
            if (mid == UINT32_MAX || mid == entry_count - 1) {
                break; // 已达最大索引或已到最后一个条目
            }
            left = mid + 1; // 向右继续找更大的满足条件的索引
        } else {
            if (mid == 0) break; // 防止下溢
            right = mid - 1;     // 向左查找
        }
    }

    // 确保结果确实满足条件
    if (symbol_table[result_idx].address <= addr) {
        return &symbol_table[result_idx];
    }

    return nullptr;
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
