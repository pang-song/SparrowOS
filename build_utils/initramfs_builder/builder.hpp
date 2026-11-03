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

Config parse_config(const std::string& config_path);
std::string build_initramfs(const Config& cfg);
std::string resolve_vars(const std::string& s,
                         const std::map<std::string, std::string>& vars);
