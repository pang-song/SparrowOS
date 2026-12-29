//虚拟化相关模块最好实体机测试，理论上也可以嵌套虚拟化
//此文件目标解析DMAR表，主要放表的数据结构以及解析工具函数
#pragma once
#include "abi/base_types.h"
#include "firmware/ACPI_APIC.h"
#include "memory/AddresSpace.h"

struct pcie_location{
    u16 segment_num;
    u8 bus_num;
    u8 device_num:5;
    u8 func_num:3;
};
namespace dmar{
    static constexpr u32 interrupt_remapp_table_default_size=1<<20;
    constexpr u32 interrupt_remapp_table_default_S=0xF;
    namespace acpi{
    enum sub_table_type:u16{
        DRHD=0,
        RMRR=1,
        ATSR=2,
        RHSA=3,
        ANDD=4,
        SATC=5,
        SIDP=6
    };
    enum scope_type:u8{
        PCI_ENDPOINT=1,
        PCI_BRIDGE=2,
        IOAPIC=3,
        HPET=4
    };
    struct sub_table_head{
        u16 table_type;
        u16 length;
    }__attribute__((packed));
    struct DMAR_head{
        struct ACPI_Table_Header Header;
        u8 host_addr_width;
        u8 flag_interrupt_remap_enable:1;
        u8 flag_X2APIC_OPT_OUT:1;
        u8 flag_DMA_CTRL_PLATFORM_OPT_IN_FLAG:1;
        u8 flag_reserved:5;
        u8 reserved[10];
    }__attribute__((packed));
    struct device_scope{
        u8 type;
        u8 length;
        u8 flags;
        u8 reserved;
        u8 enumerator_type;//
        u8 start_bus_num;
    }__attribute__((packed));
    struct device_scope_simp{//为了简单暂时只支持这个极简scope
        u8 type;
        u8 length;//必须为8,极简scope
        u8 flags;
        u8 reserved;
        u8 enumerator_type;//
        u8 start_bus_num;
        u8 device_num;
        u8 func_num;
    }__attribute__((packed));
    struct DRHD_table{
        sub_table_head head;
        u8 flag_INCLUDE_PCI_ALL:1;
        u8 flag_reserved:7;
        u8 mmio_size_specify;//大小为(1<<(12+mmio_size_specify))
        u16 pcie_seg_number;
        u64 register_base_addr;
    };
};
    enum interrupt_mode_type_t{
        fixed=0,
        lowest_priority=1,
        SMI=2,
        NMI=4,
        INIT=5,
        EXTINT=6
    };
    enum source_validation_type_t{
        no_verify=0,
        precise_verify=1,
        interval_verify=2,
        reserved=3
    };
    namespace translation_structs{
        struct irte{
        u32 present:1;
        u32 fpd:1;
        u32 destination_mode:1;
        u32 redirection_hint:1;
        u32 trigger_mode:1;
        u32 delivery_mode:3;//interrupt_mode_type要用这个解析
        u32 reserved1:7;
        u32 IRTE_mode:1;
        u32 vec:8;
        u32 reserved2:8;
        u32 destination;
        u64 source_id:16;
        u64 source_qualifier:2;
        u64 source_validation_type:2;
        u64 reserved3:44;
    }__attribute__((packed));
        union legacy_root_entry{ //数据定义错误
            u64 unit[2];
            struct{
                u64 present:1;
                u64 reserved:63;
                u64 reserved1;
            }field;
        };
        union legacy_context_entry{//数据定义错误
            u64 unit[2];
            struct{
                u64 present:1;
                u64 FPD:1;
                u64 translation_type:2;
                u64 reserved:60;
                u64 addr_width:3;
                u64 reserved1:5;
                u64 domain_identifier:16;
                u64 reserved2:40;
            }field;
            static_assert(sizeof(field)==16,"legacy_context_entry size error");
        };
        static_assert(sizeof(irte)==16,"irte size error");
    };
    
    struct regist_remmap_struct_simp{
        pcie_location location;
        u32 target_processor_id;
        u16 vec;//后续增加
        dmar::interrupt_mode_type_t interrupt_mode;
    };
    struct regist_remmap_struct{//暂时只支持端点全匹配
        pcie_location location;
        u16 vec;//后续增加
        dmar::interrupt_mode_type_t delivery_mode;
        u32 destination;
        u32 destination_mode:1;
        u64 trigger_mode:1;
        u64 redirection_hint:1;
    };
    namespace regs_specify{
        namespace extended_caps_specify{
            constexpr u64 mask_queue_invalidation=1ull<<1;
            constexpr u64 mask_dtlb=1ull<<2;
            constexpr u64 mask_iremap=1ull<<3;
            constexpr u64 mask_iremap_x2apicsupport=1ull<<4;
            constexpr u64 mask_smallest_cap_set=mask_iremap_x2apicsupport|mask_dtlb|
            mask_queue_invalidation|mask_iremap;
        };
        union fault_recording_reg{
            u64 value[2];
            struct __attribute__((packed)){
            u64 reserved0:12;
            u64 fi:52;
            u64 SID:16;
            u64 reserved2:12;
            u64 T2:1;
            u64 PRIV:1;
            u64 EXE:1;
            u64 PP:1;
            u64 FR:8;
            u64 PV:20;
            u64 AT:2;
            u64 T1:1;
            u64 F:1;
            }fields;
            static_assert(sizeof(fields)==16,"fault_recording_reg size error");
        };
        namespace global_command_status_specify{
            constexpr u32 mask_compatibility_format_interrupt=1<<23;
            constexpr u32 mask__set_iremapp_tbptr=1<<24;
            constexpr u32 mask_interrupt_remap_enable=1<<25;
            constexpr u32 mask_queue_invalidatiion_enable=1<<26;
            constexpr u32 mask_write_buffer_flush=1<<27;
            constexpr u32 mask_set_root_table_ptr=1<<30;
            constexpr u32 mask_dma_remapping_enable=1<<31;
        };
        namespace imap_tbptr_reg_specify{
            constexpr u32 mask_iremap_x2apic_support=1<<11;
        };
    };
    
    class driver{
    
    vm_interval regs_interval;
    vm_interval interrupt_remmaptable_interval;
    u16 fault_record_regs_count=0;
    u8 fault_vec=0xFF;

    struct fault_record_reg_raw{
        u64 value[2];
    };
    fault_record_reg_raw*fault_regs_bases;
    union fault_record{
        fault_record_reg_raw raw;
        struct{
            u64 reserved0:12;
            u64 FI:52;
            u64 SID:16;
            u64 reserved2:12;
            u64 T2:1;
            u64 PRIV:1;
            u64 EXE:1;
            u64 PASID_P:1;
            u64 FAULT_REASON:8;
            u64 PASID_VALUE:20;
            u64 ADDR_TYPE:2;
            u64 T1:1;
            u64 F:1;
        }fields;
        static_assert(sizeof(fields)==16,"fault_record size error");
    };
    struct head_regs{
        u32 version;
        u32 reserved_1;
        u64 cap_regs;
        union cap_reg_union{
            u64 value;
            struct __attribute__((packed)){
                u64 ND:3;
                u64 reserved1:1;
                u64 RWBF:1;
                u64 PLMR:1;
                u64 PHMR:1;
                u64 CM:1;
                u64 SAGAW:5;
                u64 reserved2:3;
                u64 MGAW:6;
                u64 ZLR:1;
                u64 DEP:1;
                u64 FRO:10;
                u64 SSLPS:4;
                u64 reserved3:1;
                u64 PSI:1;
                u64 NFR:8;
                u64 MAMV:6;
                u64 DWD:1;
                u64 DRD:1;
                u64 FS1GP:1;
                u64 reserved4:2;
                u64 PI:1;
                u64 FS5LP:1;
                u64 ECMDS:1;
                u64 ESIRTPS:1;
                u64 ESRTPS:1;
            }fields;
            static_assert(sizeof(fields)==8,"cap_reg_union size error");
        };
        
        u64 extend_regs;
        u32 global_command;
        u32 global_status;
        u64 root_table;
        u64 context_command;
        u32 reserved_2;
        u32 fault_status;
        union fault_status_union
        {
            u32 value;
            struct __attribute__((packed)){
            u32 PFO:1;
            u32 PPF:1;
            u32 reserved:2;
            u32 IQE:1;
            u32 ICE:1;
            u32 ITE:1;
            u32 DEP:1;
            u32 FRI:8;
            u32 reserved2:16;
        }fields;
        static_assert(sizeof(fields)==4,"fault_status_union size error");
        };
        u32 fault_event_control;
        union fault_event_control_union
        {
            u32 value;
            struct __attribute__((packed)){
            u32 reserved:30;
            u32 IP:1;
            u32 IM:1;
        }fields;
        static_assert(sizeof(fields)==4,"fault_event_control_union size error");
        };
        u32 fault_event_data;
        u32 fault_event_addr;
        u32 fault_event_addr_high;
        u32 reserved_3[7];
        u32 protected_memory_enable;
        u32 protected_memory_low_base;
        u32 protected_memory_low_limit;
        u64 protected_memory_high_base;
        u64 protected_memory_high_limit;
        u64 invalidation_queue_head;
        u64 invalidation_queue_tail;
        u64 invalidation_queue_addr;
        u32 reserved_4;
        u32 invalidation_completion_status;
        u32 invalidation_completion_event_control;
        u32 invalidation_completion_event_data;
        u32 invalidation_completion_event_addr;
        u32 invalidation_completion_event_addr_high; 
        u64 invalidation_queue_record;
        u64 Interrupt_remapping_table_addr;
        u64 page_request_queue_head;
        u64 page_request_queue_tail;
        u64 page_request_queue_addr;
        u32 reserved; 
        u32 page_request_status;
        u32 page_request_event_control;
        u32 page_request_event_data;
        u32 page_request_event_addr;
        u32 page_request_event_addr_high;

    }__attribute__((packed));
    static_assert(sizeof(head_regs)==0xF0,"head_regs size error");
    head_regs* regs;
    acpi::DRHD_table* drhd;
    translation_structs::irte* interrupt_remmaptable;
    translation_structs::legacy_root_entry* legacy_root_entry;

    void set_command_enable_iremap();
    void set_command_disable_iremap();
    void set_command_disable_compatiable_format_interrupt();
    void set_command_set_iremap_tbptr();
    void command_disable_traslation();
    void command_enable_traslation();
    void command_enable_root_table();
    public:
    /*
     * 语义：根据 BDF 在上下文表中登记设备（PT/FDP 简化模型）。
     * 返回：
     *   0        成功
     *   -EINVAL  location.segment_num 与所属 DRHD 的 PCIe segment 不匹配
     *   -ENOMEM  根/上下文表页分配失败
     * 失败副作用：无（失败时不提交 present 项）。
     */
    int device_regist(pcie_location location);
    driver(acpi::DRHD_table* drhd, u32 drhd_idx);//构造会强制开启对应的重映射硬件的下游设备的中断重映射，dma重映射,以及msi的错误报告中断
    // 提供公共访问方法以获取中断重映射表
    translation_structs::irte* get_interrupt_remmaptable() const { return interrupt_remmaptable; }
    /*
     * 语义：在本控制器 IRTE 表中分配一项并写入中断重映射配置。
     * 返回：0 成功，idx 写入分配到的表项下标；
     *       -ENOSPC 表项已满。
     * 失败副作用：无（未修改表项）。
     */
    int regist_interrupt_simp(regist_remmap_struct arg,u16&idx);//支持持投递到一个CPU
    int disable_remappentry(u16 idx);
    /*
     * 语义：处理并清除硬件记录的 DMA 重映射故障（诊断路径）。
     * 返回：0（尽力清故障并记录日志）。
     */
    int err_handle();//
};
    extern driver** dmar_table;
    extern u32 dmars_count;
    extern u32 main_dmar_id;
    struct special_location{
        pcie_location location;
        u32 dmar_id;
    };
    extern special_location* special_locations;
    extern u32 special_locations_count;
    extern u32 ioapic_idx;//只会支持一个ioapic,用于给legacy设备，其它完全走msi/msix
    extern u32 hpet_idx;
    /*
     * 语义：解析 ACPI DMAR 表，构造 driver 表与特殊 scope 位置表。
     * 返回：
     *   0          成功（含未启用中断重映射时的直接跳过）
     *   -EINVAL    head 为空或 DMAR 子表结构非法
     *   -EOPNOTSUPP 固件未启用 interrupt remapping
     *   -ENOENT    DMAR 表中没有 DRHD 条目
     *   -ENOMEM    driver/位置表数组分配失败
     * 失败副作用：可能已分配 dmar_table/special_locations 数组（启动期一次性路径）。
     */
    int Init(acpi::DMAR_head*head);
    /*
     * 语义：按 location 选择所属 DMAR 控制器并分配中断重映射表项。
     * 返回：
     *   0        成功，idx 与 dmar_id 写入出参
     *   -ENODEV  DMAR 表未初始化，或找不到可用的所属/主 DRHD
     *   -ENOSPC  目标控制器 IRTE 表已满（见 driver::regist_interrupt_simp）
     * 失败副作用：无。
     */
    int regist_interrupt_simp(regist_remmap_struct arg,u16&idx,u32&dmar_id);
    int disable_remappentry(u16 idx,u32 dmar_id);
};


