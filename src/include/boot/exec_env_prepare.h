#pragma once
#include "abi/base_types.h"
#include <abi/boot.h>
#include <abi/src_loc.h>

// ════════════════════════════════════════════════════════════════
// exec_env_prepare — 环境准备（三阶段 boot 的第一阶段）
//
// 特殊约束（为什么独立成文件）：
//   - 本函数运行于"无 kout / 无输出子系统"的摸黑阶段——一切失败只能裸停机
//     （boot_halt），绝不依赖 bsp_kout / RawFB 之后的任何打印能力
//   - 它是 kernel.elf 侧最早执行的业务函数：信息包校验 + 资产只读视图 →
//     探针 → 一等字段落账 → 三个必需资产初始化 → 账本收养 + 堆上线
//   - 约束只在此文件内生效，不污染 basic_init / truly_start
//
// 职责顺序：
//   ① info_pkg_validate + asset_view_init
//                                        信息包一次校验 → 只读视图（不依赖堆）
//   ② g_env = probe_env()               探针（KVM/TCG/裸机）
//   ③ 一等字段落账（零拷贝）            phymem_segments 直指包内表 / free_segs 索引式
//                                        （adopt 只存只读指针，按需解析，不复制）
//   ④ 资产读取                           asset_find（只读，指向常驻包页；无 deal）
//   ⑤ 早期 panic 支撑                    "phyaddr_window mem" → Kspace_phyaddr_access_window
//                                        （二级重链钥匙，后续 PhyAddrAccessor 也依赖）
//                                        + "hpet_mmio mem" → HPET readonly_timer
//                                        （保证第一条可能崩溃即可调时间戳；符号表
//                                        不再是资产，由 basic_init 在 mem_init() 后
//                                        经 ksym_private_init() 建立私有区间）
//   ⑥ 输出子系统链路 (init_output_subsystem)
//                                        "ring_log blob" "gop_framebuffer mem"
//                                        "gop_info blob" → DmesgRingBuffer / RawFB
//                                        → textconsole_GoP::Init+Clear → serial_init_stage1
//                                        → init_printk_bringup()（此后启动期日志可打印；
//                                          kout 已下线，不存在 kout.Init 这一步）
//   ⑦ page_frame_state_mgr 收养           adopt("pages_arr mem" 资产 +
//                                         free_segs_descriptors_table)，接管 mem_map
//                                         权威账本，供 early_alloc 早期分配
//   ⑧ FPA + 多堆上线                      FreePagesAllocator::Init（结尾
//                                         early_alloc_close）→ multi_heap_enable；
//                                         此后才允许 new/delete（链接堆已删除）
//
// 调用方：_kernel_Init asm（kernel_entry.asm）在 basic_init 之前调用。
// ════════════════════════════════════════════════════════════════

// 换乘参数（D2，见 Docs/init_init/init_v4_init_tmp_table.md
// 「补充：换乘参数 —— arg0 / arg1」）。E2 换表后低半只留 init 映像本体，
// 包与窗口都得由 init 显式交付，入口不得自行推导：
//   pkg_va       — arg0：信息包在 kernel 世界页表下的 VA（= 窗口基址 + pkt_pa），
//                  落地即可解引用（magic / 包内偏移校验在 info_pkg_validate 内）
//   window_vbase — arg1：kernel 世界 identical_window 的基址（pbase=0 的偏移保持
//                  窗口），kernel 侧一切物理访问 = window_vbase + pa
// 本函数第一件事即把 window_vbase 写进 main_window_vbase（PHYACC_VA 就绪），
// 之后读包/读资产全程走 VA；"包是 PA"的旧假设已废除。
extern "C" void exec_env_prepare(init_to_kernel_header_v2* pkg_va, u64 window_vbase);
