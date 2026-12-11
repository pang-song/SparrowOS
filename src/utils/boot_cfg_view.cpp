// ════════════════════════════════════════════════════════════════
// boot_cfg_view.cpp — 去中心化旋钮访问的共享助手实现
//
// 契约见 src/include/boot/boot_cfg_view.h 与 Docs/boot_cfg_decentralize_draft.md。
// 纪律：
//   · 零平台依赖：只用 blob_praser 的只读查询 + 函数参数，无堆 / 异常 / 输出；
//   · 只读：吃 const blob_praser*，不改 blob、无全局状态；
//   · 失败一律返回 false 且不写 *out —— 默认值永远由消费点自己兜。
// ════════════════════════════════════════════════════════════════
#include "boot/boot_cfg_view.h"

namespace {

char ascii_up(char c)
{
    return (c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c;
}

}  // namespace

bool knob_bool(const blob_praser* cfg, const char* key, bool* out)
{
    if (cfg == nullptr || key == nullptr || out == nullptr) return false;

    const char* v = nullptr;
    uint32_t n = 0;
    if (!cfg->find(key, &v, &n)) return false;
    if (n != 1) return false;             // 只认单个字符 "0" / "1"
    if (v[0] == '0') { *out = false; return true; }
    if (v[0] == '1') { *out = true;  return true; }
    return false;
}

bool knob_int(const blob_praser* cfg, const char* key, int lo, int hi, int* out)
{
    if (cfg == nullptr || key == nullptr || out == nullptr) return false;
    if (lo > hi) return false;

    int x = 0;
    if (!blob_praser::get_int(*cfg, key, &x)) return false;
    if (x < lo || x > hi) return false;   // 越界 = 非法，保持消费点默认
    *out = x;
    return true;
}

bool knob_token(const blob_praser* cfg, const char* key,
                const char* const* allowed, uint32_t n, uint32_t* out)
{
    if (cfg == nullptr || key == nullptr || allowed == nullptr ||
        out == nullptr)
        return false;

    const char* v = nullptr;
    uint32_t vlen = 0;
    if (!cfg->find(key, &v, &vlen)) return false;

    for (uint32_t i = 0; i < n; ++i) {
        const char* const lit = allowed[i];
        if (lit == nullptr) continue;

        // 有界、ASCII 大小写不敏感比较：value 折叠成大写后与字面量逐字节比。
        // 字面量约定全大写；长度必须完全相等（输入更长 / 更短都不算命中）。
        uint32_t j = 0;
        for (; j < vlen; ++j) {
            if (lit[j] == '\0') break;             // 字面量更短
            if (ascii_up(v[j]) != lit[j]) break;
        }
        if (j == vlen && lit[j] == '\0') { *out = i; return true; }
    }
    return false;
}

bool knob_text(const blob_praser* cfg, const char* key, char* dst, uint32_t cap)
{
    if (cfg == nullptr || key == nullptr || dst == nullptr || cap == 0)
        return false;

    const char* v = nullptr;
    uint32_t n = 0;
    if (!cfg->find(key, &v, &n)) return false;
    if (n >= cap) return false;          // 放不下（含 NUL）—— 不截断
    for (uint32_t i = 0; i < n; ++i) dst[i] = v[i];
    dst[n] = '\0';
    return true;
}
