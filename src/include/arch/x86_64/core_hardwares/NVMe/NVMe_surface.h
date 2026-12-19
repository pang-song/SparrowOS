#pragma once
#include <stddef.h>
#include <arch/x86_64/core_hardwares/NVMe/base.h>
#include <cerrno>
#include <lib/Ktemplats.h>
#include <arch/x86_64/PCIe/base.h>
#include <memory/AddresSpace.h>
#include <Scheduler/per_processor_scheduler.h>
#include <Scheduler/task.h>          // task*（每 cid 等待位的元素）
#include "arch/x86_64/core_hardwares/NVMe/PRPs.h"
#include <arch/x86_64/Interrupt_system/Interrupt.h>

/*
 * 命令结果通道（command_result_discipline.md）：
 *
 * command_result_t 的位布局属于硬件契约（base.h）。result_type 区分三种结果：
 *   · command_executed     —— 命令已执行；status 为 15-bit NVMe 原生状态，
 *                             cmd_spcify 为完成 DW0 载荷；
 *   · timeout              —— 驱动侧等待/排空超时，errno 视作 -ETIMEDOUT；
 *   · not_success_errno    —— 命令未到达控制器（驱动侧拒绝/提交失败），
 *                             err_fields.err 携带负 errno。
 *
 * 本命名空间提供构造与归一化读取，调用方不再把任何复合错误码塞进 cmd_spcify。
 */
namespace NVMe {
    // 「本次未提交、没有 cid」的统一返回值。
    // cid 是 16 位、SQ 深度上限 1024（当前 DEFAULT_IO_SQ_ENTRY_COUNT = 64），
    // 0xFFFF 取不到，可安全作哨兵。
    inline constexpr uint16_t cid_invalid = 0xFFFFu;

    inline command_result_t make_not_success_errno(int err)
    {
        command_result_t r{};
        r.fields.result_type = command_result_types::not_success_errno;
        r.err_fields.err     = err < 0 ? err : -EIO;
        return r;
    }

    inline bool command_result_is_error(const command_result_t& r)
    {
        return r.fields.result_type != command_result_types::command_executed ||
               status::is_error(static_cast<uint16_t>(r.fields.status));
    }

    // 把失败结果归一化为负 errno；成功返回 0。
    inline int command_result_errno(const command_result_t& r)
    {
        if (r.fields.result_type == command_result_types::not_success_errno)
            return r.err_fields.err < 0 ? r.err_fields.err : -EIO;
        if (r.fields.result_type == command_result_types::timeout)
            return -ETIMEDOUT;
        if (r.fields.result_type != command_result_types::command_executed)
            return -EIO;
        if (status::is_error(static_cast<uint16_t>(r.fields.status)))
            return -EIO;
        return 0;
    }

    /*
     * 控制器生命周期的原子访问（契约见 ctrl_state_machine.mmd）。
     *
     * state 是「读者多、写者少」的控制面变量：提交路径每笔命令读一次，
     * 生命周期线程只在迁移时写。用 acquire/release 就够了——它保护的不是
     * 数据区，而是「看到 READY 之后才能看到 READY 之前初始化的 sqs/cqs」。
     *
     * 迁移一律用 CAS：同一控制器只允许一个拆除者，且非法的并发迁移
     * （READY→OFFLINING 与 READY→SHUTTING_DOWN 同时发生）只能有一个成功。
     */
    inline ctrl_state_t load_ctrl_state(const ctrl_state_t* p)
    {
        return static_cast<ctrl_state_t>(
            __atomic_load_n(reinterpret_cast<const uint8_t*>(p), __ATOMIC_ACQUIRE));
    }
    inline void store_ctrl_state(ctrl_state_t* p, ctrl_state_t v)
    {
        __atomic_store_n(reinterpret_cast<uint8_t*>(p), static_cast<uint8_t>(v),
                         __ATOMIC_RELEASE);
    }
    inline bool cas_ctrl_state(ctrl_state_t* p, ctrl_state_t expected, ctrl_state_t desired)
    {
        uint8_t e = static_cast<uint8_t>(expected);
        return __atomic_compare_exchange_n(
            reinterpret_cast<uint8_t*>(p), &e, static_cast<uint8_t>(desired),
            false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }
}

struct NVMe_device_private {
    uint32_t controller_id;
    uint32_t nsid;
};

namespace kblk { class gendisk; }   // block_device.hpp：只看指针，不拉整层依赖
class NVMe_gendisk;                  // 每 namespace 一个驱动面（nvme_gendisk.h）

class NVMe_Controller {
public:
    struct Identity {
        uint16_t vid;
        uint16_t did;
        uint16_t ssvid;
        uint8_t  serial[20];
        uint8_t  model[40];
        uint16_t cntlid;
    };

    struct node {
        uint16_t pcie_seg;
        uint8_t pcie_bus;
        uint8_t pcie_dev : 5;
        uint8_t pcie_func : 3;
        vaddr_t ecam_va;
        NVMe_Controller* controller;
    };

private:
    // 驱动原语实现需要直接摸 sqs[]（prp_of_slot / block_tokens /
    // complete_commands_bank / waiters），故对 gendisk 开放内部视图。
    friend class NVMe_gendisk;

    NVMe::ctrl_state_t state;
    uint32_t ADmin_queue_belonged_processor;
    uint8_t ADmin_queue_vec;
    // I/O 队列深度上限（控制器 MQES 更小则按 MQES 收缩，见 NVMe_init_and_shutdown）。
    // 深度每格占 block_tokens(8B) + complete_commands_bank(16B) + waiters(8B)，
    // 三条定长数组都按 SQ 深度内嵌在 sq_complex_t 里。64 对当前内核（无块设备
    // 消费者）足够；调大之前先想清楚 sqs[] 的分配页数与 scan 成本。
    static constexpr uint16_t DEFAULT_IO_SQ_ENTRY_COUNT = 64;
    // CQ 深度上限：规范要求 CQ 不小于映射到它的最大 SQ（64），256 留 4× 余量；
    // CQ 环 16 B/项，不参与 sq_complex_t 内嵌。
    static constexpr uint16_t DEFAULT_IO_CQ_ENTRY_COUNT = 256;
    uint16_t IO_SQ_ENTRY_COUNT;
    uint16_t IO_CQ_ENTRY_COUNT;
    vm_interval bar_intervals[6];
    vaddr_t ecam;
    // 设备自身的 BDF：只用于给 kernel_vm_desc 生成可读区间名。
    uint16_t pcie_seg;
    uint8_t  pcie_bus;
    uint8_t  pcie_dev;
    uint8_t  pcie_func;
    uint32_t mps_shift;            // CC.MPS 固化（second_stage_init 配置后缓存）
    uint32_t max_transfer_bytes;   // MDTS 折算单次传输上限（MDTS=0 → 2MB）
    uint32_t shutdown_timeout_us;  // max(Identify.RTD3E, 1s)，shutdown 等 SHST 的预算

    // 寄存器界面是纯二进制契约，唯一权威定义在 NVMe/base.h 的 NVMe::head_regs_t。
    // 此处只做类作用域别名：类内成员函数/友元继续写 head_regs_t，不重复定义布局，
    // 也不会出现“控制器私有视图”与硬件规范漂移的可能。
    using head_regs_t = NVMe::head_regs_t;

    struct alignas(64) sq_complex_t {
        uint16_t sqid;
        uint16_t num_of_entries;
        uint16_t belonged_cqid;
        uint64_t accumulated_submit_cmds_count;
        uint64_t accumulated_processed_cmds_count;
        phyaddr_t sq_ring;   // SQ 物理基址；访问经 PHYACC_VA 主窗口（0 = 未分配）
        alignas(64) spinlock_cpp_t sq_lock;   // 保护 sq_bitmap、tail_idx、complete_commands_bank 的更新一致性
        uint16_t tail_idx;        // 在 sq_lock 下读写
        bitmap_base flying_slots;
        uint64_t flying_slots_raw_map[4];
        alignas(64) uint64_t block_tokens[DEFAULT_IO_SQ_ENTRY_COUNT];
        alignas(64) NVMe::command::complete_command_common complete_commands_bank[DEFAULT_IO_SQ_ENTRY_COUNT];//不复用，为了维护性直接新增内存即可。
        /*
         * 每 cid 一个等待位（第 4 跳：阻塞单位从 SQ 下沉到 SQ entry）。
         *
         * 语义是 futex 单槽而不是链表：waiters[cid] 非空 ⇔ 有一个任务正阻塞在
         * 「block_tokens[cid] 仍是哨兵」上。等一槽只有一个人，多出来的等待者
         * 是记账错误（block_if_equal_slot 会在 trap 内 panic）。
         *
         * 为什么从「每 SQ 一条等待队列」再下放到「每 cid 一个槽」：一条 SQ
         * 上多笔命令在飞时，任一完成都会把同 SQ 的全部等待者弹醒，再靠
         * block_tokens 重判把不相干的人送回去睡——唤醒语义是「广播 + 重判」，
         * 而设备侧本来就是逐 CQE 完成的。改成单槽后，完成哪条就只醒等那条的人，
         * 伪唤醒归零，等待路径也不再需要链表节点分配。
         *
         * 代价与锁：每槽 8 字节（一条 SQ 多 8B × 深度），不新增锁实体——
         * 等待侧写槽、中断侧取槽都发生在 sq_lock 内（中断翻谓词本来就在
         * sq_lock 里，见 NVMe_interrupts.cpp 段 1）。唤醒动作仍在出锁后做。
         */
        alignas(64) task* waiters[DEFAULT_IO_SQ_ENTRY_COUNT];
    };

    struct alignas(64) cq_complex {
        uint16_t cqid;
        uint16_t num_of_entries;
        uint16_t cq_head_ptr;
        uint16_t head_idx;
        phyaddr_t cq_ring;   // CQ 物理基址（FPA 分配）；访问经 PHYACC_VA 主窗口（0 = 未分配）
        // 计数器：仅中断路径（cq_interrupt_handler）单写者累加，诊断观测用。
        uint64_t interrupt_count;     // 收到中断的次数
        uint64_t accumulated_count;   // 累计消费的完成条目数
        bool is_first_time;
        bool unprocessed_entry_expect;
        /*
         * 锁纪律：cq_lock > sq_lock（仅 IRQ 路径嵌套；没有第三把等待队列锁）
         *
         * cq_lock：只保护本结构里的环状态（head_idx / unprocessed_entry_expect /
         *   is_first_time / 两个计数器）与 doorbell 推进。持有者：仅中断路径
         *   （cq_interrupt_handler）。提交/清理路径完全不碰 CQ 状态，只碰 sq_lock。
         *
         * 与第 3 跳（队列在 SQ）的区别：CQ 环状态曾经搭 wait_queue.qlock 的车
         * （因为 pop_all 要持同一把锁）；队列改成每 cid 单槽后，CQ 从来没有
         * 「自己的等待队列」，cq_lock 只护环状态。等待位的锁是 sq_lock，
         * 与 cq_lock 仍只在 IRQ 路径形成 cq_lock > sq_lock 的嵌套。
         *
         * 禁止逆向（先 sq_lock 再 cq_lock）。
         */
        alignas(64) spinlock_cpp_t cq_lock;
    };

    /*
     * 文件系统挂载钉住计数（防呆账本，原子读写）。
     *
     * 为什么放在控制器上：挂载者（rfs_trimmed）拿的是本控制器的 namespace
     * gendisk；一旦 offline/shutdown 拆掉队列与 BAR，挂着的 FS 立刻悬垂。
     * 因此「有挂载 → 禁止拆」这条判断必须住在控制器里，而不是住在 kshell
     * 命令层（否则内核内部任何 offline 路径都绕得过去）。
     *
     * 语义：
     *   · 只在 state == READY 时允许加计数（try_pin_fs 内部复查状态，见实现）；
     *   · offline/shutdown 在迁移 READY → * 之前检查，非 0 即拒绝并回滚；
     *   · 计数只表示「有挂载者」，不表示「谁」——归属由挂载者的卷表负责。
     */
    uint32_t fs_pin_count;
    uint16_t sq_count;
    sq_complex_t* sqs;
    // sqs[]/cqs[] 的**分配**长度。注意与 sq_count/cq_count 区分：
    //   · pre_init 按 logical_processor_count+1 / 初始 cq_count 分配；
    //   · io_queue_init 会把 sq_count/cq_count 收缩到控制器实际授予数。
    // FreePagesAllocator::free 必须按分配长度归还，否则授予数小于 CPU 数时
    // 会漏掉尾部若干页（offline → online 每轮泄漏一次）。
    uint16_t sqs_alloc_count;
    uint16_t cqs_alloc_count;
    uint16_t cq_count;
    cq_complex* cqs;
    head_regs_t* head_regs;             // 字段已 volatile（见 base.h），指针无需再加
    volatile uint32_t* doorbells;       // MMIO：doorbell 写不可被合并/删除
    uint32_t doorbell_stride_u32;
    uint32_t NS_count;
    // 每 namespace 一个 kblk::gendisk（块层唯一入口）。
    NVMe_gendisk* gendisks;
    // 每 (qid, slot) 一个 PRP 根记录（kblk::gendisk 用）。
    // 独立分配、按 qid * DEFAULT_IO_SQ_ENTRY_COUNT + slot 索引，
    // **不放进 sq_complex_t**：那会让每 SQ 多 8 KiB，把 sqs 数组推大。
    prp_root_t* prp_table;

    void cq_dorbell_write(uint32_t qid, uint32_t value);
    void sq_dorbell_write(uint32_t qid, uint32_t value);
    // 拆除前的 SQ 封口：逐 SQ 拿一次 sq_lock（见 ctrl_lifecycle_draft.md §3.3）
    void seal_submission();
    MSIX_entry_t* msix_table;
    uint16_t max_msix_vectors;
    uint64_t* msix_pending_bits_array;
    uint32_t cq_dorbell_read(uint32_t qid);
    uint32_t sq_dorbell_read(uint32_t qid);
    /*
     * 扫描 PCIe 并并行初始化全部 NVMe 控制器。
     * 返回：0 成功（无控制器或至少一台成功）；-ENOMEM node_array 分配失败；
     *       -EIO 所有控制器均初始化失败。
     * 失败副作用：控制器实例与 node_array 保留，已成功者保持 READY。
     */
    static int Init(uint64_t flags);
    bool wait_for_ready(head_regs_t* regs, bool target, uint32_t timeout_500ms);
    /*
     * 第二阶段初始化：配置 CC/Admin 队列/MSI-X/Identify/I-O 队列/命名空间。
     * 返回：0 成功并迁移到 READY；
     *       -EINVAL 控制器 CAP 不满足队列要求；
     *       -ETIMEDOUT CSTS.RDY 等待超时；
     *       -ENOMEM 队列/页分配失败（透传 FPA）；
     *       -EIO Admin 命令失败或协议异常；
     *       -ENODEV 未找到活跃 namespace；
     *       其余为 FPA/map/msix 透传的负 errno。
     * 失败副作用：已分配资源未在本函数回收，由调用方回滚状态为 UNINIT。
     */
    int second_stage_init();
    /*
     * 预初始化：分配 sqs/cqs/prp_table、映射 BAR、配置 MSI-X 表、建 admin_buffer。
     * 返回：0 成功；-EINVAL 状态不是 ENABLING；-ENOMEM 分配失败；
     *       其余为 Kspace_pinterval_alloc_and_map 透传的负 errno。
     * 失败副作用：已分配的部分资源不回收（调用方状态回滚，资源在 offline 收口）。
     */
    int pre_init();
    /*
     * 为 (processor_id, msix_vec) 分配向量并编程 MSI-X 表项。
     * 返回：0 成功；-EINVAL 参数越界；-ENODEV 目标 CPU 不存在；
     *       负 errno 透传自 out_interrupt_vec_alloc（如 -ENOSPC）。
     * 失败副作用：无（失败时已释放临时向量）。
     */
    int msix_vec_alloc(uint32_t processor_id, uint16_t msix_vec);
    /*
     * 释放 msix_vec 对应向量并 mask 表项。
     * 返回：0 成功；-ENODEV 无对应处理器；负 errno 透传自 out_interrupt_vec_free。
     * 失败副作用：失败时保持表项原状。
     */
    int msix_vec_free(uint16_t msix_vec);
    void msix_enable(uint32_t x2apic_id, uint16_t msix_vec,uint8_t cpu_vec);
    static constexpr uint8_t AER_batch_size = 16;
    static constexpr uint16_t AER_base_cid = 0xf000;
    vm_interval admin_buffer;
    vm_interval hmb_buffer;
    Identity identity{};
    static uint64_t interrupt_handle(interrupt_token_t*token);
    // PRP 模板（形态 B：与 BlockDevice 基础接口解绑，NVMe 专属）
    //   上层预建多个模板 → prp_template_fill(segs) → cmd.DPTR1/2 = tpl.prp1/prp2 → 提交
    //   max_bytes=0 → 按 max_transfer_bytes（MDTS 折算）全量
    /*
     * 预建 PRP 模板（分配 List 页）。
     * 返回：0 成功；-EINVAL tpl 为空；-ENOMEM List 页分配失败（透传 FPA 负 errno）。
     * 失败副作用：无（tpl 保持调用前内容）。
     */
    int prp_template_build(PRP_template* tpl, uint32_t max_bytes);
    /*
     * 静态析构：模板自持页信息，不依赖 controller 实例。
     * 返回：0 成功；-EINVAL tpl 为空。失败副作用：无。
     */
    static int prp_template_destroy(PRP_template* tpl);
    // Identify：不再有 NVMe_Controller 包装层。调用方直接写
    //   cmd_submit_and_process(0, NVMe::cmd::identify(nsid, cns, cntid, pa))
    // （命令构造的词汇与实现统一住在 cmd_build.h，见该文件头部。）

    // AER methods
    void aer_submit(uint16_t aer_index);
    void aer_handle_error(uint32_t info);
    void aer_handle_smart_health(uint32_t info);
    void aer_handle_notice(uint32_t info);
    void aer_handle_io_cmd_specific(uint32_t info);
    void aer_handle_one_shot(uint32_t info);

    // Get/Set Features 便捷包装（保留：它们装配 features 的 CDW11 语义，
    // 不是单纯转发；底层一律走 NVMe::cmd::get_features / set_features）
    NVMe::command_result_t get_features_num_queues();
    NVMe::command_result_t set_features_num_queues(uint16_t nsqr, uint16_t ncqr);
    NVMe::command_result_t get_features_int_coalescing();
    NVMe::command_result_t set_features_int_coalescing(uint8_t thr, uint8_t time);
    NVMe::command_result_t get_features_int_vector_config();
    NVMe::command_result_t set_features_int_vector_config(uint16_t iv);
    NVMe::command_result_t get_features_async_event_config();
    NVMe::command_result_t set_features_async_event_config(uint8_t sm, uint8_t err, uint8_t ns,
                                                            uint8_t fw, uint8_t tel);
    NVMe::command_result_t get_features_hctm();
    NVMe::command_result_t set_features_hctm(uint16_t tmt2, uint16_t tmt1);

    // IO Queue management
    NVMe::command_result_t create_io_cq(uint16_t qid, uint16_t qsize, bool ien);
    NVMe::command_result_t create_io_sq(uint16_t qid, uint16_t qsize, uint16_t cqid,
                                         uint8_t qprio);
    NVMe::command_result_t delete_io_sq(uint16_t qid);
    NVMe::command_result_t delete_io_cq(uint16_t qid);

    // HMB 分配（second_stage_init 调用）
    // 从 Identify Controller HMPRE 读取推荐大小，启用到主控
    NVMe::command_result_t hmb_alloc();
    // HMB 释放（offline 调用）
    NVMe::command_result_t hmb_free();

    // I/O 队列释放（offline 调用）：先删所有 SQ，再删所有 CQ
    NVMe::command_result_t io_queue_free();

    // I/O 队列批量初始化
    // iosq_count = 要创建的 I/O SQ 数量（包含全部 SQID）
    // iocq_count = 要创建的 I/O CQ 数量（包含全部 CQID）
    // iocq_count <= iosq_count <= cap.mqes
    // CQID [1, iocq_count], 每个绑定到 CPU (qid-1), 使用 MSI-X vector qid
    // SQID [1, iosq_count], round-robin 匹配到 CQ
    NVMe::command_result_t io_queue_init(uint16_t iosq_count, uint16_t iocq_count);
    void cq_interrupt_handler(uint16_t qid);
public:
    bool identity_verify(const Identity* t) const;

    static node* node_array;
    static uint32_t controllers_count;

    /* ── D0-4：活动控制器侵入链节点（S4）──
     * 节点嵌在对象内，READY 后入全局 live_ctrls；offline/shutdown 销毁前摘链。
     * 表头锁为叶自旋锁 irq-save，只做 link/unlink/遍历快照，不持锁发 I/O /
     * 等待 / 分配 / 回调 bdev/VFS。 */
    Ktemplats::ListIntrusiveNode ctrl_link{};

    // namespace 数量（= gendisks 数组的稠密填充长度）
    uint32_t     get_ns_count()  const  { return NS_count; }
    // 新块层入口：ns_index 是 0-based **数组下标**（数组稠密，下标不等于
    // nsid-1；NSID 由 Identify 结果保存在 gendisk 内，名字里也带着）。
    // 定义放 nvme_gendisk.cpp（返回值需要 NVMe_gendisk 的完整继承关系）。
    kblk::gendisk* get_gendisk(uint32_t ns_index);
    NVMe::command_result_t cmd_submit_and_process(
        uint16_t qid,
        NVMe::command::submit_command_common cmd
    );
    /**
     * 当前 CPU 应使用的 I/O 提交队列号。
     *
     * 「一核一 SQ」的理想是 cpu_id + 1，但控制器授予的队列数可能少于 CPU 数
     * （客户端盘常见），或因创建失败留下空洞。队列管理在类内，提交路径
     * （gendisk 的 pick_qid）需要这个选择，故公开为只读查询。
     */
    uint16_t pick_submit_qid() const;
    NVMe_Controller(vaddr_t ecam, uint16_t pcie_seg, uint8_t pcie_bus,
                    uint8_t pcie_dev, uint8_t pcie_func);
    /* D0-4（0.2.2.5 S4）：已入 live_ctrls 链的对象地址必须稳定（链节点内嵌），
     * 禁止拷贝/搬移；节点值初始化 `{}` 即 linked=false。 */
    NVMe_Controller(const NVMe_Controller&) = delete;
    NVMe_Controller& operator=(const NVMe_Controller&) = delete;
    NVMe_Controller(NVMe_Controller&&) = delete;
    NVMe_Controller& operator=(NVMe_Controller&&) = delete;
    /*
     * 生命周期 device_init：UNINIT → ENABLING → READY（见 ctrl_state_machine.mmd）。
     * 返回：
     *   0        成功进入 READY（若已 READY 则幂等成功）
     *   -EINVAL  dev 为空或状态非法
     *   -EBUSY   另一路迁移正在进行（ENABLING/OFFLINING/SHUTTING_DOWN），retryable
     *   -EPERM   处于 SHUTDOWN 终态 latch（kernel.elf 不允许复活）
     *   -EIO     FAULT 状态或底层初始化协议失败
     *   -ENOMEM / -ETIMEDOUT 等透传自 pre_init/second_stage_init
     * 失败副作用：状态回滚为 UNINIT；已分配资源保留（由后续 offline 收口）。
     */
    static int device_init(NVMe_Controller* dev);
    /*
     * 生命周期迁移见 Docs/Drivers/NVMe/ctrl_state_machine.mmd：
     *   offline : READY → OFFLINING → UNINIT（不写 SHN；允许再次 device_init）
     *   shutdown: READY → SHUTTING_DOWN → SHUTDOWN（写 SHN，保留主机资源）
     *
     * offline 返回：
     *   0        成功拆除到 UNINIT（UNINIT 时幂等成功）
     *   -EBUSY   FS 挂载 pin 计数非 0 或 bdev 仍被引用；可 umount 后重试
     *   -EIO     无法回滚的状态迁移或回收阶段部分失败
     *   -EINVAL  当前状态没有 offline 边（如 SHUTDOWN）
     *   负 errno 透传自资源回收（FPA free / unmap / msix_vec_free）
     * 失败副作用：-EBUSY 在拆除前拒绝，无副作用；回收阶段失败仍继续归还其余
     *             资源并把首个错误返回。
     *
     * shutdown 返回：
     *   0        已进入 SHUTDOWN（UNINIT/SHUTDOWN 幂等成功）
     *   -EBUSY   FS 挂载 pin 非 0 / bdev 仍被引用 / 另一路迁移进行中；retryable
     *   -EINVAL  当前状态不支持 shutdown（如 FAULT）
     *   -EIO     控制器致命错误（CSTS.CFS）或 bdev 注销失败
     *   -ETIMEDOUT 等待 SHST=10b && ST=0 超时
     * 失败副作用：-EBUSY 在拆除前拒绝，状态回滚 READY、无副作用；
     *             SHST 超时/CFS 时设备侧队列已删但宿主资源保留。
     */
    int offline(uint64_t flags);
    int shutdown(uint64_t flags);
    // 生命周期状态（原子读，提交路径/块层用它做闸门与悬垂保护）
    NVMe::ctrl_state_t get_state() const { return NVMe::load_ctrl_state(&state); }

    /*
     * FS 挂载钉住（见 fs_pin_count 字段注释）。
     *
     * try_pin_fs : 成功 = 调用者现在有权把本控制器的 gendisk 当块设备长期持有；
     *              失败 = 控制器不在 READY（或刚发生迁移），调用者不得持有。
     * unpin_fs   : 与 try_pin_fs 严格配对；下溢是调用方 bug，只报错不改账。
     * get_fs_pin_count : 只读诊断值（`nvme list` 与离线判定共用同一口径）。
     *
     * 配对的时机由挂载者决定：mount 成功路径 pin、umount 全流程结束 unpin；
     * 拆解路径（offline/shutdown）只在计数归零时才允许推进。
     */
    bool     try_pin_fs();
    void     unpin_fs();
    uint32_t get_fs_pin_count() const;
    // shutdown 等 SHST 的单控制器预算（并行关机汇总画板用）
    uint32_t get_shutdown_timeout_us() const { return shutdown_timeout_us; }

    // ── 诊断只读视图（kshell nvme list/regs 用；2026-11-07 设计方批准）──
    // 只暴露“读”能力：不提供任何写寄存器/改状态的入口。
    const Identity&          get_identity() const     { return identity; }
    const NVMe::head_regs_t* get_head_regs() const    { return head_regs; }
    uint16_t                 get_sq_count() const     { return sq_count; }
    uint16_t                 get_cq_count() const     { return cq_count; }

    /**
     * 累计 I/O 计数快照（诊断只读）：Σ 各 SQ 的 submit/processed + Σ 各 CQ 的
     * 中断次数。用于 `rfs_trimmed dump stats` 在转储前后对账——
     * 「提交数 == 处理数」而中断数长期不动 = 完成靠伪唤醒/轮询在兜底；
     * 两条都不动 = 队列卡死。只做 relaxed 读，不加锁，不承诺与某一毫秒共振。
     */
    struct io_counters_t {
        uint64_t submit;
        uint64_t processed;
        uint64_t irq;
    };
    io_counters_t get_io_counters() const;
    /// BAR[idx] 的映射区间；idx>=6 或未映射时返回全零（vpn==0）。
    vm_interval              get_bar_interval(uint32_t idx) const {
        if (idx >= 6) { vm_interval none{}; return none; }
        return bar_intervals[idx];
    }
    // 提交一条命令：有空槽则落 SQE + 敲 SQ doorbell 并回填 cid，返回 true。
    // 队列满（tail 槽仍被占）**不改任何状态**直接返回 false —— 背压交给调用方。
    // 槽位语义：flying_slots[cid] 由提交路径置位、由 release_cmd 清除，
    // 因此「有空槽」= !flying_slots[tail_idx]（不能只看 block_tokens[cid]：
    // 谓词在中断里就翻了，而 CQE 结果要等 release_cmd 前才被拷走）。
    bool try_cmd_submit(
        uint16_t qid,
        NVMe::command::submit_command_common cmd,
        uint16_t& cid_out
    );
    // 同步/旧路径用的薄包装：满队列时返回 NVMe::cid_invalid。
    uint16_t asynchronized_cmd_submit(
        uint16_t qid,
        NVMe::command::submit_command_common cmd
    );//返回的是cid；NVMe::cid_invalid 表示队列满、未提交
    bool release_cmd(
        uint16_t qid,
        uint64_t cid
    );
};

/* ── D0-4：全局活动控制器侵入链（节点在 NVMe_Controller::ctrl_link）── */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
struct CtrlListHooks {
    static Ktemplats::ListIntrusiveNode& node(NVMe_Controller& c) {
        return c.ctrl_link;
    }
    static NVMe_Controller& owner(Ktemplats::ListIntrusiveNode& x) {
        return *reinterpret_cast<NVMe_Controller*>(
            reinterpret_cast<char*>(&x) - offsetof(NVMe_Controller, ctrl_link));
    }
};
#pragma GCC diagnostic pop
using CtrlList = Ktemplats::ListIntrusive<NVMe_Controller, CtrlListHooks>;
extern CtrlList live_ctrls;

void nvme_live_ctrl_link(NVMe_Controller* c);
void nvme_live_ctrl_unlink(NVMe_Controller* c);
uint32_t nvme_live_ctrl_count();
/* 锁内只复制最多 cap 个借用指针；调用方按静态生命周期/单线程登记口径使用。 */
uint32_t nvme_live_ctrl_snapshot(NVMe_Controller** out, uint32_t cap);

// ─── 并行初始化 / 并行关机（kthread_ymir / shutdown 调用）───
// 每个控制器一个内核线程，结果写入共享 u64 汇报画板；
// 主线程 ≤5s 轮询画板（每轮 50us），全部成功提前退出。
void nvme_parallel_init_all();
void nvme_parallel_shutdown_all();
