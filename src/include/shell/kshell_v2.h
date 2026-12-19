#pragma once
/**
 * kshell_v2.h —— SparrowOS 内核 Shell（重构版）头文件【draft】
 *
 * ════════════════════════════════════════════════════════════════
 * 与老 kshell（shell/kshell.h）的关系：v1 已下线（2026-10 清退），
 * 本文件是唯一 shell。历史脉络（供考古，不必再改代码）：
 *   · 旧版 = 概念验证原型（i8042 键盘 + bsp_kout 直连，逻辑全揉在 core）；
 *   · 新版从零按【回调】重设：核心逻辑与【输入/输出手法】彻底解耦。
 *   · 只复用数据结构（line_t/token_t/RBTree…），逻辑全部重挂。
 * ════════════════════════════════════════════════════════════════
 *
 * 形态：**纯静态类**（无实例）。
 *   · 对外接口三组：main_loop（会话主循环）、stats()（只读计数器）、
 *     命令注册/注销（供"表批量"与"模块时代动态增删"两条腿）；
 *   · 其余一切（命令表红黑树、会话持久环、切片、解析缓冲…）全部 private。
 *
 * main_loop 的三步走死循环（输入 → 执行 → 输出）：
 *
 *     ┌─ ① 输入 ───────────────────────────────────────────────┐
 *     │ front.get_line(ctx, s_line.raw_buffer, cap)             │
 *     │   前端自理：行编辑 / 历史 / 补全 / 提示符（核心不碰键盘）│
 *     └───────────────────────┬────────────────────────────────┘
 *                             ▼
 *     ┌─ ② 执行（视情况打印"业务日志"）────────────────────────┐
 *     │ parse → 查表 → 风控/确认 → handler(line, slice)        │
 *     │   handler 往【本命令的切片 exec_log_slice】里记业务日志  │
 *     └───────────────────────┬────────────────────────────────┘
 *                             ▼
 *     ┌─ ③ 输出（先落持久环，再回调前端）─────────────────────┐
 *     │ commit_slice_to_ring()   // 切片 → 会话持久层(可回绕)   │
 *     │ emit_slice_to_front()    // 切片 → front.emit_one_run  │
 *     └────────────────────────────────────────────────────────┘
 *
 * 两种终止：命令令内核关机（循环自然终止）/ 前端 get_line 返回负值（请求收摊）。
 * 「刻意容忍 exec 作死」：核心不假设 handler 会正常返回 —— 缺一条 cmd_end 由
 *   上层（CI/前端）以超时判定，核心不做兜底。
 *
 * 双层日志（沿用已定设计）：
 *   · 全局持久层 = kshell 专用 DmesgRingBuffer_v2（允许回绕；仅会话线程访问）。
 *   · 命令输出    = exec_log_slice（链表，不回绕，信息完整；每条命令一个）。
 *   · 每条命令 reset 切片时，从持久环 soul.accumulate_record_count 继承 seq 基准，
 *     使切片记录与持久层共享同一套单调序号。
 *
 * 内存噪音（已接受）：kshell 仅在内核线程上下文运行、非热点，允许 new/delete；
 *   代价是每条 print 一次堆分配 —— 对"瞬时态内存 profile 命令"，调用方需自担
 *   "测量窗口内允许抖动"的约定（切片不做补偿）。
 */
#include <stdint.h>
#include <stddef.h>
#include "abi/os_error_definitions.h"   // KURD_t
#include "abi/kring_soul.h"             // DmesgRingBuffer_soul（会话环之灵魂）
#include "shell/kshell_commands.h"       // line_t / token_t / command_risk_level_t
#include "lib/Ktemplats.h"             // RBTree（命令表）

// 前向声明（避免把环/切片实现拖进本头）
class exec_log_slice;       // 业务日志切片（handler 的 out 参数；见 log/exec_log_slice.h）
class DmesgRingBuffer_v2;   // 会话持久环（见 kcirclebufflogMgr.h）

// ── 配置常量 ──
namespace kshell_v2_cfg
{
constexpr size_t LINE_MAX    = 4096;        // 单行上限（对齐 line_t.raw_buffer）
constexpr size_t RING_BYTES  = 64 * 1024;   // 会话持久环容量
}  // namespace kshell_v2_cfg

// （记录只读视图已更名 exec_log_record 并下放到 log/exec_log_slice.h ——
//   与"一次运行整片输出"的遍历接口同处一室，本头不再自带。）

// ════════════════════════════════════════════════════════════════
// 前端（main_loop 的唯一入参 arg0 指向它）—— 输入/输出手法的解耦点
//
// 输入与输出是【两个独立端口】，各自带自己的上下文（不共用单个 ctx）：
//   · 二者天然是不同子系统、不同状态：
//       输入 ctx = 行编辑器状态（键鼠 + 屏幕刷新：历史/补全/光标/回显游标…）
//       输出 ctx = 屏幕/日志视图状态（滚动区、last_seq、是否跟随…）
//   · 若某前端恰好是一整个对象（如一条网卡连接收发同一 kshell 流），
//     把两 ctx 传同一个指针即可 —— 分离式可退化为共用式，反之不成立。
//   · 行编辑器要「回显/重绘」所隐含的「输入侧依赖屏幕」= 【前端内部接线】，
//     核心不关心：核心只认「取一行」与「投一条记录」两个动作。
//
// 生命周期：本结构体必须【活得比 kshell 线程久】——通常为静态/全局对象。
// 三种已知前端共享同一张接口：
//   · 键鼠+屏幕   ：in=行编辑器(键鼠/text_input)；out=屏幕渲染
//   · 以太网(SpDB)：in=网卡 kshell 流取帧；out=回帧（可同一 ctx）
//   · 魔法断点/CI ：in=读投递进 guest 的整行；out=结构化回读（可同一 ctx）
// ════════════════════════════════════════════════════════════════
struct kshell_v2_frontend
{
    // ── 输入端口 ──
    void* in_ctx;
    // 取一行：阻塞（屏幕）或让出（网卡/CI）皆可。写入 buf。
    // 返回：>0 = 行长；0 = 空行/暂无输入（循环继续）；<0 = 请求终止会话。
    // 契约：行编辑 / 历史 / Tab 补全 / 危险确认的【问答】都归前端；核心不碰键盘。
    int (*get_line)(void* in_ctx, char* buf, size_t cap);

    // 危险命令确认 —— 【校验策略完全外包给前端】：核心只取一个 bool，不规定问答手法。
    //   各前端自定：CI 回 "yes"；SCREEN 要求重打命令名；SpDB 可用硬编码口令……
    //   核心已把一条【策略中立】的提示作为记录 emit 过（挑战文案由前端自己画）。
    //   返回 true = 确认执行。可置 nullptr → 一律视为拒绝。
    //   ⚠️ 只收 in_ctx（无 out_ctx）：需「边读键边画挑战」的前端，把屏幕路由进 in_ctx，
    //      或让 in_ctx == out_ctx 指向同一 io_ctx。
    bool (*confirm)(void* in_ctx, const char* cmd_name);

    // ── 输出端口 ──
    void* out_ctx;
    // 投递【一次命令运行的完整输出】：核心【已先落持久环】，再把整片切片交给前端。
    // 前端用 exec_log_slice::record_count()/for_each() 只读遍历 ——
    // 一次运行 = 一个原子输出单元（不是逐行回调）。
    void (*emit_one_run)(void* out_ctx, const exec_log_slice* run);

    // 前端标识（仅计数/日志用；可置 nullptr）
    const char* name;

    // ════════════════════════════════════════════════════════════
    // 可选回调（追加在末尾 + 默认 nullptr：现有 CI / SCREEN 的聚合初始化
    // 零改动，语义不变）。
    // ════════════════════════════════════════════════════════════

    // 插桩：返回"最近一次 get_line 交付的那一行"的位置文本（形如
    // "<path>:<line>"），指向前端自持的静态缓冲，核心不外拷。
    // 核心在每条命令 reset 切片之后、execute() 之前调用一次，并把返回值作为
    // 一条 INFO 记录写进切片 —— 于是未知命令 / 解析失败也带得上行号。
    // 首次 get_line 之前 / 收尾阶段返回 nullptr。
    // ⚠ 核心只在返回值非 nullptr 时记一条；不要求 NUL 之外的任何格式约束。
    const char* (*position)(void* in_ctx) = nullptr;

    // 会话收尾钩子：主循环的【唯一出口】调用一次（EOF / exit 放行 / 前端请求终止）。
    // 前端在这里做自己的收尾（脚本前端 = 审查窗口 + log flush + 可选 reset）。
    // 其他前端保持 nullptr = 行为与之前逐字一致。
    void (*on_end)(void* in_ctx) = nullptr;
};

// ════════════════════════════════════════════════════════════════
// 模块无关的「后台作业」注册面（H1.5）
//
// 为什么在 shell 核心而不是某个驱动里：命令处理函数不允许做无界等待
// （Docs/NIC_I219/e1000e_i219_tx_path_plan_draft.md §3 H1.5）。会阻塞的
// 工作放进模块自己的 kthread，模块只把「还在跑吗 / 结果如何」两个问题
// 交给这里；前端在**每行命令之前**做一次有界等待，等待前先 `log flush`。
//
// 纪律：
//   · 注册只在模块初始化期（kshell 会话起来之前）做，注册表本身不加锁；
//   · 名字唯一，重复注册 = **覆盖**（模块重新初始化时不至于无槽可用）；
//   · 上限 4 个（静态数组，不动态分配），满了返回 false；
//   · `pending()` / `result()` 由模块实现，必须是**非阻塞**的，且可在
//     会话线程上下文调用；`result()` 仅在 `pending()==false` 时有意义
//     （0 = 成功，非 0 = 失败）。前端不消费 `result()`：失败由后续
//     `status` 之类的只读命令传播给脚本判据。
// ════════════════════════════════════════════════════════════════
constexpr uint32_t KSHELL_V2_JOB_MAX = 4;

struct kshell_v2_job_ops
{
    const char* name;            // 唯一名（≤31 字符），用于日志与 reset_wait
    bool (*pending)(void* ud);   // 非阻塞询问「还有作业在跑吗」
    int  (*result)(void* ud);    // 0 = 成功；非 0 = 失败（pending=false 时有效）
    void* ud;
};

// 注册 / 覆盖同名项并清掉它的「本轮已等过」标记。成功返回 true。
bool kshell_v2_job_register(const kshell_v2_job_ops& ops);

// 清掉某个作业的「本轮会话已等过一次、超时了」标记。模块在**启动新作业**时
// 调用，于是下一行命令前前端会重新等它（否则超时一次就再也不等，直到重启）。
// 名字不存在返回 false。
bool kshell_v2_job_reset_wait(const char* name);

// 每行命令前调用一次（只在 kshell 会话线程内，来自前端 get_line）。
// 对每个「已注册 + pending + 本轮还没超时过」的作业：
//   ① 先 `kshell_v2::run_line("log flush")` —— 唤醒永久丢失时证据也已在盘上；
//   ② 以 10 ms 步长轮询 pending()，直到完成或 timeout_ms 用尽；
//   ③ 超时只记一次（该作业本轮不再等），并写 out_name / out_timed_out。
// 返回：本次是否真的等过（没有 pending 作业 = false，开销为 0）。
// 每个作业各自一份 timeout_ms 预算（上限 KSHELL_V2_JOB_MAX 份）。
bool kshell_v2_jobs_wait(uint32_t timeout_ms, const char** out_name,
                         bool* out_timed_out);

// ════════════════════════════════════════════════════════════════
// 对外计数器（只读快照）
// ════════════════════════════════════════════════════════════════
struct kshell_v2_stats
{
    uint64_t lines_in;           // 收到的输入行数（非空）
    uint64_t commands_run;       // 实际执行（调用 handler）的命令数
    uint64_t commands_failed;    // handler 返回失败（result != 0）
    uint64_t unknown_commands;   // 未注册命令
    uint64_t parse_errors;       // 解析失败
    uint64_t denied;             // 危险命令被用户取消
    uint64_t slices_committed;   // 提交进持久环的切片数（= 命令轮数）
    uint64_t records_persisted;  // 落进持久环的记录条数
    uint64_t runs_emitted;       // 交给前端的"命令运行"数（每次 emit_one_run +1）
};

// ════════════════════════════════════════════════════════════════
// v2 命令项 —— handler 带业务日志切片（唯一与旧版命令条目的实质差异）
// ════════════════════════════════════════════════════════════════
typedef KURD_t (*kshell_v2_handler_t)(const line_t* line, exec_log_slice& out);

// ── 过渡适配（KURD 退役期，Phase 3 删除）──
// 新命令 handler 走成熟负 errno 契约：int（0 成功 / <0 失败）。
// 尚未迁移的 handler 仍返回 KURD_t；这里把 int handler 包成旧签名，
// 让 kshell_v2::execute 的失败统计（error_kurd）保持工作。
typedef int (*kshell_v2_int_handler_t)(const line_t* line, exec_log_slice& out);
static inline KURD_t kshell_v2_int_to_legacy(int rc)
{
    if (rc >= 0)
        return KURD_t(result_code::SUCCESS, 0, module_code::INFRA, 0, 0,
                      level_code::INFO, err_domain::CORE_MODULE);
    return KURD_t(result_code::FAIL, static_cast<uint16_t>(-rc), module_code::INFRA, 0, 0,
                  level_code::ERROR, err_domain::CORE_MODULE);
}
#define KSH_V2_INT_HANDLER(wrapper_name, fn)                         \
    static KURD_t wrapper_name(const line_t* l, exec_log_slice& o)   \
    {                                                                \
        return kshell_v2_int_to_legacy(fn(l, o));                    \
    }

struct kshell_v2_cmd_t
{
    const char*          name;
    const char*          description;
    kshell_v2_handler_t  handler;
    command_risk_level_t risk;
    bool                 need_confirm;
    // ── 帮助文本（中文，注册时由 kshell_v2_help_lookup(name) 回填；缺口为 nullptr）──
    //   usage  : 用法行（调用形式/参数/示例），可多行（'\n' 分隔）
    //   detail : 详细说明（语义/行为/注意/危险点），可多行
    //
    // 为什么带默认成员初值而不是靠聚合初始化的"缺项补零"：
    //   语义上 `{name, desc, handler, risk, need}` 确实会把尾部补成 nullptr，
    //   但 -Wextra 的 -Wmissing-field-initializers 不看这条语义，每张命令表
    //   （~9 个翻译单元、上百条）都会刷一对警告，把真问题淹掉。写成缺省值后
    //   "省略即 nullptr" 由类型本身保证，编译期零噪音，各命令表也不必逐条补
    //   `nullptr, nullptr` 这种纯仪式填充。
    //   （C++14 起带 NSDMI 的类仍是聚合体，这些命令表的聚合初始化写法不变。）
    const char*          usage  = nullptr;
    const char*          detail = nullptr;
};

// ── 命令注册：以【运行时红黑树】为唯一事实，两条来源腿 ──
//   ① 表批量灌入：模块自带静态命令表，init 期调 command_register_table() 逐条入树
//      （即老 kshell「表注册进红黑树」的做法）；
//   ② 动态增删：模块时代由 command_register() / command_unregister() 单条增删。
//   两条腿都落在同一棵 s_cmd_tree 上；红黑树的选型正是为了②的动态性。
//   并发注意：树是「kshell 单线程」前提——动态增删必须与运行循环串行（模块加载点
//   自保证），否则与 execute() 查表并发；加锁留待模块时代按需引入。
struct kshell_v2_cmd_table          // ① 的载体：一张静态命令表
{
    const kshell_v2_cmd_t* entries;
    size_t                 count;
};

// 命令表红黑树比较器（按 name 字典序）——RBTree 的 NTTP。
int kshell_v2_command_compare(const kshell_v2_cmd_t& a, const kshell_v2_cmd_t& b);

// ════════════════════════════════════════════════════════════════
// kshell_v2 —— 纯静态类
// ════════════════════════════════════════════════════════════════
class kshell_v2
{
public:
    // ── 对外接口 ①：会话主循环（ymir 经 creat_kthread 派生）──
    //   pkg.func_raw = (uint64_t)kshell_v2::main_loop;  pkg.args[0] = (uint64_t)&frontend;
    //   返回：会话结束时回 nullptr。
    static void* main_loop(void* arg);

    // ── 对外接口 ②：计数器快照（只读）──
    static kshell_v2_stats stats();

    // ── 对外接口 ③：命令注册 / 注销（一切以运行时红黑树为准，两条来源腿）──
    //   ① 表批量：init 期把模块静态命令表灌进树（老 kshell 做法）
    static KURD_t command_register_table(const kshell_v2_cmd_t* entries, size_t count);
    //   ② 动态：模块时代单条增删（名字唯一；重复注册 / 未找到分别返失败）
    static KURD_t command_register(const kshell_v2_cmd_t* cmd);
    static KURD_t command_unregister(const char* name);

    // ── 对外接口 ③b：命令表只读查询（供前端补全 / 未知命令建议）──
    //   只读遍历命令树（字典序，visitor 不得改树 / 不得注册注销）；
    //   树未建时无操作。command_exists 不触发懒建树，未建返回 false。
    typedef void (*command_visit_fn)(const kshell_v2_cmd_t* cmd, void* ud);
    static void command_enumerate(command_visit_fn fn, void* ud);
    static bool command_exists(const char* name);

    // ── 对外接口 ④：子命令级危险确认 ──
    //   顶层命令登记为 SAFE、只有个别子动作会写盘/改状态时（如 `blk wt`），
    //   由 handler 在动手前自行调用。提示 emit / 前端问询 / 拒绝计数与顶层
    //   危险命令走同一条路径（execute() 的 DANGEROUS 分支），前端无需区分。
    //   返回 true = 已确认；false = 被拒（handler 必须立即返回、不得执行写入）。
    static bool confirm_subcommand(const char* name);

    // ── 对外接口 ⑤：在 kshell 线程内执行一条命令文本 ──
    //   走完整 parse → execute → commit → emit（与主循环同一套单例 s_line / s_slice）。
    //   用途：前端在自己的收尾钩子（on_end）里执行框架规定的收尾命令
    //   （`log flush`，以及 finish==RESET 时的 `reset`）。
    //
    //   纪律：
    //     · 只在 kshell 会话线程内调用；禁止跨线程；
    //     · 禁止在 handler 内部重入（s_line / s_slice 正被占用）；
    //     · 不做 exit 特判 —— 收尾序列里不该出现 exit，出现了也按普通命令处理。
    //   返回：handler 的 KURD_t；空行 / 超长 / 未就绪 → 失败。
    static KURD_t run_line(const char* text);

private:
    // ── 会话生命周期 ──
    static bool  ensure_ready();             // 懒初始化（幂等）：建命令树 / 绑会话环 / 归零计数
    static void  register_builtin_commands();// 内建命令表灌树（"表"那条腿的启动期部分）

    // ── 一轮：输入 → 执行 → 输出 ──
    static int   read_line();             // 经 front.get_line 读入 s_line.raw_buffer，返回行长(<0=终止)
    static KURD_t parse_line(line_t* line);          // 复用旧词法（bin/hex/dec 自动识别）
    static KURD_t execute(const line_t* line);       // 查表 → 风控 → 确认 → handler(line, slice)
    // 把本轮【实际执行的完整命令文本】作为切片（= 原始环的上游）首条记录。
    // 放在核心而不是各前端：所有前端（脚本 / CI / 屏幕 / SpDB）自动获得审计条目，
    // 且命令与它的输出同属一条 run，落盘回写不会把两者拆开。
    static void  log_command(const char* text);
    static bool  confirm_dangerous(const kshell_v2_cmd_t* cmd);  // 经 front->confirm 取确认结果（非 get_line；策略归前端）
    static void  commit_and_emit();       // 输出两段：切片→持久环，再→前端回调
    static void  commit_slice_to_ring();  // 切片记录逐条【灌入 s_ring】（环自盖 ts/seq；分片落盘留后话）
    static void  emit_slice_to_front();   // 整片切片回调 front.emit_one_run(const exec_log_slice*)

    // ── 内建命令 ──
    static KURD_t cmd_help(const line_t* line, exec_log_slice& out);
    static bool   token_is(const token_t& t, const char* s);

    // ── 私有状态（纯静态类的全部状态）──
    static bool                                     s_ready;
    static const kshell_v2_frontend*                s_front;      // 当前前端（arg0）
    static Ktemplats::RBTree<kshell_v2_cmd_t, kshell_v2_command_compare>* s_cmd_tree;  // 命令表红黑树
    static DmesgRingBuffer_v2*                      s_ring;       // 会话持久环（允许回绕）
    static DmesgRingBuffer_soul                     s_ring_soul;  // 环之灵魂（自持，不转生）
    static char                                     s_ring_buf[kshell_v2_cfg::RING_BYTES];
    static exec_log_slice*                          s_slice;      // 当前命令的日志切片
    static line_t                                   s_line;       // 复用：原始输入 + 词法结果
    static kshell_v2_stats                          s_stats;

    // 切片所有者访问（exec_log_slice 的 reset/读取 为 private，仅其 friend 可见）：
    // kshell_v2 在 exec_log_slice.h 中被声明为 friend。
};
