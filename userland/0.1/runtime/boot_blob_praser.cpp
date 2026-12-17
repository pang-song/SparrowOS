// ════════════════════════════════════════════════════════════════
// boot_blob_praser.cpp — boot_cfg_blob 的只读解析器实现
//
// 契约见 src/include/boot_blob_praser.hpp 与 abi/boot_cfg_blob.h。
//
// 纪律：
//   · 零依赖：无 libc / STL / 堆 / 异常 / 输出；
//   · 只读：不修改 blob，不依赖 NUL 结尾（全部用 file_bytes 定界）。
//     「只读」不是注释承诺而是编译期保证——构造与 validate 都吃 const 指针，
//     类内只保存 const 指针，且不存在返回可写指针的接口（R1/R2，2026-12-11）。
//   · 可并发：查询接口全 const，文件级无全局可变状态，类内无 mutable /
//     static 可变状态 ⇒ 构造一次后多核共享只读是安全的，不需要锁。
//     完整并发契约见头文件「并发契约」一节。
//   · fail-safe：任何校验失败只返回错误码，绝不 halt；
//   · 构造期故意把整段 file_bytes 读一遍：映射缺页就在这里 #PF，
//     而不是等调用方读到一半才发现。**因此构造必须落在单线程 boot 点**，
//     不要在查询点懒构造（R4）。
// ════════════════════════════════════════════════════════════════
#include "boot_blob_praser.hpp"

#include "util/text_cfg.h"

namespace {

// ── FNV-1a 64 ────────────────────────────────────────────────────
struct fnv1a64 {
    uint64_t h = BOOT_CFG_BLOB_CHECKSUM_OFFSET_BASIS;

    void add(uint8_t b)
    {
        h ^= b;
        h *= BOOT_CFG_BLOB_CHECKSUM_PRIME;
    }
};

uint32_t read_u32_le(const uint8_t* p)
{
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

bool is_key_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
}

bool is_printable(char c)
{
    const unsigned char u = static_cast<unsigned char>(c);
    return u >= 0x20u && u <= 0x7Eu;
}

int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

constexpr uint32_t kHeaderBytes = BOOT_CFG_BLOB_HEADER_BYTES;
constexpr uint32_t kChecksumOff =
    static_cast<uint32_t>(offsetof(boot_cfg_blob_header, key_off_table_checksum));
constexpr uint32_t kChecksumEnd =
    static_cast<uint32_t>(offsetof(boot_cfg_blob_header, reserved));

}  // namespace

blob_praser::blob_praser(const boot_cfg_blob_header* fvbase, int* res)
    : base(fvbase),
      file(reinterpret_cast<const uint8_t*>(fvbase)),
      file_bytes(0),
      key_count(0),
      table_off(0),
      table_bytes(0),
      text_off(0),
      text_bytes(0),
      check_res(static_cast<int>(prase_status::err_argument))
{
    int rc = static_cast<int>(prase_status::err_argument);
    if (fvbase != nullptr) {
        uint32_t fb = 0;
        rc = validate(fvbase, &fb);
        if (rc == static_cast<int>(prase_status::ok)) {
            file_bytes = fb;
            key_count  = fvbase->key_count;
            table_off  = fvbase->key_off_table_off;
            table_bytes = fvbase->key_off_table_bytes;
            text_off   = fvbase->text_off;
            text_bytes = fb - text_off;
        }
    }

    check_res = rc;
    if (res != nullptr) *res = rc;
}

int blob_praser::validate(const boot_cfg_blob_header* base,
                          uint32_t* out_file_bytes)
{
    if (out_file_bytes != nullptr) *out_file_bytes = 0;
    if (base == nullptr) return static_cast<int>(prase_status::err_argument);

    const boot_cfg_blob_header& h = *base;
    if (h.magic != BOOT_CFG_BLOB_MAGIC)
        return static_cast<int>(prase_status::err_magic);
    if (h.version != BOOT_CFG_BLOB_VERSION)
        return static_cast<int>(prase_status::err_version);
    if (h.header_bytes != kHeaderBytes || h.flags != 0 || h.reserved != 0)
        return static_cast<int>(prase_status::err_header);

    // 偏移表/文本偏移都是 u32；file_bytes 超出 u32 直接拒绝。
    if (h.file_bytes > 0xFFFFFFFFull)
        return static_cast<int>(prase_status::err_file_size);
    const uint32_t fb = static_cast<uint32_t>(h.file_bytes);
    if (fb < kHeaderBytes)
        return static_cast<int>(prase_status::err_file_size);

    if (h.key_off_table_off != kHeaderBytes)
        return static_cast<int>(prase_status::err_table);
    if (h.key_count > TEXT_CFG_MAX_ENTRIES)
        return static_cast<int>(prase_status::err_table);
    if (h.key_count > 0xFFFFFFFFu / BOOT_CFG_BLOB_KEY_OFF_BYTES)
        return static_cast<int>(prase_status::err_table);

    const uint32_t tb =
        h.key_count * static_cast<uint32_t>(BOOT_CFG_BLOB_KEY_OFF_BYTES);
    if (h.key_off_table_bytes != tb)
        return static_cast<int>(prase_status::err_table);
    if (h.key_off_table_off > fb || tb > fb - h.key_off_table_off)
        return static_cast<int>(prase_status::err_table);
    if (h.text_off != h.key_off_table_off + tb || h.text_off > fb)
        return static_cast<int>(prase_status::err_table);

    // ── 故意把整段文件读一遍（趟雷 #PF），同时算整文件校验 ──
    const uint8_t* bytes = reinterpret_cast<const uint8_t*>(base);
    fnv1a64 file_sum;
    for (uint32_t i = 0; i < fb; ++i) {
        uint8_t b = bytes[i];
        if (i >= kChecksumOff && i < kChecksumEnd) b = 0;
        file_sum.add(b);
    }
    if (file_sum.h != h.file_checksum)
        return static_cast<int>(prase_status::err_file_checksum);

    fnv1a64 table_sum;
    for (uint32_t i = 0; i < tb; ++i)
        table_sum.add(bytes[h.key_off_table_off + i]);
    if (table_sum.h != h.key_off_table_checksum)
        return static_cast<int>(prase_status::err_table_checksum);

    int rc = validate_text(bytes, h);
    if (rc != static_cast<int>(prase_status::ok)) return rc;

    rc = validate_key_records(bytes, h);
    if (rc != static_cast<int>(prase_status::ok)) return rc;

    if (out_file_bytes != nullptr) *out_file_bytes = fb;
    return static_cast<int>(prase_status::ok);
}

int blob_praser::validate_text(const uint8_t* file,
                               const boot_cfg_blob_header& h)
{
    const uint32_t fb = static_cast<uint32_t>(h.file_bytes);
    const uint32_t tb = fb - h.text_off;

    if (h.key_count == 0)
        return tb == 0 ? static_cast<int>(prase_status::ok)
                       : static_cast<int>(prase_status::err_text);
    if (tb == 0)
        return static_cast<int>(prase_status::err_value_syntax);
    if (file[fb - 1] != '\n')
        return static_cast<int>(prase_status::err_text);

    for (uint32_t i = h.text_off; i < fb; ++i) {
        if (file[i] == 0)
            return static_cast<int>(prase_status::err_text);
    }
    return static_cast<int>(prase_status::ok);
}

int blob_praser::validate_key_records(const uint8_t* file,
                                      const boot_cfg_blob_header& h)
{
    if (h.key_count == 0) return static_cast<int>(prase_status::ok);

    const char* const text = reinterpret_cast<const char*>(file);
    const char* const end  = text + h.file_bytes;
    uint32_t pos = h.text_off;
    const char* prev_key = nullptr;
    uint32_t prev_len = 0;

    for (uint32_t i = 0; i < h.key_count; ++i) {
        const uint32_t off = read_u32_le(
            file + h.key_off_table_off + i * BOOT_CFG_BLOB_KEY_OFF_BYTES);

        // 记录必须首尾相接：第 i 个 offset 必须等于上一条记录结束后的位置。
        if (off != pos)
            return static_cast<int>(prase_status::err_table);
        if (off >= h.file_bytes)
            return static_cast<int>(prase_status::err_value_syntax);

        const char* const rec = text + off;

        // key：到第一个 '=' 为止。
        const char* p = rec;
        while (p < end && *p != '=' && *p != '\n') ++p;
        if (p >= end || *p != '=')
            return static_cast<int>(prase_status::err_value_syntax);

        const uint32_t klen = static_cast<uint32_t>(p - rec);
        if (klen == 0 || klen > TEXT_CFG_MAX_KEY)
            return static_cast<int>(prase_status::err_value_syntax);
        for (uint32_t k = 0; k < klen; ++k) {
            if (!is_key_char(rec[k]))
                return static_cast<int>(prase_status::err_value_syntax);
        }

        // value：到下一个 '\n' 为止（值里允许再出现 '='）。
        const char* const vs = p + 1;
        const char* ve = vs;
        while (ve < end && *ve != '\n') ++ve;
        if (ve >= end)
            return static_cast<int>(prase_status::err_text);

        const uint32_t vlen = static_cast<uint32_t>(ve - vs);
        if (vlen > TEXT_CFG_MAX_VAL)
            return static_cast<int>(prase_status::err_value_syntax);
        for (uint32_t k = 0; k < vlen; ++k) {
            if (!is_printable(vs[k]))
                return static_cast<int>(prase_status::err_value_syntax);
        }

        if (prev_key != nullptr &&
            key_compare(prev_key, prev_len, rec, klen) >= 0)
            return static_cast<int>(prase_status::err_key_order);

        prev_key = rec;
        prev_len = klen;
        pos = static_cast<uint32_t>(ve - text) + 1;
    }

    if (pos != h.file_bytes)
        return static_cast<int>(prase_status::err_value_syntax);

    return static_cast<int>(prase_status::ok);
}

const char* blob_praser::find_by_key(const char* key) const
{
    if (check_res != static_cast<int>(prase_status::ok) || key == nullptr)
        return nullptr;

    const uint32_t want_len = cstr_len(key);
    if (want_len == 0 || want_len > TEXT_CFG_MAX_KEY) return nullptr;

    uint32_t lo = 0;
    uint32_t hi = key_count;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2;
        const char* const rec = key_record_begin(mid);
        if (rec == nullptr) return nullptr;

        const uint32_t rec_len = key_len_until_equal(
            rec, reinterpret_cast<const char*>(file) + file_bytes);
        if (rec_len == 0) return nullptr;

        const int c = key_compare(rec, rec_len, key, want_len);
        if (c == 0)
            return value_begin_of_record(rec);
        if (c < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    return nullptr;
}

bool blob_praser::find(const char* key, const char** value,
                       uint32_t* value_len) const
{
    const char* const v = find_by_key(key);
    if (v == nullptr) return false;

    // 构造期已保证每条记录的 value 以 '\n' 结束；这里仍按 file_bytes 有界，
    // 不依赖那个不变量之外的东西（防御性，且不读入非本记录字节）。
    const char* const limit = reinterpret_cast<const char*>(file) + file_bytes;
    const char* p = v;
    while (p < limit && *p != '\n') ++p;
    if (p >= limit) return false;

    if (value != nullptr) *value = v;
    if (value_len != nullptr) *value_len = static_cast<uint32_t>(p - v);
    return true;
}

bool blob_praser::get_int(const blob_praser& self, const char* key, int* out)
{
    if (!out) return false;
    const char* const v = self.find_by_key(key);
    if (v == nullptr) return false;
    return parse_int_value(
        v, reinterpret_cast<const char*>(self.file) + self.file_bytes, out);
}

bool blob_praser::get_uuid(const blob_praser& self, const char* key,
                           blob_uuid* out)
{
    if (!out) return false;
    const char* const v = self.find_by_key(key);
    if (v == nullptr) return false;
    return parse_uuid_value(
        v, reinterpret_cast<const char*>(self.file) + self.file_bytes, out);
}

int blob_praser::result() const
{
    return check_res;
}

bool blob_praser::ok() const
{
    return check_res == static_cast<int>(prase_status::ok);
}

uint32_t blob_praser::count() const
{
    return ok() ? key_count : 0;
}

bool blob_praser::entry_at(uint32_t index, const char** key,
                           uint32_t* key_len, const char** value,
                           uint32_t* value_len) const
{
    if (!ok() || index >= key_count) return false;

    const char* const rec = key_record_begin(index);
    if (rec == nullptr) return false;

    const char* const end = reinterpret_cast<const char*>(file) + file_bytes;

    // key：记录起点到第一个 '='。
    uint32_t klen = key_len_until_equal(rec, end);
    if (klen == 0) return false;

    // value：'=' 后到下一个 '\n'；构造期已保证 '\n' 存在。
    const char* const vs = rec + klen + 1;
    const char* ve = vs;
    while (ve < end && *ve != '\n') ++ve;
    if (ve >= end) return false;

    if (key != nullptr) *key = rec;
    if (key_len != nullptr) *key_len = klen;
    if (value != nullptr) *value = vs;
    if (value_len != nullptr) *value_len = static_cast<uint32_t>(ve - vs);
    return true;
}

const char* blob_praser::status_name(int status)
{
    switch (static_cast<prase_status>(status)) {
        case prase_status::ok:                 return "ok";
        case prase_status::err_argument:       return "err_argument";
        case prase_status::err_magic:          return "err_magic";
        case prase_status::err_version:        return "err_version";
        case prase_status::err_header:         return "err_header";
        case prase_status::err_file_size:      return "err_file_size";
        case prase_status::err_table:          return "err_table";
        case prase_status::err_table_checksum: return "err_table_checksum";
        case prase_status::err_file_checksum:  return "err_file_checksum";
        case prase_status::err_text:           return "err_text";
        case prase_status::err_key_order:      return "err_key_order";
        case prase_status::err_value_syntax:   return "err_value_syntax";
    }
    return "err_unknown";
}

const uint8_t* blob_praser::key_record_at(uint32_t index) const
{
    if (index >= key_count) return nullptr;
    if (table_off > file_bytes) return nullptr;
    if (index * BOOT_CFG_BLOB_KEY_OFF_BYTES > table_bytes) return nullptr;

    const uint32_t off = read_u32_le(
        file + table_off + index * BOOT_CFG_BLOB_KEY_OFF_BYTES);
    if (off >= file_bytes) return nullptr;
    return file + off;
}

const char* blob_praser::key_record_begin(uint32_t index) const
{
    const uint8_t* const p = key_record_at(index);
    return p == nullptr ? nullptr : reinterpret_cast<const char*>(p);
}

const char* blob_praser::value_begin(uint32_t index) const
{
    const char* const rec = key_record_begin(index);
    return rec == nullptr ? nullptr : value_begin_of_record(rec);
}

const char* blob_praser::value_begin_of_record(const char* key_record)
{
    if (key_record == nullptr) return nullptr;
    const char* p = key_record;
    while (*p != '=' && *p != '\0') ++p;
    if (*p != '=') return nullptr;
    return p + 1;
}

uint32_t blob_praser::cstr_len(const char* s)
{
    if (s == nullptr) return 0;
    uint32_t n = 0;
    while (s[n] != '\0') ++n;
    return n;
}

int blob_praser::key_compare(const char* a, uint32_t a_len,
                             const char* b, uint32_t b_len)
{
    const uint32_t n = a_len < b_len ? a_len : b_len;
    for (uint32_t i = 0; i < n; ++i) {
        const unsigned char ca = static_cast<unsigned char>(a[i]);
        const unsigned char cb = static_cast<unsigned char>(b[i]);
        if (ca != cb) return ca < cb ? -1 : 1;
    }
    if (a_len == b_len) return 0;
    return a_len < b_len ? -1 : 1;
}

uint32_t blob_praser::key_len_until_equal(const char* key_record,
                                          const char* limit)
{
    if (key_record == nullptr || limit == nullptr || key_record >= limit)
        return 0;

    const char* p = key_record;
    while (p < limit && *p != '=') ++p;
    if (p >= limit) return 0;
    return static_cast<uint32_t>(p - key_record);
}

bool blob_praser::parse_int_value(const char* value, const char* limit, int* out)
{
    if (value == nullptr || limit == nullptr || out == nullptr ||
        value >= limit)
        return false;

    const char* p = value;
    bool neg = false;
    if (*p == '+' || *p == '-') {
        neg = (*p == '-');
        ++p;
    }
    if (p >= limit || *p == '\n') return false;

    uint64_t mag = 0;
    bool any = false;
    while (p < limit && *p != '\n') {
        const char c = *p++;
        if (c < '0' || c > '9') return false;
        const uint64_t d = static_cast<uint64_t>(c - '0');
        if (mag > (0xFFFFFFFFFFFFFFFFull - d) / 10ull) return false;
        mag = mag * 10ull + d;
        any = true;
    }
    if (!any) return false;

    if (neg) {
        if (mag > 0x80000000ull) return false;
        *out = (mag == 0x80000000ull) ? (-2147483647 - 1)
                                      : -static_cast<int>(mag);
    } else {
        if (mag > 0x7FFFFFFFull) return false;
        *out = static_cast<int>(mag);
    }
    return true;
}

bool blob_praser::parse_uuid_value(const char* value, const char* limit,
                                   blob_uuid* out)
{
    if (value == nullptr || limit == nullptr || out == nullptr ||
        value >= limit)
        return false;

    const char* p = value;
    uint32_t produced = 0;

    // 规范形态：8-4-4-4-12，共 36 字符。
    for (uint32_t i = 0; i < 36;) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (p >= limit || *p != '-') return false;
            ++p;
            ++i;
            continue;
        }
        if (p >= limit || p + 1 >= limit) return false;
        const int hi = hex_nibble(p[0]);
        const int lo = hex_nibble(p[1]);
        if (hi < 0 || lo < 0) return false;
        if (produced >= 16) return false;
        out->bytes[produced++] =
            static_cast<uint8_t>((hi << 4) | lo);
        p += 2;
        i += 2;
    }

    if (produced != 16) return false;
    if (p < limit && *p != '\n') return false;
    return true;
}
