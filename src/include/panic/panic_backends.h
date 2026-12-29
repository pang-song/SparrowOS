#pragma once
#include "abi/base_types.h"

// ════════════════════════════════════════════════════════════════
// panic 世界的内置日志后端（每个后端一个 TU，自己适配介质）
//
// 通用契约：
//   · 后端只实现「字节 → 介质」，不做格式化（格式化统一在 panic_log::printk
//     里走 klog::vprintkv2）；
//   · 后端在 attach 之后随 panic 全程存活：不注销、不重试、不回到调用方
//     "报告失败"——panic 现场没有第二套降级路径；
//   · 后端自带介质适配（例如串口要 CRLF，就把 '\n' 扩成 "\r\n"），
//     调用点只写 '\n'。
//
// 已实现：
//   · 串口（16550 轮询，三端共用 serial_module）—— panic_serial_backend_attach
//
// 预留（未实现，加后端时新增 TU + 在这里声明，不动 panic_log 核心）：
//   · GOP 文本控制台（需要字形/滚动，panic 世界要自带最小渲染）
//   · pstore / vmcore 分块落盘（需要块设备与写缓冲，先等 panic 世界有驱动）
// ════════════════════════════════════════════════════════════════

// COM1 / 16550 轮询串口。基址由 panic_main 从 bbs->COM1_port_addr 定格
// （serial_set_base_port + serial_port_init）之后再 attach；基址 0 时后端
// 全程静默（serial 模块逐调用判定，不用在这里再判一次）。
void panic_serial_backend_attach();

// GOP 文本控制台（复用 kernel 的 shell_screen_t + RawFB_t，不另造渲染器）。
//
//   bbs  : init 预填的黑板（screen 几何 / gop 映射 / 字库两块 PA / arena）
//   vbase: panic 世界物理访问窗口基址 —— 由 panic_main 从 bbs 的
//          panic_img_paddr_access_window.vbase() 推导后传进来（当前恒等 = 0）
//          所有 PA 一律按 `vbase + pa` 合成访问地址。
//
// 返回 false = 屏幕不可用，原因分三类（且都已在串口留下 init 侧证据）：
//   · 几何/像素格式不支持（BitMask/BltOnly 无法直接写像素）；
//   · 字库没交接成功，或结构探针不认（符号指错位置时宁可不出字）；
//   · arena 放不下一行文字（矩阵是滚动重绘的依据，没有它就画不了）。
// 任何情况下都不影响 panic.elf 继续用串口输出。
struct panic_bbs_t;
bool panic_screen_backend_attach(const panic_bbs_t* bbs, u64 vbase);
