#pragma once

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
