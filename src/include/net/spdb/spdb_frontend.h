#pragma once
/**
 * spdb_frontend.h — SpDB 以太网 kshell 前端工厂入口
 *
 * 实现见 `src/net/spdb/spdb_frontend.cpp`。工厂在 kthread_ymir 的
 * `spawn_kshell_frontend()` 里同步执行（线程上下文，允许睡眠），首次调用
 * 做一次性构造：boot.cfg 三键校验 → 装配上电 → RX sink 注册 →
 * hello 握手 → 填静态 frontend。成功缓存指针、失败缓存 nullptr。
 */
#include "shell/kshell_v2.h"

const kshell_v2_frontend* kshell_v2_spdb_frontend();
