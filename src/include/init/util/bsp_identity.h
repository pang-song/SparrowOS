#pragma once
/**
 * bsp_identity.h — init.elf 启动横幅里的「这次是哪颗核在跑」（CPUID 事实）
 *
 * 为什么日志第一屏必须有它
 * ----------------------
 *   init.elf 只有一个 BSP 在跑，但**那颗 BSP 是固件选出来的**：UEFI 把控制权
 *   交给哪个 AP 并不固定，同一台机器两次启动落到不同 APIC ID 是正常现象。
 *   而本项目在 init 里做的实验（行锤 R1/R2/R5）量与「核的类型」强相关 ——
 *   P 核与 E 核的内存级并行度、uncore 请求速率、`rdtsc` 之外的微架构行为
 *   都不是一回事。TSC 频率虽然不变，但可达的 ACT/s 会差一档。
 *
 *   所以每一次启动的日志开头都必须写清「这次是谁在跑」；否则两次启动的数
 *   对不上时，没法排除「换了一颗核」这个最廉价也最常见的解释。
 *
 * 输出（3 行，固定前缀 `bsp:`，便于宿主侧 grep）
 * --------------------------------------------
 *   bsp: vendor="..." brand="..."
 *   bsp: family=.. model=0x.. stepping=.. max_leaf=0x.. max_ext=0x.. l3=..KB
 *   bsp: apic=0x.. x2apic=.. hybrid=.. core_type=0x..(P-core|E-core) cpus=..
 *
 * 纪律
 * ----
 *   · 只读 CPUID，不写任何 MSR / 不做校准（TSC 校准归 init_time，时基只留一份）；
 *   · 不 halt、不返回错误：这台机器是什么核不影响启动，只影响实验的解释；
 *   · 必须在 serial_port_init() + init_ring_bind() 之后调用（要同时写串口与环）。
 */

#include <stdint.h>

/**
 * @brief 打印 BSP 身份事实（vendor / brand / 签名 / APIC ID / 混合核类型 / L3）。
 *
 * @param logical_processor_count 固件报的逻辑核数（0 = 未知，打 `cpus=?`）。
 *        用来说明「BSP 是从多少颗里选出来的」——单核机器上这个字段不影响结论，
 *        混合核机器上它是判断"选到 P 还是 E"的分母。
 */
void bsp_identity_report(uint32_t logical_processor_count);

/**
 * @brief 取 L3 统一缓存字节数（CPUID.04H 遍历，level==3）。
 *
 * init 侧另有消费者：行锤 R1 的「工作集是否突破 L3」判定（跨度 /
 * 每条 64B 行是否自逐出）。留这一个入口，避免两处各自遍历 CPUID.04H
 * 得到两份可能不一致的缓存尺寸。取不到返回 0（调用方按未知处理）。
 */
uint64_t bsp_l3_bytes();
