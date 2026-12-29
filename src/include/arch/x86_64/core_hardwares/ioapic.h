#pragma once
#include "abi/base_types.h"
#include "firmware/ACPI_APIC.h"
#include "memory/AddresSpace.h"
#include "DMAR.h"
class ioapic_driver {
    u8 ioapic_id;
    u8 max_rte_num;
    vm_interval ioapic_regs_interval;
    struct regs_head{
        u32 select_reg;
        u32 reserved[3];
        u32 window_reg;
    };
    // 指向的寄存器块必须 volatile：IOREGSEL/IOWIN 是硬件副作用，
    // 非 volatile 时 -O1 起会被 DSE/合并/重排（见
    // Docs/Debug/BUG_mmio_optimized_away_draft.md §2）。
    // 选「指针 volatile」而不是「成员 volatile」：结构体本身布局/尺寸不变，
    // 且本类所有访问都经 head，改动面仅此一行。
    volatile regs_head* head;
    union RTE_remmap_union {
        u64 value;
        struct {
            u64 vector:8;
            u64 delivery_mode:3;
            u64 index_15:1;
            u64 delivery_status:1;
            u64 pin_polarity:1;
            u64 remote_irr:1;
            u64 trigger_mode:1;
            u64 mask:1;
            u64 reserved:31;
            u64 interrupt_format:1;
            u64 remmap_idx_0_14:15;
        }filed;
        static_assert(sizeof(filed)==8,"RTE_remmap_union size error");
    };
    dmar::driver* belonged_dmar;
    union RTE_compact_union {
        u64 value;
        struct {
            u64 vector:8;
            u64 delivery_mode:3;
            u64 destination_mode:1;
            u64 delivery_status:1;
            u64 pin_polarity:1;
            u64 remote_irr:1;
            u64 trigger_mode:1;
            u64 mask:1;
            u64 reserved:39;
            u64 destination:8;
        }filed;
        static_assert(sizeof(filed)==8,"RTE_remmap_union size error");
    };
    u64 get_rte_raw(u8 rte);
    void set_rte_raw(u8 irq,u64 value);
public:
    ioapic_driver(APICtb_analyzed_structures::io_apic_structure* entry);
    struct compact_flag{
        u8 vec;
        u8 target_apicid;
        u8 trigger_mode:1;
        u8 polarity:1;
    };
    /*
     * 语义：向指定 RTE 写入固定投递模式配置并解掩码。
     * 返回：0 成功；-EINVAL rte >= max_rte_num（不写硬件）。
     * 失败副作用：无。
     */
    int irq_regist(u8 rte,compact_flag flag);
    /*
     * 语义：解除指定 RTE 映射并屏蔽该引脚（写 0x10000）。
     * 返回：0 成功；-EINVAL rte >= max_rte_num（不写硬件）。
     * 失败副作用：无。
     */
    int irq_unregist(u8 rte);
};
extern u32 legacy_rotate_interrupt_alloc_id;
extern ioapic_driver *main_router;
extern spinlock_cpp_t interrupt_manage_lock;//中断信息通路相关数据结构进行修改时的锁，由于频率低下故用全局大锁