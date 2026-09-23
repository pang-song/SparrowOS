#include "shell/kshell.h"
#include "shell/kshell_commands.h"
#include "log/kout.h"
#include "arch/x86_64/core_hardwares/NVMe/NVMe_surface.h"

using namespace kio;

// ═══════════════════════════════════════════════════════════════════
//  前向声明：各模块命令处理函数
// ═══════════════════════════════════════════════════════════════════

// 已迁移到 kshell_v2 的子系统（旧 kshell 不再持有其命令/表/注册）：
//   · 内存操作      → src/memory/mem_kshell_commands.cpp            （register_mem_kshell_v2_commands）
//   · 中断递送框架  → src/arch/x86_64/Interrupts/interrupt_kshell_commands.cpp（register_intr_kshell_v2_commands）
//   · x86 架构诊断  → src/arch/x86_64/core_hardwares/x86_arch/x86_kshell_commands.cpp（register_x86_kshell_v2_commands）
//   这些表由 kshell_v2::register_builtin_commands() 统一灌进新框架的运行时红黑树。

// i8042 键盘诊断命令（src/arch/x86_64/core_hardwares/i8042_kshell.cpp）
extern KURD_t cmd_kbdstatus(const line_t* line);
extern KURD_t cmd_kbdevents(const line_t* line);
extern KURD_t cmd_kbdchars(const line_t* line);
extern KURD_t cmd_kbdmodifiers(const line_t* line);
extern KURD_t cmd_kdb(const line_t* line);
extern KURD_t cmd_kbdsubscribers(const line_t* line);
extern KURD_t cmd_kbdmonitor(const line_t* line);
extern KURD_t cmd_kbdtest(const line_t* line);
extern KURD_t cmd_i8042regs(const line_t* line);
extern KURD_t cmd_kbdled(const line_t* line);

// Platform system commands（src/firmware/uefi_kshell_commands.cpp）
extern KURD_t cmd_legacy_reboot(const line_t* line);
extern KURD_t cmd_get_macro_time(const line_t* line);
extern KURD_t cmd_set_marcro_time(const line_t* line);

// PCIe 观察命令（src/arch/x86_64/core_hardwares/pcie_kshell_commands.cpp）
extern KURD_t cmd_pcie_segs(const line_t* line);
extern KURD_t cmd_pcie_BDFs(const line_t* line);
extern KURD_t cmd_pcie_BDF(const line_t* line);

// ═══════════════════════════════════════════════════════════════════
//  i8042 键盘诊断命令表
// ═══════════════════════════════════════════════════════════════════

static command_entry_t g_i8042_command_table[] = {
    {"kbdstatus",      "Keyboard system overall status (brief/normal/full)",
        cmd_kbdstatus,      command_risk_level_t::SAFE, false},
    {"kbdevents",      "Event statistics (summary/rate/errors)",
        cmd_kbdevents,      command_risk_level_t::SAFE, false},
    {"kbdchars",       "Char buffer statistics (summary/distribution/drops)",
        cmd_kbdchars,       command_risk_level_t::SAFE, false},
    {"kbdmodifiers",   "Modifier key state (current/history/map)",
        cmd_kbdmodifiers,   command_risk_level_t::SAFE, false},
    {"kdb",            "Quick lock key status query",
        cmd_kdb,            command_risk_level_t::SAFE, false},
    {"kbdsubscribers", "Subscriber queue status (all/scancode/analyzed/char)",
        cmd_kbdsubscribers, command_risk_level_t::SAFE, false},
    {"kbdmonitor",     "Real-time event monitoring (events/chars/both)",
        cmd_kbdmonitor,     command_risk_level_t::SAFE, false},
    {"kbdtest",        "Interactive keyboard input test",
        cmd_kbdtest,         command_risk_level_t::SAFE, false},
    {"i8042regs",      "i8042 controller register state",
        cmd_i8042regs,       command_risk_level_t::SAFE, false},
    {"kbdled",         "Set keyboard LEDs (caps/num/scroll) [on|off|toggle] | <0..7>",
        cmd_kbdled,          command_risk_level_t::SAFE, false},
};

static constexpr size_t I8042_CMD_COUNT =
    sizeof(g_i8042_command_table) / sizeof(g_i8042_command_table[0]);

// ═══════════════════════════════════════════════════════════════════
//  Platform / miscellaneous system commands
// ═══════════════════════════════════════════════════════════════════

static command_entry_t g_platform_command_table[] = {
    {"legacy_reboot", "Reset via 0xcf9 port [--cold|--warm]",
        cmd_legacy_reboot,  command_risk_level_t::DANGEROUS, false},
    {"get_macro_time", "Read OS RTC-anchored calendar time",
        cmd_get_macro_time, command_risk_level_t::SAFE, false},
    {"set_marcro_time","Set OS time calibration offset (no RTC write)",
        cmd_set_marcro_time,command_risk_level_t::WARNING, false},
};

static constexpr size_t PLATFORM_CMD_COUNT =
    sizeof(g_platform_command_table) / sizeof(g_platform_command_table[0]);

// ═══════════════════════════════════════════════════════════════════
//  PCIe 观察命令表
// ═══════════════════════════════════════════════════════════════════

static command_entry_t g_pcie_command_table[] = {
    {"pcie_segs",  "List ECAM segments",
        cmd_pcie_segs,  command_risk_level_t::SAFE, false},
    {"pcie_BDFs",  "List PCIe devices in segment [--bus=N] [--class=0xCC] [--vendor=0xVVVV] [--bridge-only] [--tree]",
        cmd_pcie_BDFs,  command_risk_level_t::SAFE, false},
    {"pcie_BDF",   "Show PCIe device details <BDF> [--bars] [--caps] [--header] [--raw=OFF:LEN]",
        cmd_pcie_BDF,   command_risk_level_t::SAFE, false},
};

static constexpr size_t PCIE_CMD_COUNT =
    sizeof(g_pcie_command_table) / sizeof(g_pcie_command_table[0]);

// ═══════════════════════════════════════════════════════════════════
//  注册函数
// ═══════════════════════════════════════════════════════════════════

static void regist_table(command_entry_t* table, size_t count) {
    for (size_t i = 0; i < count; i++) {
        KURD_t r = kshell_framework_t::command_register(&table[i]);
        if (r.result != 0) {
            bsp_kout << "[KSHELL] Failed to register: " << table[i].name << kendl;
        }
    }
}

void register_i8042_kshell_commands() {
    regist_table(g_i8042_command_table, I8042_CMD_COUNT);
    bsp_kout << "[KSHELL] Registered " << I8042_CMD_COUNT
             << " i8042 keyboard debug commands" << kendl;
}

void register_platform_kshell_commands() {
    regist_table(g_platform_command_table, PLATFORM_CMD_COUNT);
    bsp_kout << "[KSHELL] Registered " << PLATFORM_CMD_COUNT
             << " platform system commands" << kendl;
}

void register_pcie_kshell_commands() {
    regist_table(g_pcie_command_table, PCIE_CMD_COUNT);
    bsp_kout << "[KSHELL] Registered " << PCIE_CMD_COUNT
             << " PCIe observe commands" << kendl;
}

KURD_t kshell_framework_t::initial_commands_regist()
{
    register_i8042_kshell_commands();
    register_platform_kshell_commands();
    register_pcie_kshell_commands();
    register_nvme_kshell_commands();
    return default_success();
}
