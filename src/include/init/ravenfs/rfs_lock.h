#pragma once
/**
 * rfs_lock.h — RavenFS 的锁：存储在本层，实现按世界**链接期**注入
 *
 * ══════════════════════════════════════════════════════════════════════
 * 为什么不走 heap_env_t 那样的回调表（2026-11-18 设计方拍板）
 * ══════════════════════════════════════════════════════════════════════
 *   锁与 heap 有一个本质差异：heap 只要一块内存，锁要「对象存储 + 就地
 *   构造」。若把锁做成 env 子表，每个世界（含每个宿主测试）都得填一张
 *   ops 表 + 报出存储几何；而**有可睡眠锁的世界本来就少**（只有 kernel），
 *   剩下 init / panic / 宿主测试都是在给「没有锁」这件事写样板。
 *
 *   所以保持**链接期钩子**（draft §5 方案 b）：
 *     · 本头给出固定字节的存储 + 一组自由函数声明；
 *     · 每个镜像各自链接**恰好一份**实现 TU：
 *         init.elf   → src/init/ravenfs/rfs_lock_nop.cpp   （no-op + 配平计数）
 *         panic.elf  → 同上（同一份 .cpp 编进两个镜像，不是同一份 .o）
 *         kernel.elf → src/fs/rfs_kshell/rfs_lock_kernel.cpp（kmutex / krwlock）
 *         宿主单测    → tests/host/rfs_lock_host.cpp（std::mutex / std::shared_mutex）
 *     · 某世界漏了 TU → **链接期报未定义符号**，不会像空指针那样在运行期
 *       静默退化成无锁。这是选 b 而不是 env 表的主要理由。
 *
 * ⚠ 实现 TU **不得**进 `ravenfs_module`：kernel.elf 同时链 ravenfs_module 与
 *   rfs_kshell_module，放进去就会出现「no-op + kmutex」两份定义。
 *
 * ══════════════════════════════════════════════════════════════════════
 * 存储契约
 * ══════════════════════════════════════════════════════════════════════
 *   锁对象由持有者内联（blk_slice 的片锁、inode_space 的两把读写锁），
 *   本层只给一块按预算对齐的原始字节；具体类型由世界在 init 时就地构造。
 *   每个世界必须在自己的 TU 里 static_assert：
 *       sizeof(世界锁类型) <= rfs_lock_storage_bytes
 *       alignof(世界锁类型) <= rfs_lock_storage_align
 *   超预算 → 编译期红，绝不截断。
 *
 *   当前预算 128 B / 64 B 对齐（实测 std::mutex 40、std::shared_mutex 56、
 *   kmutex 56、krwlock 64）。64 B 对齐顺带让相邻片的锁不共享 cache line。
 *
 * ══════════════════════════════════════════════════════════════════════
 * 语义（与 std::mutex / std::shared_mutex 同形）
 * ══════════════════════════════════════════════════════════════════════
 *   · lock / lock_shared 阻塞（可睡眠）；只能在**线程上下文**调用。
 *   · try_lock 非阻塞探针：忙则 false，不排队（router「忙则换片」）。
 *   · 不可重入；不支持读锁升级写锁。
 *   · init / destroy 只由持有者在装配 / 拆解路径各调一次，且此时不得有
 *     持有者或等待者。
 *   · 锁序不因实现而变，见 Docs/LockDiscipline.md §3.5。
 */
#include <stdint.h>

namespace rfs {

/* ── 存储预算（世界锁对象必须装得下）──────────────────────────────── */
inline constexpr uint32_t rfs_lock_storage_bytes = 128;
inline constexpr uint8_t  rfs_lock_storage_align_log2 = 6;      /* 64 B */
inline constexpr uint64_t rfs_lock_storage_align = 1ull << rfs_lock_storage_align_log2;

/* ── 存储（不透明；世界就地构造自己的锁类型）────────────────────── */
struct rfs_mutex;
struct rfs_rwlock;

/* ── 世界钩子：每个镜像恰好链接一份实现 ─────────────────────────── */
void rfs_mutex_init(rfs_mutex& m);
void rfs_mutex_destroy(rfs_mutex& m);
void rfs_mutex_lock(rfs_mutex& m);
bool rfs_mutex_try_lock(rfs_mutex& m);
void rfs_mutex_unlock(rfs_mutex& m);

void rfs_rwlock_init(rfs_rwlock& l);
void rfs_rwlock_destroy(rfs_rwlock& l);
void rfs_rwlock_lock(rfs_rwlock& l);            /* 写锁 */
void rfs_rwlock_unlock(rfs_rwlock& l);
void rfs_rwlock_lock_shared(rfs_rwlock& l);     /* 读锁 */
void rfs_rwlock_unlock_shared(rfs_rwlock& l);

/* 存储 + 成员方法（方法只转发到世界钩子，调用点保持 std::mutex 的形状）。 */
struct alignas(rfs_lock_storage_align) rfs_mutex {
    unsigned char st[rfs_lock_storage_bytes];

    void init()            { rfs_mutex_init(*this); }
    void destroy()         { rfs_mutex_destroy(*this); }
    void lock()            { rfs_mutex_lock(*this); }
    bool try_lock()        { return rfs_mutex_try_lock(*this); }
    void unlock()          { rfs_mutex_unlock(*this); }
};

struct alignas(rfs_lock_storage_align) rfs_rwlock {
    unsigned char st[rfs_lock_storage_bytes];

    void init()            { rfs_rwlock_init(*this); }
    void destroy()         { rfs_rwlock_destroy(*this); }
    void lock()            { rfs_rwlock_lock(*this); }
    void unlock()          { rfs_rwlock_unlock(*this); }
    void lock_shared()     { rfs_rwlock_lock_shared(*this); }
    void unlock_shared()   { rfs_rwlock_unlock_shared(*this); }
};

/* ── 自证 / 诊断 ────────────────────────────────────────────────────
 * rfs_lock_impl_name：本镜像链接的是哪份实现（"noop" / "kmutex" / "std"）。
 *   世界可以在自己的启动横幅里打出来，让「kernel 到底拿到的是不是真锁」
 *   成为一条日志，而不是靠看构建脚本。
 * rfs_lock_violations：no-op 世界累计的配平违规数（unlock 时深度为 0、
 *   destroy 时深度非 0）。真锁世界恒返回 0 —— 真锁的违规会以死锁/UB
 *   暴露，不需要这个计数。 */
const char* rfs_lock_impl_name();
uint64_t rfs_lock_violations();

/* ── RAII guard（不可拷贝）────────────────────────────────────────── */
class rfs_mutex_guard {
public:
    explicit rfs_mutex_guard(rfs_mutex& m) : m_(m) { m_.lock(); }
    ~rfs_mutex_guard() { m_.unlock(); }
    rfs_mutex_guard(const rfs_mutex_guard&) = delete;
    rfs_mutex_guard& operator=(const rfs_mutex_guard&) = delete;
private:
    rfs_mutex& m_;
};

class rfs_rwlock_shared {
public:
    explicit rfs_rwlock_shared(rfs_rwlock& l) : l_(l) { l_.lock_shared(); }
    ~rfs_rwlock_shared() { l_.unlock_shared(); }
    rfs_rwlock_shared(const rfs_rwlock_shared&) = delete;
    rfs_rwlock_shared& operator=(const rfs_rwlock_shared&) = delete;
private:
    rfs_rwlock& l_;
};

class rfs_rwlock_unique {
public:
    explicit rfs_rwlock_unique(rfs_rwlock& l) : l_(l) { l_.lock(); }
    ~rfs_rwlock_unique() { l_.unlock(); }
    rfs_rwlock_unique(const rfs_rwlock_unique&) = delete;
    rfs_rwlock_unique& operator=(const rfs_rwlock_unique&) = delete;
private:
    rfs_rwlock& l_;
};

} // namespace rfs
