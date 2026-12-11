#pragma once

// kemalloc 薄移植层（对标 jemalloc `ehooks`）。
//
// 纪律（wbs §1.1）：
//   * 核心 TU 只依赖本头与 <stdint.h>/<stddef.h>，不得 include 内核私有头；
//   * 平台差异全部收敛到 `kemalloc::os::`，核心 TU 里不出现 #ifdef；
//   * 本头本身是移植层的一部分，允许按构建目标给出不同的 lock_t 存储布局。
//
// 两个编译目标：
//   - 内核：默认分支（无宏），lock_t 存储 16 字节，由 port_kernel.cpp 在其上
//     构造 spintrylock_cpp_t；页后端接 FreePagesAllocator。
//   - 宿主：定义 KEMALLOC_HOST_PORT，lock_t 存储一个指向 pthread_mutex_t 的
//     指针；页后端接 posix_memalign/free。
//
// 锁纪律：核心调用顺序固定为 irq_save() -> lock.acquire() ... lock.release()
// -> irq_restore()（内核侧即「先关中断、再上锁」）。移植层只实现单把锁的
// 语义，不负责 irq。

#include <stddef.h>
#include <stdint.h>

namespace kemalloc {
namespace os {

// 不透明锁载体。核心只把它当值类型放在 BSS，enable() 时 lock_init()。
// 存储布局按目标不同（见文件头），但核心永远看不到内部。
struct lock_t {
    alignas(8) unsigned char storage[24];
};

// 必须在任何 acquire 之前调用一次；对同一 lock_t 重复初始化是调用方错误。
void lock_init(lock_t& lock);
void lock_acquire(lock_t& lock);
void lock_release(lock_t& lock);
bool lock_try_acquire(lock_t& lock);

// 分配 `bytes` 字节、至少 `align_log2` 对齐的页块；失败返回 nullptr。
// 成功返回的块必须原样传给 free_pages(base, bytes)。
// 地址 -> slab/extent 的映射由核心 pagemap 维护，移植层不再做地址登记。
void* alloc_pages(size_t bytes, uint8_t align_log2);
void free_pages(void* base, size_t bytes);

// 单调时钟（微秒）。
uint64_t now_us();

// 线程（sweeper 用）。
//   宿主：pthread_create（out 非空时可 join，否则 detached）。
//   内核：creat_kthread；out 置空（内核线程不提供 join，常驻到系统结束）。
using thread_fn = void (*)(void*);
using thread_handle = void*;
bool thread_start(thread_fn fn, void* arg, const char* name, thread_handle* out);
void thread_join(thread_handle handle);

// 单槽事件（sweeper 定案 A：阻塞等信号，无周期、无超时）。
//   event_wake: ++seq，若有等待者则取槽并唤醒（内核走
//   block_if_equal_slot 的单槽 + bq_flush_pending 两段式）。
struct event_t {
    alignas(8) unsigned char storage[128];
};
void event_init(event_t& ev);
uint64_t event_seq(event_t& ev);
void event_wait(event_t& ev, uint64_t seen);  // 阻塞直到 seq != seen
void event_wake(event_t& ev);

// 睡眠原语仅保留给宿主/测试辅助；sweeper 不再使用周期 sleep。
void sleep_us(uint64_t us);

// 当前执行流的 cpu id。宿主侧是线程固定 slot（见 wbs §1.2）。
uint32_t cpu_id();

// 关中断并返回旧状态令牌；irq_restore 还原。宿主用线程本地假 IF 模拟
// （只为单测可观测嵌套语义；不真正屏蔽信号，约定测试不发信号）。
uint64_t irq_save();
void irq_restore(uint64_t token);
// 当前执行流的「关中断」状态（诊断/单测用）。
bool irq_disabled();

// 不可恢复错误：内核 panic_v2，宿主打印后 abort。
[[noreturn]] void fatal(const char* msg);

// 诊断输出（非契约，允许宿主侧写 stderr）。
void log(const char* msg);

}  // namespace os
}  // namespace kemalloc
