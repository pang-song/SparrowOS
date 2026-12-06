#pragma once
#include <stdint.h>
#include "abi/boot.h"
#include "abi/ksym_file.h"
#include "memory/memory_base.h"

// kptrace.h — 内核符号表服务（文件名保留，避免大面积改包含路径）。
//
// 栈回溯单元已于 2026-12-06 拆除（设计方决策）：
//   · panic 第一时间急停，现场由用户态全量内存转储分析管线
//     （Tools/postmortem + vmcore）恢复，效果远好于内核内的 RBP 链回溯；
//   · RBP 链只在 Debug(-O0) 成立，Release(-O2) 省略帧指针后本就不可靠，
//     不适合作为 panic/上下文判断的正确性依据。
//
// 2026-12-06 起符号表切到 abi/ksym_file.h 的 v2 格式（kernel-only）：
//   · 主表按 entry_vaddr 升序 → 地址二分；
//   · 唯一名驻留 + name_id，名字不再按 119 字节截断；
//   · 带 build-id，符号表与具体 kernel.elf 绑定；
//   · 只收 kernel.elf，init 地址不再在这张表里（init 自己也不查表）。
// 旧 128B 定长记录（symbol_entry）只保留给 kmods 符号导出框架引用。

struct symbol_entry {          // 旧 ksymbols.bin 记录布局，现仅 kmods 使用
    uint64_t address;
    char name[119];
    uint8_t type;
};

// 一次查表命中：vaddr 是符号入口，name 在 name_blob 内以 '\0' 结尾。
struct ksym_hit {
    const char* name;
    uint64_t vaddr;
    uint32_t size;       // ELF st_size；0 表示大小未知
    uint8_t type;        // KSYM_TYPE_BIND 编码（低 4 bit type，高 4 bit bind）
    uint8_t visibility;
};

class ksymmanager {//被映射的表项是只读的，写操作会触发页错误，当然是在非初始化页表下的时候
    static phyaddr_t phybase;
    static vaddr_t virtbase;
    static const ksym_file_head_t* head;
    static const main_table_entry_t* table;//虚拟地址；按 entry_vaddr 升序
    static const uint64_t* name_offsets;
    static uint32_t entry_count;
    // 校验文件头/区间并把静态指针指向 vbase；0 = 成功，-1 = 格式不符。
    static int bind(vaddr_t vbase, uint64_t mapped_bytes);
    public:
    static int Init(vm_interval* entry,uint64_t file_size);
    // 搬家/重定向：符号表物理资产被转生（alloc 新物理页 → 拷贝 → 重映射）后，
    // 应急映射（phyaddr_window 重链）的旧 VA 会失效，须经此重指向新 interval。
    // new_entry 必须携带转生后的 vbase（含经 phyaddr_window 重链的窗口式 VA）。
    static int relocate(vm_interval* new_entry,uint64_t file_size);
    // 找到引索为 n 的符号使 (table[n].entry_vaddr <= addr) && (下一个 > addr)。
    // 成功时填 out 并返回 true；地址低于主表首条时返回 false。
    static bool lookup_near(vaddr_t addr, ksym_hit& out);
    // 仅当 addr 正好等于某个符号入口时返回其名字，否则 nullptr。
    static const char* name_at(vaddr_t addr);
    static const ksym_file_head_t* get_header();
    static const main_table_entry_t* get_entry(uint32_t index);
    static const char* name_of_name_id(uint64_t name_id);
    static phyaddr_t get_phybase();
    static vaddr_t get_virtbase();
    static uint32_t get_entry_count();
};
