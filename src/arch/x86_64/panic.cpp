#include "panic.h"
#include "log/printk.h"
#include "debug/kptrace.h"
#include "util/OS_utils.h"
#include "arch/x86_64/abi/msr_offsets_definitions.h"
#include "arch/x86_64/core_hardwares/lapic.h"
#include "linker_symbols.h"
#include "arch/x86_64/Interrupt_system/loacl_processor.h"
#include "arch/x86_64/Interrupt_system/x86_vecs_deliver_mgr.h"
#include "arch/x86_64/abi/GS_Slots_index_definitions.h"
#include "arch/x86_64/abi/GS_complex.h"
#include "Scheduler/task.h"
#include "arch/x86_64/cpuid_intel.h"
#include "memory/init_memory_info.h"
#include "arch/x86_64/intel_processor_trace.h"
#ifdef USER_MODE
#include <unistd.h>
#endif 
kernel_state GlobalKernelStatus;
panic_last_will will;
bool Panic::is_latest_panic_valid;
// ── 工具宏：统一提取 IDT 框架的 CS ──
// 在 x64_standard_context_v2 中, IDT 事件递送的 iret 帧通过 core_ctx.idtctx.iret 访问
void panic_frame(x64_standard_context_v2* frame, panic_context::x64_context* panic_frame)
{
    // 直接从标准上下文中复制已有寄存器值
    panic_frame->rax = frame->rax;
    panic_frame->rbx = frame->rbx;
    panic_frame->rcx = frame->rcx;
    panic_frame->rdx = frame->rdx;
    panic_frame->rsi = frame->rsi;
    panic_frame->rdi = frame->rdi;
    panic_frame->r8 = frame->r8;
    panic_frame->r9 = frame->r9;
    panic_frame->r10 = frame->r10;
    panic_frame->r11 = frame->r11;
    panic_frame->r12 = frame->r12;
    panic_frame->r13 = frame->r13;
    panic_frame->r14 = frame->r14;
    panic_frame->r15 = frame->r15;
    panic_frame->rbp = frame->rbp;
    panic_frame->rip = IDT_RIP(frame);
    panic_frame->cs = static_cast<uint16_t>(IDT_CS(frame));
    panic_frame->rflags = IDT_RFLAGS(frame);
    panic_frame->rsp = IDT_RSP(frame);
    panic_frame->ss = static_cast<uint16_t>(IDT_SS(frame));

    // 使用内联汇编获取其他寄存器值
    uint16_t ds_val, es_val, fs_val, gs_val;
    uint64_t cr0_val, cr2_val, cr3_val, cr4_val, efer_val;
    uint64_t fs_base_val, gs_base_val;

    asm volatile("movw %%ds, %0" : "=r"(ds_val));
    asm volatile("movw %%es, %0" : "=r"(es_val));
    asm volatile("movw %%fs, %0" : "=r"(fs_val));
    asm volatile("movw %%gs, %0" : "=r"(gs_val));

    asm volatile("mov %%cr0, %0" : "=r"(cr0_val));
    asm volatile("mov %%cr2, %0" : "=r"(cr2_val));
    asm volatile("mov %%cr3, %0" : "=r"(cr3_val));
    asm volatile("mov %%cr4, %0" : "=r"(cr4_val));

    // 读取EFER MSR
    efer_val = rdmsr(0xC0000080); // IA32_EFER

    // 读取FS/GS基址
    fs_base_val = rdmsr(0xC0000100); // IA32_FS_BASE
    gs_base_val = rdmsr(0xC0000101); // IA32_GS_BASE

    // 获取GDTR和IDTR
    asm volatile("sgdt %0" : "=m"(panic_frame->gdtr));
    asm volatile("sidt %0" : "=m"(panic_frame->idtr));

    // 设置获取的值
    panic_frame->ds = ds_val;
    panic_frame->es = es_val;
    panic_frame->fs = fs_val;
    panic_frame->gs = gs_val;
    panic_frame->cr0 = cr0_val;
    panic_frame->cr2 = cr2_val;
    panic_frame->cr3 = cr3_val;
    panic_frame->cr4 = cr4_val;
    panic_frame->IA32_EFER = efer_val;
    panic_frame->fs_base = fs_base_val;
    panic_frame->gs_base = gs_base_val;
    panic_frame->gs_kernel_base=rdmsr(msr::syscall::IA32_KERNEL_GS_BASE);
}

/**
 * 私有构造函数
 */
Panic::Panic(){
    // shutdownDelay已经作为静态成员初始化为5
}

Panic::~Panic()
{
}
//首先是其它CPU冻结
//其次是无条件切换CPU资源，使用BSP的EARLY_BOOT那一套
//第三步是will_write_will控制下写遗言
//第四步是allow_broadcast控制下对于非空message，context进行打印，arg5 按 interpret_arg5_as_err_locator 位分流：
//   interpret_arg5_as_err_locator=1 → 按源码位置戳(err_locator) 以 u64 重载塞入 kout
//   interpret_arg5_as_err_locator=0 → 按 KURD raw 还原后以 KURD 重载塞入 kout
//最后停机
extern "C" void resources_shift();
atomic_scalar_t<uint32_t> panic_winner{0};
#ifdef KERNEL_MODE
void Panic::panic(panic_behaviors_flags behaviors, char *message, panic_context::x64_context *context,panic_info_inshort*panic_info, uint64_t arg5)
{
    uint32_t prev = panic_winner.add_ka(1);
    if(GlobalKernelStatus>=kernel_state::SCHEDUL_READY&&GlobalKernelStatus!=kernel_state::PANIC){
        broadcast_halt();
    }
    if (global_pt_blackboxes)
        disable_blackbox(&global_pt_blackboxes[fast_get_processor_id()]);

    if (prev == 0) {
        will.kernel_final_state=GlobalKernelStatus;
    GlobalKernelStatus=kernel_state::PANIC;
    //resources_shift();
    will.magic=panic_will_magic;
    if(panic_info)will.latest_panic_info=*panic_info;
    if (behaviors.interpret_arg5_as_err_locator) {
        will.extra[0] = arg5;      // 留存原始位置戳
        will.kurd = KURD_t();      // 无 KURD 语义
    } else {
        will.kurd = raw_analyze(arg5);
    }
    will.magic=panic_will_magic;
    will.version=panic_will_version;
    will.size=sizeof(panic_last_will);
    will.panic_seq++;
    will.Whistleblower.Whistleblower_id=query_x2apicid();
    will.Whistleblower.arch_specify=x86_64_arch_spcify;
    will.Whistleblower.end_timestamp=rdtsc();
    //if(behaviors.will_write_will)write_will();
    klog::panic_printk("PANIC: \n");
    if (behaviors.interpret_arg5_as_err_locator) {
        klog::panic_printk("[ERR_LOCATOR] %llu\n", (unsigned long long)arg5);
    } else {
        klog::panic_printk("[KURD]\n");
        klog::panic_printk_kurd(raw_analyze(arg5));
    }
    if(message) klog::panic_printk("%s\n", message);
    if(context){
        /* ── 打印肇事者 PID / APICID ── */
        uint64_t gs_slot1 = 0;
        /* gs_base 是罪犯 CPU 的 GS_BASE；先做合法性钳位再当作 gs_complex_t* 读 slots[1] */
        if (gs_base_is_sane(context->gs_base)) {
            gs_complex_t* guilty = (gs_complex_t*)context->gs_base;
            gs_slot1 = guilty->slots[PROCESSOR_ID_GS_INDEX];
            uint32_t pid  = (uint32_t)(gs_slot1 & 0xFFFFFFFF);
            uint32_t apic = (uint32_t)(gs_slot1 >> 32);
            klog::panic_printk("[PANIC ON] processor_id=%u x2apicid=0x%llx\n",
                         pid, (unsigned long long)apic);
        }

        dumpregisters(context);

        /* ── RIP 符号 ── */
        symbol_entry *first_entry=ksymmanager::get_entry_near_addr(context->rip);
        if(first_entry){
            klog::panic_printk("Kernel panic at %s + %llu\n", first_entry->name,
                         (unsigned long long)(context->rip - first_entry->address));
        }
        /* ── 栈回溯 ── */
        else_trace((void*)context->rbp);

        /* ── 若栈上命中 allkthread_true_enter，从 GS 捞 task TID ── */
        if (kptrace_stack_has_kthread_entry((void*)context->rbp) && gs_base_is_sane(context->gs_base)) {
            gs_complex_t* guilty = (gs_complex_t*)context->gs_base;
            task* t = (task*)guilty->slots[PROCESSOR_NOW_RUNNING_TASK_GS_INDEX];
            if (t)
                klog::panic_printk("  -> running task tid=%llu\n", (unsigned long long)t->get_tid());
        }

        
    }else{

    }

    
    
    asm volatile("cli");
    /* panic 绝不返回：单条 hlt 一旦被 NMI/SMI 唤醒，就会 fallthrough 到编译器生成的
       epilogue（mov -8(%rbp),%rbx; leave; ret），ret 到损坏/栈上的返回地址 → 在野地址
       取指 → NX #PF 风暴。改为死循环停机，保证 panic 后不可能“返回”。 */
    for (;;) asm volatile("hlt");
}



}
void Panic::write_will()
{
    // 遍历所有 freeSystemRam 类型的物理内存段
    for(uint64_t seg_idx = 0; seg_idx < phymem_segments_count; seg_idx++) {
        phymem_segment& seg = phymem_segments[seg_idx];
        
        // 只处理 freeSystemRam 类型的内存段
        if(seg.type != freeSystemRam) {
            continue;
        }
        
        // 确保起始地址对齐到 4KB
        phyaddr_t seg_start = (seg.start + 0xFFF) & (~0xFFF);
        phyaddr_t seg_end = seg.start + seg.size;
        
        // 收集该段中被 VM_intervals 占用的区间
        struct occupied_range_t {
            phyaddr_t start;
            phyaddr_t end;
        };
        
        constexpr uint64_t MAX_OCCUPIED_RANGES = 256;
        occupied_range_t occupied_ranges[MAX_OCCUPIED_RANGES];
        uint64_t occupied_count = 0;
        
        // 查找与该物理段有交集的 VM_intervals
        for(uint64_t vm_idx = 0; vm_idx < VM_intervals_count; vm_idx++) {
            loaded_VM_interval& vm = VM_intervals[vm_idx];
            
            // 检查是否有交集
            if(vm.pbase >= seg_end || (vm.pbase + vm.size) <= seg_start) {
                continue;
            }
            
            // 计算交集范围
            phyaddr_t intersect_start = (vm.pbase > seg_start) ? vm.pbase : seg_start;
            phyaddr_t intersect_end = (vm.pbase + vm.size < seg_end) ? (vm.pbase + vm.size) : seg_end;
            
            // 保存占用的区间（相对于段的起始位置）
            if(occupied_count < MAX_OCCUPIED_RANGES) {
                occupied_ranges[occupied_count].start = intersect_start;
                occupied_ranges[occupied_count].end = intersect_end;
                occupied_count++;
            }
        }
        
        // 对占用区间按起始地址排序（简单冒泡排序）
        for(uint64_t i = 0; i < occupied_count - 1; i++) {
            for(uint64_t j = 0; j < occupied_count - i - 1; j++) {
                if(occupied_ranges[j].start > occupied_ranges[j+1].start) {
                    occupied_range_t temp = occupied_ranges[j];
                    occupied_ranges[j] = occupied_ranges[j+1];
                    occupied_ranges[j+1] = temp;
                }
            }
        }
        
        // 在空闲区域写入遗言
        phyaddr_t current_addr = seg_start;
        uint64_t next_occupied_index = 0;
        
        while(current_addr + sizeof(panic_last_will) <= seg_end) {
            // 检查是否到达下一个占用区间
            if(next_occupied_index < occupied_count) {
                phyaddr_t occupied_start = occupied_ranges[next_occupied_index].start;
                
                // 如果当前地址已经过了这个占用区间，跳过它
                if(current_addr >= occupied_ranges[next_occupied_index].end) {
                    next_occupied_index++;
                    continue;
                }
                
                // 如果下一个占用区间在当前地址之前，跳过它
                if(occupied_start <= current_addr) {
                    next_occupied_index++;
                    continue;
                }
                
                // 如果下一个占用区间就在当前地址，跳过整个占用区间
                if(occupied_start == current_addr) {
                    current_addr = occupied_ranges[next_occupied_index].end;
                    next_occupied_index++;
                    continue;
                }
                
                // 如果当前地址到占用区间之间有足够的空间，写入遗言
                if(occupied_start >= current_addr + sizeof(panic_last_will)) {
                    panic_last_will* will_ptr = (panic_last_will*)current_addr;
                    ksystemramcpy(&will, will_ptr, sizeof(panic_last_will));
                    current_addr += 0x1000;
                    continue;
                }
                
                // 空间不足，跳到占用区间之后
                current_addr = occupied_ranges[next_occupied_index].end;
                next_occupied_index++;
                continue;
            }
            
            // 没有更多占用区间，写入遗言
            panic_last_will* will_ptr = (panic_last_will*)current_addr;
            ksystemramcpy(&will, will_ptr, sizeof(panic_last_will));
            current_addr += 0x1000;
        }
    }
}
#endif
#ifdef USER_MODE
void Panic::panic(panic_behaviors_flags behaviors, char *message, panic_context::x64_context *context,panic_info_inshort*panic_info, uint64_t arg5)
{
    klog::panic_printk("USERMODE EMULATION PANIC: \n");
    if (behaviors.interpret_arg5_as_err_locator) {
        klog::panic_printk("[ERR_LOCATOR] %llu\n", (unsigned long long)arg5);
    } else {
        klog::panic_printk("[KURD]\n");
        klog::panic_printk_kurd(raw_analyze(arg5));
    }
    if(message) klog::panic_printk("%s\n", message);
    _exit(-1);
}
#endif
KURD_t Panic::will_check()
{
    return KURD_t();
}
/**
 * 转储 panic_context 中的 CPU 寄存器信息
 */
void Panic::dumpregisters(panic_context::x64_context* regs) {
    klog::panic_printk("================= CPU REGISTERS DUMP =================\n");
    klog::panic_printk("General Purpose Registers:\n");
    klog::panic_printk("RAX: 0x%llx\n", (unsigned long long)regs->rax);
    klog::panic_printk("RBX: 0x%llx\n", (unsigned long long)regs->rbx);
    klog::panic_printk("RCX: 0x%llx\n", (unsigned long long)regs->rcx);
    klog::panic_printk("RDX: 0x%llx\n", (unsigned long long)regs->rdx);
    klog::panic_printk("RSI: 0x%llx\n", (unsigned long long)regs->rsi);
    klog::panic_printk("RDI: 0x%llx\n", (unsigned long long)regs->rdi);
    klog::panic_printk("RSP: 0x%llx\n", (unsigned long long)regs->rsp);
    klog::panic_printk("RBP: 0x%llx\n", (unsigned long long)regs->rbp);
    klog::panic_printk("R8:  0x%llx\n", (unsigned long long)regs->r8);
    klog::panic_printk("R9:  0x%llx\n", (unsigned long long)regs->r9);
    klog::panic_printk("R10: 0x%llx\n", (unsigned long long)regs->r10);
    klog::panic_printk("R11: 0x%llx\n", (unsigned long long)regs->r11);
    klog::panic_printk("R12: 0x%llx\n", (unsigned long long)regs->r12);
    klog::panic_printk("R13: 0x%llx\n", (unsigned long long)regs->r13);
    klog::panic_printk("R14: 0x%llx\n", (unsigned long long)regs->r14);
    klog::panic_printk("R15: 0x%llx\n", (unsigned long long)regs->r15);
    
    klog::panic_printk("Control Registers:\n");
    klog::panic_printk("CR0: 0x%llx\n", (unsigned long long)regs->cr0);
    klog::panic_printk("CR2: 0x%llx\n", (unsigned long long)regs->cr2);
    klog::panic_printk("CR3: 0x%llx\n", (unsigned long long)regs->cr3);
    klog::panic_printk("CR4: 0x%llx\n", (unsigned long long)regs->cr4);
    klog::panic_printk("EFER: 0x%llx\n", (unsigned long long)regs->IA32_EFER);
    
    klog::panic_printk("Segment Registers:\n");
    klog::panic_printk("CS: 0x%llx\n", (unsigned long long)regs->cs);
    klog::panic_printk("DS: 0x%llx\n", (unsigned long long)regs->ds);
    klog::panic_printk("ES: 0x%llx\n", (unsigned long long)regs->es);
    klog::panic_printk("FS: 0x%llx\n", (unsigned long long)regs->fs);
    klog::panic_printk("GS: 0x%llx\n", (unsigned long long)regs->gs);
    klog::panic_printk("SS: 0x%llx\n", (unsigned long long)regs->ss);
    
    klog::panic_printk("Other Registers:\n");
    klog::panic_printk("RFLAGS: 0x%llx\n", (unsigned long long)regs->rflags);
    klog::panic_printk("RIP: 0x%llx\n", (unsigned long long)regs->rip);
    klog::panic_printk("FS_BASE: 0x%llx\n", (unsigned long long)regs->fs_base);
    klog::panic_printk("GS_BASE: 0x%llx\n", (unsigned long long)regs->gs_base);
    
    klog::panic_printk("Descriptor Tables:\n");
    klog::panic_printk("GDTR: Limit=0x%llx, Base=0x%llx\n", (unsigned long long)regs->gdtr.limit, (unsigned long long)regs->gdtr.base);
    klog::panic_printk("IDTR: Limit=0x%llx, Base=0x%llx\n", (unsigned long long)regs->idtr.limit, (unsigned long long)regs->idtr.base);
    
    
    klog::panic_printk("=====================================================\n");
}
