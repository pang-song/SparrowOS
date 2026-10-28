#pragma once
/**
 * rfs_file.h — 裁剪版 RavenFS 的文件数据面（W5：inline / direct 全语义）
 *
 * 定位：
 *   · 只给 src/init/ravenfs/ 下的 .cpp 与宿主自测用，不进公共头；
 *   · 盘结构真值只用 <ravenfs/disk_struct_v2.0.h>；
 *   · 单线程、同步、无锁；错误一律走 RC_*（<ravenfs/rc.hpp>），不自造错误码；
 *   · W5 只做 inline / direct；extent（B+tree 映射面）归 W6，遇到即
 *     -RC_ERR_NOT_SUPPORTED，绝不假装成功。
 *
 * 盘上编码（与 god juvenile_god/direct_file_ops.cpp 逐项对位）：
 *   · 形态判据（size 优先，god `ftype`）：
 *       size <= 160                → inline（数据在 inode.inline_data[160]）
 *       size >  160 && word1.direct → direct
 *       size >  160 && !direct      → extent（W6）
 *   · inline 容量 = 160B（raven_Inode_t.inline_data[160]；空文件 size=0、
 *     data_root=PTR_INVALID）。
 *   · direct 态 `inode.data_root` = **连续 run 的物理 FS_block 基块号原值**
 *     （不左移 12；左移编码只用于 extent_t.block_base 的 ptr_in_idx）。
 *     逻辑块 b 的物理块 = data_root + b，覆盖 [0, ceil(size/4096)) 整段；
 *     direct 态没有洞，块内 [size, 块上界) 的字节由本层零垫底，越 EOF 读被
 *     长度裁剪，永不外泄。
 *   · 形态切换时同时写 size / word1.direct / data_root 三件套；inline 态
 *     data_root 恒 PTR_INVALID、direct 位恒 0。
 *
 * 数据面纪律（draft §5）：
 *   · 新块先由 blk_allocator 标 used（崩溃只泄漏，不双发）→ 写数据 →
 *     inode 由 entity close/析构提交；pwrite 只改句柄内的 inode 映像。
 *   · 失败逆序回滚：本次分配/认领的块全部 free_run 后再返回错误；inode 映像
 *     保持旧态，不会指向未写数据。
 *   · 部分块必须读-改-写；洞必须显式零垫底（direct 态新块逐块从零组装）。
 *   · 分片走 io 的 64KB DMA scratch / 4K 块缓冲，不整文件入内存。
 *   · 追加优先 occupy_tail 物理尾原地扩，不重拷旧数据（O(n)）；
 *     尾被占 → 新连续 run + 拷旧数据（W5 只走这条路；extent 回退归 W6）。
 */
#include <stdint.h>
#include "init/ravenfs/rfs_internal.h"

namespace rfs {

/// inline 容量（raven_Inode_t.inline_data 的大小；与 god INLINE_MAX 同值）
inline constexpr uint64_t file_inline_capacity = 160;

/// 文件数据组织形态（判据见文件头注释；不是盘上枚举）
enum class file_shape : uint8_t {
    inline_file,
    direct,
    extent,
};

/// 一个被替换/回收的物理 run（direct 坐标：base = FS_block 基块，blocks = 块数）
struct run_ref {
    uint64_t base   = 0;
    uint64_t blocks = 0;
};

/// 按 inode 的 size / word1.direct 判定形态（god `ftype` 对位）。
file_shape file_shape_of(const raven_Inode_t& in);

/**
 * direct 态的物理 run 描述：[data_root, data_root + ceil(size/4096))。
 * @return false = 非 direct 形态 / data_root 无效（不猜、不返回伪造区间）
 */
bool file_direct_run(const raven_Inode_t& in, uint64_t* base, uint64_t* blocks);

/**
 * 定位写（offset 绝对、不动任何游标）。
 *
 * @param in         句柄内的 inode 映像；成功时就地更新 size / data_root /
 *                   word1.direct（调用方 close 时提交）。
 * @param superseded 可选出参：**本次因尾被占而新开连续 run** 时，回报旧 run；
 *                   非零表示旧 run 已被新 inode 取代，调用方必须在 inode 提交
 *                   （close/析构 inode_write）成功之后 free_run 它（§5.1：
 *                   先写新 inode，后释放旧 run）。失败/无替换时清零。
 *
 * @return 已写字节数（= len）；负数 = -RC_ERR_*。
 *   · len == 0 → 0（不扩文件、零副作用）
 *   · offset+len 溢出 / 非 REGULAR / 形态异常 → -RC_ERR_STATE
 *   · inline→direct 或 direct 换 run 分配不到连续段 → -RC_ERR_NO_BLOCK
 *     （extent 回退是 W6）
 *   · io 失败 → -RC_ERR_IO（本次分配的块已回滚释放）
 */
int64_t file_pwrite(mount& m, raven_Inode_t& in, uint64_t offset,
                    const void* buf, uint64_t len, run_ref* superseded);

/**
 * 定位读（offset 绝对、不动任何游标；纯读、零副作用）。
 *
 * @return 实际读到的字节数（EOF 短读，不超过 size-offset）；负数 = -RC_ERR_*。
 *   · 洞/块内零垫底由写路径保证；direct 态 [0,size) 恒有物理数据。
 */
int64_t file_pread(mount& m, const raven_Inode_t& in, uint64_t offset,
                   void* buf, uint64_t len);

} // namespace rfs
