#pragma once
#include "abi/base_types.h"
#include "arch/x86_64/abi/pt_regs.h"

enum kernel_state:u8{
    ENTER=0,
    EARLY_BOOT=1,
    PANIC_WILL_ANALYZE=2,
    MM_READY=3,
    SCHEDUL_READY=4,
    PANIC=0xFF
};

// 内核启动状态机：唯一真相点是 boot 流程的赋值点；panic 只读它做叙事
// （will 里的 final_state），不参与胜负判定（那是 g_panic_owner 的活）。
extern kernel_state GlobalKernelStatus;

// 现场捕获：把异常帧归一化成 panic_context::x64_context（panic_v2 内部用）。
void panic_frame(x64_standard_context_v2* frame, panic_context::x64_context* panic_frame);
