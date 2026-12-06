#pragma once
#include <stdint.h>
#include "abi/boot.h"
#include "memory/memory_base.h"

// kptrace.h — 内核符号表服务（文件名保留，避免大面积改包含路径）。
//
// 栈回溯单元已于 2026-12-06 拆除（设计方决策）：
//   · panic 第一时间急停，现场由用户态全量内存转储分析管线
//     （Tools/postmortem + vmcore）恢复，效果远好于内核内的 RBP 链回溯；
//   · RBP 链只在 Debug(-O0) 成立，Release(-O2) 省略帧指针后本就不可靠，
//     不适合作为 panic/上下文判断的正确性依据。
// 这里只剩「地址 → 符号」的二分查找，供中断向量校验 / kshell 诊断使用。

struct symbol_entry {
    uint64_t address;
    char name[119];
    uint8_t type;
};
class ksymmanager {//被映射的表项是只读的，写操作会触发页错误，当然是在非初始化页表下的时候
    static phyaddr_t phybase;
    static vaddr_t virtbase;
    static symbol_entry *symbol_table;//虚拟地址
    static uint32_t entry_count;
    static uint32_t entry_size;
    public:
    static int Init(vm_interval* entry,uint64_t file_size);
    // 搬家/重定向：符号表物理资产被转生（alloc 新物理页 → 拷贝 → 重映射）后，
    // 应急映射（phyaddr_window 重链）的旧 VA 会失效，须经此重指向新 interval。
    // new_entry 必须携带转生后的 vbase（含经 phyaddr_window 重链的窗口式 VA）。
    static int relocate(vm_interval* new_entry,uint64_t file_size);
    static symbol_entry*get_entry_near_addr(vaddr_t addr);//找到引索为n的符号使(symbol_table[n].address<=addr)&&(symbol_table[n+1].address>addr)
    //保证地址随引索的增加而增加，使用二分查找
    static const symbol_entry* get_table() { return symbol_table; }
    static phyaddr_t get_phybase();
    static vaddr_t get_virtbase();
    static uint32_t get_entry_count();
};
