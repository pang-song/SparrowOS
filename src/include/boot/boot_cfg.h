#pragma once
#include <stdint.h>

// ════════════════════════════════════════════════════════════════
// boot_cfg — 启动期 override 字典：wire 契约 + kernel 侧落地（唯一来源）
//
// 本头是 boot.cfg 的【单一事实来源】，被两个世界共用：
//   · initramfs builder（host）：把 initramfs_config.json 的 "boot_cfg" 对象
//     按此处注册表序列化成 /boot.cfg blob，打进 initramfs.img；
//   · kernel.elf（src/utils/boot_cfg.cpp）：解析 blob → g_boot_cfg。
//   ——键 id / 键名 / blob 布局 / magic 全部只在这一处定义，两侧不得各自复现。
// 只用 <stdint.h>，无 STL / 无平台依赖，故可被 host 与 freestanding 同时包含。
//
// 新增一个配置键 = 仅两处：
//   ① 本文件：enum 加号 + BOOT_CFG_KEY_TABLE 加 {name,id}（builder 自动生效）；
//   ② kernel：boot_cfg.cpp 的 apply_record 加 case（语义落地）。
//   若 init.elf 也要消费该键，再由 init 侧加一个只认该 key id 的 case
//   （键名/id/线格式仍只来自本文件，不得复制）。
// ════════════════════════════════════════════════════════════════

// ── 键 id（wire 层稳定标识：勿复用、勿改号；新增一律往后追加）──
enum : uint16_t {
    BOOT_CFG_KEY_LOG_UART  = 1,   // 0/1：init_printk 文本后端 UART 开关（基址来自资产/包字段）
    BOOT_CFG_KEY_LOG_GOP   = 2,   // 0/1：init_printk 文本后端 GOP 控制台开关
    BOOT_CFG_KEY_YMIR_MODE = 3,   // 0=normal 1=test_mmu 2=test_wraith
    // 4：fpa.strategy —— 保留位（已设计、暂未接线）
    BOOT_CFG_KEY_KSHELL_FRONTEND = 5, // 0=none 1=screen 2=spdb_net 3=ci_magicbp
    // init.elf 日志落盘：0/1 开关；目标用 RavenFS volume UUID（36 字符字符串）
    BOOT_CFG_KEY_INIT_LEAVE_WITH_LOG = 6,
    BOOT_CFG_KEY_INIT_LEAVE_WITH_LOG_TARGET_UUID = 7,
    // init.elf 的 init_printk 文本后端：0/1 控制 GOP 是否输出
    BOOT_CFG_KEY_INIT_LOG_GOP = 8,
    // init.elf 日志落盘后是否再做一次全量物理 RAM dump（RavenFS .vmcore）
    BOOT_CFG_KEY_INIT_LEAVE_WITH_LOG_DUMP_FULL_RAM = 9,
    // panic.elf MVP 冒烟：1 = kernel_start 在 APs_bringup 前直接发动一次 panic
    BOOT_CFG_KEY_PANIC_MVP = 10,
    // init.elf 侧的行锤（Row Hammer）实验总闸：1 = 跑整套 R1..R5，
    // 0 = 整个业务跳过（不分配工作集、不写 MCHBAR、不打印任何实验行）。
    // 默认 0（fail-safe）：配置缺失/损坏时**不**让一台机器白跑 80 秒。
    BOOT_CFG_KEY_INIT_LEAVE_WITH_LOG_ROW_HAMMER = 11,
    // panic.elf 全量内存转储的目标卷：RavenFS volume UUID（36 字符文本）。
    // init.elf 在 Phase 4 把它解析成 16 字节二进制写进 bbs（panic 不解析文本），
    // panic.elf 拿裸 NVMe namespace 的首块 SB.uuid 与它比对，第一个匹配的挂载。
    // 与 init.leave_with_log.target_partition_uuid 分开：两者可以指同一个卷，
    // 但"日志落盘"和"panic 转储"是两条独立链路，不能因为改一条而连带改另一条。
    BOOT_CFG_KEY_PANIC_DUMP_TARGET_UUID = 12,
    // Intel PT 黑匣子：每处理器环形缓冲 = 128 KiB << value（value ∈ [0,16]）。
    // 值越大窗口越长、内存越多；boot 期由 BSP 一次性预分配全部处理器的环，
    // 分配失败或把空闲内存压到总预算 75% 以下 → boot fatal（见 PT bring-up）。
    // 缺省/越界 → 保持编译期默认（0 = 128 KiB/核）。
    BOOT_CFG_KEY_PT_RING_SHIFT = 13,
    // init.elf 侧的 e1000e 硬件契约探针总闸：1 = 在 leave_with_log 业务总线上
    // 找 I219、映射 BAR0、只读 dump 寄存器并做契约自检；0 = 整段跳过。
    // 默认 0：探针会临时改 PCI Command/BAR0（探测尺寸），不该在普通启动里跑。
    BOOT_CFG_KEY_INIT_LEAVE_WITH_LOG_E1000E_PROBE = 14,
    // init.elf 侧的 e1000e 第一帧 TX 冒烟：1 = 初始化单队列控制器并发一帧
    // dst=广播 / src=本机 MAC / EtherType=0x88B5 / payload="Hello,World"。
    // 默认 0：会分配 DMA、改 TCTL/TDBAL 并真正发包，不能混在普通启动里。
    BOOT_CFG_KEY_INIT_LEAVE_WITH_LOG_E1000E_TX_HELLO = 15,

    // ── B 段：硬性启动要求（0x0100..）──────────────────────────────
    // 本次启动的硬指标（key 名 require.*，value bool）。与 A 段（行为控制）
    // 语义彻底分开：A 段凑不齐只降级；B 段凑不齐 → boot fatal（收尸，见
    // init/init_fatal.h）。要求是【显式声明】的，不从 A 段派生。
    BOOT_CFG_KEY_REQUIRE_I8042 = 0x0100, // 1：要求本次 i8042 初始化成功，否则 boot fatal
};

// ── 键名注册表（JSON 里的字符串 ↔ id；builder 按此解析并校验，未知键即报错）──
struct boot_cfg_key_name_t {
    const char* name;
    uint16_t    id;
};
inline constexpr boot_cfg_key_name_t BOOT_CFG_KEY_TABLE[] = {
    { "log.uart",  BOOT_CFG_KEY_LOG_UART  },
    { "log.gop",   BOOT_CFG_KEY_LOG_GOP   },
    { "ymir.mode", BOOT_CFG_KEY_YMIR_MODE },
    { "kshell.frontend", BOOT_CFG_KEY_KSHELL_FRONTEND },
    { "require.i8042",   BOOT_CFG_KEY_REQUIRE_I8042 },
    { "init.leave_with_log", BOOT_CFG_KEY_INIT_LEAVE_WITH_LOG },
    { "init.leave_with_log.target_partition_uuid",
      BOOT_CFG_KEY_INIT_LEAVE_WITH_LOG_TARGET_UUID },
    { "init.log.gop", BOOT_CFG_KEY_INIT_LOG_GOP },
    { "init.leave_with_log.dump_full_ram",
      BOOT_CFG_KEY_INIT_LEAVE_WITH_LOG_DUMP_FULL_RAM },
    { "panic.mvp", BOOT_CFG_KEY_PANIC_MVP },
    { "init.leave_with_log.row_hammer_attackt_reasearch",
      BOOT_CFG_KEY_INIT_LEAVE_WITH_LOG_ROW_HAMMER },
    { "panic.dump.target_volume_uuid", BOOT_CFG_KEY_PANIC_DUMP_TARGET_UUID },
    { "pt.ring_shift", BOOT_CFG_KEY_PT_RING_SHIFT },
    { "init.leave_with_log.e1000e_probe",
      BOOT_CFG_KEY_INIT_LEAVE_WITH_LOG_E1000E_PROBE },
    { "init.leave_with_log.e1000e_tx_hello",
      BOOT_CFG_KEY_INIT_LEAVE_WITH_LOG_E1000E_TX_HELLO },
};
inline constexpr uint32_t BOOT_CFG_KEY_TABLE_COUNT =
    sizeof(BOOT_CFG_KEY_TABLE) / sizeof(BOOT_CFG_KEY_TABLE[0]);

// ── /boot.cfg blob 布局：[header][record × count][string pool] ──
// header 8B、record 16B → 全程 8 对齐，无需 pack/__attribute__。
// type=U64：value 是数值本体（旧 blob 的 reserved=0 天然等价）。
// type=STR：value 是相对 blob 起点的字节偏移，指向 pool 里的 NUL 结尾字符串。
//            pool 紧跟 record 数组之后，padding 不计入语义。
constexpr uint32_t BOOT_CFG_BLOB_MAGIC = 0x67664342u;   // 'B''C''f''g'（LE）

enum : uint16_t {
    BOOT_CFG_RECORD_U64 = 0,
    BOOT_CFG_RECORD_STR = 1,
};

// RavenFS volume UUID 的规范文本形态：8-4-4-4-12 = 36 字符（+ NUL）。
constexpr uint32_t BOOT_CFG_UUID_STR_MAX = 36;

struct boot_cfg_blob_header {
    uint32_t magic;   // BOOT_CFG_BLOB_MAGIC
    uint32_t count;   // 记录条数
};
struct boot_cfg_blob_record {
    uint16_t key;       // BOOT_CFG_KEY_*
    uint16_t type;      // BOOT_CFG_RECORD_U64 / BOOT_CFG_RECORD_STR
    uint64_t value;     // U64=数值；STR=blob 内字串偏移
};

static_assert(sizeof(boot_cfg_blob_header) == 8, "boot_cfg_blob_header must be 8 bytes");
static_assert(sizeof(boot_cfg_blob_record) == 16, "boot_cfg_blob_record must be 16 bytes");

// ────────────────────────────────────────────────────────────────
// 以下为 kernel.elf 侧落地（host builder 包含本头时仅作声明，不参与链接）
// ────────────────────────────────────────────────────────────────

// kthread_ymir 世界选择
enum class ymir_mode_t : uint8_t {
    NORMAL      = 0,   // 业务初始化（默认）
    TEST_MMU    = 1,   // 预留：MMU 压测分支
    TEST_WRAITH = 2,   // 预留：WRAITH 验收分支
};

// 日志文本后端开关（相互独立；环 ring_log 恒开，不在此列）
// 语义 = 「编译期默认 ⊕ /boot.cfg 覆盖」：
//   文件缺省 / 损坏 / 未知键 / 越界值 → 保持编译期默认；绝不 boot_halt。
// 默认：UART 开 / GOP 关 —— GOP 滚屏极慢，且与 init.elf 侧 INIT_LOG_GOP=0 同向。
// 形态：POD + 常量初始化（零全局构造）；无堆、无异常、无锁。
struct boot_cfg_t {
    bool        log_uart;   // init_printk → UART（基址动态）
    bool        log_gop;    // init_printk → GOP 文本控制台
    ymir_mode_t ymir;       // kthread_ymir 世界选择
    uint8_t     kshell_frontend; // shell 前端：0=none 1=screen 2=spdb_net 3=ci_magicbp
    // ── B 段：硬性启动要求（一个要求一个 bool；不进 blob 位图，纯 key-value）──
    // 不满足 → boot fatal（收尸）。默认全 false = 不强制任何要求。
    bool        require_i8042;   // require.i8042：本次启动 i8042 必须初始化成功
    // ── init.elf 日志落盘（init 消费；kernel 只原样保存，不执行写入）──
    bool        leave_with_log;  // init.leave_with_log：0/1
    char        leave_with_log_target_uuid[BOOT_CFG_UUID_STR_MAX + 1]; // RavenFS volume UUID 文本
    bool        leave_with_log_dump_full_ram; // init.leave_with_log.dump_full_ram：0/1
    bool        leave_with_log_row_hammer;    // init.leave_with_log.row_hammer_attackt_reasearch：0/1
    bool        leave_with_log_e1000e_probe;  // init.leave_with_log.e1000e_probe：0/1
    bool        leave_with_log_e1000e_tx_hello; // init.leave_with_log.e1000e_tx_hello：0/1
    bool        init_log_gop;    // init.log.gop：init_printk 的 GOP 文本后端
    uint8_t     panic_mvp;       // panic.mvp：冒烟场景 0=关 1=kernel_start(BSP独舞) 2=AP已落地 3=线程中 4=AP线程中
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
    // 待 kshell_v2 屏幕前端落地，再把此默认改为 SCREEN。
    .kshell_frontend = 3,   // = ci_magicbp
    .require_i8042 = false,
    .leave_with_log = false,
    .leave_with_log_target_uuid = { 0 },
    .leave_with_log_dump_full_ram = false,
    .leave_with_log_row_hammer = false,
    .leave_with_log_e1000e_probe = false,
    .leave_with_log_e1000e_tx_hello = false,
    .init_log_gop = false,
    .panic_mvp = 0,
    .panic_dump_target_uuid = { 0 },
    .pt_ring_shift = 0,
};

// 活体：常量初始化（无动态构造）。boot_cfg_load() 先归默认再逐键覆盖。
extern boot_cfg_t g_boot_cfg;

// 载入一次（幂等）：g_asset_table["initramfs movable"] → 主窗口重链 →
// initramfs_lookup("/boot.cfg") → blob 校验 → 逐记录 apply。
// 调用点：exec_env_prepare 内、init_panic_early_support()（PhyAddrAccessor 就绪）
//         之后、init_output_subsystem() 之前。
// 返回实际生效键数；0 = 无文件 / 损坏（此时 g_boot_cfg == 默认）。
uint32_t boot_cfg_load();
