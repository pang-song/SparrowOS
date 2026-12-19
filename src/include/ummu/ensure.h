#pragma once

/* ════════════════════════════════════════════════════════════════════════
 * ummu/ensure.h — 可返回的按需补页核心（refactor 自 #PF 默认 handler）
 *
 * 背景（设计方 2026-12-14 拍板，P1）：用户内存 copy 路径（user_mem）不再
 * 依赖用户态 touch 兜底，内核在拷贝时同步补页。为复用 #PF 的取页/映射逻辑，
 * 把原来写在 ummu_fault_default（[[noreturn]]）里的核心抽成本文件声明的
 * **可返回 int（0 / 负 errno）** 函数。
 *
 * 边界：
 *   · 本 API 只做「一页（或 chunk 覆盖的一块）的 chunk_load_or_found →
 *     几何裁剪 → ummu_chunk_map」，不碰 uctx、不 resume/kill。
 *   · 输入用**快照值**，不用 interval / binding 裸指针：调用方在锁内取快照，
 *     出锁后不得再解引用可能被 munmap 释放的对象。
 *   · host 的存活由调用方经 ummu_host_get 保活；本 API 不消费 host 引用，
 *     chunk 的 pin 由 ummu_chunk_map / ummu_chunk_put 按既有契约消费。
 * ════════════════════════════════════════════════════════════════════════ */

#include <stdint.h>
#include <cerrno>

#include "memory/memory_base.h"         /* pgaccess */

#include "ummu/ummu.h"                  /* ummu_chunk_map_result / content_host_t */

class AddressSpace;
struct process;

/* 补页请求（全部是锁内快照值）。
 *
 *   as       —— 目标 AddressSpace（调用方保证仍存活）
 *   host     —— binding 指向的宿主，调用方已 ummu_host_get 保活
 *   vbase    —— 命中的 binding.vbase（页对齐）
 *   bytes    —— binding.bytes（页内尾巴允许，裁剪按页取整）
 *   host_off —— binding.host_off（页对齐）
 *   vend     —— 所属 interval.vend（VMA 页边界）
 *   vaddr    —— 故障/目标线性地址（页内任意字节）
 *   prot     —— interval.prot（PTE 权限来源）
 *   write_fault —— S3b 内部原因位（不改外部 ABI）：#PF W=1 或 user_mem
 *                  write_span/for_write=true；缺省 false。只用于决定私有文件
 *                  host 走 CoW break 还是只读借用 loader；不改变外部调用约定。
 */
struct ummu_faultin_req {
    AddressSpace*   as       = nullptr;
    content_host_t* host     = nullptr;
    uint64_t        vbase    = 0;
    uint64_t        bytes    = 0;
    uint64_t        host_off = 0;
    uint64_t        vend     = 0;
    uint64_t        vaddr    = 0;
    pgaccess        prot{};
    bool            write_fault = false;
};

/* 取一个非绑定引用，给跨锁的 host 保活用。内部包装 ummu.cpp 的 host_ref（refcount++）。
 * 返回：
 *   0        成功，host 引用 +1，调用方必须配对 ummu_host_put
 *   -EINVAL  host 空 / ummu 未初始化 / refcount 溢出或已处于归零释放态
 * 失败副作用：无（不增加引用）。 */
int ummu_host_get(content_host_t* host);

/* 补页核心：等价于 #PF 默认 handler 的 2~4 步，但返回 int 而非 noreturn。
 *
 * res 可为 nullptr；成败都有效（与 ummu_chunk_map 同口径）。
 * 返回：
 *   0        映射已建立；res->pages_new 为实际新覆盖页数
 *   -EINVAL  req/as/host 空或参数非法；不发生 pin 消费
 *   -EFAULT  页未 backing / 几何裁剪为空 / chunk order 越界 / 坏 chunk
 *   -ENOMEM  取页分配失败
 *   -EOPNOTSUPP 宿主不支持所需能力
 *   -EIO     下层映射（AddressSpace enable）失败或 CoW 旧 alias 清理失败
 * 失败副作用：chunk pin 契约与 ummu_chunk_map 一致：进入映射阶段后无论成败
 * 都恰好消费一次 pin；只有映射前置检查失败（还没写页表）由本函数自行
 * ummu_chunk_put 归还 pin。失败可能已写入部分 PTE（-EIO 情形，res 反映）。 */
int ummu_faultin_page(const ummu_faultin_req* req,
                      ummu_chunk_map_result* res = nullptr);

/* 进程上下文补页：给 user_mem 的 copy 路径用。
 *
 * 语义：
 *   1. p / p->vm / p->as 为空 → -EFAULT；
 *   2. vm 读锁内：按 page_align(vaddr) 找 interval + binding；无 interval、
 *      interval->fault == nullptr（不可缺页 VMA）、无 binding → -EFAULT；
 *      快照 host / host_off / bytes / vbase / vend / prot，并 ummu_host_get
 *      保活 host；
 *   3. 出锁后：for_write 且 VMA prot 不可写 → -EFAULT（放 host）；
 *   4. 回锁校验：同一 vbase / host / host_off / bytes / vend 仍命中，否则
 *      -EFAULT（防 munmap 竞态）；出锁；
 *   5. 调 ummu_faultin_page；放 host；返回其结果。
 *
 * 返回：0 成功；-EFAULT 未映射 VA / 不可缺页 VMA / 写只读页 / 竞态失效；
 *   其它负 errno（-ENOMEM/-EIO/-EOPNOTSUPP）透传自 ummu_faultin_page。
 * 真·未映射 VA / 不可缺页 VMA / 写只读页 / 补页失败不 panic、不 terminate
 * 进程。vaddr 可以是页内任意地址，内部按页取整。
 * 失败副作用：可能已补页/写入部分 PTE（取决于下层部分完成）；host 临时引用
 * 始终已配对归还。
 *
 * 并发口径：host 用 ummu_host_get 保活，故不会 UAF；回锁校验排除「同一 VA
 * 已被另一映射替换」的常见竞态。校验出锁与真正写 PTE 之间若并发 munmap，
 * 最多在已拆除的 AddressSpace 上补一页（对象存活，无 UAF），该残留页随
 * AddressSpace 销毁回收；不新增锁、不改锁序。 */
int ummu_ensure_page(process* p, uint64_t vaddr, bool for_write);
