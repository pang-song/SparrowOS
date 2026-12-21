#pragma once
/**
 * block_device.hpp — kernel.elf 世界的块设备系统：gendisk / block_device / bio
 *
 * ═══════════════════════════════════════════════════════════════════════════
 * 范围与边界
 * ═══════════════════════════════════════════════════════════════════════════
 *   · 只服务 kernel.elf。init.elf / panic.elf 继续用它们自己的方言
 *     `src/include/init/core_hardwares/block_device.h`（`blk::device`）：
 *     两个世界不共享 ABI、不互相 include、不用同一个命名空间（init 侧 `blk`，
 *     本文件 `kblk`）。
 *   · 旧的 POD（`src/include/block_device.h`，全局 `BlockDevice` + `BlockDeviceOps`
 *     + 全局 `pbuf_t`）是本文件要取代的废案；迁移完成前两者共存，
 *     迁移的最后一步是删掉那个 POD。
 *   · 本文件**不实现**任何东西：jump 0.1 只定接口，实现在 `src/block/`。
 *
 * ═══════════════════════════════════════════════════════════════════════════
 * 三类对象（借鉴 Linux block layer 的分层，按 SparrowOS 需要裁剪）
 * ═══════════════════════════════════════════════════════════════════════════
 *   gendisk        坐标系所有者 + 驱动入口（本文件唯一的纯虚类）
 *                  持有：容量权威值、limits、提交队列。
 *                  **分片只在这一层做**（唯一分片点）：把一个 bio 按
 *                  limits.max_hw_bytes 切成若干 piece。
 *                  对块层只暴露三个驱动原语（try_queue_one / try_reap /
 *                  wait_one）；「切片 / 泵 / 排干」都是本类的非虚方法，
 *                  驱动只看 piece，不看 bio。
 *
 *   block_device   某个 gendisk 坐标系里的一个窗口（值类型，非虚）
 *                  {disk, start_lba, nr_lbas, name}；整盘 = start_lba 0 的窗口。
 *                  窗口**不注册**进 gendisk（没有分区表/part_tbl）：
 *                  分区由外部（kshell 的 GPT 解析）读出来后，再向 gendisk
 *                  要一个窗口代理，由调用方持有、随调用方销毁。
 *                  它没有队列、没有容量权威值——那些在 gendisk 上。
 *
 *   bio            一次逻辑 IO（值类型，非虚）
 *                  {block_device, op, lba, count, pbuf} + 切片后的 piece[]。
 *                  阻塞入口在 bio 上（submit / wait），但**完成记账在提交线程**，
 *                  中断完全不知道 bio 的存在。
 *
 * ═══════════════════════════════════════════════════════════════════════════
 * 有意与 Linux 不同的三处
 * ═══════════════════════════════════════════════════════════════════════════
 *   1. LBA 单位 = logical_block_size 字节（NVMe namespace 的 LBA），
 *      不是 Linux 恒定的 512B。窗口、分区、容量三者单位必须始终一致；
 *      照抄 Linux 数据结构（如 GPT 项）时要自己确认单位。
 *   2. bio 不是纯虚接口：多态只发生在「驱动族」上，bio 是数据
 *      （Linux 的 struct bio 同样是纯数据 + 一个 bi_end_io 函数指针）。
 *   3. 中断**完全不知道 bio**：它只「发布 CQE + 翻谓词 + 按 SQ 唤醒」。
 *      「这批命令还差几片」只有提交线程知道，记账也在那里。
 *      这样 IRQ 路径与改造前一字不差，锁序也不变。
 *
 * ═══════════════════════════════════════════════════════════════════════════
 * 提交 / 完成契约
 * ═══════════════════════════════════════════════════════════════════════════
 *   submit()   把该 bio 的所有 piece 投进驱动，**不等任何一片完成**。
 *              提交队列满会阻塞（背压），阻塞期间顺带 try_reap 已结案的片。
 *              返回 ok ⇒ 全部已投出；非 ok ⇒ 中途失败，**未投出的片一定没发**。
 *   wait()     投出尚未投的片 + 排干全部在飞的片。若尚未 submit()，
 *              本调用先 submit()（= 一次做完）。
 *   分片依据    limits.max_hw_bytes。驱动必须把「MDTS / PRP 或 SGL 容量 /
 *              单命令块数上限 / 边界」折叠成这一个数，块层不再认识这些细节。
 *              没有按 op 分层的上限（不抄 Linux 的 max_discard_sectors /
 *              max_write_zeroes_sectors）：多发几条命令即可，语义正确优先。
 *   批次正确性  **不假设 CQE 按 SQ 顺序完成**（NVMe 规范不保证）。
 *              wait_one() 只保证「至少一片结案」；正确性靠醒来后的全量
 *              try_reap + 重判。完成顺序只是优化，不是前提。
 *   队列身份    **bio 不持有任何队列句柄**（块层不认识 SQ / 提交队列）。
 *              每条 piece 的队列身份由驱动编码进 piece::cid（驱动私有句柄），
 *              try_reap / wait_one 自己解出来。因此同一 bio 的片可以散在不同
 *              队列上（线程跨核迁移就自然会发生），块层的记账不依赖队列身份。
 *   记账位置    piece 的 status 由**提交线程**在 try_reap 里收；中断不碰。
 *
 * ═══════════════════════════════════════════════════════════════════════════
 * 失败语义
 * ═══════════════════════════════════════════════════════════════════════════
 *   · 返回值是整个 IO 的聚合结果，**首错保留**（第一片的错误）。
 *     不存在「部分成功」这种返回值。
 *   · 某片失败 → 停止投递后续片（fail-fast），已在飞的照常排干。
 *     于是失败时的精确范围 = 已投出的片（可能已生效）+ 未投出的片（一定没动）。
 *   · **失败 ≠ 数据未变**：设备可能已经写入了部分片，调用方必须按
 *     「未知状态」处理，不能假设「没写进去」。
 *   · count == 0：read / write / discard / write_zeroes 是合法空操作
 *     （0 片、0 条命令，返回 ok）；flush 仍投 1 片（无数据，但必须执行）。
 *   · compare 有意不入块层：NVMe Compare 属诊断/透传面，fs 不需要它。
 *   · 缓冲区校验（对齐 / 容量 / 有无）全部在 submit() 里做，构造函数不校验
 *     （构造函数无法返回错误，半构造状态由 submit 的单返回值兜住）。
 *
 * ═══════════════════════════════════════════════════════════════════════════
 * 生命周期（v0，严格）
 * ═══════════════════════════════════════════════════════════════════════════
 *   · 一个 bio = 一次 IO = 一个生命周期，**不复用、不可拷贝**（片数组指回自身）。
 *   · submit() 之后必须 wait() 才能析构；否则提交槽位不回收 → 后续 IO 卡死。
 *     ~bio() 只释放 piece 数组，**不代为排干**（内核纪律：显式释放，不依赖
 *     隐式阻塞，见 CONSTITUTION §3.4）。
 *   · 片数组的生命周期 = bio 的生命周期（投完不回收，方便 wait 之后读诊断）。
 *   · 未分片时 piece 内联在 bio 里（零分配）；一旦分片才堆分配。
 *   · 尚不支持 fire-and-forget：完成记账依赖提交线程活着跑完泵循环。
 *     将来要异步写回，需要另做「完成在中断/worker 记账」的路径。
 *   · 大请求（例如一次性 discard 整个分区）会需要 O(片数) 的堆：
 *     分配失败返回 no_resource（此时一片都没投），调用方按自己的窗口大小
 *     分次发——这是调用方的**策略**，不是设备正确性上限的泄露。
 *
 * ═══════════════════════════════════════════════════════════════════════════
 * 锁
 * ═══════════════════════════════════════════════════════════════════════════
 *   本层自己的代码**不加任何锁**。锁全在驱动三原语里：
 *     try_queue_one / try_reap → 驱动的提交锁（NVMe: sq_lock）
 *     wait_one                 → 驱动的等待队列锁（NVMe: sq.wait_queue.lock）
 *   两者不得嵌套（见 Docs/LockDiscipline.md 与 NVMe_interrupts.cpp 头注）。
 *   另外：piece 数组的分配发生在任何锁之外（禁止 IF=0 进堆）。
 */
#include <cstdint>
#include <cstddef>
#include "lib/Ktemplats.h"
#include "util/lock.h"

namespace kblk {

class gendisk;
class block_device;
class bio;

/// 驱动侧「无此句柄」的统一值（NVMe cid 是 16 位，取不到这么大）。
inline constexpr uint32_t CID_INVALID = 0xFFFFFFFFu;

// ══════════════════════════════════════════════════════════════════════════
// 单次返回值（F5 决策：先用平铺枚举，块设备实体多起来再评估收敛）
// ══════════════════════════════════════════════════════════════════════════
enum class status : uint8_t {
    ok = 0,
    bad_param,      ///< 契约非法：窗口未绑定、bio 不属于本窗口、缓冲对齐或
                    ///< 容量不足、重复 submit、bio 已析构在飞
    out_of_range,   ///< LBA 越出窗口；或窗口越出 gendisk 容量
    unsupported,    ///< 该操作本设备不支持
    no_resource,    ///< 主机侧资源不足（piece 数组分配失败 / 无可用提交队列）
    io_error,       ///< 设备返回非成功状态（piece::detail 存原生状态码）
    not_ready,      ///< gendisk 未就绪（limits 未填 / 容量为 0）
    rejected,       ///< 驱动拒绝该片（队列已死 / 该 op 不被支持）
};

/// kshell / 日志用。实现放 .cpp，避免头文件里的大 switch。
const char* status_name(status s);

// ══════════════════════════════════════════════════════════════════════════
enum class op : uint8_t {
    read,
    write,
    flush,          ///< 无数据命令（piece::count == 0）
    discard,
    write_zeroes,
};

// ══════════════════════════════════════════════════════════════════════════
/// 物理连续缓冲区。pbase 必须按 limits.dma_alignment 对齐（NVMe: MPS）。
/// 单段而非 bvec 数组（v0 决策：与 NVMe PRP 天然一致，不预留半成品字段）。
struct pbuf_t {
    uint64_t pbase = 0;  ///< 设备 DMA 直接可见的物理地址
    uint64_t size  = 0;  ///< 字节；必须 >= count * logical_block_size
};

// ══════════════════════════════════════════════════════════════════════════
/// 队列能力。由 gendisk 填充；块层只认这几个数，不认识任何驱动细节。
struct limits {
    /// 字节。**同时是本文件所有 LBA 的单位**（与 Linux 的 512B 恒定单位不同）。
    uint32_t logical_block_size = 0;
    /// 缓冲区起点的对齐要求（字节，2 的幂；NVMe = MPS）。0 = 不要求。
    uint32_t dma_alignment = 0;
    /// 单条命令的字节上限。驱动必须把「MDTS、PRP/SGL 容量、单命令块数上限、
    /// 边界」取小后折叠进这一个数。== 0 表示该设备不能做数据 IO。
    uint64_t max_hw_bytes = 0;
    /// 单条提交队列的在飞上限（NVMe: SQ 深度）。诊断/预估用，块层不依赖它
    /// 判满——判满由 try_queue_one 返回 issue_result::full 负责。
    uint32_t max_inflight = 0;
    bool flush_supported = false;
    bool discard_supported = false;
    bool write_zeroes_supported = false;
};

// ══════════════════════════════════════════════════════════════════════════
/// 一条设备命令的描述（bio 切片后的最小单位）。**驱动只看这个，不看 bio。**
///
/// 字段写入权限（分工必须清楚）：
///   驱动写：cid（投出时）、st + detail（结案时）、并负责回收自己的槽位
///   块层写：lba / count（切片时）、inflight（投出成功时置位、结案后清零）
///
/// piece 的数据缓冲区不单独存：第 i 片的数据段 =
///   (lba_i - bio::disk_lba()) * logical_block_size 起、长度 count_i * logical_block_size。
struct piece {
    uint64_t lba = 0;    ///< gendisk 坐标系（已由 block_device 加过 start_lba）
    uint32_t count = 0;  ///< 逻辑块数；flush 可为 0
    /// 驱动私有句柄，投出后回填。**队列身份也由驱动编码在这里**（NVMe 约定：
    /// 高 16 位 = qid、低 16 位 = SQ 槽号），块层不解释、只原样回传给 wait_one。
    uint32_t cid = CID_INVALID;
    uint16_t detail = 0;         ///< 设备原生完成状态（NVMe: 15-bit），诊断用
    status st = status::ok;      ///< 本片结果（首错保留到 bio::result）
    bool inflight = false;       ///< 已投出、尚未结案
};

// ══════════════════════════════════════════════════════════════════════════
/// bio 生命周期：一次 IO 只走一遍，不可回退、不可复用。
enum class bio_state : uint8_t {
    fresh,    ///< 尚未提交（可以被 block_device::submit 接受）
    issued,   ///< 已开始投递：**必须 wait() 才能析构**
    drained,  ///< 全部结案，可以安全销毁
};

/// try_queue_one 的返回。full 不是错误，是背压信号。
enum class issue_result : uint8_t {
    ok,        ///< 已投出（p.cid 有效，块层随即置 p.inflight）
    full,      ///< 提交队列满：本片未投，调用方应 wait_one 再重试
    rejected,  ///< 驱动拒绝（队列不可用 / 该 op 不支持）：整个 IO 到此为止
};

// ══════════════════════════════════════════════════════════════════════════
//  bio —— 一次逻辑 IO
// ══════════════════════════════════════════════════════════════════════════
class bio {
public:
    /// 数据类操作（read / write）：带缓冲区。
    bio(block_device& dev, op o, uint64_t lba, uint64_t count, pbuf_t buf);
    /// 无数据命令（flush / discard / write_zeroes）。
    bio(block_device& dev, op o, uint64_t lba, uint64_t count);
    /// 见「生命周期」：析构前必须 wait() 到底，否则提交槽位泄漏。
    ~bio();

    bio(const bio&) = delete;       // 片数组指回自身，拷贝即野指针
    bio& operator=(const bio&) = delete;

    /// 投出全部片，不等完成（可能因队列满而阻塞）。见文件头契约。
    status submit();
    /// 投出剩余片并排干；未 submit() 时本调用先 submit()。
    status wait();

    // ── 只读描述 ──────────────────────────────────────────────────────────
    block_device* dev() const { return dev_; }
    op operation() const { return op_; }
    /// 调用方坐标（窗口内 LBA）。
    uint64_t lba() const { return lba_; }
    /// gendisk 坐标（submit() 之后才有效，未提交时等于 lba_）。
    uint64_t disk_lba() const { return disk_lba_; }
    uint64_t count() const { return count_; }
    const pbuf_t& buffer() const { return buf_; }
    bio_state state() const { return state_; }
    /// 聚合结果：submit()/wait() 的返回值也会被记在这里（首错保留）。
    status result() const { return result_; }
    /// 切出来的片数。未提交为 0。
    uint32_t piece_count() const { return piece_count_; }
    /// 片数组：未提交 / 未分片时为 nullptr（未分片时内部用单片内联，不外露）。
    const piece* pieces() const { return pieces_; }

private:
    friend class block_device;
    friend class gendisk;

    block_device* dev_ = nullptr;
    op op_;
    uint64_t lba_ = 0;
    uint64_t disk_lba_ = 0;
    uint64_t count_ = 0;
    pbuf_t buf_{};
    uint32_t piece_count_ = 0;
    piece single_{};          ///< 单片内联：未分片时 pieces_ 指向它，零分配
    piece* pieces_ = nullptr; ///< 分片时指向堆数组（owns_pieces_ = true）
    bool owns_pieces_ = false;
    bio_state state_ = bio_state::fresh;
    status result_ = status::ok;
    bool stop_issue_ = false; ///< fail-fast：已遇错，不再投新的片
};

// ══════════════════════════════════════════════════════════════════════════
//  block_device —— 某个 gendisk 坐标系里的窗口
// ══════════════════════════════════════════════════════════════════════════
class block_device {
public:
    /// 未绑定态（disk() == nullptr）：只能被 gendisk::open_window 填充。
    block_device() = default;

    gendisk* disk() const { return disk_; }
    bool bound() const { return disk_ != nullptr; }
    /// 窗口起点（gendisk 坐标系）。整盘窗口恒为 0。
    uint64_t start_lba() const { return start_; }
    /// 窗口长度（gendisk 坐标系）。**不是盘的容量**。
    uint64_t nr_lbas() const { return nr_; }
    const char* name() const { return name_ ? name_ : "(unbound)"; }

    /// 整盘窗口（Linux `part0` 的等价物）：{this, 0, capacity}。未绑定时返回未绑定窗口。
    block_device whole() const;

    // ── 同步语法糖：内部构造 bio + submit + wait ─────────────────────────
    // 存在理由：kshell 的读写测试只想要一次调用。真接口是 bio，这里只是糖。
    status read(uint64_t lba, uint64_t count, pbuf_t buf);
    status write(uint64_t lba, uint64_t count, pbuf_t buf);
    status flush();
    status discard(uint64_t lba, uint64_t count);
    status write_zeroes(uint64_t lba, uint64_t count);

    // ── 完整入口（bio::submit / bio::wait 转发到这里）────────────────────
    /// 范围校验 + 缓冲校验 + 坐标平移（lba + start_lba），再交给 gendisk。
    /// 这里不投递、不加锁。
    status submit(bio& b);
    /// 转发给 gendisk 排干。
    status wait(bio& b);

private:
    friend class gendisk;
    block_device(gendisk& d, uint64_t start, uint64_t nr, const char* nm)
        : disk_(&d), start_(start), nr_(nr), name_(nm) {}

    gendisk* disk_ = nullptr;
    uint64_t start_ = 0;
    uint64_t nr_ = 0;
    const char* name_ = nullptr;  ///< 仅诊断：须指向生命周期覆盖窗口使用者的字面量
};

// ══════════════════════════════════════════════════════════════════════════
//  gendisk —— 坐标系所有者 + 驱动入口
// ══════════════════════════════════════════════════════════════════════════
/* ── D0-4（0.2.2.5 S2）：已导出块设备侵入链节点基类 ──
 * 节点嵌在 gendisk 基类（经本非多态基类承载），所有驱动派生类
 * （NVMe_gendisk / fake_gendisk …）自动携带；值初始化 `{}` 即 linked=false。
 * 单独放在标准布局基类里，Hooks 可用 offsetof(gendisk_link_base, disk_link)
 * 回投（避免对多态 gendisk 做 offsetof 的条件支持警告）。
 * 节点地址必须稳定，已入链对象禁止拷贝/搬移。VFS bdev 注册表在
 * bdev_register 成功时把整盘所属 gendisk 挂入导出链、bdev_unregister 时摘除
 * （本跳不碰 NVMe 生命周期；offline/shutdown 前摘链由 S4 接线）。 */
struct gendisk_link_base {
    Ktemplats::ListIntrusiveNode disk_link{};
};

/* ── gendisk 数据占用区间登记（R7.3）：零分配侵入红黑树 ──
 * 登记项嵌在调用方对象里（swap: swap 的 interval 元数据数组；未来 bdev 页缓存 /
 * RavenFS 挂载 claim 同理），节点地址稳定。树只按 start_lba 排序、只做重叠
 * 查询/查重：**不合并相邻区间**（不同 claim 的归属与生命周期不同）。
 * 坐标 = gendisk LBA（limits.logical_block_size 单位），区间半开
 * [start_lba, start_lba + nr_lbas)。锁 gendisk::window_lock 为叶锁。 */
enum class gendisk_window_kind : uint8_t {
    bdev_cache = 0,
    ravenfs    = 1,
    swap       = 2,
};

struct gendisk_window_reg {
    Ktemplats::RBIntrusiveNode node{};
    uint64_t start_lba = 0;
    uint64_t nr_lbas   = 0;
    gendisk_window_kind kind = gendisk_window_kind::swap;
    void* owner = nullptr;
};

struct gendisk_window_hooks {
    static Ktemplats::RBIntrusiveNode& node(gendisk_window_reg& r) { return r.node; }
    static gendisk_window_reg& owner(Ktemplats::RBIntrusiveNode& n) {
        return *reinterpret_cast<gendisk_window_reg*>(
            reinterpret_cast<char*>(&n) - offsetof(gendisk_window_reg, node));
    }
};

inline int gendisk_window_cmp(const gendisk_window_reg& a,
                              const gendisk_window_reg& b) {
    if (a.start_lba < b.start_lba) return -1;
    if (a.start_lba > b.start_lba) return 1;
    return 0;
}

using gendisk_window_tree_t =
    Ktemplats::RBTreeIntrusive<gendisk_window_reg, gendisk_window_hooks,
                               gendisk_window_cmp>;

class gendisk : public gendisk_link_base {
public:
    virtual ~gendisk() = default;

    // ── 描述 ──────────────────────────────────────────────────────────────
    virtual const char* name() const = 0;
    virtual const limits& get_limits() const = 0;
    /// 容量权威值（单位：logical_block_size 字节）。这是**契约值**不是测量值：
    /// 由驱动上报、可被 set_capacity 截断，不保证与物理介质一一对应。
    virtual uint64_t capacity_lbas() const = 0;

    // ── 窗口（F7：分区是外部造的代理，不注册进 gendisk）──────────────────
    /// 在本盘坐标系上开一个窗口，写进 out。
    /// 校验：nr_lbas > 0 且 start_lba + nr_lbas <= capacity_lbas()。
    /// 调用方负责 out 的生命周期；窗口之间**不允许嵌套**（v0 不做多层平移）。
    /// 非 const：窗口会记住本盘并在 submit 时回写队列，语义上不是只读操作。
    status open_window(block_device& out, uint64_t start_lba,
                       uint64_t nr_lbas, const char* name);
    /// 整盘窗口，等价 open_window(out, 0, capacity, name())。
    block_device whole();

    // ── 数据占用区间登记树（R7.3；锁 = window_lock，叶锁）───────────────
    /// 只查重叠，不插入。返回：0 无重叠；-EINVAL 参数非法；-EEXIST 完全同
    /// (start,nr) 已登记；-EBUSY 其它重叠。树不合并相邻区间。
    int window_check(uint64_t start_lba, uint64_t nr_lbas);
    /// 原子查重 + 插入；成功 0；重叠/非法返回负 errno（见 window_check）。
    /// 调用方持有 reg 存储（节点嵌在其中，生命周期 >= 在树期间）；失败不改树。
    int window_register(gendisk_window_reg& reg);
    /// 摘除已登记项（幂等失败返回负 errno：-EINVAL 非法/未在树）。
    int window_unregister(gendisk_window_reg& reg);
    bool window_overlaps(uint64_t start_lba, uint64_t nr_lbas);
    uint32_t window_count();

    // ── 入口（bio::submit / bio::wait 经 block_device 转发到这里）────────
    /// 分片（唯一分片点）+ 启动泵循环。分片失败时一片都没投。
    status submit(bio& b);
    /// 泵循环的排干模式。
    status wait(bio& b);

protected:
    // ── 驱动三原语（锁只出现在这里，本类其余代码不加锁）──────────────────
    //
    /// 投一片。驱动自行决定走哪条提交队列，并把它编码进 p.cid（连同槽号）。
    /// 槽位已满返回 full 且**不得**动 p。
    virtual issue_result try_queue_one(bio& b, piece& p) = 0;

    /// 非阻塞结案：已完成则回填 p.st / p.detail、回收驱动槽位、返回 true；
    /// 仍在飞返回 false。队列身份从 p.cid 解（由 try_queue_one 回填）。
    /// **不写 p.inflight**（那是块层的账），也**不碰中断路径**。
    virtual bool try_reap(bio& b, piece& p) = 0;

    /// 阻塞到 cid 结案（队列身份由驱动从 cid 解）。醒来后调用方**必须重判**：
    /// 唤醒是按 SQ 广播的，本片可能还没回来。返回只代表「至少有一片结案了」。
    virtual void wait_one(bio& b, uint32_t cid) = 0;

private:
    /// 按 limits 切片：算出 piece_count_ 并分配片数组（单片走内联，零分配）。
    /// 失败时保证 piece_count_ == 0、pieces_ == nullptr、一片都没投。
    status split(bio& b);
    /// 泵循环：投 → 收 → 判定 → 睡 → 重判。
    /// drain=false 只保证「全部投出」（submit 用）；drain=true 投完并排干（wait 用）。
    status pump(bio& b, bool drain);

    /* 数据占用区间登记（R7.3）。window_lock 为叶锁，只护树/节点/旋转；
     * 不调 kblk、不分配、不睡眠，不与其它锁嵌套。 */
    gendisk_window_tree_t windows_;
    spinlock_cpp_t        window_lock;
};

/* gendisk 导出链的 Hooks（offsetof 标准布局基类回投，零分配；链头在 VFS
 * bdev 注册表）。disk_link 在基类偏移 0，node 地址即基类子对象地址，
 * 再 static_cast 回派生 gendisk。 */
struct gendisk_export_hooks {
    static Ktemplats::ListIntrusiveNode& node(gendisk& d) { return d.disk_link; }
    static gendisk& owner(Ktemplats::ListIntrusiveNode& x) {
        gendisk_link_base* base = reinterpret_cast<gendisk_link_base*>(
            reinterpret_cast<char*>(&x) - offsetof(gendisk_link_base, disk_link));
        return static_cast<gendisk&>(*base);
    }
};
using exported_disk_list_t =
    Ktemplats::ListIntrusive<gendisk, gendisk_export_hooks>;

} // namespace kblk
