#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * shell/kshell_env.h — kshell 会话环境表（纯逻辑 + 会话全局入口）
 *
 * 需求来源：Docs/SparrowOS_user_call/kshell_archipelago_multiproc_draft.md
 *   §6.3（环境变量：initramfs 种子 + kshell 可读写会话环境表）与 §10 末尾
 *   设计方最新补充（2026-12-18）：
 *     · 种子文件路径 = /etc/environment，纯文本每行 KEY=VALUE，
 *       空行 / '#' 注释行忽略；
 *     · 表容量固定 256 条，每条 KEY=VALUE ≤ 256 B（含结尾 NUL）；
 *     · 表内按 key 的字典序（ASCII 无符号字节序）升序维护，
 *       因此 env 输出天然有序，查找可二分；
 *     · spawn（跳 3 run）侧 envp 上限仍为 ≤ 32 条：快照接口
 *       snapshot_envp / kshell_session_env_snapshot 在表计数 > 32 时返回
 *       too_many_for_spawn，不在这里裁剪表容量。
 *
 * 本头前半是宿主可测的纯逻辑（不依赖内核头/标准库）；后半声明会话全局
 * 实例的加载/快照入口，实现位于 src/kshell_v2/kshell_env_commands.cpp。
 *
 * 单会话线程前提：kshell_v2 只在 kshell_engine 单线程里跑命令，本表
 * 所有操作都发生在该线程上下文，故不加锁；快照返回的指针借用自表内
 * 静态存储，仅在本次创建调用期间有效，期间禁止再 CRUD（单线程自然满足）。
 * ──────────────────────────────────────────────────────────────────────── */

#include <stddef.h>
#include <stdint.h>

namespace kshell_env {

inline constexpr size_t MAX_ENTRIES     = 256;   // 表容量（条）
inline constexpr size_t MAX_ENTRY_BYTES = 256;   // 单条 KEY=VALUE 含 NUL 上限
inline constexpr size_t SPAWN_ENVP_MAX  = 32;    // run 时 envp 上限（§6.3/§10.3）

/* 纯 POD：全局实例放 BSS，零 C++ 构造/析构。entries[i] 为 NUL 结尾的
 * 完整 "KEY=VALUE" 原串；有效区 [0, count) 按 key 字典序升序。 */
struct env_table {
    char     entries[MAX_ENTRIES][MAX_ENTRY_BYTES];
    uint32_t count;
};

enum class op_result {
    ok = 0,
    invalid_format,       // 缺 '=' / key 为空 / 含非法字符
    too_long,             // 单条 > 255 字符（含 NUL 超过 256 B）
    full,                 // 表已满 256 条且 key 不存在
    not_found,            // unset/find 目标 key 不存在
    too_many_for_spawn,   // 快照时表条数 > 32（run envp 上限）
};

enum class seed_line_result {
    ignored = 0,          // 空行 / 空白行 / '#' 注释
    applied,              // 新增或覆盖成功
    rejected_invalid,     // 格式非法（缺 '=' / 空 key）
    rejected_too_long,    // 单条超长
    rejected_full,        // 表满且为新 key
};

/* 字节序比较（unsigned char）→ -1 / 0 / +1。 */
inline int byte_cmp(const char* a, size_t alen, const char* b, size_t blen)
{
    size_t i = 0;
    while (i < alen && i < blen) {
        const unsigned char ca = static_cast<unsigned char>(a[i]);
        const unsigned char cb = static_cast<unsigned char>(b[i]);
        if (ca != cb) return ca < cb ? -1 : 1;
        ++i;
    }
    if (alen == blen) return 0;
    return alen < blen ? -1 : 1;
}

/* 取表项 "KEY=VALUE" 的 key 长度（到第一个 '=' 为止）。 */
inline size_t entry_key_len(const char* entry)
{
    size_t i = 0;
    while (entry[i] != '\0' && entry[i] != '=') ++i;
    return i;
}

/* key 合法性：非空、不含 '='、长度使 "KEY=" 仍可容纳（key ≤ 254）。
 * 不含 NUL 由调用方保证（token/行缓冲）；这里只查字符。 */
inline bool valid_key(const char* key, size_t len)
{
    if (key == nullptr || len == 0) return false;
    if (len >= MAX_ENTRY_BYTES - 1) return false;   // 至少还要 '=' + NUL
    for (size_t i = 0; i < len; ++i) {
        if (key[i] == '=' || key[i] == '\0') return false;
    }
    return true;
}

inline void copy_bytes(char* dst, const char* src, size_t len)
{
    for (size_t i = 0; i < len; ++i) dst[i] = src[i];
}

/* 在有序表中找 key，返回下标；未找到返回 count（插入点也由 lower_bound 给出）。 */
inline uint32_t lower_bound_key(const env_table& t, const char* key, size_t klen)
{
    uint32_t lo = 0;
    uint32_t hi = t.count;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2;
        const char* e = t.entries[mid];
        const int c = byte_cmp(e, entry_key_len(e), key, klen);
        if (c < 0) lo = mid + 1;
        else       hi = mid;
    }
    return lo;
}

/* 精确查找 key；未找到返回 nullptr。 */
inline const char* find_entry(const env_table& t, const char* key, size_t klen)
{
    if (!valid_key(key, klen)) return nullptr;
    const uint32_t pos = lower_bound_key(t, key, klen);
    if (pos >= t.count) return nullptr;
    const char* e = t.entries[pos];
    if (byte_cmp(e, entry_key_len(e), key, klen) != 0) return nullptr;
    return e;
}

/* 写入/替换一条：line 必须形如 KEY=VALUE（第一个 '=' 前是非空 key；
 * 值可为空，后续 '=' 属于 value）。已存在 key → 原位替换（保持有序）；
 * 不存在 → 在 lower_bound 处插入并后移；满则拒绝。 */
inline op_result set_entry(env_table& t, const char* line, size_t len)
{
    if (line == nullptr || len == 0) return op_result::invalid_format;
    if (len >= MAX_ENTRY_BYTES) return op_result::too_long;

    size_t eq = 0;
    while (eq < len && line[eq] != '=') ++eq;
    if (eq == 0 || eq >= len) return op_result::invalid_format;

    for (size_t i = 0; i < len; ++i) {
        if (line[i] == '\0') return op_result::invalid_format;
    }
    if (!valid_key(line, eq)) return op_result::invalid_format;

    const uint32_t pos = lower_bound_key(t, line, eq);
    uint32_t dst = pos;
    if (pos < t.count) {
        const char* e = t.entries[pos];
        if (byte_cmp(e, entry_key_len(e), line, eq) == 0) {
            dst = pos;   // 同 key：原地替换
        } else {
            if (t.count >= MAX_ENTRIES) return op_result::full;
            for (uint32_t i = t.count; i > pos; --i) {
                copy_bytes(t.entries[i], t.entries[i - 1], MAX_ENTRY_BYTES);
            }
            ++t.count;
            dst = pos;
        }
    } else {
        if (t.count >= MAX_ENTRIES) return op_result::full;
        dst = t.count;
        ++t.count;
    }

    copy_bytes(t.entries[dst], line, len);
    t.entries[dst][len] = '\0';
    return op_result::ok;
}

/* 按精确 key 删除；后续条目前移保持有序。 */
inline op_result unset_entry(env_table& t, const char* key, size_t klen)
{
    if (key == nullptr || klen == 0) return op_result::invalid_format;
    if (!valid_key(key, klen)) return op_result::invalid_format;
    const uint32_t pos = lower_bound_key(t, key, klen);
    if (pos >= t.count) return op_result::not_found;
    const char* e = t.entries[pos];
    if (byte_cmp(e, entry_key_len(e), key, klen) != 0) return op_result::not_found;
    for (uint32_t i = pos + 1; i < t.count; ++i) {
        copy_bytes(t.entries[i - 1], t.entries[i], MAX_ENTRY_BYTES);
    }
    --t.count;
    for (size_t i = 0; i < MAX_ENTRY_BYTES; ++i) t.entries[t.count][i] = '\0';
    return op_result::ok;
}

/* 种子文件单行解析（\\n 已去除）：
 *   · 尾部 '\\r' 去掉（容忍 CRLF）；
 *   · 跳过行首空格/Tab 后为空或 '#' → ignored；
 *   · 其余按 set_entry 写入（重复 key 视为覆盖）。 */
inline seed_line_result parse_seed_line(env_table& t, const char* line, size_t len)
{
    if (line == nullptr) return seed_line_result::ignored;
    while (len > 0 && line[len - 1] == '\r') --len;
    size_t start = 0;
    while (start < len && (line[start] == ' ' || line[start] == '\t')) ++start;
    if (start >= len) return seed_line_result::ignored;
    if (line[start] == '#') return seed_line_result::ignored;

    const char* body = line + start;
    const size_t blen = len - start;
    if (blen >= MAX_ENTRY_BYTES) return seed_line_result::rejected_too_long;

    switch (set_entry(t, body, blen)) {
    case op_result::ok:             return seed_line_result::applied;
    case op_result::too_long:       return seed_line_result::rejected_too_long;
    case op_result::full:           return seed_line_result::rejected_full;
    case op_result::invalid_format:
    case op_result::not_found:
    case op_result::too_many_for_spawn:
    default:                        return seed_line_result::rejected_invalid;
    }
}

/* run（跳 3）用快照：pointee 指向会话表内静态字符串（借用），ptrs 本身
 * 是连续指针数组并以 nullptr 结尾；仅在本次创建调用期间有效（下次
 * setenv/unsetenv 可能移动/覆盖表项，调用方不得跨命令保存）。 */
struct envp_snapshot {
    const char* ptrs[SPAWN_ENVP_MAX + 1];
    size_t      count;
};

inline op_result snapshot_envp(const env_table& t, envp_snapshot* out)
{
    if (out == nullptr) return op_result::invalid_format;
    out->count = 0;
    for (size_t i = 0; i <= SPAWN_ENVP_MAX; ++i) out->ptrs[i] = nullptr;
    if (t.count > SPAWN_ENVP_MAX) return op_result::too_many_for_spawn;

    out->count = t.count;
    for (size_t i = 0; i < t.count; ++i) out->ptrs[i] = t.entries[i];
    out->ptrs[t.count] = nullptr;
    return op_result::ok;
}

/* ── 会话全局实例入口（实现在 src/kshell_v2/kshell_env_commands.cpp）── */

/* 只读借用当前会话表（单线程；不持锁）。 */
const env_table& kshell_session_env_table();

/* kshell 会话初始化阶段（initramfs 溶解、kshell_view 根可用之后）调用：
 * 清空表并经 VFS 读 /etc/environment 逐行建表；缺失/读失败/非法行只打
 * WARNING，不阻塞 kshell。 */
void kshell_session_env_load();

/* run 后端用的快照入口：成功 ok，>32 条返回 too_many_for_spawn。 */
op_result kshell_session_env_snapshot(envp_snapshot* out);

}  // namespace kshell_env
