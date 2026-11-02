/**
 * init_boot_cfg.cpp — init.elf 解析 /boot.cfg（共享 boot_cfg 线格式）
 *
 * 设计边界：
 *   · 线格式与 key id 只认 boot/boot_cfg.h；本文件不登记键名、不定义 magic；
 *   · 只落地 init 消费的键：
 *       init.leave_with_log                  → bool
 *       init.leave_with_log.target_partition_uuid → 36 字符 RavenFS volume UUID
 *       init.leave_with_log.dump_full_ram    → bool（sink 之后做全量 RAM dump）
 *       init.leave_with_log.row_hammer_attackt_reasearch → bool（行锤实验总闸）
 *       init.leave_with_log.e1000e_probe     → bool（e1000e 硬件契约探针总闸）
 *       init.leave_with_log.e1000e_tx_hello  → bool（e1000e 第一帧 TX 冒烟）
 *     其它键（kernel 的 log/ymir/kshell/require）在 init 世界保持默认；
 *   · 任何损坏（magic/count/长度/STR 偏移/NUL）都只丢弃该记录或整体回默认，
 *     绝不 init_fatal —— 日志功能坏了不能拖垮启动。
 */
#include "init/util/init_boot_cfg.h"

#include "initramfs/fs_format.h"
#include "init/initramfs_lookup.h"
#include "init/util/printk.h"

boot_cfg_t g_init_boot_cfg = BOOT_CFG_DEFAULT;   // 常量初始化，无动态构造

namespace {

void copy_uuid_text(char* dst, const char* src)
{
    uint32_t i = 0;
    while (i < BOOT_CFG_UUID_STR_MAX && src[i] != '\0') {
        dst[i] = src[i];
        ++i;
    }
    dst[i] = '\0';
}

}  // namespace

uint32_t init_boot_cfg_load(const initramfs_header* ramfs_va)
{
    g_init_boot_cfg = BOOT_CFG_DEFAULT;

    if (ramfs_va == nullptr) {
        return 0;
    }

    uint64_t cfg_sz = 0;
    const uint64_t cfg_va = initramfs_lookup(ramfs_va, "/boot.cfg", &cfg_sz);
    if (cfg_va == 0 || cfg_sz < sizeof(boot_cfg_blob_header)) {
        return 0;
    }

    const auto* h = reinterpret_cast<const boot_cfg_blob_header*>(cfg_va);
    if (h->magic != BOOT_CFG_BLOB_MAGIC) {
        return 0;
    }

    const uint64_t need = sizeof(boot_cfg_blob_header) +
                          static_cast<uint64_t>(h->count) * sizeof(boot_cfg_blob_record);
    if (cfg_sz < need) {
        return 0;
    }

    const auto* r = reinterpret_cast<const boot_cfg_blob_record*>(h + 1);
    uint32_t applied = 0;

    for (uint32_t i = 0; i < h->count; ++i) {
        const char* str = nullptr;
        if (r[i].type == BOOT_CFG_RECORD_STR) {
            if (r[i].value >= cfg_sz) {
                continue;
            }
            const char* p = reinterpret_cast<const char*>(h) + r[i].value;
            const uint64_t limit = cfg_sz - r[i].value;
            bool terminated = false;
            for (uint64_t k = 0; k < limit; ++k) {
                if (p[k] == '\0') {
                    terminated = true;
                    break;
                }
            }
            if (!terminated) {
                continue;
            }
            str = p;
        } else if (r[i].type != BOOT_CFG_RECORD_U64) {
            continue;   // 未知类型：前向兼容忽略
        }

        switch (r[i].key) {
            case BOOT_CFG_KEY_INIT_LEAVE_WITH_LOG:
                if (r[i].type == BOOT_CFG_RECORD_U64) {
                    g_init_boot_cfg.leave_with_log = (r[i].value != 0);
                    ++applied;
                }
                break;
            case BOOT_CFG_KEY_INIT_LEAVE_WITH_LOG_TARGET_UUID:
                if (r[i].type == BOOT_CFG_RECORD_STR) {
                    copy_uuid_text(g_init_boot_cfg.leave_with_log_target_uuid, str);
                    ++applied;
                }
                break;
            case BOOT_CFG_KEY_INIT_LEAVE_WITH_LOG_DUMP_FULL_RAM:
                if (r[i].type == BOOT_CFG_RECORD_U64) {
                    g_init_boot_cfg.leave_with_log_dump_full_ram = (r[i].value != 0);
                    ++applied;
                }
                break;
            case BOOT_CFG_KEY_INIT_LEAVE_WITH_LOG_ROW_HAMMER:
                if (r[i].type == BOOT_CFG_RECORD_U64) {
                    g_init_boot_cfg.leave_with_log_row_hammer = (r[i].value != 0);
                    ++applied;
                }
                break;
            case BOOT_CFG_KEY_INIT_LEAVE_WITH_LOG_E1000E_PROBE:
                if (r[i].type == BOOT_CFG_RECORD_U64) {
                    g_init_boot_cfg.leave_with_log_e1000e_probe = (r[i].value != 0);
                    ++applied;
                }
                break;
            case BOOT_CFG_KEY_INIT_LEAVE_WITH_LOG_E1000E_TX_HELLO:
                if (r[i].type == BOOT_CFG_RECORD_U64) {
                    g_init_boot_cfg.leave_with_log_e1000e_tx_hello =
                        (r[i].value != 0);
                    ++applied;
                }
                break;
            case BOOT_CFG_KEY_INIT_LOG_GOP:
                if (r[i].type == BOOT_CFG_RECORD_U64) {
                    g_init_boot_cfg.init_log_gop = (r[i].value != 0);
                    ++applied;
                }
                break;
            case BOOT_CFG_KEY_PANIC_DUMP_TARGET_UUID:
                // init 不消费（panic.elf 用），但 Phase 4 要把它写进 bbs：
                // 文本 → 16 字节的转换只在 bbs 交接点做一次。
                if (r[i].type == BOOT_CFG_RECORD_STR) {
                    copy_uuid_text(g_init_boot_cfg.panic_dump_target_uuid, str);
                    ++applied;
                }
                break;
            default:
                break;   // kernel 世界的键：init 不消费
        }
    }

    // init_printk 的 GOP 后端是【运行期】开关：配置文件缺省时保持编译期默认，
    // 有键则按值覆盖（init.log.gop=1 → 打，0 → 不打）。
    init_printk_set_gop(g_init_boot_cfg.init_log_gop);
    init_printk("boot_cfg: init.log.gop=%u row_hammer=%u e1000e_probe=%u "
                "e1000e_tx_hello=%u",
                (unsigned)(g_init_boot_cfg.init_log_gop ? 1u : 0u),
                (unsigned)(g_init_boot_cfg.leave_with_log_row_hammer ? 1u : 0u),
                (unsigned)(g_init_boot_cfg.leave_with_log_e1000e_probe ? 1u : 0u),
                (unsigned)(g_init_boot_cfg.leave_with_log_e1000e_tx_hello ? 1u : 0u));

    return applied;
}
