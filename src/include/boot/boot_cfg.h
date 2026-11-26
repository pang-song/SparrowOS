#pragma once
#include <stdint.h>

// ════════════════════════════════════════════════════════════════
// boot_cfg — 启动期 override 配置（boot_cfg_blob v1，字符串键）
//
// 线格式（64B 头 / 偏移表 / 两个 FNV-1a 64 校验）见 abi/boot_cfg_blob.h；
// 只读解析器见 boot_blob_praser.hpp。本头只负责三件事：
//   ① 键名 / 类型 / 归属的【唯一注册表】BOOT_CFG_SCHEMA；
//   ② 取值落地结构 boot_cfg_t + 编译期默认 BOOT_CFG_DEFAULT；
//   ③ kernel 侧加载入口 boot_cfg_load()。
//
// 与旧纯文本形态的区别（2026-11 设计方拍板）：
//   · 镜像里是 blob（头 + 偏移表 + canonical 文本），不再是裸文本；
//   · 读取端先用 blob_praser 校验 magic / 版本 / 校验和 / 记录语法，
//     再按 schema 落地；键名仍然原样保留，人可读；
//   · 构建器不再认识任何键（只做"解析→排序→打包"），因此不存在第三份
//     键表；新增键不再需要改构建器 / 装配 / 补丁工具；
//   · 值一律按 schema 类型解析，类型错 / 越界 = 丢弃 + 计数，绝不强转。
//
// 新增一个键 = 两处：
//   ① 本文件 BOOT_CFG_SCHEMA 加一行（name / type / owner）；
//   ② 消费端 apply 加一个分支（只有对应 owner 的映像会消费它）。
// ════════════════════════════════════════════════════════════════

// ── schema：值的解释方式 ──
enum : uint8_t {
    BOOT_CFG_VAL_BOOL = 0,   // 只认 "0" / "1"
    BOOT_CFG_VAL_U64  = 1,   // 十进制无符号；范围由消费端定
    BOOT_CFG_VAL_TEXT = 2,   // 有界文本（UUID 36 字符）
};

// ── schema：谁消费这个键 ──
// 一份 /boot.cfg 喂多个映像，所以"不认识"要分两类：
//   foreign = schema 里有、但 owner 不是本映像；unknown = schema 里没有。
enum : uint8_t {
    BOOT_CFG_OWNER_INIT   = 1u << 0,
    BOOT_CFG_OWNER_KERNEL = 1u << 1,
    BOOT_CFG_OWNER_PANIC  = 1u << 2,   // panic.elf 消费（v10 起正式启用）
};

struct boot_cfg_key_spec {
    const char* name;
    uint8_t     type;
    uint8_t     owner;
};

inline constexpr boot_cfg_key_spec BOOT_CFG_SCHEMA[] = {
    // ── kernel 世界：日志后端 / 世界选择 / 前端 / 硬性要求 ──
    { "log.uart",   BOOT_CFG_VAL_BOOL, BOOT_CFG_OWNER_KERNEL },
    { "log.gop",    BOOT_CFG_VAL_BOOL, BOOT_CFG_OWNER_KERNEL },
    { "ymir.mode",  BOOT_CFG_VAL_U64,  BOOT_CFG_OWNER_KERNEL },
    { "kshell.frontend", BOOT_CFG_VAL_U64, BOOT_CFG_OWNER_KERNEL },
    // ── kshell_v2 SCRIPT 前端（initramfs 顺序脚本；见 Docs/kshell_v2/）──
    // 端口键是显式字符串 token，**单选**（不做位图多路转发）；
    // 未知 token 保持编译期默认并计 invalid（echo/review→NONE、finish→RESET）。
    { "kshell.script.path",          BOOT_CFG_VAL_TEXT, BOOT_CFG_OWNER_KERNEL },
    { "kshell.script.echo",          BOOT_CFG_VAL_TEXT, BOOT_CFG_OWNER_KERNEL },
    { "kshell.script.review",        BOOT_CFG_VAL_TEXT, BOOT_CFG_OWNER_KERNEL },
    { "kshell.script.review_wait_ms", BOOT_CFG_VAL_U64, BOOT_CFG_OWNER_KERNEL },
    // H1.5：每行命令前等待后台作业的上限（ms）。超时继续执行，不死等；
    // 0 = 不等待（只在取行时看一眼 pending，立刻走）。见 kshell.script.job_wait_ms。
    { "kshell.script.job_wait_ms",   BOOT_CFG_VAL_U64, BOOT_CFG_OWNER_KERNEL },
    { "kshell.script.finish",        BOOT_CFG_VAL_TEXT, BOOT_CFG_OWNER_KERNEL },
    { "require.i8042",   BOOT_CFG_VAL_BOOL, BOOT_CFG_OWNER_KERNEL },
    { "panic.mvp",       BOOT_CFG_VAL_U64,  BOOT_CFG_OWNER_KERNEL },
    { "pt.ring_shift",   BOOT_CFG_VAL_U64,  BOOT_CFG_OWNER_KERNEL },

    // ── init 世界：日志落盘 / 行锤总闸 / r8169 探针 ──
    { "init.leave_with_log", BOOT_CFG_VAL_BOOL, BOOT_CFG_OWNER_INIT },
    { "init.leave_with_log.target_partition_uuid", BOOT_CFG_VAL_TEXT, BOOT_CFG_OWNER_INIT },
    { "init.leave_with_log.dump_full_ram",        BOOT_CFG_VAL_BOOL, BOOT_CFG_OWNER_INIT },
    { "init.leave_with_log.row_hammer_attackt_reasearch", BOOT_CFG_VAL_BOOL, BOOT_CFG_OWNER_INIT },
    { "init.leave_with_log.r8169_probe",     BOOT_CFG_VAL_BOOL, BOOT_CFG_OWNER_INIT },
    { "init.leave_with_log.r8169_reset_experiment", BOOT_CFG_VAL_BOOL, BOOT_CFG_OWNER_INIT },
    { "init.leave_with_log.r8169_tx_hello", BOOT_CFG_VAL_BOOL, BOOT_CFG_OWNER_INIT },
    { "init.leave_with_log.r8169_clock_ruler", BOOT_CFG_VAL_BOOL, BOOT_CFG_OWNER_INIT },
    { "init.leave_with_log.r8169_tx_timeline", BOOT_CFG_VAL_BOOL, BOOT_CFG_OWNER_INIT },
    { "init.leave_with_log.r8169_fwd_window", BOOT_CFG_VAL_BOOL, BOOT_CFG_OWNER_INIT },
    { "init.leave_with_log.r8169_rx_window",  BOOT_CFG_VAL_BOOL, BOOT_CFG_OWNER_INIT },
    { "init.leave_with_log.r8169_rx_reset",   BOOT_CFG_VAL_BOOL, BOOT_CFG_OWNER_INIT },
    { "init.leave_with_log.r8169_jumbo",      BOOT_CFG_VAL_BOOL, BOOT_CFG_OWNER_INIT },
    { "init.leave_with_log.r8169_rx_variant", BOOT_CFG_VAL_TEXT, BOOT_CFG_OWNER_INIT },
    { "init.leave_with_log.r8169_phy_firmware", BOOT_CFG_VAL_TEXT, BOOT_CFG_OWNER_INIT },
    { "init.uart", BOOT_CFG_VAL_BOOL, BOOT_CFG_OWNER_INIT },
    { "init.log.gop", BOOT_CFG_VAL_BOOL, BOOT_CFG_OWNER_INIT },
    // ── panic 世界：转储行为总闸 / 全量转储目标卷（panic 自己从文本解析）──
    { "panic.dump", BOOT_CFG_VAL_U64, BOOT_CFG_OWNER_PANIC },
    { "panic.dump.target_volume_uuid", BOOT_CFG_VAL_TEXT, BOOT_CFG_OWNER_PANIC },
};
inline constexpr uint32_t BOOT_CFG_SCHEMA_COUNT =
    sizeof(BOOT_CFG_SCHEMA) / sizeof(BOOT_CFG_SCHEMA[0]);

// 键名查找（有界比较，不信任外部 NUL）。未登记返回 nullptr。
inline const boot_cfg_key_spec* boot_cfg_spec_find(const char* key, uint16_t len)
{
    for (uint32_t i = 0; i < BOOT_CFG_SCHEMA_COUNT; ++i) {
        const char* n = BOOT_CFG_SCHEMA[i].name;
        uint16_t j = 0;
        while (j < len && n[j] != '\0' && n[j] == key[j]) ++j;
        if (j == len && n[j] == '\0') return &BOOT_CFG_SCHEMA[i];
    }
    return nullptr;
}

// RavenFS volume UUID 的规范文本形态：8-4-4-4-12 = 36 字符（+ NUL）。
constexpr uint32_t BOOT_CFG_UUID_STR_MAX = 36;
// initramfs 内文件路径（如 "/firmware/rtl8168h-2.fw"）的上限（+ NUL）。
constexpr uint32_t BOOT_CFG_PATH_STR_MAX = 96;

// ────────────────────────────────────────────────────────────────
// 取值落地（init.elf / kernel.elf 各一份同名不同实例）
// 语义 = 「编译期默认 ⊕ /boot.cfg 覆盖」：
//   文件缺省 / 损坏 / 未知键 / 类型错 / 越界 → 保持编译期默认，绝不 boot_halt。
// 形态：POD + 常量初始化（零全局构造）；无堆、无异常、无锁。
// ────────────────────────────────────────────────────────────────

// kthread_ymir 世界选择
enum class ymir_mode_t : uint8_t {
    NORMAL        = 0,   // 业务初始化（默认）
    TEST_MMU      = 1,   // 预留：MMU 压测分支
    TEST_WRAITH   = 2,   // 预留：WRAITH 验收分支
    TEST_MEMDUMP  = 3,   // 启动期整卷转储（目标卷 = panic.dump.target_volume_uuid）
    TEST_SYNC     = 4,   // 睡眠同步原语合成回归（##SYNC_PASS## / ##SYNC_FAIL##）
};

// kshell_v2 SCRIPT 前端的可见性端口（kshell.script.echo / review）。
// 单选，不是位图：设计方拍板"只选一个输出端口，不做多路转发"。
enum class kshell_script_sink_t : uint8_t {
    NONE   = 0,   // 不打印（只入内存仓 + 落盘）
    UART   = 1,   // COM1（polling_puts，与 ##KSH_READY## 同一条路径）
    SCREEN = 2,   // GOP 主屏（借用 SCREEN 前端的 emit_one_run）
    DBGCON = 3,   // QEMU isa-debugcon（outb 0xE9）
};

// kshell.script.finish：log flush 之后的终局行为。
// `log flush` 本身是两种终局的公共步骤（设计方：最核心的是看到日志）。
enum class kshell_script_finish_t : uint8_t {
    RESET = 0,   // flush 之后走全局复位（drain+commit+释放租约+umount+x86 reset）
    NONE  = 1,   // flush 之后退出 kshell 线程（不释放卷租约；仅 VM/CI）
};

struct boot_cfg_t {
    bool        log_uart;   // init_printk → UART（基址动态）
    bool        log_gop;    // init_printk → GOP 文本控制台
    ymir_mode_t ymir;       // kthread_ymir 世界选择
    uint8_t     kshell_frontend; // shell 前端：0=none 1=screen 2=spdb_net 3=ci_magicbp 4=script
    // ── kshell_v2 SCRIPT 前端（initramfs 顺序脚本）──
    // 默认 /scripts/boot.txt 是只有注释的"空脚本"：工厂据此判该前端不可用，
    // 选择链落到 SCREEN（不会"跑完零命令 → RESET"造成重启循环）。
    char        kshell_script_path[BOOT_CFG_PATH_STR_MAX + 1];
    kshell_script_sink_t   kshell_script_echo;    // 中间可见性端口
    kshell_script_sink_t   kshell_script_review;  // 收尾审查端口
    uint32_t    kshell_script_review_wait_ms;     // 审查倒完后的等待（ms）
    // H1.5：每行命令前等待后台作业的上限（ms）。超时后该作业本轮不再等，
    // 继续执行下一行（日志已先 flush，证据不丢）。0 = 不等待。
    uint32_t    kshell_script_job_wait_ms;
    kshell_script_finish_t kshell_script_finish;  // flush 之后的终局
    // ── B 段：硬性启动要求（一个要求一个 bool；不进位图，纯 key-value）──
    // 不满足 → boot fatal（收尸）。默认全 false = 不强制任何要求。
    bool        require_i8042;   // require.i8042：本次启动 i8042 必须初始化成功
    // ── init.elf 日志落盘（init 消费；kernel 只原样保存，不执行写入）──
    bool        leave_with_log;  // init.leave_with_log：0/1
    char        leave_with_log_target_uuid[BOOT_CFG_UUID_STR_MAX + 1]; // RavenFS volume UUID 文本
    bool        leave_with_log_dump_full_ram; // init.leave_with_log.dump_full_ram：0/1
    bool        leave_with_log_row_hammer;    // init.leave_with_log.row_hammer_attackt_reasearch：0/1
    bool        leave_with_log_r8169_probe;   // init.leave_with_log.r8169_probe：0/1
    // 复位判据的独立实体机实验（会写假环址并真复位芯片，默认关）
    bool        leave_with_log_r8169_reset_experiment;
    // 首帧 TX 冒烟（3 轮幂等；会分配 DMA 并真发包，默认关）
    bool        leave_with_log_r8169_tx_hello;
    // 时基尺子实验（W-T1 delay 偏差 + W-T4 轮询一圈代价，同轮开机默认关）
    bool        leave_with_log_r8169_clock_ruler;
    // 完成语义实验（W-C1 四信号时序 + W-W1 RMON 自证；会真发帧，默认关）
    bool        leave_with_log_r8169_tx_timeline;
    // 对端转发窗口实验（W-W3：链路 up 后 100 ms 步进连发，不 settle，默认关）
    bool        leave_with_log_r8169_fwd_window;
    // RX 轮询收包闭环（W-R1：**被动**实验 —— 自己不产流量，靠对端持续发帧）
    bool        leave_with_log_r8169_rx_window;
    // 同轮开机内多次复位后仍能收（W-R3：panic 转储广播的机制前置；默认关）
    bool        leave_with_log_r8169_rx_reset;
    // 9K 巨帧收发（W-J1：TX 1x60B + 3x9014B，RX 收 B/L/J；默认关）
    bool        leave_with_log_r8169_jumbo;
    // W-R2 单变量消融选哪个变体（base / no_rxdvgate / accept0 / myphys_only /
    // maxsize96 / mar0_zero；空串 = base）。字符串而不是整数：现有 boot_cfg
    // 只有 bool01 与路径字符串两种解析器，加 int 类型是一次 schema 改动。
    char        leave_with_log_r8169_rx_variant[BOOT_CFG_PATH_STR_MAX + 1];
    // PHY 厂商固件在 initramfs 内的路径（空串 = 不播放）。
    // 解压后的裸 .fw 由构建期打进 initramfs（976 B 量级，不压缩）。
    char        leave_with_log_r8169_phy_fw[BOOT_CFG_PATH_STR_MAX + 1];
    // init.uart：init_printk 的 UART 文本后端（与 kernel 侧 log.uart 独立）。
    // 实体机是没有外显 UART 的现代 PC —— 这个开关的主要用途就是在那种机器上关掉它。
    bool        init_log_uart;
    bool        init_log_gop;    // init.log.gop：init_printk 的 GOP 文本后端
    uint8_t     panic_mvp;       // panic.mvp：冒烟场景 0=关 1=kernel_start(BSP独舞) 2=AP已落地 3=线程中 4=AP线程中
    // panic.dump：panic.elf 的转储行为总闸。
    //   0 = 不转储（默认，panic 只走串口/屏幕出口）
    //   1 = 全量物理 DRAM 转储（当前唯一实现的档位）
    //   >1 = 预留：将来若圈定专门转储范围再加；当前 schema 直接判非法、保持默认 0。
    uint8_t     panic_dump_mode;
    // panic.elf 全量内存转储目标卷（RavenFS volume UUID 文本；空串 = 未配置）
    char        panic_dump_target_uuid[BOOT_CFG_UUID_STR_MAX + 1];
    // pt.ring_shift：每处理器 PT 环大小 = 128 KiB << pt_ring_shift（0..16）
    uint8_t     pt_ring_shift;
    // uint8_t fpa_strategy; // 保留（未接线）
};

// 编译期默认 —— 单一来源；/boot.cfg 只做 override
inline constexpr boot_cfg_t BOOT_CFG_DEFAULT = {
    .log_uart = true,
    .log_gop  = false,
    .ymir     = ymir_mode_t::NORMAL,
    // 暂代默认 = ci_magicbp（魔法断点前端；能力不在时前端选择链会退老 kshell）。
    // 2026-11-25（§8.1 第二步）：默认改为 SCRIPT。默认脚本 /scripts/boot.txt 是
    // 空脚本（只有注释）→ SCRIPT 工厂判不可用 → 选择链降级 SCREEN。
    // 这样真实机器不会因为"跑完空脚本 → RESET"变成重启循环。
    .kshell_frontend = 4,   // = script（空脚本时降级 SCREEN）
    // SCRIPT 前端：默认路径指向随镜像打包的 /scripts/boot.txt（只有注释 = 空脚本）。
    // 空脚本 → 工厂判"该前端不可用" → 选择链落到 SCREEN（真机/VM 都能交互）。
    // 端口默认 NONE；finish 默认 RESET（真机会强制 RESET，NONE 只存在于 VM）。
    .kshell_script_path = "/scripts/boot.txt",
    .kshell_script_echo = kshell_script_sink_t::NONE,
    .kshell_script_review = kshell_script_sink_t::NONE,
    .kshell_script_review_wait_ms = 10000,
    // H1.5：30 s —— 足够覆盖一次 PHY bring-up（SWFLAG 1 s + ULP 2.5 s 量级），
    // 又不会在丢唤醒时把 shell 永久挂住（超时后照常继续，日志先落盘）。
    .kshell_script_job_wait_ms = 30000,
    .kshell_script_finish = kshell_script_finish_t::RESET,
    .require_i8042 = false,
    .leave_with_log = false,
    .leave_with_log_target_uuid = { 0 },
    .leave_with_log_dump_full_ram = false,
    .leave_with_log_row_hammer = false,
    .leave_with_log_r8169_probe = false,
    .leave_with_log_r8169_reset_experiment = false,
    .leave_with_log_r8169_tx_hello = false,
    .leave_with_log_r8169_clock_ruler = false,
    .leave_with_log_r8169_tx_timeline = false,
    .leave_with_log_r8169_fwd_window = false,
    .leave_with_log_r8169_rx_window = false,
    .leave_with_log_r8169_rx_reset = false,
    .leave_with_log_r8169_jumbo = false,
    .leave_with_log_r8169_rx_variant = { 0 },
    .leave_with_log_r8169_phy_fw = { 0 },
    .init_log_uart = true,   // = 编译期 INIT_LOG_UART；TCG 取证依赖串口，默认不改
    .init_log_gop = false,
    .panic_mvp = 0,
    .panic_dump_mode = 0,   // 默认不转储：落盘是重操作，必须显式开启
    .panic_dump_target_uuid = { 0 },
    .pt_ring_shift = 0,
};

// 解析统计：摸黑阶段不打印，先落在这里；boot_cfg_report() 输出子系统就绪后补打。
struct boot_cfg_stat {
    uint32_t applied;   // 本映像实际生效的键数
    uint32_t foreign;   // schema 有、但属于别的映像
    uint32_t unknown;   // schema 里根本没有（多半是笔误）
    uint32_t invalid;   // 类型错 / 越界，已丢弃
    uint8_t  status;    // blob_praser::prase_status 原值（0 = ok）
};

// 解析状态 → 稳定短名（取 blob_praser::prase_status；未知值返回 err_unknown）。
const char* boot_cfg_status_name(uint8_t status);

// ────────────────────────────────────────────────────────────────
// 共享 core（init / kernel / panic 三端同一份实现，见
// src/utils/boot_cfg_core.cpp）：
//   blob/size 指向一段**完整连续加载**的 boot_cfg_blob（v1 布局）；
//   owner_mask 指定本映像消费哪些键。函数先用 blob_praser 校验整份文件
//   （含 FNV-1a 64 与逐条记录语法），再按 schema 落地；整份坏 / 单键坏
//   都只回默认或丢该键，绝不 halt。
//   返回实际生效键数（仅 owner 命中的键）。
// ────────────────────────────────────────────────────────────────
uint32_t boot_cfg_apply_blob(const uint8_t* blob, uint32_t size,
                             uint8_t owner_mask,
                             boot_cfg_t* out, boot_cfg_stat* stat);

extern boot_cfg_t     g_boot_cfg;
extern boot_cfg_stat  g_boot_cfg_stat;

// 载入一次（幂等）：bbs boot_cfg_pa/size → PHYACC_VA → boot_cfg_apply_blob
// （blob_praser 校验整份文件 → 按 schema 逐键落地）。
// 调用点：exec_env_prepare 内、init_panic_early_support()（PhyAddrAccessor 就绪）
//         之后、init_output_subsystem() 之前。解析静默。
// 返回实际生效键数；0 = 无文件 / 损坏（此时 g_boot_cfg == 默认）。
uint32_t boot_cfg_load();

// 打印一行汇总（必须在输出子系统就绪后调用）。
void boot_cfg_report();
