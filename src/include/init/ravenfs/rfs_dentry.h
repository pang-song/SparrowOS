#pragma once
/**
 * rfs_dentry.h — 裁剪版 RavenFS 的目录项（W3 根叶 + 多级 B+tree：分裂/内节点/根生长）
 *
 * 定位：
 *   · 只给 src/init/ravenfs/ 下的 .cpp 与宿主自测用，不进公共头；
 *   · 盘结构真值只用 <ravenfs/disk_struct_v2.0.h> / <ravenfs/magics.h> / <ravenfs/rc.hpp>；
 *   · 单线程、同步、无锁；错误一律走 RC_*，不自造错误码。
 *
 * 范围（draft §2 W3 / §4，不得自行扩大）：
 *   · **根目录 + 根下一级子目录**（2026-11-02 放开）：路径 `[/]<name>` 或
 *     `[/]<dir>/<name>`；再深的嵌套 → RC_ERR_NAME_INVALID。子目录必须已存在
 *     （造目录用 `dentry_mkdir`，同样只支持一级），且其名字数据面必须是空态
 *     （见 rfs_dentry.cpp `resolve_dir`）；
 *   · 目录树是**任意深度**的 dentry B+tree（126 阶：127 槽含瞬时槽），根可以是
 *     叶也可以是内节点；叶满（有效 126）插入 → 叶分裂 → 父满继续向上 →
 *     根分裂时建新根内节点并更新**该目录** inode 的 data_root；
 *   · **读路径**（lookup / 全树校验）名字上限 RAVENFS_MAX_NAME_LEN(552)B：>40B
 *     的外置尾部经 `rfs_nameplane` 从目录名字数据面回读（W7.6，真实 god 卷
 *     必备）；**写路径**（create）只造 ≤40B 内联名，更长 → RC_ERR_NAME_LEN
 *     （名字面分配端未移植）；
 *   · 名字数据面不可读 / 外置偏移越界 / 不变量破坏 → RC_ERR_STATE（不猜、
 *     不误判命中）。
 *
 * 盘上编码（god `dentry_*.cpp` 逐行对位）：
 *   · 节点恒 8192B = 2 个 FS_block，起点 2 块（8K）对齐（io::read_piece/write_piece）；
 *   · 叶 `Bptree_ddentry_leaf_node_t.entries[127]`：有效 126 + 末槽插入瞬时槽；
 *     条目按 (hash, name) 复合序严格递增；`inode_ptr.free_to_use = name_len`；
 *     内联名 `full_char_remain_offset = PTR_INVALID`；
 *   · 内节点 `Bptree_ddentry_inner_node_t.hints[127]`：`{sub_ptr, hash_max}`，
 *     hash_max = 子树内最大条目 hash；路由 = **第一个 hash_max ≥ target 的子树**，
 *     全部 < target 时走最后一个子树（严格上界 / lower_bound 语义）；
 *   · meta.parent_ptr 四件套：count[0:10) | inner:10 | root:11 | ptr[12:64) 52 位；
 *     根节点 ptr = 自身 inode 编号（"."，即 RFS_ROOT_INODE_IDX）；
 *   · 叶链：ptrs[1] 前驱 / ptrs[2] 后继（根叶 ptrs[1] = ".."，分裂后改写为 INVALID）；
 *   · 内节点 ptrs[0..2] 恒 INVALID。
 *
 * 一致性（draft §5）：
 *   · 提交顺序（分裂）：新节点先落盘 → 收缩/父 hint 落盘 → 新根落盘 →
 *     根 inode（data_root = 新根）→ 旧根去 root 标志；失败按逆序回滚
 *     （inode → 子节点父指针 → 被改节点原貌 → 归还本次分配的新节点块），
 *     绝不留半形树；
 *   · 建 inode 的提交顺序 = fr 账本扣减（内存 dirty）→ 写新 inode → 写 dentry 叶；
 *     失败逆序回滚；重名/名字非法在分配之前拒绝（零副作用）；
 *   · fr / SB 的落盘归 W4 的 entity（sync = 位图→fr→SB→flush）。本层只把 fr
 *     标 dirty；宿主自测显式调 fr_alloc_.sync() 验证持久化。
 *
 * 名字哈希：XXH64(seed=0)，小端序读，与 god `name_hash`（ravenfs_juvenile.cpp）
 * 逐位一致；值落盘（ddentry_t.hash），跨挂载稳定。
 */
#include <stdint.h>
#include "init/ravenfs/rfs_internal.h"

namespace rfs {

/// dentry 叶/内节点有效条目上限（= entries[127]/hints[127] 去掉末尾插入瞬时槽）
inline constexpr uint32_t dentry_leaf_entries_max = 126;

/// 分裂划分（god dentry_leaf_split / dentry_inner_split：左 63 / 右 count-63）
inline constexpr uint32_t dentry_split_left = 63;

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
 * 遍历一棵 dentry B+tree 的全部条目（崩溃恢复专用：只看 inode，不解析名字）。
 *
 * 只做「魔数 / 角色 / 计数 / 子指针 / inode 越界」这一层校验：叶链与
 * hash_max 路由一致性是**活卷强不变量**，崩溃后的中间态可能刚好破坏其一，
 * 但不影响安全遍历，故不在这里赌。不读名字数据面 —— 长名目录也能枚举。
 * 树深 ≤ 8、节点数 ≤ 20000（防成环/深树）。
 *
 * @param m          已挂载卷（须 mounted）
 * @param tree_root  目录树的根节点块号（目录 inode 的 data_root）
 * @param visit      对每个条目的 inode 索引回调；返回非 RC_OK 立即中止
 * @param visit_node 对每个读到的树节点块号回调（可为空）。崩溃恢复用它把
 *                   盘面漏标的 dentry 节点重新钉成 used，避免新分配踩踏。
 * @param ctx        透传
 * @return RC_OK / RC_ERR_*（树结构异常 / inode 越界）/ 回调返回值
 */
int dentry_for_each_entry(mount& m, uint64_t tree_root,
                          int (*visit)(void* ctx, uint64_t ino),
                          int (*visit_node)(void* ctx, uint64_t blk),
                          void* ctx);

/**
 * 目录查找（根目录，或根下**一级**子目录）。
 *
 * @param m        已挂载卷
 * @param path     `[/]<name>` 或 `[/]<dir>/<name>`；更深的嵌套 → RC_ERR_NAME_INVALID
 * @param out_ino  命中时写 inode 索引；未命中不动
 * @return RC_OK（命中）/ RC_ERR_NOT_FOUND（父目录或名字不存在）/ RC_ERR_IO /
 *         RC_ERR_STATE（参数为空、节点 magic/角色不符、条目 inode 越界、
 *         树成环/超深、父条目不是 DIR、名字面不变量/外置偏移异常）/
 *         RC_ERR_NAME_INVALID（空名 / 二级以上嵌套）/ RC_ERR_NAME_LEN（> 552B）/
 *         RC_ERR_NOT_SUPPORTED（子目录带名字数据面：trimmed 只在 mount 里装了
 *         root 的面，读不了别的目录的长名尾部）
 */
int dentry_lookup(mount& m, const char* path, uint64_t* out_ino);

/**
 * 「创建并插入」一个普通文件条目（trimmed 只建 REGULAR）。
 *
 * 父目录可以是根目录，也可以是根下已存在的一级子目录（2026-11-02 放开：
 * init 日志要落到 `sparrowOS_logs/`）。子目录不存在 → RC_ERR_NOT_FOUND；
 * 造目录用 dentry_mkdir。
 *
 * 流程：走到目标叶查重 → fr 分配 inode 槽 → 构造并写 inode
 *       （type=REGULAR、link_count=1、uid=gid=0、mode=0744、size=0、
 *        data_root=PTR_INVALID、inline_data 全零）→ 叶内插入；
 *       叶满（126+1）→ 叶分裂 → 父满继续向上 → 根分裂建新根并更新
 *       **父目录** inode 的 data_root。
 *
 * 失败原子性：任何一步失败都逆序回滚（free_inode 归还槽位；叶/父/新节点块
 * 复原或归还），残留为零。失败返回时 *out_ino 不动。
 *
 * @return RC_OK（*out_ino = 新 inode 索引）/ RC_ERR_EXIST（同名已存在）/
 *         RC_ERR_NAME_LEN（> 40B：写路径只造内联名）/ RC_ERR_NAME_INVALID /
 *         RC_ERR_NO_INODE（fr 枯竭）/ RC_ERR_NO_BLOCK（分裂需要的节点块分配
 *         不到，树保持原状）/ RC_ERR_IO（inode 或节点块写失败，已回滚）/
 *         RC_ERR_STATE（参数/盘面状态异常）
 *
 * 注：owner（父目录）inode 的 **size 已维护**（W7.6：先计数落盘 → 再提交条目，
 *     失败复位）；父目录的 link_count 只在 dentry_mkdir 里变。
 */
int dentry_create(mount& m, const char* path, uint64_t* out_ino);

/**
 * 建目录（根下或一级子目录里；2026-11-02 新增，对齐 god ravenfs_mkdir）。
 *
 * 形态：新 inode type=DIR、link_count=2、size=0、ddentry 树根 = 新建的空根叶；
 *       名字数据面两棵树置空态（ctl=INACTIVE / piece_count=0 / 区间表清零）；
 *       空根叶 count=0 / root=1 / "."=自身 inum / ".."=父目录 inum；
 *       父目录 size++ 且 link_count++。
 *
 * @return RC_OK（*out_ino = 新目录 inode）/ RC_ERR_EXIST / RC_ERR_NAME_LEN
 *         （> 40B）/ RC_ERR_NO_INODE / RC_ERR_NO_BLOCK / RC_ERR_IO /
 *         RC_ERR_STATE；失败时目录条目与已分配槽位/块全部回滚。
 */
int dentry_mkdir(mount& m, const char* path, uint64_t* out_ino);

/**
 * 调试口（自测 / 报告用，不构成盘面契约）：树高。
 * 从 m.g.root_dentry_blk 起沿 hints[0] 下钻到叶，depth = 层数
 * （1 = 只有根叶；2 = 根内节点 + 叶；…）。
 * @return RC_OK / RC_ERR_STATE（超深、角色不符）/ RC_ERR_IO
 */
int dentry_tree_depth(mount& m, uint32_t* out_depth);

/// 全树统计（自测 / 报告用）：结构校验 + 计数
struct dentry_stats {
    uint32_t depth       = 0;  ///< 树高层数（1 = 只有根叶）
    uint32_t inner_nodes = 0;  ///< 内节点个数
    uint32_t leaves      = 0;  ///< 叶个数
    uint64_t entries     = 0;  ///< 全树条目总数
};

/**
 * 全树遍历 + 结构校验（只读）。校验项：
 *   · 魔数 / 角色（根层必须 root，其余层必须非根）/ count ≤ 126；
 *   · 每个子节点的 parent_ptr 指回父块；内节点 hints 的 hash_max 不减、
 *     且等于对应子树的真实最大 hash；
 *   · 中序叶链 ptrs[1] 前后一致；全树条目按 (hash, name) 严格递增；
 *   · 非根内节点 count ≥ 2、非根叶 count ≥ 1；深度 ≤ 8、访问节点数有上限。
 * @return RC_OK（校验通过）/ RC_ERR_STATE（结构不一致）/ RC_ERR_IO /
 *         RC_ERR_NOT_SUPPORTED（外置长名条目）
 */
int dentry_tree_stats(mount& m, dentry_stats* out);

} // namespace rfs
