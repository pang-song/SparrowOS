/**
 * leave_with_log.cpp — 组包 + 调用外部 sink（RavenFS 写路径）
 *
 * 本文件不碰任何块设备寄存器、不做 PCIe 枚举、不解析 RavenFS：
 * 只负责把 ring_log 的活体快照封成 [header][payload]，然后交给
 * init_leave_with_log_sink()。这样 Phase 4 的交接路径不会被存储栈的
 * 初始化细节污染，sink 也可以独立做单测/替换后端。
 */
#include "init/util/leave_with_log.h"

#include "boot/boot_cfg_view.h"          /* knob_bool：去中心化现场取值 */
#include "boot_blob_praser.hpp"          /* blob_praser：已校验只读视图 */
#include "init/util/init_boot_cfg.h"
#include "init/util/ring_log.h"
#include "init/util/printk.h"
#include "util/fullmemdump.h"
#include "init/util/init_time.h"          /* init 世界的 fmd_time_fn 实现 */
#include "init/core_hardwares/nvme_init_env.h"
#include "init/pages_alloc.h"          /* basic_allocator::get_pure_memory_view */
#include "init/kernel_mmu.h"           /* g_phy_window_vbase */
#include "init/init_asset_registry.h"  /* g_asset_registry：kernel 四段 / GS 复合体 */
#include "abi/asset_names.h"           /* asset_names::kernel_* / gs_complexes */
#include "init/rowhammer/rowhammer_attack.h"  /* 行锤攻击业务入口（sink 之前） */
#include "init/trimmed_ravenfs_driver.hpp"  /* ravenfs_entity_t（dump 用） */
#include <ravenfs/rc.hpp>

/* 本世界（init.elf）的环境装配表：定义在 src/init/ravenfs/rfs_platform_init.cpp。
 * 不放进 rfs_platform.h 头里是为了让三个世界各自的同名符号互不干扰
 * （三个 TU 分别只链接进 init.elf / panic.elf / kernel.elf）。 */
namespace rfs {
const rfs_env_t* env();
}

bool init_leave_with_log(mmu_partition& mmio_partition,
                         uint32_t logical_processor_count)
{
    const blob_praser* const cfg = init_boot_cfg_view();

    bool enabled = false;
    if (!knob_bool(cfg, "init.leave_with_log", &enabled) || !enabled) {
        return false;
    }

    // target uuid 是 TEXT：现场取切片，自己按 36 字符上限拷贝（不做 NUL 假设）。
    const char* uuid_src = nullptr;
    uint32_t    uuid_len = 0;
    if (cfg == nullptr ||
        !cfg->find("init.leave_with_log.target_partition_uuid",
                   &uuid_src, &uuid_len) ||
        uuid_len == 0) {
        init_printk("leave_with_log: 已启用但 target uuid 为空，跳过");
        return false;
    }

    // 两个可选开关就地取值，默认 false（键缺失 / 非法 = 关）。
    bool dump_full_ram = false;
    knob_bool(cfg, "init.leave_with_log.dump_full_ram", &dump_full_ram);
    bool row_hammer = false;
    knob_bool(cfg, "init.leave_with_log.row_hammer_attackt_reasearch",
              &row_hammer);

    const DmesgRingBuffer_soul* soul = ring_log.get_soul();
    if (soul == nullptr || soul->buff == nullptr || soul->buffSize == 0) {
        init_printk("leave_with_log: ring_log 未绑定，跳过");
        return false;
    }

    leave_with_log_header h{};
    h.magic          = LEAVE_WITH_LOG_MAGIC;
    h.version        = LEAVE_WITH_LOG_VERSION;
    h.header_bytes   = (uint16_t)sizeof(leave_with_log_header);
    h.payload_bytes  = soul->buffSize;
    h.total_bytes    = (uint64_t)sizeof(leave_with_log_header) + soul->buffSize;
    h.record_count   = soul->accumulate_record_count;
    h.mileage        = soul->accumulate_mileage;
    h.buff_size      = soul->buffSize;

    uint32_t n = 0;
    while (n < BOOT_CFG_UUID_STR_MAX && n < uuid_len) {
        h.target_uuid[n] = uuid_src[n];
        ++n;
    }
    h.target_uuid[n] = '\0';

    init_printk("leave_with_log: target=%s payload=%lu bytes records=%lu dump_full_ram=%u",
                h.target_uuid,
                (unsigned long)h.payload_bytes,
                (unsigned long)h.record_count,
                (unsigned)(dump_full_ram ? 1u : 0u));

    // 真正的大显身手：关 DMAR → PCIe 找全部 NVMe → 初始化 → 逐 NS 首块比对
    // RavenFS v2.0 superblock + UUID。env 析构时关闭全部控制器。
    nvme::init_env env(mmio_partition);
    if (!env.startup()) {
        init_printk("leave_with_log: NVMe 启动失败，放弃落盘");
        env.shutdown();
        return false;
    }

    blk::device* target = env.find_ravenfs_uuid(h.target_uuid);
    if (target == nullptr) {
        init_printk("leave_with_log: 未找到 UUID=%s 的 RavenFS volume，放弃落盘",
                    h.target_uuid);
        env.shutdown();
        return false;
    }

    init_printk("leave_with_log: 命中 %s（uuid=%s）", target->name(), h.target_uuid);

    // 弱符号未链接 = RavenFS 写文件路径尚未接线。只报一条，不 halt。
    if (init_leave_with_log_sink == nullptr) {
        init_printk("leave_with_log: sink 未接线（RavenFS 写文件路径缺失），"
                    "日志仅保留在 ring_log");
        env.shutdown();
        return false;
    }

    // ── Row Hammer 研究（init 侧第一步）：落盘前把"这台机器是谁"打进 ring ──
    //   放在 sink 之前是设计方定的位置：sink 把整条 ring 写成
    //   init_log_<salt>.txt，于是设备身份与后续实验结果落在同一份文件里。
    //   本函数只读资产表、只打印，读不到也不影响启动。
    //   总闸由 /boot.cfg 的 init.leave_with_log.row_hammer_attackt_reasearch 控制：
    //   1 = 跑整套 R1..R5；0（或键缺失） = 整个业务跳过 —— 不分配工作集、
    //   不写 MCHBAR、不产生任何实验行。默认 0：配置坏了也不该让机器白跑 80 秒。
    if (row_hammer) {
        rowhammer_attack(mmio_partition);
    } else {
        init_printk("rowhammer: 总闸关闭"
                    "（init.leave_with_log.row_hammer_attackt_reasearch=0），跳过");
    }

    /* ── 可选：在 sink 之前先落一份全量物理 RAM（RavenFS 上的 .vmcore）──
     * 只在 /boot.cfg 的 init.leave_with_log.dump_full_ram=1 时执行。
     * 必须在 env.shutdown() 之前：target 的控制器/命名空间还活着。
     * fullmemdump 自己会挂载/卸载一个 entity，与 sink 的实体互不相干。
     * 顺序放在 sink 之前：这样转储过程自己产生的记录也能进这次落盘的 ring
     * （header 快照已随之移到 sink 之前刷新，见下方）。 */
    bool dump_ok = true;
    if (dump_full_ram) {
        uint64_t segcnt = 0;
        phymem_segment* view = basic_allocator::get_pure_memory_view(&segcnt);
        if (view == nullptr || segcnt == 0) {
            init_printk("fullmemdump: pure memory view 不可用（segcnt=%lu），跳过",
                        (unsigned long)segcnt);
            dump_ok = false;
        } else {
            int eres = RC_ERR_STATE;
            ravenfs_entity_t fs(target, &eres, rfs::env());   // 作用域结束 = 卸载 + sync
            if (eres != RC_OK) {
                init_printk("fullmemdump: RavenFS 挂载失败 res=%d", eres);
                dump_ok = false;
            } else {
                /* note 静态部分：CPU 拓扑 / GS 复合体基址 / 内核四段。
                 * 资产树在 phase_3a/3b 已登记（kernel_code/data/rodata/bss、
                 * gs_complexes），这里只查表，不重新推算物理地址。 */
                SparrowOS_note_struct_t note{};
                note.logical_processor_count = logical_processor_count;
                note.executor_x2apic_id      = init_time_x2apic_id();

                auto read_iv = [](const char* asset_name) -> const vm_interval* {
                    if (g_asset_registry == nullptr) return nullptr;
                    const asset_entry_t* e = g_asset_registry->read(asset_name);
                    return (e != nullptr)
                               ? static_cast<const vm_interval*>(e->data)
                               : nullptr;
                };
                if (const vm_interval* gs = read_iv(asset_names::gs_complexes))
                    note.GS_complex_base = gs->pbase();

                /* 下标契约来自 abi/sparrowos_vmcore.h（SPARROWOS_KSEG_*），
                 * 与 phase_3a 的资产登记一一对应，这里显式写死映射而非
                 * 数组循环 —— 顺序是盘上格式的一部分，改名漏改要编译期可见。 */
                if (const vm_interval* iv = read_iv(asset_names::kernel_code))
                    note.kintervals[SPARROWOS_KSEG_TEXT] = *iv;
                if (const vm_interval* iv = read_iv(asset_names::kernel_data))
                    note.kintervals[SPARROWOS_KSEG_DATA] = *iv;
                if (const vm_interval* iv = read_iv(asset_names::kernel_rodata))
                    note.kintervals[SPARROWOS_KSEG_RODATA] = *iv;
                if (const vm_interval* iv = read_iv(asset_names::kernel_bss))
                    note.kintervals[SPARROWOS_KSEG_BSS] = *iv;

                /* v2：镜像身份。phase_3a 在加载 kernel.elf 时抄出的那份资产，
                 * 这里原样搬进 note —— 不重算（重算 = 对不上文件）。 */
                if (g_asset_registry != nullptr) {
                    if (const asset_entry_t* e =
                            g_asset_registry->read(asset_names::kernel_build_id_struct)) {
                        if (e->data != nullptr) {
                            const kernel_identity_t* kid =
                                static_cast<const kernel_identity_t*>(e->data);
                            if (kernel_identity_is_usable(kid)) note.kernel_id = *kid;
                        }
                    }
                }

                fullmemdump_info_t pkt{};
                pkt.pure_view        = view;
                pkt.segs_count       = segcnt;
                pkt.dir_path         = "/";
                pkt.name             = nullptr;          /* 自动合成 */
                pkt.name_prefix      = "sparrowOS_full_mem";
                pkt.phyaddr_access_window_base = g_phy_window_vbase;
                pkt.fs               = &fs;
                pkt.notes            = nullptr;          /* Phase 4 无 CPU 寄存器快照 */
                pkt.notes_bytes      = 0;
                pkt.time_fn          = &init_time_now;   /* 平台时间源注入 */
                pkt.os_note          = &note;            /* 时间/字节数由 dump 回填 */
                const int drc = fullmemdump(&pkt);
                init_printk("fullmemdump: rc=%d name=%s bytes=%lu start=%lu end=%lu "
                            "cpus=%u apic=%u gs=0x%lx",
                            drc, (pkt.name != nullptr) ? pkt.name : "(none)",
                            (unsigned long)note.all_dump_bytes_count,
                            (unsigned long)note.dump_start_posix_s,
                            (unsigned long)note.dump_end_posix_s,
                            (unsigned)note.logical_processor_count,
                            (unsigned)note.executor_x2apic_id,
                            (unsigned long)note.GS_complex_base);

                char bid_hex[2 * KERNEL_BUILD_ID_MAX + 1];
                static const char k_digits[] = "0123456789abcdef";
                const uint32_t bid_n =
                    (note.kernel_id.build_id_len > KERNEL_BUILD_ID_MAX)
                        ? KERNEL_BUILD_ID_MAX
                        : note.kernel_id.build_id_len;
                for (uint32_t i = 0; i < bid_n; ++i) {
                    bid_hex[2 * i]     = k_digits[(note.kernel_id.build_id[i] >> 4) & 0xF];
                    bid_hex[2 * i + 1] = k_digits[note.kernel_id.build_id[i] & 0xF];
                }
                bid_hex[2 * bid_n] = '\0';
                init_printk("fullmemdump: note v2 identity build_id=%s segs=%u/4 "
                            "usable=%s",
                            (bid_n != 0) ? bid_hex : "(none)",
                            (unsigned)__builtin_popcount(note.kernel_id.seg_hash_mask),
                            kernel_identity_is_usable(&note.kernel_id) ? "yes" : "NO");
                dump_ok = (drc == 0);
            }
        }
    }
    /* 最后一次 ring 写入可能就是上面的转储过程；header 的里程/条数快照必须
     * 在 sink 之前刷新 —— 否则读回方按 mileage 重建环形顺序时，会把这些记录
     * 当成"尚未提交的尾巴"丢掉。payload 是本刻的活体缓冲，header 就必须是
     * 本刻口径。 */
    h.record_count = soul->accumulate_record_count;
    h.mileage      = soul->accumulate_mileage;

    const int rc = init_leave_with_log_sink(
        &h, soul->buff, soul->buffSize, h.target_uuid, target);
    init_printk("leave_with_log: sink rc=%d", rc);
    env.shutdown();   // 出函数必须关机所有 NVMe
    return (rc == 0) && dump_ok;
}
