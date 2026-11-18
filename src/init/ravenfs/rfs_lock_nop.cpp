/**
 * rfs_lock_nop.cpp — RavenFS 锁的「单线程独舞」实现（init.elf / panic.elf）
 *
 * ══════════════════════════════════════════════════════════════════════
 * 定位
 * ══════════════════════════════════════════════════════════════════════
 *   init.elf 与 panic.elf 都只跑一个执行流：init 是 BSP 独舞、panic 是停机
 *   取证；没有第二个线程会并发进入 RavenFS。所以这里的 lock/unlock 不提供
 *   任何互斥，只做两件不花钱的事：
 *     1. **配平计数**：unlock 时深度已是 0、destroy 时深度非 0，都记违规。
 *        空锁最容易吞掉的就是「unlock 不配对」这类 bug —— 在真锁世界会死锁 /
 *        UB，在 no-op 世界会静默通过，所以必须留下计数器。
 *     2. **自证**：rfs_lock_impl_name() 返回 "noop"，世界可以在启动横幅里
 *        打出来，让「这个镜像拿到的不是真锁」成为一条日志。
 *
 * ══════════════════════════════════════════════════════════════════════
 * 为什么这个 .cpp 不在 ravenfs_module 里
 * ══════════════════════════════════════════════════════════════════════
 *   kernel.elf 同时链接 ravenfs_module 与 rfs_kshell_module；如果把本文件放进
 *   ravenfs_module，kernel 就会同时拿到 no-op 与 kmutex 两份定义（重复符号）。
 *   所以它由 init.elf / panic.elf 两个 executable 各自把自己的副本编进去：
 *   同一份源码、两个镜像、各自一个 .o。
 */
#include <stdint.h>

#include "init/ravenfs/rfs_lock.h"

namespace rfs {
namespace {

/* no-op 锁的全部状态：进 storage 的一块 16 B。 */
struct nop_state {
    uint64_t depth;        /* 当前「持有」深度 */
    uint64_t violations;   /* 本对象上 unlock 时 depth 已为 0 的次数 */
};

static_assert(sizeof(nop_state) <= rfs_lock_storage_bytes,
              "nop_state 超出 rfs 锁存储预算");

uint64_t g_violations = 0;   /* 全世界的配平违规累计（destroy 时 depth != 0 也计入） */

inline nop_state* state_of(void* p)
{
    return static_cast<nop_state*>(p);
}

inline void reset(void* p)
{
    /* nop_state 是隐式生存期类型：对原始字节做一次聚合赋值即可开始其生存期。 */
    *state_of(p) = nop_state{0, 0};
}

/* mutex 与 rwlock 的 no-op 状态同形，释放侧的配平检查共用这一份。 */
inline void release(void* p)
{
    nop_state* s = state_of(p);
    if (s->depth == 0) {
        ++s->violations;
        ++g_violations;
        return;
    }
    --s->depth;
}

} // namespace

/* ── mutex ───────────────────────────────────────────────────────────── */
void rfs_mutex_init(rfs_mutex& m) { reset(m.st); }

void rfs_mutex_destroy(rfs_mutex& m)
{
    nop_state* s = state_of(m.st);
    if (s->depth != 0) ++g_violations;
}

void rfs_mutex_lock(rfs_mutex& m) { ++state_of(m.st)->depth; }

bool rfs_mutex_try_lock(rfs_mutex& m)
{
    ++state_of(m.st)->depth;      /* 单执行流：永远抢得到 */
    return true;
}

void rfs_mutex_unlock(rfs_mutex& m) { release(m.st); }

/* ── rwlock ──────────────────────────────────────────────────────────── */
void rfs_rwlock_init(rfs_rwlock& l) { reset(l.st); }

void rfs_rwlock_destroy(rfs_rwlock& l)
{
    nop_state* s = state_of(l.st);
    if (s->depth != 0) ++g_violations;
}

void rfs_rwlock_lock(rfs_rwlock& l) { ++state_of(l.st)->depth; }
void rfs_rwlock_unlock(rfs_rwlock& l) { release(l.st); }

void rfs_rwlock_lock_shared(rfs_rwlock& l) { ++state_of(l.st)->depth; }
void rfs_rwlock_unlock_shared(rfs_rwlock& l) { release(l.st); }

/* ── 自证 / 诊断 ─────────────────────────────────────────────────────── */
const char* rfs_lock_impl_name() { return "noop"; }

uint64_t rfs_lock_violations() { return g_violations; }

} // namespace rfs
