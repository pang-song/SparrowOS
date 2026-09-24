#pragma once
// ════════════════════════════════════════════════════════════════
// kshell_v2_help.h —— 命令【中文帮助文本】的存放契约
//
// 定位：命令的“怎么用”文本与命令注册（红黑树）解耦，集中放一份内容表；
//   注册时按 name 回填进 kshell_v2_cmd_t 的 usage/detail 指针（见 kshell_v2.cpp
//   command_register），于是红黑树节点自带帮助信息，`help <命令名>` 一查即得。
//
// 文本格式约定（写内容的人守）：
//   · 纯 UTF-8 中文；`usage`/`detail` 均可多行，行间用 '\n' 分隔；
//   · 每行**自带缩进**（正文缩进由调用方再补两空格，这里只写内容）；
//   · 单行务必 < 512 字节（打印按行拆 record，超长会截断）；
//   · 不需要转义 '%'——打印一律走 "%s" 参数位，不会被当格式符。
//
// 命名：两条腿（表批量 / 动态单条）注册的命令共用此表；表里没有 → usage/detail
//   保持 nullptr，`help <cmd>` 会显示“暂无详细说明”。
// ════════════════════════════════════════════════════════════════

struct kshell_v2_help_t
{
    const char* name;     // 命令名（与注册名逐字节一致）
    const char* usage;    // 用法（调用形式 / 参数 / 示例），可多行
    const char* detail;   // 详细说明（语义 / 行为 / 注意 / 危险点），可多行
};

// 按命令名查帮助文本；未收录返回 nullptr。线性扫描（命令数 ~40，非热点）。
const kshell_v2_help_t* kshell_v2_help_lookup(const char* name);

// 全表只读视图 + 条数（供自检 / 未来 help --all 用）。
const kshell_v2_help_t* kshell_v2_help_table(unsigned* count);
