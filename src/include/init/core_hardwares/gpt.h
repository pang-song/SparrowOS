#pragma once
/**
 * gpt.h — GUID 分区表（GPT）只读解析（init.elf / panic.elf / 宿主共用）
 *
 * 为什么需要：
 *   LpVice 的系统盘整盘是 GPT，RavenFS 卷落在 `nvme0n1p5`。init/panic 现有的
 *   “直接读 namespace LBA0 当 superblock”只适用于整盘就是一个卷的实验盘；
 *   真机上必须先解析 GPT，再把分区区间包成 blk::partition_device。
 *
 * 本解析器只做只读、同步、零分配：
 *   · 头在设备 LBA1（512B 结构；4Kn 盘读 LBA1 的前 512B）；
 *   · 项数组起点/条目数/条目大小全部来自头，按块流式读取；
 *   · 头 CRC32 与项数组 CRC32 都用 util/crc32.h（与 RavenFS 同一条算法）；
 *   · 临时缓冲由调用方提供（init/panic 复用已有的 64KiB DMA 缓冲），
 *     解析器不依赖任何世界的分配器，宿主测试也容易。
 *
 * 失败语义（blk::result）：
 *   · not_found    — LBA1 签名不是 "EFI PART"（这台设备没有 GPT）；
 *   · bad_crc      — 头/项数组结构非法，或 CRC32 不匹配（盘面损坏）；
 *   · out_of_range — 头/项数组 LBA 越过设备容量；
 *   · bad_param    — out/buffer 为空、缓冲小于一个逻辑块、逻辑块 < 512B；
 *   · io_error/timeout/... — 读设备时的原生错误，原样上抛。
 *
 * 纪律：
 *   · 不解析 MBR、不看保护分区，也不写回任何东西；
 *   · 条目按 GPT 顺序收集，最多 gpt::MAX_ENTRIES 个非空项；超出部分只计入
 *     total_entries，不 silently 扩容器；
 *   · 名字是诊断字段：UTF-16LE → UTF-8，截断到 63 字节，不因解码失败而丢条目。
 */
#include <stdint.h>
#include "init/core_hardwares/block_device.h"

namespace gpt {

/// 最多收集多少个非空分区项（够真机取证；超出只记录 total_entries）。
inline constexpr uint32_t MAX_ENTRIES = 16;

/// GPT 头结构最小长度（UEFI 2.x，92 字节）。
inline constexpr uint32_t HEADER_MIN_BYTES = 92;

/// 解析器支持的最大条目大小（128 * 2^n 的常见上界；再大视为损坏）。
inline constexpr uint32_t ENTRY_MAX_BYTES = 1024;

/// 名字缓冲长度（含 NUL）。UTF-8 截断，仅供日志。
inline constexpr uint32_t NAME_BYTES = 64;

struct entry {
    uint8_t  type_guid[16];    ///< 分区类型 GUID（全零 = 空项，不会出现在 entries 里）
    uint8_t  part_guid[16];    ///< 分区唯一 GUID
    uint64_t first_lba;        ///< 设备绝对 LBA（闭区间起点）
    uint64_t last_lba;         ///< 设备绝对 LBA（闭区间终点）
    uint64_t attributes;
    uint32_t index;            ///< GPT 项序号（1 基；用于 "nvme0n1pN"）
    char     name_utf8[NAME_BYTES];
};

struct table {
    entry    entries[MAX_ENTRIES] = {};
    uint32_t count = 0;          ///< entries 中有效项数量（<= MAX_ENTRIES）
    uint32_t total_entries = 0;  ///< 头里声明的项总数（诊断用）
    uint32_t skipped = 0;        ///< 因几何非法而丢弃的项数
    uint32_t entry_size = 0;     ///< 头里的 size_of_partition_entry
    uint64_t entry_lba = 0;      ///< 项数组起点（设备 LBA）
};

/**
 * 调用方提供的临时缓冲（物理连续，按设备 dma_alignment 对齐）。
 * va 用于 CPU 解引用，pa 交给设备 DMA；bytes 必须 >= 一个逻辑块。
 */
struct io_buffer {
    void*    va = nullptr;
    uint64_t pa = 0;
    uint64_t bytes = 0;
};

/**
 * 从设备 LBA1 读 GPT 主头 + 完整项数组。
 *
 * @param dev 真实块设备（不接受 partition_device：GPT 只在整盘 LBA 空间里找）
 * @param buf 临时缓冲；函数返回后内容无意义
 * @param out 输出；失败时先清零再返回错误
 * @return 见文件头“失败语义”
 */
blk::result read_table(blk::device& dev, const io_buffer& buf, table* out);

} // namespace gpt
