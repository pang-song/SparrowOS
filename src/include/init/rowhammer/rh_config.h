#pragma once
/**
 * rh_config.h — 行锤实验**自己的**参数文件（/raw_hampper_reasearch.cfg）
 *
 * 为什么不塞进 boot_cfg
 * --------------------
 *   boot_cfg 的语义是「本次启动的行为开关」——日志后端、kshell 前端、硬性要求，
 *   它是一份**启动期契约**（wire 格式、key id、两侧共用）。而"网铺多大、长打
 *   多少秒、用哪个变体、R3 扫到哪"是**实验参数**，它会随实验阶段天一变，而且
 *   kernel 世界永远不认识它们。
 *
 *   把实验参数塞进 boot_cfg 的代价是具体的：boot_cfg 的键表会被稀释成垃圾场，
 *   每加一个旋钮就要动一次共享契约头文件（连带 kernel 侧重编），而 kernel 侧
 *   还要为一个它不消费的键保留位置。
 *
 *   所以职责这样切：
 *     · **总闸**留在 boot_cfg（一个 bit：这次启动跑不跑这套实验）。
 *       —— 它确实是"启动行为"，而且必须能让一次日常开机安静地跳过。
 *     · **参数**全部进本文件，键名/解析/默认值/clamp 都归 `src/init/rowhammer/`。
 *       —— 换实验只改这一个文本文件，不碰任何共享契约。
 *
 * 文件格式
 * --------
 *   纯文本，一行一条 `key = value`；`#` 起始为注释；空行忽略；未知键忽略并计数。
 *   完整示例见 `src/init/rowhammer/raw_hampper_reasearch.cfg`。
 *
 *   键名                默认值   含义
 *   ----------------------------------------------------------------------
 *   net_mb              28672    翻转网大小（MB）。拿不到会逐次减半，日志如实报。
 *   measure_mb          128      测量跨度（MB）。**故意不随网放大**：一改跨度，
 *                                d64/d256 的 ns/acc、sweep 的 B/act、R3 的命中 k
 *                                全部失去与历史日志的可比性。
 *   slice_ms            120      每个冲突对的短段时长（ms），只出账面不做判断。
 *   campaign_ms         60000    长打总预算（ms）；0 = 不打长打。
 *   probe_ms            20       变体测速每档时长（ms）。
 *   variant             auto     auto|serial|mlp8|mlp8opt|cached（非 auto 即强制）
 *   act_per_pair_min_x100 150    变体入选门槛 ×100（150 = 1.50）
 *   r3_kmax             1024     R3 冲突扫描上限（2 KB 单元数）
 *   r3_pairs            1500     R3 每点样本对数（确认点会再 ×5）
 *   r3_thresh_x1000     600      R3 命中阈值下限 ×1000（600 = 0.600；实际阈值取
 *                                max(基线×2.5, 本值)）
 *
 * 失败语义
 * --------
 *   文件缺失 / 损坏 / 某个键非法 → **该键退回默认**，绝不 halt，也不 init_fatal。
 *   参数错了最多是实验变弱（网变小、战役变短），不是机器坏。日志里有一行
 *   `cfg` 汇总，跑过什么参数永远可以回查。
 *
 * 载入时机
 * --------
 *   Phase 2.5：initramfs 原位锚定之后、与 boot_cfg 同一个位置读。
 *   读成 POD 存起来（`g_rh_cfg`），不保留指向 initramfs 窗口的指针 ——
 *   那块内存的寿命不由我们管。
 */
#include <stdint.h>

struct initramfs_header;

/** 变体标识：与 rowhammer_attack.cpp 的 hammer_variant 一一对应（255 = auto） */
enum rh_variant_t : uint8_t {
    RH_VARIANT_SERIAL  = 0,
    RH_VARIANT_MLP8    = 1,
    RH_VARIANT_MLP8OPT = 2,
    RH_VARIANT_CACHED  = 3,
    RH_VARIANT_AUTO    = 255,
};

/** 解析后的实验参数（POD，常量初始化；字段顺序即默认值表顺序） */
struct rh_cfg_t {
    uint64_t net_mb;
    uint64_t measure_mb;
    uint64_t slice_ms;
    uint64_t campaign_ms;
    uint64_t probe_ms;
    uint8_t  variant;                 // rh_variant_t
    uint16_t act_per_pair_min_x100;
    uint64_t r3_kmax;
    uint64_t r3_pairs;
    uint64_t r3_thresh_x1000;
    // ── 诊断（不参与实验）──
    uint8_t  from_file;               // 1 = 至少一条来自文件
    uint8_t  applied;                 // 实际生效键数
    uint8_t  clamped;                 // 被 clamp 的键数（越界改值）
    uint8_t  unknown;                 // 未知键数（前向兼容，只计数）
};

extern rh_cfg_t g_rh_cfg;

/**
 * 从 initramfs 里读 "/raw_hampper_reasearch.cfg" 并解析。
 * @param ramfs_va initramfs 头的【窗口 VA】（PHYACC_VA(em.ramfs_base)）；
 *                 仅作为 initramfs_lookup 的 magic/version 入口，不直接读 v0/v2
 *                 结构体字段（镜像格式由 lookup 按 header.version 分流）。
 * @return 实际生效的键数；0 = 文件缺失 / 为空（此时 g_rh_cfg == 全默认）
 */
uint32_t rh_cfg_load(const initramfs_header* ramfs_va);

/** 变体名（日志用）：0..3 给名，255 给 "auto"，越界给 "?" */
const char* rh_variant_name(uint8_t v);
