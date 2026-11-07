/**
 * rfs_trimmed_handles.cpp — 1024 槽句柄表（generation + slot）。
 *
 * 无锁、无堆（表是模块静态 BSS）；唯一使用者是 kshell 线程。
 * 槽复用由 handle_alloc 递增 generation，旧 u64 因而永远对不上新槽。
 */
#include "rfs_trimmed_handles.h"

namespace rfs_trimmed {

namespace {

constinit handle_slot g_handles[kHandleSlotCount];

void copy_str(char* dst, uint32_t cap, const char* src)
{
    if (dst == nullptr || cap == 0) return;
    uint32_t n = 0;
    if (src != nullptr) {
        while (src[n] != '\0' && n + 1 < cap) {
            dst[n] = src[n];
            ++n;
        }
    }
    dst[n] = '\0';
}

void clear_slot(handle_slot* s)
{
    s->in_use = false;
    s->vol = 0;
    s->hold = hold_owner::none;
    s->file = living_file_t{};
    s->path[0] = '\0';
    /* generation 保留：槽复用时继续 +1。 */
}

} // namespace

handle_state handle_lookup(uint64_t h, handle_slot** out)
{
    if (out != nullptr) *out = nullptr;
    if (h == 0) return handle_state::bad;
    // 编码只有 10 位槽 + 32 位代次 = 42 位；更高位是别名，不能悄悄折回
    // 到某个在用槽（否则 0x40000000405 会命中 slot=5/gen=1）。
    if ((h >> 42) != 0) return handle_state::bad;

    const uint32_t index = (uint32_t)(h & kHandleSlotMask);
    const uint32_t gen   = (uint32_t)(h >> 10);
    if (gen == 0) return handle_state::bad;   // 0 代从未分配

    handle_slot* s = &g_handles[index];
    if (!s->in_use || s->generation != gen) return handle_state::stale;
    if (out != nullptr) *out = s;
    return handle_state::ok;
}

bool handle_find_free_slot(uint32_t* out_index)
{
    if (out_index == nullptr) return false;
    for (uint32_t i = 0; i < kHandleSlotCount; ++i) {
        if (!g_handles[i].in_use) {
            *out_index = i;
            return true;
        }
    }
    return false;
}

handle_state handle_alloc(uint32_t slot_index, uint32_t vol,
                          living_file_t file, const char* path,
                          uint64_t* out_handle)
{
    if (slot_index >= kHandleSlotCount || out_handle == nullptr) {
        return handle_state::bad;
    }
    handle_slot* s = &g_handles[slot_index];
    if (s->in_use) return handle_state::stale;

    s->generation = (s->generation == 0) ? 1u : (s->generation + 1u);
    // 代次回绕到 0 会让 handle 退化成 slot 号（0..1023），永远被判 bad；
    // 直接跳过 0，保持“0 代从未分配”的不变量。
    if (s->generation == 0) s->generation = 1u;
    s->in_use = true;
    s->vol = (uint8_t)(vol & 0xFFu);
    s->hold = hold_owner::none;
    s->file = file;
    copy_str(s->path, sizeof(s->path), path);

    *out_handle = handle_number(slot_index, s->generation);
    return handle_state::ok;
}

void handle_free(uint64_t h)
{
    handle_slot* s = nullptr;
    if (handle_lookup(h, &s) != handle_state::ok) return;
    clear_slot(s);
}

handle_state handle_hold(uint64_t h, hold_owner who)
{
    if (who == hold_owner::none) return handle_state::bad;
    handle_slot* s = nullptr;
    const handle_state st = handle_lookup(h, &s);
    if (st != handle_state::ok) return st;
    if (s->hold == who) return handle_state::ok;          // 幂等
    if (s->hold != hold_owner::none) return handle_state::held;
    s->hold = who;
    return handle_state::ok;
}

handle_state handle_release(uint64_t h, hold_owner who)
{
    if (who == hold_owner::none) return handle_state::bad;
    handle_slot* s = nullptr;
    const handle_state st = handle_lookup(h, &s);
    if (st != handle_state::ok) return st;
    if (s->hold == hold_owner::none) return handle_state::ok;  // 幂等
    if (s->hold != who) return handle_state::held;
    s->hold = hold_owner::none;
    return handle_state::ok;
}

hold_owner handle_hold_owner(const handle_slot* s)
{
    return (s == nullptr) ? hold_owner::none : s->hold;
}

uint32_t handle_count_for_vol(uint32_t vol)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < kHandleSlotCount; ++i) {
        const handle_slot& s = g_handles[i];
        if (s.in_use && s.vol == (uint8_t)vol) ++n;
    }
    return n;
}

uint32_t handle_total()
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < kHandleSlotCount; ++i) {
        if (g_handles[i].in_use) ++n;
    }
    return n;
}

uint32_t handles_close_vol(uint32_t vol, uint32_t* closed, uint32_t* failed)
{
    uint32_t ok_n = 0;
    uint32_t fail_n = 0;
    uint32_t total = 0;

    for (uint32_t i = 0; i < kHandleSlotCount; ++i) {
        handle_slot* s = &g_handles[i];
        if (!s->in_use || s->vol != (uint8_t)vol) continue;
        ++total;

        /* 被外部钉住的句柄不归 umount --force 处理（v2.2 D13）。正常情况下
         * 卷租约已经先一步挡住 umount；这里只是双保险，并如实计入 failed。 */
        if (s->hold != hold_owner::none) {
            ++fail_n;
            continue;
        }

        /* entity.close 是正常提交点；失败时 entity 析构仍会兜底提交，
         * force 语义下不允许因为单条失败卡住卸载。 */
        int rc = -1;
        if (s->file.fs != nullptr) rc = s->file.fs->close(s->file);
        if (rc == 0) ++ok_n; else ++fail_n;

        clear_slot(s);
    }

    if (closed != nullptr) *closed = ok_n;
    if (failed != nullptr) *failed = fail_n;
    return total;
}

const handle_slot* handle_slot_at(uint32_t index)
{
    if (index >= kHandleSlotCount) return nullptr;
    return &g_handles[index];
}

} // namespace rfs_trimmed
