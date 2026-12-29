#include "abi/base_types.h"
#include "util/lock.h"
#include "arch/x86_64/cpuid_intel.h"
static inline void cpu_relax()
{
#if defined(__x86_64__) || defined(__i386__)
        __asm__ __volatile__("pause" ::: "memory");
#elif defined(__aarch64__)
        __asm__ __volatile__("yield" ::: "memory");
#else
        __asm__ __volatile__("" ::: "memory");
#endif
}
static inline u64 read_rflags()
{
    u64 rflags;
    asm volatile("pushfq; popq %0" : "=r"(rflags) :: "memory");
    return rflags;
}
static inline bool get_if_enable_accept_interrupt(){
    
#if defined(__x86_64__) || defined(__i386__)
    return bool(read_rflags() & (1ull << 9));
#endif
}
static inline void disable_interrupts()
{
    asm volatile("cli" ::: "memory");
}
static inline void enable_interrupts()
{
    asm volatile("sti" ::: "memory");
}
static inline void restore_interrupts(const lock_flags& flags)
{
    if (flags.if_enable_accept_interrupt) {
        enable_interrupts();
    } else {
        disable_interrupts();
    }
}
void spinlock_cpp_t::lock()
{
    while (__atomic_test_and_set(&status, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&status, __ATOMIC_RELAXED) == LOCKED) {
            cpu_relax();
        }
    }
}

bool spinlock_cpp_t::is_locked()
{
    return __atomic_load_n(&status, __ATOMIC_RELAXED) == LOCKED;
}

void spinlock_cpp_t::unlock()
{
    __atomic_clear(&status, __ATOMIC_RELEASE);
}

constexpr lock_flags DISABLE_INTERRUPT_FLAG=lock_flags{.if_enable_accept_interrupt=false};
spinlock_interrupt_about_guard::spinlock_interrupt_about_guard(spinlock_cpp_t& lock)
    : lock_ref(lock)
{
    // 先关中断再拿锁：否则存在"已持锁但中断仍开"的窗口，同核中断重入同一把
    // 自旋锁会自旋等待自己（普通自旋锁不按 CPU 认主，无法放行）→ 自死锁。
    flag.if_enable_accept_interrupt=get_if_enable_accept_interrupt();
    #ifdef KERNEL_MODE
    disable_interrupts();
    #endif
    lock_ref.lock();
}

spinlock_interrupt_about_guard::~spinlock_interrupt_about_guard()
{
    lock_ref.unlock();
    #ifdef KERNEL_MODE
    if(flag.if_enable_accept_interrupt){
        enable_interrupts();
    }else{
        disable_interrupts();
    }
    #endif
}

bool trylock_cpp_t::try_lock()
 {
        return !__atomic_test_and_set(&status, __ATOMIC_ACQUIRE);
}

    void trylock_cpp_t::unlock()
    {
        __atomic_clear(&status, __ATOMIC_RELEASE);
    }

void spintrylock_cpp_t::lock()
{
    while (__atomic_test_and_set(&status, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&status, __ATOMIC_RELAXED) == LOCKED) {
            cpu_relax();
        }
    }
}

bool spintrylock_cpp_t::try_lock()
{
    return !__atomic_test_and_set(&status, __ATOMIC_ACQUIRE);
}

void spintrylock_cpp_t::unlock()
{
    __atomic_clear(&status, __ATOMIC_RELEASE);
}
// 读锁实现
void spinrwlock_cpp_t::read_lock() {
    readlock.lock();      // 保存原始IF并关中断
    readers++;
    if (readers == 1) {
        // 第一个读者需要获取写锁
        writelock.lock();
    }
    readlock.unlock(); // 保持中断关闭
}

// 读解锁实现  
void spinrwlock_cpp_t::read_unlock() {

    readlock.lock();      // 保护readers计数器(不中断恢复)
    readers--;
    if (readers == 0) {
        // 最后一个读者释放写锁
        writelock.unlock();
    }
    readlock.unlock();
}

// 写锁实现
void spinrwlock_cpp_t::write_lock() {
    writelock.lock();     // 直接获取写锁
}

// 写解锁实现
void spinrwlock_cpp_t::write_unlock() {
    writelock.unlock();   // 直接释放写锁
}
spinrwlock_interrupt_about_read_guard::spinrwlock_interrupt_about_read_guard(spinrwlock_cpp_t& lock)
    : lock_ref(lock)
{
    flag.if_enable_accept_interrupt=get_if_enable_accept_interrupt();
    #ifdef KERNEL_MODE
    disable_interrupts();
    #endif
    lock_ref.read_lock();
}

spinrwlock_interrupt_about_read_guard::~spinrwlock_interrupt_about_read_guard()
{
    lock_ref.read_unlock();
    #ifdef KERNEL_MODE
    if(flag.if_enable_accept_interrupt){
        enable_interrupts();
    }else disable_interrupts();
    #endif
}

spinrwlock_interrupt_about_write_guard::spinrwlock_interrupt_about_write_guard(spinrwlock_cpp_t& lock)
    : lock_ref(lock)
{
    flag.if_enable_accept_interrupt=get_if_enable_accept_interrupt();
    #ifdef KERNEL_MODE
    disable_interrupts();
    #endif
    lock_ref.write_lock();
}

spinrwlock_interrupt_about_write_guard::~spinrwlock_interrupt_about_write_guard()
{
    lock_ref.write_unlock();
    #ifdef KERNEL_MODE
    if(flag.if_enable_accept_interrupt){
        enable_interrupts();
    }else disable_interrupts();
    #endif
}
interrupt_guard::interrupt_guard()
{
    this->if_enable_accept_interrupt=get_if_enable_accept_interrupt();
    disable_interrupts();
}
interrupt_guard::~interrupt_guard()
{
    if(if_enable_accept_interrupt){
        enable_interrupts();
    }else{
        disable_interrupts();
    }
}
enable_interrupt_guard::enable_interrupt_guard()
{
    this->if_enable_accept_interrupt=get_if_enable_accept_interrupt();
    enable_interrupts();
}
enable_interrupt_guard::~enable_interrupt_guard()
{
    if(if_enable_accept_interrupt){
        enable_interrupts();
    }else{
        disable_interrupts();
    }
}
bool local_irq_enabled()
{
    return get_if_enable_accept_interrupt();
}
spintrylock_spin_guard::spintrylock_spin_guard(spintrylock_cpp_t &lock)
    : lock_ref(lock)
{
    lock_ref.lock();
}
spintrylock_spin_guard::~spintrylock_spin_guard()
{
    lock_ref.unlock();
}
spintrylock_try_guard::spintrylock_try_guard(spintrylock_cpp_t *lock)
    : lock_ref(nullptr)
{
    if (lock && lock->try_lock()) {
        lock_ref = lock;
    }
}
bool spintrylock_try_guard::is_locked() const
{
    return lock_ref;
}
spintrylock_try_guard::~spintrylock_try_guard()
{
    if(lock_ref){
        lock_ref->unlock();
    }
}
spintrylock_spin_interrupt_about_guard::spintrylock_spin_interrupt_about_guard(spintrylock_cpp_t &lock)
    : lock_ref(lock)
{
    // 先关中断再等锁：持这组锁的调用方（堆分配 / 释放）随时可能被同核中断
    // 打断，而中断里同样会走 kfree → 同一把锁。
    flag.if_enable_accept_interrupt=get_if_enable_accept_interrupt();
    #ifdef KERNEL_MODE
    disable_interrupts();
    #endif
    lock_ref.lock();
}
spintrylock_spin_interrupt_about_guard::~spintrylock_spin_interrupt_about_guard()
{
    lock_ref.unlock();
    #ifdef KERNEL_MODE
    if(flag.if_enable_accept_interrupt){
        enable_interrupts();
    }else{
        disable_interrupts();
    }
    #endif
}
spintrylock_try_interrupt_about_guard::spintrylock_try_interrupt_about_guard(spintrylock_cpp_t *lock)
    : lock_ref(nullptr)
{
    // try 失败也保持关中断到析构：调用方紧接着会去试下一把锁（同一轮扫描），
    // 中途开中断只会让"扫描到拿锁"这段重新变成可被打断的窗口。
    flag.if_enable_accept_interrupt=get_if_enable_accept_interrupt();
    #ifdef KERNEL_MODE
    disable_interrupts();
    #endif
    if (lock && lock->try_lock()) {
        lock_ref = lock;
    }
}
bool spintrylock_try_interrupt_about_guard::is_locked() const
{
    return lock_ref;
}
spintrylock_try_interrupt_about_guard::~spintrylock_try_interrupt_about_guard()
{
    if(lock_ref){
        lock_ref->unlock();
    }
    #ifdef KERNEL_MODE
    if(flag.if_enable_accept_interrupt){
        enable_interrupts();
    }else{
        disable_interrupts();
    }
    #endif
}