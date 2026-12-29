#include "abi/base_types.h"
#include "arch/x86_64/mem_init.h"
#include "debug/kptrace.h"     // ksym_private_init（mem_init 后立即初始化符号表）
#include "log/init_printk.h"   // 启动期日志（kout 接替者）
#include "panic.h"
#include "arch/x86_64/core_hardwares/tsc.h"
void init_halt(u64 will,bool is_errno){
    init_printk("oops there is an fatal hanppen when initialzing in basic_init");
    if(is_errno){
        init_printk("Will is errno :");
    }else{
        init_printk("Will is a locator :");
    }
    init_printk("0x%lx", (unsigned long)will);
    asm volatile("hlt");
};
extern "C" void basic_init(){
    init_printk("Welcome to basic init stage");
    tsc_regist();
    GlobalKernelStatus=kernel_state::PANIC_WILL_ANALYZE;
    // 老 will_check() 随老 panic TU 一起删了：它固定返回成功、
    // 返回值本来就被丢弃，从未参与启动判定。遗言/胜负现在归 boot/panic_v2.cpp（g_panic_owner）。
    int mem_rc = mem_init();
    if (mem_rc < 0) {
        init_printk("mem_init Failed rc=%d", mem_rc);
        init_halt(static_cast<u64>(static_cast<u32>(-mem_rc)), true);
    }
    // 符号表私有区间初始化：必须在 kernel_start / 任何 alloc_vec 之前完成
    // （x86_vecs_deliver_mgr 的 alloc_vec 用 ksymmanager::name_at 校验入口）。
    // 失败时函数内部已打印并 init_fatal::halt，不会返回。
    ksym_private_init();
}