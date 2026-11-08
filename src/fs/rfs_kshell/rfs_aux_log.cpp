/**
 * rfs_aux_log.cpp — kshell_log 卷上的辅助文本文件（open→append→close）
 *
 * 只做机制，不做命名策略。细节见 include/log/aux_text_log.h 与
 * Docs/r8169/interrupt_test_draft.md §10.3。
 */

#include "log/aux_text_log.h"

#include "rfs_log_backend.h"      // rfs_log::status()
#include "rfs_trimmed_state.h"    // volume_by_letter / volume_check_alive

namespace aux_text_log {

namespace {

struct paths {
    char letter = 0;
    char rel[96] = {};
    char full[kPathMax] = {};
};

void copy_str(char* dst, uint32_t cap, const char* src)
{
    if (dst == nullptr || cap == 0) return;
    uint32_t i = 0;
    if (src != nullptr) {
        for (; src[i] != '\0' && i + 1 < cap; ++i)
            dst[i] = src[i];
    }
    dst[i] = '\0';
}

uint32_t len_of(const char* s)
{
    uint32_t n = 0;
    while (s != nullptr && s[n] != '\0') ++n;
    return n;
}

/**
 * 组路径：`<X:><dir>/<stem>.txt`。
 * `dir` 来自 kshell_log 的 READY 快照（"/sparrowOS_logs" 或 "/"）。
 */
bool build_paths(const char* stem, paths* out, result* err)
{
    if (out == nullptr) return false;
    if (stem == nullptr || stem[0] == '\0') {
        if (err) err->code = result_code::bad_name;
        return false;
    }
    for (const char* q = stem; *q != '\0'; ++q) {
        if (*q == '/' || *q == ':') {
            if (err) err->code = result_code::bad_name;
            return false;
        }
    }

    const rfs_log::status_view& s = rfs_log::status();
    if (s.state != rfs_log::log_state::ready || s.letter == '\0') {
        if (err) err->code = result_code::not_ready;
        return false;
    }

    const uint32_t stem_len = len_of(stem);
    if (stem_len + 4u > 60u) {   // 留出 ".txt"，并保证 rel[96] 不溢
        if (err) err->code = result_code::bad_name;
        return false;
    }

    // rel = <dir>/<stem>.txt；dir 为 "/" 时避免 "//"。
    uint32_t n = 0;
    const char* dir = s.dir;
    if (dir == nullptr || dir[0] == '\0')
        dir = "/";

    for (uint32_t i = 0; dir[i] != '\0' && n + 1 < sizeof(out->rel); ++i)
        out->rel[n++] = dir[i];
    if (n == 0 || out->rel[n - 1] != '/') {
        if (n + 1 >= sizeof(out->rel)) {
            if (err) err->code = result_code::bad_name;
            return false;
        }
        out->rel[n++] = '/';
    }
    for (uint32_t i = 0; i < stem_len && n + 1 < sizeof(out->rel); ++i)
        out->rel[n++] = stem[i];
    static const char kExt[] = ".txt";
    for (uint32_t i = 0; i + 1 < sizeof(kExt) && n + 1 < sizeof(out->rel); ++i)
        out->rel[n++] = kExt[i];
    out->rel[n] = '\0';

    out->letter = s.letter;
    if (n + 3u >= kPathMax) {
        if (err) err->code = result_code::bad_name;
        return false;
    }
    out->full[0] = s.letter;
    out->full[1] = ':';
    for (uint32_t i = 0; i <= n; ++i)
        out->full[i + 2] = out->rel[i];
    return true;
}

}  // namespace

bool available(char* dir, uint32_t dir_cap, char* salt, uint32_t salt_cap)
{
    const rfs_log::status_view& s = rfs_log::status();
    if (s.state != rfs_log::log_state::ready || s.letter == '\0')
        return false;
    copy_str(dir, dir_cap, s.dir);
    copy_str(salt, salt_cap, s.salt);
    return true;
}

result compose_path(const char* stem, char* out, uint32_t cap)
{
    result r{};
    paths p{};
    if (!build_paths(stem, &p, &r))
        return r;
    copy_str(out, cap, p.full);
    r.code = result_code::ok;
    copy_str(r.path, sizeof(r.path), p.full);
    return r;
}

result append(const char* stem, const char* text, uint32_t len)
{
    result r{};
    if (text == nullptr || len == 0) {
        r.code = result_code::bad_name;
        copy_str(r.detail, sizeof(r.detail), "empty_text");
        return r;
    }

    paths p{};
    if (!build_paths(stem, &p, &r))
        return r;

    rfs_trimmed::volume_slot* vs = nullptr;
    if (!rfs_trimmed::volume_by_letter(p.letter, &vs) || vs == nullptr ||
        vs->state != rfs_trimmed::vol_state::mounted || vs->fs == nullptr) {
        r.code = result_code::not_ready;
        copy_str(r.detail, sizeof(r.detail), "volume_not_mounted");
        return r;
    }
    if (!rfs_trimmed::volume_check_alive(vs)) {
        r.code = result_code::not_ready;
        copy_str(r.detail, sizeof(r.detail), "dead_volume");
        return r;
    }

    living_file_t f = vs->fs->open(p.rel);
    if (f.err < 0) {
        r.code = result_code::open_failed;
        copy_str(r.detail, sizeof(r.detail), rfs_trimmed::rc_name(-f.err));
        return r;
    }

    const int64_t end = vs->fs->lseek(f, 0, ravenfs_entity_t::seek_end);
    if (end < 0) {
        vs->fs->close(f);
        r.code = result_code::write_failed;
        copy_str(r.detail, sizeof(r.detail), "lseek");
        return r;
    }

    const int64_t w = vs->fs->write(f, text, len);
    if (w < 0 || (uint64_t)w != len) {
        vs->fs->close(f);
        r.code = result_code::write_failed;
        copy_str(r.detail, sizeof(r.detail),
                 (w < 0) ? rfs_trimmed::rc_name(-(int)w) : "short_write");
        return r;
    }

    const int rc = vs->fs->close(f);      // close = inode 提交点
    if (rc < 0) {
        r.code = result_code::close_failed;
        copy_str(r.detail, sizeof(r.detail), rfs_trimmed::rc_name(rc));
        return r;
    }

    r.code = result_code::ok;
    copy_str(r.path, sizeof(r.path), p.full);
    return r;
}

}  // namespace aux_text_log
