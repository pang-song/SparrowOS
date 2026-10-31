#pragma once
#include <stdint.h>

// ════════════════════════════════════════════════════════════════════
// uuid — RavenFS volume UUID 的文本/二进制互转与比较（init/panic 共用）
//
// 为什么单独一个 TU：
//   RavenFS 卷的识别有两个入口，都必须给出"同一个 16 字节"：
//     · init.elf：/boot.cfg 的 `...target_partition_uuid` 是 36 字符文本，
//       拿来和盘上 RavenSuperblock.uuid 比对（find_ravenfs_uuid）；
//     · init.elf → bbs → panic.elf：交接的是**二进制 16 字节**（bbs 只有
//       一页，不给文本留 37B，也不让 panic 在取证路径上再解析一遍文本）。
//   "文本 → 16B"只该有一份实现，否则两边对同一个 UUID 文本可能解析出不同字节。
//
// 规范文本形态：8-4-4-4-12（36 字符），十六进制接受大小写；分隔符必须在
// 8/13/18/23 位。解析是严格的——长度不是 36 或分隔符位置不对即失败。
//
// 全零 16 字节 = "未配置"：boot_cfg 缺键、bbs 没有交接，统一用这一条判据，
// 不另设 valid 位（多一个位就多一处忘记维护的地方）。RavenFS 卷 UUID 由
// mkfs 随机生成，全零不是合法卷身份。
// ════════════════════════════════════════════════════════════════════

namespace uuid {

inline constexpr uint32_t text_bytes = 36;   ///< 规范文本长度（不含 NUL）
inline constexpr uint32_t raw_bytes  = 16;   ///< 二进制长度

/// 严格解析规范文本 → 16 字节。失败返回 false，out 不动。
bool parse_text(const char* text, uint8_t out[raw_bytes]);

/// 16 字节 → 规范文本；out 至少 text_bytes + 1 字节，保证 NUL 结尾。
void format_text(const uint8_t raw[raw_bytes], char out[text_bytes + 1]);

/// 全零 = 未配置。
bool is_zero(const uint8_t raw[raw_bytes]);

bool equal(const uint8_t a[raw_bytes], const uint8_t b[raw_bytes]);

} // namespace uuid
