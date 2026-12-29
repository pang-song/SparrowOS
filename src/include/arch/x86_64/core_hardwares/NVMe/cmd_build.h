#pragma once
/**
 * cmd_build.h — NVMe 命令构造层（三端共用：kernel.elf / init.elf / panic.elf）
 *
 * ════════════════════════════════════════════════════════════════
 * 定位
 * ════════════════════════════════════════════════════════════════
 * 只做一件事：把「命令语义」翻译成 `submit_command_common` 的位布局。
 *
 *   输入：操作码 + 命令特定字段（NSID / SLBA / NLB / PRP / 位域）
 *   输出：64 字节的提交命令（cid 由提交端填，这里永远留 0）
 *   副作用：无。不碰寄存器、不分配内存、不读写全局状态、不返回错误码。
 *
 * 因此本层可以被三种环境同时编译：
 *   · kernel.elf   —— 中断 + 调度 + 锁世界（NVMe_Controller）
 *   · init.elf     —— 一次性顺序执行世界（nvme::controller）
 *   · panic.elf    —— 与 init 共用同一批 .o
 *
 * ════════════════════════════════════════════════════════════════
 * 边界纪律
 * ════════════════════════════════════════════════════════════════
 *   · 不做参数合法性校验（越界/对齐/上限是调用方或上层切分层的事）；
 *     本层只保证「给什么字段就写成什么位」，不静默修正、不降级。
 *   · 不决定 CID、不决定队列、不决定 PRP 形态（PRP 只收已算好的地址）。
 *   · 命令数组的切分（MDTS / NLB 16-bit / PRP 容量）不在这里，属于上层
 *     命令编译层；本层是那条编译流水线的末端发射器。
 *   · 位域布局是硬件契约的一部分，改动必须对照 NVMe 规范图号（注释里标出）。
 *
 * ════════════════════════════════════════════════════════════════
 * 文件划分（多源文件，按命令族）
 * ════════════════════════════════════════════════════════════════
 *   cmd_admin_identify.cpp   Identify
 *   cmd_admin_features.cpp   Get / Set Features
 *   cmd_admin_queue.cpp      Create/Delete I/O 队列 + AER
 *   cmd_io_rw.cpp            Read / Write / Compare
 *   cmd_io_maint.cpp         Flush / Write Zeroes / Dataset Management
 *
 * 词表（union/struct）全部集中在本文档，禁止各调用点再自己定义一份
 * 位域——历史上 kernel 与 init 各抄一份，已经抄出过字段顺序漂移。
 */
#include "abi/base_types.h"
#include "arch/x86_64/core_hardwares/NVMe/base.h"

namespace NVMe {
namespace cmd {

// ════════════════════════════════════════════════════════════════
// 词表：I/O 命令 CDW12
// ════════════════════════════════════════════════════════════════

/**
 * READ (02h) / WRITE (01h) 的 CDW12。
 *   READ    ：NVM Command Set Spec 1.1, Figure 53
 *   WRITE   ：NVM Command Set Spec 1.1, Figure 70
 *
 * COMPARE (05h) 复用同一布局（Figure 26），差异：
 *   · bits[23:20] 在 READ/COMPARE 中是 Reserved，只有 WRITE 是 DTYPE；
 *   · COMPARE 的 PRINFO.PRACT 必须为 0。
 * 本层不替调用方兜底，只按位写入。
 */
union io_cdw12_t {
    u32 raw;
    struct {
        u32 nlb     : 16;  // Number of Logical Blocks (0's based)
        u32 cetype  :  4;  // Command Extension Type
        u32 dtype   :  4;  // Directive Type（Read/Cmp 为 reserved）
        u32 stc     :  1;  // Storage Tag Check
        u32 rsvd25  :  1;
        u32 prinfo  :  4;  // Protection Information Action + Check
        u32 fua     :  1;  // Force Unit Access
        u32 lr      :  1;  // Limited Retry
    } __attribute__((packed));
};

/// READ/WRITE/COMPARE 的可选位域；默认全零即规范默认行为。
struct io_rw_flags {
    u8 cetype : 4;
    u8 dtype  : 4;
    u8 prinfo : 4;
    u8 stc    : 1;
    u8 fua    : 1;
    u8 lr     : 1;
    u8 rsvd   : 1;
};

/**
 * WRITE ZEROES (08h) 的 CDW12（NVM Command Set Spec 1.1, Figure 82）。
 * LR(31), FUA(30), PRINFO(29:26), DEAC(25), STC(24), NSZ(23),
 * DTYPE(22:20), CETYPE(19:16), NLB(15:00)
 */
union wz_cdw12_t {
    u32 raw;
    struct {
        u32 nlb     : 16;
        u32 cetype  :  4;
        u32 dtype   :  3;
        u32 nsz     :  1;
        u32 stc     :  1;
        u32 deac    :  1;
        u32 prinfo  :  4;
        u32 fua     :  1;
        u32 lr      :  1;
    } __attribute__((packed));
};

/// WRITE ZEROES 的可选位域。
struct wz_flags {
    u16 cetype : 4;
    u16 dtype  : 3;
    u16 nsz    : 1;
    u16 stc    : 1;
    u16 deac   : 1;
    u16 prinfo : 4;
    u16 fua    : 1;
    u16 lr     : 1;
};

// ════════════════════════════════════════════════════════════════
// 词表：Dataset Management (09h)
// ════════════════════════════════════════════════════════════════

/// Range Definition（NVM Command Set Spec 1.1, Figure 46）：每 range 16 字节。
struct dsm_range_t {
    u32 context_attributes;  // CATTR
    u32 length_in_lbs;       // LLB：规范为 1-based（3.3.3 正文明确写 1-based）
    u64 starting_lba;        // SLBA
} __attribute__((packed));
static_assert(sizeof(dsm_range_t) == 16, "DSM range 必须是 16 字节");

/// CDW10（NVM Command Set Spec 1.1, Figure 44）
union dsm_cdw10_t {
    u32 raw;
    struct {
        u32 nr   :  8;  // Number of Ranges (0's based)
        u32 rsvd : 24;
    } __attribute__((packed));
};

/// CDW11（NVM Command Set Spec 1.1, Figure 45）
union dsm_cdw11_t {
    u32 raw;
    struct {
        u32 rsvd0 :  1;
        u32 idw   :  1;  // Integral Dataset for Write
        u32 ad    :  1;  // Attribute - Deallocate
        u32 rsvd1 : 29;
    } __attribute__((packed));
};

/**
 * 填一个 Range Definition。
 *
 * length_field 原样写入 LLB，本层不做 +1/-1 换算。
 * 规范（NVM Command Set Spec 1.1 §3.3.3）明确 LLB 是 **1-based**，
 * 因此调用方应直接传「逻辑块数」本身。
 *
 * 已知偏差：init/panic 侧 nvme_controller::discard 历史实现传的是
 * blocks - 1，比规范少释放一个块；kernel 侧传 blocks（正确）。
 * 重构期间保持两端逐字节不变，偏差单独修（见
 * Docs/Drivers/NVMe/cmd_build_draft.md 的未决项）。
 */
void dsm_range_fill(dsm_range_t* range, u64 slba, u32 length_field);

// ════════════════════════════════════════════════════════════════
// 词表：队列管理
// ════════════════════════════════════════════════════════════════

/// Create I/O Completion Queue 的 CDW11（Base Spec 2.2, Figure 476）
union create_cq_cdw11_t {
    u32 raw;
    struct {
        u32 pc   :  1;  // Physically Contiguous
        u32 ien  :  1;  // Interrupts Enabled
        u32      : 14;
        u32 iv   : 16;  // Interrupt Vector
    } __attribute__((packed));
};

/// Create I/O Submission Queue 的 CDW11（Base Spec 2.2, Figure 480）
union create_sq_cdw11_t {
    u32 raw;
    struct {
        u32 pc    :  1;  // Physically Contiguous
        u32 qprio :  2;  // Queue Priority
        u32       : 13;
        u32 cqid  : 16;  // Completion Queue ID
    } __attribute__((packed));
};

/// SQ 优先级取值（Base Spec 2.2 §3.4.4；数值越小优先级越高）。
namespace sq_prio {
constexpr u8 URGENT = 0;
constexpr u8 HIGH   = 1;
constexpr u8 MEDIUM = 2;
constexpr u8 LOW    = 3;
} // namespace sq_prio

// ════════════════════════════════════════════════════════════════
// Admin 命令
// ════════════════════════════════════════════════════════════════

/**
 * Identify (06h)，Base Spec 2.2 Figure 307/308/309。
 *   CDW10[7:0]  = CNS；CDW10[31:16] = CNTID（仅 CNS=14h 使用）
 *   CDW11[31:24]= CSI；CDW11[15:0] = CNSSID（当前实现不使用，留 0）
 *   CDW14[6:0]  = UUID Index（当前实现不使用，留 0）
 */
NVMe::command::submit_command_common identify(
    u32 nsid, u8 cns, u16 cntid,
    u64 prp1, u64 prp2 = 0);

/// Get Features (0Ah)，Base Spec 2.2 Figure 192/193：CDW10[7:0]=FID，CDW10[10:8]=SEL。
NVMe::command::submit_command_common get_features(
    u8 fid, u8 sel, u64 prp1 = 0, u64 prp2 = 0);

/// Set Features (09h)，Base Spec 2.2 Figure 383/384：CDW10[7:0]=FID，CDW10[31]=SV。
NVMe::command::submit_command_common set_features(
    u8 fid, u32 cdw11, u64 prp1 = 0, u64 prp2 = 0,
    bool save = false);

/**
 * Set Features 的扩展形态：命令特定字段占满 CDW11..CDW15。
 * 目前唯一使用者是 Host Memory Buffer（HMB，Base Spec 2.2 Figure 448-452）：
 *   CDW11 = EHM，CDW12 = HSIZE，CDW13 = HMDLLA，CDW14 = HMDLUA，CDW15 = HMDLEC
 * 字段位置与规范一致，本层不做语义解释。
 */
NVMe::command::submit_command_common set_features_extended(
    u8 fid,
    u32 cdw11, u32 cdw12, u32 cdw13, u32 cdw14, u32 cdw15,
    u64 prp1 = 0, u64 prp2 = 0, bool save = false);

/// Create I/O Completion Queue (05h)，Base Spec 2.2 Figure 475/476。
NVMe::command::submit_command_common create_io_cq(
    u16 qid, u16 entries, bool interrupts_enabled, u16 iv,
    u64 prp1);

/// Create I/O Submission Queue (01h)，Base Spec 2.2 Figure 478/479/480。
NVMe::command::submit_command_common create_io_sq(
    u16 qid, u16 entries, u16 cqid, u8 qprio,
    u64 prp1);

/// Delete I/O Submission Queue (00h)，Base Spec 2.2 Figure 485。
NVMe::command::submit_command_common delete_io_sq(u16 qid);

/// Delete I/O Completion Queue (04h)，Base Spec 2.2 Figure 483。
NVMe::command::submit_command_common delete_io_cq(u16 qid);

/// Asynchronous Event Request (0Ch)：Base Spec 2.2 §5.1.2 —— 所有命令特定字段 reserved。
NVMe::command::submit_command_common async_event_request();

// ════════════════════════════════════════════════════════════════
// I/O 命令
// ════════════════════════════════════════════════════════════════

/// READ (02h)，NVM Command Set Spec 1.1 Figure 52/53。
NVMe::command::submit_command_common read(
    u32 nsid, u64 slba, u16 nlb_0based,
    u64 prp1, u64 prp2, io_rw_flags flags = io_rw_flags{});

/// WRITE (01h)，NVM Command Set Spec 1.1 Figure 69/70。
NVMe::command::submit_command_common write(
    u32 nsid, u64 slba, u16 nlb_0based,
    u64 prp1, u64 prp2, io_rw_flags flags = io_rw_flags{});

/// COMPARE (05h)，NVM Command Set Spec 1.1 Figure 25/26。
/// CDW12 布局同 read/write，但 bits[23:20] 为 Reserved、PRINFO.PRACT 必须为 0。
NVMe::command::submit_command_common compare(
    u32 nsid, u64 slba, u16 nlb_0based,
    u64 prp1, u64 prp2, io_rw_flags flags = io_rw_flags{});

/// FLUSH (00h)，NVM Command Set Spec 1.1：仅用 NSID。
NVMe::command::submit_command_common flush(u32 nsid);

/// WRITE ZEROES (08h)，NVM Command Set Spec 1.1 Figure 81/82。
NVMe::command::submit_command_common write_zeroes(
    u32 nsid, u64 slba, u16 nlb_0based,
    u64 prp1, u64 prp2, wz_flags flags = wz_flags{});

/// DATASET MANAGEMENT (09h)，NVM Command Set Spec 1.1 Figure 43/44/45。
NVMe::command::submit_command_common dataset_management(
    u32 nsid, dsm_cdw10_t cdw10, dsm_cdw11_t cdw11,
    u64 prp1, u64 prp2);

} // namespace cmd
} // namespace NVMe
