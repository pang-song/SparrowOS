#include "builder.hpp"

#include <nlohmann/json.hpp>
#include <fstream>
#include <iostream>
#include <sstream>
#include <cstring>
#include <filesystem>
#include <algorithm>
#include <util/text_cfg.h>

using json = nlohmann::json;
namespace fs = std::filesystem;


Config parse_config(const std::string& config_path,
                    const BuildOverrides& overrides) {
    std::ifstream ifs(config_path);
    if (!ifs.is_open())
        throw std::runtime_error("cannot open config: " + config_path);
    auto root = json::parse(ifs);

    // --- Variables ---
    std::map<std::string, std::string> vars;
    if (root.contains("variables") && root["variables"].is_object()) {
        for (auto& [k, v] : root["variables"].items())
            vars[k] = v.get<std::string>();
    }

    // 命令行覆盖优先于 JSON 里的同名项；--root 是 --var PROJECT_ROOT 的糖，
    // 两个都给时以 --root 为准（避免"两个开关打架时不吭声"）。
    for (const auto& [k, v] : overrides.vars) vars[k] = v;
    if (!overrides.root.empty()) vars["PROJECT_ROOT"] = overrides.root;

    // PROJECT_ROOT 缺省 = config 文件所在目录（即源码根）。
    // 显式声明（variables.PROJECT_ROOT / --root / --var）仍然优先。
    // 缺省化动机：worktree 开发。绝对路径写死在入库的 config 里，
    // 每个 worktree 都得本地改（永 dirty），且忘了改就会打包/输出
    // 到别的树的目录（跨树污染 kernel.elf/initramfs.img）。
    if (vars.find("PROJECT_ROOT") == vars.end())
        vars["PROJECT_ROOT"] =
            fs::absolute(fs::path(config_path)).parent_path().string();

    // --- Files ---
    Config cfg;
    if (!root.contains("files") || !root["files"].is_array())
        throw std::runtime_error("config must have a 'files' array");

    for (const auto& entry : root["files"]) {
        FileSource fsrc;
        if (!entry.contains("dest_path"))
            throw std::runtime_error("file entry missing 'dest_path'");
        if (!entry.contains("src_relative_path"))
            throw std::runtime_error("file entry missing 'src_relative_path'");

        fsrc.dest_path    = resolve_vars(entry["dest_path"].get<std::string>(), vars);
        fsrc.src_relative = resolve_vars(entry["src_relative_path"].get<std::string>(), vars);
        fsrc.src_base     = entry.contains("src_base")
            ? resolve_vars(entry["src_base"].get<std::string>(), vars) : "";
        if (entry.contains("canonical")) {
            const std::string mode = entry["canonical"].get<std::string>();
            if (mode != "keyvalue")
                throw std::runtime_error("file '" + fsrc.dest_path +
                                         "': unknown canonical mode '" + mode + "'");
            fsrc.canonical = true;
        }
        cfg.files.push_back(std::move(fsrc));
    }

    // --- --file DEST=SRC：只替换已有条目 ---
    // 找不到 dest 就报错：这是"想换 boot.cfg 结果打错了 dest"的唯一可见点。
    for (const auto& [dest, src] : overrides.files) {
        bool hit = false;
        for (auto& f : cfg.files) {
            if (f.dest_path != dest) continue;
            f.src_base     = "";   // CLI 给的是路径本身（相对 cwd 或绝对）
            f.src_relative = resolve_vars(src, vars);
            hit = true;
        }
        if (!hit)
            throw std::runtime_error("--file: no file entry with dest_path '" +
                                     dest + "' in config");
    }

    // --- Output path ---
    if (!overrides.out.empty()) {
        // CLI 给的就是最终镜像路径，不再经过 out_put_path 的 src_base。
        cfg.out_base     = "";
        cfg.out_relative = resolve_vars(overrides.out, vars);
        return cfg;
    }

    if (!root.contains("out_put_path") || !root["out_put_path"].is_object())
        throw std::runtime_error("config must have an 'out_put_path' object");

    const auto& out = root["out_put_path"];
    cfg.out_relative = resolve_vars(out["src_relative_path"].get<std::string>(), vars);
    cfg.out_base     = out.contains("src_base")
        ? resolve_vars(out["src_base"].get<std::string>(), vars) : "";

    return cfg;
}

std::string resolve_vars(const std::string& s,
                         const std::map<std::string, std::string>& vars) {
    std::string result = s;
    for (const auto& [key, val] : vars) {
        std::string pattern = "${" + key + "}";
        size_t pos = 0;
        while ((pos = result.find(pattern, pos)) != std::string::npos) {
            result.replace(pos, pattern.length(), val);
            pos += val.length();
        }
    }

    // 展开后仍残留 ${...} = 变量名拼错 / 该给的 --var 没给。
    // 静默留字面量会让它变成路径的一部分（"找不到文件"），当场报错更省事。
    const size_t open = result.find("${");
    if (open != std::string::npos) {
        const size_t close = result.find('}', open + 2);
        const std::string token = (close == std::string::npos)
            ? result.substr(open)
            : result.substr(open, close - open + 1);
        throw std::runtime_error("unresolved variable " + token +
                                 " in '" + s + "'");
    }
    return result;
}

static std::string resolve_path(const std::string& base,
                                const std::string& relative) {
    if (base.empty()) return relative;
    fs::path p(base);
    p /= relative;
    return p.lexically_normal().string();
}

static std::vector<uint8_t> read_file(const std::string& path) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs.is_open())
        throw std::runtime_error("cannot read source file: " + path);
    size_t size = ifs.tellg();
    ifs.seekg(0);
    std::vector<uint8_t> buf(size);
    ifs.read(reinterpret_cast<char*>(buf.data()), size);
    return buf;
}

static uint64_t pad_to(uint64_t offset, uint64_t alignment) {
    uint64_t rem = offset % alignment;
    return rem == 0 ? offset : offset + (alignment - rem);
}

// 把源形态收紧成打包形态：去注释、去空白、按键字节序升序、每行 key=value。
// 与运行期共用同一份解析器与排序口径（util/text_cfg），构建期不认识任何键名。
static std::vector<uint8_t> canonicalize_keyvalue(const std::string& dest,
                                                  const std::vector<uint8_t>& in) {
    text_cfg_view view{};
    const text_cfg_report rep = text_cfg_parse(
        reinterpret_cast<const char*>(in.data()), static_cast<uint32_t>(in.size()),
        &view, /*require_sorted=*/false);
    if (rep.status != text_cfg_status::ok && rep.status != text_cfg_status::empty) {
        std::string msg = "canonical " + dest + ": " +
                          text_cfg_status_name(rep.status);
        if (rep.line) msg += " at line " + std::to_string(rep.line);
        throw std::runtime_error(msg);
    }

    std::vector<uint16_t> order(view.count);
    for (uint16_t i = 0; i < view.count; ++i) order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&view](uint16_t a, uint16_t b) {
        const text_cfg_entry& ea = view.entries[a];
        const text_cfg_entry& eb = view.entries[b];
        return text_cfg_key_cmp(ea.key, ea.key_len, eb.key, eb.key_len) < 0;
    });

    std::vector<uint8_t> out;
    out.reserve(in.size());
    for (uint16_t i : order) {
        const text_cfg_entry& e = view.entries[i];
        out.insert(out.end(), e.key, e.key + e.key_len);
        out.push_back('=');
        out.insert(out.end(), e.val, e.val + e.val_len);
        out.push_back('\n');
    }

    std::cout << "  [canon] " << dest << " (" << view.count << " keys, "
              << in.size() << " -> " << out.size() << " bytes)" << std::endl;
    return out;
}

std::string build_initramfs(const Config& cfg) {
    // --- Phase 1: read source files ---
    struct Filedata {
        std::string dest_path;
        std::vector<uint8_t> content;
    };
    std::vector<Filedata> files;
    for (const auto& f : cfg.files) {
        std::string src = resolve_path(f.src_base, f.src_relative);
        std::cout << "  [read] " << src << "  ->  " << f.dest_path << std::endl;
        std::vector<uint8_t> content = read_file(src);
        if (f.canonical)
            content = canonicalize_keyvalue(f.dest_path, content);
        files.push_back({f.dest_path, std::move(content)});
    }

    // --- Phase 2: calculate offsets ---
    uint64_t header_sz   = sizeof(initramfs_header);
    uint64_t nfiles      = files.size();
    uint64_t meta_off    = header_sz;
    uint64_t entries_sz  = nfiles * sizeof(file_entry);

    std::vector<uint64_t> path_offs(nfiles);
    uint64_t cur = entries_sz;
    for (size_t i = 0; i < nfiles; i++) {
        path_offs[i] = cur;
        cur += files[i].dest_path.size() + 1;
    }

    uint64_t meta_sz        = cur;
    uint64_t meta_sz_padded = pad_to(meta_sz, 8);
    uint64_t data_off       = meta_off + meta_sz_padded;

    std::vector<uint64_t> data_offs(nfiles);
    uint64_t data_cur = 0;
    for (size_t i = 0; i < nfiles; i++) {
        data_offs[i] = data_cur;
        data_cur += files[i].content.size();
    }
    uint64_t data_sz = data_cur;

    // --- Phase 3: write output ---
    std::string out_path = resolve_path(cfg.out_base, cfg.out_relative);
    auto parent = fs::path(out_path).parent_path();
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

    for (size_t i = 0; i < nfiles; i++) {
        file_entry fe{};
        fe.file_size                    = files[i].content.size();
        fe.file_path_in_metadata_offset = path_offs[i];
        fe.file_in_dataseg_offset       = data_offs[i];
        ofs.write(reinterpret_cast<const char*>(&fe), sizeof(fe));
    }

    for (size_t i = 0; i < nfiles; i++) {
        ofs.write(files[i].dest_path.data(), files[i].dest_path.size());
        ofs.put('\0');
    }

    for (uint64_t i = meta_sz; i < meta_sz_padded; i++)
        ofs.put(0);

    for (size_t i = 0; i < nfiles; i++)
        ofs.write(reinterpret_cast<const char*>(files[i].content.data()),
                  files[i].content.size());

    ofs.close();
    std::cout << "  [write] " << out_path
              << " (" << (header_sz + meta_sz_padded + data_sz) << " bytes)"
              << std::endl;
    return out_path;
}
