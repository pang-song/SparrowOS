#pragma once

/* 供 main.cpp 与 tls_vars.cpp 共享的 thread_local 变量声明 + 计数探针。 */

struct TlObj {
    int v;
    TlObj();
    ~TlObj();
};

extern thread_local unsigned long g_tl_tdata;
extern thread_local unsigned long g_tl_tbss;
extern thread_local unsigned long g_tl_tbss_arr[4];
extern thread_local TlObj g_tl_obj;

extern "C" unsigned long g_tl_ctor_count;
extern "C" unsigned long g_tl_dtor_count;
