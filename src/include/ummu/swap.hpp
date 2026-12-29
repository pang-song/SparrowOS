#pragma once

/*
 * ummu/swap.hpp — swap 引擎头文件契约（draft，非最终 spec）
 *
 * 定位：实现 swap_design_draft.md 的「对象换入/换出」所需的引擎层数据与接口；
 *      不重新定义页状态机与回收策略（仍在 ummu/chunk.h、content_tree.h、
 *      swap_design_draft.md / swap_engine.md 中）。
 *
 * 设计摘要：
 *   · swap 只服务 RAM 背衬页（pure_mem / private_file / tmpfs）；文件背衬页走
 *     writeback_drop，不占 swap 槽。
 *   · 位置编码在 chunk.real_address：[63:56] area_id，[55:0] base_slot
 *     （4K 槽号；多页 chunk 占 2^order 个连续槽）。RESIDENT（含写回/换出
 *     on_dma 在途）时 real_address 仍是 paddr；仅 SWAPPED（含换入 on_dma
 *     在途）时是槽编码。
 *   · 全局 swap 反向索引不建 chunk** slot 表；passive swap-in 沿
 *     VA -> binding -> pages.find(off) 找 chunk。swapoff 通过遍历全局
 *     content_tree 存活链枚举已换出 chunk（见 swap_engine.md §6）。
 *   · 异步接口是「两阶段阻塞」：swap*_async 只做占位/构造 bio/提交，
 *     swap*_wait 保证全部 bio 完成并提交最终 chunk 状态；async 返回错误时
 *     自行排干已提交 bio 并回滚，调用方无需再 wait。
 *   · 在途 latch 统一用 chunk_flags::kOnDma（+ chunk.dma_gen/pin_count），
 *     不存在 SWAP_IN/SWAPOUT 独立 state/flag；start 记录 bio->dma_gen，
 *     wait 用 chunk_dma_end(c, dma_gen) 校验 generation 后清位/还 pin。
 *   · 所有输入输出接口返回 int：0 成功 / 负标准 errno（不使用 KURD/OS_*）。
 *
 * 锁纪律（详见 Docs/LockDiscipline.md 待登记条目）：
 *   · 不得持 host.lock / 任何 IF=0 自旋锁调用 submit/wait 或 FPA/kblk；
 *     swap*_async/wait 要求线程态（IF=1），可在 kswapd / 可睡眠 fault 上下文调用。
 *   · host.lock 只用于短临界区置/清 chunk latch 与更新 real_address/state；
 *     存储层 bitmap/计数字段由 swap_storage_t::lock 保护，二者不嵌套。
 *   · 回收/换出路径不得做堆分配；`swap_storage_t::swap_io_pool` 只预分配
 *     IO 槽（每槽含 `kblk::bio` 对象存储 + `bios` 指针数组），在 async 时
 *     取槽、wait/回滚时归还；**不分配、不回收、不复用 `swap_bio`**。
 *     `swap_bio` 始终由调用方在外部构造并手动填写 `c`/`host`/`dir`/`order`/
 *     `page_state` 后传给 async，wait 使用同一个对象。
 */

#include <stdint.h>

#include <lib/Ktemplats.h>
#include <memory/BCB_fnd_V5.h>
#include <memory/memory_base.h>   /* page_state_t */
#include <block_device.hpp>
#include <util/lock.h>            /* spinlock_cpp_t */
#include "ummu/chunk.h"
#include "ummu/swap_internal.h"

struct content_host_t;
class swap_storage_t;
struct swap_storage_lookup_access;

/* ── 基本常量 ─────────────────────────────────────────────────────────── */

inline constexpr uint64_t SWAP_SLOT_SHIFT = 12;          /* 4 KiB 槽 */
inline constexpr uint64_t SWAP_SLOT_BYTES = 1ull << SWAP_SLOT_SHIFT;

inline constexpr uint32_t SWAP_MAX_STORAGES = 64;        /* global_swap_storages 容量 */
inline constexpr uint8_t  SWAP_MAX_AREA_ID   = 63;       /* 合法 area_id: 0..63 */

namespace ummu::swap_encoding {

inline constexpr uint64_t kAreaShift = 56;
inline constexpr uint64_t kSlotMask  = (1ull << kAreaShift) - 1;

} // namespace ummu::swap_encoding

/*
 * 把 (area_id, base_slot) 编成 chunk.real_address 的槽编码。
 * 前置：area_id <= SWAP_MAX_AREA_ID、base_slot 已按 2^order 对齐且未超过
 *       56 位（见 swap_engine.md §2.2）；违反时属调用方违约，不静默截断。
 */
inline constexpr uint64_t swap_encode_slot(uint8_t area_id, uint64_t base_slot)
{
    return (static_cast<uint64_t>(area_id) << ummu::swap_encoding::kAreaShift) |
           (base_slot & ummu::swap_encoding::kSlotMask);
}

inline constexpr uint8_t swap_decode_area(uint64_t real_address)
{
    return static_cast<uint8_t>(
        (real_address >> ummu::swap_encoding::kAreaShift) & 0xFFu);
}

inline constexpr uint64_t swap_decode_base_slot(uint64_t real_address)
{
    return real_address & ummu::swap_encoding::kSlotMask;
}

/* ── 输入区间：swapon 的 swap_interval_t ─────────────────────────────── */

/*
 * 一个 swap_interval_t 描述一个 block_device 窗口中的连续 order-0 页区间。
 * swapon 会按 in_blk_base_lba 排序并拼成 swap_storage 的连续逻辑槽域；
 * 多 interval 之间不要求物理连续，但逻辑页号连续递增。
 *
 * 字段约束（swapon 校验，失败返回 -EINVAL/-ERANGE）：
 *   · blk != nullptr，且窗口已绑定（有有效 capacity）；
 *   · pages_count > 0，且窗口内的区间 [in_blk_base_lba,
 *     in_blk_base_lba + pages_count * SWAP_SLOT_BYTES / lbs) 不越界；
 *   · pages_count * SWAP_SLOT_BYTES 必须被 blk 的 logical block size 整除
 *     （lbs 目前允许 512/1024/2048/4096）；
 *   · 同一 swapon 输入内区间不得重叠；每段在 storage 中占一段连续逻辑槽。
 */
struct swap_interval_t {
    kblk::block_device* blk = nullptr; /* 长期借用；假设 gendisk 永恒存在、不热拔，无 pin/unpin */
    uint64_t pages_count = 0;          /* order-0(4K) 页数 */
    uint64_t in_blk_base_lba = 0;      /* 该窗口内的起始 LBA（设备 LBA 单位） */
};

/* ── 交换请求：swap_bio ──────────────────────────────────────────────── */

enum class swap_bio_dir : uint8_t {
    out = 0,    /* RESIDENT(on_dma) -> SWAPPED：写盘到已预留槽 */
    in  = 1,    /* SWAPPED(on_dma) -> RESIDENT：从槽读盘到已分配帧 */
};

enum class swap_bio_phase : uint8_t {
    idle      = 0,  /* 未开始 */
    prepared  = 1,  /* 槽/帧已占位，bio 对象尚未提交 */
    submitted = 2,  /* 全部 bio 已 submit，等待 wait */
    waited    = 3,  /* 全部 bio 已 wait，尚未提交 chunk 状态 */
    done      = 4,  /* 已提交 chunk 最终状态，可归还/复用请求 */
    failed    = 5,  /* 失败并已回滚，可归还/复用请求 */
};

/*
 * 一次 swap I/O 的请求描述。
 *
 * 生命周期与所有权：
 *   · `swap_bio` 由调用方在外部构造/持有（栈上、静态数组或 swapoff 的 plan
 *     数组均可）；storage 不分配、不回收、不复用 `swap_bio` 本体。调用方在
 *     调 async 前手动填写 `c`、`host`、`dir`、`order`、`page_state`，此后到
 *     wait 完成前对象地址必须稳定、不可拷贝/移动；调用方不得改写 storage
 *     维护字段（owner/phase/base_slot/paddr/bio_count/submitted/dma_gen/
 *     status/io_token/bios）。
 *   · `swap_io_pool` 只存 IO 槽：每槽包含一次在途请求所需的 `kblk::bio`
 *     对象存储与 `bios` 指针数组；async 从池取一个槽（绑定到 `bio->io_token`），
 *     wait 或失败回滚时析构 bio 并归还槽。`bios` 指向该槽内的指针数组，
 *     `kblk::bio` 对象由 storage 做 placement new/显式析构并负责生命周期；
 *     回收路径禁止在 async 中做堆分配。
 *   · 本结构除 `io_token` 外只由 storage 写 bio 资源字段；无锁访问者必须是
 *     在调用线程内、或已通过 swap_bio 的 phase 协议与 storage 串行化。
 */
struct swap_bio {
    /* ── 调用方填写（swapoff 内部代填）── */
    chunk*          c          = nullptr;  /* 目标 chunk；在途由 chunk latch 保活 */
    content_host_t* host       = nullptr;  /* 所属宿主，用于锁/唤醒/页树；借用 */
    swap_bio_dir    dir        = swap_bio_dir::out;
    page_state_t    page_state = page_state_t::user_anonymous; /* FPA 分配口径 */
    uint8_t         order      = 0;        /* chunk.order；多页 chunk 占 2^order 槽 */

    /* ── swap_storage 维护（调用方只读）── */
    swap_storage_t* owner      = nullptr;  /* 所属 storage；生命周期由调用方保活 */
    swap_bio_phase  phase      = swap_bio_phase::idle;
    uint8_t         _pad       = 0;
    uint64_t        base_slot  = 0;        /* 4K 槽基址；在完成前不得写入 chunk.real_address */
    uint64_t        paddr      = 0;        /* in: 目标帧基址；out: 源帧基址 */
    uint32_t        bio_count  = 0;        /* 本请求需要的 kblk::bio 数（跨 interval 分段时 >1） */
    uint32_t        submitted  = 0;        /* 已成功 submit 的 bio 数 */
    uint32_t        dma_gen    = 0;        /* async 时 chunk_dma_begin 返回的 generation */
    int             status     = 0;        /* 首个负 errno；0 = 尚无错误/成功 */
    kblk::bio**     bios       = nullptr;  /* 指向已绑定 IO 槽内的 bio 指针数组；owner 所有 */
    void*           io_token   = nullptr;  /* storage 私有：async 绑定的 IO 槽句柄，调用方禁用 */
};

/* ── swap 存储引擎：swap_storage_t ───────────────────────────────────── */

/*
 * 一个 swap_storage_t 对应一次 swapon 实例（一个 area_id），负责：
 *   1. swap_interval_t 列表 → 连续逻辑 order-0 槽域（排序/校验/映射）；
 *   2. 槽分配/归还（BCB_fnd_V5 + 4K 槽号换算 + 掐头去尾护栏）；
 *   3. 两阶段 swap I/O 的 bio 池、槽/帧占位与回滚；
 *   4. swapoff：枚举已换出 chunk、预分配全部元数据与物理帧、批量换入、
 *      全部成功后再统一提交（详见 swap_engine.md §6）。
 *
 * 生命周期：
 *   · 必须通过真构造创建（new swap_storage_t）/显式析构；禁止把 BSS/原始页
 *     清零当构造。构造/析构只管理对象自身内存，不触碰业务状态或全局表。
 *   · 业务启用由 swapon() 完成：失败时无全局注册、无残留资源；
 *     成功后才可被 global_swap_storages[area_id] 查到。
 *   · 析构前必须已完成 swapoff() 且无在途 swap_bio（owner 指针悬空即违约）；
 *     swapoff 成功后才从 global_swap_storages 注销。
 */
/* ── 0.2.3 阶段 7 只读对账（R5/执行计划 §4.3）────────────────────────── */
struct swap_storage_reconcile {
    uint8_t  area_id = 0xFF;
    uint64_t total_slots = 0;          /* pages_count_（含槽 0 头） */
    uint64_t usable_slots = 0;         /* pages_count_ - 1 */
    uint64_t free_slots = 0;           /* free_slots_ 字段 */
    uint64_t bcb_free_slots = 0;       /* 位图 free_count 折算 4K 槽 */
    uint64_t swapped_chunks = 0;       /* in_storage_chunks_ */
    uint64_t swap_in_pages = 0;
    uint64_t swap_out_pages = 0;
    uint64_t inflight = 0;             /* inflight_count_ */
    uint64_t io_pool_used = 0;         /* io_pool slot_bitmap 占用槽数 */
    bool     bcb_valid = false;        /* btree_validation()==0 */
    bool     slot_ok = false;          /* 槽位图/free_slots/inflight/pool 自洽 */
};

struct swap_reconcile_result {
    uint32_t active_storages = 0;
    uint64_t total_slots = 0;
    uint64_t usable_slots = 0;
    uint64_t free_slots_sum = 0;
    uint64_t bcb_free_slots_sum = 0;
    uint64_t swapped_chunks_sum = 0;
    uint64_t swap_in_pages_sum = 0;
    uint64_t swap_out_pages_sum = 0;
    uint64_t inflight_sum = 0;
    uint64_t io_pool_used_sum = 0;
    uint64_t vm_swap_total_pages = 0;
    uint64_t vm_swap_free_pages = 0;
    uint64_t vm_pswpin_pages = 0;
    uint64_t vm_pswpout_pages = 0;
    bool     bcb_valid = false;
    bool     slots_ok = false;
    bool     counters_ok = false;
    bool     ok = false;
};

class swap_storage_t {
public:
    swap_storage_t();
    ~swap_storage_t();

    swap_storage_t(const swap_storage_t&) = delete;
    swap_storage_t& operator=(const swap_storage_t&) = delete;

    /*
     * 启用一个 swap storage。
     * 返回：
     *   0        成功：interval 已排序并建立逻辑槽域、alloc_engine 已构造、
     *            I/O 池已预分配、storage 已分配 area_id 并登记到
     *            global_swap_storages；此后可调用 swap*。
     *   -EINVAL  参数非法：bio_pool_size==0/链表为空/含空 blk/pages_count==0/
     *            区间重叠/LBA 换算后越界/区间不满足设备 LBS 对齐/已 active。
     *   -ENOMEM  bitmap/池/内部数组分配失败，或 FPA/BCB 初始化资源不足；
     *            全部回滚，无全局注册。
     *   -EEXIST  64 个 area_id 已用尽（无空闲 id）或区间段数非法。
     *   -EIO     BCB_fnd_V5 初始化/折叠失败（内部异常）；回滚并释放。
     * 失败副作用：无全局登记、对象保持未 active；可修正后重试。
     *
     * bio_pool_size：IO 槽池平铺的 kblk::bio 槽总数（不是请求数），默认 256；
     * 一个在途请求需占用其中连续的 bio_count 个槽（跨 interval 分段数）。
     */
    int swapon(const Ktemplats::list_doubly<swap_interval_t>& swap_intervals,
               uint32_t bio_pool_size = 256);

    /*
     * 全量排干并停用本 storage。
     *
     * 流程（合流法实现约束，见 swap_engine.md §6）：
     *   1. 标记 swapoff_in_progress，禁止新的 swapout 向本 area 分配槽；
     *      等该 area 在途 on_dma（resident 侧换出/写回、swapped 侧换入）与
     *      异步请求落地。
     *   2. 在 storage 锁内取 in_storage_chunks_ 快照作为元数据上界，预分配
     *      plan / swap_bio[] 等元数据；再遍历全局 content_tree 存活链（逐桶
     *      快照 + 宿主引用保活），收集所有 state==SWAPPED 且 area_id==本
     *      storage 的 chunk 并逐项锁存（不会使用 swap_slot_table；多页 chunk
     *      按 order 整体处理），扫描后校验实际数 <= 快照。
     *   3. 用 get_free_bytes()/mem_info 做 early reject（无锁近似，仅作快速
     *      拒绝，不保证 per-BCB/order 连续块）；按 plan 汇总 order/page_state
     *      需求并按 order 降序一次性 FPA exact 预分配全部 2^order 连续帧
     *      （try_lock_always_try=0：-EBUSY 有限重试，-ENOMEM 真实不足）；
     *      任何最终失败 → 逆序释放全部已分配帧/元数据/清 latch，chunk 与槽
     *      全部保持不变，返回 -ENOMEM/-EBUSY（上层可有限重试或先触发 kswapd）。
     *   4. 填好 plan 请求，按小批（batch_cap = max(max_bio_count, 64)）使用
     *      swapoff 私有临时 bio 原始存储分批 submit/wait（不占用 io_pool、
     *      不影响回收热路径零分配）；全部批次成功前不得修改
     *      chunk.real_address/state，也不得归还任何槽（deferred commit）。
     *      任一批失败 → 排干已提交 bio、丢弃全部预分配帧、清 latch、释放
     *      元数据，所有 chunk 保持 SWAPPED、所有槽保持占用。
     *   5. 全部 I/O 成功后统一提交（deferred commit）：先全量复核槽/计数/
     *      host 树身份与 latch，再逐个 host.lock 内 chunk_dma_end、写
     *      real_address=paddr、state=RESIDENT、mark_accessed、
     *      after_swapin_commit；放锁后 storage.lock 内 free_slot、
     *      in_storage_chunks_--、swap_in_pages_ += slots、pswpin += slots；
     *      全部提交后按 host 去重、锁外 content_page_wake_all。
     *   6. 对账（槽全空仅剩槽 0、in_storage_chunks_==0、无在途、BCB/池一致）
     *      通过后才摘除 global_swap_storages[area_id] 并扣 SwapTotal/SwapFree
     *      剩余量；等待 global 表 lookup pin 归零后再置 inactive、注销
     *      gendisk window、释放 plan/batch/io_pool/alloc_engine。提交动作是
     *      纯内存/锁内且不可失败；失败路径按「清 latch → 解冻 → wake」回滚，
     *      不摘表、不改 chunk/槽，可重试（Phase6 对账防御失败保持 active 可重试）。
     *
     * 返回：
     *   0        成功，storage 已停用且所有槽已归还/对账通过。
     *   -EINVAL  当前未 active 或状态非法。
     *   -ENOMEM  early reject 或 FPA exact 预分配真实不足（无任何状态改变；
     *            允许上层有限重试或先触发 kswapd 再重试）。
     *   -EIO     某个 chunk 换入 I/O 失败（已整体回滚，未提交任何 chunk）。
     *   -EBUSY   仍有在途 swapout/swapin 无法在等待窗口内排干、锁竞争重试
     *            耗尽，或并发扫描发现计数/状态不一致；不改变已提交状态。
     * 失败副作用：阶段 0-4 失败均不改变任何 chunk/槽（已预分配的帧/元数据
     * 全部释放）；成功后才摘除全局登记。
     */
    int swapoff();

    /*
     * 发起一次 swap-in（SWAPPED -> RESIDENT）。
     * 调用方填写 bio->c/host/order/page_state；storage 在 host.lock 内复核
     * chunk 为 SWAPPED 且未 on_dma（或等 latch 后重查）、调用
     * chunk_dma_begin(c, swapped, &bio->dma_gen) 置 on_dma、解码槽、
     * 分配/使用目标帧、构造并立即 submit 全部 bio。
     * 返回：
     *   0       全部 bio 已 submit；调用方必须随后调用 swapin_wait(bio)。
     *   -EINVAL bio/c/host 为空、c 非 SWAPPED、order 不一致、槽编码非法。
     *   -ENOMEM 目标帧分配失败（无状态改变）。
     *   -EIO    bio 构造/submit 失败；已自行排干并回滚 latch/帧，调用方
     *           无需再 wait。
     *   -EBUSY  chunk 正在 on_dma 在途（写回/换出/换入）；不产生新 I/O
     *           （调用方按等待/重试语义处理；页等待路径应通过 page_wait 阻塞）。
     * 失败副作用：除已成功提交且等待 wait 的 0 路径外，失败路径不改变
     * chunk 状态/槽/帧；调用方不得在失败后调用 wait。
     */
    int swapin_async(swap_bio* bio);
    /* 阶段6：调用方在 host.lock 内已用 chunk_dma_begin(c, swapped, &gen)
     * 取得 latch；bio->dma_gen 必须填该 gen。只校验 latch/槽编码/order，
     * 分配目标帧/IO 槽并提交，不重复 begin；失败按既有契约排干/释放帧/
     * 清 latch（由调用方 wrapper 兜底确保 latch 释放）。 */
    int swapin_async_latched(swap_bio* bio);

    /*
     * 发起一次 swap-out（RESIDENT -> SWAPPED）。
     *
     * 调用方必须已完成候选筛选与映射前置：映射页（map_count>0）照样必须回收，
     * 由更上层完成 unmap-first + 同步 TLB shootdown 并复核无新映射后进入；只跳过
     * state==BORROWED 的别名记录，被借用源页（borrow_count>0）可换出但由上层排最后
     * 并在换出前解除 alias 映射/引用。chunk 必须 RESIDENT、pin_count==0。
     * storage 在 host.lock 内
     * 调 chunk_dma_begin(c, resident, &bio->dma_gen) 置 on_dma、向
     * alloc_engine 预留 2^order 连续槽，构造并 submit 全部写 bio。**不在此处
     * 修改 chunk.real_address/state**（槽号保存在 bio->base_slot）；写完成后
     * 由 swapout_wait 提交并用 chunk_dma_end(c, bio->dma_gen) 清 latch。
     * 返回：0 成功（必须随后调 swapout_wait）；-EINVAL/-ENOMEM/-EIO/-EBUSY
     * 同 swapin_async 的失败契约；失败的 async 已自行排干并回滚槽/latch，
     * 调用方不得再调用 wait。
     */
    int swapout_async(swap_bio* bio);
    /* 阶段6：调用方已在 host.lock 内完成 chunk_dma_begin(c, resident, &gen)
     * （且已完成 unmap-first + ACK 复核 map_count==0）；bio->dma_gen 必须填
     * 该 gen。校验 latch/状态后只分配槽 + 提交写 bio，不重复 begin。 */
    int swapout_async_latched(swap_bio* bio);

    /*
     * 等待并完成一次 swap-in。
     * 返回：
     *   0       全部 bio 成功；chunk -> RESIDENT，real_address=目标帧 paddr，
     *           归还槽，chunk_dma_end(c, dma_gen) 清 on_dma，wake_all(page_wait)；
     *           可复用 bio。
     *   -EINVAL bio/owner/phase 非法或 bio 不属于本 storage。
     *   -EIO     任一 bio 失败；保留 chunk 为 SWAPPED、保留槽，释放已分配帧，
     *           chunk_dma_end(c, dma_gen) 清 on_dma 并唤醒等待者重查；可重试。
     * 失败副作用：同错误说明；bio 归还池（phase=failed/done）。
     */
    int swapin_wait(swap_bio* bio);

    /*
     * 等待并完成一次 swap-out。
     * 返回：
     *   0       全部 bio 成功；在 host.lock 内置
     *           real_address=swap_encode_slot(area_id, base_slot)、
     *           state=SWAPPED、chunk_dma_end(c, dma_gen) 清 on_dma，锁外释放原
     *           物理帧、wake；
     *           槽已提交不再归还（等待下次 swapin 或 teardown 归还）。
     *   -EINVAL bio/owner/phase 非法。
     *   -EIO     任一 bio 失败；chunk 保持 RESIDENT、chunk_dma_end(c, dma_gen)
     *           清 on_dma、归还预留槽、不释放原帧；调用方不得当作已换出。
     * 失败副作用：同错误说明；bio 归还池。
     */
    int swapout_wait(swap_bio* bio);

    /* 只读诊断：area_id 在 swapon 分配；未 active 时返回 0xFF。 */
    uint8_t area_id() const { return area_id_; }
    bool is_active() const { return active_; }
    uint64_t total_slots() const { return pages_count_; }
    uint64_t swapped_chunks() const { return in_storage_chunks_; }
    uint64_t free_slots() const { return free_slots_; }
    uint64_t swap_in_pages() const { return swap_in_pages_; }
    uint64_t swap_out_pages() const { return swap_out_pages_; }

    /* 0.2.3 阶段 4：归还一个 SWAPPED chunk 的槽（统一释放分派专用）。
     * 本方法自行取 storage.lock；复核 free_slot 四道护栏后归还 2^order 槽、
     * free_slots_ += 2^order、in_storage_chunks_--（下溢防御夹 0 并返回 -EIO）。
     * 调用方不得持 storage.lock/host.lock；未 active 返回 -EINVAL。 */
    int release_swapped_slot(uint8_t order, uint64_t base_slot);

    /* 0.2.3 阶段 4：只读状态快照（kshell swapstat / 对账）；内部取 storage.lock
     * 拷贝字段，不持锁输出、不分配。 */
    void status_snapshot(struct swap_storage_status_t* out);

    /* 0.2.3 阶段 7：只读对账（内部取 storage.lock；不分配/不打印）。
     * 返回 0 成功；-EINVAL out 空或 storage 未 active。 */
    int reconcile(struct swap_storage_reconcile* out);

private:
    friend struct swap_storage_lookup_access;

    /*
     * 槽域分配引擎：BCB_fnd_V5 外层包装（不直接暴露给调用方）。
     *   · bitmap 由 swapon 分配/清零，以 order-0 叶子标出
     *     [0, pages_count) 可用、其余（含掐头/模型尾部）occupied，再
     *     inherit_init + fold_up_from_leaves 构造规范成年树；
     *   · 对外一切用 4K 槽号 base_slot；进 BCB 前 >> order，出 BCB 后
     *     << order；释放带四道护栏（阶/对齐/usable 区间/BCB 防线）。
     *   · 单位：model_order 为 M=ceil_log2(pages_count)（至少 0），模型槽域
     *     为 2^M 个 order-0 槽；逻辑槽 0 保留为 8B 固定头（magic/version 等），
     *     因此 usable_lo=1、usable_hi=pages_count，可分配区间为
     *     [1, pages_count)；pages_count 含头槽，空闲槽初始为 pages_count-1。
     */
    struct swap_alloc_engine {
        BCB_fnd_V5 fnd;
        uint8_t* bitmap = nullptr;
        uint8_t model_order = 0;
        uint64_t usable_lo = 0;
        uint64_t usable_hi = 0;
    };

    /* 实现文件定义：预分配 IO 槽池（平铺 kblk::bio 槽 + 并行指针表 + 占用
     * 位图），不含 swap_bio 本体。一个在途请求从池中占用连续的 bio_count 个
     * 槽：
     *   · bio_pool 指向未构造的原始存储（bio_pool_size * sizeof(kblk::bio)，
     *     按 alignof(kblk::bio) 对齐）；async 对占用槽做 placement new，
     *     wait/失败回滚时显式析构；不得对整片直接 new[]/delete[] 或当已构造对象
     *     读写；
     *   · bio_ptrs_pool[i] 在 init 时预渲染为 &bio_pool[i]，bio->bios 指向
     *     本次占用起始处的连续切片；
     *   · slot_bitmap 长度 ceil(bio_pool_size/8)，1=占用；acquire/release 受
     *     storage.lock 保护，分配连续空槽。错误区分（2026-12-21）：
     *       -EBUSY = IO 池瞬时占用/无连续段，等在途请求归还槽后可重试；
     *       -ENOMEM = 请求本身超出池容量（如 bio_count > bio_pool_size），
     *                 重试无意义；
     *     不做临时分配；*_async 不内部阻塞等槽、不做单请求降级分段；上层可维护
     *     在途 swap_bio 列表（或批量 helper）在 -EBUSY 时先 wait 已提交请求回收槽。 */
    struct swap_io_pool {
        uint32_t    bio_pool_size = 256;      /* bio 槽总数（非请求数） */
        kblk::bio*  bio_pool = nullptr;       /* 原始存储：先分配 */
        kblk::bio** bio_ptrs_pool = nullptr;  /* 长度 bio_pool_size，预渲染指针表 */
        uint8_t*    slot_bitmap = nullptr;    /* 长度 ceil(bio_pool_size/8) */
    };

    /* 内部辅助（定义在 swap 实现 TU；不在头文件展开以保持依赖收敛）。 */
    int  build_alloc_engine();
    void destroy_alloc_engine();
    int  alloc_slot(uint8_t order, uint64_t* out_base_slot);
    int  free_slot(uint8_t order, uint64_t base_slot);
    int  init_io_pool();
    void destroy_io_pool();
    void* acquire_io_slot(swap_bio* bio);
    void release_io_slot(void* slot);
    int  submit_all_(swap_bio* bio);
    int  wait_all_(swap_bio* bio);
    void destroy_bios_(swap_bio* bio);
    /* latch 之后的公共收尾（启动槽/帧/IO 槽并 submit）；两个入口共用。 */
    int  swapin_launch_(swap_bio* bio);
    int  swapout_launch_(swap_bio* bio);
    int  resolve_interval(uint64_t slot, kblk::block_device** out_blk,
                          uint64_t* out_lba, uint64_t* out_max_lba);

    /* ── 数据 ───────────────────────────────────────────────────────── */
    /* 排序后的 interval 元数据（逻辑槽映射 + 设备几何）；swapon 分配，
     * swapoff/析构释放。逻辑槽 0 为保留 8B 头，usable_lo=1。 */
    ummu::swap_detail::interval_desc_t* intervals = nullptr;
    uint32_t intervals_count = 0;       /* swapon 输入区间段数（排序后） */
    kblk::gendisk_window_reg* window_regs = nullptr; /* intervals_count 个登记项 */
    uint32_t registered_windows_ = 0;   /* 已登记进 gendisk 树的项数 */
    uint64_t in_storage_chunks_ = 0;    /* 当前已 SWAPPED 的 chunk 数（不是页/slot 数） */
    uint64_t pages_count_ = 0;          /* storage 总 order-0 槽数 */
    uint64_t free_slots_ = 0;           /* 当前空闲槽数（供 meminfo/对账） */
    uint64_t swap_in_pages_ = 0;        /* 累计换入页数（4K 折算） */
    uint64_t swap_out_pages_ = 0;       /* 累计换出页数（4K 折算） */

    swap_alloc_engine alloc_engine;
    swap_io_pool io_pool;

    uint8_t area_id_ = 0xFF;            /* swapon 成功后 0..SWAP_MAX_AREA_ID */
    bool active_ = false;
    bool swapoff_in_progress = false;
    uint32_t inflight_count_ = 0;       /* 已 latch 但尚未 wait/回滚落地的请求数 */
    /* 全局表 lookup 保活计数（global_swap_storages_lock 保护）：经全局表取
     * 裸指针的路径必须 pin/unpin；Phase6 摘表后等待归零再释放/置 inactive。 */
    uint32_t lookup_refs_ = 0;

    /* 保护本 storage 的槽域/池/计数器/状态；不与 host.lock 嵌套，不跨 I/O。 */
    spinlock_cpp_t lock;
};

/* ── 只读状态观测（0.2.3 阶段 4，swapstat 最小口径）────────────────── */
struct swap_storage_status_t {
    uint8_t  area_id = 0xFF;
    bool     active = false;
    uint64_t total_slots = 0;       /* pages_count_（含槽 0 保留头） */
    uint64_t free_slots = 0;
    uint64_t swapped_chunks = 0;    /* in_storage_chunks_ */
    uint64_t swap_in_pages = 0;
    uint64_t swap_out_pages = 0;
};

/* 快照全部 active storage（最多 cap 条）：先在 global 叶锁内拷指针数组并
 * 放锁，再逐个取 storage->lock 快照（两把叶锁不嵌套）；不分配、不打印。
 * 返回：0 成功（out_count 写实际条数，可 0）；-EINVAL 参数非法；
 * -ENOSPC cap 不足以容纳 active 条数（已写部分仍有效）。 */
int swap_global_status_snapshot(swap_storage_status_t* out, uint32_t cap,
                                uint32_t* out_count);

/* 全局只读对账：global 表快照指针（叶锁）→ 放锁逐个 storage.reconcile
 * → 与 vm_stat 全局计数对账（SwapTotal/SwapFree 必须精确等于 active
 * storage 之和；pswpin/pswpout 为累计值，要求 >= active storage 之和）。
 * 返回：0 对账通过；-EIO 发现不一致（out 仍填好供诊断）；-EINVAL 参数非法。 */
int swap_global_reconcile(struct swap_reconcile_result* out);

/* ── 全局 storage 表 ─────────────────────────────────────────────────── */

/*
 * 下标即 area_id；只有 swapon 成功后才指向有效对象，swapoff 成功前不得清空。
 * 访问必须持 global_swap_storages_lock（叶锁，不与 host.lock 嵌套）。
 * 0.2.3 首版单 area，但表按最多 64 个 area 预留（与 area_id 6-bit 容量一致）。
 */
extern swap_storage_t* global_swap_storages[SWAP_MAX_STORAGES];
extern spinlock_cpp_t global_swap_storages_lock;

/* ── swapoff 冻结查询桥（ummu.cpp 等待/故障路径弱声明使用）──
 * 查询 area 当前是否处于 swapoff 冻结窗口；内部经全局表 lookup pin 保活，
 * 两把叶锁（global / storage）不嵌套、不分配、不睡眠。调用方不得持
 * host.lock / 任何 IF=0 自旋锁。
 * 返回：0 成功（*out_swapping 写入）；-EINVAL area_id 越界或 out 空。 */
extern "C" int swap_engine_area_swapping_off(uint8_t area_id, bool* out_swapping);
