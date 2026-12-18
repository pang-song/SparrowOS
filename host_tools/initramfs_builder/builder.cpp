#include "builder.hpp"

#include "initramfs_v2_format.hpp"

#include <nlohmann/json.hpp>

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace initramfs_builder_v2 {

namespace {

using json = nlohmann::json;
namespace fs = std::filesystem;
using namespace initramfs_v2;

void fail_unknown_keys(const std::string& where, const json& obj,
                       const std::vector<std::string>& allowed)
{
    for (auto it = obj.begin(); it != obj.end(); ++it) {
        bool ok = false;
        for (const auto& k : allowed) {
            if (it.key() == k) {
                ok = true;
                break;
            }
        }
        if (!ok)
            throw std::runtime_error(where + ": unknown key '" + it.key() + "'");
    }
}

std::vector<std::string> split_dest_path(const std::string& path)
{
    if (path.size() < 2 || path[0] != '/')
        throw std::runtime_error("dest_path must be an absolute in-image path "
                                 "with at least one segment: '" + path + "'");
    if (path.find('\0') != std::string::npos)
        throw std::runtime_error("dest_path must not contain NUL bytes");

    std::vector<std::string> segments;
    size_t start = 1;
    while (true) {
        const size_t slash = path.find('/', start);
        const std::string seg =
            (slash == std::string::npos)
                ? path.substr(start)
                : path.substr(start, slash - start);
        if (seg.empty())
            throw std::runtime_error("dest_path contains an empty segment: '" +
                                     path + "'");
        if (seg == "." || seg == "..")
            throw std::runtime_error("dest_path must not contain '.' or '..': '" +
                                     path + "'");
        if (seg.size() > 255)
            throw std::runtime_error("dest_path segment exceeds 255 bytes: '" +
                                     path + "'");
        segments.push_back(seg);
        if (slash == std::string::npos)
            break;
        start = slash + 1;
    }
    return segments;
}

uint32_t parse_permission(const json& entry)
{
    const auto it = entry.find("permission");
    if (it == entry.end())
        return 0644u;
    if (!it->is_string())
        throw std::runtime_error("'permission' must be a JSON string");

    const std::string s = it->get<std::string>();
    if (s.size() < 3 || s.size() > 4)
        throw std::runtime_error("permission must be a 3-4 digit octal string, got '" +
                                 s + "'");
    uint32_t value = 0;
    for (const char c : s) {
        if (c < '0' || c > '7')
            throw std::runtime_error("permission is not octal: '" + s + "'");
        value = value * 8u + static_cast<uint32_t>(c - '0');
    }
    if (value > PERMISSION_MASK)
        throw std::runtime_error("permission out of range 0..07777: '" + s + "'");
    return value;
}

uint32_t parse_id_field(const json& entry, const char* key)
{
    const auto it = entry.find(key);
    if (it == entry.end())
        return 0u;
    const json& v = *it;
    if (v.is_boolean() || !v.is_number_integer())
        throw std::runtime_error(std::string("'") + key +
                                 "' must be a non-negative JSON integer");

    if (v.is_number_unsigned()) {
        const uint64_t n = v.get<uint64_t>();
        if (n > std::numeric_limits<uint32_t>::max())
            throw std::runtime_error(std::string("'") + key +
                                     "' exceeds uint32 range");
        return static_cast<uint32_t>(n);
    }
    const int64_t n = v.get<int64_t>();
    if (n < 0)
        throw std::runtime_error(std::string("'") + key + "' must be non-negative");
    if (static_cast<uint64_t>(n) > std::numeric_limits<uint32_t>::max())
        throw std::runtime_error(std::string("'") + key +
                                 "' exceeds uint32 range");
    return static_cast<uint32_t>(n);
}

std::vector<uint8_t> read_file(const std::string& path)
{
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs.is_open())
        throw std::runtime_error("cannot read source file: " + path);
    const auto end = ifs.tellg();
    if (end < 0)
        throw std::runtime_error("cannot size source file: " + path);
    ifs.seekg(0);
    std::vector<uint8_t> buf(static_cast<size_t>(end));
    if (!buf.empty() &&
        !ifs.read(reinterpret_cast<char*>(buf.data()),
                  static_cast<std::streamsize>(buf.size())))
        throw std::runtime_error("cannot read source file: " + path);
    return buf;
}

uint64_t checked_add(uint64_t a, uint64_t b)
{
    if (a > std::numeric_limits<uint64_t>::max() - b)
        throw std::runtime_error("image layout offset overflow");
    return a + b;
}

uint64_t checked_mul(uint64_t a, uint64_t b)
{
    if (a != 0 && b > std::numeric_limits<uint64_t>::max() / a)
        throw std::runtime_error("image layout size overflow");
    return a * b;
}

uint64_t align_up(uint64_t v, uint64_t align)
{
    const uint64_t rem = v % align;
    return rem == 0 ? v : checked_add(v, align - rem);
}

uint64_t fnv1a64(const uint8_t* data, size_t size)
{
    uint64_t h = FNV1A64_OFFSET_BASIS;
    for (size_t i = 0; i < size; ++i) {
        h ^= static_cast<uint64_t>(data[i]);
        h *= FNV1A64_PRIME;
    }
    return h;
}

void put_le64(std::vector<uint8_t>& buf, size_t off, uint64_t v)
{
    for (size_t i = 0; i < 8; ++i)
        buf[off + i] = static_cast<uint8_t>((v >> (8 * i)) & 0xFFu);
}

enum class NodeType { Dir, File };

struct Node {
    NodeType type = NodeType::Dir;
    std::string name;  // single path component; empty for root
    uint32_t mode = 0;
    uint32_t uid = 0;
    uint32_t gid = 0;
    std::vector<uint8_t> content;
    std::vector<size_t> children;          // child inode indices, creation order
    std::map<std::string, size_t> lookup;  // only for dirs
    uint64_t data_off = 0;                 // absolute image offset (files)
    uint64_t child_first = 0;
    uint64_t child_count = 0;
};

void write_atomic(const std::string& out_path, const std::vector<uint8_t>& img)
{
    const fs::path p(out_path);
    const fs::path parent = p.parent_path();
    if (!parent.empty()) {
        std::error_code ec;
        fs::create_directories(parent, ec);
        if (ec)
            throw std::runtime_error("cannot create output directory '" +
                                     parent.string() + "': " + ec.message());
    }

    std::string tmpl = out_path + ".tmp.XXXXXX";
    std::vector<char> tmpl_buf(tmpl.begin(), tmpl.end());
    tmpl_buf.push_back('\0');
    const int fd = ::mkstemp(tmpl_buf.data());
    if (fd < 0)
        throw std::runtime_error("cannot create temp output near '" + out_path +
                                 "': " + std::strerror(errno));

    std::string tmp_path(tmpl_buf.data());
    int owned_fd = fd;
    try {
        if (::fchmod(owned_fd, 0644) != 0)
            throw std::runtime_error("cannot chmod temp output: " +
                                     std::string(std::strerror(errno)));

        size_t off = 0;
        while (off < img.size()) {
            const ssize_t n =
                ::write(owned_fd, img.data() + off, img.size() - off);
            if (n < 0) {
                if (errno == EINTR)
                    continue;
                throw std::runtime_error("cannot write temp output: " +
                                         std::string(std::strerror(errno)));
            }
            if (n == 0)
                throw std::runtime_error("short write to temp output");
            off += static_cast<size_t>(n);
        }
        if (::fsync(owned_fd) != 0)
            throw std::runtime_error("cannot fsync temp output: " +
                                     std::string(std::strerror(errno)));
        if (::close(owned_fd) != 0) {
            owned_fd = -1;
            throw std::runtime_error("cannot close temp output: " +
                                     std::string(std::strerror(errno)));
        }
        owned_fd = -1;

        if (::rename(tmp_path.c_str(), out_path.c_str()) != 0)
            throw std::runtime_error("cannot rename temp output to '" + out_path +
                                     "': " + std::strerror(errno));
        tmp_path.clear();
    } catch (...) {
        if (owned_fd >= 0)
            ::close(owned_fd);
        if (!tmp_path.empty())
            ::unlink(tmp_path.c_str());
        throw;
    }
}

}  // namespace

std::string resolve_vars(const std::string& s, const std::string& root)
{
    std::string result = s;
    const std::string pattern = "${PROJECT_ROOT}";
    size_t pos = 0;
    while ((pos = result.find(pattern, pos)) != std::string::npos) {
        result.replace(pos, pattern.length(), root);
        pos += root.length();
    }
    const size_t open = result.find("${");
    if (open != std::string::npos) {
        const size_t close = result.find('}', open + 2);
        const std::string token = (close == std::string::npos)
                                      ? result.substr(open)
                                      : result.substr(open, close - open + 1);
        throw std::runtime_error("unresolved variable " + token + " in '" + s +
                                 "' (only ${PROJECT_ROOT} is supported)");
    }
    return result;
}

Config parse_config(const std::string& config_path, const std::string& root,
                    const std::string& out_path)
{
    std::ifstream ifs(config_path);
    if (!ifs.is_open())
        throw std::runtime_error("cannot open config: " + config_path);
    json doc = json::parse(ifs);

    if (!doc.is_object())
        throw std::runtime_error("config root must be an object");
    fail_unknown_keys("config root", doc, {"files"});

    if (!doc.contains("files") || !doc["files"].is_array())
        throw std::runtime_error("config must have a 'files' array");

    Config cfg;
    cfg.out_path = out_path;

    for (const auto& entry : doc["files"]) {
        if (!entry.is_object())
            throw std::runtime_error("file entry must be an object");
        fail_unknown_keys("file entry", entry,
                          {"dest_path", "src", "permission", "uid", "gid"});

        if (!entry.contains("dest_path") || !entry["dest_path"].is_string())
            throw std::runtime_error("file entry missing string 'dest_path'");
        if (!entry.contains("src") || !entry["src"].is_string())
            throw std::runtime_error("file entry missing string 'src'");

        FileSource f;
        f.dest_path = entry["dest_path"].get<std::string>();
        // Validate path syntax eagerly; duplicate/conflict checks happen while
        // constructing the tree in build_image().
        (void)split_dest_path(f.dest_path);

        const std::string raw_src = entry["src"].get<std::string>();
        if (raw_src.find('\0') != std::string::npos)
            throw std::runtime_error("src must not contain NUL bytes");
        f.src = resolve_vars(raw_src, root);
        if (f.src.find('\0') != std::string::npos || !fs::path(f.src).is_absolute())
            throw std::runtime_error("src must resolve to an absolute path: '" +
                                     f.src + "'");

        f.permission = parse_permission(entry);
        f.uid        = parse_id_field(entry, "uid");
        f.gid        = parse_id_field(entry, "gid");

        cfg.files.push_back(std::move(f));
    }

    return cfg;
}

std::vector<uint8_t> build_image(const Config& cfg)
{
    // --- Build the directory tree deterministically from files[] order ---
    std::vector<Node> nodes;
    nodes.reserve(cfg.files.size() + 1);

    Node root;
    root.type = NodeType::Dir;
    root.name.clear();
    root.mode = S_IFDIR | 0755u;
    root.uid  = 0;
    root.gid  = 0;
    nodes.push_back(std::move(root));

    for (const auto& f : cfg.files) {
        const std::vector<std::string> segments = split_dest_path(f.dest_path);

        size_t parent = 0;
        for (size_t i = 0; i < segments.size() - 1; ++i) {
            const std::string& seg = segments[i];
            const auto it = nodes[parent].lookup.find(seg);
            if (it == nodes[parent].lookup.end()) {
                Node dir;
                dir.type = NodeType::Dir;
                dir.name = seg;
                dir.mode = S_IFDIR | 0755u;
                dir.uid  = 0;
                dir.gid  = 0;
                const size_t idx = nodes.size();
                nodes.push_back(std::move(dir));
                nodes[parent].children.push_back(idx);
                nodes[parent].lookup.emplace(seg, idx);
                parent = idx;
            } else {
                const size_t child = it->second;
                if (nodes[child].type != NodeType::Dir)
                    throw std::runtime_error(
                        "dest_path conflicts with existing regular file: '" +
                        f.dest_path + "'");
                parent = child;
            }
        }

        const std::string& leaf = segments.back();
        if (nodes[parent].lookup.find(leaf) != nodes[parent].lookup.end())
            throw std::runtime_error("duplicate or conflicting dest_path: '" +
                                     f.dest_path + "'");

        Node file;
        file.type = NodeType::File;
        file.name = leaf;
        file.mode = S_IFREG | f.permission;
        file.uid  = f.uid;
        file.gid  = f.gid;
        file.content = read_file(f.src);
        const size_t idx = nodes.size();
        nodes.push_back(std::move(file));
        nodes[parent].children.push_back(idx);
        nodes[parent].lookup.emplace(leaf, idx);
    }

    // --- Layout: header, inode table, dentry table, names, data ---
    const uint64_t inode_count  = static_cast<uint64_t>(nodes.size());
    const uint64_t dentry_count = inode_count - 1;

    const uint64_t inode_table_off  = HEADER_BYTES;
    const uint64_t inode_table_size = checked_mul(inode_count, INODE_BYTES);
    const uint64_t dentry_table_off =
        align_up(checked_add(inode_table_off, inode_table_size), SEG_ALIGN);
    const uint64_t dentry_table_size =
        checked_mul(dentry_count, DENTRY_BYTES);
    const uint64_t name_seg_off =
        align_up(checked_add(dentry_table_off, dentry_table_size), SEG_ALIGN);

    // Group dentries by directory, directories in inode-index order and each
    // directory's children in creation order. Names are emitted in that exact
    // dentry order.
    std::vector<initramfs_dentry_v1> dentry_entries;
    dentry_entries.reserve(static_cast<size_t>(dentry_count));
    std::vector<uint8_t> name_buf;

    for (size_t dir_idx = 0; dir_idx < nodes.size(); ++dir_idx) {
        if (nodes[dir_idx].type != NodeType::Dir)
            continue;
        nodes[dir_idx].child_first = static_cast<uint64_t>(dentry_entries.size());
        nodes[dir_idx].child_count =
            static_cast<uint64_t>(nodes[dir_idx].children.size());

        for (const size_t child_idx : nodes[dir_idx].children) {
            const uint64_t rel_name_off = static_cast<uint64_t>(name_buf.size());
            const std::string& name = nodes[child_idx].name;
            name_buf.insert(name_buf.end(), name.begin(), name.end());
            name_buf.push_back(0u);

            initramfs_dentry_v1 d{};
            d.name_off    = checked_add(name_seg_off, rel_name_off);
            d.inode_index = static_cast<uint64_t>(child_idx);
            dentry_entries.push_back(d);
        }
    }
    if (static_cast<uint64_t>(dentry_entries.size()) != dentry_count)
        throw std::runtime_error("internal error: dentry count mismatch");

    const uint64_t name_seg_size = static_cast<uint64_t>(name_buf.size());
    const uint64_t data_seg_off =
        align_up(checked_add(name_seg_off, name_seg_size), SEG_ALIGN);

    // Data segment: regular files in inode-index order (i.e. files[] order).
    uint64_t data_rel = 0;
    for (size_t i = 0; i < nodes.size(); ++i) {
        if (nodes[i].type != NodeType::File)
            continue;
        nodes[i].data_off = checked_add(data_seg_off, data_rel);
        data_rel = checked_add(data_rel,
                               static_cast<uint64_t>(nodes[i].content.size()));
    }
    const uint64_t data_seg_size = data_rel;
    const uint64_t image_size =
        checked_add(data_seg_off, data_seg_size);

    std::vector<initramfs_inode_v1> inode_entries;
    inode_entries.reserve(nodes.size());
    for (const auto& n : nodes) {
        initramfs_inode_v1 ie{};
        ie.mode        = n.mode;
        ie.uid         = n.uid;
        ie.gid         = n.gid;
        ie.reserved    = 0;
        if (n.type == NodeType::Dir) {
            ie.size        = 0;
            ie.data_off    = 0;
            ie.child_first = n.child_first;
            ie.child_count = n.child_count;
        } else {
            ie.size        = static_cast<uint64_t>(n.content.size());
            ie.data_off    = n.data_off;
            ie.child_first = 0;
            ie.child_count = 0;
        }
        inode_entries.push_back(ie);
    }

    // --- Serialize canonical layout (all padding byte slots stay zero) ---
    std::vector<uint8_t> img(static_cast<size_t>(image_size), 0u);

    initramfs_header_v1 hdr{};
    hdr.magic             = MAGIC;
    hdr.version           = VERSION;
    hdr.flags             = 0;
    hdr.header_bytes      = HEADER_BYTES;
    hdr.image_size        = image_size;
    hdr.checksum          = 0;  // zeroed while hashing
    hdr.inode_count       = inode_count;
    hdr.inode_table_off   = inode_table_off;
    hdr.inode_table_size  = inode_table_size;
    hdr.dentry_count      = dentry_count;
    hdr.dentry_table_off  = dentry_table_off;
    hdr.dentry_table_size = dentry_table_size;
    hdr.name_seg_off      = name_seg_off;
    hdr.name_seg_size     = name_seg_size;
    hdr.data_seg_off      = data_seg_off;
    hdr.data_seg_size     = data_seg_size;

    std::memcpy(img.data() + 0, &hdr, sizeof(hdr));
    if (inode_table_size != 0)
        std::memcpy(img.data() + inode_table_off, inode_entries.data(),
                    static_cast<size_t>(inode_table_size));
    if (dentry_table_size != 0)
        std::memcpy(img.data() + dentry_table_off, dentry_entries.data(),
                    static_cast<size_t>(dentry_table_size));
    if (name_seg_size != 0)
        std::memcpy(img.data() + name_seg_off, name_buf.data(),
                    static_cast<size_t>(name_seg_size));

    uint64_t file_data_rel = 0;
    for (const auto& n : nodes) {
        if (n.type != NodeType::File)
            continue;
        if (!n.content.empty()) {
            std::memcpy(img.data() + data_seg_off + file_data_rel,
                        n.content.data(), n.content.size());
        }
        file_data_rel += n.content.size();
    }

    // --- FNV-1a 64 checksum over [0, image_size), checksum field zeroed ---
    const uint64_t checksum = fnv1a64(img.data(), img.size());
    put_le64(img, offsetof(initramfs_header_v1, checksum), checksum);

    return img;
}

std::string build_initramfs(const Config& cfg)
{
    const std::vector<uint8_t> img = build_image(cfg);
    write_atomic(cfg.out_path, img);
    std::cout << "  [write] " << cfg.out_path << " (" << img.size()
              << " bytes)" << std::endl;
    return cfg.out_path;
}

}  // namespace initramfs_builder_v2
