/**
 * boot_salt.cpp — init.elf 侧：生成本次启动的冻结盐并登记为资产
 *
 * 设计要点（与 abi/boot_salt.h 的头注一致，这里只记实现取舍）：
 *   · 种子只在这里**采样一次**：RTC 秒（init_time_now.posix_s）、秒内纳秒
 *     （init_time_now.nanoseconds）、TSC 原始值、HPET 微秒、SMBIOS 的
 *     uuid / serial / model / board_model。禁止别处再 time_now 造第二份。
 *   · hash 用栈内 xxh64（rfs_dentry 的 xxh64_seed0 + 流式），不引 SHA：
 *     盐是公开文件名区分符，无对抗，不需要密码学强度。
 *   · 16 字节 digest = 两次 xxh64（第二个带域分隔串），编码只取前 100 bit。
 *   · SMBIOS 缺失不 fail：机器字段全零照常出盐，只损失跨机区分/机器抖动。
 *
 * 时点：Phase 1a（smbios_facts_publish 末尾）。此时 HPET 微秒是 0 也无妨
 * （hpet_early 之前），其余字段照常参与。
 */
#include "init/util/boot_salt.h"

#include "abi/asset_names.h"
#include "abi/platform_facts.h"
#include "init/phase_3.h"               // asset_reg_add
#include "init/util/init_time.h"        // init_time_now / init_tsc_now
#include "init/util/printk.h"           // init_printk
#include "init/ravenfs/rfs_dentry.h"     // rfs::xxh64_seed0 / 流式 xxh64

extern "C" uint64_t now_ts_us();         // HPET 微秒（hpet_early；无 HPET 恒 0）

namespace {

boot_salt_t g_salt{};
bool        g_ready = false;

/// 参与 hash 的种子。字段顺序/大小固定，跨次启动只靠内容区分。
struct boot_seed {
    uint64_t posix_s;                          ///< RTC 秒（主跨 boot 熵）
    uint64_t nanos;                            ///< 秒内纳秒（TSC/HPET 外推）
    uint64_t tsc;                              ///< TSC 原始值（抖动兜底）
    uint64_t hpet_us;                          ///< HPET 微秒（暖复位抖动）
    uint8_t  machine_uuid[MACHINE_UUID_LEN];   ///< SMBIOS Type 1 UUID
    char     machine_serial[MACHINE_SERIAL_MAX];
    char     machine_model[MACHINE_MODEL_MAX];
    char     board_model[BOARD_MODEL_MAX];
};

/// 第二个 xxh64 的域分隔串（避免与第一个 hash 同输入）。
constexpr char kDomain2[] = "sparrowos/boot_salt/v1";

} // namespace

const boot_salt_t* boot_salt_current()
{
    return g_ready ? &g_salt : nullptr;
}

void boot_salt_publish(const platform_facts_t* facts)
{
    if (g_ready) return;
    g_ready = true;

    boot_seed seed{};
    wall_clock_point_t wc{};
    init_time_now(&wc);
    seed.posix_s = wc.posix_s;
    seed.nanos   = wc.nanoseconds;
    seed.tsc     = init_tsc_now();
    seed.hpet_us = now_ts_us();

    if (facts != nullptr) {
        __builtin_memcpy(seed.machine_uuid, facts->machine_uuid, MACHINE_UUID_LEN);
        __builtin_memcpy(seed.machine_serial, facts->machine_serial, MACHINE_SERIAL_MAX);
        __builtin_memcpy(seed.machine_model, facts->machine_model, MACHINE_MODEL_MAX);
        __builtin_memcpy(seed.board_model, facts->board_model, BOARD_MODEL_MAX);
    }

    __builtin_memset(&g_salt, 0, sizeof(g_salt));

    /* 两个 8B hash → 16B digest；第二路带域分隔，避免两半同分布。 */
    const uint64_t h0 = rfs::xxh64_seed0(&seed, sizeof(seed));

    rfs::xxh64_state hs;
    rfs::xxh64_reset(&hs);
    rfs::xxh64_update(&hs, &seed, sizeof(seed));
    rfs::xxh64_update(&hs, kDomain2, sizeof(kDomain2) - 1);
    const uint64_t h1 = rfs::xxh64_digest(&hs);

    __builtin_memcpy(g_salt.digest, &h0, sizeof(h0));
    __builtin_memcpy(g_salt.digest + sizeof(h0), &h1, sizeof(h1));
    g_salt.struct_bytes   = sizeof(boot_salt_t);
    g_salt.layout_version = BOOT_SALT_LAYOUT_VERSION;
    boot_salt_encode(g_salt.digest, g_salt.text);

    (void)asset_reg_add(asset_names::boot_salt, &g_salt);

    init_printk("boot_salt: %s (rtc=%lu ns=%u tsc=%lu hpet_us=%lu smbios=%u)",
                g_salt.text,
                (unsigned long)seed.posix_s, (unsigned)seed.nanos,
                (unsigned long)seed.tsc, (unsigned long)seed.hpet_us,
                (unsigned)(facts != nullptr ? 1u : 0u));
}
