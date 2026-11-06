#pragma once
#include "Scheduler/task.h"
#include "lib/Ktemplats.h"
#include "util/lock.h"
#include "util/locked_list.h"      // Ktemplats::locked_list（指针版 block_if_equal 的队列）

struct blocked_tasks_clamps_t {
    uint8_t batch_count;
    bool is_queue_empty;
    bool is_timeout_mov_early;
    task* arr[64];
    blocked_tasks_clamps_t();
};

class block_queue {
    enum state_t { ready, running } state = ready;
    task::event_type_t queue_event;
    Ktemplats::list_doubly<task*> inner_queue;
public:
    spinlock_cpp_t qlock;
    block_queue(): state(ready), qlock{}, queue_event{}, inner_queue{} {}
    KURD_t push_tail(task* t);
    KURD_t enable_queue(task::event_type_t type);
    KURD_t disable_queue();
    task::event_type_t get_queue_event();
    bool is_queue_ready();
    task* pop_head();
    void pop_timeouts(blocked_tasks_clamps_t* batch);
    void pop_all(blocked_tasks_clamps_t* batch);
};

void bq_system_init();

/*
 * 指针版等待队列（Ktemplats::locked_list<task*>）的锁内弹出：
 *   调用方必须持有 q->lock，弹进栈上 clamp 后**出锁**再 bq_flush_pending
 *   （两段式：锁内只 pop，重活在锁外做）——与 block_queue::pop_all 同纪律。
 * 实现见 src/scheduler/bq_system.cpp。
 */
void bq_pop_all(Ktemplats::locked_list<task*>* q, blocked_tasks_clamps_t* clamp);
