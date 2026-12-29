#pragma once
#include "abi/base_types.h"
#include <stddef.h>

class NVMe_Controller;
namespace NVMe {
    constexpr u64 entry_block_token = ~0ull;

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
    enum ctrl_state_t : u8 {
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
        volatile u64 cap;
        volatile u32 vs;
        volatile u32 interrupt_mask_set;
        volatile u32 interrupt_mask_clear;
        volatile u32 controller_configuration;
        volatile u32 reserved0;
        volatile u32 controller_status;
        volatile u32 nvm_subsystem_reset;
        volatile u32 admin_queue_attributes;
        volatile u64 admin_submission_queue_base;
        volatile u64 admin_completion_queue_base;
        volatile u32 controller_memory_buffer_location;
        volatile u32 controller_memory_buffer_size;
        volatile u32 boot_partion_info;
        volatile u32 boot_partion_read_select;
        volatile u64 boot_partion_memory_buffer_location;
        volatile u64 controller_memory_buffer_space_control;
        volatile u32 controller_memory_buffer_status;
        volatile u32 controller_memoty_buffer_elastic_buffer_size;
        volatile u32 controller_memory_buffer_sustained_write_throughput;
        volatile u32 NVM_subsystem_shutdown;
        volatile u32 controller_ready_timeouts;
        volatile u32 reserved1[869];
        volatile u32 PMRCAP;
        volatile u32 PMRCTL;
        volatile u32 PMRSTS;
        volatile u32 PMREBS;
        volatile u32 PMRSWTP;
        volatile u32 PMRMSCL;
        volatile u32 PMRMSCU;
        volatile u32 reserved2[121];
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
            u64 mqes : 16;
            u64 cqr : 1;
            u64 ams : 2;
            u64 reserved0 : 5;
            u64 to : 8;
            u64 DSTRD : 4;
            u64 nssrs : 1;
            u64 css : 8;
            u64 bps : 1;
            u64 cps : 2;
            u64 mps_min : 4;
            u64 mqs_max : 4;
            u64 PMRS : 1;
            u64 CMBS : 1;
            u64 NSSS : 1;
            u64 CRMS : 2;
            u64 NSSES : 1;
            u64 reserved1 : 2;
        } __attribute__((packed)) field;
        static_assert(sizeof(field) == 8, "not 8 bytes");
        u64 value;
    };

    union controler_ctrl_t {
        u32 value;
        struct {
            u32 EN : 1;
            u32 reserved0 : 3;
            u32 CSS : 3;
            u32 MPS : 4;
            u32 AMS : 3;
            u32 SHN : 2;
            u32 IOSQES : 4;
            u32 IOCQES : 4;
            u32 CRIME : 1;
            u32 reserved1 : 7;
        } __attribute__((packed)) field;
    };

    namespace command {
        union submit_command_common {
            struct {
                u8 opcode;
                u8 fuse : 2;
                u8 reserved0 : 4;
                u8 psdt : 2;
                u16 cid;
                u32 nsid;
                u64 qword1;
                u64 MPTR;
                u64 DPTR1;
                u64 DPTR2;
                u64 left[3];
            } __attribute__((packed)) fiedls;
            static_assert(sizeof(fiedls) == 64, "not 64 bytes");
            u32 dwords[16];
        };

        union complete_command_common {
            struct {
                u64 cmd_spcify;
                u16 sq_head_ptr;
                u16 sq_id;
                u16 cmd_id;
                u16 phase : 1;
                u16 status : 15;
            } __attribute__((packed)) fields;
            static_assert(sizeof(fields) == 16, "not 8 bytes");
            u32 dwords[4];
        };
        
        
    };
    namespace command_result_types{
        constexpr u8 command_executed=0;
        constexpr u8 timeout=1;
        // 命令未到达控制器（驱动侧拒绝/提交失败）：err_fields.err 携带负 errno。
        constexpr u8 not_success_errno=2;

    }
    union command_result_t {
        struct {
                u64 cmd_spcify;
                u64 result_type:4;
                u64 reserved:45;
                u64 status : 15;
            } __attribute__((packed)) fields;
        // result_type == not_success_errno 时的显式负 errno 通道；与 cmd_spcify
        // 共享前 4 字节，不改变 command_result_t 的 16 字节二进制布局。
        struct {
                i32  err;
                u32 reserved;
            } __attribute__((packed)) err_fields;
            static_assert(sizeof(fields) == 16, "not 16 bytes");
        u32 dwords[4];
    };
    /*
     * 二进制契约只描述 command_result_t 的位布局；result_type=not_success_errno
     * 时 cmd_spcify/err_fields.err 承载负 errno 的构造与解码约定由
     * NVMe_surface.h 的 make_not_success_errno()/command_result_errno() 承载。
     */
    namespace status {
        constexpr u16 SUCCESSFUL_COMPLETION = 0x00;
        constexpr u16 INVALID_COMMAND_OPCODE = 0x01;
        constexpr u16 INVALID_FIELD_IN_COMMAND = 0x02;
        constexpr u16 COMMAND_ID_CONFLICT = 0x03;
        constexpr u16 DATA_TRANSFER_ERROR = 0x04;
        constexpr u16 COMMANDS_ABORTED_DUE_TO_POWER_LOSS_NOTIFICATION = 0x05;
        constexpr u16 INTERNAL_ERROR = 0x06;
        constexpr u16 COMMAND_ABORT_REQUESTED = 0x07;
        constexpr u16 COMMAND_ABORTED_DUE_TO_SQ_DELETION = 0x08;
        constexpr u16 COMMAND_ABORTED_DUE_TO_FAILED_FUSED_COMMAND = 0x09;
        constexpr u16 COMMAND_ABORTED_DUE_TO_MISSING_FUSED_COMMAND = 0x0A;
        constexpr u16 INVALID_NAMESPACE_OR_FORMAT = 0x0B;
        constexpr u16 COMMAND_SEQUENCE_ERROR = 0x0C;
        constexpr u16 INVALID_SGL_SEGMENT_DESCRIPTOR = 0x0D;
        constexpr u16 INVALID_NUMBER_OF_SGL_DESCRIPTORS = 0x0E;
        constexpr u16 DATA_SGL_LENGTH_INVALID = 0x0F;
        constexpr u16 METADATA_SGL_LENGTH_INVALID = 0x10;
        constexpr u16 SGL_DESCRIPTOR_TYPE_INVALID = 0x11;
        constexpr u16 INVALID_USE_OF_CONTROLLER_MEMORY_BUFFER = 0x12;
        constexpr u16 PRP_OFFSET_INVALID = 0x13;
        constexpr u16 ATOMIC_WRITE_UNIT_EXCEEDED = 0x14;
        constexpr u16 OPERATION_DENIED = 0x15;
        constexpr u16 SGL_OFFSET_INVALID = 0x16;
        constexpr u16 HOST_IDENTIFIER_INCONSISTENT_FORMAT = 0x18;
        constexpr u16 KEEP_ALIVE_TIMER_EXPIRED = 0x19;
        constexpr u16 KEEP_ALIVE_TIMEOUT_INVALID = 0x1A;
        constexpr u16 COMMAND_ABORTED_DUE_TO_PREEMPT_AND_ABORT = 0x1B;
        constexpr u16 SANITIZE_FAILED = 0x1C;
        constexpr u16 SANITIZE_IN_PROGRESS = 0x1D;
        constexpr u16 SGL_DATA_BLOCK_GRANULARITY_INVALID = 0x1E;
        constexpr u16 COMMAND_NOT_SUPPORTED_FOR_QUEUE_IN_CMB = 0x1F;
        constexpr u16 NAMESPACE_IS_WRITE_PROTECTED = 0x20;
        constexpr u16 COMMAND_INTERRUPTED = 0x21;
        constexpr u16 TRANSIENT_TRANSPORT_ERROR = 0x22;
        constexpr u16 COMMAND_PROHIBITED_BY_COMMAND_AND_FEATURE_LOCKDOWN = 0x23;
        constexpr u16 ADMIN_COMMAND_MEDIA_NOT_READY = 0x24;
        constexpr u16 INVALID_KEY_TAG = 0x25;
        constexpr u16 HOST_DISPERSED_NAMESPACE_SUPPORT_NOT_ENABLED = 0x26;
        constexpr u16 HOST_IDENTIFIER_NOT_INITIALIZED = 0x27;
        constexpr u16 INCORRECT_KEY = 0x28;
        constexpr u16 FDP_DISABLED = 0x29;
        constexpr u16 INVALID_PLACEMENT_HANDLE_LIST = 0x2A;
        constexpr u16 LBA_OUT_OF_RANGE = 0x80;
        constexpr u16 CAPACITY_EXCEEDED = 0x81;
        constexpr u16 NAMESPACE_NOT_READY = 0x82;
        constexpr u16 RESERVATION_CONFLICT = 0x83;
        constexpr u16 FORMAT_IN_PROGRESS = 0x84;
        constexpr u16 INVALID_VALUE_SIZE = 0x85;
        constexpr u16 INVALID_KEY_SIZE = 0x86;

        constexpr bool is_error(u16 status) {
            return status != SUCCESSFUL_COMPLETION;
        }
    }

    namespace command {
        namespace admin_opcode {
            constexpr u8 DELETE_IO_SUBMISSION_QUEUE   = 0x00;
            constexpr u8 CREATE_IO_SUBMISSION_QUEUE   = 0x01;
            constexpr u8 GET_LOG_PAGE                  = 0x02;
            constexpr u8 DELETE_IO_COMPLETION_QUEUE    = 0x04;
            constexpr u8 CREATE_IO_COMPLETION_QUEUE    = 0x05;
            constexpr u8 IDENTIFY                      = 0x06;
            constexpr u8 ABORT                         = 0x08;
            constexpr u8 SET_FEATURES                  = 0x09;
            constexpr u8 GET_FEATURES                  = 0x0A;
            constexpr u8 ASYNCHRONOUS_EVENT_REQUEST    = 0x0C;
            constexpr u8 NAMESPACE_MANAGEMENT          = 0x0D;
            constexpr u8 FIRMWARE_COMMIT               = 0x10;
            constexpr u8 FIRMWARE_IMAGE_DOWNLOAD       = 0x11;
            constexpr u8 DEVICE_SELF_TEST              = 0x14;
            constexpr u8 NAMESPACE_ATTACHMENT          = 0x15;
            constexpr u8 KEEP_ALIVE                    = 0x18;
            constexpr u8 DIRECTIVE_SEND                = 0x19;
            constexpr u8 DIRECTIVE_RECEIVE             = 0x1A;
            constexpr u8 VIRTUALIZATION_MANAGEMENT     = 0x1C;
            constexpr u8 NVME_MI_SEND                  = 0x1D;
            constexpr u8 NVME_MI_RECEIVE               = 0x1E;
            constexpr u8 CAPACITY_MANAGEMENT            = 0x20;
            constexpr u8 DISCOVERY_INFORMATION_MANAGEMENT = 0x21;
            constexpr u8 FABRIC_ZONING_RECEIVE          = 0x22;
            constexpr u8 LOCKDOWN                       = 0x24;
            constexpr u8 FABRIC_ZONING_LOOKUP           = 0x25;
            constexpr u8 CLEAR_EXPORTED_NVM_RESOURCE_CONFIG = 0x28;
            constexpr u8 FABRIC_ZONING_SEND             = 0x29;
            constexpr u8 CREATE_EXPORTED_NVM_SUBSYSTEM  = 0x2A;
            constexpr u8 MANAGE_EXPORTED_NVM_SUBSYSTEM  = 0x2D;
            constexpr u8 MANAGE_EXPORTED_NAMESPACE      = 0x31;
            constexpr u8 MANAGE_EXPORTED_PORT           = 0x35;
            constexpr u8 SEND_DISCOVERY_LOG_PAGE        = 0x39;
            constexpr u8 TRACK_SEND                     = 0x3D;
            constexpr u8 MIGRATION_SEND                 = 0x41;
            constexpr u8 MIGRATION_RECEIVE              = 0x42;
            constexpr u8 CONTROLLER_DATA_QUEUE          = 0x45;
            constexpr u8 DOORBELL_BUFFER_CONFIG         = 0x7C;
            constexpr u8 FABRICS_COMMANDS               = 0x7F;
            constexpr u8 FORMAT_NVM                     = 0x80;
            constexpr u8 SECURITY_SEND                  = 0x81;
            constexpr u8 SECURITY_RECEIVE               = 0x82;
            constexpr u8 SANITIZE                       = 0x84;
            constexpr u8 LOAD_PROGRAM                   = 0x85;
            constexpr u8 GET_LBA_STATUS                 = 0x86;
            constexpr u8 PROGRAM_ACTIVATION_MANAGEMENT  = 0x88;
            constexpr u8 MEMORY_RANGE_SET_MANAGEMENT    = 0x89;
            constexpr u8 VENDOR_SPECIFIC_BASE           = 0xC0;

            constexpr bool is_vendor_specific(u8 opcode) { return opcode >= VENDOR_SPECIFIC_BASE; }
        }

        namespace io_opcode {
            constexpr u8 FLUSH                    = 0x00;
            constexpr u8 WRITE                    = 0x01;
            constexpr u8 READ                     = 0x02;
            constexpr u8 WRITE_UNCORRECTABLE      = 0x04;
            constexpr u8 COMPARE                  = 0x05;
            constexpr u8 WRITE_ZEROES             = 0x08;
            constexpr u8 DATASET_MANAGEMENT       = 0x09;
            constexpr u8 VERIFY                   = 0x0C;
            constexpr u8 RESERVATION_REGISTER     = 0x0D;
            constexpr u8 RESERVATION_REPORT       = 0x0E;
            constexpr u8 RESERVATION_ACQUIRE      = 0x11;
            constexpr u8 RESERVATION_RELEASE      = 0x15;
            constexpr u8 IO_MANAGEMENT_RECEIVE    = 0x12;
            constexpr u8 CANCEL                   = 0x18;
            constexpr u8 COPY                     = 0x19;
            constexpr u8 FABRIC_COMMANDS          = 0x7F;
            constexpr u8 VENDOR_SPECIFIC_BASE     = 0x80;

            constexpr bool is_vendor_specific(u8 opcode) { return opcode >= VENDOR_SPECIFIC_BASE; }
            constexpr u8 get_transfer_direction(u8 opcode) { return opcode & 0x03; }
            constexpr u8 DIR_NO_DATA      = 0x00;
            constexpr u8 DIR_HOST_TO_CTRL = 0x01;
            constexpr u8 DIR_CTRL_TO_HOST = 0x02;
            constexpr u8 DIR_BIDIRECTIONAL = 0x03;
        }
    }
}

// AER event type constants
namespace aer_event_type {
    constexpr u8 ERROR_STATUS    = 0x01;
    constexpr u8 SMART_HEALTH    = 0x02;
    constexpr u8 NOTICE          = 0x07;
    constexpr u8 IO_CMD_SPECIFIC = 0x08;
    constexpr u8 ONE_SHOT        = 0x09;

    namespace error_info {
        // Error Information Log (Log Identifier 01h) entry types
        constexpr u8 WRITE_FAULT           = 0x00;
        constexpr u8 READ_FAULT            = 0x01;
        constexpr u8 UNRECOVERED_DATA_INTEGRITY_ERROR = 0x04;
        constexpr u8 PERSISTENT_MEDIA_REGION_WRITE_FAULT = 0x05;
        constexpr u8 PERSISTENT_MEDIA_REGION_READ_FAULT  = 0x06;
        constexpr u8 INVALID_DATA_SGL_SEGMENT            = 0x08;
        constexpr u8 MEMORY_SPACE_EXCEEDANCE            = 0x0E;
        constexpr u8 LBA_OUT_OF_RANGE                   = 0x0F;
        constexpr u8 NAMESPACE_IS_READ_ONLY             = 0x12;
        constexpr u8 INTERNAL_TARGET_ERROR              = 0xF0;
    }

    namespace smart_info {
        constexpr u8 TEMPERATURE_THRESHOLD    = 0x01;
        constexpr u8 SPARE_BELOW_THRESHOLD    = 0x02;
        constexpr u8 NVM_RELIABILITY_DEGRADED = 0x04;
        constexpr u8 MEDIA_READ_ONLY          = 0x08;
        constexpr u8 VOLATILE_MEMORY_BACKUP_DEVICE_FAILED = 0x10;
        constexpr u8 PMR_UNRELIABLE           = 0x20;
    }

    namespace notice_info {
        constexpr u8 FIRMWARE_ACTIVATION_STARTING     = 0x01;
        constexpr u8 NAMESPACE_ATTRIBUTE_CHANGED      = 0x02;
        constexpr u8 NVM_SUBSYSTEM_HARDWARE_CHANGED   = 0x03;
        constexpr u8 CHANGED_NAMESPACE_LIST           = 0x04;
        constexpr u8 TELEMETRY_LOG_CREATED            = 0x05;
        constexpr u8 ASYMMETRIC_NAMESPACE_ACCESS_CHANGED = 0x06;
        constexpr u8 PREDICTABLE_LATENCY_CHANGED      = 0x07;
        constexpr u8 LBA_STATUS_INFORMATION_ALERT     = 0x08;
        constexpr u8 ENDURANCE_GROUP_EVENT            = 0x09;
        constexpr u8 EXPORTED_NVM_RESOURCE_CONFIG_CHANGED = 0x0A;
        constexpr u8 DEALLOCATED_OR_UNWRITTEN_DATA_ERROR = 0x0B;
        constexpr u8 EXPORTED_NVM_RESOURCE_CONFIG_LOST    = 0x0C;
        constexpr u8 ZONE_EVENT_NOTIFICATION              = 0x0D;
    }

    namespace io_specific_info {
        constexpr u8 RESERVATION_PREEMPTED       = 0x01;
        constexpr u8 RESERVATION_RELEASED        = 0x02;
        constexpr u8 RESERVATION_PREEMPT_AND_ABORT = 0x03;
    }
}

constexpr u64 soon_ring_bell_mask = 1;
