#pragma once
#include <stdint.h>

// ════════════════════════════════════════════════════════════════
// text_cfg — 纯文本键值配置解析（语法见 Docs/text_config_syntax_draft.md）
//
// 同一份算法被两个世界共用：
//   · host：initramfs-builder 用 text_cfg_parse 读源文件 → 排序 → 重写；
//   · freestanding：init.elf / kernel.elf / panic.elf 用同一解析器读
//     Phase 2.5 解包后的 /boot.cfg 清洗态文本。
//
// 纪律：
//   · 零依赖：无 libc / STL / 堆 / 浮点；只认 ASCII；
//   · 零拷贝：记录只保存指针 + 长度，全部指向调用方给的缓冲区；
//   · 有界：文件 / 条目 / key / value 都有上限，越界即整份拒绝；
//   · 不解释类型：只切出字符串，bool / u64 / 文本由消费端按 schema 解析；
//   · 摸黑可用：解析全程不打印、不分配、不调用任何输出后端。
//
// 打包形态（进镜像）是"去注释 + 按 key 字节序升序"的同一种文本；
// 运行时一次扫描建索引，之后 text_cfg_find 在索引上二分。
// ════════════════════════════════════════════════════════════════

enum : uint16_t {
    TEXT_CFG_MAX_ENTRIES = 64,
    TEXT_CFG_MAX_KEY     = 64,
    TEXT_CFG_MAX_VAL     = 256,
};
enum : uint32_t {
    TEXT_CFG_MAX_BYTES   = 8192,
};

// 一条键值（切片指向原始缓冲区，不含 NUL）
struct text_cfg_entry {
    const char* key;
    const char* val;
    uint16_t    key_len;
    uint16_t    val_len;
    uint32_t    line;      // 1-based，报错定位用
};

// 一次解析的结果：定长索引表，无动态分配。
// 消费端应放静态 / 全局（约 1.6 KiB），不要塞在深栈里。
struct text_cfg_view {
    const char*    buf;
    uint32_t       size;
    uint16_t       count;
    bool           sorted;   // entries 是否严格升序（parse 时判定）
    text_cfg_entry entries[TEXT_CFG_MAX_ENTRIES];
};

enum class text_cfg_status : uint8_t {
    ok = 0,
    empty,          // 空文件 / 只有注释：合法，等价于"无配置"
    err_too_large,  // 文件字节数超限
    err_too_many,   // 条目数超限
    err_key_len,    // key 为空或超长
    err_val_len,    // value 超长
    err_charset,    // key 字符非法 / value 非可打印 ASCII
    err_no_equal,   // 行内没有 '='
    err_dup,        // 重复 key
    err_unsorted,   // require_sorted 且 key 非严格升序
};

struct text_cfg_report {
    text_cfg_status status;
    uint32_t        line;   // 出错所在行（1-based；0 = 不适用）
};

// 解析一份配置。
//   buf/size   : 只读缓冲区（可非 NUL 结尾；不会被改写）
//   out        : 输出视图（调用方持有）
//   require_sorted : 打包形态应传 true（强制严格升序）；
//                    宿主读源文件传 false（源文件顺序随意）。
// 返回 status；ok / empty 时 out->count 有效。
text_cfg_report text_cfg_parse(const char* buf, uint32_t size,
                               text_cfg_view* out, bool require_sorted);

// 同上，但显式指定本次允许的输入字节上限。
// 宿主读“带注释的源形态”时可以放宽；运行期读打包形态仍应走默认上限。
text_cfg_report text_cfg_parse_ex(const char* buf, uint32_t size,
                                  text_cfg_view* out, bool require_sorted,
                                  uint32_t max_bytes);

// 按键查找。
//   v->sorted == true  → 二分；
//   v->sorted == false → 线性兜底（源文件没排序时也能查，最多 64 条）。
// 未命中返回 nullptr。
const text_cfg_entry* text_cfg_find(const text_cfg_view* v,
                                    const char* key, uint32_t key_len);

// 打包形态的排序口径（唯一一份，构建器排序与运行期二分共用）：
// 无符号逐字节比较，前缀短的在前。
int text_cfg_key_cmp(const char* a, uint16_t an, const char* b, uint16_t bn);

// 记录 key 是否等于字面量（区分大小写；有界比较）。
bool text_cfg_key_is(const text_cfg_entry* e, const char* lit);

// 十进制无符号 u64；空值 / 非数字 / 溢出 → false。
bool text_cfg_u64(const text_cfg_entry* e, uint64_t* out);

// 只认 "0" / "1"。
bool text_cfg_bool01(const text_cfg_entry* e, bool* out);

const char* text_cfg_status_name(text_cfg_status s);
