/**
 * rfs_lock_kernel.cpp — RavenFS 锁的 kernel.elf 实现（kmutex / krwlock）
 *
 * ══════════════════════════════════════════════════════════════════════
 * 契约
 * ══════════════════════════════════════════════════════════════════════
 *   god 里的 `std::mutex` / `std::shared_mutex` 在这里对位成
 *   `Scheduler/sleep_sync.h` 的 `kmutex` / `krwlock`：
 *     · 可睡眠（线程态长临界区，内含堆分配）；
 *     · FIFO 严格交接、读者批唤醒、不惊群；
 *     · kmutex::try_lock 正好对上 router 的「忙则换片」。
 *
 *   存储由 rfs_lock.h 的 rfs_mutex / rfs_rwlock 内联给，本 TU 在这一块字节上
 *   就地构造内核锁。预算 static_assert 在这里 —— 将来 kmutex/krwlock 长大
 *   会让 **kernel.elf 编译期红**，而不是运行期把对象截断。
 *
 *   锁序与上下文纪律不因本文件而变：见 Docs/LockDiscipline.md §3.5，
 *   入口只允许线程上下文（kshell / VFS 线程），禁止 IRQ / IPI / #PF 进入。
 */
#include "abi/base_types.h"
#include <new>

#include "init/ravenfs/rfs_lock.h"
#include "Scheduler/sleep_sync.h"

static_assert(sizeof(kmutex) <= rfs::rfs_lock_storage_bytes,
              "kmutex 超出 rfs 锁存储预算：改 rfs_lock.h 预算或换实现");
static_assert(alignof(kmutex) <= rfs::rfs_lock_storage_align,
              "kmutex 对齐超出 rfs 锁存储预算");
static_assert(sizeof(krwlock) <= rfs::rfs_lock_storage_bytes,
              "krwlock 超出 rfs 锁存储预算：改 rfs_lock.h 预算或换实现");
static_assert(alignof(krwlock) <= rfs::rfs_lock_storage_align,
              "krwlock 对齐超出 rfs 锁存储预算");

namespace rfs {
namespace {

inline kmutex* as_mutex(rfs_mutex& m)
{
    return reinterpret_cast<kmutex*>(m.st);
}

inline krwlock* as_rwlock(rfs_rwlock& l)
{
    return reinterpret_cast<krwlock*>(l.st);
}

} // namespace

void rfs_mutex_init(rfs_mutex& m) { new (m.st) kmutex(); }
void rfs_mutex_destroy(rfs_mutex& m) { as_mutex(m)->~kmutex(); }
void rfs_mutex_lock(rfs_mutex& m) { as_mutex(m)->lock(); }
bool rfs_mutex_try_lock(rfs_mutex& m) { return as_mutex(m)->try_lock(); }
void rfs_mutex_unlock(rfs_mutex& m) { as_mutex(m)->unlock(); }

void rfs_rwlock_init(rfs_rwlock& l) { new (l.st) krwlock(); }
void rfs_rwlock_destroy(rfs_rwlock& l) { as_rwlock(l)->~krwlock(); }
void rfs_rwlock_lock(rfs_rwlock& l) { as_rwlock(l)->lock(); }
void rfs_rwlock_unlock(rfs_rwlock& l) { as_rwlock(l)->unlock(); }
void rfs_rwlock_lock_shared(rfs_rwlock& l) { as_rwlock(l)->lock_shared(); }
void rfs_rwlock_unlock_shared(rfs_rwlock& l) { as_rwlock(l)->unlock_shared(); }

const char* rfs_lock_impl_name() { return "kmutex/krwlock"; }

/* 真锁的违规会以死锁 / UB 暴露，不需要 no-op 世界那套配平计数。 */
u64 rfs_lock_violations() { return 0; }

} // namespace rfs
