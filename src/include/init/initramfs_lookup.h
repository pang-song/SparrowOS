#pragma once
#include <stdint.h>
#include "initramfs/fs_format.h"

/**
 * @brief 在 initramfs 中按相对路径查找文件
 *
 * initramfs 内部分为 [header][元数据(文件表+路径字符串)][数据段] 三段。
 * 遍历文件表，精确匹配路径字符串，返回对应文件的数据基址。
 *
 * ⚠ 地址空间语义（v4 必须看清）：本函数内部是 `hdr + offset` 的指针算术，
 *   **返回值与传入的 hdr 处于同一地址空间**，不是无条件物理地址：
 *     - 传窗口 VA（如 PHYACC_VA(ramfs_pa)）→ 返回窗口 VA；
 *     - 传裸 PA（仅在恒等蹦床仍有效的早期世界）→ 返回裸 PA。
 *   调用方拿到返回值后**不得再套一次 PHYACC_VA**，否则 64T+64T 会得到
 *   0x800000000000（非 canonical）→ `rep movsb` 直接 #GP → 三重故障。
 *
 * 不依赖堆、不依赖文件系统、无动态分配。
 *
 * @param hdr      initramfs_header 指针（与返回值同一地址空间）
 * @param path     相对路径（如 "/kernel.elf"），以 '\0' 结尾
 * @param out_size 输出：文件字节大小（可为 NULL）
 * @return uint64_t 文件数据基址（与 hdr 同地址空间）；0 表示未找到
 */
uint64_t initramfs_lookup(const initramfs_header* hdr, const char* path, uint64_t* out_size);

/**
 * init 世界全局：initramfs 的**物理基址（PA）**，Phase 2.5 装载时定格；
 * 0 = 没有 initramfs。
 *
 * 为什么要暴露它：`init_leave_with_log()` 这类"晚于 Phase 1 的业务入口"
 * 手里只有 mmu_partition，没有 `ctx_early_mem`。需要按路径取镜像内文件
 * （如 r8169 的 PHY 厂商固件）时，用
 *     (const initramfs_header*)PHYACC_VA(g_initramfs_pa)
 * 自己构造头指针即可。**不要**对它再套一层 PHYACC_VA。
 */
extern uint64_t g_initramfs_pa;
