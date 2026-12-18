/**
 * rfs_lock_host.cpp — RavenFS 锁的宿主单测实现（std::mutex / std::shared_mutex）
 *
 * 与 god（ravenfs 用户态实现）逐类型对位：单测里跑的并发行为就是真实语义，
 * 所以 TSan 能看见真实的竞争。编译命令示例见各测试 TU 的文件头。
 *
 * 三个宿主测试（core / mt / image）都要链接本文件；漏了就是链接期未定义符号
 * —— 这正是「链接期钩子」想要的失败形态。
 */
#include <mutex>
#include <new>
#include <shared_mutex>

#include "init/ravenfs/rfs_lock.h"

static_assert(sizeof(std::mutex) <= rfs::rfs_lock_storage_bytes,
              "std::mutex 超出 rfs 锁存储预算");
static_assert(alignof(std::mutex) <= rfs::rfs_lock_storage_align,
              "std::mutex 对齐超出 rfs 锁存储预算");
static_assert(sizeof(std::shared_mutex) <= rfs::rfs_lock_storage_bytes,
              "std::shared_mutex 超出 rfs 锁存储预算");
static_assert(alignof(std::shared_mutex) <= rfs::rfs_lock_storage_align,
              "std::shared_mutex 对齐超出 rfs 锁存储预算");

namespace rfs {
namespace {

inline std::mutex* as_mutex(rfs_mutex& m)
{
    return reinterpret_cast<std::mutex*>(m.st);
}

inline std::shared_mutex* as_rwlock(rfs_rwlock& l)
{
    return reinterpret_cast<std::shared_mutex*>(l.st);
}

} // namespace

void rfs_mutex_init(rfs_mutex& m) { new (m.st) std::mutex(); }
void rfs_mutex_destroy(rfs_mutex& m) { as_mutex(m)->~mutex(); }
void rfs_mutex_lock(rfs_mutex& m) { as_mutex(m)->lock(); }
bool rfs_mutex_try_lock(rfs_mutex& m) { return as_mutex(m)->try_lock(); }
void rfs_mutex_unlock(rfs_mutex& m) { as_mutex(m)->unlock(); }

void rfs_rwlock_init(rfs_rwlock& l) { new (l.st) std::shared_mutex(); }
void rfs_rwlock_destroy(rfs_rwlock& l) { as_rwlock(l)->~shared_mutex(); }
void rfs_rwlock_lock(rfs_rwlock& l) { as_rwlock(l)->lock(); }
void rfs_rwlock_unlock(rfs_rwlock& l) { as_rwlock(l)->unlock(); }
void rfs_rwlock_lock_shared(rfs_rwlock& l) { as_rwlock(l)->lock_shared(); }
void rfs_rwlock_unlock_shared(rfs_rwlock& l) { as_rwlock(l)->unlock_shared(); }

const char* rfs_lock_impl_name() { return "std::mutex/std::shared_mutex"; }

uint64_t rfs_lock_violations() { return 0; }

} // namespace rfs
