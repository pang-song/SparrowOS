// ════════════════════════════════════════════════════════════════
// kshell_v2.cpp — kshell_v2 实现【骨架】
//
// 落地 util/kshell_v2.h 的三步走死循环（输入 → 执行 → 输出）：
//   read_line() → execute()（handler 往 s_slice 记业务日志）→ commit_and_emit()
//
// 状态：结构已成，命令集【待重挂】。见 register_builtin_commands() 里的 TODO：
//   老 kshell 各 *_kshell_commands.cpp 的 handler 需从 KURD_t(const line_t*)
//   改成 KURD_t(const line_t*, exec_log_slice&)，再各自 register。
//
// 依赖：exec_log_slice（切片）、DmesgRingBuffer_v2（会话持久环）、
//       Ktemplats::RBTree（命令表）、OS_utils（内核串/mem 工具）。
// ════════════════════════════════════════════════════════════════
#include "shell/kshell_v2.h"
#include "shell/kshell_v2_help.h"       // 中文帮助文本表（usage/detail 回填）
#include "log/exec_log_slice.h"
#include "util/OS_utils.h"
#include "Scheduler/kthread_abi.h" // kthread_sleep_hres（作业有界等待的 10 ms 步长）
#include "kcirclebufflogMgr.h"   // DmesgRingBuffer_v2（会话持久环）
#include "log/printk.h"          // now_ts_us()（commit 时对 ts=0 记录的兜底采样）
#include "vfs/kshell_view.h"     // vfs_kshell_view_init（0.2.0.1：kshell 根自动挂载）
#include "shell/kshell_env.h"    // kshell_session_env_load（跳 2.5：/etc/environment 种子）
#include "shell/kshell_cwd.h"    // kshell_cwd::session_init（跳 A：会话 cwd）

#ifdef KERNEL_MODE
#  include "arch/x86_64/core_hardwares/PortDriver.h"   // polling_puts（启动探针直写串口）
#endif

// ════════════════════════════════════════════════════════════════
// KURD 小工具 + 本地事件 / reason 码
// ════════════════════════════════════════════════════════════════
namespace
{
constexpr uint8_t  KSHELL_V2_LOC   = 0x01;   // in_module_location
constexpr uint8_t  EVT_REGISTER    = 0x01;
constexpr uint8_t  EVT_UNREGISTER  = 0x02;
constexpr uint8_t  EVT_EXECUTE     = 0x03;
constexpr uint8_t  EVT_PARSE       = 0x05;
constexpr uint8_t  EVT_HELP        = 0x06;
constexpr uint8_t  EVT_LOOP        = 0x07;
constexpr uint8_t  EVT_RUN_LINE    = 0x08;

constexpr uint16_t R_NOT_READY     = 0x0001;
constexpr uint16_t R_INVALID_PARAM = 0x0002;
constexpr uint16_t R_NOT_FOUND     = 0x0003;
constexpr uint16_t R_DUPLICATE     = 0x0004;

inline KURD_t kurd_ok(uint8_t evt = 0)
{
    return KURD_t(result_code::SUCCESS, 0, module_code::INFRA,
                  KSHELL_V2_LOC, evt, level_code::INFO, err_domain::CORE_MODULE);
}
inline KURD_t kurd_fail(uint16_t reason, uint8_t evt = 0)
{
    return KURD_t(result_code::FAIL, reason, module_code::INFRA,
                  KSHELL_V2_LOC, evt, level_code::ERROR, err_domain::CORE_MODULE);
}

// ── 本轮输入的原始命令文本（read_line 填写）──
// 为什么要另存一份：parse_line 会【原地分词】——把 raw_buffer 里的空格/制表符
// 改写成 '\0'。等走到 execute() 之前，raw_buffer 已经不再是一整条命令，因此
// 想记「实际执行的完整命令」必须在这之前把原文拷出来。容量与 raw_buffer 同源
// （LINE_MAX），不引入新的行长上限。
char g_cmd_text[kshell_v2_cfg::LINE_MAX];
}  // namespace

// ════════════════════════════════════════════════════════════════
// 静态成员定义（纯静态类的全部状态）
// ════════════════════════════════════════════════════════════════
bool            kshell_v2::s_ready     = false;
const kshell_v2_frontend* kshell_v2::s_front = nullptr;
Ktemplats::RBTree<kshell_v2_cmd_t, kshell_v2_command_compare>* kshell_v2::s_cmd_tree = nullptr;
DmesgRingBuffer_v2* kshell_v2::s_ring  = nullptr;
DmesgRingBuffer_soul kshell_v2::s_ring_soul = { nullptr, 0, 0, 0 };
char            kshell_v2::s_ring_buf[kshell_v2_cfg::RING_BYTES] = {};
exec_log_slice* kshell_v2::s_slice     = nullptr;
line_t          kshell_v2::s_line      = {};
kshell_v2_stats kshell_v2::s_stats     = {};

// ════════════════════════════════════════════════════════════════
// 比较器（RBTree 的 NTTP）
// ════════════════════════════════════════════════════════════════
int kshell_v2_command_compare(const kshell_v2_cmd_t& a, const kshell_v2_cmd_t& b)
{
    return strcmp_in_kernel(a.name, b.name);
}

// ════════════════════════════════════════════════════════════════
// 对外接口 ③：命令注册 / 注销（运行时红黑树 = 唯一事实）
//   懒建树：模块可在 kshell 线程起来之前就注册（boot 期）——故在成员函数内联懒建。
// ════════════════════════════════════════════════════════════════

KURD_t kshell_v2::command_register(const kshell_v2_cmd_t* cmd)
{
    if (!cmd || !cmd->name || !cmd->handler)
        return kurd_fail(R_INVALID_PARAM, EVT_REGISTER);
    if (!s_cmd_tree)
        s_cmd_tree = new Ktemplats::RBTree<kshell_v2_cmd_t, kshell_v2_command_compare>();
    // 按 name 回填中文帮助文本（表里没有 → 保持 nullptr；调用方自带文本时不覆盖）
    kshell_v2_cmd_t entry = *cmd;
    const kshell_v2_help_t* h = kshell_v2_help_lookup(entry.name);
    if (h)
    {
        if (!entry.usage)  entry.usage  = h->usage;
        if (!entry.detail) entry.detail = h->detail;
    }
    if (!s_cmd_tree->insert(entry))
        return kurd_fail(R_DUPLICATE, EVT_REGISTER);   // 名字已存在
    return kurd_ok(EVT_REGISTER);
}

KURD_t kshell_v2::command_register_table(const kshell_v2_cmd_t* entries, size_t count)
{
    if (!entries)
        return kurd_fail(R_INVALID_PARAM, EVT_REGISTER);
    for (size_t i = 0; i < count; ++i)
    {
        KURD_t r = command_register(&entries[i]);
        // 单单重复不致命：记录但不中断整表（对齐老 kshell regist_table 语义）。
        // TODO: 失败明细当前无处可投（kio::kout 已废）；待接 printk 或入 s_ring。
        (void)r;
    }
    return kurd_ok(EVT_REGISTER);
}

KURD_t kshell_v2::command_unregister(const char* name)
{
    if (!name)
        return kurd_fail(R_INVALID_PARAM, EVT_UNREGISTER);
    if (!s_cmd_tree)
        return kurd_fail(R_NOT_READY, EVT_UNREGISTER);
    kshell_v2_cmd_t key{};
    key.name = name;
    if (!s_cmd_tree->erase(key))
        return kurd_fail(R_NOT_FOUND, EVT_UNREGISTER);
    return kurd_ok(EVT_UNREGISTER);
}

// ════════════════════════════════════════════════════════════════
// 对外接口 ③b：命令表只读查询（前端补全 / 未知命令建议）
// ════════════════════════════════════════════════════════════════
void kshell_v2::command_enumerate(command_visit_fn fn, void* ud)
{
    if (!fn || !s_cmd_tree) return;
    for (auto it = s_cmd_tree->begin(); it != s_cmd_tree->end(); ++it)
        fn(&(*it), ud);
}

bool kshell_v2::command_exists(const char* name)
{
    if (!name || !s_cmd_tree) return false;
    kshell_v2_cmd_t key{};
    key.name = name;
    return s_cmd_tree->contains(key);
}

// ════════════════════════════════════════════════════════════════
// 对外接口 ①：会话主循环
// ════════════════════════════════════════════════════════════════
void* kshell_v2::main_loop(void* arg)
{
    if (!ensure_ready())
        return nullptr;

    s_front = static_cast<const kshell_v2_frontend*>(arg);
    if (!s_front || !s_front->get_line || !s_front->emit_one_run)
        return nullptr;

#ifdef KERNEL_MODE
    // ── 日志卷自动探测一次（D10）──
    //   配置 / 守卫 / 挂载 / 目录 / 卷租约 / 日志文件全部在日志后端里完成；
    //   失败只落具名状态，不阻塞本循环。放在 ready 标记之前，保证标记出现时
    //   日志卷的结论已经确定（CI 断言不会看到"半初始化"状态）。
    //   先交环再探测：后端要拿 P 作为 `C = P` 的起点（§7.1 第 4 条）。
    {
        extern void rfs_log_attach_ring(DmesgRingBuffer_v2* ring);
        extern void rfs_log_boot_probe();
        rfs_log_attach_ring(s_ring);
        rfs_log_boot_probe();
    }

    // ── 启动探针（CI / TCG 冒烟停止判据）──
    // kshell 提示符只画在 GOP 屏幕上，不会进串口；串口需要一个明确的“shell 已
    // 就绪”锚点。这里直写 COM1（不走 kout / textConsole：SCREEN 前端下那会碾屏），
    // 硬编码标记，供 dev_tools/tcg-trace 的 --stop-on '##KSH_READY##' 命中。
    {
        static constexpr char kReadyMagic[] = "##KSH_READY##\r\n";
        polling_puts(kReadyMagic, sizeof(kReadyMagic) - 1);
    }
#endif

    while (true)
    {
        // ── ① 输入 ──
        int n = read_line();
        if (n < 0) break;            // 前端请求终止
        if (n == 0) continue;        // 空行 / 暂无输入

        // ── 解析 ──
        if (error_kurd(parse_line(&s_line))) { ++s_stats.parse_errors; continue; }
        if (s_line.token_count == 0) continue;
        ++s_stats.lines_in;

        // ── 内建退出 + 日志卷租约守卫（KR-22 / §7.6）──
        //   租约还挂着时不允许线程先死：否则卷永远是被钉住的、句柄的 inode
        //   停在未提交状态，`nvme offline/shutdown` 也会被 fs_mounted 拒绝。
        //   唯一出口是 `reset`（它先 drain+commit+umount，再复位）。
        if (token_is(s_line.tokens[0], "exit"))
        {
#ifdef KERNEL_MODE
            extern int rfs_log_lease_letter();
            const int lease = rfs_log_lease_letter();
            if (lease != 0)
            {
                s_slice->reset(s_ring->get_soul()->accumulate_record_count);
                log_command(g_cmd_text);          // exit 被拒也是一次实际执行的命令
                s_slice->print(klog::level::WARNING,
                               "refused: kshell_log holds %c:; use reset\n",
                               (char)lease);
                commit_and_emit();
                continue;
            }
#endif
            break;
        }

        // ── ② 执行（handler 往 s_slice 记业务日志）──
        //   每条命令运行前：切片 seq 基准 ← 会话环当前条目计数。
        s_slice->reset(s_ring->get_soul()->accumulate_record_count);

        // ── 插桩：把"程序指针"写进本命令的切片 ──
        //   放在 execute() 之前而不是 handler 里面，是为了让未知命令 / 解析之后的
        //   风控拒绝也能带上行号 —— 排障时最需要的正是"死在哪一行"。
        //   返回 nullptr（收尾阶段 / 尚未取行）时不记，避免收尾命令被打上最后一行标签。
        if (s_front->position)
        {
            const char* pos = s_front->position(s_front->in_ctx);
            if (pos) s_slice->print(klog::level::INFO, "[script] %s\n", pos);
        }

        // ── 审计条目：本轮实际执行的完整命令 ──
        //   position 只回答「死在哪一行」，落盘日志里没有命令正文就无法复核
        //   「这一行到底发了什么」。命令正文必须进同一条切片，才能随同一次
        //   commit → 原始环 → 落盘回写一起留下来。
        log_command(g_cmd_text);

        execute(&s_line);

        // ── ③ 输出：先落持久环，再整片回调前端 ──
        commit_and_emit();
    }

    // ── 唯一出口：会话收尾钩子（脚本前端的审查 + log flush + 可选 reset）──
    //   所有跳出路径（EOF / exit 放行 / 前端负返回）都经过这里；不设 nullptr 的
    //   前端（CI / SCREEN）行为与之前逐字一致。
    if (s_front->on_end) s_front->on_end(s_front->in_ctx);

    return nullptr;
}

// ════════════════════════════════════════════════════════════════
// 对外接口 ⑤：在 kshell 线程内执行一条命令文本
// ════════════════════════════════════════════════════════════════
KURD_t kshell_v2::run_line(const char* text)
{
    if (!text) return kurd_fail(R_INVALID_PARAM, EVT_RUN_LINE);
    if (!s_slice || !s_ring) return kurd_fail(R_NOT_READY, EVT_RUN_LINE);

    // 有界拷贝：超长直接失败，绝不截断后执行（截断的参数比不执行更危险）。
    size_t n = 0;
    while (text[n] != '\0')
    {
        if (n + 1 >= kshell_v2_cfg::LINE_MAX)
            return kurd_fail(R_INVALID_PARAM, EVT_RUN_LINE);
        ++n;
    }
    for (size_t i = 0; i < n; ++i) s_line.raw_buffer[i] = text[i];
    s_line.raw_buffer[n] = '\0';

    KURD_t pr = parse_line(&s_line);
    if (error_kurd(pr)) return pr;
    if (s_line.token_count == 0) return kurd_fail(R_INVALID_PARAM, EVT_RUN_LINE);

    // 与主循环同序：先重置切片（seq 基准继承会话环），再执行，最后两段输出。
    s_slice->reset(s_ring->get_soul()->accumulate_record_count);
    log_command(text);          // 收尾命令（log flush / reset）同样要能被审计
    KURD_t r = execute(&s_line);
    commit_and_emit();
    return r;
}

// ════════════════════════════════════════════════════════════════
// 会话生命周期
// ════════════════════════════════════════════════════════════════
bool kshell_v2::ensure_ready()
{
    if (s_ready) return true;

    if (!s_cmd_tree)
        s_cmd_tree = new Ktemplats::RBTree<kshell_v2_cmd_t, kshell_v2_command_compare>();
    if (!s_slice) s_slice = new exec_log_slice();

    if (!s_ring)
    {
        s_ring_soul.buff                  = s_ring_buf;
        s_ring_soul.buffSize              = sizeof(s_ring_buf);
        s_ring_soul.accumulate_mileage    = 0;
        s_ring_soul.accumulate_record_count = 0;
        s_ring = new DmesgRingBuffer_v2();
        s_ring->Reincarnate(&s_ring_soul);      // 自持灵魂，不转生
    }

    s_stats = kshell_v2_stats{};
    register_builtin_commands();
    s_ready = true;
    return true;
}

void kshell_v2::register_builtin_commands()
{
    // 内建命令：help（exit 由主循环直接识别，不入树）
    static const kshell_v2_cmd_t help_cmd = {
        "help", "List registered commands", &kshell_v2::cmd_help,
        command_risk_level_t::SAFE, false
    };
    command_register(&help_cmd);

    // ── 「表」那条腿的启动期 —— 各模块命令表重挂 ──
    //   各 *_kshell_commands.cpp 的 handler 已改为 (const line_t*, exec_log_slice&)，
    //   并在本模块内自带 kshell_v2_cmd_t 静态表 + register_*_kshell_v2_commands()
    //   登记函数；此处 extern 声明后逐一灌树（表批量腿）。
    //   已重挂：mem（内存操作）/ interrupt（中断递送框架）/ x86（x86 架构诊断）。
    //   余下（i8042 / pcie / nvme / firmware 等）留待后续按同法重挂。

    // 内存操作命令（src/memory/mem_kshell_commands.cpp）
    extern void register_mem_kshell_v2_commands();
    // 中断递送框架命令（src/arch/x86_64/Interrupts/interrupt_kshell_commands.cpp）
    extern void register_intr_kshell_v2_commands();
    // x86 架构诊断命令（src/arch/x86_64/core_hardwares/x86_arch/x86_kshell_commands.cpp）
    extern void register_x86_kshell_v2_commands();
    // i8042 键盘命令（src/arch/x86_64/core_hardwares/i8042/i8042_kshell_v2.cpp）
    extern void register_i8042_kshell_v2_commands();
    // 块设备只读命令（src/block/block_kshell_commands.cpp）
    extern void register_blk_kshell_v2_commands();
    extern void register_bdev_kshell_v2_commands();
    // PCIe ECAM 诊断命令（src/arch/x86_64/core_hardwares/PCIe/pcie_kshell_commands.cpp）
    extern void register_pcie_kshell_v2_commands();
    // NVMe 控制器诊断命令（src/arch/x86_64/core_hardwares/NVMe/nvme_kshell_commands.cpp）
    extern void register_nvme_kshell_v2_commands();
    // Intel e1000e 第一跳（src/arch/x86_64/core_hardwares/e1000e/）
    extern void register_e1000e_kshell_v2_commands();
    // Realtek r8169（src/arch/x86_64/core_hardwares/r8169/）
    extern void register_r8169_kshell_v2_commands();
    // RavenFS 测试脚手架（src/fs/rfs_kshell/rfs_trimmed_kshell.cpp）
    extern void register_rfs_trimmed_kshell_v2_commands();
    // kshell 日志卷控制（src/fs/rfs_kshell/rfs_log_kshell.cpp）
    extern void register_rfs_log_kshell_v2_commands();
    // 调度器诊断（src/scheduler/sched_kshell_commands.cpp）
    extern void register_sched_kshell_v2_commands();
    // VFS 测试夹具（src/vfs/test/tmpfs_test.cpp）
    extern void register_vfs_kshell_v2_commands();
    // 会话环境变量 CRUD（src/kshell_v2/kshell_env_commands.cpp）
    extern void register_env_kshell_v2_commands();
    // 群岛进程容器命令 run/wait/procs/logs（src/user/kshell_proc_commands.cpp）
    extern void register_proc_kshell_v2_commands();
    // VFS 日常命令 pwd/cd（src/vfs/kshell_fs_commands.cpp，跳 A；跳 B 同表扩展）
    extern void register_fs_kshell_v2_commands();

    register_mem_kshell_v2_commands();
    register_intr_kshell_v2_commands();
    register_x86_kshell_v2_commands();
    register_i8042_kshell_v2_commands();
    register_blk_kshell_v2_commands();
    register_bdev_kshell_v2_commands();
    register_pcie_kshell_v2_commands();
    register_nvme_kshell_v2_commands();
    register_e1000e_kshell_v2_commands();
    register_r8169_kshell_v2_commands();
    register_rfs_trimmed_kshell_v2_commands();
    register_rfs_log_kshell_v2_commands();
    register_sched_kshell_v2_commands();
    register_vfs_kshell_v2_commands();
    register_env_kshell_v2_commands();
    register_proc_kshell_v2_commands();
    register_fs_kshell_v2_commands();

    // 0.2.0.1：kshell 会话级 view（空 tmpfs 根），自动挂载。
    // 失败只打一次 ERROR（由 vfs_kshell_view_init 内 pr_err 负责），不阻止
    // 后续命令可用；run 拿不到 view 时打印明确错误并失败。
    (void)vfs_kshell_view_init();

    // 跳 A：会话 cwd 初始化（view 根可用之后；失败保持 invalid 由命令报错）。
    kshell_cwd::session_init();

    // 跳 2.5：view 根（含已溶解的 initramfs）可用之后读 /etc/environment，
    // 建会话环境表。缺失/失败只打 WARNING 并留空表，不阻塞 kshell。
    kshell_env::kshell_session_env_load();
}

// ════════════════════════════════════════════════════════════════
// 一轮：输入 → 执行 → 输出
// ════════════════════════════════════════════════════════════════
int kshell_v2::read_line()
{
    if (!s_front || !s_front->get_line) return -1;
    const int n = s_front->get_line(s_front->in_ctx, s_line.raw_buffer, kshell_v2_cfg::LINE_MAX);

    // 原文快照：必须在 parse_line 之前取（分词会就地改 raw_buffer）。
    // n==0（空行/暂无输入）不覆盖 —— 空行不会被 execute，快照只服务实际执行的命令。
    if (n > 0)
    {
        uint32_t m = (uint32_t)n;
        if (m >= kshell_v2_cfg::LINE_MAX) m = kshell_v2_cfg::LINE_MAX - 1;
        for (uint32_t i = 0; i < m; ++i) g_cmd_text[i] = s_line.raw_buffer[i];
        g_cmd_text[m] = '\0';
    }
    return n;
}

// ════════════════════════════════════════════════════════════════
// 词法：复用老 kshell 的数值识别（bin/hex/dec 自动判定）
// ════════════════════════════════════════════════════════════════
namespace
{
inline bool is_digit(char c)     { return c >= '0' && c <= '9'; }
inline bool is_hex_digit(char c) { return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }

void classify_and_parse_token(token_t& token)
{
    if (token.len == 0 || !token.str) { token.type = TOKEN_TYPE_NONE; token.num_value = 0; return; }
    const char* str = token.str;

    // 0b/0B 二进制
    if (token.len >= 3 && str[0] == '0' && (str[1] == 'b' || str[1] == 'B'))
    {
        uint64_t v = 0; bool ok = true;
        for (size_t i = 2; i < token.len; ++i) { if (str[i] != '0' && str[i] != '1') { ok = false; break; } v = (v << 1) | (uint64_t)(str[i] - '0'); }
        if (ok) { token.type = TOKEN_TYPE_NUM_BIN; token.num_value = (int64_t)v; return; }
        token.type = TOKEN_TYPE_STRING; token.num_value = 0; return;
    }
    // 0x/0X 十六进制
    if (token.len >= 3 && str[0] == '0' && (str[1] == 'x' || str[1] == 'X'))
    {
        uint64_t v = 0; bool ok = true;
        for (size_t i = 2; i < token.len; ++i)
        {
            char c = str[i];
            if (!is_hex_digit(c)) { ok = false; break; }
            v <<= 4;
            if (c >= '0' && c <= '9')      v |= (uint64_t)(c - '0');
            else if (c >= 'a' && c <= 'f') v |= (uint64_t)(c - 'a' + 10);
            else                           v |= (uint64_t)(c - 'A' + 10);
        }
        if (ok) { token.type = TOKEN_TYPE_NUM_HEX; token.num_value = (int64_t)v; return; }
        token.type = TOKEN_TYPE_STRING; token.num_value = 0; return;
    }
    // 十进制（可选前导负号）
    size_t start = 0; bool neg = false;
    if (str[0] == '-' && token.len > 1) { neg = true; start = 1; }
    uint64_t v = 0; bool ok = true, has = false;
    for (size_t i = start; i < token.len; ++i) { if (!is_digit(str[i])) { ok = false; break; } v = v * 10 + (uint64_t)(str[i] - '0'); has = true; }
    if (ok && has) { token.type = TOKEN_TYPE_NUM_DEC; token.num_value = neg ? -(int64_t)v : (int64_t)v; return; }

    token.type = TOKEN_TYPE_STRING; token.num_value = 0;
}
}  // namespace

KURD_t kshell_v2::parse_line(line_t* line)
{
    if (!line) return kurd_fail(R_INVALID_PARAM, EVT_PARSE);

    // raw_buffer 已由 read_line 填入；此处【原地】分词（分隔符替换为 '\0'）。
    line->raw_length = (size_t)strlen_in_kernel(line->raw_buffer);

    char* p = line->raw_buffer;
    line->token_count = 0;
    while (*p && line->token_count < 256)
    {
        while (*p == ' ' || *p == '\t') ++p;
        if (!*p) break;

        token_t& tk = line->tokens[line->token_count];
        tk.str = p;
        while (*p && *p != ' ' && *p != '\t') ++p;
        tk.len = (size_t)(p - tk.str);
        if (*p) { *p = '\0'; ++p; }
        classify_and_parse_token(tk);
        ++line->token_count;
    }
    return kurd_ok(EVT_PARSE);
}

KURD_t kshell_v2::execute(const line_t* line)
{
    if (!line || line->token_count == 0) return kurd_fail(R_INVALID_PARAM, EVT_EXECUTE);

    kshell_v2_cmd_t key{}; key.name = line->tokens[0].str;
    kshell_v2_cmd_t* cmd = s_cmd_tree ? s_cmd_tree->find(key) : nullptr;
    if (!cmd) { ++s_stats.unknown_commands; return kurd_fail(R_NOT_FOUND, EVT_EXECUTE); }

    if (cmd->risk == command_risk_level_t::DANGEROUS && cmd->need_confirm)
    {
        // 交互确认：先把一条【策略中立】的提示作为一小段 run 发出去，再取回答，最后重置切片跑正式命令。
        //   注：具体挑战文案（"type yes" / "重打命令名" / 口令…）归【各前端】自定；
        //   核心这行只报“命中了需确认的危险命令”，供前端随后自画挑战。
        //   这是「整片原子输出」与「执行中交互」的衔接点 —— 目前用一次小 run flush
        //   实现；若将来前端要求更强的实时性，可换成专用即时通道。
        s_slice->print(klog::level::WARNING,
                       "[kshell_v2] DANGEROUS: %s — awaiting confirmation", cmd->name);
        commit_and_emit();
        s_slice->reset(s_ring->get_soul()->accumulate_record_count);

        if (!confirm_dangerous(cmd)) { ++s_stats.denied; return kurd_ok(EVT_EXECUTE); }
    }

    ++s_stats.commands_run;
    KURD_t r = cmd->handler(line, *s_slice);
    if (error_kurd(r)) ++s_stats.commands_failed;
    return r;
}

// 把本轮实际执行的完整命令文本写进切片首条记录。
//   · 位置：调用点都在 s_slice->reset() 之后、execute() 之前（或收尾命令之前）；
//   · level=NOTICE + 前缀 "[cmd] "：与 handler 的 INFO 输出区分，读日志时一眼定位
//     命令边界；同一 run 内它永远排第一；
//   · 单条超过 LOG_LINE_MAX 时由 exec_log_slice::print 截断并在行尾补
//     "...[truncated]"（显式标记，不静默丢）；命令行本身受 LINE_MAX(4096) 约束，
//     1 KiB 以上的命令极罕见，真撞上也能从标记看出来。
void kshell_v2::log_command(const char* text)
{
    if (!s_slice || text == nullptr || text[0] == '\0') return;
    s_slice->print(klog::level::NOTICE, "[cmd] %s\n", text);
}

bool kshell_v2::confirm_dangerous(const kshell_v2_cmd_t* cmd)
{
    // 提问文案已在 execute 里经 s_slice emit（入档）；此处【只取 yes/no 回答】。
    // 【确认走独立的 front->confirm，而非 get_line】—— 否则 CI / 网卡前端无法区分
    //   「普通取行」与「确认问询」（曾因此把下一条命令误当回答）。
    if (!s_front || !s_front->confirm) return false;   // 无确认通道 → 一律拒绝
    return s_front->confirm(s_front->in_ctx, cmd->name);
}

bool kshell_v2::confirm_subcommand(const char* name)
{
    // 与 execute() 的 DANGEROUS 分支逐字同构：先把「策略中立」的提示作为一小段
    // run 送出去（入档 + 通知前端），再取回答，最后重置切片继续跑本命令。
    // 这么写的原因：确认问询必须是独立的同步点，否则前端无法把回答与下一条命令分开。
    if (!s_slice) return false;
    s_slice->print(klog::level::WARNING,
                   "[kshell_v2] DANGEROUS: %s — awaiting confirmation",
                   name != nullptr ? name : "(subcommand)");
    commit_and_emit();
    if (s_ring) s_slice->reset(s_ring->get_soul()->accumulate_record_count);
    else        s_slice->reset(0);

    kshell_v2_cmd_t cmd{};
    cmd.name = name;
    if (!confirm_dangerous(&cmd)) { ++s_stats.denied; return false; }
    return true;
}

// ── 输出两段 ──
void kshell_v2::commit_and_emit()
{
    commit_slice_to_ring();
    emit_slice_to_front();
}

void kshell_v2::commit_slice_to_ring()
{
    if (!s_ring || !s_slice) return;
    // 逐条灌入：ts 用【切片创建时】采好的 rec->ts_us（命令执行时刻），
    // 环只落头不再采样（2026-12-02 设计方拍板：record_add/write_record 的
    // ts 一律外部传入）。曾经的 bug：环内重采样把整片记录的时间统一覆盖成
    // commit 时刻 —— 命令耗时被伪造成上一条命令之后的空档，命令内所有行
    // 挤在同一个时间戳上（长作业如 tx batch 的进度时间线整体失效）。
    // rec->ts_us==0（时基未就绪的极端情形）才在本调用点兜底采样一次。
    // seq 仍由环分配（record_add 生成），与持久层 record_count 同口径。
    // 入环前过日志层的容量闸（KR-07）：READY 时可能同步 drain 腾空间，
    // IO_ERROR / 单条过大时拒写本条 —— 屏幕输出不受影响（emit_slice_to_front
    // 仍在后面照常执行）。
    struct sink_ctx { DmesgRingBuffer_v2* ring; };
    sink_ctx ctx{ s_ring };
    s_slice->for_each([](const exec_log_record* rec, void* ud) {
        sink_ctx* c = static_cast<sink_ctx*>(ud);
#ifdef KERNEL_MODE
        extern int rfs_log_ring_guard(uint32_t body_len);
        if (!rfs_log_ring_guard(rec->len)) return;
#endif
        const uint64_t ts = (rec->ts_us != 0) ? rec->ts_us : now_ts_us();
        c->ring->record_add(rec->len, rec->level, ts);
        c->ring->putsk(const_cast<char*>(rec->body), rec->len);
    }, &ctx);
    ++s_stats.slices_committed;
    s_stats.records_persisted += (uint64_t)s_slice->record_count();
#ifdef KERNEL_MODE
    // P2：命令边界是天然持久化点 —— 切片入环后 drain 一次。
    extern void rfs_log_ring_slice_done();
    rfs_log_ring_slice_done();
#endif
}

void kshell_v2::emit_slice_to_front()
{
    if (!s_front || !s_front->emit_one_run) return;
    s_front->emit_one_run(s_front->out_ctx, s_slice);
    ++s_stats.runs_emitted;
}

// ════════════════════════════════════════════════════════════════
// 内建命令
// ════════════════════════════════════════════════════════════════
bool kshell_v2::token_is(const token_t& t, const char* s)
{
    if (!t.str || !s) return false;
    int n = strlen_in_kernel(s);
    return t.len == (size_t)n && strcmp_in_kernel(t.str, s, (uint32_t)n) == 0;
}

namespace
{
// 风险级 → 中文标签
const char* risk_name(command_risk_level_t r)
{
    switch (r)
    {
        case command_risk_level_t::SAFE:      return "SAFE（只读）";
        case command_risk_level_t::WARNING:   return "WARNING（需注意）";
        case command_risk_level_t::DANGEROUS: return "DANGEROUS（危险）";
    }
    return "?";
}

// 风险级 → 总览用的短标签（与 risk_name 的中文长名分开：列表要窄，且
// 中文的显示宽度是 2 而字节数是 3，混进 %-Ns 对齐会歪）。
const char* risk_tag(command_risk_level_t r)
{
    switch (r)
    {
        case command_risk_level_t::SAFE:      return "SAFE";
        case command_risk_level_t::WARNING:   return "WARNING";
        case command_risk_level_t::DANGEROUS: return "DANGEROUS";
    }
    return "?";
}

// 逐行打印预排版中文文本：每行独立成一条 record（避单条超 LOG_LINE_MAX 截断）
void print_multiline(exec_log_slice& out, klog::level_t lvl, const char* text)
{
    if (text == nullptr)
    {
        out.print(lvl, "  （暂无详细说明）\n");
        return;
    }
    char line[512];
    const char* p = text;
    while (*p)
    {
        const char* e = p;
        while (*e && *e != '\n') ++e;
        size_t n = (size_t)(e - p);
        if (n >= sizeof(line)) n = sizeof(line) - 1;
        for (size_t i = 0; i < n; ++i) line[i] = p[i];
        line[n] = '\0';
        out.print(lvl, "  %s\n", line);
        p = (*e == '\n') ? (e + 1) : e;
    }
}
}  // namespace

KURD_t kshell_v2::cmd_help(const line_t* line, exec_log_slice& out)
{
    // ── 带参：help <命令名> ——arg0 标记目标命令，查红黑树节点里的用法/详情 ──
    if (line != nullptr && line->token_count >= 2)
    {
        char name[64];
        const token_t& t = line->tokens[1];
        size_t n = t.len;
        if (n >= sizeof(name)) n = sizeof(name) - 1;      // 命令名不会这么长；防御截断
        for (size_t i = 0; i < n; ++i) name[i] = t.str[i];
        name[n] = '\0';

        kshell_v2_cmd_t key{};
        key.name = name;                                  // 比较器只看 name
        const kshell_v2_cmd_t* c = s_cmd_tree ? s_cmd_tree->find(key) : nullptr;
        if (c == nullptr)
        {
            out.print(klog::level::WARNING, "未知命令: %s（输入 help 查看全部）\n", name);
            return kurd_fail(R_NOT_FOUND, EVT_HELP);
        }
        out.print(klog::level::INFO, "命令: %s\n", c->name);
        out.print(klog::level::INFO, "  简述: %s\n",
                  c->description ? c->description : "（无）");
        out.print(klog::level::INFO, "  风险: %s%s\n", risk_name(c->risk),
                  c->need_confirm ? "（执行前需二次确认）" : "");
        out.print(klog::level::INFO, "  用法:\n");
        print_multiline(out, klog::level::INFO, c->usage);
        out.print(klog::level::INFO, "  说明:\n");
        print_multiline(out, klog::level::INFO, c->detail);
        return kurd_ok(EVT_HELP);
    }

    // ── 无参：总览（一行一条 + 提示怎么查详情）──
    //   2026-12-03 设计方反馈：总览只有名字+简述，看不到风险级与是否需要
    //   二次确认，必须逐条 help <命令名> 才知道哪条会弹 confirm。这里把
    //   两列提到总览：风险级用注册表里的枚举名（SAFE/WARNING/DANGEROUS），
    //   确认位 yes/no。详情行仍走 help <命令名>。
    out.print(klog::level::INFO,
              "已注册命令（列：名称 / 风险 / 需二次确认 / 简述；"
              "输入 help <命令名> 查看用法与详细说明）:\n");
    if (s_cmd_tree && !s_cmd_tree->empty())
    {
        for (auto it = s_cmd_tree->begin(); it != s_cmd_tree->end(); ++it)
            out.print(klog::level::INFO, "  %-16s %-10s %-4s %s\n",
                      it->name, risk_tag(it->risk),
                      it->need_confirm ? "yes" : "no",
                      it->description ? it->description : "");
    }
    else
    {
        out.print(klog::level::INFO, "  (no commands registered)\n");
    }
    return kurd_ok(EVT_HELP);
}

// ── 对外接口 ②：统计快照（只读）──
//   注：本定义曾缺失（头文件有声明、cpp 无定义）→ 任何消费统计者会链接失败。
kshell_v2_stats kshell_v2::stats()
{
    return s_stats;
}

// ════════════════════════════════════════════════════════════════
// 模块无关的后台作业注册表（H1.5）
//
// 存储 = 4 格静态数组 + 定长名字，**不动态分配**；注册表只在模块初始化期
// 与 kshell 会话线程里被访问，不加锁（与命令树同一前提：注册早于会话）。
//
// 名字由本表**自持**（拷进 slot）：模块可以把 ops.name 指向临时/栈上文本，
// 注册后不再依赖它。重名 = 覆盖（幂等重注册不会耗尽槽位），并清掉旧的
// 「本轮已等过」标记 —— 那就是一次新的注册。
// ════════════════════════════════════════════════════════════════
namespace
{
constexpr uint32_t kJobNameMax    = 32;   // 含结尾 NUL
constexpr uint32_t kJobPollStepMs = 10;   // 轮询步长（kthread_sleep_hres 的惯用粒度）

struct job_slot
{
    bool     used;
    bool     timed_out;                 // 本轮会话里已经等超时过一次
    char     name[kJobNameMax];
    bool   (*pending)(void* ud);
    int    (*result)(void* ud);
    void*    ud;
};

job_slot s_jobs[KSHELL_V2_JOB_MAX];     // BSS 零初始化：used == false 即空闲

job_slot* job_find(const char* name)
{
    if (name == nullptr) return nullptr;
    for (uint32_t i = 0; i < KSHELL_V2_JOB_MAX; ++i)
    {
        if (!s_jobs[i].used) continue;
        if (strcmp_in_kernel(s_jobs[i].name, name) == 0) return &s_jobs[i];
    }
    return nullptr;
}

/// 名字有界拷贝；超长返回 false（不截断 —— 截断会让两个长名字撞车）。
bool job_name_copy(char* dst, const char* src)
{
    if (src == nullptr) return false;
    uint32_t n = 0;
    while (src[n] != '\0')
    {
        if (n + 1 >= kJobNameMax) return false;
        ++n;
    }
    for (uint32_t i = 0; i <= n; ++i) dst[i] = src[i];
    return true;
}
}  // namespace

bool kshell_v2_job_register(const kshell_v2_job_ops& ops)
{
    if (ops.name == nullptr || ops.pending == nullptr) return false;

    job_slot* slot = job_find(ops.name);
    if (slot == nullptr)
    {
        for (uint32_t i = 0; i < KSHELL_V2_JOB_MAX; ++i)
        {
            if (!s_jobs[i].used) { slot = &s_jobs[i]; break; }
        }
    }
    if (slot == nullptr) return false;          // 4 格全满
    if (!job_name_copy(slot->name, ops.name)) return false;

    slot->used      = true;
    slot->timed_out = false;
    slot->pending   = ops.pending;
    slot->result    = ops.result;
    slot->ud        = ops.ud;
    return true;
}

bool kshell_v2_job_reset_wait(const char* name)
{
    job_slot* slot = job_find(name);
    if (slot == nullptr) return false;
    slot->timed_out = false;
    return true;
}

bool kshell_v2_jobs_wait(uint32_t timeout_ms, const char** out_name,
                         bool* out_timed_out)
{
    if (out_name != nullptr)      *out_name      = nullptr;
    if (out_timed_out != nullptr) *out_timed_out = false;

    bool waited     = false;
    bool any_timeout = false;
    const char* first_timeout = nullptr;

    for (uint32_t i = 0; i < KSHELL_V2_JOB_MAX; ++i)
    {
        job_slot& j = s_jobs[i];
        if (!j.used || j.pending == nullptr) continue;
        if (j.timed_out) continue;              // 本轮已等过且超时：不再陪它等
        if (!j.pending(j.ud)) continue;         // 空闲：零开销

        waited = true;

        // ① 等待前先落盘：即使唤醒永久丢失，最后一份证据已经在盘上。
        //    `log flush` 走与 §7 收尾同一个入口（run_line）；它自己的失败
        //    不改变本次等待的结论 —— 等待与 flush 是两件事，别互相放大。
        //    这里在 get_line 内、任何 handler 之外，满足 run_line 的重入纪律。
        (void)kshell_v2::run_line("log flush");

        // ② 有界轮询（步长固定，不依赖带超时的条件变量）。
        bool done = false;
        uint32_t waited_ms = 0;
        for (;;)
        {
            if (!j.pending(j.ud)) { done = true; break; }
            if (waited_ms >= timeout_ms) break;
            kthread_sleep_hres((miusecond_time_stamp_t)kJobPollStepMs * 1000);
            waited_ms += kJobPollStepMs;
        }

        // ③ 超时：本作业本轮只等这一次，记下来交给调用方打印。
        if (!done)
        {
            j.timed_out = true;
            any_timeout = true;
            if (first_timeout == nullptr) first_timeout = j.name;
        }
    }

    if (out_name != nullptr)      *out_name      = first_timeout;
    if (out_timed_out != nullptr) *out_timed_out = any_timeout;
    return waited;
}
