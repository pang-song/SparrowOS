#pragma once
#include "shell/kshell_v2.h"

// ════════════════════════════════════════════════════════════════
// kshell_v2_script —— kshell_v2 的 SCRIPT（initramfs 顺序脚本）前端工厂
//
// 规格权威：Docs/kshell_v2/SCRIPT_FRONTEND_DRAFT.md（草案；先改文档再改代码）。
//
// 定位：把 initramfs 里的一份纯顺序脚本当成"不需要人"的 shell 前端来跑。
//   · 语法只有"一行一条命令"：无变量 / 分支 / 循环 / 引号 / 续行；
//   · 每行原样交给核心词法器，行号通过 frontend.position 插桩进切片；
//   · 每条命令的整片 exec_log_slice 进内存日志仓（有上限、按 run 整段淘汰），
//     并按 kshell.script.echo 单选一个端口实时镜像；
//   · 收尾（on_end）：##SCRIPT_DONE## → 可选审查窗口 → log flush（两种终局都执行）
//     → finish==RESET 时再 reset（真机 NONE 被强制改判 RESET）。
//
// 能力不济（路径空 / 资产缺失 / initramfs 里查不到）→ 返回 nullptr，
// 由选择链（kshell_v2_frontends.cpp）自动降级。
//
// 幂等：成功一次即缓存指针，失败也缓存（脚本不会在运行期凭空出现）。
// 生命周期：静态 ctx，活得比 kshell 线程久。
// ════════════════════════════════════════════════════════════════
const kshell_v2_frontend* kshell_v2_script_frontend(void);
