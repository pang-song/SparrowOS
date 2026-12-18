#pragma once

#include <cstdint>
#include <string>
#include <vector>

// initramfs-builder-v2: produces image format v2 (header.version == 1).
//
// Configuration contract: Docs/fs/initramfs_format/builder_config_v2_draft.md
// Image format contract:  Docs/fs/initramfs_format/format_v2_draft.md

namespace initramfs_builder_v2 {

struct FileSource {
    std::string dest_path;
    std::string src;
    uint32_t permission = 0644u;  // low 12 bits, no file-type bits
    uint32_t uid        = 0u;
    uint32_t gid        = 0u;
};

// A dirs[] entry merges the whole source directory tree into dest_path.
// permission/uid/gid apply uniformly to every imported regular file and dir.
struct DirSource {
    std::string dest_path;
    std::string src;
    uint32_t permission = 0644u;
    uint32_t uid        = 0u;
    uint32_t gid        = 0u;
};

struct Config {
    std::vector<FileSource> files;
    std::vector<DirSource> dirs;
    std::string out_path;
};

Config parse_config(const std::string& config_path, const std::string& root,
                    const std::string& out_path);

// Expand ${PROJECT_ROOT}; reject any remaining ${...} token.
std::string resolve_vars(const std::string& s, const std::string& root);

// Build the complete v2 image in memory from an already parsed config.
// Performs tree construction, source file reads, layout and checksum.
std::vector<uint8_t> build_image(const Config& cfg);

// Build image and atomically publish it to cfg.out_path (temp file + rename).
std::string build_initramfs(const Config& cfg);

}  // namespace initramfs_builder_v2
