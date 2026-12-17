#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * userland/0.1/include/user_sync.h — 0.1 线程同步原语（内部 API）
 *
 * 设计依据：Docs/SparrowOS_user_call/userland_runtime_wheels_draft.md §5.3
 * （2026-12-17 设计方拍板，§8-6）。
 *
 * 归属与边界：
 *   · 仅作 0.1+ 内部 API，**不冻结 ABI**，结构体字段布局允许演进；
 *   · 零初始化可用（所有 futex 字初始 0 = 未初始化/空闲/无等待者），
 *     不分配内存，不引入全局构造；
 *   · 全部基于 user_futex_wait/user_futex_wake 与 __atomic_*；所有 futex
 *     字 `alignas(8)`（内核要求 8 字节对齐 64 位 futex 字）；
 *   · 等待循环处理 -EAGAIN（谓词已变，重查）与超时边界，不丢唤醒。
 *
 * 超时约定（u_cond_timedwait / u_sem_timedwait）：
 *   · timeout_us == 0 约定为**无限等待**（与底层 futex wake_off_us=0 一致）；
 *   · 超时返回值：u_cond_timedwait 0 = 被信号/广播唤醒（含等待前已满足），
 *     -ETIMEDOUT = 超时，其他负 errno 透传；u_sem_timedwait 0 = 取到计数，
 *     -ETIMEDOUT = 超时，其他负 errno 透传。
 *   · 超时是相对微秒；因无 clock_gettime，被虚假唤醒后重试沿用同一超时值
 *     （可能拉长实际总等待，不会提前返回错误）。
 * ──────────────────────────────────────────────────────────────────────── */

#include "user_runtime.h"        /* ABI 常量/基础类型（errno 宏由调用方另 include） */

typedef struct u_mutex {
    alignas(8) unsigned long state;   /* 0=空闲 1=已锁无等待 2=已锁有等待 */
} u_mutex;

typedef struct u_cond {
    alignas(8) unsigned long seq;     /* 单调序列号，防丢唤醒 */
} u_cond;

typedef struct u_sem {
    alignas(8) unsigned long count;   /* 可用计数 */
} u_sem;

typedef struct u_barrier {
    alignas(8) unsigned long gen;     /* 当前轮次代数（futex 字） */
    alignas(8) unsigned long arrived; /* 本轮已到达线程数 */
    unsigned long total;              /* 每轮参与线程数（init 写入） */
} u_barrier;

#ifdef __cplusplus
extern "C" {
#endif

/* u_mutex：init 置空闲；lock 快速路径无竞争一次 CAS 取锁，竞争时 futex
 * 睡眠；unlock 按需 wake（仅当有等待者）。静态零初始化等价 init。 */
void u_mutex_init(u_mutex* m);
void u_mutex_lock(u_mutex* m);
void u_mutex_unlock(u_mutex* m);

/* u_cond：必须持 m 调用 wait/timedwait；内部先释放 m 再按序列号 futex
 * 等待（序列号变化即唤醒，signal/broadcast 之前发生的唤醒不会丢），醒来
 * 重新获取 m 后返回。signal 唤醒至少一个等待者，broadcast 唤醒全部。
 * u_cond_timedwait 返回：0=被唤醒，-ETIMEDOUT=超时，其他负 errno。 */
void u_cond_init(u_cond* c);
void u_cond_wait(u_cond* c, u_mutex* m);
int  u_cond_timedwait(u_cond* c, u_mutex* m, unsigned long timeout_us);
void u_cond_signal(u_cond* c);
void u_cond_broadcast(u_cond* c);

/* u_sem：init 设置初始计数；wait 阻塞直到取到计数；post 加一并唤醒；
 * u_sem_timedwait 返回 0=取到，-ETIMEDOUT=超时，其他负 errno。
 * 零初始化相当于 init(0)（但在等待前仍应 init 明确初值）。 */
void u_sem_init(u_sem* s, unsigned count);
void u_sem_wait(u_sem* s);
void u_sem_post(u_sem* s);
int  u_sem_timedwait(u_sem* s, unsigned long timeout_us);

/* u_barrier：init(n) 设定每轮参与数（n==0 按 1 处理）；wait 阻塞到本轮
 * 全员到达后一起放行，多轮复用（代数递增 + futex 睡眠，不忙转）。
 * void 返回：内部若遇到底层 futex 非法错误（正常情况下不会，字已 8B
 * 对齐且地址有效）仍继续重试谓词，不提前放行；调用方参数错误（如 n==0、
 * 未 init 的 zero barrier 使用）不在定义域内。 */
void u_barrier_init(u_barrier* b, unsigned n);
void u_barrier_wait(u_barrier* b);

#ifdef __cplusplus
}
#endif
