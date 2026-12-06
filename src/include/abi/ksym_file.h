#pragma once
#include <stddef.h>
#include <stdint.h>

// 符号表文件头（该格式可用于任意 ELF 的符号提取）。
//
// 所有 *_off 字段都是相对于文件头起始地址的偏移：消费方用 (head + off)
// 直接得到对应数组/区间。所有数组偏移按 8 字节对齐；名字区间按字节对齐。
//
// 字节序：x86_64 小端；magic 按内存字节序读作 "KSYM"。
//
// 版本沿革：
//   v1 — 初版：header 72 B，四张表 + name_blob。
//   v2 — header 96 B，增加 GNU build-id（type/off/size），把符号文件绑定到
//        具体镜像；没有 build-id 的 ELF 记为 size=0，不伪造身份。
#define KSYM_FILE_MAGIC        0x4D59534Bu   // 'K' 'S' 'Y' 'M'（小端）
#define KSYM_FILE_VERSION      2u
#define KSYM_FILE_HEAD_BYTES   96u
#define KSYM_MAIN_ENTRY_BYTES  24u
#define KSYM_TABLE_ALIGN       8u

// build_id_type 取值：与 ELF note 的 n_type 同义；0 表示该 ELF 没有 build-id。
#ifndef NT_GNU_BUILD_ID
#define NT_GNU_BUILD_ID        3
#endif
#define KSYM_BUILD_ID_NONE     0u

struct ksym_file_head_t {
    uint32_t magic;
    uint16_t version;
    uint16_t head_size;

    // 主表条目数。
    uint64_t symbol_count;

    // main_table_entry_t[symbol_count]：按 entry_vaddr 升序，供地址二分。
    uint64_t symbol_table_off;

    // 唯一名字（整名去重后）的数量。
    uint64_t unique_name_count;

    // uint64_t[unique_name_count]：下标即 name_id，内容是该名字在 name_blob
    // 内的起始偏移。每个名字以 '\0' 结尾，不显式存长度；随着下标增加，
    // 对应字符串按字典序严格上升。
    uint64_t name_offsets_off;

    // uint64_t[symbol_count]：按符号名排序的 symbol_table 下标数组，用于
    // 名字二分。整体按名字字典序上升；同一名字的条目之间按 entry_vaddr
    // 升序（再相同则按 symbol_table 下标升序，保证生成结果确定）。
    uint64_t name_order_off;

    // name_blob 的起始位置与字节数（含每个名字末尾的 '\0'）。
    uint64_t name_blob_off;
    uint64_t name_blob_size;

    // 源 ELF 的 build-id（原样搬运 ELF note 的 desc，不截断、不重算）。
    // type = ELF note 的 n_type（NT_GNU_BUILD_ID = 3）；无 build-id 时
    // type = 0、size = 0。消费方应与运行中镜像的自己的 build-id 比对，
    // 不一致就拒绝使用这张符号表。
    uint32_t build_id_type;
    uint32_t reserved0;       // 必须写 0
    uint64_t build_id_off;    // 相对文件头偏移；按字节对齐
    uint64_t build_id_size;   // 字节数；0 = 无 build-id

    // 整个文件的字节数（含文件头、所有表与对齐填充）。
    uint64_t file_size;
};

// 主表条目：地址升序数组的元素。
struct main_table_entry_t {
    uint64_t entry_vaddr;     // 符号地址
    uint64_t name_id;         // 唯一名字下标（name_offsets 的索引）
    uint32_t sym_size;        // ELF st_size；0 表示大小未知/不适用
    uint8_t  sym_type;        // ELF 语义：[4:7] bind，[0:3] type
    uint8_t  sym_visibility;  // ELF st_other 的 2 bit visibility
    uint8_t  reserved[2];     // 必须写 0
};

// ── sym_type 编解码：低 4 bit = ELF type，高 4 bit = ELF bind ──
#define KSYM_TYPE_MASK    0x0Fu
#define KSYM_BIND_MASK    0xF0u
#define KSYM_BIND_SHIFT   4u
#define KSYM_TYPE(t)      ((uint8_t)((t) & KSYM_TYPE_MASK))
#define KSYM_BIND(t)      ((uint8_t)(((t) >> KSYM_BIND_SHIFT) & KSYM_TYPE_MASK))
#define KSYM_TYPE_BIND(type, bind) \
    ((uint8_t)((((bind) << KSYM_BIND_SHIFT) & KSYM_BIND_MASK) | ((type) & KSYM_TYPE_MASK)))

// ── ELF STT_*（symbol type）──
enum {
    KSYM_STT_NOTYPE     = 0,
    KSYM_STT_OBJECT     = 1,
    KSYM_STT_FUNC       = 2,
    KSYM_STT_SECTION    = 3,
    KSYM_STT_FILE       = 4,
    KSYM_STT_COMMON     = 5,
    KSYM_STT_TLS        = 6,
    KSYM_STT_GNU_IFUNC  = 10,
};

// ── ELF STB_*（symbol binding）──
enum {
    KSYM_STB_LOCAL      = 0,
    KSYM_STB_GLOBAL     = 1,
    KSYM_STB_WEAK       = 2,
    KSYM_STB_GNU_UNIQUE = 10,
};

// ── ELF STV_*（visibility，占 sym_visibility 的低 2 bit）──
#define KSYM_VIS_MASK    0x03u
#define KSYM_VIS(v)      ((uint8_t)((v) & KSYM_VIS_MASK))
enum {
    KSYM_STV_DEFAULT   = 0,
    KSYM_STV_INTERNAL  = 1,
    KSYM_STV_HIDDEN    = 2,
    KSYM_STV_PROTECTED = 3,
};

// ── 布局断言：生成器、kernel、宿主工具共用同一份布局 ──
static_assert(sizeof(ksym_file_head_t) == KSYM_FILE_HEAD_BYTES,
              "ksym_file_head_t 布局漂移");
static_assert(sizeof(main_table_entry_t) == KSYM_MAIN_ENTRY_BYTES,
              "main_table_entry_t 布局漂移");
static_assert(alignof(ksym_file_head_t) == KSYM_TABLE_ALIGN,
              "ksym_file_head_t 对齐漂移");
static_assert(alignof(main_table_entry_t) == KSYM_TABLE_ALIGN,
              "main_table_entry_t 对齐漂移");

static_assert(offsetof(ksym_file_head_t, magic)                == 0,  "head.magic");
static_assert(offsetof(ksym_file_head_t, version)              == 4,  "head.version");
static_assert(offsetof(ksym_file_head_t, head_size)            == 6,  "head.head_size");
static_assert(offsetof(ksym_file_head_t, symbol_count)         == 8,  "head.symbol_count");
static_assert(offsetof(ksym_file_head_t, symbol_table_off)     == 16, "head.symbol_table_off");
static_assert(offsetof(ksym_file_head_t, unique_name_count)    == 24, "head.unique_name_count");
static_assert(offsetof(ksym_file_head_t, name_offsets_off)     == 32, "head.name_offsets_off");
static_assert(offsetof(ksym_file_head_t, name_order_off)       == 40, "head.name_order_off");
static_assert(offsetof(ksym_file_head_t, name_blob_off)        == 48, "head.name_blob_off");
static_assert(offsetof(ksym_file_head_t, name_blob_size)       == 56, "head.name_blob_size");
static_assert(offsetof(ksym_file_head_t, build_id_type)        == 64, "head.build_id_type");
static_assert(offsetof(ksym_file_head_t, reserved0)            == 68, "head.reserved0");
static_assert(offsetof(ksym_file_head_t, build_id_off)         == 72, "head.build_id_off");
static_assert(offsetof(ksym_file_head_t, build_id_size)        == 80, "head.build_id_size");
static_assert(offsetof(ksym_file_head_t, file_size)            == 88, "head.file_size");

static_assert(offsetof(main_table_entry_t, entry_vaddr)       == 0,  "entry.entry_vaddr");
static_assert(offsetof(main_table_entry_t, name_id)           == 8,  "entry.name_id");
static_assert(offsetof(main_table_entry_t, sym_size)          == 16, "entry.sym_size");
static_assert(offsetof(main_table_entry_t, sym_type)          == 20, "entry.sym_type");
static_assert(offsetof(main_table_entry_t, sym_visibility)    == 21, "entry.sym_visibility");
static_assert(offsetof(main_table_entry_t, reserved)          == 22, "entry.reserved");

// ── 编码宽度自证 ──
static_assert((KSYM_TYPE_MASK & KSYM_BIND_MASK) == 0, "type/bind 位域重叠");
static_assert((KSYM_STT_GNU_IFUNC & ~KSYM_TYPE_MASK) == 0, "STT 超出 4 bit");
static_assert((KSYM_STB_GNU_UNIQUE & ~KSYM_TYPE_MASK) == 0, "STB 超出 4 bit");
static_assert((KSYM_STV_PROTECTED & ~KSYM_VIS_MASK) == 0, "STV 超出 2 bit");
