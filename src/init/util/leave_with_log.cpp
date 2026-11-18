/**
 * leave_with_log.cpp — 组包 + 调用外部 sink（RavenFS 写路径）
 *
 * 本文件不碰任何块设备寄存器、不做 PCIe 枚举、不解析 RavenFS：
 * 只负责把 ring_log 的活体快照封成 [header][payload]，然后交给
 * init_leave_with_log_sink()。这样 Phase 4 的交接路径不会被存储栈的
 * 初始化细节污染，sink 也可以独立做单测/替换后端。
 */
#include "init/util/leave_with_log.h"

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
#include "init/core_hardwares/e1000e/e1000e_probe.h"  /* e1000e 契约探针（sink 之前） */
#include "init/core_hardwares/e1000e/e1000e_tx_hello.h" /* e1000e 第一帧 TX 冒烟 */
#include "init/core_hardwares/r8169/r8169_probe.h"    /* r8169 契约探针（sink 之前） */
#include "init/core_hardwares/r8169/r8169_clock_ruler.h" /* r8169 时基尺子实验（W-T1/T4） */
#include "init/core_hardwares/r8169/r8169_tx_timeline.h" /* r8169 完成语义实验（W-C1/W-W1） */
#include "init/core_hardwares/r8169/r8169_reset_experiment.h" /* r8169 复位判据实体机实验 */
#include "init/core_hardwares/r8169/r8169_tx_hello.h" /* r8169 首帧 TX 冒烟 */
#include "init/core_hardwares/r8169/r8169_fwd_window.h" /* r8169 对端转发窗口（W-W3） */
#include "init/core_hardwares/r8169/r8169_rx_window.h"   /* r8169 轮询收包闭环（W-R1） */
#include "init/core_hardwares/r8169/r8169_rx_reset.h"    /* 同轮复位后重收（W-R3） */
#include "init/core_hardwares/r8169/r8169_jumbo.h"        /* 9K 巨帧收发（W-J1） */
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
    if (!g_init_boot_cfg.leave_with_log) {
        return false;
    }

    /* ── e1000e 硬件契约探针（第一跳）──
     * 放在 target uuid 检查之前：它不需要 NVMe/落盘，只要 init 的 P1 还活着。
     * 这样即使目标卷 UUID 没配，也能用 `init.leave_with_log=1` +
     * `init.leave_with_log.e1000e_probe=1` 单独跑探针（日志留在 ring/UART）。
     * 探针只读寄存器；不启动 RX/TX，不碰中断/DMA。 */
    if (g_init_boot_cfg.leave_with_log_e1000e_probe) {
        (void)e1000e_probe(mmio_partition);
    } else {
        init_printk("e1000e: 总闸关闭（init.leave_with_log.e1000e_probe=0），跳过");
    }

    /* ── e1000e 第一帧 TX 冒烟（控制器原型）──
     * 独立总闸：会分配 DMA、改 TCTL/TDBAL 并真正发一帧广播 SpDB 帧。
     * 放在 target uuid/NVMe 之前；无论后面落盘是否成功，这一帧的日志都在 ring 里。 */
    if (g_init_boot_cfg.leave_with_log_e1000e_tx_hello) {
        (void)e1000e::e1000e_tx_hello(mmio_partition);
    } else {
        init_printk("e1000e: tx_hello 总闸关闭"
                    "（init.leave_with_log.e1000e_tx_hello=0），跳过");
    }

    /* ── r8169 硬件契约探针（第一跳，RTL8168 家族）──
     * 与 e1000e 探针同一位置纪律：sink 之前、target uuid 检查之前——
     * 不需要 NVMe/落盘，只要 init 的 P1 还活着，日志就留在 ring/UART 里。
     * 只读寄存器版面（含为读 BAR 临时开 Memory Space），不启动 RX/TX、
     * 不碰中断/DMA、不发起 ERI/CSI/OCP/PHY 间接访问。
     * 总闸：init.leave_with_log.r8169_probe（无 Realtek 网卡的机器
     * 扫空打一行即退，无副作用）。 */
    if (g_init_boot_cfg.leave_with_log_r8169_probe) {
        (void)r8169_probe(mmio_partition);
    } else {
        init_printk("r8169: 总闸关闭（init.leave_with_log.r8169_probe=0），跳过");
    }

    /* ── r8169 时基尺子（W-T1 + W-T4，独立实体机实验）──
     * 排在探针之后、复位实验之前：此刻设备还保持固件留下的状态，
     * W-T4 的"一圈多少 ns"不会踩在上一个实验的残值上。
     * 它只量平台/CPU + 只读 IntrStatus，不置 TxEnb、不发包、不改 PHY。 */
    if (g_init_boot_cfg.leave_with_log_r8169_clock_ruler) {
        (void)r8169::clock_ruler(mmio_partition);
    } else {
        init_printk("r8169: clock_ruler 总闸关闭"
                    "（init.leave_with_log.r8169_clock_ruler=0），跳过");
    }

    /* ── r8169 完成语义（W-C1 四信号 + W-W1 RMON，独立实体机实验）──
     * 会真发 12 帧、会触发 tally dump。排在复位实验之前：它自己会复位并
     * 重新 bring-up，且要在"固件留下的残值"上而不是在上一轮实验之后跑。 */
    if (g_init_boot_cfg.leave_with_log_r8169_tx_timeline) {
        (void)r8169::tx_timeline(mmio_partition);
    } else {
        init_printk("r8169: tx_timeline 总闸关闭"
                    "（init.leave_with_log.r8169_tx_timeline=0），跳过");
    }

    /* ── r8169 复位判据（独立实体机实验，第二跳 2b）──
     * 设计方 2026-11-04 第二节裁定：复位验证不塞进驱动路径，做成独立实验。
     * 它**会写假环基址并真复位芯片**，所以：① 自己的总闸，默认关；
     * ② 必须排在探针之后（探针要读“复位前的固件基线”）；
     * ③ 复位后芯片处于未初始化状态，后续驱动自行 bring-up。 */
    if (g_init_boot_cfg.leave_with_log_r8169_reset_experiment) {
        (void)r8169::reset_experiment(mmio_partition);
    } else {
        init_printk("r8169: reset_experiment 总闸关闭"
                    "（init.leave_with_log.r8169_reset_experiment=0），跳过");
    }

    /* ── r8169 首帧 TX 冒烟（第二跳 2c，3 轮幂等）──
     * 会分配 DMA、置 Command.BusMaster 并真发 3 帧广播 SpDB 帧。
     * 排在复位实验之后：两者都改设备状态，按“先取证后驱动”的顺序摆。 */
    if (g_init_boot_cfg.leave_with_log_r8169_tx_hello) {
        (void)r8169::tx_hello(mmio_partition);
    } else {
        init_printk("r8169: tx_hello 总闸关闭"
                    "（init.leave_with_log.r8169_tx_hello=0），跳过");
    }

    /* ── r8169 对端转发窗口（W-W3，独立实体机实验）──
     * 排在 tx_hello 之后：两者都完整 bring-up 一遍，但本实验**不做 settle**、
     * 每 100 ms 一档，专门去撞"链路 up 之后对端什么时候才开始转发"这段空白。
     * 它需要人肉配合：PSLaptop 侧同时跑 tools/spdb_rx.py 抓 0x88B5。 */
    if (g_init_boot_cfg.leave_with_log_r8169_fwd_window) {
        (void)r8169::fwd_window(mmio_partition);
    } else {
        init_printk("r8169: fwd_window 总闸关闭"
                    "（init.leave_with_log.r8169_fwd_window=0），跳过");
    }

    /* ── r8169 轮询收包闭环（W-R1，独立实体机实验）──
     * **被动**实验：自己不产流量，靠 PSLaptop 侧 `tools/spdb_tx.py --matrix
     * --count 0` 持续发帧。触发顺序是硬前提：先起对端、再点火这里。
     * 实验内部会等第一帧（≤10 s），等不到判 no_stimulus 而不是挂死 ——
     * 所以"忘了起对端"的代价是一轮 80 s，不是一台机器卡住。 */
    if (g_init_boot_cfg.leave_with_log_r8169_rx_window) {
        const char* v = g_init_boot_cfg.leave_with_log_r8169_rx_variant;
        uint32_t vlen = 0;
        while (v[vlen] != '\0' && vlen < BOOT_CFG_PATH_STR_MAX) ++vlen;
        (void)r8169::rx_window(mmio_partition, v, vlen);
    } else {
        init_printk("r8169: rx_window 总闸关闭"
                    "（init.leave_with_log.r8169_rx_window=0），跳过");
    }

    /* ── r8169 同轮复位后重收（W-R3，独立实体机实验）──
     * 一次开机里跑四个周期（control / soft / mac_reset / reinit），验
     * panic 转储广播的机制前置：复位打断正在收包的 MAC 之后，能否**零分配**
     * 地重新武装、继续收，以及复位后哪些寄存器会被芯片自己还原。
     * 同样是被动实验：先起对端 spdb_tx.py --matrix --count 0，再点火。 */
    if (g_init_boot_cfg.leave_with_log_r8169_rx_reset) {
        (void)r8169::rx_reset(mmio_partition);
    } else {
        init_printk("r8169: rx_reset 总闸关闭"
                    "（init.leave_with_log.r8169_rx_reset=0），跳过");
    }

    /* ── r8169 9K 巨帧收发（W-J1，独立实体机实验）──
     * RX：收对端的 B/L/J 三类；TX：发 1 帧 60B + 3 帧 9014B。
     * 前置（人在对端做）：`sudo ip link set <iface> mtu 9000`，然后
     * `spdb_tx.py --classes BLJ --count 0`；对端还要跑 spdb_rx.py 确认
     * 收到我们的巨帧（内核侧看不见对端）。 */
    if (g_init_boot_cfg.leave_with_log_r8169_jumbo) {
        (void)r8169::jumbo(mmio_partition);
    } else {
        init_printk("r8169: jumbo 总闸关闭"
                    "（init.leave_with_log.r8169_jumbo=0），跳过");
    }

    const char* uuid = g_init_boot_cfg.leave_with_log_target_uuid;
    if (uuid[0] == '\0') {
        init_printk("leave_with_log: 已启用但 target uuid 为空，跳过");
        return false;
    }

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
    while (n < BOOT_CFG_UUID_STR_MAX && uuid[n] != '\0') {
        h.target_uuid[n] = uuid[n];
        ++n;
    }
    h.target_uuid[n] = '\0';

    init_printk("leave_with_log: target=%s payload=%lu bytes records=%lu dump_full_ram=%u",
                h.target_uuid,
                (unsigned long)h.payload_bytes,
                (unsigned long)h.record_count,
                (unsigned)(g_init_boot_cfg.leave_with_log_dump_full_ram ? 1u : 0u));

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
    if (g_init_boot_cfg.leave_with_log_row_hammer) {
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
    if (g_init_boot_cfg.leave_with_log_dump_full_ram) {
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
