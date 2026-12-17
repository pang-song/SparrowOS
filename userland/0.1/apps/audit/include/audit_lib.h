#pragma once

/* audit_lib.h — guest audit 的自有有界容器 / 堆 / 输出薄层（0.1 runtime）
 *
 * 来源：由 ../ravenfs/audit 移植。ravenfs 版依赖 libc/STL（std::vector /
 * std::string / std::unordered_set / std::sort / snprintf / fprintf / XXH64）。
 * 0.1 用户态禁止 libc / libc++ / STL（宪法 §3.1、draft §5.1 R17），因此本文件
 * 提供：
 *   · brk 支撑的 first-fit/合并堆（上限由进程 brk 决定，不链 malloc）；
 *   · a_vector / a_string / a_hash_set / a_pair 等最小容器（语义覆盖 audit
 *     用到的子集，不引入任何标准库头与符号）；
 *   · audit_printf / audit_fprintf（复用 0.1 user_printf 轮子写 fd）；
 *   · XXH64（标准 xxHash64，自持实现，不链 libxxhash）。
 *
 * 这里不提供 libc 的 mem / str 系列：它们由 0.1 runtime/string.cpp 提供，
 * 通过 user_string.h 引入。
 */

#include <stdint.h>
#include <stddef.h>

#include "user_runtime.h"
#include "user_printf.h"
#include "user_string.h"

#ifdef __cplusplus
extern "C" {
#endif

void* audit_malloc(unsigned long n);
void  audit_free(void* p);
[[noreturn]] void audit_oom(void);

int audit_vfprintf(int fd, const char* fmt, u_va_list ap);
int audit_fprintf(int fd, const char* fmt, ...)
    __attribute__((format(printf, 2, 3)));
int audit_printf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

uint64_t audit_xxh64(const void* data, size_t len, uint64_t seed);

#ifdef __cplusplus
}

/* placement new：仅用于自有容器在原始堆块上构造元素；不链 libstdc++。 */
void* operator new(unsigned long, void* p) noexcept;
void  operator delete(void*, void*) noexcept;

namespace rfs_audit {

template <class T>
inline void a_swap(T& a, T& b)
{
    T t(static_cast<T&&>(a));
    a = static_cast<T&&>(b);
    b = static_cast<T&&>(t);
}

template <class T>
inline const T& a_min(const T& a, const T& b) { return (b < a) ? b : a; }
template <class T>
inline const T& a_max(const T& a, const T& b) { return (a < b) ? b : a; }

template <class T>
class a_vector {
public:
    a_vector() = default;
    explicit a_vector(size_t n) { resize(n); }
    a_vector(size_t n, const T& v) { assign(n, v); }
    template <class It>
    a_vector(It first, It last)
    {
        for (; first != last; ++first) push_back(*first);
    }
    a_vector(const a_vector& o) { copy_from(o); }
    a_vector(a_vector&& o) : d_(o.d_), n_(o.n_), cap_(o.cap_)
    {
        o.d_ = nullptr; o.n_ = 0; o.cap_ = 0;
    }
    ~a_vector() { reset(); }

    a_vector& operator=(const a_vector& o)
    {
        if (this != &o) { reset(); copy_from(o); }
        return *this;
    }
    a_vector& operator=(a_vector&& o)
    {
        if (this != &o) {
            reset();
            d_ = o.d_; n_ = o.n_; cap_ = o.cap_;
            o.d_ = nullptr; o.n_ = 0; o.cap_ = 0;
        }
        return *this;
    }

    size_t size() const { return n_; }
    bool empty() const { return n_ == 0; }
    T* data() { return d_; }
    const T* data() const { return d_; }
    T* begin() { return d_; }
    T* end() { return d_ + n_; }
    const T* begin() const { return d_; }
    const T* end() const { return d_ + n_; }
    T& operator[](size_t i) { return d_[i]; }
    const T& operator[](size_t i) const { return d_[i]; }

    void clear()
    {
        for (size_t i = 0; i < n_; ++i) d_[i].~T();
        n_ = 0;
    }
    void reset()
    {
        clear();
        if (d_ != nullptr) audit_free(d_);
        d_ = nullptr; cap_ = 0;
    }
    void reserve(size_t want)
    {
        if (want <= cap_) return;
        T* nd = static_cast<T*>(audit_malloc(want * sizeof(T)));
        if (nd == nullptr) audit_oom();
        for (size_t i = 0; i < n_; ++i) {
            new (nd + i) T(static_cast<T&&>(d_[i]));
            d_[i].~T();
        }
        if (d_ != nullptr) audit_free(d_);
        d_ = nd; cap_ = want;
    }
    void resize(size_t n)
    {
        if (n > n_) {
            reserve(n);
            for (size_t i = n_; i < n; ++i) new (d_ + i) T();
        } else if (n < n_) {
            for (size_t i = n; i < n_; ++i) d_[i].~T();
        }
        n_ = n;
    }
    void assign(size_t n, const T& v)
    {
        clear();
        reserve(n);
        for (size_t i = 0; i < n; ++i) new (d_ + i) T(v);
        n_ = n;
    }
    template <class It>
    void assign(It first, It last)
    {
        clear();
        for (; first != last; ++first) push_back(*first);
    }
    void push_back(const T& v)
    {
        if (n_ == cap_) reserve(cap_ == 0 ? 8 : cap_ * 2);
        new (d_ + n_) T(v);
        ++n_;
    }
    void push_back(T&& v)
    {
        if (n_ == cap_) reserve(cap_ == 0 ? 8 : cap_ * 2);
        new (d_ + n_) T(static_cast<T&&>(v));
        ++n_;
    }
    template <class... Args>
    void emplace_back(Args&&... args)
    {
        if (n_ == cap_) reserve(cap_ == 0 ? 8 : cap_ * 2);
        new (d_ + n_) T(static_cast<Args&&>(args)...);
        ++n_;
    }
    void pop_back()
    {
        if (n_ == 0) return;
        --n_;
        d_[n_].~T();
    }

private:
    void copy_from(const a_vector& o)
    {
        if (o.n_ == 0) return;
        reserve(o.n_);
        for (size_t i = 0; i < o.n_; ++i) new (d_ + i) T(o.d_[i]);
        n_ = o.n_;
    }
    T* d_ = nullptr;
    size_t n_ = 0;
    size_t cap_ = 0;
};

class a_string {
public:
    a_string() = default;
    a_string(const char* s) { assign(s, s ? strlen(s) : 0); }
    a_string(const char* s, size_t n) { assign(s, n); }
    a_string(const a_string& o) { assign(o.d_, o.n_); }
    a_string(a_string&& o) : d_(o.d_), n_(o.n_), cap_(o.cap_)
    {
        o.d_ = nullptr; o.n_ = 0; o.cap_ = 0;
    }
    ~a_string() { if (d_ != nullptr) audit_free(d_); }

    a_string& operator=(const a_string& o)
    {
        if (this != &o) assign(o.d_, o.n_);
        return *this;
    }
    a_string& operator=(a_string&& o)
    {
        if (this != &o) {
            if (d_ != nullptr) audit_free(d_);
            d_ = o.d_; n_ = o.n_; cap_ = o.cap_;
            o.d_ = nullptr; o.n_ = 0; o.cap_ = 0;
        }
        return *this;
    }
    a_string& operator=(const char* s)
    {
        assign(s, s ? strlen(s) : 0);
        return *this;
    }

    size_t size() const { return n_; }
    bool empty() const { return n_ == 0; }
    const char* c_str() const { return (d_ != nullptr) ? d_ : ""; }
    const char* data() const { return c_str(); }

    void reserve(size_t want)
    {
        if (want + 1 <= cap_) return;
        size_t nc = cap_ == 0 ? 32 : cap_ * 2;
        while (nc < want + 1) nc *= 2;
        char* nd = static_cast<char*>(audit_malloc(nc));
        if (nd == nullptr) audit_oom();
        if (n_ > 0 && d_ != nullptr) memcpy(nd, d_, n_);
        nd[n_] = '\0';
        if (d_ != nullptr) audit_free(d_);
        d_ = nd; cap_ = nc;
    }
    void assign(const char* s, size_t n)
    {
        reserve(n);
        if (n > 0 && s != nullptr) memcpy(d_, s, n);
        n_ = n;
        d_[n_] = '\0';
    }
    void clear() { n_ = 0; if (d_ != nullptr) d_[0] = '\0'; }
    void push_back(char c)
    {
        reserve(n_ + 1);
        d_[n_++] = c;
        d_[n_] = '\0';
    }
    a_string& operator+=(char c) { push_back(c); return *this; }
    a_string& operator+=(const char* s)
    {
        if (s == nullptr) return *this;
        const size_t n = strlen(s);
        reserve(n_ + n);
        memcpy(d_ + n_, s, n);
        n_ += n;
        d_[n_] = '\0';
        return *this;
    }
    a_string& operator+=(const a_string& o)
    {
        reserve(n_ + o.n_);
        if (o.n_ > 0) memcpy(d_ + n_, o.d_, o.n_);
        n_ += o.n_;
        d_[n_] = '\0';
        return *this;
    }

private:
    char* d_ = nullptr;
    size_t n_ = 0;
    size_t cap_ = 0;
};

inline int a_strcmp(const a_string& a, const a_string& b)
{
    const size_t n = a.size() < b.size() ? a.size() : b.size();
    const int c = (n == 0) ? 0 : memcmp(a.data(), b.data(), n);
    if (c != 0) return c;
    if (a.size() < b.size()) return -1;
    if (a.size() > b.size()) return 1;
    return 0;
}
inline bool operator<(const a_string& a, const a_string& b) { return a_strcmp(a, b) < 0; }
inline bool operator==(const a_string& a, const a_string& b) { return a_strcmp(a, b) == 0; }
inline a_string operator+(const a_string& a, const char* b)
{
    a_string r(a);
    r += b;
    return r;
}

template <class A, class B>
struct a_pair {
    A first{};
    B second{};
    a_pair() = default;
    a_pair(const A& a, const B& b) : first(a), second(b) {}
};

/* 开放寻址集合（仅 uint64_t；0 表示空槽，内部存 key+1）。 */
class a_hash_set {
public:
    bool insert(uint64_t key)
    {
        if (cap_ == 0 || (n_ + 1) * 2 >= cap_) grow();
        const uint64_t v = key + 1;
        size_t i = (size_t)(a_mix(v)) & (cap_ - 1);
        for (;;) {
            if (t_[i] == 0) { t_[i] = v; ++n_; return true; }
            if (t_[i] == v) return false;
            i = (i + 1) & (cap_ - 1);
        }
    }
    void clear()
    {
        if (t_ != nullptr)
            for (size_t i = 0; i < cap_; ++i) t_[i] = 0;
        n_ = 0;
    }
private:
    static uint64_t a_mix(uint64_t x)
    {
        x ^= x >> 33;
        x *= 0xff51afd7ed558ccdULL;
        x ^= x >> 33;
        x *= 0xc4ceb9fe1a85ec53ULL;
        x ^= x >> 33;
        return x;
    }
    void grow()
    {
        const size_t nc = (cap_ == 0) ? 16 : cap_ * 2;
        uint64_t* nt = static_cast<uint64_t*>(audit_malloc(nc * sizeof(uint64_t)));
        if (nt == nullptr) audit_oom();
        memset(nt, 0, nc * sizeof(uint64_t));
        if (t_ != nullptr) {
            for (size_t i = 0; i < cap_; ++i) {
                const uint64_t v = t_[i];
                if (v == 0) continue;
                size_t j = (size_t)a_mix(v) & (nc - 1);
                while (nt[j] != 0) j = (j + 1) & (nc - 1);
                nt[j] = v;
            }
            audit_free(t_);
        }
        t_ = nt; cap_ = nc;
    }
    uint64_t* t_ = nullptr;
    size_t cap_ = 0;
    size_t n_ = 0;
};

template <class T, class Cmp>
inline void a_sift(T* a, size_t start, size_t end, Cmp& cmp)
{
    size_t root = start;
    while (root * 2 + 1 <= end) {
        size_t child = root * 2 + 1;
        if (child + 1 <= end && cmp(a[child], a[child + 1])) ++child;
        if (cmp(a[root], a[child])) {
            a_swap(a[root], a[child]);
            root = child;
        } else return;
    }
}

template <class T, class Cmp>
inline void a_sort(T* first, T* last, Cmp cmp)
{
    const size_t n = (size_t)(last - first);
    if (n < 2) return;
    for (size_t i = n / 2; i > 0; --i) a_sift(first, i - 1, n - 1, cmp);
    for (size_t end = n - 1; end > 0; --end) {
        a_swap(first[0], first[end]);
        a_sift(first, 0, end - 1, cmp);
    }
}

template <class It1, class It2, class Pred>
inline bool a_equal(It1 f1, It1 l1, It2 f2, Pred pred)
{
    for (; f1 != l1; ++f1, ++f2)
        if (!pred(*f1, *f2)) return false;
    return true;
}

/* 日志净化：非可打印字节转义成 \xHH（与 ravenfs audit 同规则）。 */
a_string a_sanitize(const char* s, size_t len);

} /* namespace rfs_audit */

#endif /* __cplusplus */
