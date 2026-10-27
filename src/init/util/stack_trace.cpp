#include "init/util/stack_trace.h"
#include "init/util/printk.h"
#include "init/kernel_mmu.h"            // PHYACC_VA / g_phy_window_vbase
#include "init/init_linker_symbols.h"   // __init_stack_start / __init_stack_end

namespace init_trace {
namespace {

// ksymbols.bin 的二进制条目格式 —— 唯一真相在 build_utils/ksymbols_dumper.cpp：
//   struct symbol_entry { uint64_t address; char name[119]; uint8_t type; };  // 128B
// 这里只读，不定义新的落盘格式。
struct symbol_entry {
    uint64_t address;
    char     name[119];
    uint8_t  type;
};
static_assert(sizeof(symbol_entry) == 128, "ksymbols.bin entry must be 128 bytes");

constexpr int      kMaxFrames    = 64;   // 深度上限：防环 + 限制串口噪声
constexpr uint32_t kSymNameCap   = 128;  // 单帧符号串上限（含 NUL）

uint64_t g_sym_pbase = 0;   // ksymbols.bin 物理基址；0 = 未 bind
uint64_t g_sym_count = 0;   // 条目数

const symbol_entry* sym_at(uint64_t idx)
{
    return reinterpret_cast<const symbol_entry*>(
        uintptr_t(PHYACC_VA(g_sym_pbase + idx * sizeof(symbol_entry))));
}

}  // namespace

void bind_ksymbols(uint64_t pbase, uint64_t bytes)
{
    if (pbase == 0 || bytes < sizeof(symbol_entry)) {
        g_sym_pbase = 0;
        g_sym_count = 0;
        return;
    }
    g_sym_pbase = pbase;
    g_sym_count = bytes / sizeof(symbol_entry);
}

bool symbolize(uint64_t addr, char* out, uint32_t cap)
{
    if (g_sym_pbase == 0 || g_sym_count == 0 || out == nullptr || cap == 0) return false;

    // upper_bound：第一个 address > addr 的条目；候选 = 它前一个。
    uint64_t lo = 0, hi = g_sym_count;
    while (lo < hi) {
        const uint64_t mid = lo + (hi - lo) / 2;
        if (sym_at(mid)->address <= addr) lo = mid + 1;
        else                              hi = mid;
    }
    if (lo == 0) return false;

    const symbol_entry* s = sym_at(lo - 1);
    // 未定义/文件符号没有地址语义，别拿它冒充
    if (s->type == 'U' || s->type == 'u' || s->type == '?' || s->type == 'N') return false;
    init_format(out, cap, "%s+0x%lx", s->name, (unsigned long)(addr - s->address));
    return true;
}

void dump(uint64_t rbp, uint64_t culprit_rip)
{
    const uint64_t lo = reinterpret_cast<uint64_t>(&__init_stack_start);
    const uint64_t hi = reinterpret_cast<uint64_t>(&__init_stack_end);

    char sym[kSymNameCap];
    if (symbolize(culprit_rip, sym, sizeof(sym)))
        init_printk("fault RIP: 0x%lx  %s", (unsigned long)culprit_rip, sym);
    else
        init_printk("fault RIP: 0x%lx  (no symbol)", (unsigned long)culprit_rip);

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

        if (symbolize(ret, sym, sizeof(sym)))
            init_printk("  #%d  0x%lx  %s", n, (unsigned long)ret, sym);
        else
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
