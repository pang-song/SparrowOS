// kemalloc 宿主移植层：posix_memalign 页后端 + pthread_mutex + clock。
//
// 这是 WBS §1.1 表格的宿主列。页块登记表用于 os::locate_pages（地址 -> slab
// 反查）；本表只在页粒度上记录，不是每分配头。宿主侧 irq_save/restore 为
// no-op：测试环境约定不发送 kill/信号（wbs §1.2）。

#include "memory/kemalloc/port.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <cstdio>
#include <map>
#include <mutex>

namespace kemalloc {
namespace os {

namespace {

struct registry_t {
    std::mutex mutex;
    std::map<uintptr_t, size_t> blocks;  // base -> bytes
};

registry_t& registry() {
    static registry_t r;
    return r;
}

pthread_mutex_t* mutex_of(lock_t& lock) {
    return *reinterpret_cast<pthread_mutex_t**>(lock.storage);
}

thread_local uint32_t t_cpu_id = 0;

}  // namespace

void lock_init(lock_t& lock) {
    auto* m = static_cast<pthread_mutex_t*>(::malloc(sizeof(pthread_mutex_t)));
    if (m == nullptr) {
        fatal("kemalloc host: mutex alloc failed");
    }
    if (pthread_mutex_init(m, nullptr) != 0) {
        fatal("kemalloc host: pthread_mutex_init failed");
    }
    *reinterpret_cast<pthread_mutex_t**>(lock.storage) = m;
}

void lock_acquire(lock_t& lock) { pthread_mutex_lock(mutex_of(lock)); }
void lock_release(lock_t& lock) { pthread_mutex_unlock(mutex_of(lock)); }
bool lock_try_acquire(lock_t& lock) {
    return pthread_mutex_trylock(mutex_of(lock)) == 0;
}

void* alloc_pages(size_t bytes, uint8_t align_log2) {
    size_t align = size_t{1} << align_log2;
    if (align < 4096) {
        align = 4096;
    }
    void* p = nullptr;
    if (posix_memalign(&p, align, bytes) != 0 || p == nullptr) {
        return nullptr;
    }
    {
        registry_t& r = registry();
        std::lock_guard<std::mutex> g(r.mutex);
        r.blocks.insert({reinterpret_cast<uintptr_t>(p), bytes});
    }
    return p;
}

void free_pages(void* base, size_t bytes) {
    if (base == nullptr) {
        return;
    }
    {
        registry_t& r = registry();
        std::lock_guard<std::mutex> g(r.mutex);
        r.blocks.erase(reinterpret_cast<uintptr_t>(base));
    }
    (void)bytes;
    ::free(base);
}

bool locate_pages(void* ptr, page_block& out) {
    registry_t& r = registry();
    std::lock_guard<std::mutex> g(r.mutex);
    auto it = r.blocks.upper_bound(reinterpret_cast<uintptr_t>(ptr));
    if (it == r.blocks.begin()) {
        return false;
    }
    --it;
    uintptr_t base = it->first;
    size_t bytes = it->second;
    uintptr_t p = reinterpret_cast<uintptr_t>(ptr);
    if (p < base || p >= base + bytes) {
        return false;
    }
    out.base = reinterpret_cast<void*>(base);
    out.bytes = bytes;
    return true;
}

uint64_t now_us() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000ull +
           static_cast<uint64_t>(ts.tv_nsec) / 1000ull;
}

uint32_t cpu_id() { return t_cpu_id; }

uint64_t irq_save() { return 0; }
void irq_restore(uint64_t token) { (void)token; }

void fatal(const char* msg) {
    fprintf(stderr, "[kemalloc fatal] %s\n", msg ? msg : "(null)");
    abort();
}

void log(const char* msg) {
    if (msg != nullptr) {
        fprintf(stderr, "[kemalloc] %s\n", msg);
    }
}

}  // namespace os
}  // namespace kemalloc
