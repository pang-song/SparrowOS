#pragma once
#include "abi/base_types.h"
#include "memory/memory_base.h"
#include "abi/boot.h"
extern phymem_segment *phymem_segments;
extern u64 phymem_segments_count; 
extern u32 logical_processor_count;
extern vm_interval Kspace_phyaddr_access_window;
extern phyaddr_t g_xsdt_base;
extern vm_interval conjucnt_GSs;
/* 重建内核地址空间并完成低半段/资产映射。
 * 返回：0 成功；负 errno（-EINVAL/-ENOMEM/-ENOENT/-EIO/-EOPNOTSUPP 等）失败。 */
int mem_init();