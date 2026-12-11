// slab 布局与 region 位图操作。布局约定见 slab.h。

#include "memory/kemalloc/slab.h"

#include "memory/kemalloc/meta_pool.h"
#include "memory/kemalloc/pagemap.h"
#include "memory/kemalloc/port.h"

namespace kemalloc {

namespace {
constexpr uint32_t PAGE_SIZE = 1u << 12;

uint32_t popcount_free(const slab_meta_t* meta) {
    uint32_t free_bits = 0;
    uint32_t remaining = meta->nregions;
    for (uint32_t w = 0; w < sc::KEMALLOC_BITMAP_WORDS && remaining > 0; ++w) {
        uint64_t mask = (remaining >= 64) ? ~0ULL : ((1ULL << remaining) - 1ULL);
        free_bits += static_cast<uint32_t>(__builtin_popcountll(~meta->bitmap[w] & mask));
        remaining = (remaining >= 64) ? remaining - 64 : 0;
    }
    return free_bits;
}
}  // namespace

slab_meta_t* slab_new(uint32_t class_index) {
    if (class_index >= sc::class_count()) {
        return nullptr;
    }
    const sc::class_info& ci = sc::info(class_index);
    void* base = os::alloc_pages(ci.slab_data_bytes, static_cast<uint8_t>(ci.slab_align_log2));
    if (base == nullptr) {
        return nullptr;
    }
    void* slot = meta_pool::alloc_slot();
    if (slot == nullptr) {
        os::free_pages(base, ci.slab_data_bytes);
        return nullptr;
    }
    if (!pagemap::insert_range(base, ci.slab_data_bytes, slot)) {
        meta_pool::free_slot(slot);
        os::free_pages(base, ci.slab_data_bytes);
        return nullptr;
    }
    auto* meta = static_cast<slab_meta_t*>(slot);
    __builtin_memset(meta, 0, sizeof(*meta));
    meta->magic = KEMALLOC_SLAB_MAGIC;
    meta->base = base;
    meta->class_index = class_index;
    meta->region_size = ci.region_size;
    meta->nregions = ci.nregions;
    meta->free_count = ci.nregions;
    meta->data_pages = ci.slab_data_pages;
    meta->next = nullptr;
    return meta;
}

void slab_destroy(slab_meta_t* meta) {
    if (meta == nullptr) {
        return;
    }
    const sc::class_info& ci = sc::info(meta->class_index);
    void* base = meta->base;
    pagemap::remove_range(base, ci.slab_data_bytes);
    os::free_pages(base, ci.slab_data_bytes);
    meta->magic = 0;
    meta_pool::free_slot(meta);
}

void* slab_take(slab_meta_t* meta) {
    if (meta == nullptr || meta->free_count == 0) {
        return nullptr;
    }
    uint32_t remaining = meta->nregions;
    for (uint32_t w = 0; w < sc::KEMALLOC_BITMAP_WORDS && remaining > 0; ++w) {
        uint64_t mask = (remaining >= 64) ? ~0ULL : ((1ULL << remaining) - 1ULL);
        uint64_t free_bits = ~meta->bitmap[w] & mask;
        if (free_bits != 0) {
            uint32_t bit = static_cast<uint32_t>(__builtin_ctzll(free_bits));
            uint32_t index = w * 64 + bit;
            meta->bitmap[w] |= (1ULL << bit);
            --meta->free_count;
            return static_cast<unsigned char*>(meta->base) +
                   static_cast<size_t>(index) * meta->region_size;
        }
        remaining = (remaining >= 64) ? remaining - 64 : 0;
    }
    return nullptr;
}

namespace {
uint32_t region_index(const slab_meta_t* meta, void* region) {
    uintptr_t off = reinterpret_cast<uintptr_t>(region) -
                    reinterpret_cast<uintptr_t>(meta->base);
    if (meta->region_size == 0 || off % meta->region_size != 0) {
        return UINT32_MAX;
    }
    uint32_t index = static_cast<uint32_t>(off / meta->region_size);
    if (index >= meta->nregions) {
        return UINT32_MAX;
    }
    return index;
}
}  // namespace

slab_give_result slab_give(slab_meta_t* meta, void* region) {
    if (meta == nullptr || region == nullptr || meta->magic != KEMALLOC_SLAB_MAGIC) {
        return slab_give_result::invalid_pointer;
    }
    uint32_t index = region_index(meta, region);
    if (index == UINT32_MAX) {
        return slab_give_result::invalid_pointer;
    }
    uint32_t w = index / 64;
    uint32_t bit = index % 64;
    if ((meta->bitmap[w] & (1ULL << bit)) == 0) {
        return slab_give_result::double_free;
    }
    meta->bitmap[w] &= ~(1ULL << bit);
    ++meta->free_count;
    return slab_give_result::ok;
}

uint32_t slab_allocated(const slab_meta_t* meta) {
    return meta->nregions - meta->free_count;
}

bool slab_region_allocated(const slab_meta_t* meta, void* region) {
    if (meta == nullptr || region == nullptr || meta->magic != KEMALLOC_SLAB_MAGIC) {
        return false;
    }
    uint32_t index = region_index(meta, region);
    if (index == UINT32_MAX) {
        return false;
    }
    return (meta->bitmap[index / 64] & (1ULL << (index % 64))) != 0;
}

bool slab_valid(const slab_meta_t* meta) {
    if (meta == nullptr || meta->magic != KEMALLOC_SLAB_MAGIC) {
        return false;
    }
    if (meta->class_index >= sc::class_count()) {
        return false;
    }
    const sc::class_info& ci = sc::info(meta->class_index);
    if (meta->region_size != ci.region_size || meta->nregions != ci.nregions ||
        meta->data_pages != ci.slab_data_pages) {
        return false;
    }
    if (meta->free_count > meta->nregions) {
        return false;
    }
    if (pagemap::lookup(meta->base) != meta) {
        return false;
    }
    return popcount_free(meta) == meta->free_count;
}

}  // namespace kemalloc
