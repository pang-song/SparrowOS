#pragma once
#include "abi/base_types.h"
#include "lib/Ktemplats.h"

// kmods 符号导出框架的条目类型（尚未接入，见 Docs/kmods/kmods_roadmap.md）。
// 注意：运行期符号表已改为 abi/ksym_file.h 的 v2 布局，这里的 119 字节
// 名字是 kmods 自带元数据的占位，不是 ksymbols 文件的记录格式。
struct symbol_entry {
    u64 address;
    char name[119];
    u8 type;
};

int symbol_entry_name_bin_cmp(const symbol_entry& a,const symbol_entry& b);
class dump_symbol_manager:Ktemplats::RBTree<symbol_entry, symbol_entry_name_bin_cmp>
{
    
};
