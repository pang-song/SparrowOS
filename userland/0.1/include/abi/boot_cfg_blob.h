#pragma once
#include <stddef.h>
#include <stdint.h>

// ════════════════════════════════════════════════════════════════
// boot_cfg_blob — /boot.cfg 的磁盘/镜像内封装格式（ABI 层）
//
// 定位：mkinitramfs 产出、init.elf / kernel.elf / panic.elf 及宿主
//       freestanding 读取库共同消费的**唯一文件布局定义**。
//       本头只放字节级数据结构与不变量，不放解析实现。
//
// 生成流程（构建期）：
//   var/boot.cfg（源形态，允许注释/乱序）
//     → 用 util/text_cfg 解析并按键字节序升序
//     → 生成 canonical 文本：每行 `key=value\n`（去注释、去空白）
//     → 追加 64B 头部 + key 偏移表，形成本 blob
//
// 文件布局（所有整数均为小端；版本 1 固定如下）：
//
//   0x00                        0x40
//   +---------------------------+--------------------------------+----------------------+
//   | header (64 B)             | key_offsets[4 * key_count]     | canonical text       |
//   +---------------------------+--------------------------------+----------------------+
//                               ^ key_off_table_off              ^ text_off
//                                                                \---- file_bytes ---/
//
//   key_offsets[i] = canonical text 中第 i 条 key 的首字节绝对偏移
//                   （相对于文件起始，不是相对于 text_off）。
//
//   偏移表与文本中的 key 都必须按键字节序严格升序；因此读取端可以对
//   key_offsets[] 做二分查找，定位后比较 `key=` 前缀即可。
//
// 记录格式（canonical text 内）：
//
//   key=value\n
//
//   · key：字符集 A-Z a-z 0-9 . _ -，长度 1..64；
//   · value：可打印 ASCII（0x20..0x7E），可为空，长度 0..256；
//   · 记录之间以 '\n' 分隔，最后一条记录也以 '\n' 结尾；
//   · 文本内不出现 '\0'；value 不是 NUL 结尾，读取库必须用
//     “value 起点 + 到下一个 '\n' 的长度”这一有界切片工作。
//   · key 的排序口径 = util/text_cfg.h 的 text_cfg_key_cmp()
//     （无符号逐字节比较，前缀短的在前），不得另立一套。
//
// 校验：
//   · key_off_table_checksum 覆盖偏移表原始字节；
//   · file_checksum 覆盖整个文件，但计算时把两个 checksum 字段
//     自身按 0x00 代入（避免循环依赖）；
//   · 算法统一为 FNV-1a 64（与项目内 ledger 指纹同族）；
//   · 校验顺序：头部基本合法性 → file_checksum → 偏移表校验
//     → 偏移/记录不变量。任何一步失败都按“整份配置不可信”处理，
//     由消费端回退到编译期默认，绝不 halt。
// ════════════════════════════════════════════════════════════════

// ── 版本与尺寸常量 ───────────────────────────────────────────────
// magic 按文件字节序读出来是 ASCII "BOOTCFG1"（小端机器上的 u64 值）。
inline constexpr uint64_t BOOT_CFG_BLOB_MAGIC   = 0x31474643544F4F42ULL;
inline constexpr uint16_t BOOT_CFG_BLOB_VERSION = 1;
inline constexpr uint16_t BOOT_CFG_BLOB_HEADER_BYTES = 64;

// 偏移表元素类型：绝对文件偏移（u32）。版本 1 固定 4 字节。
using boot_cfg_blob_key_off_t = uint32_t;
inline constexpr uint32_t BOOT_CFG_BLOB_KEY_OFF_BYTES =
    sizeof(boot_cfg_blob_key_off_t);

// 校验算法参数（FNV-1a 64）。
inline constexpr uint64_t BOOT_CFG_BLOB_CHECKSUM_OFFSET_BASIS =
    0xCBF29CE484222325ULL;
inline constexpr uint64_t BOOT_CFG_BLOB_CHECKSUM_PRIME =
    0x00000100000001B3ULL;

// 读取端接受的 blob 字节上限（结构上限，不是分配建议）：
//   64B 头 + 64 条偏移表 + 64 条记录的文本上限
//   （key <= 64、value <= 256、每条至少 "key=value\n"）
// 用于宿主 / init 在解析前挡掉明显异常的文件；真实长度仍以头部为准。
inline constexpr uint32_t BOOT_CFG_BLOB_MAX_BYTES =
    BOOT_CFG_BLOB_HEADER_BYTES +
    64u * BOOT_CFG_BLOB_KEY_OFF_BYTES +
    64u * (64u + 1u + 256u + 1u);   // 64 + 256 + 20608 = 20928

// ── 64 字节头 ────────────────────────────────────────────────────
// 字段顺序即文件字节顺序；自然对齐后总长恰为 64，不需要 packed。
// 任何字段增删/换序都必须 version +1，并同步下方 offsetof 断言。
struct boot_cfg_blob_header {
    uint64_t magic;                 // 0x00  BOOT_CFG_BLOB_MAGIC
    uint16_t version;               // 0x08  BOOT_CFG_BLOB_VERSION
    uint16_t header_bytes;          // 0x0A  = sizeof(boot_cfg_blob_header) = 64
    uint32_t flags;                 // 0x0C  v1 必须为 0（保留）
    uint64_t file_bytes;            // 0x10  整个 blob 的字节数（含头/表/文本）
    uint32_t key_count;             // 0x18  canonical text 内的 key 条数
    uint32_t key_off_table_off;     // 0x1C  偏移表起始（v1 = 64）
    uint32_t key_off_table_bytes;   // 0x20  = key_count * 4（显式冗余，便于校验）
    uint32_t text_off;              // 0x24  canonical text 起始（v1 = 头 + 表）
    uint64_t key_off_table_checksum;// 0x28  FNV-1a 64(偏移表原始字节)
    uint64_t file_checksum;         // 0x30  FNV-1a 64(整个文件，两个校验字段置 0)
    uint64_t reserved;              // 0x38  v1 必须为 0
};

static_assert(sizeof(boot_cfg_blob_header) == BOOT_CFG_BLOB_HEADER_BYTES,
              "boot_cfg_blob_header 必须固定为 64 字节");
static_assert(offsetof(boot_cfg_blob_header, magic) == 0x00, "blob 头布局漂移");
static_assert(offsetof(boot_cfg_blob_header, version) == 0x08, "blob 头布局漂移");
static_assert(offsetof(boot_cfg_blob_header, header_bytes) == 0x0A, "blob 头布局漂移");
static_assert(offsetof(boot_cfg_blob_header, flags) == 0x0C, "blob 头布局漂移");
static_assert(offsetof(boot_cfg_blob_header, file_bytes) == 0x10, "blob 头布局漂移");
static_assert(offsetof(boot_cfg_blob_header, key_count) == 0x18, "blob 头布局漂移");
static_assert(offsetof(boot_cfg_blob_header, key_off_table_off) == 0x1C, "blob 头布局漂移");
static_assert(offsetof(boot_cfg_blob_header, key_off_table_bytes) == 0x20, "blob 头布局漂移");
static_assert(offsetof(boot_cfg_blob_header, text_off) == 0x24, "blob 头布局漂移");
static_assert(offsetof(boot_cfg_blob_header, key_off_table_checksum) == 0x28, "blob 头布局漂移");
static_assert(offsetof(boot_cfg_blob_header, file_checksum) == 0x30, "blob 头布局漂移");
static_assert(offsetof(boot_cfg_blob_header, reserved) == 0x38, "blob 头布局漂移");

// ── 版本 1 的硬性不变量（读取端必须逐条校验） ────────────────────
//
//  1. magic == BOOT_CFG_BLOB_MAGIC
//     version == BOOT_CFG_BLOB_VERSION
//     header_bytes == 64, flags == 0, reserved == 0
//  2. file_bytes >= text_off
//  3. key_off_table_off == 64
//  4. key_off_table_bytes == key_count * 4
//  5. text_off == key_off_table_off + key_off_table_bytes
//  6. 对每个 i：
//       text_off <= key_offsets[i] < file_bytes
//       key_offsets[i] < key_offsets[i + 1]        （严格递增）
//  7. key_offsets[0] == text_off
//  8. file_bytes > text_off 时，最后一个字节必须是 '\n'
//  9. 每条记录必须是 `key=value\n`：
//       key 非空、只含 key 字符集、'=' 前无空白；
//       value 只含可打印 ASCII；
//       记录结束的 '\n' 必须落在下一个 key_offsets[i+1]
//       或 file_bytes 之前。
// 10. 所有 key 必须严格升序（text_cfg_key_cmp() < 0），
//     且文本内不得出现 '\0'。
//
// 读取端得到 value 的方式：
//   key = blob + key_offsets[i]
//   value = 找到 key 内第一个 '=' 后的第一个字节
//   value_len = 从 value 到下一个 '\n' 的距离（不包含 '\n'）
//
// 注意：value 不是 NUL 结尾。需要 C 字符串语义时，由调用方在
// 自己的有界缓冲区里拷贝；转换 u64 / UUID 等操作必须带长度，
// 不得直接 strtoull / strcmp 越界读取。
