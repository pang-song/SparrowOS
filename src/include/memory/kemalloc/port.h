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

// 一段由移植层拥有的连续物理页块（可能被对齐放大）。
struct page_block {
    void* base;
    size_t bytes;
};

// 分配 `bytes` 字节、至少 `align_log2` 对齐的页块；失败返回 nullptr。
// 成功返回的块必须原样传给 free_pages(base, bytes)。
void* alloc_pages(size_t bytes, uint8_t align_log2);
void free_pages(void* base, size_t bytes);

// 反查 `ptr` 所在的页块。核心用它把任意地址映射回 slab 基址与其长度。
// 不属于任何由本移植层分配的页块时返回 false，并保持 out 不变。
bool locate_pages(void* ptr, page_block& out);

// 单调时钟（微秒）。Phase 1 未使用，预留给 sweeper/老化。
uint64_t now_us();

// 当前执行流的 cpu id。宿主侧是线程固定 slot（见 wbs §1.2）。
uint32_t cpu_id();

// 关中断并返回旧状态令牌；irq_restore 还原。宿主为 no-op。
uint64_t irq_save();
void irq_restore(uint64_t token);

// 不可恢复错误：内核 panic_v2，宿主打印后 abort。
[[noreturn]] void fatal(const char* msg);

// 诊断输出（非契约，允许宿主侧写 stderr）。
void log(const char* msg);

}  // namespace os
}  // namespace kemalloc
