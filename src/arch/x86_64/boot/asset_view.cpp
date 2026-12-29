#include "abi/base_types.h"
#include "boot/asset_view.h"

// ════════════════════════════════════════════════════════════════
// asset_view 实现 — 包内数据的只读索引
//
// 无堆、无深拷贝、无状态机。索引数组在 .bss，条目里的 name/data 指针
// 指向信息包内部；包页状态是 transfer_package，终身常驻。
// ════════════════════════════════════════════════════════════════

namespace {

asset_view_entry s_entries[ASSET_VIEW_CAP];
u64         s_count = 0;
bool             s_ready = false;

u64 arg0_len_of(const char* s)
{
    u64 n = 0;
    while (s[n] && s[n] != ' ') n++;
    return n;
}

// full 是完整多arg 串，arg0 是本名 token：full 的 arg0 部分精确等于 arg0
bool arg0_eq(const char* full, const char* arg0)
{
    if (!full || !arg0) return false;
    const u64 al = arg0_len_of(arg0);
    if (arg0_len_of(full) != al) return false;
    for (u64 i = 0; i < al; ++i)
        if (full[i] != arg0[i]) return false;
    return true;
}

const char* asset_arg1(const char* name)
{
    if (!name) return nullptr;
    while (*name && *name != ' ') ++name;
    if (*name != ' ') return nullptr;
    return name + 1;
}

const char* asset_arg2(const char* name)
{
    const char* a1 = asset_arg1(name);
    if (!a1) return nullptr;
    while (*a1 && *a1 != ' ') ++a1;
    if (*a1 != ' ') return nullptr;
    return a1 + 1;
}

u64 parse_hex_u64(const char* s)
{
    if (!s) return 0;
    u64 v = 0;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
    for (; *s; ++s) {
        const char c = *s;
        u64 d;
        if (c >= '0' && c <= '9')      d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else break;
        v = v * 16 + d;
    }
    return v;
}

// 按 arg1 路由解析 desc blob 大小（与 init 侧 asset_desc_size 同语义）
u64 desc_size_of(const char* name, const asset_route_entry_t* r)
{
    if (!r) return 0;
    switch (r->kind) {
    case ASSET_KIND_MEM_INTERVAL: return sizeof(vm_interval);
    case ASSET_KIND_MOVABLE_FILE: return sizeof(movable_file_entry_t);
    case ASSET_KIND_PINTERVAL:    return sizeof(p_interval);
    case ASSET_KIND_SCALAR:       return sizeof(u64);
    case ASSET_KIND_PHYMEM_BLOB:  return r->desc_size ? r->desc_size : parse_hex_u64(asset_arg2(name));
    case ASSET_KIND_ARCH:         return 0;   // 无当前消费方，允许空 desc
    default:                      return 0;
    }
}

bool range_in_pkt(u64 off, u64 len, u64 bytes)
{
    return off <= bytes && len <= bytes - off;
}

// 名字必须在包内以 NUL 结尾；返回长度（不含 NUL），失败返回 false。
bool name_len_in_pkt(u64 name_off, u64 bytes, const u8* base,
                     u64* out_len)
{
    if (!range_in_pkt(name_off, 1, bytes)) return false;
    const char* s = reinterpret_cast<const char*>(base + name_off);
    u64 n = 0;
    while (name_off + n < bytes && s[n] != '\0') ++n;
    if (name_off + n >= bytes) return false;   // 到包尾都没遇到 NUL
    *out_len = n;
    return true;
}

} // namespace

bool asset_view_init(const info_pkg_view* pkg)
{
    if (!pkg || !pkg->hdr || !pkg->base) return false;
    if (s_ready) return false;   // 一次性：boot 单线程点已初始化

    const u64 n = pkg->hdr->properties_count;
    if (n == 0 || n > ASSET_VIEW_CAP) return false;

    const asset_entry_t* props = pkg->properties();
    if (!props) return false;

    const u8* base  = pkg->base;
    const u64 bytes = pkg->bytes;

    for (u64 i = 0; i < n; ++i) {
        if (!props[i].name || !props[i].data) return false;

        // 包内仍存偏移量（info_pkg_validate 不改写），现场还原为线性地址。
        const u64 name_off = reinterpret_cast<u64>(props[i].name);
        const u64 data_off = reinterpret_cast<u64>(props[i].data);

        u64 nl = 0;
        if (!name_len_in_pkt(name_off, bytes, base, &nl)) return false;

        const char* full = reinterpret_cast<const char*>(base + name_off);

        const char* arg1 = asset_arg1(full);
        if (!arg1) return false;
        const asset_route_entry_t* r = resolve_asset_route(arg1);
        if (!r) return false;

        const u64 dsz = desc_size_of(full, r);
        if (dsz == 0 && r->kind != ASSET_KIND_ARCH) return false;
        if (dsz > 0xFFFFull) return false;      // desc_size 字段是 u16
        if (!range_in_pkt(data_off, dsz, bytes)) return false;

        // arg0 唯一性（真名任意两两不同）
        for (u64 j = 0; j < i; ++j)
            if (arg0_eq(s_entries[j].name, full)) return false;

        s_entries[i] = asset_view_entry{
            full,
            reinterpret_cast<const void*>(base + data_off),
            r->kind,
            static_cast<u16>(dsz),
        };
    }

    s_count = n;
    s_ready = true;
    return true;
}

const asset_view_entry* asset_find(const char* arg0)
{
    if (!arg0 || !s_ready) return nullptr;
    for (u64 i = 0; i < s_count; ++i)
        if (arg0_eq(s_entries[i].name, arg0)) return &s_entries[i];
    return nullptr;
}

bool asset_view_ready()
{
    return s_ready;
}

u64 asset_view_count()
{
    return s_ready ? s_count : 0;
}
