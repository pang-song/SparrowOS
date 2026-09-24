#pragma once
#include "shell/kshell_v2.h"   // kshell_v2_frontend

// ════════════════════════════════════════════════════════════════
// kshell_v2_screen —— kshell_v2 的 SCREEN（键鼠 + 屏幕）前端工厂
//
// 规格权威：Docs/kshell_v2/SCREEN_FRONTEND_SPEC.md（实现与之不符 → 先改文档再改代码）。
//
// 组装自包含（ymir 只管 spawn）：工厂一次性完成
//   ShellScreen 构造（主 FB）→ head 分割（5 行错误区）→ read_seq 对齐 publish
//   → 静态前端填充（in_ctx == out_ctx，单 io_ctx，见规格 §0）。
// 能力不济（无主 FB / 无键盘 / 几何装不下一个字）→ 返回 nullptr，
//   由选择链（kshell_v2_frontends.cpp）自动降级。
// 生命周期：静态对象，活得比 kshell 线程久。
// ════════════════════════════════════════════════════════════════
const kshell_v2_frontend* kshell_v2_screen_frontend(void);
