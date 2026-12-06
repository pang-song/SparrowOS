// ksym_inspect.cpp — ksym 文件解析/自检工具（宿主工具）
//
// 读取 src/include/abi/ksym_file.h 定义的 `ksym` 文件，打印文件头字段与
// 各区间布局，并做结构自检（magic/版本/尺寸/对齐/顺序/索引）。
//
// 用法：
//   ksym_inspect --input-file <ksym>                    # 头 + 布局 + 统计
//   ksym_inspect --input-file <ksym> --find-addr 0x...  # 地址 -> 符号
//   ksym_inspect --input-file <ksym> --find-name <名>   # 名字 -> 所有条目
//
// 退出码：0 = 结构自检通过；1 = 文件损坏/不符合契约；2 = 参数错误。

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "abi/ksym_file.h"

namespace {

[[noreturn]] void fail(const std::string& what) { throw std::runtime_error(what); }

std::vector<uint8_t> read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) fail("无法打开输入文件: " + path);
    in.seekg(0, std::ios::end);
    const std::streamoff len = in.tellg();
    if (len < 0) fail("无法取得输入文件长度: " + path);
    in.seekg(0, std::ios::beg);
    std::vector<uint8_t> buf(static_cast<size_t>(len));
    if (len > 0 && !in.read(reinterpret_cast<char*>(buf.data()), len))
        fail("读取输入文件失败: " + path);
    return buf;
}

const char* stt_name(uint8_t t) {
    switch (t) {
        case KSYM_STT_NOTYPE:    return "NOTYPE";
        case KSYM_STT_OBJECT:    return "OBJECT";
        case KSYM_STT_FUNC:      return "FUNC";
        case KSYM_STT_SECTION:   return "SECTION";
        case KSYM_STT_FILE:      return "FILE";
        case KSYM_STT_COMMON:    return "COMMON";
        case KSYM_STT_TLS:       return "TLS";
        case KSYM_STT_GNU_IFUNC: return "GNU_IFUNC";
        default:                 return "?";
    }
}

const char* stb_name(uint8_t b) {
    switch (b) {
        case KSYM_STB_LOCAL:      return "LOCAL";
        case KSYM_STB_GLOBAL:     return "GLOBAL";
        case KSYM_STB_WEAK:       return "WEAK";
        case KSYM_STB_GNU_UNIQUE: return "GNU_UNIQUE";
        default:                  return "?";
    }
}

const char* stv_name(uint8_t v) {
    switch (v) {
        case KSYM_STV_DEFAULT:   return "DEFAULT";
        case KSYM_STV_INTERNAL:  return "INTERNAL";
        case KSYM_STV_HIDDEN:    return "HIDDEN";
        case KSYM_STV_PROTECTED: return "PROTECTED";
        default:                 return "?";
    }
}

// 已校验过的只读视图：所有访问都走这里，避免各处重复算偏移。
struct ksym_view {
    std::vector<uint8_t> buf;
    const ksym_file_head_t* h = nullptr;
    const main_table_entry_t* entries = nullptr;
    const uint64_t* name_offsets = nullptr;
    const uint64_t* name_order = nullptr;
    const char* name_blob = nullptr;

    uint64_t symbol_count() const { return h->symbol_count; }
    uint64_t unique_name_count() const { return h->unique_name_count; }

    const char* name_of(uint64_t name_id) const {
        return name_blob + name_offsets[name_id];
    }
    const char* entry_name(uint64_t index) const { return name_of(entries[index].name_id); }
};

void require(bool cond, const std::string& what) {
    if (!cond) fail(what);
}

ksym_view load(const std::string& path) {
    ksym_view v;
    v.buf = read_file(path);
    require(v.buf.size() >= KSYM_FILE_HEAD_BYTES, "文件小于文件头，不是 ksym");
    v.h = reinterpret_cast<const ksym_file_head_t*>(v.buf.data());

    require(v.h->magic == KSYM_FILE_MAGIC,
            "magic 不符（应为 KSYM，实际 0x" + [&] {
                char b[16];
                std::snprintf(b, sizeof b, "%08x", v.h->magic);
                return std::string(b);
            }() + "）");
    require(v.h->version == KSYM_FILE_VERSION,
            "version 不符（应为本工具认的 " + std::to_string(KSYM_FILE_VERSION) +
                "，实际 " + std::to_string(v.h->version) + "）");
    require(v.h->head_size == KSYM_FILE_HEAD_BYTES,
            "head_size 不符（应为 " + std::to_string(KSYM_FILE_HEAD_BYTES) +
                "，实际 " + std::to_string(v.h->head_size) + "）");
    require(v.h->file_size == v.buf.size(),
            "file_size(" + std::to_string(v.h->file_size) + ") 与实际长度(" +
                std::to_string(v.buf.size()) + ") 不符");

    const uint64_t n = v.h->symbol_count;
    const uint64_t u = v.h->unique_name_count;
    auto span_ok = [&](const char* tag, uint64_t off, uint64_t bytes) {
        require(off % KSYM_TABLE_ALIGN == 0,
                std::string(tag) + " 偏移未按 8 字节对齐: " + std::to_string(off));
        require(off <= v.buf.size() && bytes <= v.buf.size() - off,
                std::string(tag) + " 越界: off=" + std::to_string(off) +
                    " bytes=" + std::to_string(bytes));
    };
    span_ok("symbol_table", v.h->symbol_table_off, n * KSYM_MAIN_ENTRY_BYTES);
    span_ok("name_offsets", v.h->name_offsets_off, u * sizeof(uint64_t));
    span_ok("name_order", v.h->name_order_off, n * sizeof(uint64_t));
    require(v.h->name_blob_off <= v.buf.size() &&
                v.h->name_blob_size <= v.buf.size() - v.h->name_blob_off,
            "name_blob 越界");
    require(v.h->build_id_off <= v.buf.size() &&
                v.h->build_id_size <= v.buf.size() - v.h->build_id_off,
            "build_id 越界");
    require((v.h->build_id_size != 0) == (v.h->build_id_type != KSYM_BUILD_ID_NONE),
            "build_id_type 与 build_id_size 不自洽（有 id 却没 type，或反之）");
    require(v.h->reserved0 == 0, "head.reserved0 非 0");

    v.entries = reinterpret_cast<const main_table_entry_t*>(v.buf.data() + v.h->symbol_table_off);
    v.name_offsets = reinterpret_cast<const uint64_t*>(v.buf.data() + v.h->name_offsets_off);
    v.name_order = reinterpret_cast<const uint64_t*>(v.buf.data() + v.h->name_order_off);
    v.name_blob = reinterpret_cast<const char*>(v.buf.data() + v.h->name_blob_off);
    return v;
}

struct region {
    const char* name;
    uint64_t off;
    uint64_t bytes;
    uint64_t count;
    uint64_t elem;  // 0 = 字节区间
};

void print_regions(const ksym_view& v) {
    const ksym_file_head_t& h = *v.h;
    const uint64_t n = h.symbol_count;
    const uint64_t u = h.unique_name_count;
    std::vector<region> regions = {
        {"header",        0,                    KSYM_FILE_HEAD_BYTES,      0, 0},
        {"symbol_table",  h.symbol_table_off,   n * KSYM_MAIN_ENTRY_BYTES, n, KSYM_MAIN_ENTRY_BYTES},
        {"name_offsets",  h.name_offsets_off,   u * sizeof(uint64_t),      u, sizeof(uint64_t)},
        {"name_order",    h.name_order_off,     n * sizeof(uint64_t),      n, sizeof(uint64_t)},
        {"name_blob",     h.name_blob_off,      h.name_blob_size,          0, 0},
    };
    if (h.build_id_size != 0)
        regions.push_back({"build_id", h.build_id_off, h.build_id_size, 0, 0});
    std::cout << "\n区间布局（相对文件头偏移；elem=元素字节数，0 表示字节区）\n";
    std::printf("  %-14s %10s %10s %12s %10s %12s\n",
                "区间", "off", "end", "bytes", "count", "elem");
    uint64_t prev_end = 0;
    for (const region& r : regions) {
        const uint64_t end = r.off + r.bytes;
        std::printf("  %-14s 0x%08llx 0x%08llx %12llu %10llu %12llu",
                    r.name, static_cast<unsigned long long>(r.off),
                    static_cast<unsigned long long>(end),
                    static_cast<unsigned long long>(r.bytes),
                    static_cast<unsigned long long>(r.count),
                    static_cast<unsigned long long>(r.elem));
        if (r.off > prev_end)
            std::printf("   <- 前段后有 %llu B 填充",
                        static_cast<unsigned long long>(r.off - prev_end));
        std::printf("\n");
        prev_end = end;
    }
    if (h.file_size > prev_end)
        std::printf("  %-14s 0x%08llx 0x%08llx %12llu %10s %12s   <- 尾部填充\n",
                    "(tail)", static_cast<unsigned long long>(prev_end),
                    static_cast<unsigned long long>(h.file_size),
                    static_cast<unsigned long long>(h.file_size - prev_end), "-", "-");
}

void self_check(const ksym_view& v) {
    const uint64_t n = v.symbol_count();
    const uint64_t u = v.unique_name_count();
    std::vector<std::string> problems;

    for (uint64_t i = 1; i < n; ++i) {
        if (v.entries[i].entry_vaddr < v.entries[i - 1].entry_vaddr) {
            problems.push_back("主表地址非升序 @ index " + std::to_string(i));
            break;
        }
    }
    uint64_t bad_id = 0, bad_reserved = 0, zero_size = 0, zero_addr = 0;
    for (uint64_t i = 0; i < n; ++i) {
        const main_table_entry_t& e = v.entries[i];
        if (e.name_id >= u) ++bad_id;
        if (e.reserved[0] != 0 || e.reserved[1] != 0) ++bad_reserved;
        if (e.sym_size == 0) ++zero_size;
        if (e.entry_vaddr == 0) ++zero_addr;
    }
    if (bad_id) problems.push_back(std::to_string(bad_id) + " 条 name_id 越界");
    if (bad_reserved) problems.push_back(std::to_string(bad_reserved) + " 条 reserved 非 0");

    uint64_t name_problems = 0;
    uint64_t prev_off = 0;
    for (uint64_t i = 0; i < u; ++i) {
        const uint64_t off = v.name_offsets[i];
        if (off >= v.h->name_blob_size) {
            ++name_problems;
            continue;
        }
        const char* s = v.name_blob + off;
        const size_t cap = static_cast<size_t>(v.h->name_blob_size - off);
        if (std::memchr(s, '\0', cap) == nullptr) {
            ++name_problems;
            continue;
        }
        if (i > 0 && (off <= prev_off || std::strcmp(v.name_blob + prev_off, s) >= 0))
            ++name_problems;
        prev_off = off;
    }
    if (name_problems)
        problems.push_back(std::to_string(name_problems) + " 处唯一名越界/空名/非严格升序");

    uint64_t order_problems = 0;
    std::vector<uint8_t> seen(n, 0);
    for (uint64_t i = 0; i < n; ++i) {
        const uint64_t k = v.name_order[i];
        if (k >= n || seen[k]) {
            ++order_problems;
            continue;
        }
        seen[k] = 1;
        if (i > 0) {
            const uint64_t p = v.name_order[i - 1];
            const main_table_entry_t& a = v.entries[p];
            const main_table_entry_t& b = v.entries[k];
            if (a.name_id > b.name_id ||
                (a.name_id == b.name_id &&
                 (a.entry_vaddr > b.entry_vaddr ||
                  (a.entry_vaddr == b.entry_vaddr && p >= k))))
                ++order_problems;
        }
    }
    if (order_problems)
        problems.push_back(std::to_string(order_problems) + " 处 name_order 下标重复/越界/键序错乱");

    std::cout << "\n结构自检: " << (problems.empty() ? "通过" : "失败") << "\n";
    for (const std::string& p : problems) std::cout << "  ✗ " << p << "\n";
    if (!problems.empty()) fail("结构自检未通过");

    std::cout << "  · 主表地址非降序，name_id 全部 < " << u << "，reserved 全 0\n"
              << "  · 唯一名 " << u << " 个全部 NUL 结尾且严格字典序上升\n"
              << "  · name_order 是 0.." << (n - 1) << " 的排列，键序 = (name_id, vaddr, 主表下标)\n"
              << "  · 无符号大小(st_size==0)的条目: " << zero_size << "（0 表示大小未知，不是零长度）\n"
              << "  · 地址为 0 的条目: " << zero_addr << "（绝对符号，不在任何段内）\n"
              << "  · build-id: "
              << (v.h->build_id_size == 0
                      ? "无（该文件不绑定具体镜像）"
                      : std::to_string(v.h->build_id_size) + " B，type=" +
                            std::to_string(v.h->build_id_type))
              << "\n";
}

void print_stats(const ksym_view& v) {
    const uint64_t n = v.symbol_count();
    uint64_t by_bind[16] = {0};
    uint64_t by_type[16] = {0};
    uint64_t by_vis[4] = {0};
    for (uint64_t i = 0; i < n; ++i) {
        const main_table_entry_t& e = v.entries[i];
        ++by_bind[KSYM_BIND(e.sym_type) & 0xF];
        ++by_type[KSYM_TYPE(e.sym_type) & 0xF];
        ++by_vis[KSYM_VIS(e.sym_visibility)];
    }
    std::cout << "\n符号构成\n";
    std::printf("  %-12s %s\n", "bind", "数量");
    for (int b = 0; b < 16; ++b)
        if (by_bind[b]) std::printf("  %-12s %llu\n", stb_name(b), (unsigned long long)by_bind[b]);
    std::printf("  %-12s %s\n", "type", "数量");
    for (int t = 0; t < 16; ++t)
        if (by_type[t]) std::printf("  %-12s %llu\n", stt_name(t), (unsigned long long)by_type[t]);
    std::printf("  %-12s %s\n", "visibility", "数量");
    for (int s = 0; s < 4; ++s)
        if (by_vis[s]) std::printf("  %-12s %llu\n", stv_name(s), (unsigned long long)by_vis[s]);

    if (n) {
        std::cout << "\n地址范围\n";
        std::printf("  首条 0x%016llx  %s\n",
                    (unsigned long long)v.entries[0].entry_vaddr, v.entry_name(0));
        std::printf("  末条 0x%016llx  %s\n",
                    (unsigned long long)v.entries[n - 1].entry_vaddr,
                    v.entry_name(n - 1));
        std::cout << "\n名字样例\n";
        std::printf("  name_id 0           : %s\n", v.name_of(0));
        std::printf("  name_id %-11llu: %s\n",
                    (unsigned long long)(v.unique_name_count() - 1),
                    v.name_of(v.unique_name_count() - 1));
    }
}

// 地址 -> 符号：主表二分，命中区间显示 +offset，否则显示"所在符号之前"。
void find_addr(const ksym_view& v, uint64_t addr) {
    const uint64_t n = v.symbol_count();
    uint64_t lo = 0, hi = n;
    while (lo < hi) {  // upper_bound：找第一个 entry_vaddr > addr
        const uint64_t mid = lo + (hi - lo) / 2;
        if (v.entries[mid].entry_vaddr <= addr) lo = mid + 1; else hi = mid;
    }
    std::printf("\n查找地址 0x%016llx\n", (unsigned long long)addr);
    if (lo == 0) {
        std::cout << "  地址低于主表最小符号（0x" << std::hex << v.entries[0].entry_vaddr
                  << std::dec << "）\n";
        return;
    }
    const uint64_t i = lo - 1;
    const main_table_entry_t& e = v.entries[i];
    const uint64_t delta = addr - e.entry_vaddr;
    const char* inside = (e.sym_size != 0 && delta < e.sym_size) ? "命中符号体内" : "仅前置符号";
    std::printf("  最近前置符号: %s\n", v.entry_name(i));
    std::printf("    主表下标 %llu, vaddr 0x%016llx, size %u, 偏移 +0x%llx\n",
                (unsigned long long)i, (unsigned long long)e.entry_vaddr, e.sym_size,
                (unsigned long long)delta);
    std::printf("    type %s/%s, visibility %s -> %s\n",
                stb_name(KSYM_BIND(e.sym_type)), stt_name(KSYM_TYPE(e.sym_type)),
                stv_name(KSYM_VIS(e.sym_visibility)), inside);
}

// 名字 -> 所有条目：扫唯一名（数量在千级，足够快），再按 name_order 收集。
void find_name(const ksym_view& v, const std::string& want) {
    const uint64_t u = v.unique_name_count();
    uint64_t name_id = u;
    for (uint64_t i = 0; i < u; ++i) {
        if (want == v.name_of(i)) {
            name_id = i;
            break;
        }
    }
    std::cout << "\n查找符号名 \"" << want << "\"\n";
    if (name_id == u) {
        std::cout << "  未找到（唯一名表共 " << u << " 个）\n";
        return;
    }
    uint32_t count = 0;
    std::printf("  name_id %llu，条目：\n", (unsigned long long)name_id);
    for (uint64_t k = 0; k < v.symbol_count(); ++k) {
        const uint64_t idx = v.name_order[k];
        if (v.entries[idx].name_id < name_id) continue;
        if (v.entries[idx].name_id > name_id) break;
        const main_table_entry_t& e = v.entries[idx];
        std::printf("    0x%016llx  size %-8u  %s/%s  vis %s  (主表下标 %llu)\n",
                    (unsigned long long)e.entry_vaddr, e.sym_size,
                    stb_name(KSYM_BIND(e.sym_type)), stt_name(KSYM_TYPE(e.sym_type)),
                    stv_name(KSYM_VIS(e.sym_visibility)), (unsigned long long)idx);
        ++count;
    }
    std::printf("  共 %u 条\n", count);
}

void usage(const char* argv0) {
    std::cerr << "用法: " << argv0 << " <ksym文件> [--find-addr <hex>] [--find-name <名>]\n"
              << "  <ksym文件>   位置参数，待解析的 ksym 文件（见 src/include/abi/ksym_file.h）\n"
              << "  --find-addr  可选：按地址查符号（支持 0x 前缀）\n"
              << "  --find-name  可选：按完整符号名查所有条目\n";
}

}  // namespace

int main(int argc, char* argv[]) {
    std::string input;
    std::string find_addr_s;
    std::string find_name_s;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--find-addr" || a == "--find-name") {
            if (i + 1 >= argc) {
                usage(argv[0]);
                return 2;
            }
            (a == "--find-addr" ? find_addr_s : find_name_s) = argv[++i];
        } else if (a == "-h" || a == "--help") {
            usage(argv[0]);
            return 0;
        } else if (!a.empty() && a[0] == '-') {
            std::cerr << "未知参数: " << a << "\n";
            usage(argv[0]);
            return 2;
        } else if (input.empty()) {
            input = a;  // 位置参数：ksym 文件
        } else {
            std::cerr << "多余的参数: " << a << "（ksym 文件只收一个）\n";
            usage(argv[0]);
            return 2;
        }
    }
    if (input.empty()) {
        std::cerr << "缺少位置参数: ksym 文件\n";
        usage(argv[0]);
        return 2;
    }

    try {
        const ksym_view v = load(input);
        const ksym_file_head_t& h = *v.h;

        char magic[5] = {static_cast<char>(h.magic & 0xFF),
                         static_cast<char>((h.magic >> 8) & 0xFF),
                         static_cast<char>((h.magic >> 16) & 0xFF),
                         static_cast<char>((h.magic >> 24) & 0xFF), '\0'};
        std::printf("文件        : %s\n", input.c_str());
        std::printf("大小        : %llu B (%.3f MiB)\n", (unsigned long long)v.buf.size(),
                    v.buf.size() / 1024.0 / 1024.0);
        std::printf("magic       : \"%s\" (0x%08x) %s\n", magic, h.magic,
                    h.magic == KSYM_FILE_MAGIC ? "OK" : "MISMATCH");
        std::printf("version     : %u\n", h.version);
        std::printf("head_size   : %u B\n", h.head_size);
        std::printf("file_size   : %llu B\n", (unsigned long long)h.file_size);
        std::printf("symbols     : %llu 条（%llu B/条）\n", (unsigned long long)h.symbol_count,
                    (unsigned long long)KSYM_MAIN_ENTRY_BYTES);
        std::printf("unique names: %llu 个（name_blob %llu B）\n",
                    (unsigned long long)h.unique_name_count,
                    (unsigned long long)h.name_blob_size);
        std::cout << "build id    : ";
        if (h.build_id_size == 0) {
            std::cout << "(无；生成的源 ELF 没有 build-id)\n";
        } else {
            for (uint64_t i = 0; i < h.build_id_size; ++i)
                std::printf("%02x", v.buf[h.build_id_off + i]);
            std::printf("（type=%u，%llu B）\n", h.build_id_type,
                        (unsigned long long)h.build_id_size);
        }

        print_regions(v);
        self_check(v);
        print_stats(v);

        if (!find_addr_s.empty()) {
            const char* s = find_addr_s.c_str();
            char* end = nullptr;
            const unsigned long long a = std::strtoull(s, &end, 0);
            require(end != s && *end == '\0', "无法解析地址: " + find_addr_s);
            find_addr(v, static_cast<uint64_t>(a));
        }
        if (!find_name_s.empty()) find_name(v, find_name_s);
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "错误: " << ex.what() << "\n";
        return 1;
    }
}
