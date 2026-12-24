#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * vfs/private_file_internal.h — private_file 模块内部跨 TU 声明
 *
 * 落点：src/vfs/；不属于公共头（公共入口仍是 src/include/vfs/private_file.h）。
 * 依赖方向保持单向：本头 → private_file*.cpp → 公共头；禁止 VFS 反向依赖 tmpfs。
 * ──────────────────────────────────────────────────────────────────────── */

#include <new>   /* ::operator new / ::operator delete（chunk 记录） */
#include <stdint.h>
#include <cerrno>

#include "vfs/private_file.h"
#include "vfs/inode.h"
#include "vfs/inode_read.h"
#include "ummu/chunk.h"                 /* chunk / ummu::chunk_state */
#include "ummu/ensure.h"                /* ummu_host_get / ummu_host_put */
#include "ummu/ummu.h"                  /* ummu_fetch_page_* / publish */
#include "memory/FreePagesAllocator.h"  /* FPA exact 页分配/释放 */
#include "memory/main_phyaddr_access_window.h"  /* PHYACC_VA */
#include "util/lock.h"                  /* spinlock_interrupt_about_guard */

namespace private_file_detail {

constexpr uint64_t kPageSize = 4096;
constexpr uint64_t kPageMask = kPageSize - 1;
constexpr unsigned kReleaseBatch = 16;

inline private_file_t* host_as_private_file(content_host_t* h)
{
    /* private_file_t.host 是首成员（偏移 0；static_assert 兜底）。 */
    return reinterpret_cast<private_file_t*>(h);
}

inline uint64_t align_down_page(uint64_t v)
{
    return v & ~kPageMask;
}

inline uint64_t align_up_page_sat(uint64_t v)
{
    if (v > UINT64_MAX - kPageMask) return UINT64_MAX;
    return (v + kPageMask) & ~kPageMask;
}

/* S4 P0：detached BORROWED alias 挂起表（调用方持 pf->host.lock）。
 * 键为 chunk* 指针值，不 dereference c，支持 stale 快照指针只做身份比较。 */
inline uint64_t pf_pending_key(const chunk* c)
{
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(c));
}

inline bool pf_pending_add_locked(private_file_t* pf, chunk* c)
{
    if (pf == nullptr || c == nullptr) return false;
    return pf->pending_borrowed.insert(c, pf_pending_key(c), 0);
}

inline void pf_pending_remove_locked(private_file_t* pf, const chunk* c)
{
    if (pf == nullptr || c == nullptr) return;
    (void)pf->pending_borrowed.erase(pf_pending_key(c));
}

inline chunk* pf_pending_find_locked(content_host_t* h, const chunk* c)
{
    if (h == nullptr || c == nullptr || h->klass != CONTENT_PRIVATE_FILE)
        return nullptr;
    private_file_t* pf = host_as_private_file(h);
    return pf->pending_borrowed.find(pf_pending_key(c));
}

inline chunk* pf_pending_claim_locked(content_host_t* h, const chunk* c)
{
    chunk* p = pf_pending_find_locked(h, c);
    if (p == nullptr || p != c) return nullptr;
    if (p->state() != ummu::chunk_state::borrowed || p->pin_count != 0 ||
        p->map_count != 0) {
        return nullptr;
    }
    private_file_t* pf = host_as_private_file(h);
    chunk* got = pf->pending_borrowed.erase(pf_pending_key(c));
    if (got != p) return nullptr;
    /* 保留 kDetached 到 retire 回调：它是“来自 pending 表的 orphan”精确
     * 标记，回调据此只对 pending orphan 递减 orphan_borrowed（防止 direct
     * sweep 退休路径误扣）。一次性所有权仍由“已从 pending 表摘除”保证。 */
    return p;
}

/* S3a：私有树里一条 chunk 记录是否可用（调用方持 private_file.host.lock）。
 * BORROWED 必须能解到仍 RESIDENT 的源 chunk，否则视为坏记录报错，绝不把
 * real_address 当 paddr 使用。 */
enum class pf_hit_t { none, resident, borrowed, bad };

pf_hit_t classify_pf_hit(const chunk* c);

/* S3a 借用建立协议（D7 + §5.3）：
 *   i_lock(source) > source_inode.host.lock > private_file.host.lock
 * 锁外先分配 alias 记录；锁内只做 i_size 复核 / 源 chunk 查找+borrow_count++ /
 * 私有树二次查插；任一步失败逆序回滚（borrow_count-- + delete）。
 * 返回已 pin（pin_count=1）的 alias 或竞争胜者（已 pin）；不满足条件返回
 * nullptr 且 *out_fatal=false（调用方回退私有复制）；命中坏记录返回 nullptr
 * 且 *out_fatal=true。 */
chunk* private_file_borrow_alias(private_file_t* pf, uint64_t off,
                                 bool* out_fatal);

/* S3a/S4：源 inode 失效/释放时移除私有树区间 [lo, hi) 内的 BORROWED 记录。
 * 锁序：source.host.lock > private.host.lock（先摘树/看 pin_count，再在源锁
 * 内减 borrow_count；源锁外 delete，不持锁重活）。
 * S4 延迟退休：pin_count>0 的在途别名只从树摘除，仍保留源 borrow_count
 * 引用（orphan_borrowed++）；等最后一个 ummu_chunk_put pin 归零后由
 * retire_borrowed 归还 borrow_count 并 delete，绝不在仍被 pin 时 UAF。 */
/* 返回 0 成功（含无可摘项）；-ENOMEM：pending 挂起表登记失败且本轮无
 * 进展（alias 留在树中，borrow_count 保留，调用方按错误上报）。 */
int private_file_drop_borrowed_range(private_file_t* pf, uint64_t lo,
                                     uint64_t hi);

} // namespace private_file_detail

/* ── 跨 TU 的 content_host_ops 回调与内部入口（private_file.cpp 聚合 ops 表）── */
void free_frame(phyaddr_t pa);
/* S3a/S4：退休（已从 private 树摘除的）BORROWED alias 回调（锁外调用）。
 * 归还源 borrow_count 并 delete 记录，绝不 free 源帧；不持 private.host.lock
 * 重入，也不在 source.host.lock 内 delete。若宿主 release 正等待在途别名
 * 归零（release_pending && !release_active），最后一个回调负责最终销毁。 */
void private_file_retire_borrowed(content_host_t* h, chunk* c);

/* S4 源失效竞态修复：BORROWED alias 的 PTE 映射提交门。 */
bool private_file_borrow_map_commit(content_host_t* h, chunk* c,
                                    uint64_t pte_new);

bool private_file_range_ok(content_host_t* h, uint64_t off, uint64_t len);
int private_file_chunk_load_or_found(content_host_t* h, uint64_t off,
                                     chunk** out);
int private_file_chunk_load_or_found_ro(content_host_t* h, uint64_t off,
                                        chunk** out);
int private_file_chunk_lookup_resident(content_host_t* h, uint64_t off,
                                       chunk** out);
int private_file_chunk_cow_break(content_host_t* h, uint64_t off, chunk** out);
void private_file_release(content_host_t* h);
void private_file_finalize(private_file_t* pf);
