#pragma once
#include "abi/base_types.h"
constexpr u64 KMODS_MAGIC = 0x223FBB2F6E730806;
struct kmods_metadata_header
{
    u64 magic;
    u64 version;
    u32 require_symbols_table_offset;
    u32 require_symbols_table_entry_count;
    u32 export_symbols_table_offset;
    u32 export_symbols_table_entry_count;
};