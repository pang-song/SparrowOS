#pragma once
#include <stdint.h> 
#include "arch/x86_64/port_io.h"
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
// i8042 业务初始化（控制器、事件环、订阅队列、IRQ、初始 LED、LED worker）
// 已后移为一个一次性 kthread，由 ymir 在调度器就绪后 spawn 并观察 zombie。
// 失败一律降级（i8042_present 保持 false），不再由 boot.cfg 的 require.i8042 触发 fatal。
// 返回 bring-up 线程 tid；spawn 失败返回 INVALID_TID。
uint64_t i8042_spawn_bringup();
// 等待 bring-up 线程变 zombie、判成败、收尸。失败只打日志，不 fatal。
void i8042_wait_bringup(uint64_t tid);
// 控制器自检/CTR 初始化是否成功（诊断用；i8042_present 表示完整管线就绪）。
extern bool i8042_controller_ok;
// 完整管线是否就绪（环、队列、IRQ 已注册）。供订阅者/前端空转判断。
extern bool i8042_present;
// IRQ1 落点（诊断用；0xFFFFFFFF = 未定）。确定性轮转选出的目标 CPU / x2APIC ID / 向量。
extern uint32_t i8042_irq_target_pid;
extern uint32_t i8042_irq_target_apicid;
extern uint32_t i8042_irq_vec;
// LED 直下发（0xED 序列，ACK 捕获）。返回键盘 ACK 校验是否通过。
bool i8042_set_leds(uint8_t mask);
// 请求一次 LED 更新（线程/IRQ 安全；实际下发由 LED worker 完成）。
void i8042_request_led(uint8_t mask);
// 启动 LED worker（内部由 bring-up 线程在完整管线就绪后调用）。
void i8042_led_worker_init();
// LED 可观测计数 / 当前掩码（kshell 诊断用）
extern u64ka i8042_led_ok_count;
extern u64ka i8042_led_fail_count;
extern uint8_t i8042_led_current;
// （char / text_input 两条订阅管线已删除：键盘输入由 kshell 前端直接消费 ps/2 原始环。）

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

extern u16ka i8042_event_tail_idx;
extern u64ka i8042_event_publish_seq;
extern u64ka i8042_ring_overflow_count;
extern u64ka i8042_parser_error_count;
extern u64ka i8042_event_generated_count;
extern const ps_2_keyboard_event* i8042_event_ring_readonly_view;

// 订阅队列（指针版，2026-11-06 第 2 跳）：本体直挂，不入全局容器、无句柄。
// 等待侧 block_if_equal(q, …, wait_other)，唤醒侧锁内 bq_pop_all → 出锁 flush。
// scancode 队列（只 new 从未用）已随句柄系统在 2026-11-06 第 4 跳删除。
extern task_wait_queue* i8042_analyzed_buffer_subscriber_queue;

extern "C" bool i8042_read_event_by_seq(uint64_t seq, ps_2_keyboard_event* out_event);
extern "C" uint64_t i8042_get_publish_seq();
extern "C" void i8042_wait_event(uint64_t last_publish_seq);

