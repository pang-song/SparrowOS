#pragma once
#include "abi/bl_to_init_abi.h"   // BootInfoHeader_v2（含 gST_ptr / dram_top）

/**
 * smbios_scan.h — Phase 0：从 EFI 配置表打捞 SMBIOS，解析成平台事实并登记资产
 *
 * 为什么必须在 Phase 0
 * --------------------
 *   UEFI 2.9 §2.3：Configuration Table（SMBIOS 就是其中一种）允许放在
 *   EfiRuntimeServicesData / EfiBootServicesData / EfiACPIReclaimMemory /
 *   EfiACPIMemoryNVS。前两种会被 Phase 1b 的 init_memory_base 回收清洗；
 *   本项目的 bl_to_init_abi 也写死 gST_ptr "仅 Phase 1b 之前可用"。
 *   所以打捞窗口 = Phase 1a，和 XSDT_prase 并列，早于内存底座。
 *
 * 产出形态
 * --------
 *   解析结果落进 abi/platform_facts.h 的静态 platform_facts_t（init .bss），
 *   然后**逐字段**登记成资产（一条资产 = 一个语义原子，尺寸随名字携带）。
 *   资产数据指向 .bss：info_fill 在 Phase 4 才做序列化，那时 .bss 仍有效。
 *
 * 失败语义
 * --------
 *   无论打捞成功与否，24 条资产都会登记（空内容 + smbios_flags 说明原因）。
 *   理由：只有这样才能区分"这台机器没有 SMBIOS"和"SMBIOS 读了但坏了"。
 *   本函数不做 init_fatal —— 平台事实缺失不配拖垮启动。
 *
 * @return true = 找到有效入口点且结构表已走完；false = 没找到/校验失败/越窗
 */
bool smbios_facts_publish(const BootInfoHeader_v2* header);
