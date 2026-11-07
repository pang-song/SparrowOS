#include "builder.hpp"
#include <cstdio>
#include <iostream>
#include <stdexcept>
#include <string>

static void usage(const char* prog) {
    std::fprintf(stderr,
        "Usage: %s [<config.json>] [options]\n"
        "\n"
        "Build an initramfs image from a JSON configuration file.\n"
        "See Docs/initramfs/ for format details.\n"
        "\n"
        "  <config.json>      位置参数；省略时用 cwd 下的 initramfs_config.json\n"
        "                     （经典路径：实机实验/`make initramfs` 走的就是它）\n"
        "  --config PATH      同上，显式写法（与位置参数只能二选一）\n"
        "  --var KEY=VALUE    覆盖 config 的 variables，可重复\n"
        "  --root DIR         等价 --var PROJECT_ROOT=DIR；临时 config 副本\n"
        "                     放在别处时用它（两个都给时 --root 优先）\n"
        "  --file DEST=SRC    替换 dest_path 为 DEST 的那一项的源文件\n"
        "                     （如 --file /boot.cfg.blob=/tmp/boot.ci.blob），可重复；\n"
        "                     DEST 必须已存在，打错直接报错\n"
        "  --out PATH         覆盖 out_put_path：最终镜像写到 PATH（相对 cwd）\n"
        "  -h, --help         本帮助\n"
        "\n"
        "不带任何参数 = 与加 CLI 之前完全一致的行为。\n"
        "选项值也可写成 --opt=value。\n",
        prog);
}

int main(int argc, char** argv) {
    std::string config;
    bool have_config = false;
    BuildOverrides ov;

    try {
        auto need_value = [&](int& i, const std::string& opt) -> std::string {
            if (i + 1 >= argc)
                throw std::runtime_error(opt + " requires a value");
            return argv[++i];
        };

        for (int i = 1; i < argc; ++i) {
            const std::string arg = argv[i];

            // 拆 "--opt=value" 形态；其余原样当 name。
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
                if (have_config)
                    throw std::runtime_error("config given twice");
                config      = value("--config");
                have_config = true;
            } else if (name == "--var") {
                const std::string kv = value("--var");
                const auto eq = kv.find('=');
                if (eq == std::string::npos || eq == 0)
                    throw std::runtime_error("--var expects KEY=VALUE, got '" +
                                             kv + "'");
                ov.vars[kv.substr(0, eq)] = kv.substr(eq + 1);
            } else if (name == "--root") {
                ov.root = value("--root");
            } else if (name == "--file") {
                const std::string kv = value("--file");
                const auto eq = kv.find('=');
                if (eq == std::string::npos || eq == 0)
                    throw std::runtime_error("--file expects DEST=SRC, got '" +
                                             kv + "'");
                ov.files[kv.substr(0, eq)] = kv.substr(eq + 1);
            } else if (name == "--out") {
                ov.out = value("--out");
            } else if (!arg.empty() && arg[0] == '-') {
                throw std::runtime_error("unknown option '" + arg + "'");
            } else {
                if (have_config)
                    throw std::runtime_error("multiple config files given");
                config      = arg;
                have_config = true;
            }
        }

        // 经典路径：无参数 = cwd/initramfs_config.json，输出按 config 走。
        if (config.empty()) config = "initramfs_config.json";

        std::cout << "[initramfs-builder] config: " << config << std::endl;
        auto cfg = parse_config(config, ov);
        std::cout << "[initramfs-builder] building " << cfg.files.size()
                  << " file(s)..." << std::endl;
        auto out = build_initramfs(cfg);
        std::cout << "[initramfs-builder] done -> " << out << std::endl;
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "[initramfs-builder] error: " << e.what() << std::endl;
        std::cerr << "（--help 查看用法）" << std::endl;
        return 1;
    }
}
