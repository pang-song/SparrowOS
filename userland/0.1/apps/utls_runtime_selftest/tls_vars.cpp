/*
 * utls_runtime_selftest/tls_vars.cpp —— 第二翻译单元的 TLS 模板与探针
 *
 * 与 main.cpp 分开编译，校准跨 TU 的 .tdata/.tbss 合并与 tpoff 偏移；
 * 同时验证 GCC 对「带构造/析构的 thread_local」生成的 __tls_init /
 * __cxa_thread_atexit 契约在本运行时可用。
 */

#include "tls_vars.h"

// 共享计数器（普通 .bss，所有线程原子累加）。
unsigned long g_tl_ctor_count = 0;
unsigned long g_tl_dtor_count = 0;

TlObj::TlObj() : v(42)
{
    __atomic_fetch_add(&g_tl_ctor_count, 1, __ATOMIC_SEQ_CST);
}

TlObj::~TlObj()
{
    __atomic_fetch_add(&g_tl_dtor_count, 1, __ATOMIC_SEQ_CST);
}

// .tdata：非零初值；.tbss：零初值；TlObj 带非平凡构造/析构。
thread_local unsigned long g_tl_tdata = 0x1122334455667788UL;
thread_local unsigned long g_tl_tbss;
thread_local unsigned long g_tl_tbss_arr[4];
thread_local TlObj g_tl_obj;
