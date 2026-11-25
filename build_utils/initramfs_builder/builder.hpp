#pragma once
#include <string>
#include <vector>
#include <cstdint>
#include <initramfs/fs_format.h>

// Reuse kernel's fs_format.h definitions.
//
// 配置只描述“镜像内路径 → 源文件”的映射：
//   { "files": [ { "dest_path": "/kernel.elf",
//                  "src": "${PROJECT_ROOT}/build-gcc/kernel.elf" } ] }
//
// 构建器不认识任何具体键名；唯一会展开的变量是 ${PROJECT_ROOT}，
// 由命令行 --root 提供。输出路径不写在配置里，只认命令行 --out。

struct FileSource {
    std::string dest_path;
    std::string src;
};

struct Config {
    std::vector<FileSource> files;
    std::string out_path;
};

Config parse_config(const std::string& config_path, const std::string& root,
                    const std::string& out_path);
std::string build_initramfs(const Config& cfg);

/**
 * 展开 ${PROJECT_ROOT}；展开后仍残留 ${...} 一律抛异常。
 * 静默留字面量会表现成"找不到文件"，排查成本远高于当场中断。
 */
std::string resolve_vars(const std::string& s, const std::string& root);
