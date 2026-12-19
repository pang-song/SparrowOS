// writable_map_hook_host_test.cpp — 0.2.2.5 S1 note_writable_map 公共出口宿主验收
//
// 覆盖：
//   1) ummu_chunk_map 以可写 PTE 映射成功时调用 content_host_ops::note_writable_map，
//      参数为 (host, 显式 host_off, chunk*, pages)；chunk 仍处于 pin 保护内；
//   2) 只读映射（prot.is_writeable==0）不调用回调；
//   3) 宿主未提供回调（旧 ops 初始化）时零行为变化、映射仍成功。
//
// AddressSpace::scan_clear_pte_dirty 依赖真实 4 级页表 + PHYACC，宿主侧不链接
// AddresSpace_lowhalf.cpp（核内编译由 build/kernel/kernel.elf 目标覆盖）。

#include "ummu/ummu.h"
#include "memory/AddresSpace.h"

#include <cstdio>
#include <cerrno>

extern AddressSpace* host_fake_as_ptr();
extern void host_fake_as_reset();

namespace {

int g_pass = 0;
int g_fail = 0;

void check(bool ok, const char* what)
{
    if (ok) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("##WRITABLE_MAP_HOOK_HOST_FAIL## %s\n", what);
    }
}

struct hook_rec {
    content_host_t* host = nullptr;
    uint64_t off = 0;
    chunk* c = nullptr;
    uint64_t pages = 0;
    int calls = 0;
    uint32_t pin_during_call = 0;
};
hook_rec* g_rec = nullptr;

void fake_note_writable_map(content_host_t* h, uint64_t off, chunk* c,
                            uint64_t pages)
{
    if (g_rec == nullptr) return;
    g_rec->host = h;
    g_rec->off = off;
    g_rec->c = c;
    g_rec->pages = pages;
    g_rec->pin_during_call = c != nullptr ? c->pin_count : 0;
    ++g_rec->calls;
}

int map_one(AddressSpace* as, content_host_t* host, chunk* c,
               uint64_t vbase, uint64_t host_off, bool writable)
{
    ummu_chunk_map_req req{};
    req.as        = as;
    req.host      = host;
    req.c         = c;
    req.vbase     = vbase;
    req.phys_base = chunk_phys_base(*c);
    req.npages    = 1;
    req.prot      = pgaccess{1, static_cast<uint8_t>(writable ? 1 : 0), 0, 0, 0, WB};
    req.host_off  = host_off;
    ummu_chunk_map_result mr{};
    return ummu_chunk_map(&req, &mr);
}

} // namespace

int main()
{
    check(ummu_init() == 0, "ummu_init");
    check(ummu_tree_registry_init(64) == 0, "tree_registry_init");
    ummu_anon_max_order_set(0);
    host_fake_as_reset();

    AddressSpace* as = host_fake_as_ptr();

    /* 宿主 A：带 note_writable_map 回调。 */
    content_host_t* host = nullptr;
    check(ummu_host_zero_create(8192, &host) == 0 && host != nullptr,
          "host_zero_create A");
    if (host == nullptr) {
        std::printf("##WRITABLE_MAP_HOOK_HOST_RESULT## pass=%d fail=%d\n",
                    g_pass, g_fail);
        return g_fail == 0 ? 0 : 1;
    }
    content_host_ops ops_copy = *host->ops;
    ops_copy.note_writable_map = fake_note_writable_map;
    host->ops = &ops_copy;

    /* 可写映射：回调收到 host/off/chunk/pages，且调用时 chunk 仍 pinned。 */
    hook_rec rec{};
    g_rec = &rec;
    chunk* c_w = nullptr;
    const int lw = host->ops->chunk_load_or_found(host, 4096, &c_w);
    check(c_w != nullptr && lw == 0, "load chunk off=4096");
    if (c_w != nullptr) {
        const int mk = map_one(as, host, c_w, 0x10000, 4096, true);
        check(mk == 0, "writable ummu_chunk_map succeeds");
        check(rec.calls == 1, "note_writable_map called once for writable map");
        check(rec.host == host, "callback host arg");
        check(rec.off == 4096, "callback explicit host_off arg");
        check(rec.c == c_w, "callback chunk arg");
        check(rec.pages == 1, "callback pages arg");
        check(rec.pin_during_call >= 1, "chunk pinned during callback");
    }

    /* 只读映射：不调用回调。 */
    int calls_before = rec.calls;
    chunk* c_r = nullptr;
    const int lr = host->ops->chunk_load_or_found(host, 0, &c_r);
    check(c_r != nullptr && lr == 0, "load chunk off=0");
    if (c_r != nullptr) {
        const int mk = map_one(as, host, c_r, 0x11000, 0, false);
        check(mk == 0, "read-only ummu_chunk_map succeeds");
        check(rec.calls == calls_before, "read-only map does not notify host");
    }
    g_rec = nullptr;

    /* 宿主 B：旧 ops（无 note_writable_map）零行为变化。 */
    content_host_t* host2 = nullptr;
    check(ummu_host_zero_create(4096, &host2) == 0 && host2 != nullptr,
          "host_zero_create B");
    if (host2 != nullptr) {
        check(host2->ops->note_writable_map == nullptr, "legacy ops has nullptr slot");
        chunk* c2 = nullptr;
        const int l2 = host2->ops->chunk_load_or_found(host2, 0, &c2);
        check(c2 != nullptr && l2 == 0, "load chunk host B");
        if (c2 != nullptr) {
            const int mk = map_one(as, host2, c2, 0x12000, 0, true);
            check(mk == 0, "legacy host writable map succeeds");
        }
        (void)ummu_host_put(host2);
    }

    (void)ummu_host_put(host);

    std::printf("##WRITABLE_MAP_HOOK_HOST_RESULT## pass=%d fail=%d\n",
                g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
