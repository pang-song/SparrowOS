#pragma once
#include <stdint.h>
#include "initramfs/fs_format.h"
#include "initramfs/fs_format_v2.h"

/**
 * @brief 当前解析器识别到的镜像格式（B0 兼容期两种都接受）
 *
 * V0 = 旧布局（header.version == 0，线性文件表），B6 退役；
 * V2 = 第二代布局（header.version == 1，inode/dentry 树）。
 */
enum initramfs_format_t {
    INITRAMFS_FMT_V0 = 0,
    INITRAMFS_FMT_V2 = 1,
};

/**
 * @brief v2 镜像校验通过后的只读视图（供 B1 Phase 2.5 / B3 溶解器使用）
 *
 * 仅在 initramfs_validate() 返回 true 且 out_view 非 NULL 时填写。
 * 所有指针都指向调用方传入的 img（与 img 同一地址空间），不持有所有权。
 * 调用方按 header->inode_count / header->dentry_count 遍历 inodes/dentries：
 *   - 目录 inode 的子项为 dentries[child_first .. child_first + child_count)；
 *   - 文件 inode 的数据为 image_base + data_off，长度 size；
 *   - 名字为 image_base + dentry.name_off（已保证 NUL 结尾在 name 段内）。
 * inode 0 恒为根目录。
 */
struct initramfs_v2_view {
    const initramfs_header_v1* header;
    const initramfs_inode_v1*  inodes;
    const initramfs_dentry_v1* dentries;
    const uint8_t*             image_base;
    uint64_t                   loaded_bytes;
};

/// 取 dentry 指向的单段名字（调用前该 dentry 必须来自已校验视图）。
inline const char* initramfs_v2_dentry_name(const initramfs_v2_view& view,
                                            const initramfs_dentry_v1& dentry)
{
    return reinterpret_cast<const char*>(view.image_base + dentry.name_off);
}

/**
 * @brief 校验整份 initramfs 镜像（双格式入口，按 magic/version 分流）
 *
 * v2 严格按 format_v2_draft.md §10 的顺序全量校验：
 *   1. loaded_bytes >= 128
 *   2. header 基本合法性（magic / version==1 / flags==0 / header_bytes==128 /
 *      image_size == loaded_bytes）
 *   3. 全镜像 FNV-1a 64（checksum 字段按 0 代入）
 *   4. 段范围：表尺寸 == count * 元素大小、段在 [128, image_size] 内、
 *      8 字节对齐、不越界、不重叠，段外填充字节全为 0
 *   5. inode 表：inode_count >= 1、根为目录、类型仅 DIR/REG、mode 高位/
 *      reserved 为 0、目录/文件的 size/data_off/child 约束
 *   6. dentry 表与名字：inode_index 合法、name 在 name 段内且规则合法、
 *      目录 child 区间互不重叠且覆盖整张 dentry 表、同父目录名字不重复
 *   7. 树完整性：根入度 0、其余 inode 入度恰 1、全部可从根到达（无环/孤儿）
 * v0 分支保持兼容到 B6：只做结构与边界校验（magic/version==0/flags==0、
 * 段不越出 loaded_bytes、条目不越界、路径 NUL 在元数据段内、数据范围合法）。
 *
 * 本函数只读、不分配堆内存、不打印；失败原因保存在 initramfs_last_error()。
 *
 * @param img          镜像基址（任意地址空间，结构体需自然对齐）
 * @param loaded_bytes 实际加载到的文件字节数（不是页对齐大小）
 * @param out_fmt      成功时写入镜像格式（可为 NULL）
 * @param out_view     非 NULL 且格式为 v2 时写入只读视图（可为 NULL）
 * @return true = 通过；false = 拒绝，原因见 initramfs_last_error()
 */
bool initramfs_validate(const void* img, uint64_t loaded_bytes,
                        initramfs_format_t* out_fmt,
                        initramfs_v2_view* out_view = nullptr);

/**
 * @brief 最近一次 initramfs_validate()/initramfs_lookup() 的错误原因
 *
 * 返回静态字面量（无堆、无动态分配）；成功时为空字符串 ""。
 * 每次校验/查找会覆盖；启动期单线程使用，不保证跨线程隔离。
 */
const char* initramfs_last_error();

/**
 * @brief 在 initramfs 中按相对路径查找文件（v0 线性表 / v2 inode 树双兼容）
 *
 * v0：内部分为 [header][元数据(文件表+路径字符串)][数据段] 三段，
 *     遍历文件表精确匹配路径字符串，返回文件数据基址。
 * v2：按 '/' 拆路径段，从根 inode 0 沿目录的 dentry 区间逐段匹配名字；
 *     目标必须是普通文件，目录/未找到返回 0。调用方通常应先经过
 *     initramfs_validate()；v2 查询仍会对 header/段/下标做边界检查，
 *     不会因坏数据死循环。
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
