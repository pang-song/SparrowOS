// ════════════════════════════════════════════════════════════════
// boot_cfg_blob_builder — /boot.cfg → boot_cfg_blob 的独立宿主构建器
//
// 输入：源形态的 `key = value # comment` 文本（默认 var/boot.cfg）
// 输出：abi/boot_cfg_blob.h 定义的 blob（默认 var/boot.cfg.blob）
//
//       [64B header][key_offsets: u32 × key_count][canonical text]
//
// 与 initramfs-builder 完全独立：本程序只负责“文本 → blob”，
// 不读 JSON、不生成 initramfs、不参与镜像装配。
//
// 解析与排序复用 src/boot_cfg_parser/text_cfg.cpp（与运行期同一份算法），
// 因此 canonical text 的 key 顺序、字符集、长度限制不会出现第二套口径。
// ════════════════════════════════════════════════════════════════
#include "abi/boot_cfg_blob.h"
#include "util/text_cfg.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

struct fnv1a64 {
    uint64_t h = BOOT_CFG_BLOB_CHECKSUM_OFFSET_BASIS;

    void update(const void* data, size_t n)
    {
        const uint8_t* p = static_cast<const uint8_t*>(data);
        for (size_t i = 0; i < n; ++i) {
            h ^= p[i];
            h *= BOOT_CFG_BLOB_CHECKSUM_PRIME;
        }
    }
};

std::vector<uint8_t> read_file(const std::string& path)
{
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs)
        throw std::runtime_error("cannot open input: " + path);

    ifs.seekg(0, std::ios::end);
    const std::streamoff end = ifs.tellg();
    if (end < 0)
        throw std::runtime_error("cannot size input: " + path);
    ifs.seekg(0, std::ios::beg);

    std::vector<uint8_t> buf(static_cast<size_t>(end));
    if (!buf.empty() &&
        !ifs.read(reinterpret_cast<char*>(buf.data()),
                  static_cast<std::streamsize>(buf.size())))
        throw std::runtime_error("cannot read input: " + path);
    return buf;
}

void write_file(const std::string& path, const std::vector<uint8_t>& data)
{
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs)
        throw std::runtime_error("cannot open output: " + path);
    if (!data.empty())
        ofs.write(reinterpret_cast<const char*>(data.data()),
                  static_cast<std::streamsize>(data.size()));
    if (!ofs)
        throw std::runtime_error("cannot write output: " + path);
}

// 生成 blob。返回 key 数，便于 main 打印摘要。
uint32_t build_blob(const std::vector<uint8_t>& src, std::vector<uint8_t>& out)
{
    if (src.size() > 0xFFFFFFFFu)
        throw std::runtime_error("input too large for u32 offsets");

    text_cfg_view view{};
    const text_cfg_report rep = text_cfg_parse_ex(
        reinterpret_cast<const char*>(src.data()),
        static_cast<uint32_t>(src.size()), &view, /*require_sorted=*/false,
        /*max_bytes=*/1u << 20);   // 源形态允许注释，不受打包文本 8 KiB 上限约束
    if (rep.status != text_cfg_status::ok &&
        rep.status != text_cfg_status::empty) {
        std::string msg = std::string("source parse failed: ") +
                          text_cfg_status_name(rep.status);
        if (rep.line) msg += " at line " + std::to_string(rep.line);
        throw std::runtime_error(msg);
    }

    // 源形态允许任意顺序；打包形态必须按键字节序升序。
    std::vector<uint16_t> order(view.count);
    for (uint16_t i = 0; i < view.count; ++i) order[i] = i;
    std::stable_sort(order.begin(), order.end(),
                     [&view](uint16_t a, uint16_t b) {
                         const text_cfg_entry& ea = view.entries[a];
                         const text_cfg_entry& eb = view.entries[b];
                         return text_cfg_key_cmp(ea.key, ea.key_len,
                                                 eb.key, eb.key_len) < 0;
                     });

    // canonical text：key=value\n
    std::vector<uint8_t> text;
    text.reserve(src.size());
    for (uint16_t i : order) {
        const text_cfg_entry& e = view.entries[i];
        text.insert(text.end(), e.key, e.key + e.key_len);
        text.push_back('=');
        text.insert(text.end(), e.val, e.val + e.val_len);
        text.push_back('\n');
    }

    const uint32_t key_count = view.count;
    const uint32_t table_off  = sizeof(boot_cfg_blob_header);
    const uint32_t table_bytes = key_count * BOOT_CFG_BLOB_KEY_OFF_BYTES;
    const uint32_t text_off   = table_off + table_bytes;
    const uint32_t file_bytes = text_off + static_cast<uint32_t>(text.size());

    if (file_bytes < text_off)
        throw std::runtime_error("output size overflow");

    out.assign(file_bytes, 0);

    boot_cfg_blob_header h{};
    h.magic                   = BOOT_CFG_BLOB_MAGIC;
    h.version                 = BOOT_CFG_BLOB_VERSION;
    h.header_bytes            = BOOT_CFG_BLOB_HEADER_BYTES;
    h.flags                   = 0;
    h.file_bytes              = file_bytes;
    h.key_count               = key_count;
    h.key_off_table_off       = table_off;
    h.key_off_table_bytes     = table_bytes;
    h.text_off                = text_off;
    h.key_off_table_checksum  = 0;
    h.file_checksum           = 0;
    h.reserved                = 0;
    std::memcpy(out.data(), &h, sizeof(h));

    // 偏移表：第 i 条 key 在文件中的绝对起点。
    uint32_t cursor = text_off;
    uint32_t slot   = 0;
    for (uint16_t i : order) {
        const text_cfg_entry& e = view.entries[i];
        std::memcpy(out.data() + table_off +
                        slot * BOOT_CFG_BLOB_KEY_OFF_BYTES,
                    &cursor, sizeof(cursor));
        const uint32_t rec = static_cast<uint32_t>(e.key_len) + 1u +
                             static_cast<uint32_t>(e.val_len) + 1u;
        if (cursor > file_bytes || rec > file_bytes - cursor)
            throw std::runtime_error("record exceeds blob size");
        cursor += rec;
        ++slot;
    }
    if (cursor != file_bytes)
        throw std::runtime_error("record layout drift");

    if (!text.empty())
        std::memcpy(out.data() + text_off, text.data(), text.size());

    // 两个校验字段此时均为 0：
    //   · 偏移表校验只覆盖表本身；
    //   · 整文件校验覆盖整个 blob（含两个字段的 0 值）。
    fnv1a64 table_sum;
    table_sum.update(out.data() + table_off, table_bytes);

    fnv1a64 file_sum;
    file_sum.update(out.data(), out.size());

    h.key_off_table_checksum = table_sum.h;
    h.file_checksum          = file_sum.h;
    std::memcpy(out.data(), &h, sizeof(h));

    return key_count;
}

// 自检：按 abi/boot_cfg_blob.h 的不变量重新读一遍，防止写出“自己能读、
// 别人不能读”的文件。失败直接抛异常，构建器不产出坏 blob。
void verify_blob(const std::vector<uint8_t>& blob)
{
    if (blob.size() < sizeof(boot_cfg_blob_header))
        throw std::runtime_error("verify: shorter than header");

    boot_cfg_blob_header h{};
    std::memcpy(&h, blob.data(), sizeof(h));

    if (h.magic != BOOT_CFG_BLOB_MAGIC)
        throw std::runtime_error("verify: bad magic");
    if (h.version != BOOT_CFG_BLOB_VERSION)
        throw std::runtime_error("verify: bad version");
    if (h.header_bytes != BOOT_CFG_BLOB_HEADER_BYTES)
        throw std::runtime_error("verify: bad header_bytes");
    if (h.flags != 0 || h.reserved != 0)
        throw std::runtime_error("verify: reserved fields not zero");
    if (h.file_bytes != blob.size())
        throw std::runtime_error("verify: file_bytes mismatch");
    if (h.key_off_table_off != sizeof(boot_cfg_blob_header))
        throw std::runtime_error("verify: bad key_off_table_off");
    if (h.key_off_table_bytes !=
        h.key_count * BOOT_CFG_BLOB_KEY_OFF_BYTES)
        throw std::runtime_error("verify: bad key_off_table_bytes");
    if (h.text_off != h.key_off_table_off + h.key_off_table_bytes ||
        h.text_off > h.file_bytes)
        throw std::runtime_error("verify: bad text_off");

    // 整文件校验：把两个 checksum 字段按 0 代入。
    constexpr size_t kChecksumOff = offsetof(boot_cfg_blob_header, key_off_table_checksum);
    constexpr size_t kChecksumEnd = offsetof(boot_cfg_blob_header, reserved);
    fnv1a64 file_sum;
    file_sum.update(blob.data(), kChecksumOff);
    const uint8_t zeros[kChecksumEnd - kChecksumOff] = {};
    file_sum.update(zeros, sizeof(zeros));
    file_sum.update(blob.data() + kChecksumEnd, blob.size() - kChecksumEnd);
    if (file_sum.h != h.file_checksum)
        throw std::runtime_error("verify: file_checksum mismatch");

    fnv1a64 table_sum;
    table_sum.update(blob.data() + h.key_off_table_off, h.key_off_table_bytes);
    if (table_sum.h != h.key_off_table_checksum)
        throw std::runtime_error("verify: key_off_table_checksum mismatch");

    const uint32_t text_bytes = h.file_bytes - h.text_off;
    text_cfg_view view{};
    const text_cfg_report rep = text_cfg_parse(
        reinterpret_cast<const char*>(blob.data() + h.text_off), text_bytes,
        &view, /*require_sorted=*/true);
    if (rep.status != text_cfg_status::ok &&
        rep.status != text_cfg_status::empty)
        throw std::runtime_error(std::string("verify: text parse: ") +
                                 text_cfg_status_name(rep.status));
    if (view.count != h.key_count)
        throw std::runtime_error("verify: key_count mismatch");

    uint32_t prev_off = 0;
    for (uint32_t i = 0; i < h.key_count; ++i) {
        uint32_t off = 0;
        std::memcpy(&off, blob.data() + h.key_off_table_off +
                              i * BOOT_CFG_BLOB_KEY_OFF_BYTES, sizeof(off));
        if (off < h.text_off || off >= h.file_bytes)
            throw std::runtime_error("verify: key offset out of range");
        if (i == 0) {
            if (off != h.text_off)
                throw std::runtime_error("verify: first key not at text_off");
        } else if (off <= prev_off) {
            throw std::runtime_error("verify: key offsets not increasing");
        }
        prev_off = off;

        const text_cfg_entry& e = view.entries[i];
        if (e.key != reinterpret_cast<const char*>(blob.data() + off))
            throw std::runtime_error("verify: offset does not point at key");
    }

    if (text_bytes != 0 && blob.back() != '\n')
        throw std::runtime_error("verify: text does not end with newline");
}

}  // namespace

static void usage(const char* prog)
{
    std::fprintf(stderr,
        "Usage: %s --in <abs input.cfg> --out <abs output.blob>\n"
        "\n"
        "把源形态的 key=value 文本收紧成 abi/boot_cfg_blob.h 定义的 blob。\n"
        "两个参数都必填、都必须是绝对路径；没有位置参数、没有缺省值。\n",
        prog);
}

static std::string require_abs(const std::string& what, const std::string& p)
{
    if (p.empty())
        throw std::runtime_error(what + " is required");
    if (!fs::path(p).is_absolute())
        throw std::runtime_error(what + " must be an absolute path, got '" + p + "'");
    return p;
}

int main(int argc, char** argv)
{
    std::string in_path;
    std::string out_path;

    try {
        auto need_value = [&](int& i, const std::string& opt) -> std::string {
            if (i + 1 >= argc)
                throw std::runtime_error(opt + " requires a value");
            return argv[++i];
        };

        for (int i = 1; i < argc; ++i) {
            const std::string arg = argv[i];

            std::string name = arg;
            std::string inline_val;
            bool has_inline = false;
            if (arg.rfind("--", 0) == 0) {
                const auto eq = arg.find('=');
                if (eq != std::string::npos) {
                    name       = arg.substr(0, eq);
                    inline_val = arg.substr(eq + 1);
                    has_inline = true;
                }
            }
            auto value = [&](const char* opt) -> std::string {
                std::string v = has_inline ? inline_val : need_value(i, opt);
                if (v.empty())
                    throw std::runtime_error(std::string(opt) +
                                             " requires a non-empty value");
                return v;
            };

            if (name == "-h" || name == "--help") {
                usage(argv[0]);
                return 0;
            } else if (name == "--in") {
                in_path = value("--in");
            } else if (name == "--out") {
                out_path = value("--out");
            } else {
                throw std::runtime_error("unknown option '" + arg + "'");
            }
        }

        require_abs("--in", in_path);
        require_abs("--out", out_path);

        const std::vector<uint8_t> src = read_file(in_path);
        std::vector<uint8_t> blob;
        const uint32_t keys = build_blob(src, blob);
        verify_blob(blob);
        write_file(out_path, blob);

        std::cout << "[boot-cfg-blob] in=" << in_path
                  << " (" << src.size() << " bytes, " << keys << " keys)\n"
                  << "[boot-cfg-blob] out=" << out_path
                  << " (" << blob.size() << " bytes, header=64, table="
                  << keys * BOOT_CFG_BLOB_KEY_OFF_BYTES << ")\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "[boot-cfg-blob] error: " << e.what() << std::endl;
        std::cerr << "（--help 查看用法）" << std::endl;
        return 1;
    }
}
