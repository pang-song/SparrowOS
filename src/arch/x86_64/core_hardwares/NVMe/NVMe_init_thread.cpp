#include "abi/base_types.h"
#include "arch/x86_64/core_hardwares/NVMe/NVMe_surface.h"
#include "arch/x86_64/PCIe/base.h"
#include "arch/x86_64/PCIe/parsed.h"
#include <memory/FreePagesAllocator.h>
#include <memory/phyaddr_accessor.h>
#include <log/printk.h>
#include <log/vprintkv2.h>          // format_to：线程名
#include <arch/x86_64/cpuid_intel.h>
#include "Scheduler/per_processor_scheduler.h"
#include "Scheduler/kthread_abi.h"
#include "ktime.h"
// ============================================================
// NVMe PCIe 类码
// ============================================================
constexpr u8  PCI_BASE_CLASS_MASS_STORAGE = 0x01;
constexpr u8  PCI_SUB_CLASS_NVM           = 0x08;

// ============================================================
// 线程参数
// ============================================================
struct nvme_init_thread_arg {
    u32       node_index;
    NVMe_Controller* ctrl;
    volatile u64* report;   // 共享 u64 汇报画板槽位（nullptr = 不汇报，兼容 Init 旧路径）
};

// ============================================================
// 汇报画板语义：0 = 进行中，1 = 成功，2 = 失败
// ============================================================
constexpr u64 NVME_BOARD_IN_FLIGHT = 0;
constexpr u64 NVME_BOARD_OK        = 1;
constexpr u64 NVME_BOARD_FAIL      = 2;

// 并行初始化/关机的轮询参数：总上限 5s，每轮遍历后睡眠 50us
// （故意不用 bq_system —— 理论上占用率更优，但更复杂且不一定延迟友好）
constexpr u64 NVME_PARALLEL_TIMEOUT_US = 5 * 1000 * 1000;  // 5s
constexpr u64 NVME_PARALLEL_POLL_US    = 50;               // 50us

// ============================================================
// scan_pcie_nvme_count: 遍历 PCIe 枚举空间，统计 NVMe 控制器数量
// ============================================================
static u32 scan_pcie_nvme_count()
{
    if (!global_container) return 0;

    u32 count = 0;
    for (auto it = global_container->begin(); it != global_container->end(); ++it) {
        const ecam_node_t& seg = *it;

        for (u16 bus = seg.start_bus_num;
             bus < seg.start_bus_num + seg.bus_count; bus++)
        {
            for (u8 dev = 0; dev < 32; dev++) {
                for (u8 func = 0; func < 8; func++) {
                    u64 off = (u64)(bus - seg.start_bus_num) * 32 * 8 * 0x1000
                                 + (u64)dev * 8 * 0x1000
                                 + (u64)func * 0x1000;
                    volatile auto* cfg = (volatile u8*)(seg.vminterval.vbase() + off);

                    u16 vendor = *(volatile u16*)(cfg + 0x00);
                    if (vendor == 0xFFFF) {
                        if (func == 0) break;  // 单功能设备，跳过其余 func
                        continue;
                    }

                    u8 base_cls = *(volatile u8*)(cfg + 0x0B);
                    u8 sub_cls  = *(volatile u8*)(cfg + 0x0A);
                    if (base_cls == PCI_BASE_CLASS_MASS_STORAGE &&
                        sub_cls == PCI_SUB_CLASS_NVM)
                    {
                        count++;
                    }
                }
            }
        }
    }
    return count;
}

// ============================================================
// nvme_init_thread_entry: 内核线程入口，调用单控制器的 device_init
// 结果写入共享 u64 汇报画板（report != nullptr 时）
// ============================================================
static void* nvme_init_thread_entry(void* arg)
{
    auto* a = static_cast<nvme_init_thread_arg*>(arg);
    if (!a->ctrl) {
        if (a->report) {
            __sync_synchronize();
            *a->report = NVME_BOARD_FAIL;
        }
        return (void*)(intptr_t)(-EINVAL);
    }

    const int rc = NVMe_Controller::device_init(a->ctrl);
    if (rc < 0) {
        pr_err("[NVMe] node %u: init failed rc=%d\n",
               (u32)a->node_index, rc);
    } else {
        pr_info("[NVMe] node %u: init OK\n", (u32)a->node_index);
    }

    if (a->report) {
        __sync_synchronize();
        *a->report = (rc < 0) ? NVME_BOARD_FAIL : NVME_BOARD_OK;
    }
    return (void*)(intptr_t)rc;
}

// ============================================================
// NVMe_Controller::Init (static)
//
// 系统初始化入口：扫描 PCIe 总线上的所有 NVMe 控制器，创建内核线程并行初始化。
//
// 流程:
//   1. 扫描 PCIe，统计 NVMe 控制器数量 N
//   2. 分配 node_array[N]
//   3. 再次扫描，填充每个 node 的 BDF/ecam_va 信息
//   4. 设置 controllers_count = N
//   5. 为每个控制器 spawn 初始化线程
//   6. 等待所有线程完成
//   7. 输出汇总结果
// ============================================================
int NVMe_Controller::Init(u64 flags)
{
    (void)flags;

    // ---- 1. 第一遍扫描：统计数量 ----
    u32 nvme_count = scan_pcie_nvme_count();
    pr_info("[NVMe] Found %u controller(s)\n", (u32)nvme_count);

    if (nvme_count == 0) {
        node_array    = nullptr;
        controllers_count = 0;
        return 0;
    }

    // ---- 2. 分配 node_array ----
    node_array = new node[nvme_count]();
    if (!node_array) {
        controllers_count = 0;
        return -ENOMEM;
    }

    // ---- 3. 第二遍扫描：填充 node 信息 ----
    u32 index = 0;
    if (global_container) {
        for (auto it = global_container->begin(); it != global_container->end(); ++it) {
            const ecam_node_t& seg_ecam = *it;

            for (u8 bus = seg_ecam.start_bus_num;
                 bus < seg_ecam.start_bus_num + seg_ecam.bus_count && index < nvme_count; bus++)
            {
                for (u8 dev = 0; dev < 32 && index < nvme_count; dev++) {
                    for (u8 func = 0; func < 8 && index < nvme_count; func++) {
                        u64 off = (u64)(bus - seg_ecam.start_bus_num) * 32 * 8 * 0x1000
                                     + (u64)dev * 8 * 0x1000
                                     + (u64)func * 0x1000;
                        volatile auto* cfg = (volatile u8*)(seg_ecam.vminterval.vbase() + off);

                        u16 vendor = *(volatile u16*)(cfg + 0x00);
                        if (vendor == 0xFFFF) {
                            if (func == 0) break;
                            continue;
                        }

                        u8 base_cls = *(volatile u8*)(cfg + 0x0B);
                        u8 sub_cls  = *(volatile u8*)(cfg + 0x0A);
                        if (base_cls == PCI_BASE_CLASS_MASS_STORAGE &&
                            sub_cls == PCI_SUB_CLASS_NVM)
                        {
                            vaddr_t ecam_va = seg_ecam.vminterval.vbase() + off;
                            node_array[index].pcie_seg  = seg_ecam.seg_group_number;
                            node_array[index].pcie_bus  = bus;
                            node_array[index].pcie_dev  = dev;
                            node_array[index].pcie_func = func;
                            node_array[index].ecam_va   = ecam_va;
                            node_array[index].controller = nullptr;
                            index++;
                        }
                    }
                }
            }
        }
    }

    controllers_count = nvme_count;

    // ---- 4. 创建 NVMe_Controller 实例 ----
    // 先全部创建完再 spawn 线程，避免 node_array 的不确定性
    for (u32 i = 0; i < nvme_count; i++) {
        node_array[i].controller = new NVMe_Controller(
            node_array[i].ecam_va,
            node_array[i].pcie_seg, node_array[i].pcie_bus,
            static_cast<u8>(node_array[i].pcie_dev),
            static_cast<u8>(node_array[i].pcie_func));
    }

    // ---- 5. 并行初始化 ----
    nvme_init_thread_arg* thread_args   = new nvme_init_thread_arg[nvme_count]();
    u64*             tids           = new u64[nvme_count]();

    u32 spawned = 0;
    for (u32 i = 0; i < nvme_count; i++) {
        thread_args[i].node_index  = i;
        thread_args[i].ctrl        = node_array[i].controller;

        int spawn_rc = 0;
        kthread_creating_package pkg{};
        char thread_name[32];
        klog::format_to(thread_name, sizeof(thread_name), "nvme_init_%u", (unsigned)i);
        pkg.func_raw   = (u64)nvme_init_thread_entry;
        pkg.args[0]    = (u64)&thread_args[i];
        pkg.args[1]    = 0;
        pkg.args[2]    = 0;
        pkg.args[3]    = 0;
        pkg.args[4]    = 0;
        pkg.launch_pid = fast_get_processor_id();
        pkg.name       = thread_name;
        tids[i] = creat_kthread(&pkg, &spawn_rc);
        if (tids[i] == INVALID_TID || spawn_rc < 0) {
            pr_err("[NVMe] Failed to spawn init thread for node %u rc=%d\n",
                   (u32)i, spawn_rc);
            // 未真正启动，计入失败
        } else {
            spawned++;
        }
    }

    pr_info("[NVMe] Spawned %u init thread(s)\n", (u32)spawned);

    // ---- 6. 等待所有线程完成并回收 ----
    bool* init_ok = new bool[nvme_count]();
    u32 ok_count = 0;
    u32 fail_count = 0;
    for (u32 i = 0; i < nvme_count; i++) {
        if (tids[i] == INVALID_TID) {
            fail_count++;
            continue;
        }

        zombie_observe_results_t z_result;
        u64 raw = 0;
        do {
            (void)zombie_observe(tids[i], &z_result, &raw);
        } while (z_result == ZOMBIE_ALIVE);

        if (z_result == ZOMBIE_TID_NOT_FOUND) {
            fail_count++;
            continue;
        }

        const int thread_rc = (int)(intptr_t)raw;
        if (thread_rc == 0) {
            init_ok[i] = true;
            ok_count++;
        } else {
            fail_count++;
        }

        int rel_rc = release_kthread(tids[i]);
        if (rel_rc < 0) {
            pr_warn("[NVMe] release_kthread(%lu) failed rc=%d\n",
                    (u64)tids[i], rel_rc);
        }
    }

    klog::printk(fail_count ? klog::level::WARNING : klog::level::INFO,
                 "[NVMe] Init summary: %u OK, %u failed\n",
                 (u32)ok_count, (u32)fail_count);

    // ---- 8. 清理临时资源 ----
    delete[] thread_args;
    delete[] tids;
    delete[] init_ok;

    if (fail_count == nvme_count && ok_count == 0) {
        // 全部失败
        return -EIO;
    }

    return 0;
}

// ============================================================
// poll_report_board: 轮询并行汇报画板
//
// 不超过 timeout_us 内反复遍历 board[0..count)，每次遍历后睡眠
// poll_us（kthread_sleep_hres 微秒级）。全部槽位非 0（全部汇报完成）
// 即提前退出；全部成功返回 true。
// ============================================================
static bool poll_report_board(volatile u64* board, u32 count,
                              u64 timeout_us, u64 poll_us,
                              u32* ok_count_out)
{
    u64 deadline = ktime::get_microsecond_stamp() + timeout_us;
    u32 ok = 0;
    u32 reported = 0;

    while (true) {
        ok = 0;
        reported = 0;
        for (u32 i = 0; i < count; i++) {
            u64 v = board[i];
            if (v != NVME_BOARD_IN_FLIGHT) {
                reported++;
                if (v == NVME_BOARD_OK) ok++;
            }
        }
        // 全部汇报完成 → 提前退出（无论成败，无可再等）
        if (reported == count) break;
        // 超时硬上限
        if (ktime::get_microsecond_stamp() >= deadline) break;
        // 非忙等（原始触发面）：走 kthread_sleep_hres_cppenter → next_task_with_routine（sleep/wake 调度路径）。
        //   （曾于 4b300a0 临时改为 ktime::microsecond_polling 忙等做 bisect；此处回滚以恢复复现率 ~8/20）
        kthread_sleep_hres(poll_us);
    }

    if (ok_count_out) *ok_count_out = ok;
    return (reported == count) && (ok == count);
}

// ============================================================
// reap_threads: 收尸辅助
//
// 等待全部 tid 退出并 release_kthread。上限 1s；仍有存活者返回
// false —— 调用方此时不得释放汇报画板/参数块（防悬垂写）。
// ============================================================
static bool reap_threads(u64* tids, u32 count)
{
    u64 deadline = ktime::get_microsecond_stamp() + 1000000;
    u32 alive = 0;
    do {
        alive = 0;
        for (u32 i = 0; i < count; i++) {
            if (tids[i] == INVALID_TID) continue;
            zombie_observe_results_t zr;
            zombie_observe(tids[i], &zr);
            if (zr == ZOMBIE_DEAD) {
                release_kthread(tids[i]);
                tids[i] = INVALID_TID;
            } else if (zr == ZOMBIE_ALIVE) {
                alive++;
            } else {  // ZOMBIE_TID_NOT_FOUND：已不存在，视为回收完毕
                tids[i] = INVALID_TID;
            }
        }
        if (alive == 0) break;
        if (ktime::get_microsecond_stamp() >= deadline) break;
        kthread_sleep_hres(NVME_PARALLEL_POLL_US);
    } while (true);
    return alive == 0;
}

// ============================================================
// nvme_shutdown_thread_entry: 单控制器关机线程（写汇报画板）
//
// 全局关机走 Controller Shutdown（写 SHN、保留主机资源），不是 offline：
// offline 的语义是「拆除后可重新 device_init」，与「准备断电」是两条路径。
// ============================================================
static void* nvme_shutdown_thread_entry(void* arg)
{
    auto* a = static_cast<nvme_init_thread_arg*>(arg);
    int rc = -EINVAL;
    if (!a->ctrl) {
        rc = -EINVAL;
    } else {
        rc = a->ctrl->shutdown(0);
        if (rc < 0) {
            pr_err("[NVMe] node %u: shutdown failed rc=%d\n",
                   (u32)a->node_index, rc);
        } else {
            pr_info("[NVMe] node %u: shutdown OK\n", (u32)a->node_index);
        }
    }

    if (a->report) {
        __sync_synchronize();
        *a->report = (rc < 0) ? NVME_BOARD_FAIL : NVME_BOARD_OK;
    }
    return (void*)(intptr_t)rc;
}

// ============================================================
// nvme_parallel_init_all: 并行初始化所有 NVMe 控制器
//
// 参考 kshell NVMe_on 的初始化写法（PCIe 类码校验 + device_init），
// 但为每个控制器并行 spawn 一个内核线程，每个线程把结果写进共享的
// u64 汇报画板；主线程 ≤5s 轮询画板（每轮 50us），全部成功立即提前退出。
//
// 首次调用负责扫描 PCIe 并填充 node_array；重复调用直接复用已有节点
// （已初始化的控制器在 device_init/pre_init 内会无副作用跳过）。
// ============================================================
void nvme_parallel_init_all()
{
    // ---- 1. 首次调用：扫描 PCIe 并填充 node_array ----
    if (!NVMe_Controller::node_array || NVMe_Controller::controllers_count == 0) {
        u32 nvme_count = scan_pcie_nvme_count();
        pr_info("[NVMe] Found %u controller(s)\n", (u32)nvme_count);

        if (nvme_count == 0) {
            NVMe_Controller::node_array    = nullptr;
            NVMe_Controller::controllers_count = 0;
            return;
        }

        NVMe_Controller::node_array = new NVMe_Controller::node[nvme_count]();
        if (!NVMe_Controller::node_array) {
            NVMe_Controller::controllers_count = 0;
            return;
        }

        u32 index = 0;
        if (global_container) {
            for (auto it = global_container->begin(); it != global_container->end(); ++it) {
                const ecam_node_t& seg_ecam = *it;

                for (u8 bus = seg_ecam.start_bus_num;
                     bus < seg_ecam.start_bus_num + seg_ecam.bus_count && index < nvme_count; bus++)
                {
                    for (u8 dev = 0; dev < 32 && index < nvme_count; dev++) {
                        for (u8 func = 0; func < 8 && index < nvme_count; func++) {
                            u64 off = (u64)(bus - seg_ecam.start_bus_num) * 32 * 8 * 0x1000
                                         + (u64)dev * 8 * 0x1000
                                         + (u64)func * 0x1000;
                            volatile auto* cfg = (volatile u8*)(seg_ecam.vminterval.vbase() + off);

                            u16 vendor = *(volatile u16*)(cfg + 0x00);
                            if (vendor == 0xFFFF) {
                                if (func == 0) break;
                                continue;
                            }

                            u8 base_cls = *(volatile u8*)(cfg + 0x0B);
                            u8 sub_cls  = *(volatile u8*)(cfg + 0x0A);
                            if (base_cls == PCI_BASE_CLASS_MASS_STORAGE &&
                                sub_cls == PCI_SUB_CLASS_NVM)
                            {
                                vaddr_t ecam_va = seg_ecam.vminterval.vbase() + off;
                                NVMe_Controller::node_array[index].pcie_seg   = seg_ecam.seg_group_number;
                                NVMe_Controller::node_array[index].pcie_bus   = bus;
                                NVMe_Controller::node_array[index].pcie_dev   = dev;
                                NVMe_Controller::node_array[index].pcie_func  = func;
                                NVMe_Controller::node_array[index].ecam_va    = ecam_va;
                                NVMe_Controller::node_array[index].controller = nullptr;
                                index++;
                            }
                        }
                    }
                }
            }
        }

        NVMe_Controller::controllers_count = nvme_count;

        // 先全部创建实例再并行 spawn，避免 node_array 状态不确定
        for (u32 i = 0; i < nvme_count; i++) {
            NVMe_Controller::node& nd = NVMe_Controller::node_array[i];
            nd.controller = new NVMe_Controller(
                nd.ecam_va, nd.pcie_seg, nd.pcie_bus,
                static_cast<u8>(nd.pcie_dev),
                static_cast<u8>(nd.pcie_func));
        }
    }

    const u32 n = NVMe_Controller::controllers_count;
    if (n == 0) return;

    // ---- 2. 汇报画板 + 每线程参数（画板 0 = 进行中）----
    volatile u64* board = new volatile u64[n]();
    nvme_init_thread_arg* args = new nvme_init_thread_arg[n]();
    u64* tids = new u64[n]();

    u32 spawned = 0;
    for (u32 i = 0; i < n; i++) {
        args[i].node_index = i;
        args[i].ctrl       = NVMe_Controller::node_array[i].controller;
        args[i].report     = &board[i];

        if (!args[i].ctrl) {
            board[i] = NVME_BOARD_FAIL;  // 无实例，直接失败槽
            continue;
        }

        int spawn_rc = 0;
        kthread_creating_package pkg{};
        char thread_name[32];
        klog::format_to(thread_name, sizeof(thread_name), "nvme_init_%u", (unsigned)i);
        pkg.func_raw   = (u64)nvme_init_thread_entry;
        pkg.args[0]    = (u64)&args[i];
        pkg.args[1]    = 0;
        pkg.args[2]    = 0;
        pkg.args[3]    = 0;
        pkg.args[4]    = 0;
        pkg.launch_pid = fast_get_processor_id();
        pkg.name       = thread_name;
        tids[i] = creat_kthread(&pkg, &spawn_rc);
        if (tids[i] == INVALID_TID || spawn_rc < 0) {
            pr_err("[NVMe] Failed to spawn init thread for node %u rc=%d\n",
                   (u32)i, spawn_rc);
            board[i] = NVME_BOARD_FAIL;
        } else {
            spawned++;
        }
    }

    pr_info("[NVMe] Spawned %u parallel init thread(s)\n", (u32)spawned);

    // ---- 3. ≤5s 轮询汇报画板（每轮 50us，全部成功提前退出）----
    u32 ok_count = 0;
    const bool all_ok = poll_report_board(board, n,
        NVME_PARALLEL_TIMEOUT_US, NVME_PARALLEL_POLL_US, &ok_count);

    klog::printk(all_ok ? klog::level::INFO : klog::level::WARNING,
                 "[NVMe] Parallel init: %u/%u OK%s\n",
                 (u32)ok_count, (u32)n,
                 all_ok ? " (all ready)" : " (timeout/partial fail)");

    // ---- 4. 收尸：全部线程退出后才释放画板/参数（防悬垂写）----
    if (!reap_threads(tids, n)) {
        pr_warn("[NVMe] Parallel init: straggler thread(s) alive, board/args leaked\n");
        return;
    }
    delete[] board;
    delete[] args;
    delete[] tids;
}

// ============================================================
// nvme_parallel_shutdown_all: 并行关机所有 NVMe 控制器
//
// 每个有效控制器并行 spawn 一个线程执行 shutdown()（删 I/O 队列 → CC.SHN=1
// → 等 CSTS.SHST=10b；主机资源保留），结果写共享 u64 汇报画板，主线程轮询
// （每轮 50us），全部完成提前退出。供全局关机路径调用。
//
// 画板超时不能再用固定的 5s：单控制器的等待预算是 max(RTD3E, 1s)，
// 盘报的 RTD3E 可能就超过 5s。这里取所有控制器的最大预算 + 1s 收尸余量。
// ============================================================
void nvme_parallel_shutdown_all()
{
    if (!NVMe_Controller::node_array || NVMe_Controller::controllers_count == 0) {
        pr_info("[NVMe] Parallel shutdown: nothing to do\n");
        return;
    }

    // 紧凑收集有效控制器（跳过空槽），同时汇总最长的单控制器预算
    const u32 total = NVMe_Controller::controllers_count;
    u32 live = 0;
    u32 max_shutdown_us = 0;
    for (u32 i = 0; i < total; i++) {
        NVMe_Controller* ctrl = NVMe_Controller::node_array[i].controller;
        if (!ctrl) continue;
        live++;
        if (ctrl->get_shutdown_timeout_us() > max_shutdown_us)
            max_shutdown_us = ctrl->get_shutdown_timeout_us();
    }
    if (live == 0) {
        pr_warn("[NVMe] Parallel shutdown: no active controller\n");
        return;
    }
    u64 board_timeout_us = (u64)max_shutdown_us + 1000 * 1000;
    if (board_timeout_us < NVME_PARALLEL_TIMEOUT_US)
        board_timeout_us = NVME_PARALLEL_TIMEOUT_US;

    // ---- 汇报画板 + 每线程参数（画板 0 = 进行中）----
    volatile u64* board = new volatile u64[live]();
    nvme_init_thread_arg* args = new nvme_init_thread_arg[live]();
    u64* tids = new u64[live]();

    u32 spawned = 0;
    u32 slot = 0;
    for (u32 i = 0; i < total; i++) {
        NVMe_Controller* ctrl = NVMe_Controller::node_array[i].controller;
        if (!ctrl) continue;

        args[slot].node_index = i;
        args[slot].ctrl       = ctrl;
        args[slot].report     = &board[slot];

        int spawn_rc = 0;
        kthread_creating_package pkg{};
        char thread_name[32];
        klog::format_to(thread_name, sizeof(thread_name), "nvme_shutdown_%u", (unsigned)i);
        pkg.func_raw   = (u64)nvme_shutdown_thread_entry;
        pkg.args[0]    = (u64)&args[slot];
        pkg.args[1]    = 0;
        pkg.args[2]    = 0;
        pkg.args[3]    = 0;
        pkg.args[4]    = 0;
        pkg.launch_pid = fast_get_processor_id();
        pkg.name       = thread_name;
        tids[slot] = creat_kthread(&pkg, &spawn_rc);
        if (tids[slot] == INVALID_TID || spawn_rc < 0) {
            pr_err("[NVMe] Failed to spawn shutdown thread for node %u rc=%d\n",
                   (u32)i, spawn_rc);
            board[slot] = NVME_BOARD_FAIL;
        } else {
            spawned++;
        }
        slot++;
    }

    pr_info("[NVMe] Spawned %u parallel shutdown thread(s)\n", (u32)spawned);

    // ---- 按最长单控制器预算轮询画板（每轮 50us，全部完成提前退出）----
    u32 ok_count = 0;
    const bool all_ok = poll_report_board(board, live,
        board_timeout_us, NVME_PARALLEL_POLL_US, &ok_count);

    klog::printk(all_ok ? klog::level::INFO : klog::level::WARNING,
                 "[NVMe] Parallel shutdown: %u/%u OK%s\n",
                 (u32)ok_count, (u32)live,
                 all_ok ? " (all down)" : " (timeout/partial fail)");

    // ---- 收尸：全部线程退出后才释放画板/参数（防悬垂写）----
    if (!reap_threads(tids, live)) {
        pr_warn("[NVMe] Parallel shutdown: straggler thread(s) alive, board/args leaked\n");
        return;
    }
    delete[] board;
    delete[] args;
    delete[] tids;
}
