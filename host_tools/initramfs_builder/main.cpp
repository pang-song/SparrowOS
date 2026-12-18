#include "builder.hpp"

#include <cstdio>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>

namespace fs = std::filesystem;

static void usage(const char* prog)
{
    std::fprintf(stderr,
        "Usage: %s --config <abs config.json> --root <abs PROJECT_ROOT>\n"
        "          --out <abs output image>\n"
        "\n"
        "Build an initramfs image (format v2 / header.version == 1) from a\n"
        "JSON configuration file.\n"
        "See Docs/fs/initramfs_format/ for format and config contracts.\n"
        "\n"
        "  --config PATH   必填，绝对路径；JSON 配置文件\n"
        "  --root DIR      必填，绝对路径；展开 src 里的 ${PROJECT_ROOT}\n"
        "  --out PATH      必填，绝对路径；最终镜像原子写到这里\n"
        "  -h, --help      本帮助\n"
        "\n"
        "没有位置参数、没有缺省值；少一个必填项直接报错。\n",
        prog);
}

static std::string require_abs(const std::string& what, const std::string& p)
{
    if (p.empty())
        throw std::runtime_error(what + " is required");
    if (!fs::path(p).is_absolute())
        throw std::runtime_error(what + " must be an absolute path, got '" + p +
                                 "'");
    return p;
}

int main(int argc, char** argv)
{
    std::string config;
    std::string root;
    std::string out;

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
            } else if (name == "--config") {
                config = value("--config");
            } else if (name == "--root") {
                root = value("--root");
            } else if (name == "--out") {
                out = value("--out");
            } else {
                throw std::runtime_error("unknown option '" + arg + "'");
            }
        }

        require_abs("--config", config);
        require_abs("--root", root);
        require_abs("--out", out);

        std::cout << "[initramfs-builder-v2] config: " << config << std::endl;
        std::cout << "[initramfs-builder-v2] root:   " << root << std::endl;
        std::cout << "[initramfs-builder-v2] out:    " << out << std::endl;

        auto cfg = initramfs_builder_v2::parse_config(config, root, out);
        std::cout << "[initramfs-builder-v2] building " << cfg.files.size()
                  << " file(s), " << cfg.dirs.size() << " dir tree(s)..."
                  << std::endl;
        auto written = initramfs_builder_v2::build_initramfs(cfg);
        std::cout << "[initramfs-builder-v2] done -> " << written << std::endl;
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "[initramfs-builder-v2] error: " << e.what() << std::endl;
        std::cerr << "（--help 查看用法）" << std::endl;
        return 1;
    }
}
