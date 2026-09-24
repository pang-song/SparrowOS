#pragma once
#include <arch/x86_64/core_hardwares/NVMe/base.h>
#include <block_device.h>
#include <lib/Ktemplats.h>
#include <arch/x86_64/PCIe/base.h>
#include <memory/AddresSpace.h>
#include <Scheduler/per_processor_scheduler.h>
#include <Scheduler/bq_system.h>
#include "arch/x86_64/core_hardwares/NVMe/PRPs.h"
#include <arch/x86_64/Interrupt_system/Interrupt.h>
struct NVMe_device_private {
    uint32_t controller_id;
    uint32_t nsid;
};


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
    NVMe::ctrl_state_t state;
    static KURD_t default_kurd();
    static KURD_t default_success();
    static KURD_t default_failure();
    static KURD_t default_fatal();

    uint32_t ADmin_queue_belonged_processor;
    uint8_t ADmin_queue_vec;
    static constexpr uint16_t DEFAULT_IO_SQ_ENTRY_COUNT = 256;
    static constexpr uint16_t DEFAULT_IO_CQ_ENTRY_COUNT = 1024;
    uint16_t IO_SQ_ENTRY_COUNT;
    uint16_t IO_CQ_ENTRY_COUNT;
    vm_interval bar_intervals[6];
    vaddr_t ecam;
    uint32_t mps_shift;            // CC.MPS 固化（second_stage_init 配置后缓存）
    uint32_t max_transfer_bytes;   // MDTS 折算单次传输上限（MDTS=0 → 2MB）

    struct head_regs_t {
        uint64_t cap;
        uint32_t vs;
        uint32_t interrupt_mask_set;
        uint32_t interrupt_mask_clear;
        uint32_t controller_configuration;
        uint32_t reserved0;
        uint32_t controller_status;
        uint32_t nvm_subsystem_reset;
        uint32_t admin_queue_attributes;
        uint64_t admin_submission_queue_base;
        uint64_t admin_completion_queue_base;
        uint32_t controller_memory_buffer_location;
        uint32_t controller_memory_buffer_size;
        uint32_t boot_partion_info;
        uint32_t boot_partion_read_select;
        uint64_t boot_partion_memory_buffer_location;
        uint64_t controller_memory_buffer_space_control;
        uint32_t controller_memory_buffer_status;
        uint32_t controller_memoty_buffer_elastic_buffer_size;
        uint32_t controller_memory_buffer_sustained_write_throughput;
        uint32_t NVM_subsystem_shutdown;
        uint32_t controller_ready_timeouts;
        uint32_t reserved1[869];
        uint32_t PMRCAP;
        uint32_t PMRCTL;
        uint32_t PMRSTS;
        uint32_t PMREBS;
        uint32_t PMRSWTP;
        uint32_t PMRMSCL;
        uint32_t PMRMSCU;
        uint32_t reserved2[121];
    } __attribute__((packed));
    static_assert(sizeof(head_regs_t) == 0x1000, "head_regs size mismatch");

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
    };

    struct alignas(64) cq_complex {
        uint16_t cqid;
        uint16_t num_of_entries;
        uint16_t cq_head_ptr;
        uint16_t head_idx;
        phyaddr_t cq_ring;   // CQ 物理基址（FPA 分配）；访问经 PHYACC_VA 主窗口（0 = 未分配）
        // 计数器：仅中断路径（cq_interrupt_handler）单写者累加，诊断观测用，无需额外锁。
        uint64_t interrupt_count;     // 收到中断的次数
        uint64_t accumulated_count;   // 累计消费的完成条目数
        bool is_first_time;
        bool unprocessed_entry_expect;
        /*
         * 锁纪律：cq_wq_lock > sq_lock
         *
         * cq_wq_lock：只保护本 wait_queue 的 task* 链表头尾出入。
         *   持有者：仅中断路径（cq_interrupt_handler）。
         *   提交/清理路径不碰此锁。
         *
         * sq_lock：保护 sq_bitmap、tail_idx、block_tokens[]（等待谓词）与 complete_commands_bank[] 的更新一致性。
         *   持有者：提交路径（asynchronized_cmd_submit / cmd_submit_and_process）与清理路径（release_cmd）。
         *
         * 禁止逆向（先 sq_lock 再 cq_wq_lock）。
         */
        block_queue wait_queue;
        uint64_t block_queue_id;
    };

    uint16_t sq_count;
    sq_complex_t* sqs;
    uint16_t cq_count;
    cq_complex* cqs;
    head_regs_t* head_regs;
    uint32_t* doorbells;
    uint32_t doorbell_stride_u32;
    BlockDevice* NSs;
    uint32_t NS_count;

    void cq_dorbell_write(uint32_t qid, uint32_t value);
    void sq_dorbell_write(uint32_t qid, uint32_t value);
    MSIX_entry_t* msix_table;
    uint16_t max_msix_vectors;
    uint64_t* msix_pending_bits_array;
    uint32_t cq_dorbell_read(uint32_t qid);
    uint32_t sq_dorbell_read(uint32_t qid);
    static KURD_t Init(uint64_t flags);
    bool wait_for_ready(head_regs_t* regs, bool target, uint32_t timeout_500ms);
    KURD_t second_stage_init();
    KURD_t pre_init();
    KURD_t msix_vec_alloc(uint32_t processor_id, uint16_t msix_vec);
    KURD_t msix_vec_free(uint16_t msix_vec);
    void msix_enable(uint32_t x2apic_id, uint16_t msix_vec,uint8_t cpu_vec);
    static constexpr uint8_t AER_batch_size = 16;
    static constexpr uint16_t AER_base_cid = 0xf000;
    vm_interval admin_buffer;
    vm_interval hmb_buffer;
    Identity identity{};
    static uint64_t interrupt_handle(interrupt_token_t*token);
public:
    bool identity_verify(const Identity* t) const;

    static node* node_array;
    static uint32_t controllers_count;

    // 外部获取 namespace 列表
    BlockDevice* get_namespaces()       { return NSs; }
    uint32_t     get_ns_count()  const  { return NS_count; }
    NVMe::command_result_t cmd_submit_and_process(
        uint16_t qid,
        NVMe::command::submit_command_common cmd
    );
    NVMe_Controller(vaddr_t ecam);
    static KURD_t device_init(NVMe_Controller* dev);
    KURD_t offline(uint64_t flags);
    uint16_t asynchronized_cmd_submit(
        uint16_t qid,
        NVMe::command::submit_command_common cmd
    );//返回的是cid
    bool release_cmd(
        uint16_t qid,
        uint64_t cid
    );
    void cq_interrupt_handler(uint16_t qid);
    void ADMIN_CQ_interrupt_handler();
    void IO_CQ_interrupt_handler(uint32_t proc_id);

    static KURD_t read(BlockDevice* dev, pbuf_t buf,LBA_interval_t interval, uint64_t flags);
    static KURD_t write(BlockDevice* dev, pbuf_t buf,LBA_interval_t interval, uint64_t flags);
    static KURD_t flush(BlockDevice* dev, uint64_t flags);
    static KURD_t discard(BlockDevice* dev,LBA_interval_t interval,uint64_t flags);
    static KURD_t write_zero(BlockDevice* dev,LBA_interval_t interval,uint64_t flags);
    static KURD_t compare(BlockDevice* dev, pbuf_t buf,LBA_interval_t interval, uint64_t flags);

    // PRP 模板（形态 B：与 BlockDevice 基础接口解绑，NVMe 专属）
    //   上层预建多个模板 → prp_template_fill(segs) → cmd.DPTR1/2 = tpl.prp1/prp2 → 提交
    //   max_bytes=0 → 按 max_transfer_bytes（MDTS 折算）全量
    KURD_t prp_template_build(PRP_template* tpl, uint32_t max_bytes);
    // 静态析构：模板自持页信息，不依赖 controller 实例
    static KURD_t prp_template_destroy(PRP_template* tpl);
    // Identify wrappers
    NVMe::command_result_t identify_ctrl(phyaddr_t buf_pa);
    NVMe::command_result_t identify_ns(uint32_t nsid, phyaddr_t buf_pa);
    NVMe::command_result_t identify_ns_list(uint32_t nsid, phyaddr_t buf_pa);
    NVMe::command_result_t identify_ns_indep(uint32_t nsid, phyaddr_t buf_pa);
    NVMe::command_result_t identify_primary_ctrl_caps(uint16_t cntid, phyaddr_t buf_pa);

    // AER methods
    void aer_submit(uint16_t aer_index, KURD_t& kurd);
    void aer_handle_error(uint32_t info);
    void aer_handle_smart_health(uint32_t info);
    void aer_handle_notice(uint32_t info);
    void aer_handle_io_cmd_specific(uint32_t info);
    void aer_handle_one_shot(uint32_t info);

    // Get/Set Features
    NVMe::command_result_t get_features_cmd(
        uint8_t fid, uint8_t sel);
    NVMe::command_result_t set_features_cmd(
        uint8_t fid, uint32_t cdw11, phyaddr_t buf_pa);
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
    NVMe::command_result_t queue_mgmt_cmd(
        uint8_t opcode, uint16_t qid, uint16_t qsize,
        uint32_t cdw11, phyaddr_t prp1);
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

    // Poll thread
    void start_poll_thread(uint16_t qid, KURD_t& kurd);

};

extern void register_nvme_kshell_commands();

// ─── 并行初始化 / 并行关机（kthread_ymir / shutdown 调用）───
// 每个控制器一个内核线程，结果写入共享 u64 汇报画板；
// 主线程 ≤5s 轮询画板（每轮 50us），全部成功提前退出。
void nvme_parallel_init_all();
void nvme_parallel_offline_all();
