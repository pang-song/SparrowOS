// slab 布局与 region 位图操作。布局约定见 slab.h。

#include "abi/base_types.h"
#include "memory/kemalloc/slab.h"

#include "memory/kemalloc/meta_pool.h"
#include "memory/kemalloc/pagemap.h"
#include "memory/kemalloc/port.h"

namespace kemalloc {

namespace {
constexpr u32 PAGE_SIZE = 1u << 12;

u32 popcount_free(const slab_meta_t* meta) {
    u32 free_bits = 0;
    u32 remaining = meta->nregions;
    for (u32 w = 0; w < sc::KEMALLOC_BITMAP_WORDS && remaining > 0; ++w) {
        u64 mask = (remaining >= 64) ? ~0ULL : ((1ULL << remaining) - 1ULL);
        free_bits += static_cast<u32>(__builtin_popcountll(~meta->bitmap[w] & mask));
        remaining = (remaining >= 64) ? remaining - 64 : 0;
    }
    return free_bits;
}
}  // namespace

slab_meta_t* slab_new(u32 class_index) {
    if (class_index >= sc::class_count()) {
        return nullptr;
    }
    const sc::class_info& ci = sc::info(class_index);
    void* base = os::alloc_pages(ci.slab_data_bytes, static_cast<u8>(ci.slab_align_log2));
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
    u32 remaining = meta->nregions;
    for (u32 w = 0; w < sc::KEMALLOC_BITMAP_WORDS && remaining > 0; ++w) {
        u64 mask = (remaining >= 64) ? ~0ULL : ((1ULL << remaining) - 1ULL);
        u64 free_bits = ~meta->bitmap[w] & mask;
        if (free_bits != 0) {
            u32 bit = static_cast<u32>(__builtin_ctzll(free_bits));
            u32 index = w * 64 + bit;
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
u32 region_index(const slab_meta_t* meta, void* region) {
    uintptr_t off = reinterpret_cast<uintptr_t>(region) -
                    reinterpret_cast<uintptr_t>(meta->base);
    if (meta->region_size == 0 || off % meta->region_size != 0) {
        return UINT32_MAX;
    }
    u32 index = static_cast<u32>(off / meta->region_size);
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
    u32 index = region_index(meta, region);
    if (index == UINT32_MAX) {
        return slab_give_result::invalid_pointer;
    }
    u32 w = index / 64;
    u32 bit = index % 64;
    if ((meta->bitmap[w] & (1ULL << bit)) == 0) {
        return slab_give_result::double_free;
    }
    meta->bitmap[w] &= ~(1ULL << bit);
    ++meta->free_count;
    return slab_give_result::ok;
}

u32 slab_allocated(const slab_meta_t* meta) {
    return meta->nregions - meta->free_count;
}

bool slab_region_allocated(const slab_meta_t* meta, void* region) {
    if (meta == nullptr || region == nullptr || meta->magic != KEMALLOC_SLAB_MAGIC) {
        return false;
    }
    u32 index = region_index(meta, region);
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
