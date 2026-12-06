#include "init/util/stack_trace.h"
#include "init/util/printk.h"
#include "init/init_linker_symbols.h"   // __init_stack_start / __init_stack_end

// init 侧异常回溯：只打印裸地址。
//
// 符号化已停用：initramfs 里现在是 kernel-only 的 ksym v2 符号表
// （abi/ksym_file.h），init 地址不在里面，phase 3b 也不再 bind。等 init
// 真需要符号化时，按 v2 重新实现（不是把旧 128B 解析捡回来）。

namespace init_trace {
namespace {

constexpr int kMaxFrames = 64;   // 深度上限：防环 + 限制串口噪声

}  // namespace

void dump(uint64_t rbp, uint64_t culprit_rip)
{
    const uint64_t lo = reinterpret_cast<uint64_t>(&__init_stack_start);
    const uint64_t hi = reinterpret_cast<uint64_t>(&__init_stack_end);

    init_printk("fault RIP: 0x%lx", (unsigned long)culprit_rip);
    init_printk("stack trace: rbp=0x%lx  init_stack=[0x%lx, 0x%lx)",
                (unsigned long)rbp, (unsigned long)lo, (unsigned long)hi);

    uint64_t fp = rbp;
    int      n  = 0;
    while (n < kMaxFrames) {
        // 帧指针必须落在 init 栈内且 8B 对齐 —— 栈外一律不读，避免取证二次异常
        if ((fp & 0x7u) != 0 || fp < lo || fp + 16 > hi) break;
        const uint64_t next = *reinterpret_cast<const uint64_t*>(uintptr_t(fp));
        const uint64_t ret  = *reinterpret_cast<const uint64_t*>(uintptr_t(fp + 8));
        if (ret == 0) break;

        init_printk("  #%d  0x%lx", n, (unsigned long)ret);
        ++n;

        if (next <= fp) break;   // 必须严格上行，否则视为链断/环
        fp = next;
    }

    if (n == 0) {
        init_printk("  <no walkable frame — rbp outside init stack or chain broken>");
    } else if (n >= kMaxFrames) {
        init_printk("  ... (truncated at %d frames)", kMaxFrames);
    }
}

}  // namespace init_trace
