#include "builder.hpp"

#include <nlohmann/json.hpp>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <vector>

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace {

void fail_unknown_keys(const std::string& where,
                                    const json& obj,
                                    const std::vector<std::string>& allowed)
{
    for (auto it = obj.begin(); it != obj.end(); ++it) {
        bool ok = false;
        for (const auto& k : allowed)
            if (it.key() == k) ok = true;
        if (!ok)
            throw std::runtime_error(where + ": unknown key '" + it.key() + "'");
    }
}

}  // namespace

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

    std::vector<std::string> seen_dest;
    for (const auto& entry : doc["files"]) {
        if (!entry.is_object())
            throw std::runtime_error("file entry must be an object");
        fail_unknown_keys("file entry", entry, {"dest_path", "src"});

        if (!entry.contains("dest_path") || !entry["dest_path"].is_string())
            throw std::runtime_error("file entry missing string 'dest_path'");
        if (!entry.contains("src") || !entry["src"].is_string())
            throw std::runtime_error("file entry missing string 'src'");

        FileSource f;
        f.dest_path = entry["dest_path"].get<std::string>();
        f.src       = resolve_vars(entry["src"].get<std::string>(), root);

        if (f.dest_path.size() < 2 || f.dest_path[0] != '/')
            throw std::runtime_error("dest_path must be an absolute in-image "
                                     "path: '" + f.dest_path + "'");
        if (f.dest_path.find("..") != std::string::npos)
            throw std::runtime_error("dest_path must not contain '..': '" +
                                     f.dest_path + "'");
        for (const auto& d : seen_dest)
            if (d == f.dest_path)
                throw std::runtime_error("duplicate dest_path: " + f.dest_path);
        seen_dest.push_back(f.dest_path);

        if (!fs::path(f.src).is_absolute())
            throw std::runtime_error("src must resolve to an absolute path: '" +
                                     f.src + "'");

        cfg.files.push_back(std::move(f));
    }

    return cfg;
}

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

static std::vector<uint8_t> read_file(const std::string& path)
{
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs.is_open())
        throw std::runtime_error("cannot read source file: " + path);
    const auto size = ifs.tellg();
    if (size < 0)
        throw std::runtime_error("cannot size source file: " + path);
    ifs.seekg(0);
    std::vector<uint8_t> buf(static_cast<size_t>(size));
    if (!buf.empty() &&
        !ifs.read(reinterpret_cast<char*>(buf.data()),
                  static_cast<std::streamsize>(buf.size())))
        throw std::runtime_error("cannot read source file: " + path);
    return buf;
}

static uint64_t pad_to(uint64_t offset, uint64_t alignment)
{
    const uint64_t rem = offset % alignment;
    return rem == 0 ? offset : offset + (alignment - rem);
}

std::string build_initramfs(const Config& cfg)
{
    // --- Phase 1: read source files ---
    struct Filedata {
        std::string dest_path;
        std::vector<uint8_t> content;
    };
    std::vector<Filedata> files;
    for (const auto& f : cfg.files) {
        std::cout << "  [read] " << f.src << "  ->  " << f.dest_path << std::endl;
        files.push_back({f.dest_path, read_file(f.src)});
    }

    // --- Phase 2: calculate offsets ---
    const uint64_t header_sz  = sizeof(initramfs_header);
    const uint64_t nfiles     = files.size();
    const uint64_t meta_off   = header_sz;
    const uint64_t entries_sz = nfiles * sizeof(file_entry);

    std::vector<uint64_t> path_offs(nfiles);
    uint64_t cur = entries_sz;
    for (size_t i = 0; i < nfiles; ++i) {
        path_offs[i] = cur;
        cur += files[i].dest_path.size() + 1;
    }

    const uint64_t meta_sz        = cur;
    const uint64_t meta_sz_padded = pad_to(meta_sz, 8);
    const uint64_t data_off       = meta_off + meta_sz_padded;

    std::vector<uint64_t> data_offs(nfiles);
    uint64_t data_cur = 0;
    for (size_t i = 0; i < nfiles; ++i) {
        data_offs[i] = data_cur;
        data_cur += files[i].content.size();
    }
    const uint64_t data_sz = data_cur;

    // --- Phase 3: write output ---
    const std::string& out_path = cfg.out_path;
    const auto parent = fs::path(out_path).parent_path();
    if (!parent.empty())
        fs::create_directories(parent);

    std::ofstream ofs(out_path, std::ios::binary);
    if (!ofs.is_open())
        throw std::runtime_error("cannot write output: " + out_path);

    initramfs_header hdr{};
    hdr.magic               = INITRAMFS_MAGIC;
    hdr.version             = 0;
    hdr.flags               = 0;
    hdr.file_entry_count    = nfiles;
    hdr.metadata_seg_offset = meta_off;
    hdr.metadata_seg_size   = meta_sz;
    hdr.data_seg_offset     = data_off;
    hdr.data_seg_size       = data_sz;
    ofs.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));

    for (size_t i = 0; i < nfiles; ++i) {
        file_entry fe{};
        fe.file_size                    = files[i].content.size();
        fe.file_path_in_metadata_offset = path_offs[i];
        fe.file_in_dataseg_offset       = data_offs[i];
        ofs.write(reinterpret_cast<const char*>(&fe), sizeof(fe));
    }

    for (size_t i = 0; i < nfiles; ++i) {
        ofs.write(files[i].dest_path.data(),
                  static_cast<std::streamsize>(files[i].dest_path.size()));
        ofs.put('\0');
    }

    for (uint64_t i = meta_sz; i < meta_sz_padded; ++i)
        ofs.put(0);

    for (size_t i = 0; i < nfiles; ++i)
        ofs.write(reinterpret_cast<const char*>(files[i].content.data()),
                  static_cast<std::streamsize>(files[i].content.size()));

    ofs.close();
    std::cout << "  [write] " << out_path
              << " (" << (header_sz + meta_sz_padded + data_sz) << " bytes)"
              << std::endl;
    return out_path;
}
