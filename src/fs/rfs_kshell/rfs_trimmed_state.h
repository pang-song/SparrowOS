#pragma once
/**
 * rfs_trimmed_state.h — `rfs_trimmed` 命令自己的卷表 / 挂载状态机。
 *
 * 归属（草案 v2.1 D9/§4.0）：26 个盘符与 4 个并发卷上限都是**本命令**的配额，
 * 不是系统级 FS registry；将来 FAT / rfs 完全体各有一套互不相干的字母表。
 * 状态是模块静态的（无锁，只有 kshell 线程使用），对象一律 placement new 到
 * 槽内静态存储，卸载时显式析构并清零——禁全局 C++ 构造（宪法 §3.4）。
 *
 * 本头只暴露命令层需要的最小面：挂载/卸载、卷表只读遍历、窗口占用查询。
 */
#include <stdint.h>

#include "block_device.hpp"
#include "init/trimmed_ravenfs_driver.hpp"
#include "rfs_blkdev_kblk.h"

class NVMe_Controller;

namespace rfs_trimmed {

enum class vol_state : uint8_t {
    free = 0,
    mounted,
    dead,
};

constexpr uint32_t kMaxLetters = 26;
constexpr uint32_t kMaxMountedVolumes = 4;

/// 外部租约持有者（草案 v2.2 D13）。0 = 无租约；新增消费者必须在此登记，
/// 不允许在调用点写魔数。`vol` / `handles` 输出用 hold_owner_name()。
enum class hold_owner : uint8_t {
    none = 0,
    kshell_log = 1,
    kshell_dump = 2,
};

const char* hold_owner_name(hold_owner who);

/* ── 整卷独占标记：dump 线程在独立线程里跑 fullmemdump ───────────────
 * 与 hold 分开的两件事：
 *   · hold 挡 umount（外部租约），单 owner；
 *   · busy 挡**所有**动词（entity 是单线程契约，kshell 不能在 dump
 *     线程持卷期间 open/write/sync 同一个 entity）。
 * 只由 kshell / ymir 的 spawn 侧置位，dump 线程本身不碰；
 * 收尸侧（命令上下文）负责清除。0 = 没有整卷转储在跑。 */
char dump_busy_letter();
void dump_busy_set(char letter);
void dump_busy_clear();

/// 一个盘符槽。字段口径见草案 §4.1；存储数组保证 kfs_blkdev / entity 的
/// 生命周期不依赖全局构造函数。
struct volume_slot {
    vol_state  state;
    char       letter;              ///< 'A'..'Z'；free 时为 0
    char       win_name[32];        ///< 窗口名（块层 name_ 指向它，生命周期=槽）
    char       disk_name[16];       ///< "nvme2n1"（整盘名，诊断口径）
    int32_t    part_index;          ///< -1 = 整盘；>0 = GPT 项序号
    uint32_t   ctrl_idx;            ///< node_array 下标（仅诊断）
    uint16_t   pcie_seg;
    uint8_t    pcie_bus;
    uint8_t    pcie_dev;
    uint8_t    pcie_func;

    kblk::block_device win;         ///< 挂载目标（值拷贝）
    uint64_t   capacity_lbas;       ///< 窗口容量（LBA）
    uint32_t   lbs;                 ///< 窗口逻辑块大小
    uint32_t   fs_version;          ///< SB version（probe 读出）
    char       label[49];           ///< SB volume_name（截断）
    char       uuid[37];            ///< SB uuid 规范文本 8-4-4-4-12
    uint32_t   open_handles;        ///< 该卷当前打开的句柄数（umount 门禁）
    hold_owner hold;                ///< 外部租约；非 none 时 umount（含 --force）拒绝

    /**
     * 挂载时钉住的控制器（try_pin_fs / unpin_fs / get_state 的同一身份）。
     * 不在 umount 时按 ctrl_idx 回查 node_array：控制器 online/offline 迁移后
     * node_array 身份可能变化，按索引回查会漏掉 unpin；裸指针由 pin 保证
     * 生命周期覆盖整个挂载期（有钉时 offline/shutdown 被驱动拒绝）。
     */
    NVMe_Controller* ctrl;

    rfs_kshell::kfs_blkdev* dev;    ///< placement new 到 dev_storage
    ravenfs_entity_t*    fs;        ///< placement new 到 fs_storage

    alignas(16) unsigned char dev_storage[sizeof(rfs_kshell::kfs_blkdev)];
    alignas(16) unsigned char fs_storage[sizeof(ravenfs_entity_t)];
};

// 槽内存储按 16 字节对齐；对象自身对齐要求超过它就会踩坏相邻槽（复核 m-8）。
static_assert(alignof(ravenfs_entity_t) <= 16,
              "ravenfs_entity_t over-aligned for volume_slot::fs_storage");
static_assert(alignof(rfs_kshell::kfs_blkdev) <= 16,
              "kfs_blkdev over-aligned for volume_slot::dev_storage");

constexpr uint32_t kSlotCount = kMaxLetters;

/// 只读卷表（命令层遍历用）。
const volume_slot* slot_table();
uint32_t mounted_count();
const volume_slot* slot_for_letter(char letter);

/// 可变访问：盘符存在（mounted/dead）时写 *out 并返回 true；free/非法返回 false。
bool volume_by_letter(char letter, volume_slot** out);

/// 按槽下标取可变卷槽（句柄里的 vol 字段用）；越界返回 nullptr。
volume_slot* volume_by_index(uint32_t index);

/**
 * 动词前的控制器存活复查（草案 §1.3 / TR-11）：`ctrl` 为空或状态不是 READY
 * 时把卷置 `dead` 并返回 false——调用方报 dead_volume，且**不得再碰 FS/块对象**。
 */
bool volume_check_alive(volume_slot* slot);

/// entity 返回码（正数 RC_ERR_*）→ 符号名；命令层用来拼 `rc_<NAME>`。
const char* rc_name(int rc);

/// 窗口是否已被某个卷占用（同一 gendisk + 区间相交）。返回占用者盘符，
/// 未占用返回 0。整盘窗口与任何分区窗口天然相交。
char mounted_letter_for(const char* disk_name, uint64_t start_lba,
                        uint64_t nr_lbas);

const char* vol_state_name(vol_state s);

struct mount_result {
    bool ok = false;
    char letter = 0;        ///< 成功时的盘符
    char reason[40] = {};   ///< 草案 §7.2 的具名 reason
    char detail[128] = {};  ///< 可选细节（冲突盘符 / 读到的 magic 等）
    uint32_t candidates = 0;///< mount_volume_by_uuid：只读 probe 过的候选窗口数
};

struct umount_result {
    bool ok = false;
    char letter = 0;        ///< 成功时卸载的盘符
    char win_name[32] = {}; ///< 成功时被回收的窗口名
    char reason[40] = {};
    char detail[128] = {};
    uint32_t closed_handles = 0; ///< --force 成功 close 的句柄数
    uint32_t failed_closes  = 0; ///< --force 中 close 失败条数（entity 析构兜底提交）
};

/// 卷租约操作结果（v2.2 D13）。失败 reason：bad_owner / volume_gone /
/// dead_volume / volume_held（detail 带 owner）。
struct hold_result {
    bool ok = false;
    char reason[40] = {};
    char detail[128] = {};
};

/**
 * 挂载一个窗口。
 * @param spec   设备选择器原文：`<gendisk>` 或 `<gendisk>p<N>`（已 NUL 结尾）
 * @param letter 显式盘符（'A'..'Z'），0 = 自动取最小空闲字母
 *
 * 顺序是契约（草案 §7.2 / TR-02）：解析 → 查盘 → 控制器 READY → GPT →
 * 几何 → 重叠 → 字母 → 容量 → pin → probe → entity 构造。任何失败零副作用。
 */
mount_result mount_volume(const char* spec, char letter);

/// 卸载盘符。有打开句柄时普通卸载拒绝（handles_open）；`force` 先 close 全部
/// 句柄再析构 entity。dead 卷只允许 `force`（普通卸载报 dead_volume）。
/// **有外部租约时一律拒绝（含 force），reason=volume_held**（v2.2 D13）。
umount_result umount_letter(char letter, bool force);

/**
 * 按 RavenFS volume UUID 挂载（v2.2 D14）。
 * 枚举顺序与 list 一致（控制器 → namespace → 整盘 / GPT 分区窗口）；
 * 每个候选只读 probe SB，命中后复用 mount_volume() 的完整挂载顺序。
 * 失败 reason：bad_uuid（文本非法/全零）/ no_ctrl / no_such_uuid /
 * probe_io（扫描期 DMA 或读盘失败）/ 以及 mount_volume 的其余 reason。
 */
mount_result mount_volume_by_uuid(const char* uuid_text, char letter = 0);

/// 取卷租约。who 不得为 none；同 owner 重复取 = 幂等成功；不同 owner → volume_held。
/// 卷不存在 / dead → volume_gone / dead_volume。租约只挡 umount，不挡读写。
hold_result volume_hold(char letter, hold_owner who);

/// 放卷租约。who 必须是当前 owner（否则 volume_held）；未持有 = 幂等成功。
hold_result volume_release(char letter, hold_owner who);

/// 只读查询；slot 为空返回 none。
hold_owner volume_hold_owner(const volume_slot* slot);

} // namespace rfs_trimmed
