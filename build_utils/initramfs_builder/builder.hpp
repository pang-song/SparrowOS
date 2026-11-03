#pragma once
#include <string>
#include <vector>
#include <map>
#include <cstdint>
#include <initramfs/fs_format.h>

// Reuse kernel's fs_format.h definitions.
// 配置文件的语法 / 规范化规则见 Docs/text_config_syntax_draft.md；
// 构建器只做"解析 → 按键字节序排序 → 重写"，不认识任何具体键名
// （键名 / 类型 / 归属全部归消费端的 boot/boot_cfg.h 管）。

struct FileSource {
    std::string dest_path;
    std::string src_base;
    std::string src_relative;
    bool        canonical = false;   // "canonical": "keyvalue" → 收紧成打包形态
};

struct Config {
    std::vector<FileSource> files;
    std::string out_base;
    std::string out_relative;
};

/**
 * BuildOverrides — 命令行覆盖（全部可空 = 经典行为）。
 *
 * 存在理由：AI/CI 管线要临时换 config、换某个文件的源（如 boot.cfg 变体）、
 * 换输出位置，但不该去改入库的 initramfs_config.json —— 改 JSON 会让工作区
 * 变脏、让"打包内容"出现两个真相源（config 一份、镜像一份）。
 *
 * 语义（与 Docs/initramfs/initramfs_mkconfig.md 的 CLI 一节一致）：
 *   · vars  —— 覆盖/新增 config 里的 variables（如 PROJECT_ROOT）；
 *   · root  —— 等价 vars["PROJECT_ROOT"]，两者同给时 root 优先；
 *   · out   —— 覆盖 out_put_path（最终镜像路径，相对 cwd）；
 *   · files —— dest_path → 源文件路径；只替换已有条目，找不到 dest 就报错
 *              （防手滑写成"以为换了其实没换"）。
 * 未给任何覆盖时，parse_config 的行为与加 CLI 之前逐字节一致。
 */
struct BuildOverrides {
    std::map<std::string, std::string> vars;
    std::string                        root;
    std::string                        out;
    std::map<std::string, std::string> files;
};

Config parse_config(const std::string& config_path,
                    const BuildOverrides& overrides = {});
std::string build_initramfs(const Config& cfg);

/**
 * 展开 ${VAR}；展开后仍残留 ${...} 一律抛异常。
 * 静默留字面量会表现成"找不到文件"，排查成本远高于当场中断。
 */
std::string resolve_vars(const std::string& s,
                         const std::map<std::string, std::string>& vars);
