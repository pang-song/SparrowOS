#pragma once
/**
 * rfs_dentry.h — 裁剪版 RavenFS 的目录项（W3：XXH64 + 根叶查找/插入 + 建 inode）
 *
 * 定位：
 *   · 只给 src/init/ravenfs/ 下的 .cpp 与宿主自测用，不进公共头；
 *   · 盘结构真值只用 <ravenfs/disk_struct_v2.0.h> / <ravenfs/magics.h> / <ravenfs/rc.hpp>；
 *   · 单线程、同步、无锁；错误一律走 RC_*，不自造错误码。
 *
 * 范围（draft §2 W3 / §4，不得自行扩大）：
 *   · 只支持**根目录**（RFS_ROOT_INODE_IDX）下的**单个文件名**——路径允许带一个
 *     前导 '/'（"/init.log"），解析后剩下的就是 dentry 名字（"init.log"）；
 *     再含 '/'（嵌套目录）→ RC_ERR_NAME_INVALID（与 god name_check_create 同码）；
 *   · 根 dentry 树必须是**单层叶**（mkfs 形态）。根为内部节点 = 树已分裂，
 *     trimmed 不做内节点/分裂 → RC_ERR_NOT_SUPPORTED；
 *   · 叶有效条目上限 = dentry_leaf_entries_max（126；盘上 entries[127] 的
 *     最后一槽是插入瞬时槽）。叶满再插 → RC_ERR_NOT_SUPPORTED，**不分裂**；
 *   · 名字 ≤ DENTRY_INLINE_NAME_MAX(40)B；更长 → RC_ERR_NAME_LEN（长名数据面
 *     不在 trimmed 范围）；
 *   · 卷上若已存在 >40B 的外置名条目（god 建卷才会出现），trimmed 无法比较完整
 *     名字 → RC_ERR_NOT_SUPPORTED（不猜、不误判命中）。
 *
 * 一致性（draft §5）：
 *   · 提交顺序 = fr 账本扣减（内存 dirty）→ 写新 inode → 写 dentry 叶；
 *     崩溃窗口只允许「inode 槽已扣但无 dentry」的泄漏，绝不出现 dentry 指向
 *     未写 inode；
 *   · 失败原子性：任一步失败逆序回滚——dentry 不残留、inode 槽 free_inode 归还、
 *     fr 计数还原；叶满/重名/名字超长在分配之前就拒绝（零副作用）；
 *   · fr / SB 的落盘归 W4 的 entity（sync = 位图→fr→SB→flush）。本层只把 fr
 *     标 dirty；宿主自测显式调 fr_alloc_.sync() 验证持久化。
 *
 * 名字哈希：XXH64(seed=0)，小端序读，与 god `name_hash`（ravenfs_juvenile.cpp）
 * 逐位一致；值落盘（ddentry_t.hash），跨挂载稳定。
 */
#include <stdint.h>
#include "init/ravenfs/rfs_internal.h"

namespace rfs {

/// dentry 叶有效条目上限（= entries[127] 去掉末尾插入瞬时槽）
inline constexpr uint32_t dentry_leaf_entries_max = 126;

/**
 * XXH64（seed = 0），小端序读取。与 god name_hash 的算法/种子/字节序对位；
 * 显式按小端拼字节（不依赖宿主 endian），x86_64 上与 god 的 memcpy 读法逐位相同。
 * @param data 允许为空（len == 0 时）
 * @param len  字节数
 */
uint64_t xxh64_seed0(const void* data, uint64_t len);

/**
 * 流式 XXH64（seed = 0）—— 与 xxh64_seed0 **同一算法、逐位等价**：
 * 把同一字节流按任意分段依次 update，digest 结果 == xxh64_seed0(整段, len)。
 *
 * 用途（W7）：M1 的日志哈希要覆盖「88B 头 ‖ 2MiB payload」，而这两段内存
 * 不连续（头在栈、payload 是 ring_log 缓冲）；init 堆只有 2MiB，纪律又禁止
 * 整文件缓冲（draft §5.4），因此必须流式累加。状态 96B，纯值类型，可放栈上。
 */
struct xxh64_state {
    uint64_t total_len = 0;   ///< 已喂入字节总数
    uint64_t v[4]      = {0, 0, 0, 0}; ///< 四条 lane 累加器
    uint8_t  mem[32]   = {};  ///< 不足 32B 的尾块暂存
    uint32_t memsize   = 0;   ///< mem 内有效字节数
};

/// 复位为 seed = 0 的初始态（与 xxh64_seed0 的起点一致）。
void xxh64_reset(xxh64_state* st);

/// 喂入一段字节流；data 可为空（len == 0 时），st 为空则 no-op。
void xxh64_update(xxh64_state* st, const void* data, uint64_t len);

/// 取摘要（不消耗状态；可重复调用得同一值）。
uint64_t xxh64_digest(const xxh64_state* st);

/// 名字哈希：对 NUL 结尾名字的 strlen 字节做 xxh64_seed0。
uint64_t dentry_name_hash(const char* name);

/**
 * 根目录查找。
 * @param m        已挂载卷
 * @param path     根目录下文件名（可带一个前导 '/'）
 * @param out_ino  命中时写 inode 索引；未命中不动
 * @return RC_OK（命中）/ RC_ERR_NOT_FOUND / RC_ERR_IO（叶块读失败）/
 *         RC_ERR_STATE（参数为空、根叶 magic/角色不符、条目 inode 越界）/
 *         RC_ERR_NAME_INVALID（空名 / 嵌套路径）/ RC_ERR_NAME_LEN（> 40B）/
 *         RC_ERR_NOT_SUPPORTED（根非叶，或卷上有外置长名条目）
 */
int dentry_lookup(mount& m, const char* path, uint64_t* out_ino);

/**
 * 在根目录「创建并插入」一个普通文件条目（trimmed 只建 REGULAR）。
 *
 * 流程：查重 → 叶满检查 → fr 分配 inode 槽 → 构造并写 inode
 *       （type=REGULAR、link_count=1、mode=0744、size=0、data_root=PTR_INVALID、
 *        inline_data 全零）→ 按 (hash, name) 复合序插入叶 → 叶块整片写回。
 *
 * 失败原子性：任何一步失败都逆序回滚（free_inode 归还槽位；叶只有在最后一步
 * 才落盘，故不会留下半条目）。失败返回时 *out_ino 不动。
 *
 * @return RC_OK（*out_ino = 新 inode 索引）/ RC_ERR_EXIST（同名已存在）/
 *         RC_ERR_NAME_LEN / RC_ERR_NAME_INVALID / RC_ERR_NOT_SUPPORTED（叶满、
 *         根非叶、卷上有外置长名条目）/ RC_ERR_NO_INODE（fr 枯竭）/
 *         RC_ERR_IO（inode 或叶块写失败，已回滚）/ RC_ERR_STATE（参数/盘面状态异常）
 *
 * 注：owner（根目录）inode 的 size / link_count 计数维护不在 W3 列举范围，
 *     留给 W4/W7 接线；本函数只保证 dentry + 目标 inode 的一致性。
 */
int dentry_create(mount& m, const char* path, uint64_t* out_ino);

} // namespace rfs
