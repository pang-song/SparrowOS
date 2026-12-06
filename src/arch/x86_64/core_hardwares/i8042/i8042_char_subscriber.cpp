#include <arch/x86_64/core_hardwares/i8042.h>
#include <memory/AddresSpace.h>
#include <memory/FreePagesAllocator.h>          // FPA：char 环分配
#include <memory/main_phyaddr_access_window.h>  // PHYACC_VA：内核可写视图
#include <panic.h>
#include <debug/kptrace.h>
#include "log/printk.h"
u16ka i8042_char_event_tail_idx;
u64ka i8042_char_publish_seq;
u64ka i8042_char_drop_count;
const kbd_char_event* i8042_char_ring_readonly_view = nullptr;
// char 订阅队列：指针版（第 2 跳），本体直挂、无句柄/全局表。
// 唤醒方 = char 订阅线程（publish_char_event）；等待方 = i8042_blockable_keyboard_listening。
Ktemplats::locked_list<task*>* i8042_char_buffer_subscriber_queue;

namespace {
// char 环：FPA 分配 4 页（16B × 1024 = 16KB）。i8042_char_ring = 内核可写视图；
// 订阅者走 i8042_char_ring_readonly_view（同一物理页的只读别名）。
constexpr uint32_t i8042_char_ring_bytes = sizeof(kbd_char_event) * i8042_char_buffer_max_size;
static_assert(i8042_char_ring_bytes % 4096 == 0, "i8042 char ring must be page aligned");
kbd_char_event* i8042_char_ring = nullptr;
volatile uint64_t i8042_char_publish_seq_block_token = 0;
spinlock_cpp_t i8042_char_subscriber_init_lock;
uint64_t i8042_char_subscriber_tid = INVALID_TID;

constexpr uint8_t MOD_SHIFT = 1 << 0;
constexpr uint8_t MOD_CAPS = 1 << 3;
constexpr uint8_t MOD_NUM = 1 << 4;

static inline uint16_t ring_next_index(uint16_t idx)
{
    idx++;
    if(idx >= i8042_char_buffer_max_size){
        idx = 0;
    }
    return idx;
}

static inline bool map_non_letter(uint8_t key_code, bool shift, char& out)
{
    switch(key_code){
        case 0x02: out = shift ? '!' : '1'; return true;
        case 0x03: out = shift ? '@' : '2'; return true;
        case 0x04: out = shift ? '#' : '3'; return true;
        case 0x05: out = shift ? '$' : '4'; return true;
        case 0x06: out = shift ? '%' : '5'; return true;
        case 0x07: out = shift ? '^' : '6'; return true;
        case 0x08: out = shift ? '&' : '7'; return true;
        case 0x09: out = shift ? '*' : '8'; return true;
        case 0x0A: out = shift ? '(' : '9'; return true;
        case 0x0B: out = shift ? ')' : '0'; return true;
        case 0x0C: out = shift ? '_' : '-'; return true;
        case 0x0D: out = shift ? '+' : '='; return true;
        case 0x1A: out = shift ? '{' : '['; return true;
        case 0x1B: out = shift ? '}' : ']'; return true;
        case 0x27: out = shift ? ':' : ';'; return true;
        case 0x28: out = shift ? '"' : '\''; return true;
        case 0x29: out = shift ? '~' : '`'; return true;
        case 0x2B: out = shift ? '|' : '\\'; return true;
        case 0x33: out = shift ? '<' : ','; return true;
        case 0x34: out = shift ? '>' : '.'; return true;
        case 0x35: out = shift ? '?' : '/'; return true;
        case 0x39: out = ' '; return true;
        case 0x0F: out = '\t'; return true;
        case 0x1C: out = '\n'; return true;
        case 0x0E: out = '\b'; return true;
        default:
            return false;
    }
}

static inline bool map_letter(uint8_t key_code, bool upper, char& out)
{
    char base = 0;
    switch(key_code){
        case 0x10: base = 'q'; break;
        case 0x11: base = 'w'; break;
        case 0x12: base = 'e'; break;
        case 0x13: base = 'r'; break;
        case 0x14: base = 't'; break;
        case 0x15: base = 'y'; break;
        case 0x16: base = 'u'; break;
        case 0x17: base = 'i'; break;
        case 0x18: base = 'o'; break;
        case 0x19: base = 'p'; break;
        case 0x1E: base = 'a'; break;
        case 0x1F: base = 's'; break;
        case 0x20: base = 'd'; break;
        case 0x21: base = 'f'; break;
        case 0x22: base = 'g'; break;
        case 0x23: base = 'h'; break;
        case 0x24: base = 'j'; break;
        case 0x25: base = 'k'; break;
        case 0x26: base = 'l'; break;
        case 0x2C: base = 'z'; break;
        case 0x2D: base = 'x'; break;
        case 0x2E: base = 'c'; break;
        case 0x2F: base = 'v'; break;
        case 0x30: base = 'b'; break;
        case 0x31: base = 'n'; break;
        case 0x32: base = 'm'; break;
        default:
            return false;
    }
    out = upper ? static_cast<char>(base - ('a' - 'A')) : base;
    return true;
}

static inline bool map_keypad(uint8_t key_code, bool num_lock, char& out)
{
    if(num_lock){
        switch(key_code){
            case 0x52: out = '0'; return true;
            case 0x4F: out = '1'; return true;
            case 0x50: out = '2'; return true;
            case 0x51: out = '3'; return true;
            case 0x4B: out = '4'; return true;
            case 0x4C: out = '5'; return true;
            case 0x4D: out = '6'; return true;
            case 0x47: out = '7'; return true;
            case 0x48: out = '8'; return true;
            case 0x49: out = '9'; return true;
            case 0x53: out = '.'; return true;
            default:
                break;
        }
    }
    switch(key_code){
        case 0x4A: out = '-'; return true;
        case 0x4E: out = '+'; return true;
        case 0x37: out = '*'; return true;
        default:
            return false;
    }
}

static inline bool translate_keyboard_event(
    uint64_t seq,
    const ps_2_keyboard_event& in,
    kbd_char_event& out
)
{
    const uint8_t action = in.action;
    const uint8_t make_code = static_cast<uint8_t>(ps2_key_action::make);
    const uint8_t repeat_code = static_cast<uint8_t>(ps2_key_action::repeat);
    if(action != make_code && action != repeat_code){
        return false;
    }
    const bool is_extended = (in.flags & ps2_event_flag_extended_e0) != 0;
    if(is_extended){
        return false;
    }

    const bool shift = (in.modifiers & MOD_SHIFT) != 0;
    const bool caps = (in.modifiers & MOD_CAPS) != 0;
    const bool num_lock = (in.modifiers & MOD_NUM) != 0;
    char ch = 0;

    const bool upper_letter = shift ^ caps;
    if(!map_letter(in.key_code, upper_letter, ch)){
        if(!map_non_letter(in.key_code, shift, ch)){
            if(!map_keypad(in.key_code, num_lock, ch)){
                return false;
            }
            out.flags = kbd_char_flag_from_keypad;
        }else{
            out.flags = kbd_char_flag_none;
        }
    }else{
        out.flags = kbd_char_flag_none;
    }

    if(action == repeat_code){
        out.flags |= kbd_char_flag_repeat;
    }
    out.ch = ch;
    out.reserved0 = 0;
    out.source_key = static_cast<uint32_t>(in.key_code) |
        (is_extended ? (1u << 8) : 0u);
    out.decisive_event_seq = seq;
    return true;
}

static inline void publish_char_event(const kbd_char_event& input)
{
    kbd_char_event out = input;
    // 生产端不判定溢出（同 i8042.cpp 注释）：publish_seq 是单调游标，不是环下标。
    // 覆盖计数改由消费者侧（read 越界 + 订阅者跳窗）记录。
    const uint16_t tail = i8042_char_event_tail_idx.load(atomic_memory_order::relaxed);
    i8042_char_ring[tail] = out;
    i8042_char_event_tail_idx.store(ring_next_index(tail), atomic_memory_order::release);
    const uint64_t old_seq = i8042_char_publish_seq.add_ka(1, atomic_memory_order::release);
    i8042_char_publish_seq_block_token = old_seq + 1;

    if(GlobalKernelStatus >= SCHEDUL_READY && i8042_char_buffer_subscriber_queue){
        blocked_tasks_clamps_t clamps = {};
        {
            // 两段式：锁内只 pop（与等待侧「判谓词+入队」互斥），出锁再 flush
            spinlock_interrupt_about_guard g(i8042_char_buffer_subscriber_queue->lock);
            bq_pop_all(i8042_char_buffer_subscriber_queue, &clamps);
        }
        bq_flush_pending(&clamps);
    }
}

// char 环准备：FPA 分配 → 内核可写视图（PHYACC_VA）+ 订阅者只读别名（PG_R 重映射同一物理页）
static bool i8042_char_ring_init()
{
    KURD_t alloc_kurd;
    phyaddr_t ring_pbase = FreePagesAllocator::alloc(
        i8042_char_ring_bytes, BUDDY_ALLOC_DEFAULT_FLAG,
        page_state_t::kernel_pinned, alloc_kurd);
    if(ring_pbase == FreePagesAllocator::INVALID_ALLOC_BASE || error_kurd(alloc_kurd)){
        return false;
    }
    i8042_char_ring = (kbd_char_event*)PHYACC_VA(ring_pbase);
    // FPA 页非零初始化：显式归零，保持“未发布槽位为 0”的语义
    for(uint32_t i = 0; i < i8042_char_buffer_max_size; i++){
        i8042_char_ring[i] = kbd_char_event{};
    }

    vm_interval ro_view_interval{
        .vpn = 0,
        .ppn = ring_pbase >> 12,
        .npages = i8042_char_ring_bytes >> 12,
        .access = KspacePageTable::PG_R
    };
    KURD_t ro_map_kurd;
    vaddr_t ro_vbase = Kspace_pinterval_alloc_and_map(ro_view_interval, &ro_map_kurd, "i8042_char_ro_view");
    i8042_char_ring_readonly_view =
        (ro_vbase != 0 && success_all_kurd(ro_map_kurd))
            ? (const kbd_char_event*)ro_vbase
            : i8042_char_ring;
    return true;
}

void* i8042_char_subscriber_main(void* not_use)
{
    (void)not_use;
    uint64_t read_seq = i8042_get_publish_seq();
    while(true){
        uint64_t publish_seq = i8042_get_publish_seq();
        if(read_seq == publish_seq){
            i8042_wait_event(read_seq);
            continue;
        }
        if((publish_seq - read_seq) > i8042_buffer_max_size){
            // 订阅者掉队（未读事件已被 drop-old 覆盖）→ 记一次环覆盖再跳到安全窗口
            i8042_ring_overflow_count.add_ka(1, atomic_memory_order::relaxed);
            read_seq = publish_seq - i8042_buffer_max_size;
        }
        while(read_seq < publish_seq){
            ps_2_keyboard_event key_event{};
            if(i8042_read_event_by_seq(read_seq, &key_event)){
                kbd_char_event char_event{};
                if(translate_keyboard_event(read_seq, key_event, char_event)){
                    publish_char_event(char_event);
                }
            }
            read_seq++;
        }
    }
}
} // namespace

extern "C" bool i8042_char_read_event_by_seq(uint64_t seq, kbd_char_event* out_event)
{
    if(out_event == nullptr){
        return false;
    }
    const kbd_char_event* ring_view =i8042_char_ring;
    while(true){
        const uint64_t publish_seq_before = i8042_char_publish_seq.load(atomic_memory_order::acquire);
        if(seq >= publish_seq_before){
            return false;
        }
        if((publish_seq_before - seq) > i8042_char_buffer_max_size){
            i8042_char_drop_count.add_ka(1, atomic_memory_order::relaxed);   // 消费者侧记一次覆盖
            return false;
        }
        const uint16_t idx = static_cast<uint16_t>(seq % i8042_char_buffer_max_size);
        kbd_char_event candidate = ring_view[idx];
        const uint64_t publish_seq_after = i8042_char_publish_seq.load(atomic_memory_order::acquire);
        if(publish_seq_before != publish_seq_after){
            continue;
        }
        if(seq >= publish_seq_after){
            return false;
        }
        if((publish_seq_after - seq) > i8042_char_buffer_max_size){
            i8042_char_drop_count.add_ka(1, atomic_memory_order::relaxed);   // 读期间被覆盖
            return false;
        }
        *out_event = candidate;
        return true;
    }
}

extern "C" uint64_t i8042_char_get_publish_seq()
{
    return i8042_char_publish_seq.load(atomic_memory_order::acquire);
}

extern "C" void i8042_char_wait_event(uint64_t last_publish_seq)
{
    if(i8042_char_buffer_subscriber_queue == nullptr){
        return;
    }
    // 指针版（第 2 跳）：wait_other —— 等「char 订阅线程发布一条字符」（软件发布语义，
    // 与 analyzed/LED 同判据；设计方 2026-11-06 定：i8042 三队列一律 wait_other）。
    block_if_equal(i8042_char_buffer_subscriber_queue,
                   (uint64_t*)&i8042_char_publish_seq_block_token,
                   last_publish_seq,
                   task::event_type_t::wait_other);
}

extern "C" void i8042_char_subscriber_init()
{
    // 控制器探测/初始化失败（未探测到硬件且非硬性要求）：空转，不建线程/队列，
    // 避免消费者挂在永不推进的 publish_seq 上。
    if(!i8042_present){
        return;
    }
    spinlock_interrupt_about_guard init_guard(i8042_char_subscriber_init_lock);
    if(i8042_char_buffer_subscriber_queue == nullptr){
        // 只 new 本体：不入全局表、无句柄（第 2 跳；句柄系统已于第 4 跳删除）
        i8042_char_buffer_subscriber_queue = new Ktemplats::locked_list<task*>;
    }
    if(i8042_char_ring_readonly_view == nullptr){
        if(!i8042_char_ring_init()){
            return;   // 环分配失败：降级，不建消费线程
        }
    }
    if(i8042_char_subscriber_tid != INVALID_TID){
        return;
    }
    kthread_creating_package pkg = {};
    pkg.func_raw = (uint64_t)i8042_char_subscriber_main;
    pkg.args[0]  = (uint64_t)nullptr;
    pkg.launch_pid = 0;
    pkg.name = "i8042_char_subscriber";
    KURD_t kurd{};
    i8042_char_subscriber_tid = creat_kthread(&pkg, &kurd);
    if(error_kurd(kurd) || i8042_char_subscriber_tid == INVALID_TID){
        i8042_char_subscriber_tid = INVALID_TID;
    }
}

extern "C" void i8042_blockable_keyboard_listening(buff_t* buf)
{
    // 这个接口设计为"只允许在内核线程上下文里阻塞使用"。
    if(!kptrace_current_stack_has_kthread_entry() || buf == nullptr){
        if(buf) buf->len = 0;
        return;
    }

    // 持久化消费者序列号，确保跨调用连续性
    static uint64_t read_seq = 0;

    while(true){
        uint64_t publish_seq = i8042_char_get_publish_seq();
        
        // 首次调用：初始化到当前已发布位置
        if(read_seq == 0){
            read_seq = publish_seq;
        }

        // 等待新数据
        if(read_seq >= publish_seq){
            i8042_char_wait_event(read_seq);
            continue;
        }
        
        // 消费者掉队（未读字符已被覆盖）→ 记一次丢失后跳到安全窗口
        if((publish_seq - read_seq) > i8042_char_buffer_max_size){
            i8042_char_drop_count.add_ka(1, atomic_memory_order::relaxed);
            read_seq = publish_seq - i8042_char_buffer_max_size;
        }

        // 一次性排出所有可用字符到 buf
        buf->len = 0;
        while(read_seq < publish_seq && buf->len < 1024){
            kbd_char_event ev{};
            if(i8042_char_read_event_by_seq(read_seq, &ev)){
                buf->data[buf->len++] = ev.ch;
            }
            read_seq++;
        }

        if(buf->len > 0){
            return;  // 至少有一个字符时返回
        }

        // 所有事件都是无效的（filtered out），继续等
        // 理论上不应进入此分支
    }
}
