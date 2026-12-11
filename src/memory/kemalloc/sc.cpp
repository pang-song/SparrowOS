// size class 表生成与自检。
// 算法参考 jemalloc v5.3.1 src/sc.c（BSD-2-Clause），按本仓场景重写：
// 去掉 ptr_bits 相关的大类、只保留到 small_max，并用 status 代替 assert。

#include "memory/kemalloc/sc.h"

namespace kemalloc {
namespace sc {

namespace {

constexpr int LG_TINY_MIN = 3;
constexpr int LG_QUANTUM = 4;
constexpr int LG_PAGE = 12;
constexpr int LG_NGROUP = 2;
constexpr uint32_t PAGE_SIZE = 1u << LG_PAGE;

struct raw_class {
    uint32_t size;
    int lg_base;
    int lg_delta;
    int ndelta;
};

class_info g_info[KEMALLOC_MAX_CLASSES];
uint16_t g_lookup[KEMALLOC_SMALL_MAX_LIMIT + 1];
uint32_t g_class_count = 0;
bool g_ready = false;

uint32_t lg_ceil_u32(uint32_t v) {
    uint32_t r = 0;
    uint32_t x = v - 1;
    while (x != 0) {
        x >>= 1;
        ++r;
    }
    return r;
}

// 最小公倍数页数；独立于生成循环，供自检重算。
uint32_t slab_pages_recompute(uint32_t region_size) {
    uint32_t try_pages = 1;
    uint32_t try_bytes = PAGE_SIZE;
    // 上界：region_size / gcd 最多 region_size 页；实际 <= 8。
    while (try_bytes % region_size != 0) {
        ++try_pages;
        try_bytes += PAGE_SIZE;
    }
    return try_pages;
}

}  // namespace

status build(uint32_t small_max_bytes) {
    g_ready = false;
    if (small_max_bytes < (1u << LG_TINY_MIN) ||
        small_max_bytes > KEMALLOC_SMALL_MAX_LIMIT) {
        return status::invalid_config;
    }

    raw_class raw[KEMALLOC_MAX_CLASSES];
    uint32_t n = 0;
    bool done = false;

    auto emit = [&](int lg_base, int lg_delta, int ndelta) -> bool {
        if (n >= KEMALLOC_MAX_CLASSES) {
            return false;  // 表满（不会发生在 small_max <= 8K）
        }
        uint32_t size =
            static_cast<uint32_t>((1u << lg_base) + (static_cast<uint32_t>(ndelta) << lg_delta));
        raw[n++] = raw_class{size, lg_base, lg_delta, ndelta};
        return size < small_max_bytes;  // true = 还需要继续
    };

    int lg_base = LG_TINY_MIN;
    int lg_delta = LG_TINY_MIN;
    int ndelta = 0;

    // Tiny classes：8 B .. < 16 B。
    while (lg_base < LG_QUANTUM) {
        if (!emit(lg_base, lg_delta, 0)) {
            done = true;
            break;
        }
        lg_delta = lg_base;
        ++lg_base;
    }

    // First non-tiny（jemalloc 的特殊编码：base-- / ndelta=1）。
    if (!done) {
        --lg_base;
        ndelta = 1;
        if (!emit(lg_base, lg_delta, ndelta)) {
            done = true;
        } else {
            ++lg_base;
            ++lg_delta;
        }
    }

    // 补齐第一个（伪）组的剩余 ndelta。
    if (!done) {
        while (ndelta < (1 << LG_NGROUP)) {
            if (!emit(lg_base, lg_delta, ndelta)) {
                done = true;
                break;
            }
            ++ndelta;
        }
    }

    // 其余组：每组 4 类，覆盖 (base, 2*base]。
    if (!done) {
        lg_base += LG_NGROUP;
        int guard = 0;
        const int guard_limit = static_cast<int>(KEMALLOC_MAX_CLASSES);
        while (!done && guard < guard_limit) {
            ++guard;
            for (int nd = 1; nd <= (1 << LG_NGROUP); ++nd) {
                if (!emit(lg_base, lg_delta, nd)) {
                    done = true;
                    break;
                }
            }
            ++lg_base;
            ++lg_delta;
        }
    }

    if (!done && n == 0) {
        return status::internal_error;
    }
    if (n == 0 || raw[n - 1].size < small_max_bytes) {
        return status::invalid_config;
    }

    g_class_count = n;

    // class -> 尺寸 / slab 布局表。
    for (uint32_t i = 0; i < n; ++i) {
        class_info& ci = g_info[i];
        ci.region_size = raw[i].size;
        ci.slab_data_pages = slab_pages_recompute(raw[i].size);
        ci.nregions = (ci.slab_data_pages * PAGE_SIZE) / ci.region_size;
        ci.slab_total_bytes = (ci.slab_data_pages + 1) * PAGE_SIZE;
        ci.slab_align_log2 = lg_ceil_u32(ci.slab_data_pages + 1);
    }

    // size -> class 查表：0 表示非法，其余存 class_index + 1（uint16 便于 0 哨兵）。
    // 由于类尺寸严格递增，顺序扫描即可。
    uint32_t ci = 0;
    for (uint32_t s = 1; s <= small_max_bytes; ++s) {
        while (ci + 1 < n && g_info[ci].region_size < s) {
            ++ci;
        }
        g_lookup[s] = static_cast<uint16_t>(ci + 1);
    }

    // ── 自检 ────────────────────────────────────────────────────────────
    for (uint32_t i = 0; i < n; ++i) {
        const class_info& c = g_info[i];
        if (i > 0 && g_info[i - 1].region_size >= c.region_size) {
            return status::internal_error;  // 必须严格递增
        }
        if (c.region_size == 0 || c.region_size > PAGE_SIZE) {
            return status::internal_error;
        }
        if (c.region_size % (1u << LG_TINY_MIN) != 0) {
            return status::internal_error;  // 最小对齐 8 B
        }
        if (c.slab_data_pages == 0 ||
            (c.slab_data_pages * PAGE_SIZE) % c.region_size != 0) {
            return status::internal_error;
        }
        if (c.nregions == 0 || c.nregions > KEMALLOC_MAX_REGIONS) {
            return status::internal_error;
        }
        if (c.slab_total_bytes != (c.slab_data_pages + 1) * PAGE_SIZE) {
            return status::internal_error;
        }
        if (c.slab_align_log2 > 12) {
            return status::internal_error;  // 本阶段页数 <= 8，不会超过 4K 对齐
        }
    }
    // 查表自洽：class(s) 是最小可容纳 s 的类。
    for (uint32_t s = 1; s <= small_max_bytes; ++s) {
        uint16_t v = g_lookup[s];
        if (v == 0 || v > n) {
            return status::internal_error;
        }
        uint32_t idx = v - 1;
        if (g_info[idx].region_size < s) {
            return status::internal_error;
        }
        if (idx > 0 && g_info[idx - 1].region_size >= s) {
            return status::internal_error;  // 该用更小的类
        }
    }
    // 宏常量与循环结果一致（sc.c:228 思路）：tiny 类首项 = 8，quantum 类存在。
    if (g_info[0].region_size != (1u << LG_TINY_MIN)) {
        return status::internal_error;
    }
    bool has_quantum = false;
    for (uint32_t i = 0; i < n; ++i) {
        if (g_info[i].region_size == (1u << LG_QUANTUM)) {
            has_quantum = true;
        }
    }
    if (!has_quantum) {
        return status::internal_error;
    }

    g_ready = true;
    return status::ok;
}

uint32_t class_count() { return g_class_count; }

const class_info& info(uint32_t class_index) { return g_info[class_index]; }

int lookup(size_t bytes, uint8_t align_log2) {
    if (!g_ready || bytes == 0 || bytes > KEMALLOC_SMALL_MAX_LIMIT) {
        return -1;
    }
    if (align_log2 < 3) {
        align_log2 = 3;  // 最小 8 B 对齐：所有类天然满足
    }
    if (align_log2 > LG_PAGE) {
        return -1;  // 超过一页，本阶段不支持
    }
    uint32_t align = 1u << align_log2;
    // 从「至少能放大 bytes」的类开始，再按对齐要求向后走。
    uint32_t idx = static_cast<uint32_t>(g_lookup[bytes] - 1);
    while (idx < g_class_count) {
        if (g_info[idx].region_size % align == 0) {
            return static_cast<int>(idx);
        }
        ++idx;
    }
    return -1;
}

bool ready() { return g_ready; }

}  // namespace sc
}  // namespace kemalloc
