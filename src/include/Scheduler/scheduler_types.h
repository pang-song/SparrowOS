#pragma once
#include <stdint.h>
#include "abi/os_error_definitions.h"
#include "ktime.h"

namespace Scheduler {
    constexpr uint8_t SCHEDULER          = 1;
    constexpr uint8_t KTHREADS           = 2;
    constexpr uint8_t TASK_POOL          = 3;

    // ── 启动策略位（kthread/process 创建包的 launch_flags）──────────────────
    // 与 placement（launch_pid / affinity）正交：
    //   placement 决定"放到哪颗核"，本位决定"放好之后是否立刻叫醒那颗核"。
    //   0（默认）= 只入 ready_queue，等目标核下一个调度点自己认领；
    //   LAUNCH_PREEMPT = 入队成功后补一发定向 resched IPI，把在 common_idle
    //   的 hlt 里、或正跑长任务的目标核立刻踢进 sched()。
    // 同核启动不投 IPI（调用者返回路径自己会经过调度点）。
    // 设计记录：Docs/Sched/launch_kick_draft.md。
    constexpr uint32_t LAUNCH_PREEMPT = 1u << 0;

    // 4 号（BLOCK_QUEUE_SYSTEM）随句柄系统退役，编号不复用：
    // 历史 vmcore/串口日志里的 KURD 仍以 4 表示旧 BQ 子系统，回收会让旧取证记录错读。

    namespace SCHEDULER_EVENTS {
        namespace COMMON_FATAL_REASONS {
            constexpr uint16_t STATE_TRANSITION_FAIL = 0;
        }
        namespace COMMON_FAIL_REASONS {
            constexpr uint16_t NULL_TASK_PTR = 0;
            constexpr uint16_t BAD_TASK_TYPE = 1;
            constexpr uint16_t INSERT_FAIL   = 2;
        }
        constexpr uint8_t EVENT_CODE_INSERT_READY_TASK = 1;
        constexpr uint8_t EVENT_CODE_SET_STATE         = 2;
        namespace insert_ready_task_results {}
    }

    namespace KTHREADS_EVENTS {
        namespace COMMON_FAIL_REASONS {
            constexpr uint16_t NULL_PARAM     = 0;
            constexpr uint16_t BAD_TASK_STATE = 1;
        }
        namespace COMMON_FATAL_REASONS {
            constexpr uint16_t BAD_TASK_STATE        = 0;
            constexpr uint16_t PRIVCTX_STACKPTR_OOR  = 1;
            constexpr uint16_t NOT_SUPPORTED_CTX     = 2;
            constexpr uint16_t NULL_RUNNING_TASK     = 3;
            constexpr uint16_t STATE_TRANSITION_FAIL = 4;
        }
        constexpr uint8_t EVENT_CODE_KTHREAD_INIT        = 1;
        namespace kthread_init_results {
            namespace FAIL_REASONS {
                // 同 task_launch：身份未声明即拒绝（本 event 独立码空间，用 13 保持语义一致）
                constexpr uint16_t TASK_CLASS_UNSET = 13;
            }
        }
        constexpr uint8_t EVENT_CODE_TASK_LAUNCH         = 2;
        namespace task_launch_results {
            namespace FAIL_REASONS {
                constexpr uint16_t INVALID_TID            = 2;
                constexpr uint16_t TARGET_NOT_KERNEL_ADDR = 3;
                constexpr uint16_t NOT_PRIV_CTX           = 4;
                constexpr uint16_t STATE_TRANSITION_FAIL  = 5;
                // [affinity] 创建期 CPU 亲和校验（2026-12-06）
                //   AFFINITY_MASK_INVALID：掩码含 ≥ logical_processor_count 的位（u64 高位）
                //   LAUNCH_CPU_NOT_IN_AFFINITY：掩码非 0，但 launch_pid 不在掩码内
                constexpr uint16_t AFFINITY_MASK_INVALID      = 6;
                constexpr uint16_t LAUNCH_CPU_NOT_IN_AFFINITY = 7;
                // v0.0.0 用户任务发布（user_task_launch）：
                //   NULL_UCTX             ：uctx 未分配
                //   NOT_USER_CTX          ：choose/CS 不是 ring3
                //   TARGET_NOT_USER_ADDR  ：rip/rsp 落在内核高半区或非法
                constexpr uint16_t NULL_UCTX                  = 8;
                constexpr uint16_t NOT_USER_CTX               = 9;
                constexpr uint16_t TARGET_NOT_USER_ADDR       = 10;
                constexpr uint16_t NULL_PROCESS               = 11;
                constexpr uint16_t UCTX_ALLOC_FAIL            = 12;
                // 身份未声明（task_class == unset）：拒绝启动（fail-safe）。
                // 由 creat_kthread / user_task_init 之外的创建路径漏写身份时触发。
                constexpr uint16_t TASK_CLASS_UNSET           = 13;
                // [launch] launch_flags 含未定义位：拒绝，不静默忽略
                // （与 AFFINITY_MASK_INVALID 同口径——拼错策略位必须当场暴露）。
                constexpr uint16_t LAUNCH_FLAGS_INVALID       = 14;
            }
        }
        constexpr uint8_t EVENT_CODE_RELEASE_KTHREAD     = 3;
        namespace release_kthread_results {
            namespace FAIL_REASONS {
                constexpr uint16_t TASK_NOT_ZOMBIE = 2;
                // [FIX-F5 / MS-3] 退出者仍登记在某个核上执行（尚未真正切离本栈）：本轮不释放栈，
                // 返回可重试（避免在它仍占用内核栈时 vfree → 栈 UAF）。
                constexpr uint16_t TASK_STILL_ON_CPU = 3;
            }
        }
        constexpr uint8_t EVENT_CODE_WAKEUP_THREAD       = 4;
        namespace wakeup_thread_results {
            namespace SUCCESS_REASONS {
                constexpr uint16_t OTHER_ENTITY_WAKEUP       = 1;
                constexpr uint16_t ALREADY_RUNNING_OR_WAKEUP = 2;
            }
            namespace FAIL_REASONS {
                constexpr uint16_t TASK_ON_BLOCK_QUEUE = 2;
                constexpr uint16_t BAD_TASK_STATE      = 3;
            }
        }
        constexpr uint8_t EVENT_CODE_KTHREAD_COMMON_SAVE = 5;
        namespace kthread_common_save_results {
            namespace FAIL_REASONS {
                constexpr uint16_t NULL_RUNNING_TASK = 2;
            }
        }
        constexpr uint8_t EVENT_CODE_SET_STATE = 6;
        // v0.0.0 用户进程收尸（release_user_process）：比 release_kthread 多释放
        // 用户 AS / VMA / 匿名页 / blob 镜像 / uctx / PCB。事件码 7 续在既有 6 之后，
        // 不复用 release_kthread 的 3（其 reason 语义只覆盖内核栈 + task 节点）。
        constexpr uint8_t EVENT_CODE_RELEASE_USER_PROCESS   = 7;
        namespace release_user_process_results {
            namespace FAIL_REASONS {
                // 与 release_kthread 的取值保持对齐：2 = 非 zombie，3 = 仍在核上。
                constexpr uint16_t TASK_NOT_ZOMBIE     = 2;
                constexpr uint16_t TASK_STILL_ON_CPU   = 3;
                // 认领（zombie -> dead）失败：状态在锁内被别的收尸者先改走。
                constexpr uint16_t BAD_STATE           = 4;
                // 用户任务必备字段缺失：不是用户进程 / PCB 未建立 / AS 或 VMA 表为空。
                constexpr uint16_t NULL_UCTX           = 5;
                constexpr uint16_t NULL_PROCESS        = 6;
                constexpr uint16_t NULL_ADDRESS_SPACE  = 7;
                constexpr uint16_t NULL_VM_TABLE       = 8;
                // 逐段拆除的部分失败：已记录首个错误并继续归还剩余资源。
                constexpr uint16_t DISABLE_PTE_FAIL    = 9;
                constexpr uint16_t INTERVAL_TEARDOWN_FAIL = 10;
                // 尾部单点释放失败（仍继续执行后续释放步骤）。
                constexpr uint16_t FREE_IMAGE_FAIL     = 11;
                constexpr uint16_t VFREE_STACK_FAIL    = 12;
                constexpr uint16_t RELEASE_TASK_FAIL   = 13;
                // 0.1 多线程：收尸时 AS 引用计数未归零（只可能出现在回滚
                // 异常路径；仍销毁但记录失败，见 process_teardown.cpp）。
                constexpr uint16_t AS_REFCOUNT_NOT_ZERO = 14;
            }
        }
    }

    namespace TASK_POOL_EVENTS {
        namespace COMMON_FAIL_REASONS {
            constexpr uint16_t NOT_FOUND = 0;
            constexpr uint16_t BAD_TID   = 1;
        }
        constexpr uint8_t EVENT_CODE_GET_BY_TID = 1;
        namespace get_by_tid_results {
            namespace FAIL_REASONS {}
        }
        constexpr uint8_t EVENT_CODE_RELEASE    = 2;
        namespace release_results {
            namespace FAIL_REASONS {}
        }
    }
};

enum task_state_t : uint8_t {
    init = 0,
    ready,
    running,
    blocked,
    zombie,
    dead
};

enum task_blocked_reason_t : uint8_t {
    invalid,
    sleeping,
    mutex,
    no_job
};

// 等待队列标签：只在任务挂在等待队列上期间有效（on_blockers_queue_bit==true），
// 入队时写、出队时清、排队期间冻结。FIFO 读写锁靠它区分队首是读者还是写者，
// 从而只醒「连续的读者」或「一个写者」，不广播整条队列。
enum sync_wait_kind_t : uint8_t {
    wait_none = 0,
    wait_generic,
    wait_reader,
    wait_writer
};

namespace kthread_call_num {
    // 5 = block_to_queue、6 = block_to_queue_if_equal 随句柄系统退役删除，编号不复用
    // （历史栈回溯/日志里的调用号需要保持可解读；3 = WAIT 从未落地，同此理留空）。
    constexpr uint64_t exit = 0;
    // 1 号 `sleep` 于 2026-12-07 退役（老 sleep_queue 路径整体删除），
    // 编号不复用；高精度睡眠见 10 号 `sleep_hres`。
    constexpr uint64_t yield = 2;
    constexpr uint64_t block = 4;
    // 指针版 block_if_equal：arg0 = Ktemplats::locked_list<task*>*，第 4 参 = wait_type。
    constexpr uint64_t block_if_equal = 7;
    // 带等待标签版：参数同 7，另加第 5 参 r8 = sync_wait_kind_t。
    // 睡眠锁（kmutex/krwlock/ksemaphore）用它入队；7 号继续服务既有驱动。
    constexpr uint64_t block_if_equal_tagged = 8;
    // 单槽版（futex 风格）：等待者落进调用方给的 task* 单槽，而不是链表。
    //   rdi = 保护「谓词 + 等待槽」的锁（调用方提供）
    //   rsi = task** 单槽    rdx = 谓词地址    rcx = 哨兵    r8 = wait_type
    // 无节点分配、无队列锁：唤醒侧在同一把锁下取走槽指针，出锁后 flush。
    constexpr uint64_t block_if_equal_slot = 9;
    // 10 号：高精度睡眠。rdi = 相对微秒。把任务的内嵌 timer_node 挂进 ktime 的
    // 「每核 deadline 队列」，由 timer_tick 按队首精确唤醒。1 号已退役后，这是
    // 全仓库唯一的睡眠路径（`kthread_sleep_hres`）。
    constexpr uint64_t sleep_hres = 10;
    // 11 号：等待目标 task 变 zombie（单等待者）。rdi = task* target。
    // 返回 0=阻塞后被唤醒 / 1=目标已死 / 2=已有等待者（terminate 草案 §7.4）。
    constexpr uint64_t wait_task_dead = 11;
};

constexpr uint8_t DEFAULT_PRIVSTACK_PGS_COUNT = 4;
constexpr uint64_t INVALID_TID = ~0ull;
constexpr miusecond_time_stamp_t DEFALUT_TIMER_SPAN_MIUS = 20000;
constexpr uint64_t INIT_DEFAULT_RFLAGS = 0x202;
constexpr uint32_t INVALID_NODE_INDEX = ~0;

enum zombie_observe_results_t {
    ZOMBIE_DEAD,
    ZOMBIE_ALIVE,
    ZOMBIE_TID_NOT_FOUND
};

struct dts_gantt_entry {
    uint64_t tsc;
    uint32_t tid;
    uint16_t dts_timeslice_us;
    uint8_t  reason : 4;
    uint8_t  preempt_cnt : 2;
    uint8_t  voluntary_cnt : 2;
    uint8_t  io_urgency : 2;
} __attribute__((packed));
static_assert(sizeof(dts_gantt_entry) == 16, "dts_gantt_entry size mismatch");


