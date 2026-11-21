#pragma once
#include <stdint.h>
#include <stddef.h>
//#include <abi/os_error_definitions.h>

class NVMe_Controller;
namespace NVMe {
    constexpr uint64_t entry_block_token = ~0ull;

    /*
     * kernel.elf 控制器生命周期状态（见 Docs/Drivers/NVMe/ctrl_state_machine.mmd）。
     *
     *   UNINIT --device_init--> ENABLING --ok--> READY --offline--> OFFLINING --> UNINIT
     *                                   └--fail--> UNINIT     READY --shutdown--> SHUTTING_DOWN --> SHUTDOWN
     *
     * OFFLINING / SHUTTING_DOWN 是瞬态：同一控制器只允许一个拆除者（CAS 进入）。
     * SHUTDOWN 是 kernel.elf 内的终态 latch（只允许 shutdown 幂等自环），
     * 但硬件是否可复活由跨映像的 init.elf / panic.elf 各自按寄存器判断。
     * CTRL_FAULT 目前不在 kernel.elf 状态机里建模（无入度/出度），保留枚举值
     * 供 init.elf 的错误分支继续使用。
     */
    enum ctrl_state_t : uint8_t {
        CTRL_UNINIT,
        CTRL_ENABLING,
        CTRL_READY,
        CTRL_OFFLINING,
        CTRL_SHUTTING_DOWN,
        CTRL_SHUTDOWN,
        CTRL_FAULT,
    };
    /*
     * NVMe 控制器寄存器界面（BAR0，0x0000-0x0FFF）的二进制契约。
     *
     * 这是硬件 ABI，不属于任何一个驱动实现：子模块下所有 NVMe 驱动
     * （控制器 / namespace / 轮询 / AER …）必须共用这一份布局，
     * 不允许各自在类内部复制一份“私有寄存器视图”——那样只要有一份
     * 字段顺序或偏移偏离规范，就会以 MMIO 写错位的形式在运行时腐烂。
     *
     * 布局纪律：
     *   - packed：寄存器之间不允许编译器插入对齐空洞
     *   - 禁止添加/删除字段、禁止重排；保留区必须原样保留
     *   - static_assert 校验总长 0x1000（下方），偏移变化即编译期爆错
     *   - 每个寄存器字段都带 volatile：这些地址是 MMIO，读写有硬件副作用。
     *     不加 volatile 时 -O1 起编译器可做死存储消除 / 合并 / 重排；CC/AQA/
     *     ASQ/ACQ/INTMS 写序列被重排或吞掉，控制器就起不来
     *     （见 Docs/Debug/BUG_mmio_optimized_away_draft.md §3.2）。
     *     选「字段 volatile」而不是把指针声明成 volatile T*：布局/尺寸不变，
     *     且不影响现有签名（wait_for_ready(head_regs_t*)、get_head_regs()）。
     */
    struct head_regs_t {
        volatile uint64_t cap;
        volatile uint32_t vs;
        volatile uint32_t interrupt_mask_set;
        volatile uint32_t interrupt_mask_clear;
        volatile uint32_t controller_configuration;
        volatile uint32_t reserved0;
        volatile uint32_t controller_status;
        volatile uint32_t nvm_subsystem_reset;
        volatile uint32_t admin_queue_attributes;
        volatile uint64_t admin_submission_queue_base;
        volatile uint64_t admin_completion_queue_base;
        volatile uint32_t controller_memory_buffer_location;
        volatile uint32_t controller_memory_buffer_size;
        volatile uint32_t boot_partion_info;
        volatile uint32_t boot_partion_read_select;
        volatile uint64_t boot_partion_memory_buffer_location;
        volatile uint64_t controller_memory_buffer_space_control;
        volatile uint32_t controller_memory_buffer_status;
        volatile uint32_t controller_memoty_buffer_elastic_buffer_size;
        volatile uint32_t controller_memory_buffer_sustained_write_throughput;
        volatile uint32_t NVM_subsystem_shutdown;
        volatile uint32_t controller_ready_timeouts;
        volatile uint32_t reserved1[869];
        volatile uint32_t PMRCAP;
        volatile uint32_t PMRCTL;
        volatile uint32_t PMRSTS;
        volatile uint32_t PMREBS;
        volatile uint32_t PMRSWTP;
        volatile uint32_t PMRMSCL;
        volatile uint32_t PMRMSCU;
        volatile uint32_t reserved2[121];
    } __attribute__((packed));
    static_assert(sizeof(head_regs_t) == 0x1000, "NVMe head_regs must cover BAR0 0x0000-0x0FFF");
    static_assert(offsetof(head_regs_t, cap)                             == 0x000, "CAP offset");
    static_assert(offsetof(head_regs_t, vs)                              == 0x008, "VS offset");
    static_assert(offsetof(head_regs_t, interrupt_mask_set)              == 0x00C, "INTMS offset");
    static_assert(offsetof(head_regs_t, interrupt_mask_clear)            == 0x010, "INTMC offset");
    static_assert(offsetof(head_regs_t, controller_configuration)        == 0x014, "CC offset");
    static_assert(offsetof(head_regs_t, controller_status)               == 0x01C, "CSTS offset");
    static_assert(offsetof(head_regs_t, admin_queue_attributes)          == 0x024, "AQA offset");
    static_assert(offsetof(head_regs_t, admin_submission_queue_base)     == 0x028, "ASQ offset");
    static_assert(offsetof(head_regs_t, admin_completion_queue_base)     == 0x030, "ACQ offset");
    static_assert(offsetof(head_regs_t, controller_memory_buffer_location) == 0x038, "CMBLOC offset");
    static_assert(offsetof(head_regs_t, controller_memory_buffer_size)   == 0x03C, "CMBSZ offset");
    static_assert(offsetof(head_regs_t, NVM_subsystem_shutdown)          == 0x064, "NSSD offset");
    static_assert(offsetof(head_regs_t, PMRCAP)                          == 0xE00, "PMRCAP offset");
    union cap_reg_t {
        struct {
            uint64_t mqes : 16;
            uint64_t cqr : 1;
            uint64_t ams : 2;
            uint64_t reserved0 : 5;
            uint64_t to : 8;
            uint64_t DSTRD : 4;
            uint64_t nssrs : 1;
            uint64_t css : 8;
            uint64_t bps : 1;
            uint64_t cps : 2;
            uint64_t mps_min : 4;
            uint64_t mqs_max : 4;
            uint64_t PMRS : 1;
            uint64_t CMBS : 1;
            uint64_t NSSS : 1;
            uint64_t CRMS : 2;
            uint64_t NSSES : 1;
            uint64_t reserved1 : 2;
        } __attribute__((packed)) field;
        static_assert(sizeof(field) == 8, "not 8 bytes");
        uint64_t value;
    };

    union controler_ctrl_t {
        uint32_t value;
        struct {
            uint32_t EN : 1;
            uint32_t reserved0 : 3;
            uint32_t CSS : 3;
            uint32_t MPS : 4;
            uint32_t AMS : 3;
            uint32_t SHN : 2;
            uint32_t IOSQES : 4;
            uint32_t IOCQES : 4;
            uint32_t CRIME : 1;
            uint32_t reserved1 : 7;
        } __attribute__((packed)) field;
    };

    namespace command {
        union submit_command_common {
            struct {
                uint8_t opcode;
                uint8_t fuse : 2;
                uint8_t reserved0 : 4;
                uint8_t psdt : 2;
                uint16_t cid;
                uint32_t nsid;
                uint64_t qword1;
                uint64_t MPTR;
                uint64_t DPTR1;
                uint64_t DPTR2;
                uint64_t left[3];
            } __attribute__((packed)) fiedls;
            static_assert(sizeof(fiedls) == 64, "not 64 bytes");
            uint32_t dwords[16];
        };

        union complete_command_common {
            struct {
                uint64_t cmd_spcify;
                uint16_t sq_head_ptr;
                uint16_t sq_id;
                uint16_t cmd_id;
                uint16_t phase : 1;
                uint16_t status : 15;
            } __attribute__((packed)) fields;
            static_assert(sizeof(fields) == 16, "not 8 bytes");
            uint32_t dwords[4];
        };
        
        
    };
    namespace command_result_types{
        constexpr uint8_t command_executed=0;
        constexpr uint8_t timeout=1;
        constexpr uint8_t not_success_kurd=2;

    }
    union command_result_t {
        struct {
                uint64_t cmd_spcify;
                uint64_t result_type:4;
                uint64_t reserved:45;
                uint64_t status : 15;
            } __attribute__((packed)) fields;
            static_assert(sizeof(fields) == 16, "not 16 bytes");
        uint32_t dwords[4];
    };
    /*
     * 注：把 KURD 编码进 cmd_spcify 的便捷构造（原 make_not_success_kurd）
     * 已移出本文件 —— base.h 同时被 init/panic 的硬件契约复用，那里不存在
     * KURD 世界。二进制契约只描述 command_result_t 的位布局，
     * “not_success_kurd = 原始 KURD 编码”这一内核侧约定由
     * NVMe_surface.h 承载。
     */
    namespace status {
        constexpr uint16_t SUCCESSFUL_COMPLETION = 0x00;
        constexpr uint16_t INVALID_COMMAND_OPCODE = 0x01;
        constexpr uint16_t INVALID_FIELD_IN_COMMAND = 0x02;
        constexpr uint16_t COMMAND_ID_CONFLICT = 0x03;
        constexpr uint16_t DATA_TRANSFER_ERROR = 0x04;
        constexpr uint16_t COMMANDS_ABORTED_DUE_TO_POWER_LOSS_NOTIFICATION = 0x05;
        constexpr uint16_t INTERNAL_ERROR = 0x06;
        constexpr uint16_t COMMAND_ABORT_REQUESTED = 0x07;
        constexpr uint16_t COMMAND_ABORTED_DUE_TO_SQ_DELETION = 0x08;
        constexpr uint16_t COMMAND_ABORTED_DUE_TO_FAILED_FUSED_COMMAND = 0x09;
        constexpr uint16_t COMMAND_ABORTED_DUE_TO_MISSING_FUSED_COMMAND = 0x0A;
        constexpr uint16_t INVALID_NAMESPACE_OR_FORMAT = 0x0B;
        constexpr uint16_t COMMAND_SEQUENCE_ERROR = 0x0C;
        constexpr uint16_t INVALID_SGL_SEGMENT_DESCRIPTOR = 0x0D;
        constexpr uint16_t INVALID_NUMBER_OF_SGL_DESCRIPTORS = 0x0E;
        constexpr uint16_t DATA_SGL_LENGTH_INVALID = 0x0F;
        constexpr uint16_t METADATA_SGL_LENGTH_INVALID = 0x10;
        constexpr uint16_t SGL_DESCRIPTOR_TYPE_INVALID = 0x11;
        constexpr uint16_t INVALID_USE_OF_CONTROLLER_MEMORY_BUFFER = 0x12;
        constexpr uint16_t PRP_OFFSET_INVALID = 0x13;
        constexpr uint16_t ATOMIC_WRITE_UNIT_EXCEEDED = 0x14;
        constexpr uint16_t OPERATION_DENIED = 0x15;
        constexpr uint16_t SGL_OFFSET_INVALID = 0x16;
        constexpr uint16_t HOST_IDENTIFIER_INCONSISTENT_FORMAT = 0x18;
        constexpr uint16_t KEEP_ALIVE_TIMER_EXPIRED = 0x19;
        constexpr uint16_t KEEP_ALIVE_TIMEOUT_INVALID = 0x1A;
        constexpr uint16_t COMMAND_ABORTED_DUE_TO_PREEMPT_AND_ABORT = 0x1B;
        constexpr uint16_t SANITIZE_FAILED = 0x1C;
        constexpr uint16_t SANITIZE_IN_PROGRESS = 0x1D;
        constexpr uint16_t SGL_DATA_BLOCK_GRANULARITY_INVALID = 0x1E;
        constexpr uint16_t COMMAND_NOT_SUPPORTED_FOR_QUEUE_IN_CMB = 0x1F;
        constexpr uint16_t NAMESPACE_IS_WRITE_PROTECTED = 0x20;
        constexpr uint16_t COMMAND_INTERRUPTED = 0x21;
        constexpr uint16_t TRANSIENT_TRANSPORT_ERROR = 0x22;
        constexpr uint16_t COMMAND_PROHIBITED_BY_COMMAND_AND_FEATURE_LOCKDOWN = 0x23;
        constexpr uint16_t ADMIN_COMMAND_MEDIA_NOT_READY = 0x24;
        constexpr uint16_t INVALID_KEY_TAG = 0x25;
        constexpr uint16_t HOST_DISPERSED_NAMESPACE_SUPPORT_NOT_ENABLED = 0x26;
        constexpr uint16_t HOST_IDENTIFIER_NOT_INITIALIZED = 0x27;
        constexpr uint16_t INCORRECT_KEY = 0x28;
        constexpr uint16_t FDP_DISABLED = 0x29;
        constexpr uint16_t INVALID_PLACEMENT_HANDLE_LIST = 0x2A;
        constexpr uint16_t LBA_OUT_OF_RANGE = 0x80;
        constexpr uint16_t CAPACITY_EXCEEDED = 0x81;
        constexpr uint16_t NAMESPACE_NOT_READY = 0x82;
        constexpr uint16_t RESERVATION_CONFLICT = 0x83;
        constexpr uint16_t FORMAT_IN_PROGRESS = 0x84;
        constexpr uint16_t INVALID_VALUE_SIZE = 0x85;
        constexpr uint16_t INVALID_KEY_SIZE = 0x86;

        constexpr bool is_error(uint16_t status) {
            return status != SUCCESSFUL_COMPLETION;
        }
    }

    namespace command {
        namespace admin_opcode {
            constexpr uint8_t DELETE_IO_SUBMISSION_QUEUE   = 0x00;
            constexpr uint8_t CREATE_IO_SUBMISSION_QUEUE   = 0x01;
            constexpr uint8_t GET_LOG_PAGE                  = 0x02;
            constexpr uint8_t DELETE_IO_COMPLETION_QUEUE    = 0x04;
            constexpr uint8_t CREATE_IO_COMPLETION_QUEUE    = 0x05;
            constexpr uint8_t IDENTIFY                      = 0x06;
            constexpr uint8_t ABORT                         = 0x08;
            constexpr uint8_t SET_FEATURES                  = 0x09;
            constexpr uint8_t GET_FEATURES                  = 0x0A;
            constexpr uint8_t ASYNCHRONOUS_EVENT_REQUEST    = 0x0C;
            constexpr uint8_t NAMESPACE_MANAGEMENT          = 0x0D;
            constexpr uint8_t FIRMWARE_COMMIT               = 0x10;
            constexpr uint8_t FIRMWARE_IMAGE_DOWNLOAD       = 0x11;
            constexpr uint8_t DEVICE_SELF_TEST              = 0x14;
            constexpr uint8_t NAMESPACE_ATTACHMENT          = 0x15;
            constexpr uint8_t KEEP_ALIVE                    = 0x18;
            constexpr uint8_t DIRECTIVE_SEND                = 0x19;
            constexpr uint8_t DIRECTIVE_RECEIVE             = 0x1A;
            constexpr uint8_t VIRTUALIZATION_MANAGEMENT     = 0x1C;
            constexpr uint8_t NVME_MI_SEND                  = 0x1D;
            constexpr uint8_t NVME_MI_RECEIVE               = 0x1E;
            constexpr uint8_t CAPACITY_MANAGEMENT            = 0x20;
            constexpr uint8_t DISCOVERY_INFORMATION_MANAGEMENT = 0x21;
            constexpr uint8_t FABRIC_ZONING_RECEIVE          = 0x22;
            constexpr uint8_t LOCKDOWN                       = 0x24;
            constexpr uint8_t FABRIC_ZONING_LOOKUP           = 0x25;
            constexpr uint8_t CLEAR_EXPORTED_NVM_RESOURCE_CONFIG = 0x28;
            constexpr uint8_t FABRIC_ZONING_SEND             = 0x29;
            constexpr uint8_t CREATE_EXPORTED_NVM_SUBSYSTEM  = 0x2A;
            constexpr uint8_t MANAGE_EXPORTED_NVM_SUBSYSTEM  = 0x2D;
            constexpr uint8_t MANAGE_EXPORTED_NAMESPACE      = 0x31;
            constexpr uint8_t MANAGE_EXPORTED_PORT           = 0x35;
            constexpr uint8_t SEND_DISCOVERY_LOG_PAGE        = 0x39;
            constexpr uint8_t TRACK_SEND                     = 0x3D;
            constexpr uint8_t MIGRATION_SEND                 = 0x41;
            constexpr uint8_t MIGRATION_RECEIVE              = 0x42;
            constexpr uint8_t CONTROLLER_DATA_QUEUE          = 0x45;
            constexpr uint8_t DOORBELL_BUFFER_CONFIG         = 0x7C;
            constexpr uint8_t FABRICS_COMMANDS               = 0x7F;
            constexpr uint8_t FORMAT_NVM                     = 0x80;
            constexpr uint8_t SECURITY_SEND                  = 0x81;
            constexpr uint8_t SECURITY_RECEIVE               = 0x82;
            constexpr uint8_t SANITIZE                       = 0x84;
            constexpr uint8_t LOAD_PROGRAM                   = 0x85;
            constexpr uint8_t GET_LBA_STATUS                 = 0x86;
            constexpr uint8_t PROGRAM_ACTIVATION_MANAGEMENT  = 0x88;
            constexpr uint8_t MEMORY_RANGE_SET_MANAGEMENT    = 0x89;
            constexpr uint8_t VENDOR_SPECIFIC_BASE           = 0xC0;

            constexpr bool is_vendor_specific(uint8_t opcode) { return opcode >= VENDOR_SPECIFIC_BASE; }
        }

        namespace io_opcode {
            constexpr uint8_t FLUSH                    = 0x00;
            constexpr uint8_t WRITE                    = 0x01;
            constexpr uint8_t READ                     = 0x02;
            constexpr uint8_t WRITE_UNCORRECTABLE      = 0x04;
            constexpr uint8_t COMPARE                  = 0x05;
            constexpr uint8_t WRITE_ZEROES             = 0x08;
            constexpr uint8_t DATASET_MANAGEMENT       = 0x09;
            constexpr uint8_t VERIFY                   = 0x0C;
            constexpr uint8_t RESERVATION_REGISTER     = 0x0D;
            constexpr uint8_t RESERVATION_REPORT       = 0x0E;
            constexpr uint8_t RESERVATION_ACQUIRE      = 0x11;
            constexpr uint8_t RESERVATION_RELEASE      = 0x15;
            constexpr uint8_t IO_MANAGEMENT_RECEIVE    = 0x12;
            constexpr uint8_t CANCEL                   = 0x18;
            constexpr uint8_t COPY                     = 0x19;
            constexpr uint8_t FABRIC_COMMANDS          = 0x7F;
            constexpr uint8_t VENDOR_SPECIFIC_BASE     = 0x80;

            constexpr bool is_vendor_specific(uint8_t opcode) { return opcode >= VENDOR_SPECIFIC_BASE; }
            constexpr uint8_t get_transfer_direction(uint8_t opcode) { return opcode & 0x03; }
            constexpr uint8_t DIR_NO_DATA      = 0x00;
            constexpr uint8_t DIR_HOST_TO_CTRL = 0x01;
            constexpr uint8_t DIR_CTRL_TO_HOST = 0x02;
            constexpr uint8_t DIR_BIDIRECTIONAL = 0x03;
        }
    }
}

namespace DEVICES_locs {
    constexpr uint8_t NVMe = 0x1;

    namespace NVMe_events {
        constexpr uint8_t Init = 0;
        namespace init_results {
            namespace fail_reasons {
                constexpr uint16_t already_init = 0;
                constexpr uint16_t ctrl_disable_timeout = 1;
                constexpr uint16_t ctrl_enable_timeout = 2;
                constexpr uint16_t identify_ctrl_fail = 3;
            }
        }
        constexpr uint8_t submit_command = 1;
        namespace submit_command_results {
            namespace fail_results {
                constexpr uint16_t tail_increas_fail_dueto_unrelased_cmd = 1;
            }
        }
        constexpr uint8_t Read = 3;
        constexpr uint8_t Write = 4;
        constexpr uint8_t flush = 5;
        constexpr uint8_t discard = 6;
        constexpr uint8_t wz = 7;
        constexpr uint8_t cmp = 8;
        constexpr uint8_t pre_init = 9;
        namespace pre_init_results {
            namespace fail_reasons {
                constexpr uint16_t this_is_nullptr = 0;
                constexpr uint16_t dev_not_found = 1;
                constexpr uint16_t bar0_is_io = 2;
            }
        }
        constexpr uint8_t msix_vec_alloc = 10;
        namespace msix_vec_alloc_results {
            namespace fail_reasons {
                constexpr uint16_t param_out_of_range = 1;
            }
        }
        constexpr uint8_t msix_vec_dealloc = 11;
        namespace msix_vec_dealloc_results {
            namespace fail_reasons {
                constexpr uint16_t processor_not_found = 1;
            }
        }
        constexpr uint8_t set_features = 12;
        namespace set_features_results {
            namespace fail_reasons {
                constexpr uint16_t nvme_status_nonzero = 0;
            }
        }
        constexpr uint8_t io_queue_mgmt = 13;
        namespace io_queue_mgmt_results {
            namespace fail_reasons {
                constexpr uint16_t nvme_status_nonzero = 0;
            }
        }
        constexpr uint8_t PRP_template = 14;
        namespace PRP_template_results {
            namespace fail_reasons {
                constexpr uint16_t tpl_null = 1;
                constexpr uint16_t segs_invalid = 2;
                constexpr uint16_t seg_not_mps_aligned = 3;
                constexpr uint16_t bytes_exceed_seg_capacity = 4;
                constexpr uint16_t entries_exceed_capacity = 5;
                constexpr uint16_t alloc_fail = 6;
            }
        }
        constexpr uint8_t Shutdown = 15;
        namespace shutdown_results {
            namespace fail_reasons {
                constexpr uint16_t not_ready = 0;                  // 控制器不在 READY
                constexpr uint16_t busy = 1;                       // 另一个 offline/shutdown 正在进行
                constexpr uint16_t drain_timeout = 2;              // 排空 5s 硬上限超时
                constexpr uint16_t io_queue_delete_fail = 3;       // Delete I/O SQ/CQ 失败
                constexpr uint16_t shst_timeout = 4;               // 等 SHST=10b && ST=0 超时
                constexpr uint16_t controller_fatal = 5;           // CSTS.CFS=1
                constexpr uint16_t controller_disable_timeout = 6; // 强制下 EN=0 后 RDY 未落 0
                constexpr uint16_t fs_mounted = 7;                 // 有已挂载 FS 钉住控制器（防呆拒绝）
            }
        }
        constexpr uint8_t Offline = 0xff;
        namespace offline_results {
            namespace fail_reasons {
                constexpr uint16_t fs_mounted = 1;                 // 有已挂载 FS 钉住控制器（防呆拒绝）
            }
        }
    }
}

// AER event type constants
namespace aer_event_type {
    constexpr uint8_t ERROR_STATUS    = 0x01;
    constexpr uint8_t SMART_HEALTH    = 0x02;
    constexpr uint8_t NOTICE          = 0x07;
    constexpr uint8_t IO_CMD_SPECIFIC = 0x08;
    constexpr uint8_t ONE_SHOT        = 0x09;

    namespace error_info {
        // Error Information Log (Log Identifier 01h) entry types
        constexpr uint8_t WRITE_FAULT           = 0x00;
        constexpr uint8_t READ_FAULT            = 0x01;
        constexpr uint8_t UNRECOVERED_DATA_INTEGRITY_ERROR = 0x04;
        constexpr uint8_t PERSISTENT_MEDIA_REGION_WRITE_FAULT = 0x05;
        constexpr uint8_t PERSISTENT_MEDIA_REGION_READ_FAULT  = 0x06;
        constexpr uint8_t INVALID_DATA_SGL_SEGMENT            = 0x08;
        constexpr uint8_t MEMORY_SPACE_EXCEEDANCE            = 0x0E;
        constexpr uint8_t LBA_OUT_OF_RANGE                   = 0x0F;
        constexpr uint8_t NAMESPACE_IS_READ_ONLY             = 0x12;
        constexpr uint8_t INTERNAL_TARGET_ERROR              = 0xF0;
    }

    namespace smart_info {
        constexpr uint8_t TEMPERATURE_THRESHOLD    = 0x01;
        constexpr uint8_t SPARE_BELOW_THRESHOLD    = 0x02;
        constexpr uint8_t NVM_RELIABILITY_DEGRADED = 0x04;
        constexpr uint8_t MEDIA_READ_ONLY          = 0x08;
        constexpr uint8_t VOLATILE_MEMORY_BACKUP_DEVICE_FAILED = 0x10;
        constexpr uint8_t PMR_UNRELIABLE           = 0x20;
    }

    namespace notice_info {
        constexpr uint8_t FIRMWARE_ACTIVATION_STARTING     = 0x01;
        constexpr uint8_t NAMESPACE_ATTRIBUTE_CHANGED      = 0x02;
        constexpr uint8_t NVM_SUBSYSTEM_HARDWARE_CHANGED   = 0x03;
        constexpr uint8_t CHANGED_NAMESPACE_LIST           = 0x04;
        constexpr uint8_t TELEMETRY_LOG_CREATED            = 0x05;
        constexpr uint8_t ASYMMETRIC_NAMESPACE_ACCESS_CHANGED = 0x06;
        constexpr uint8_t PREDICTABLE_LATENCY_CHANGED      = 0x07;
        constexpr uint8_t LBA_STATUS_INFORMATION_ALERT     = 0x08;
        constexpr uint8_t ENDURANCE_GROUP_EVENT            = 0x09;
        constexpr uint8_t EXPORTED_NVM_RESOURCE_CONFIG_CHANGED = 0x0A;
        constexpr uint8_t DEALLOCATED_OR_UNWRITTEN_DATA_ERROR = 0x0B;
        constexpr uint8_t EXPORTED_NVM_RESOURCE_CONFIG_LOST    = 0x0C;
        constexpr uint8_t ZONE_EVENT_NOTIFICATION              = 0x0D;
    }

    namespace io_specific_info {
        constexpr uint8_t RESERVATION_PREEMPTED       = 0x01;
        constexpr uint8_t RESERVATION_RELEASED        = 0x02;
        constexpr uint8_t RESERVATION_PREEMPT_AND_ABORT = 0x03;
    }
}

constexpr uint64_t soon_ring_bell_mask = 1;
