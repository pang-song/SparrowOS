#pragma once
/**
 * gpt.h — kernel.elf 世界的 GPT 只读解析（kblk）
 *
 * 为什么另起一份：init.elf 的 `gpt::read_table`（src/init/core_hardwares/gpt.cpp）
 * 是另一个世界的方言——它吃 `blk::device` + 调用方给的 DMA 缓冲。kernel 侧只有
 * `kblk::block_device`，两个世界不共享 ABI（见 block_device.hpp 文件头），所以
 * 这里重写解析逻辑，但 CRC/端序/流式节奏与 init 侧保持一致：
 *   · 头在设备 LBA1；签名 "EFI PART"；header_size >= 92；
 *   · 头 CRC32 覆盖前 header_size 字节（CRC 字段按 0 喂）；
 *   · 项数组在 partition_entry_lba，按逻辑块流式读、边读边算 CRC，
 *     **不假设整表塞得进缓冲**；
 *   · 空项（type GUID 全零）跳过，最多收集 16 个非空项。
 *
 * 失败语义（kblk::status）：
 *   not_ready — gendisk 未就绪（lbs==0 / 容量为 0）
 *   bad_param — 窗口不是整盘、几何字段非法（项大小/项数/项数组越界）
 *   io_error  — 设备读失败、签名不对、头或项数组 CRC32 不匹配
 *
 * 纪律：只读，绝不写；不解析保护 MBR；名字解码失败不丢条目（诊断字段）。
 */
#include <cstdint>

#include "block_device.hpp"

namespace kblk {
namespace gpt {

/// 最多收集多少个非空分区项；超出的只计入 total。
inline constexpr uint32_t MAX_ENTRIES = 16;
/// GPT 头最小字节数（UEFI 2.x）。
inline constexpr uint32_t HEADER_MIN_BYTES = 92;
/// 单个分区项的字节上限（128 * 2^n 的常见上界，再大视为损坏）。
inline constexpr uint32_t ENTRY_MAX_BYTES = 1024;
/// 分区项数上限（任务口径：按 128 处理）。
inline constexpr uint32_t ENTRY_MAX_COUNT = 128;
/// 名字缓冲（UTF-8，含 NUL）。
inline constexpr uint32_t NAME_BYTES = 64;

struct entry {
    uint8_t  type_guid[16];
    uint8_t  part_guid[16];
    uint64_t first_lba;   ///< 设备绝对 LBA（闭区间起点）
    uint64_t last_lba;    ///< 设备绝对 LBA（闭区间终点）
    uint32_t index;       ///< GPT 项序号（1 基）
    char     name[NAME_BYTES];
};

struct table {
    entry    entries[MAX_ENTRIES] = {};
    uint32_t count = 0;   ///< entries 中有效项数量（<= MAX_ENTRIES）
    uint32_t total = 0;   ///< 头里声明的项总数（诊断用）
    /// 失败原因（静态字面量，仅供日志；成功时为 nullptr）。
    const char* why = nullptr;
};

namespace detail {
/// 内部：UTF-16LE → UTF-8（实现见 gpt_name.cpp）。截断到 cap-1 字节并 NUL 结尾。
void utf16le_to_utf8(const uint8_t* raw, uint32_t raw_bytes,
                     char* out, uint32_t cap);
} // namespace detail

/**
 * 读整盘 GPT 头 + 项数组。dev 必须是整盘窗口（start_lba()==0）。
 * 成功返回 status::ok；失败时 out 已清零并写入 why。
 */
bool parse(block_device& dev, table& out, status& st);

} // namespace gpt
} // namespace kblk
