/* audit_lib.cpp — guest audit 自有堆 / 输出 / XXH64 / 字符串净化
 *
 * 堆：基于 0.1 user_brk（裸 syscall shim）的 first-fit + 双向合并 free list。
 * 没有每次成长的预留总量上限（进程 brk 可增长到用户 arena 上限），但在
 * 大盘上 shadow 位图大小 = total_blocks/8 × 2，audit 会按需 brk；失败时
 * audit_oom() 明确打印并 exit 2，不 panic、不静默继续。
 */

#include "audit_lib.h"

/* 自备 placement new / delete（不链 libstdc++）。 */
void* operator new(unsigned long, void* p) noexcept { return p; }
void  operator delete(void*, void*) noexcept {}

extern "C" {

namespace {

struct heap_block {
    heap_block* next;
    unsigned long size;      /* payload bytes */
    unsigned long free;      /* 1 = free */
    unsigned long pad;
};

constexpr unsigned long kAlign = 16;
constexpr unsigned long kHdr = sizeof(heap_block);

unsigned long align_up(unsigned long v, unsigned long a)
{
    return (v + a - 1) & ~(a - 1);
}

heap_block* g_head = nullptr;   /* 按地址升序；可含多个匿名 mmap chunk */
unsigned long g_last_req = 0;

bool grow_heap(unsigned long need)
{
    /* 用 MAP_PRIVATE|MAP_ANONYMOUS|MAP_NORESERVE 申请匿名块，不依赖 brk：
     * mmap 分配窗与 brk 增长窗共享低半区，若先做整盘文件 mmap 再靠 brk
     * 扩堆，brk_grow 会与已落地的文件 VMA 相撞（ENOMEM）。 */
    unsigned long grow = need + kHdr + 4096;
    if (grow < 64ul * 1024ul) grow = 64ul * 1024ul;
    grow = align_up(grow, 4096);
    const long m = user_mmap(nullptr, grow,
                             USER_PROT_READ | USER_PROT_WRITE,
                             USER_MAP_PRIVATE | USER_MAP_ANONYMOUS |
                                 USER_MAP_NORESERVE,
                             -1, 0);
    if (m < 0) return false;

    heap_block* b = reinterpret_cast<heap_block*>(static_cast<uintptr_t>(m));
    b->next = nullptr;
    b->size = grow - kHdr;
    b->free = 1;
    b->pad = 0;

    /* 按地址插入有序链，并与地址紧邻的前/后空闲块合并。 */
    if (g_head == nullptr || b < g_head) {
        b->next = g_head;
        g_head = b;
    } else {
        heap_block* p = g_head;
        while (p->next != nullptr && p->next < b) p = p->next;
        b->next = p->next;
        p->next = b;
    }
    for (heap_block* cur = g_head; cur != nullptr && cur->next != nullptr;) {
        heap_block* nx = cur->next;
        unsigned char* endp = reinterpret_cast<unsigned char*>(cur) + kHdr + cur->size;
        if (cur->free && nx->free && endp == reinterpret_cast<unsigned char*>(nx)) {
            cur->size += kHdr + nx->size;
            cur->next = nx->next;
        } else {
            cur = cur->next;
        }
    }
    return true;
}

} /* namespace */

void* audit_malloc(unsigned long n)
{
    if (n == 0) n = 1;
    n = align_up(n, kAlign);
    g_last_req = n;

    for (;;) {
        for (heap_block* b = g_head; b != nullptr; b = b->next) {
            if (!b->free || b->size < n) continue;
            if (b->size >= n + kHdr + kAlign) {
                heap_block* rest = reinterpret_cast<heap_block*>(
                    reinterpret_cast<unsigned char*>(b) + kHdr + n);
                rest->next = b->next;
                rest->size = b->size - n - kHdr;
                rest->free = 1;
                rest->pad = 0;
                b->next = rest;
                b->size = n;
            }
            b->free = 0;
            return reinterpret_cast<unsigned char*>(b) + kHdr;
        }
        if (!grow_heap(n)) return nullptr;
    }
}

void audit_free(void* p)
{
    if (p == nullptr) return;
    heap_block* b = reinterpret_cast<heap_block*>(
        reinterpret_cast<unsigned char*>(p) - kHdr);
    b->free = 1;
    /* 链按地址升序；仅合并地址紧邻的空闲块（不同 mmap chunk 不连续不合并）。 */
    for (heap_block* cur = g_head; cur != nullptr && cur->next != nullptr;) {
        heap_block* nx = cur->next;
        unsigned char* endp = reinterpret_cast<unsigned char*>(cur) + kHdr + cur->size;
        if (cur->free && nx->free && endp == reinterpret_cast<unsigned char*>(nx)) {
            cur->size += kHdr + nx->size;
            cur->next = nx->next;
        } else {
            cur = cur->next;
        }
    }
}

[[noreturn]] void audit_oom(void)
{
    uprintf("[audit-app] FATAL out of heap req=%lu\n", g_last_req);
    user_exit(2);
}

int audit_vfprintf(int fd, const char* fmt, u_va_list ap)
{
    return uvfprintf(fd, fmt, ap);
}

int audit_fprintf(int fd, const char* fmt, ...)
{
    u_va_list ap;
    u_va_start(ap, fmt);
    const int r = audit_vfprintf(fd, fmt, ap);
    u_va_end(ap);
    return r;
}

int audit_printf(const char* fmt, ...)
{
    u_va_list ap;
    u_va_start(ap, fmt);
    const int r = audit_vfprintf(1, fmt, ap);
    u_va_end(ap);
    return r;
}

uint64_t audit_xxh64(const void* data, size_t len, uint64_t seed)
{
    const uint64_t P1 = 11400714785074694791ULL;
    const uint64_t P2 = 14029467366897019727ULL;
    const uint64_t P3 = 1609587929392839161ULL;
    const uint64_t P4 = 9650029242287828579ULL;
    const uint64_t P5 = 2870177450012600261ULL;

    const uint8_t* p = static_cast<const uint8_t*>(data);
    const uint8_t* bEnd = p + len;
    uint64_t h64;

    auto rotl64 = [](uint64_t x, int r) { return (x << r) | (x >> (64 - r)); };
    auto round = [&](uint64_t acc, uint64_t input) {
        acc += input * P2;
        acc = rotl64(acc, 31);
        acc *= P1;
        return acc;
    };
    auto mergeRound = [&](uint64_t& acc, uint64_t val) {
        val = round(0, val);
        acc ^= val;
        acc = acc * P1 + P4;
    };

    if (len >= 32) {
        const uint8_t* limit = bEnd - 32;
        uint64_t v1 = seed + P1 + P2;
        uint64_t v2 = seed + P2;
        uint64_t v3 = seed;
        uint64_t v4 = seed - P1;
        do {
            uint64_t l1, l2, l3, l4;
            memcpy(&l1, p, 8); p += 8;
            memcpy(&l2, p, 8); p += 8;
            memcpy(&l3, p, 8); p += 8;
            memcpy(&l4, p, 8); p += 8;
            v1 = round(v1, l1);
            v2 = round(v2, l2);
            v3 = round(v3, l3);
            v4 = round(v4, l4);
        } while (p <= limit);

        h64 = rotl64(v1, 1) + rotl64(v2, 7) + rotl64(v3, 12) + rotl64(v4, 18);
        mergeRound(h64, v1);
        mergeRound(h64, v2);
        mergeRound(h64, v3);
        mergeRound(h64, v4);
    } else {
        h64 = seed + P5;
    }

    h64 += (uint64_t)len;

    while (p + 8 <= bEnd) {
        uint64_t k1;
        memcpy(&k1, p, 8);
        k1 *= P2;
        k1 = rotl64(k1, 31);
        k1 *= P1;
        h64 ^= k1;
        h64 = rotl64(h64, 27) * P1 + P4;
        p += 8;
    }
    if (p + 4 <= bEnd) {
        uint32_t k2;
        memcpy(&k2, p, 4);
        h64 ^= (uint64_t)k2 * P1;
        h64 = rotl64(h64, 23) * P2 + P3;
        p += 4;
    }
    while (p < bEnd) {
        h64 ^= (uint64_t)(*p) * P5;
        h64 = rotl64(h64, 11) * P1;
        p++;
    }

    h64 ^= h64 >> 33;
    h64 *= P2;
    h64 ^= h64 >> 29;
    h64 *= P3;
    h64 ^= h64 >> 32;
    return h64;
}

} /* extern "C" */

namespace rfs_audit {

a_string a_sanitize(const char* s, size_t len)
{
    a_string o;
    o.reserve(len);
    for (size_t i = 0; i < len; i++) {
        const unsigned char ch = (unsigned char)s[i];
        if (ch == '\\') o += "\\\\";
        else if (ch >= 0x20 && ch < 0x7f) o += (char)ch;
        else {
            char b[6];
            usnprintf(b, sizeof(b), "\\x%02x", ch);
            o += b;
        }
    }
    return o;
}

} /* namespace rfs_audit */
