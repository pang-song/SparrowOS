#include <arch/x86_64/core_hardwares/i8042.h>
#include <arch/x86_64/core_hardwares/ioapic.h>
#include <arch/x86_64/core_hardwares/DMAR.h>
#include <arch/x86_64/core_hardwares/lapic.h>
#include <arch/x86_64/Interrupt_system/x86_vecs_deliver_mgr.h>
#include <memory/AddresSpace.h>
#include <memory/FreePagesAllocator.h>          // FPA：事件环分配
#include <memory/main_phyaddr_access_window.h>  // PHYACC_VA：内核可写视图
#include <ktime.h>
#include "log/printk.h"
#include <arch/x86_64/cpuid_intel.h>
#include <arch/x86_64/mem_init.h>                        // logical_processor_count
#include <arch/x86_64/Interrupt_system/loacl_processor.h> // g_gs_by_apicid
#include <panic.h>
#include <global_controls.h>
extern "C" char i8042_code_deal;
extern "C" char i8042_fault_deal;

u16ka i8042_event_tail_idx;
u64ka i8042_event_publish_seq;
u64ka i8042_ring_overflow_count;
u64ka i8042_parser_error_count;
u64ka i8042_event_generated_count;
const ps_2_keyboard_event* i8042_event_ring_readonly_view = nullptr;

// file-scope 前向声明（anon namespace 内的锁键触发会调用它；定义在后）
void i8042_request_led(uint8_t mask);

namespace {
// 事件环：FPA 分配一页（16B × 256 = 4096B）。i8042_event_ring = 内核可写视图；
// 订阅者走 i8042_event_ring_readonly_view（同一物理页的只读别名）。
// 两者均在 i8042_init 里填好（早于 IRQ 注册）。
constexpr uint32_t i8042_ring_bytes = sizeof(ps_2_keyboard_event) * i8042_buffer_max_size;
static_assert(i8042_ring_bytes % 4096 == 0, "i8042 event ring must be page aligned");
ps_2_keyboard_event* i8042_event_ring = nullptr;
volatile uint64_t i8042_event_publish_seq_block_token = 0;

constexpr uint8_t MOD_SHIFT = 1 << 0;
constexpr uint8_t MOD_CTRL = 1 << 1;
constexpr uint8_t MOD_ALT = 1 << 2;
constexpr uint8_t MOD_CAPS = 1 << 3;
constexpr uint8_t MOD_NUM = 1 << 4;
constexpr uint8_t MOD_SCROLL = 1 << 5;

struct keyboard_parser_state {
    bool e0_prefix_pending;
    uint8_t e1_expected_index;
};

keyboard_parser_state parser_state{false, 0};
uint8_t keyboard_modifiers = 0;
uint8_t key_down_state[256] = {0};
constexpr uint8_t pause_sequence_after_e1[5] = {0x1D, 0x45, 0xE1, 0x9D, 0xC5};

static inline uint16_t ring_next_index(uint16_t idx)
{
    idx++;
    if(idx >= i8042_buffer_max_size){
        idx = 0;
    }
    return idx;
}

// LED 位图（0xED 字节）：bit0=Scroll, bit1=Num, bit2=Caps（与 led_status union 一致）
static inline uint8_t led_mask_from_mods()
{
    uint8_t m = 0;
    if(keyboard_modifiers & MOD_SCROLL) m |= 0x01;
    if(keyboard_modifiers & MOD_NUM)    m |= 0x02;
    if(keyboard_modifiers & MOD_CAPS)   m |= 0x04;
    return m;
}

static inline void apply_key_state_to_modifiers(uint8_t key_code, bool is_break, uint16_t flags)
{
    const bool is_extended = (flags & ps2_event_flag_extended_e0) != 0;
    switch(key_code){
        case 0x2A:
        case 0x36:
        {
            if(is_break){
                keyboard_modifiers &= ~MOD_SHIFT;
            }else{
                keyboard_modifiers |= MOD_SHIFT;
            }
            break;
        }
        case 0x1D:
        {
            if(is_break){
                keyboard_modifiers &= ~MOD_CTRL;
            }else{
                keyboard_modifiers |= MOD_CTRL;
            }
            break;
        }
        case 0x38:
        {
            if(is_break){
                keyboard_modifiers &= ~MOD_ALT;
            }else{
                keyboard_modifiers |= MOD_ALT;
            }
            break;
        }
        case 0x3A:
        {
            if(!is_break && !is_extended){
                keyboard_modifiers ^= MOD_CAPS;
                i8042_request_led(led_mask_from_mods());   // Caps 灯跟随
            }
            break;
        }
        case 0x45:
        {
            if(!is_break && (flags & ps2_event_flag_synthetic) == 0){
                keyboard_modifiers ^= MOD_NUM;
                i8042_request_led(led_mask_from_mods());   // Num 灯跟随
            }
            break;
        }
        case 0x46:
        {
            if(!is_break && !is_extended){
                keyboard_modifiers ^= MOD_SCROLL;
                i8042_request_led(led_mask_from_mods());   // Scroll 灯跟随
            }
            break;
        }
        default:
            break;
    }
}

static inline void publish_event(uint8_t key_code, uint8_t action, uint16_t flags)
{
    ps_2_keyboard_event event{};
    const uint8_t make_code = static_cast<uint8_t>(ps2_key_action::make);
    const uint8_t break_code = static_cast<uint8_t>(ps2_key_action::break_);
    if(action == make_code || action == break_code){
        const bool is_break = (action == break_code);
        apply_key_state_to_modifiers(key_code, is_break, flags);
    }
    event.key_code = key_code;
    event.action = action;
    event.modifiers = keyboard_modifiers;
    event.flags = flags;
    // 生产端只发布，不判定溢出：publish_seq 是单调订阅游标（不是环下标），环靠
    // tail % capacity 回绕，单生产者无从得知最慢消费者的落后量（多订阅者各有本地
    // read_seq）。旧实现拿 publish_seq >= capacity 当“环已满”，会在第 257 个事件起
    // 把每个事件永久误标 overflow_drop（“pub 接近 256 准时溢出”的根因——把游标当
    // 成了下标，等于假设序号不单调、没有回绕）。溢出按 §5.2 由消费者自测：
    // (publish_seq - read_seq) > capacity 时记录一次覆盖，见 i8042_read_event_by_seq。
    event.timestamp_us = ktime::get_microsecond_stamp();
    uint16_t tail = i8042_event_tail_idx.load(atomic_memory_order::relaxed);
    i8042_event_ring[tail] = event;
    i8042_event_tail_idx.store(ring_next_index(tail), atomic_memory_order::release);
    uint64_t old_seq = i8042_event_publish_seq.add_ka(1, atomic_memory_order::release);
    i8042_event_publish_seq_block_token = old_seq + 1;
    i8042_event_generated_count.add_ka(1, atomic_memory_order::relaxed);

    if(GlobalKernelStatus >= SCHEDUL_READY && i8042_analyzed_buffer_subscriber_queue){
        blocked_tasks_clamps_t clamps = {};
        {
            // 真 IRQ 上下文两段式（第 2 跳）：锁内只 pop，出锁再 flush。
            // 与等待侧（i8042_wait_event → block_if_equal 的「判谓词+入队」）互斥，
            // 这是无超时兜底下防丢唤醒的唯一防线（见 Scheduler/wait_queue.h 头注）。
            spinlock_interrupt_about_guard g(i8042_analyzed_buffer_subscriber_queue->lock);
            bq_pop_all(i8042_analyzed_buffer_subscriber_queue, &clamps);
        }
        bq_flush_pending(&clamps);
    }
}

static inline void handle_parser_error(uint8_t key_code)
{
    parser_state.e0_prefix_pending = false;
    parser_state.e1_expected_index = 0;
    i8042_parser_error_count.add_ka(1, atomic_memory_order::relaxed);
    publish_event(
        key_code,
        static_cast<uint8_t>(ps2_key_action::error),
        ps2_event_flag_parser_error
    );
}

static inline void feed_scancode_byte(uint8_t byte)
{
    if(byte == 0xFA || byte == 0xFE || byte == 0x00){
        return;
    }

    if(parser_state.e1_expected_index != 0){
        const uint8_t expect = pause_sequence_after_e1[parser_state.e1_expected_index - 1];
        if(byte != expect){
            handle_parser_error(byte);
            return;
        }
        parser_state.e1_expected_index++;
        if(parser_state.e1_expected_index == 6){
            parser_state.e1_expected_index = 0;
            publish_event(
                0x45,
                static_cast<uint8_t>(ps2_key_action::make),
                ps2_event_flag_synthetic
            );
        }
        return;
    }

    if(byte == 0xE1){
        parser_state.e1_expected_index = 1;
        parser_state.e0_prefix_pending = false;
        return;
    }

    if(byte == 0xE0){
        if(parser_state.e0_prefix_pending){
            handle_parser_error(byte);
            return;
        }
        parser_state.e0_prefix_pending = true;
        return;
    }

    uint16_t flags = ps2_event_flag_none;
    if(parser_state.e0_prefix_pending){
        flags |= ps2_event_flag_extended_e0;
        parser_state.e0_prefix_pending = false;
    }
    const bool is_break = (byte & 0x80) != 0;
    const uint8_t key_code = byte & 0x7F;
    const uint8_t key_index = static_cast<uint8_t>(key_code | ((flags & ps2_event_flag_extended_e0) ? 0x80 : 0x00));

    uint8_t action = static_cast<uint8_t>(ps2_key_action::make);
    if(is_break){
        action = static_cast<uint8_t>(ps2_key_action::break_);
        key_down_state[key_index] = 0;
    }else{
        if(key_down_state[key_index] != 0){
            action = static_cast<uint8_t>(ps2_key_action::repeat);
        }else{
            key_down_state[key_index] = 1;
        }
    }

    publish_event(
        key_code,
        action,
        flags
    );
}
} // namespace

union led_status {
    uint8_t raw;
    struct {
        uint8_t scrolllock:1;
        uint8_t numlock:1;
        uint8_t capslock:1;
        uint8_t res:5;
    }field;
};
// analyzed 订阅队列：指针版（第 2 跳）。真 IRQ 上下文（publish_event）唤醒，
// 等待侧是 char/text 订阅线程 —— 无句柄、不入全局容器。
// （同批的 scancode 队列是从未使用的死代码，2026-11-06 第 4 跳随句柄系统删除。）
task_wait_queue* i8042_analyzed_buffer_subscriber_queue;
led_status key_board_led;
bool i8042_controller_ok = false; // 控制器自检/CTR 初始化成功（诊断用）
bool i8042_present = false;       // 完整管线就绪：环、队列、IRQ 已注册（消费者/前端判据）
uint32_t i8042_irq_target_pid = 0xFFFFFFFF;    // IRQ1 目标 processor_id（诊断）
uint32_t i8042_irq_target_apicid = 0xFFFFFFFF; // IRQ1 目标 x2APIC ID（诊断）
uint32_t i8042_irq_vec = 0xFF;                 // 分配到的向量（诊断）
// LED 可观测计数（kshell 诊断用）
u64ka i8042_led_ok_count;     // i8042_set_leds 成功次数（ACK 校验通过）
u64ka i8042_led_fail_count;   // i8042_set_leds 失败次数
uint8_t i8042_led_current = 0; // 最近一次成功下发的 LED 掩码

// ── LED/键盘命令通道：写 0x60 后键盘 ACK 会经 IRQ 回来，必须先“接管”该字节，
//    否则会被中断入口当扫描码吞掉（学 Linux i8042_suppress_kbd_ack）。──
//   IRQ 目标核与命令方线程（kshell / LED worker）不在同一核：共享量必须原子化。
//   release/acquire 配对保证「capture 置位」先于写端口、「slot 写入」先于 received。
static u32ka          i8042_ack_capture_active;
static u8ka           i8042_ack_slot;
static u32ka          i8042_ack_received;
static u32ka          i8042_led_busy;             // LED 下发并发护栏（cmpxchg 0→1）

// ── LED 子系统：延迟请求 + worker 唤醒（IRQ 只置位，实际下发在线程做）──
// 队列本体直挂：不入任何全局表、无句柄可传。
// 指针版 block_if_equal 的 arg0 就是它，等待侧与唤醒侧共用这同一把 lock。
static task_wait_queue* i8042_led_subscriber_queue = nullptr;
static u64ka         i8042_led_publish_seq;      // 请求计数（原子，与事件环同型）
static volatile uint64_t i8042_led_seq_block_token = 0;
static u8ka              i8042_led_pending_mask;
static u32ka             i8042_led_dirty;
static uint64_t          i8042_led_tid = INVALID_TID;
static spinlock_cpp_t    i8042_led_init_lock;

// ── L0 端口原语：带超时的双向等待（对照 Linux i8042_wait_read/write）──
static bool i8042_wait_write(){          // 等输入缓冲清空（IBF=0），可写
    for(uint32_t i=0;i<i8042_cmd::CTL_TIMEOUT;i++){
        if(!(inb(0x64) & i8042_regs::STATUS_IN_BUFF_MASK)) return true;
        ktime::microsecond_polling(i8042_cmd::CTL_POLL_US);
    }
    return false;
}
static bool i8042_wait_read(){           // 等输出缓冲就绪（OBF=1），可读
    for(uint32_t i=0;i<i8042_cmd::CTL_TIMEOUT;i++){
        if(inb(0x64) & i8042_regs::STATUS_OUT_BUFF_MASK) return true;
        ktime::microsecond_polling(i8042_cmd::CTL_POLL_US);
    }
    return false;
}
// ── L1 命令引擎：写命令口 0x64，读/写字节走数据口 0x60（同 Linux 命令字编码）──
static bool i8042_command(uint8_t* param, uint16_t command){
    if(!i8042_wait_write()) return false;
    outb((uint8_t)(command & 0xff), 0x64);
    const uint32_t write_n = (command >> 12) & 0xf;
    const uint32_t read_n  = (command >> 8)  & 0xf;
    for(uint32_t i=0;i<write_n;i++){
        if(!i8042_wait_write()) return false;
        outb(param[i], 0x60);
    }
    for(uint32_t i=0;i<read_n;i++){
        if(!i8042_wait_read()) return false;
        param[i] = inb(0x60);
    }
    return true;
}
// 冲刷控制器输入/输出缓冲（对照 Linux i8042_flush）
static bool i8042_flush(){
    uint32_t count = 0;
    for(;;){
        uint8_t status = inb(0x64);
        if(!(status & i8042_regs::STATUS_OUT_BUFF_MASK)) return true;   // 输出缓冲已空 → 冲净
        if(count++ >= i8042_cmd::FLUSH_MAX) return false;               // 上限 16 字节：超了判控制器异常（Linux I8042_BUFFER_SIZE 语义）
        ktime::microsecond_polling(i8042_cmd::CTL_POLL_US);
        (void)inb(0x60);                                                // 丢一个字节
    }
}
// 控制器自检（对照 Linux i8042_controller_selftest）：0xAA → 期望 0x55，重试 5 次
static bool i8042_controller_selftest(){
    for(int i=0;i<5;i++){
        uint8_t param = 0;
        if(!i8042_command(&param, i8042_cmd::CMD_CTL_TEST)) return false;
        if(param == i8042_cmd::RET_CTL_TEST) return true;
        ktime::microsecond_polling(1000);
    }
    return false;
}
// 控制器初始化（对照 Linux i8042_controller_init）：
//   稳定读 CTR → 禁键盘口/中断 → 强制 XLATE=1（主机侧始终见 Set1）→ 回写 → flush → 使能键盘口
static bool i8042_controller_init(){
    uint8_t ctr[2]; int n = 0;
    do{
        if(n >= 10) return false;                 // CTR 读不稳定
        if(n != 0) ktime::microsecond_polling(i8042_cmd::CTL_POLL_US);
        if(!i8042_command(&ctr[n++ % 2], i8042_cmd::CMD_CTL_RCTR)) return false;
    }while(n < 2 || ctr[0] != ctr[1]);

    uint8_t c = ctr[0];
    c |=  i8042_regs::CONTROL_KEYBOARD_DENY_MASK;      // 禁键盘口
    c &= ~i8042_regs::CONTROL_KEYBOARD_INTERRUPT_MASK; // 关键盘中断
    c |=  i8042_regs::CONTROL_XLATE_MASK;              // ★ 强制翻译：主机侧永远 Set1
    if(!i8042_command(&c, i8042_cmd::CMD_CTL_WCTR)) return false;
    (void)i8042_flush();

    c &= ~i8042_regs::CONTROL_KEYBOARD_DENY_MASK;      // 使能键盘口
    c |=  i8042_regs::CONTROL_KEYBOARD_INTERRUPT_MASK; // 开键盘中断
    if(!i8042_command(&c, i8042_cmd::CMD_CTL_WCTR)) return false;
    return true;
}
static KURD_t i8042_fail(){
    return KURD_t(result_code::FAIL, 0, module_code::DEVICES_CORE, 0, 0,
                  level_code::ERROR, err_domain::CORE_MODULE);
}
// 向键盘发一个字节并等 ACK（0xFE=NAK 重发，最多 3 次）。ACK 由中断入口捕获到 slot。
static bool i8042_kbd_send_wait_ack(uint8_t byte){
    for(int retry=0; retry<3; retry++){
        i8042_ack_received.store(0, atomic_memory_order::relaxed);
        if(!i8042_wait_write()) return false;
        outb(byte, 0x60);
        for(uint32_t i=0;i<i8042_cmd::CTL_TIMEOUT;i++){
            if(i8042_ack_received.load(atomic_memory_order::acquire)){
                if(i8042_ack_slot.load(atomic_memory_order::relaxed) == i8042_cmd::RET_ACK) return true;
                break;                        // NAK/其它 → 重发当前字节
            }
            ktime::microsecond_polling(i8042_cmd::CTL_POLL_US);
        }
    }
    return false;
}
// LED 直下发：0xED + mask（全程 ACK 捕获，避免中断入口抢走 ACK）
bool i8042_set_leds(uint8_t mask){
    if(!i8042_present) return false;
    uint32_t expected = 0;
    // 非阻塞并发护栏（worker 与 kshell 可能并发）：0→1 抢到才继续，忙则直接放弃。
    if(!i8042_led_busy.cmpxchg_strong(expected, 1,
                                      atomic_memory_order::acquire,
                                      atomic_memory_order::relaxed)) return false;
    i8042_ack_capture_active.store(1, atomic_memory_order::release);
    const bool ok = i8042_kbd_send_wait_ack(0xED) && i8042_kbd_send_wait_ack(mask);
    i8042_ack_capture_active.store(0, atomic_memory_order::release);
    i8042_led_busy.store(0, atomic_memory_order::release);
    if(ok){ i8042_led_ok_count.add_ka(1, atomic_memory_order::relaxed); i8042_led_current = mask; }
    else  { i8042_led_fail_count.add_ka(1, atomic_memory_order::relaxed); }
    return ok;
}
// 请求一次 LED 更新（IRQ/线程安全）：只置位并唤醒 worker，实际下发在线程做
void i8042_request_led(uint8_t mask){
    i8042_led_pending_mask.store(mask, atomic_memory_order::relaxed);
    i8042_led_dirty.store(1, atomic_memory_order::release);
    const uint64_t old_seq = i8042_led_publish_seq.add_ka(1, atomic_memory_order::release);
    i8042_led_seq_block_token = old_seq + 1;
    if(GlobalKernelStatus >= SCHEDUL_READY && i8042_led_subscriber_queue){
        blocked_tasks_clamps_t clamps = {};
        {
            // 两段式：锁内只 pop（与等待侧的「判谓词+入队」互斥），出锁再 flush
            spinlock_interrupt_about_guard g(i8042_led_subscriber_queue->lock);
            bq_pop_all(i8042_led_subscriber_queue, &clamps);
        }
        bq_flush_pending(&clamps);
    }
}
// LED worker：等待请求 → 下发（线程上下文，可阻塞等 ACK）
static void* i8042_led_worker_main(void* not_use){
    (void)not_use;
    // 入口 seen=0：worker 启动前（IRQ 已开）产生的第一次请求 seq 不会被跳过。
    uint64_t seen = 0;
    while(true){
        const uint64_t cur = i8042_led_publish_seq.load(atomic_memory_order::acquire);
        if(seen == cur){
            if(i8042_led_subscriber_queue){
                // 第 4 参 wait_type：等的是「别的上下文发布一次 LED 请求」，
                // 不是外设 IO 完成 → wait_other（记入 accumulates_bank[wait_other]）。
                block_if_equal(i8042_led_subscriber_queue,
                               (uint64_t*)&i8042_led_seq_block_token, seen,
                               task::event_type_t::wait_other);
            } else {
                kthread_sleep_hres(1000000);
            }
            continue;
        }
        seen = cur;
        if(i8042_led_dirty.load(atomic_memory_order::acquire)){
            i8042_led_dirty.store(0, atomic_memory_order::relaxed);
            key_board_led.raw = i8042_led_pending_mask.load(atomic_memory_order::relaxed);
            i8042_set_leds(key_board_led.raw);
        }
    }
    return nullptr;
}
void i8042_led_worker_init(){
    if(!i8042_present) return;
    spinlock_interrupt_about_guard init_guard(i8042_led_init_lock);
    if(i8042_led_subscriber_queue == nullptr){
        // 队列本体直挂，无句柄、不进任何全局表。
        // 本路径**无超时兜底**（2026-11-06 决策）：唤醒只由 i8042_request_led
        // 的 pop+flush 一条路负责，丢了就是永久挂起，防线在 CI。
        i8042_led_subscriber_queue = new task_wait_queue;
    }
    if(i8042_led_tid != INVALID_TID) return;
    kthread_creating_package pkg = {};
    pkg.func_raw = (uint64_t)i8042_led_worker_main;
    pkg.args[0]  = (uint64_t)nullptr;
    pkg.launch_pid = 0;
    pkg.name = "i8042_led";
    int spawn_rc = 0;
    i8042_led_tid = creat_kthread(&pkg, &spawn_rc);
    if(spawn_rc < 0 || i8042_led_tid == INVALID_TID){
        i8042_led_tid = INVALID_TID;
    }
}
extern "C" uint64_t i8042_cpp_enter(interrupt_token_t* token){
    (void)token;  // i8042 为单例设备，不需要 token_private 识别
    // 中断入口状态检查：只取真正的键盘数据，丢掉奇偶/超时异常帧
    uint8_t status = inb(0x64);
    if(!(status & i8042_regs::STATUS_OUT_BUFF_MASK)) return 0;   // OBF 未置：无数据
    uint8_t data = inb(0x60);
    if(status & (i8042_regs::STATUS_PARITY_MASK | i8042_regs::STATUS_GET_TIMEOUT_MASK)){
        i8042_parser_error_count.add_ka(1, atomic_memory_order::relaxed);
        return 0;
    }
    if(i8042_ack_capture_active.load(atomic_memory_order::acquire)){
        i8042_ack_slot.store(data, atomic_memory_order::relaxed);   // 先写 slot
        i8042_ack_received.store(1, atomic_memory_order::release);  // 再发 received
        return 0;
    }
    feed_scancode_byte(data);
    return 0;
}

extern "C" bool i8042_read_event_by_seq(uint64_t seq, ps_2_keyboard_event* out_event)
{
    if(out_event==nullptr){
        return false;
    }
    const ps_2_keyboard_event* ring_view =
        //(i8042_event_ring_readonly_view != nullptr) ? i8042_event_ring_readonly_view : i8042_event_ring;
        i8042_event_ring;
    while(true){
        const uint64_t publish_seq_before = i8042_event_publish_seq.load(atomic_memory_order::acquire);
        if(seq >= publish_seq_before){
            return false;
        }
        if((publish_seq_before - seq) > i8042_buffer_max_size){
            // 该 seq 已被后续发布覆盖（drop-old）→ 消费者侧记一次环覆盖（§5.2）
            i8042_ring_overflow_count.add_ka(1, atomic_memory_order::relaxed);
            return false;
        }
        const uint16_t idx = static_cast<uint16_t>(seq % i8042_buffer_max_size);
        ps_2_keyboard_event candidate = ring_view[idx];
        const uint64_t publish_seq_after = i8042_event_publish_seq.load(atomic_memory_order::acquire);
        if(publish_seq_before != publish_seq_after){
            continue;
        }
        if(seq >= publish_seq_after){
            return false;
        }
        if((publish_seq_after - seq) > i8042_buffer_max_size){
            i8042_ring_overflow_count.add_ka(1, atomic_memory_order::relaxed);   // 读期间被覆盖
            return false;
        }
        *out_event = candidate;
        return true;
    }
}

extern "C" uint64_t i8042_get_publish_seq()
{
    return i8042_event_publish_seq.load(atomic_memory_order::acquire);
}

extern "C" void i8042_wait_event(uint64_t last_publish_seq)
{
    if(i8042_analyzed_buffer_subscriber_queue==nullptr){
        return;
    }
    // 指针版（第 2 跳）：arg0 = 队列本体；wait_type = wait_other ——
    // 等的是「中断上下文发布一条解析后事件」（软件发布语义，与 LED 同类判据：
    // 不是提交出去的 IO 的完成，NVMe 才是 wait_io）。设计方 2026-11-06 拍板：
    // i8042 三个订阅队列（analyzed/char/text）一律 wait_other。
    block_if_equal(i8042_analyzed_buffer_subscriber_queue,
                   (uint64_t*)&i8042_event_publish_seq_block_token,
                   last_publish_seq,
                   task::event_type_t::wait_other);
}

// ── IRQ 目标选择：确定性轮转，优先非 BSP（1,2,...,n-1,0）──
// IOAPIC RTE 的 destination 只有 8 bit；x2APIC ID > 255 的 CPU 无法直接投递。
// tran_get_x2apic_id() 对未初始化 GS 槽会读出 0（伪装成 APIC 0），必须用
// tran_get_processor_id(apicid) == p 反查确认。
static bool i8042_pick_irq_target(uint32_t* out_pid, uint32_t* out_apicid){
    const uint32_t n = logical_processor_count;
    if(n == 0) return false;
    const uint32_t turn =
        __atomic_fetch_add(&legacy_rotate_interrupt_alloc_id, 1, __ATOMIC_RELAXED);
    for(uint32_t i = 0; i < n; i++){
        uint32_t p;
        if(n == 1){
            p = 0;
        } else if(i == n - 1){
            p = 0;                                    // BSP 兜底放最后
        } else {
            p = ((turn + i) % (n - 1)) + 1;           // 1..n-1 轮转
        }
        const uint32_t apicid = tran_get_x2apic_id(p);
        if(apicid == 0xFFFFFFFFu || apicid > 0xFFu) continue;
        if(tran_get_processor_id(apicid) != p) continue;
        if(g_gs_by_apicid[apicid] == nullptr) continue;
        *out_pid = p;
        *out_apicid = apicid;
        return true;
    }
    return false;
}

// ── 一次性业务初始化（第 2 跳：搬进 kthread，由 ymir spawn/观察）──
// 顺序必须遵守：控制器 → 环 → 订阅队列 → 向量/RTE → i8042_present → 初始 LED → worker。
// RTE 在环、队列、present 就绪前不得让中断进入；初始 LED 必须在 spawn worker 之前。
static KURD_t i8042_bringup_once(){
    // 1) 完整控制器初始化时序（自检 / CTR 稳定读写 / 强制 XLATE / flush）
    if(!i8042_flush() || !i8042_controller_selftest() || !i8042_controller_init()){
        return i8042_fail();
    }
    i8042_controller_ok = true;

    // 2) 事件环：FPA 分配一页（物理基址由分配器直接给出，省去对 .bss 符号做 v→p 反查）
    //   · 内核可写视图：内核直映射窗口（PHYACC_VA）
    //   · 订阅者只读别名：Kspace_pinterval_alloc_and_map（PG_R）重映射同一物理页
    KURD_t ring_alloc_kurd;
    phyaddr_t ring_pbase = FreePagesAllocator::alloc(
        i8042_ring_bytes, BUDDY_ALLOC_DEFAULT_FLAG,
        page_state_t::kernel_pinned, ring_alloc_kurd);
    if(ring_pbase == FreePagesAllocator::INVALID_ALLOC_BASE || error_kurd(ring_alloc_kurd)){
        return i8042_fail();
    }
    i8042_event_ring = (ps_2_keyboard_event*)PHYACC_VA(ring_pbase);
    // FPA 页非零初始化（旧 .bss 数组是零）：显式归零，保持“未发布槽位为 0”的语义
    for(uint32_t i = 0; i < i8042_buffer_max_size; i++){
        i8042_event_ring[i] = ps_2_keyboard_event{};
    }

    vm_interval ro_view_interval{
        .vpn = 0,
        .ppn = ring_pbase >> 12,
        .npages = i8042_ring_bytes >> 12,
        .access = KspacePageTable::PG_R
    };
    KURD_t ro_map_kurd;
    vaddr_t ro_vbase = Kspace_pinterval_alloc_and_map(ro_view_interval, &ro_map_kurd, "i8042_ro_view");
    i8042_event_ring_readonly_view =
        (ro_vbase != 0 && success_all_kurd(ro_map_kurd))
            ? (const ps_2_keyboard_event*)ro_vbase
            : i8042_event_ring;

    // 3) analyzed 订阅队列：必须在 RTE 解掩码之前建好，中断进来才有唤醒目标。
    //    队列本体直挂：不入全局容器、不需要句柄（第 2 跳起）。
    if(i8042_analyzed_buffer_subscriber_queue == nullptr){
        i8042_analyzed_buffer_subscriber_queue = new task_wait_queue;
    }

    // 4) 选 IRQ 目标 CPU（确定性轮转，优先非 BSP）并分配向量到目标核 token 表。
    //    bring-up 线程不 pin，不能用 fast_get_processor_id() 当作目标核。
    uint32_t target_pid = 0;
    uint32_t target_apicid = 0;
    if(!i8042_pick_irq_target(&target_pid, &target_apicid)){
        pr_warn("[i8042] no usable IRQ target CPU (x2APIC id must fit 8 bits); degraded\n");
        return i8042_fail();
    }
    interrupt_token_t token = { 0, 0, i8042_cpp_enter };
    // i8042 是单例设备, token_private 保持 0
    KURD_t vec_kurd;
    uint8_t vec = out_interrupt_vec_alloc_by_apicid(&token, target_apicid, &vec_kurd);
    if(vec == 0xff || error_kurd(vec_kurd)){
        pr_warn("[i8042] irq vector alloc failed (apicid=%u); degraded\n",
                (unsigned)target_apicid);
        return i8042_fail();
    }

    // 5) IOAPIC RTE（最后才解掩码）。注册失败要回收向量再降级，
    //    不能让「向量已分配、RTE 未挂」的半成品留在目标核 token 表里。
    ioapic_driver::compact_flag flag={
        .vec=vec,
        .trigger_mode=0,
        .polarity=0
    };
    flag.target_apicid=(uint8_t)target_apicid;
    KURD_t kurd=main_router->irq_regist(1,flag);
    if(error_kurd(kurd)){
        KURD_t free_kurd = out_interrupt_vec_free(vec, target_pid);
        if(error_kurd(free_kurd)){
            pr_warn("[i8042] vector free failed after RTE error\n");
        }
        pr_warn("[i8042] IOAPIC RTE registration failed; degraded\n");
        return i8042_fail();
    }

    i8042_irq_target_pid = target_pid;
    i8042_irq_target_apicid = target_apicid;
    i8042_irq_vec = vec;
    pr_info("[i8042] irq=1 vec=%u cpu=%u apicid=%u\n",
            (unsigned)vec, (unsigned)target_pid, (unsigned)target_apicid);

    // 6) 完整管线就绪：消费者从现在起可认为键盘可用
    i8042_present = true;

    // 7) 开机 LED 全灭（best-effort；失败只记日志，不回滚 present）
    key_board_led.raw=0;
    i8042_set_leds(key_board_led.raw);

    // 8) 常驻 LED worker（不 pin；入口 seen=0）
    i8042_led_worker_init();
    return KURD_t();
}

static void* i8042_bringup_main(void* not_use){
    (void)not_use;
    KURD_t kurd = i8042_bringup_once();
    return (void*)kurd_get_raw(kurd);   // 由 allkthread_true_enter 存入 priv_ctx.rdi，供 zombie_observe 读取
}

uint64_t i8042_spawn_bringup(){
    kthread_creating_package pkg = {};
    pkg.func_raw   = (uint64_t)i8042_bringup_main;
    pkg.args[0]    = (uint64_t)nullptr;
    pkg.launch_pid = 0;     // 仅初始落点（BSP），不代表 pin
    pkg.affinity   = 0;     // 允许迁移：bring-up 与 LED worker 都不 pin
    pkg.name       = "i8042_bringup";
    int spawn_rc = 0;
    uint64_t tid = creat_kthread(&pkg, &spawn_rc);
    if(spawn_rc < 0 || tid == INVALID_TID){
        return INVALID_TID;
    }
    return tid;
}

void i8042_wait_bringup(uint64_t tid){
    if(tid == INVALID_TID){
        pr_warn("[i8042] bringup spawn failed; degraded\n");
        return;
    }
    zombie_observe_results_t zr;
    uint64_t raw = 0;
    do {
        (void)zombie_observe(tid, &zr, &raw);
    } while(zr == ZOMBIE_ALIVE);

    if(zr == ZOMBIE_TID_NOT_FOUND){
        pr_warn("[i8042] bringup task vanished; degraded\n");
        return;
    }

    if(error_kurd(raw_analyze(raw))){
        pr_warn("[i8042] bringup failed; degraded\n");
    } else {
        pr_info("[i8042] bringup done (controller_ok=%u ready=%u)\n",
                (unsigned)i8042_controller_ok, (unsigned)i8042_present);
    }

    int rel_rc = release_kthread(tid);
    if(rel_rc < 0){
        pr_warn("[i8042] release_kthread(%llu) failed rc=%d\n",
                (unsigned long long)tid, rel_rc);
    }
}
