#pragma once
#include <stdint.h>
#include "abi/boot.h"
#include "abi/ksym_file.h"
#include "memory/memory_base.h"

// kptrace.h — 内核符号表服务（文件名保留，避免大面积改包含路径）。
//
// 栈回溯单元已于 2026-12-06 拆除（设计方决策）：
//   · panic 第一时间急停，现场由用户态全量内存转储分析管线
//     （dev_tools/postmortem + vmcore）恢复，效果远好于内核内的 RBP 链回溯；
//   · RBP 链只在 Debug(-O0) 成立，Release(-O2) 省略帧指针后本就不可靠，
//     不适合作为 panic/上下文判断的正确性依据。
//
// 2026-12-06 起符号表切到 abi/ksym_file.h 的 v2 格式（kernel-only）：
//   · 主表按 entry_vaddr 升序 → 地址二分；
//   · 唯一名驻留 + name_id，名字不再按 119 字节截断；
//   · 带 build-id，符号表与具体 kernel.elf 绑定；
//   · 只收 kernel.elf，init 地址不再在这张表里（init 自己也不查表）。
// 旧 128B 定长记录已随旧 ksymbols.bin 一起删除；kmods 导出符号框架若要
// 自带记录类型，定义在自己的头里（kmods/out_symbols_mgr.h）。
//
// 存储所有权（VFS 0.2.1 A2/B6）：符号表不走 VFS、也不走 init→kernel 的
// ksymbols 资产。kernel 在 mem_init() 返回后立刻调用 ksym_private_init()，
// 在 B4 释放原始 initramfs 镜像之前，用 v2 raw lookup 从原始 initramfs 取出
// /ksym_kernel.ksym 并一次性复制到独立的连续物理页（page_state_t::kernel_persisit）；
// kernel .bss 里的私有结构记录 pbase/bytes/vbase/state，所有静态表指针都
// 指向这块私有区间（经主窗口 PHYACC_VA 访问）。B4 归还原始 initramfs 页后
// 查表服务不依赖原镜像；初始化失败 fail-closed。

// 一次查表命中：vaddr 是符号入口，name 在 name_blob 内以 '\0' 结尾。
struct ksym_hit {
    const char* name;
    uint64_t vaddr;
    uint32_t size;       // ELF st_size；0 表示大小未知
    uint8_t type;        // KSYM_TYPE_BIND 编码（低 4 bit type，高 4 bit bind）
    uint8_t visibility;
};

class ksymmanager {//表项在当前页表下只有读权限，写操作会触发页错误
    static phyaddr_t phybase;
    static vaddr_t virtbase;
    static const ksym_file_head_t* head;
    static const main_table_entry_t* table;//虚拟地址；按 entry_vaddr 升序
    static const uint64_t* name_offsets;
    static uint32_t entry_count;
    // 校验文件头/区间并把静态指针指向 vbase。
    // mapped_bytes = 私有区间页对齐后的字节数；
    // exact_bytes  = 实际拷入的原始文件字节数（header.file_size 不得超过它）。
    // 0 = 成功，-1 = 格式不符。
    static int bind(vaddr_t vbase, uint64_t mapped_bytes, uint64_t exact_bytes);
    public:
    // 私有区间初始化：pbase/vbase 指向 kernel_persisit 的连续私有页，
    // exact_bytes 是原始文件大小，mapped_bytes 是 4K 对齐后的总字节数。
    // 校验通过后 get_phybase/get_virtbase 返回这里的私有值。
    static int init_private(phyaddr_t pbase, vaddr_t vbase,
                            uint64_t exact_bytes, uint64_t mapped_bytes);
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

// kernel 侧私有符号表初始化：mem_init() 返回后立即调用，从原始 initramfs
// 镜像复制 /ksym_kernel.ksym 到独立连续物理区间（kernel_persisit），填写
// .bss 私有结构并绑定 ksymmanager。必须在任何 alloc_vec 之前完成。
// 失败 fail-closed：打印原因后 init_fatal::halt(SRC_LOC())，不返回。
void ksym_private_init();
