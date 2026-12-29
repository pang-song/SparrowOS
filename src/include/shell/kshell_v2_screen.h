#pragma once
#include "abi/base_types.h"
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

// ── 脚本前端复用的「原始文本通道」──
// 屏幕前端的 emit_one_run 只能吃 exec_log_slice（带 seq/ts/level 前缀）；收尾审查
// （SCRIPT_FRONTEND_DRAFT.md §6.2）要倒的是内存仓里的平铺文本，没有切片。
// 本函数把一段文本直接写进屏幕前端的主游标（'\n' 正常换行）。
// 返回 false = 屏幕前端尚未就绪（脚本前端据此把该端口降级为"不打印"）。
bool kshell_v2_screen_puts(const char* text, u32 len);

// ── 实体机缺 i8042：霸屏提示并停机（不返回）──
// 触发条件由选择链判定：bare metal + !i8042_present + 本应落 SCREEN + GOP 可用。
// 不走键盘前端工厂（它的 !i8042_present 门会直接失败），直接组装 shell_screen_t，
// 清屏后打印中英双语提示，broadcast_halt() 停其它 CPU，BSP cli; hlt。
// 不打印 panic 现场、不重启；机器停在提示画面等用户长按电源键。
[[noreturn]] void kshell_v2_screen_no_keyboard_halt(void);
