#include "console/textConsole.h"
#include "util/OS_utils.h"
#include "memory/FreePagesAllocator.h"
#include "16x32AsciiCharacterBitmapSet.h"
#include "log/kout.h"
#include "Scheduler/kthread_abi.h"
#include "arch/x86_64/cpuid_intel.h"
#include "panic.h"
namespace {
static void textconsole_backend_write(const char* buf, uint64_t len)
{
    if (!buf || len == 0) return;
    for (uint64_t i = 0; i < len; ++i) {
        textconsole_GoP::PutChar(buf[i]);
    }
}

static void textconsole_backend_running_write(const char* buf, uint64_t len)
{
    if (!buf || len == 0) return;
    textconsole_GoP::RuntimeSubmitString(buf, len, false);
}

static void textconsole_backend_running_putchar(char c)
{
    textconsole_GoP::RuntimeSubmitChar(c, false);
}

static void textconsole_backend_running_num(uint64_t raw, num_format_t format, numer_system_select radix)
{
    textconsole_GoP::RuntimeSubmitNum(raw, format, radix, false);
}
    
} // namespace

TextViewport textconsole_GoP::view = {};
TextCursor textconsole_GoP::cursor = {};
const unsigned char* textconsole_GoP::font_bitmap = nullptr;
uint32_t textconsole_GoP::font_color = 0;
uint32_t textconsole_GoP::background_color = 0;
spintrylock_cpp_t textconsole_GoP::runtime_service_create_lock = {};
tc_ring textconsole_GoP::runtime_ring = {};
bool textconsole_GoP::ready = false;
uint64_t textconsole_GoP::runtime_service_tid=INVALID_TID;
uint32_t tid_to_idx(uint64_t tid)
{
    return tid>>32;
}
KURD_t textconsole_GoP::default_kurd()
{
    return KURD_t(
        0,
        0,
        module_code::INFRA,
        infrastructure_location_code::location_code_textconsole_GoP,
        0,
        0,
        err_domain::CORE_MODULE
    );
}

KURD_t textconsole_GoP::default_success()
{
    KURD_t kurd = default_kurd();
    kurd.result = result_code::SUCCESS;
    kurd.level = level_code::INFO;
    return kurd;
}

KURD_t textconsole_GoP::default_fail()
{
    KURD_t kurd = default_kurd();
    kurd = set_result_fail_and_error_level(kurd);
    return kurd;
}

KURD_t textconsole_GoP::default_fatal()
{
    KURD_t kurd = default_kurd();
    kurd = set_fatal_result_level(kurd);
    return kurd;
}

KURD_t textconsole_GoP::Init(
    const unsigned char* font_bitmap_param,
    Vec2i cell_size,
    uint32_t font_color_param,
    uint32_t background_color_param
)
{
    KURD_t success = default_success();
    KURD_t fail = default_fail();
    success.event_code = infrastructure_location_code::textconsole_GoP_events::textconsole_GoP_event_init;
    fail.event_code = infrastructure_location_code::textconsole_GoP_events::textconsole_GoP_event_init;

    if (ready) {
        fail.reason = infrastructure_location_code::textconsole_GoP_events::init_results::fail_reasons::already_init;
        return fail;
    }
    if (font_bitmap_param == nullptr) {
        fail.reason = infrastructure_location_code::textconsole_GoP_events::init_results::fail_reasons::font_bitmap_is_null;
        return fail;
    }
    if (UEFI_inherited_gop_fb == nullptr) {
        fail.reason = infrastructure_location_code::textconsole_GoP_events::init_results::fail_reasons::gfx_not_ready;
        return fail;
    }
    if (cell_size.x != 16 || cell_size.y != 32) {
        fail.reason = infrastructure_location_code::textconsole_GoP_events::init_results::fail_reasons::bad_cell_size;
        return fail;
    }

    kio::kout_backend backend = {
        .name = "textconsole_gop",
        .is_masked = 0,
        .reserved = 0,
        .running_stage_write = &textconsole_backend_running_write,
        .running_stage_putchar = &textconsole_backend_running_putchar,
        .running_stage_num = &textconsole_backend_running_num,
        .panic_write = &textconsole_backend_write,
        .early_write = &textconsole_backend_write,
    };
    if (bsp_kout.register_backend(backend) == ~0ULL) {
        fail.reason = infrastructure_location_code::textconsole_GoP_events::init_results::fail_reasons::backend_register_fail;
        return fail;
    }

    const RawFB_t::Info info = UEFI_inherited_gop_fb->GetInfo();
    view.pos = {0, 0};
    view.size = {static_cast<int>(info.width), static_cast<int>(info.height)};
    view.cell = cell_size;
    view.cols = view.size.x / view.cell.x;
    view.rows = view.size.y / view.cell.y;
    if (view.cols <= 0 || view.rows <= 0) {
        fail.reason = infrastructure_location_code::textconsole_GoP_events::init_results::fail_reasons::zero_grid;
        return fail;
    }

    // 初始化直接位图渲染模式所需的参数
    font_bitmap = font_bitmap_param;
    font_color = font_color_param;
    background_color = background_color_param;

    // 初始化状态：直接位图渲染（无字形缓存）
    cursor = {0, 0};
    runtime_ring.head = 0;
    runtime_ring.tail = 0;
    runtime_ring.seq_gen = 0;
    runtime_ring.drop_count = 0;
    runtime_ring.push_count = 0;
    runtime_ring.pop_count = 0;
    ready = true;
    return success;
}
bool textconsole_GoP::Ready()
{
    return ready;
}

void textconsole_GoP::PutChar(char ch)
{
    if (!ready) return;

    switch (ch) {
        case '\0':
            return;
        case '\n':
            cursor.m = 0;
            cursor.n += 1;
            break;
        case '\r'://整行绘制为空
            cursor.m = 0;
            break;
        case '\t': {
            static constexpr int kTabWidth = 4;
            cursor.m += kTabWidth;
            break;
        }
        case '\b': {
            // 标准终端行为：\b 仅移动光标，不擦除字符
            if (cursor.m > 0) {
                cursor.m -= 1;
            } else if (cursor.n > 0) {
                cursor.n -= 1;
                cursor.m = view.cols - 1;
            }
            break;
        }
        default: {
            unsigned char uch = static_cast<unsigned char>(ch);
            
            // 直接位图渲染：逐 bit 调 PutPixel（无字形缓存）
            const uint32_t bytes_per_row = 2;
            const uint8_t* char_bitmap = font_bitmap + uch * view.cell.y * bytes_per_row;
            
            Vec2i base_pos = {
                view.pos.x + cursor.m * view.cell.x,
                view.pos.y + cursor.n * view.cell.y
            };
            
            // 先用背景色填充字符区域
            UEFI_inherited_gop_fb->FillRect(base_pos, view.cell, background_color);
            
            // 逐行逐 bit 绘制前景像素
            for (int row = 0; row < view.cell.y; ++row) {
                const uint8_t bitmap_byte = char_bitmap[row * bytes_per_row];
                for (int bit = 0; bit < 8; ++bit) {
                    if (bitmap_byte & (0x80 >> bit)) {
                        Vec2i pixel_pos = { base_pos.x + bit, base_pos.y + row };
                        UEFI_inherited_gop_fb->PutPixel(pixel_pos, font_color);
                    }
                }
                // 处理第二个字节（如果有）
                if (bytes_per_row > 1) {
                    const uint8_t bitmap_byte2 = char_bitmap[row * bytes_per_row + 1];
                    for (int bit = 0; bit < 8; ++bit) {
                        if (bitmap_byte2 & (0x80 >> bit)) {
                            Vec2i pixel_pos = { base_pos.x + 8 + bit, base_pos.y + row };
                            UEFI_inherited_gop_fb->PutPixel(pixel_pos, font_color);
                        }
                    }
                }
            }

            cursor.m += 1;
            break;
        }
    }

    if (cursor.m >= view.cols) {
        cursor.m = 0;
        cursor.n += 1;
    }
    if (cursor.n >= view.rows) {
        UEFI_inherited_gop_fb->MoveUp(view.pos, view.size, view.cell.y, background_color);
        cursor.n = view.rows - 1;
        /* 直写 FB，无需 flush */ 
    }
}

void textconsole_GoP::PutString(const char* s,uint64_t len)
{
    if (!ready || s == nullptr) return;
    uint64_t left=len;
    for (const char* p = s; *p&&left; ++p,left--) {
        PutChar(*p);
    }
}

void textconsole_GoP::Clear()
{
    if (!ready) return;
    UEFI_inherited_gop_fb->FillRect(view.pos, view.size, background_color);
    cursor.m = 0;
    cursor.n = 0;
    /* 直写 FB，无需 flush */
}

bool textconsole_GoP::RuntimeInitServiceThread()
{
    if (!ready) return false;
    runtime_service_create_lock.lock();
    if (runtime_service_tid!=INVALID_TID) {
        runtime_service_create_lock.unlock();
        return true;
    }
    kthread_creating_package pkg;
    pkg.func_raw = (uint64_t)textconsole_GoP::RuntimeServiceThreadMain;
    pkg.args[0] = 0;
    pkg.args[1] = 0;
    pkg.args[2] = 0;
    pkg.args[3] = 0;
    pkg.args[4] = 0;
    pkg.launch_pid = fast_get_processor_id();
    KURD_t kurd = KURD_t();
    runtime_service_tid = creat_kthread(&pkg, &kurd);
    runtime_service_create_lock.unlock();
    return true;
}

void textconsole_GoP::RuntimeWakeServiceThread()
{
    wakeup_thread(runtime_service_tid);
}

bool textconsole_GoP::RuntimeSubmitString(const char* s, uint64_t len, bool urgent)
{
    if (!ready || runtime_service_tid==INVALID_TID || !s || len == 0) return false;

    runtime_ring.lock.lock();
    const uint32_t next_tail = (runtime_ring.tail + 1) & (TC_RING_CAP - 1);
    if (next_tail == runtime_ring.head) {
        runtime_ring.drop_count++;
        runtime_ring.lock.unlock();
        return false;
    }
    tc_slot& slot = runtime_ring.slots[runtime_ring.tail];
    slot.head.type = tc_msg_type::string;
    slot.head.reserved = 0;
    slot.head.flags = urgent ? tc_msg_flag_urgent : tc_msg_flag_none;
    slot.head.producer_cpu = fast_get_processor_id();
    slot.head.seq = runtime_ring.seq_gen++;
    slot.payload.s.string = s;
    slot.payload.s.len = len;
    runtime_ring.tail = next_tail;
    runtime_ring.push_count++;
    runtime_ring.lock.unlock();

    RuntimeWakeServiceThread();
    return true;
}

bool textconsole_GoP::RuntimeSubmitChar(char ch, bool urgent)
{
    if (!ready || runtime_service_tid==INVALID_TID) return false;

    runtime_ring.lock.lock();
    const uint32_t next_tail = (runtime_ring.tail + 1) & (TC_RING_CAP - 1);
    if (next_tail == runtime_ring.head) {
        runtime_ring.drop_count++;
        runtime_ring.lock.unlock();
        return false;
    }
    tc_slot& slot = runtime_ring.slots[runtime_ring.tail];
    slot.head.type = tc_msg_type::single_character;
    slot.head.reserved = 0;
    slot.head.flags = urgent ? tc_msg_flag_urgent : tc_msg_flag_none;
    slot.head.producer_cpu = fast_get_processor_id();
    slot.head.seq = runtime_ring.seq_gen++;
    slot.payload.c.ch = ch;
    runtime_ring.tail = next_tail;
    runtime_ring.push_count++;
    runtime_ring.lock.unlock();

    RuntimeWakeServiceThread();
    return true;
}

bool textconsole_GoP::RuntimeSubmitNum(uint64_t raw, num_format_t format, numer_system_select radix, bool urgent)
{
    if (!ready || runtime_service_tid==INVALID_TID) return false;

    runtime_ring.lock.lock();
    const uint32_t next_tail = (runtime_ring.tail + 1) & (TC_RING_CAP - 1);
    if (next_tail == runtime_ring.head) {
        runtime_ring.drop_count++;
        runtime_ring.lock.unlock();
        return false;
    }
    tc_slot& slot = runtime_ring.slots[runtime_ring.tail];
    slot.head.type = tc_msg_type::num;
    slot.head.reserved = 0;
    slot.head.flags = urgent ? tc_msg_flag_urgent : tc_msg_flag_none;
    slot.head.producer_cpu = fast_get_processor_id();
    slot.head.seq = runtime_ring.seq_gen++;
    slot.payload.n.num_raw = raw;
    slot.payload.n.format = format;
    slot.payload.n.radix = radix;
    runtime_ring.tail = next_tail;
    runtime_ring.push_count++;
    runtime_ring.lock.unlock();

    RuntimeWakeServiceThread();
    return true;
}

bool textconsole_GoP::RuntimeSubmitFlush(bool urgent)
{
    if (!ready || runtime_service_tid==INVALID_TID) return false;

    runtime_ring.lock.lock();
    const uint32_t next_tail = (runtime_ring.tail + 1) & (TC_RING_CAP - 1);
    if (next_tail == runtime_ring.head) {
        runtime_ring.drop_count++;
        runtime_ring.lock.unlock();
        return false;
    }
    tc_slot& slot = runtime_ring.slots[runtime_ring.tail];
    slot.head.type = tc_msg_type::flush;
    slot.head.reserved = 0;
    slot.head.flags = urgent ? tc_msg_flag_urgent : tc_msg_flag_none;
    slot.head.producer_cpu = fast_get_processor_id();
    slot.head.seq = runtime_ring.seq_gen++;
    runtime_ring.tail = next_tail;
    runtime_ring.push_count++;
    runtime_ring.lock.unlock();

    RuntimeWakeServiceThread();
    return true;
}

void* textconsole_GoP::RuntimeServiceThreadMain(void* data)
{
    (void)data;
    tc_service_local_batch local_batch{};
    char num_buf[70];

    auto next_index = [](uint32_t idx) -> uint32_t {
        return (idx + 1) & (TC_RING_CAP - 1);
    };
    for (;;) {
        local_batch.count = 0;
        runtime_ring.lock.lock();
        while (runtime_ring.head != runtime_ring.tail &&
               local_batch.count < TC_SERVICE_POP_BATCH) {
            local_batch.items[local_batch.count] = runtime_ring.slots[runtime_ring.head];
            runtime_ring.head = next_index(runtime_ring.head);
            runtime_ring.pop_count++;
            local_batch.count++;
        }
        runtime_ring.lock.unlock();

        if (local_batch.count == 0) {
            kthread_self_blocked(task_blocked_reason_t::no_job);
            continue;
        }

        bool need_flush = false;
        for (uint32_t i = 0; i < local_batch.count; ++i) {
            const tc_slot& slot = local_batch.items[i];
            switch (slot.head.type) {
                case tc_msg_type::string:
                    for (uint64_t j = 0; j < slot.payload.s.len; ++j) {
                        PutChar(slot.payload.s.string[j]);
                    }
                    break;
                case tc_msg_type::single_character:
                    PutChar(slot.payload.c.ch);
                    break;
                case tc_msg_type::num: {
                    uint64_t n = format_num_to_buffer(
                        num_buf,
                        slot.payload.n.num_raw,
                        slot.payload.n.format,
                        slot.payload.n.radix
                    );
                    for (uint64_t j = 0; j < n; ++j) {
                        PutChar(num_buf[j]);
                    }
                    break;
                }
                case tc_msg_type::flush:
                    need_flush = true;
                    break;
                default:
                    break;
            }
            if (slot.head.flags & tc_msg_flag_urgent) {
                need_flush = true;
            }
        }
        if (need_flush) {
            /* 直写 FB，无需 flush */
        }
    }
}
