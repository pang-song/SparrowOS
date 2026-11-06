#pragma once
#include <stdint.h> 
#include <sys/io.h>
#include "util/OS_utils.h"
#include "abi/os_error_definitions.h"
#include <Scheduler/bq_system.h>
#include <Scheduler/kthread_abi.h>
namespace i8042_regs{
    constexpr uint8_t STATUS_OUT_BUFF_MASK = 0x01;
    constexpr uint8_t STATUS_IN_BUFF_MASK = 0x02;
    constexpr uint8_t STATUS_SYSTEM_FLAG_MASK = 0x1<<2;
    constexpr uint8_t STATUS_IS_COMMAND_MASK = 0x1<<3;
    constexpr uint8_t STATUS_KEYBOARD_ENABLE_MASK = 0x1<<4;
    constexpr uint8_t STATUS_OUT_TIMEOUT_MASK = 0x1<<5;
    constexpr uint8_t STATUS_GET_TIMEOUT_MASK = 0x1<<6;
    constexpr uint8_t STATUS_PARITY_MASK = 0x1<<7;
    constexpr uint8_t CONTROL_KEYBOARD_INTERRUPT_MASK = 0x1<<0;
    constexpr uint8_t CONTROL_MOUSE_INTERRUPT_MASK = 0x1<<1;
    constexpr uint8_t CONTROL_KEYBOARD_DENY_MASK = 0x1<<4;
    constexpr uint8_t CONTROL_MOUSE_DENY_MASK = 0x1<<5;
    constexpr uint8_t CONTROL_XLATE_MASK = 0x1<<6;   // Set2 → Set1 翻译（主机侧始终见 Set1）
}
// i8042 命令/时序（对照 Linux drivers/input/serio/i8042.c）：
//   命令字编码：bit8-11 = 期望读回字节数，bit12-15 = 待写字节数。
namespace i8042_cmd{
    constexpr uint16_t CMD_CTL_RCTR   = 0x0120;   // 读控制寄存器
    constexpr uint16_t CMD_CTL_WCTR   = 0x1060;   // 写控制寄存器
    constexpr uint16_t CMD_CTL_TEST   = 0x01aa;   // 控制器自检 → 期望 0x55
    constexpr uint16_t CMD_KBD_ENABLE = 0x00ae;   // 使能键盘接口
    constexpr uint16_t CMD_KBD_DISABLE= 0x00ad;   // 禁用键盘接口
    constexpr uint8_t  RET_CTL_TEST   = 0x55;
    constexpr uint8_t  RET_ACK        = 0xfa;     // 键盘 ACK
    constexpr uint32_t CTL_TIMEOUT    = 10000;    // 轮询次数上限（Linux I8042_CTL_TIMEOUT）
    constexpr uint32_t CTL_POLL_US    = 50;       // 每次轮询间隔微秒
    constexpr uint8_t  FLUSH_MAX      = 16;       // flush 上限字节（Linux I8042_BUFFER_SIZE）
}
// i8042 控制器探测/初始化（含完整时序）。成功返回默认 KURD；失败返回 error KURD。
// 是否因失败 boot fatal，由调用点按 boot.cfg 的 require.i8042 决定（见 boot/boot_cfg.h）。
KURD_t i8042_init();
// 控制器是否探测/初始化成功（供订阅者空转判断）。
extern bool i8042_present;
// LED 直下发（0xED 序列，ACK 捕获）。返回键盘 ACK 校验是否通过。
bool i8042_set_leds(uint8_t mask);
// 请求一次 LED 更新（线程/IRQ 安全；实际下发由 LED worker 完成）。
void i8042_request_led(uint8_t mask);
// 启动 LED worker（需 SCHEDUL_READY 之后调用，见 kthread_ymir）。
void i8042_led_worker_init();
// LED 可观测计数 / 当前掩码（kshell 诊断用）
extern u64ka i8042_led_ok_count;
extern u64ka i8042_led_fail_count;
extern uint8_t i8042_led_current;
// 二级启动：控制器探测/初始化成功后才起订阅/服务线程（需 SCHEDUL_READY 之后）。
// 内部以 i8042_present 为门：失败则整体降级，不起任何二级线程。
void i8042_post_sched_init();

enum class ps2_key_action : uint8_t {
    make = 1,
    break_ = 2,
    repeat = 3,
    error = 255
};

enum ps2_event_flags : uint16_t {
    ps2_event_flag_none          = 0,
    ps2_event_flag_extended_e0  = 1 << 0,
    ps2_event_flag_synthetic    = 1 << 1,
    ps2_event_flag_overflow_drop= 1 << 2,
    ps2_event_flag_parser_error = 1 << 3
};

struct ps_2_keyboard_event{
    uint8_t key_code;
    uint8_t action;
    uint8_t modifiers;
    uint8_t reserved0;
    uint16_t flags;
    uint16_t reserved1;
    uint64_t timestamp_us;
};
static_assert(sizeof(ps_2_keyboard_event)==16,"ps_2_keyboard_event should be 16 bytes");
constexpr uint16_t i8042_buffer_max_size = 256;
constexpr uint16_t i8042_char_buffer_max_size = 1024;

enum kbd_char_flags : uint16_t {
    kbd_char_flag_none         = 0,
    kbd_char_flag_repeat       = 1 << 0,
    kbd_char_flag_from_keypad  = 1 << 1,
    kbd_char_flag_drop_hint    = 1 << 2
};

struct kbd_char_event {
    char ch;
    uint8_t reserved0;
    uint16_t flags;
    uint32_t source_key;
    uint64_t decisive_event_seq;
};
struct text_input_event{
    uint8_t event_type;//0:普通字符事件；1：文本控制事件（上下左右del,PgUP,PgDn,esc)
    uint8_t reserved0;
    uint16_t data;
    uint64_t decisive_event_seq;
};
static_assert(sizeof(kbd_char_event)==16,"kbd_char_event should be 16 bytes");
static_assert(sizeof(text_input_event)==16,"text_input_event should be 16 bytes");

extern u16ka i8042_event_tail_idx;
extern u64ka i8042_event_publish_seq;
extern u64ka i8042_ring_overflow_count;
extern u64ka i8042_parser_error_count;
extern u64ka i8042_event_generated_count;
extern const ps_2_keyboard_event* i8042_event_ring_readonly_view;
extern u16ka i8042_char_event_tail_idx;
extern u64ka i8042_char_publish_seq;
extern u64ka i8042_char_drop_count;
extern const kbd_char_event* i8042_char_ring_readonly_view;

// 订阅队列（指针版，2026-11-06 第 2 跳）：本体直挂，不入全局容器、无 bq_id_t。
// 等待侧 block_if_equal(q, …, wait_other)，唤醒侧锁内 bq_pop_all → 出锁 flush。
// scancode 队列是死代码（只 new 从未用），随 block_queue 死代码在句柄系统退役跳清除。
extern block_queue* i8042_scancode_buffer_subscriber_queue;
extern Ktemplats::locked_list<task*>* i8042_analyzed_buffer_subscriber_queue;
extern Ktemplats::locked_list<task*>* i8042_char_buffer_subscriber_queue;

extern "C" bool i8042_read_event_by_seq(uint64_t seq, ps_2_keyboard_event* out_event);
extern "C" uint64_t i8042_get_publish_seq();
extern "C" void i8042_wait_event(uint64_t last_publish_seq);
extern "C" bool i8042_char_read_event_by_seq(uint64_t seq, kbd_char_event* out_event);
extern "C" uint64_t i8042_char_get_publish_seq();
extern "C" void i8042_char_wait_event(uint64_t last_publish_seq);
extern "C" void i8042_char_subscriber_init();

typedef struct {
    char data[1024];
    uint16_t len;
} buff_t;

extern "C" void i8042_blockable_keyboard_listening(buff_t* buf);

// ============================================================
// text_input_event 控制事件码
// ============================================================
constexpr uint16_t TEXT_CTRL_UP       = 0x0001;
constexpr uint16_t TEXT_CTRL_DOWN     = 0x0002;
constexpr uint16_t TEXT_CTRL_LEFT     = 0x0003;
constexpr uint16_t TEXT_CTRL_RIGHT    = 0x0004;
constexpr uint16_t TEXT_CTRL_HOME     = 0x0005;
constexpr uint16_t TEXT_CTRL_END      = 0x0006;
constexpr uint16_t TEXT_CTRL_PGUP     = 0x0007;
constexpr uint16_t TEXT_CTRL_PGDN     = 0x0008;
constexpr uint16_t TEXT_CTRL_INSERT   = 0x0009;
constexpr uint16_t TEXT_CTRL_DELETE   = 0x000A;
constexpr uint16_t TEXT_CTRL_ESCAPE   = 0x000B;
constexpr uint16_t TEXT_CTRL_TAB      = 0x000C;
constexpr uint16_t TEXT_CTRL_ENTER    = 0x000D;
constexpr uint16_t TEXT_CTRL_BACKSPACE= 0x000E;

// text_input_event ring 全局变量
extern u16ka text_input_event_tail_idx;
extern u64ka text_input_publish_seq;
extern u64ka text_input_drop_count;
extern const text_input_event* text_input_ring_readonly_view;
// 同 analyzed/char：指针版订阅队列（订阅线程当前未启用——init 在 ymir 里被注释）
extern Ktemplats::locked_list<task*>* text_input_subscribers_queue;

// text_input_event Level 1：单事件
extern "C" bool   text_input_read_event_by_seq(uint64_t seq, text_input_event* out);
extern "C" uint64_t text_input_get_publish_seq();
extern "C" void   text_input_wait_event(uint64_t last_publish_seq);
extern "C" void   text_input_subscriber_init();

// text_input_event Level 2：批量读取
extern "C" uint32_t text_input_batch_read(
    uint64_t start_seq,
    text_input_event* out_events,
    uint32_t max_count);

