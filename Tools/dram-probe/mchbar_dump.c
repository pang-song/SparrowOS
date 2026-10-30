/*
 * mchbar_dump.c —— 读 Intel 客户端 SoC 的 MCHBAR 地址解码寄存器
 *
 * 对象：Core Ultra (Meteor Lake) H/U，寄存器语义见
 *       Intel-Core-Ultra-H-U-CFG-and-MEM-Registers §"MCHBAR Memory Controller"
 *
 * 为什么要有这个工具
 * ------------------
 * 行锤研究最缺的一环是 PA → {channel, bank group, bank, row} 的映射。
 * 手册里 MAD_INTER_CHANNEL / MAD_INTRA_CH0 / MAD_INTRA_CH1 直接给出了：
 *   - 通道宽度与大小（CH_WIDTH / CH_S_SIZE / CH_L_MAP）
 *   - bank group 位与哪个 DRAM 列地址位做 XOR（bg0hash / bg1hash / bg2hash）
 *   - 扩展 bank 哈希开关（decoder_ebh）与增强交织开关（eim）
 * 读出来就不必再用时序去反推，时序探针退化为"验证手段"。
 *
 * 访问路径
 * --------
 * MCHBAR 在 PCI 0:0.0 offset 0x48（bit0 = MCHBAREN，基址字段 41:17，128KB 对齐）。
 * 需要 root + /dev/mem；TXT 模式下这些寄存器会被锁，但只读不受影响。
 *
 * 编译: gcc -O2 -Wall -Wextra -o mchbar_dump mchbar_dump.c
 * 运行: sudo ./mchbar_dump
 */

#define _GNU_SOURCE
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>

#define PCI_CFG_PATH "/sys/bus/pci/devices/0000:00:00.0/config"
#define MCHBAR_OFF   0x48ULL
#define MCHBAR_MASK  0x3FFFFE0000ULL   /* bits 41:17 */
#define MCHBAR_SIZE  (128ULL * 1024)

/* MC0 共享区 D800h-DFFFh；MC1 整体 +10000h */
#define MC0_SHARED   0xD800ULL
#define MC1_SHARED   0x1D800ULL

static uint32_t rd32(volatile uint8_t *base, uint64_t off)
{
    return *(volatile uint32_t *)(base + off);
}

static uint64_t rd64(volatile uint8_t *base, uint64_t off)
{
    return *(volatile uint64_t *)(base + off);
}

/* ── 字段解码 ─────────────────────────────────────────────────────── */

static const char *ddr_type_str(unsigned v)
{
    switch (v) {
    case 1: return "DDR5";
    case 2: return "LPDDR5";
    case 3: return "LPDDR4";
    default: return "RSVD / 未配置";
    }
}

static const char *ch_width_str(unsigned v)
{
    switch (v) {
    case 0: return "x16";
    case 1: return "x32";
    case 2: return "x64";
    default: return "RSVD";
    }
}

/* bg0hash/bg1hash/bg2hash：选哪个 DRAM 列地址位 XOR 进对应 BG 位 */
static const char *hash_bit_str(unsigned v)
{
    switch (v) {
    case 0: return "disable (XOR 0)";
    case 1: return "A[6]";
    case 2: return "A[7]";
    case 3: return "A[8]";
    case 4: return "A[9]";
    case 5: return "A[10]";
    case 6: return "A[11] (DDR5 only)";
    default: return "reserved";
    }
}

static void dump_inter_channel(volatile uint8_t *m, uint64_t off, int mc)
{
    uint32_t v = rd32(m, off);
    printf("\n── MC%d  MAD_INTER_CHANNEL  @0x%" PRIx64 " = 0x%08x\n", mc, off, v);
    printf("   DDR_TYPE      (2:0)   = %u  %s\n", v & 7, ddr_type_str(v & 7));
    printf("   CH_L_MAP      (4)     = %u  → 虚拟通道 L 映射到物理通道 %u\n",
           (v >> 4) & 1, (v >> 4) & 1);
    unsigned ssz = (v >> 12) & 0xFF;
    printf("   CH_S_SIZE   (19:12)   = %u  → 通道 S 大小 %.1f GB\n",
           ssz, ssz * 0.5);
    printf("   CH_WIDTH    (28:27)   = %u  %s\n",
           (v >> 27) & 3, ch_width_str((v >> 27) & 3));
}

static void dump_intra(uint64_t off, uint32_t v, int mc, int ch)
{
    printf("\n── MC%d  MAD_INTRA_CH%d  @0x%" PRIx64 " = 0x%08x\n", mc, ch, off, v);
    printf("   dimm_l_map    (0)     = %u  → DIMM %u\n", v & 1, v & 1);
    printf("   eim           (8)     = %u  %s\n", (v >> 8) & 1,
           ((v >> 8) & 1) ? "Enhanced Interleaving ON" : "OFF");
    printf("   ecc         (13:12)   = %u\n", (v >> 12) & 3);
    unsigned ebh = (v >> 24) & 1;
    printf("   decoder_ebh   (24)    = %u  %s%s\n", ebh,
           ebh ? "扩展 bank 哈希 ON" : "OFF",
           ebh ? "（XaB / XbB）" : "");
    printf("   bg0hash     (17:15)   = %u  BG[0] ^= %s\n", (v >> 15) & 7, hash_bit_str((v >> 15) & 7));
    printf("   bg1hash     (20:18)   = %u  BG[1] ^= %s\n", (v >> 18) & 7, hash_bit_str((v >> 18) & 7));
    printf("   bg2hash     (23:21)   = %u  BG[2] ^= %s\n", (v >> 21) & 7, hash_bit_str((v >> 21) & 7));
}

static void dump_dimm(uint64_t off, uint32_t v, int mc, int ch)
{
    printf("\n── MC%d  MAD_DIMM_CH%d  @0x%" PRIx64 " = 0x%08x\n", mc, ch, off, v);
    printf("   DIMM L: size(6:0)=%u → %.1f GB   width(7)=%s   ranks(9)=%u\n",
           v & 0x7F, (v & 0x7F) * 0.5,
           ((v >> 7) & 1) ? "x16" : "x8",
           ((v >> 9) & 1) ? 2 : 1);
    printf("   DIMM S: size(22:16)=%u → %.1f GB   width(24)=%s   ranks(26)=%u\n",
           (v >> 16) & 0x7F, ((v >> 16) & 0x7F) * 0.5,
           ((v >> 24) & 1) ? "x16" : "x8",
           ((v >> 26) & 1) ? 2 : 1);
}

/*
 * 共享区里还有一批寄存器直接影响行锤实验的设计，比拓扑本身更值钱：
 *
 *   0xD838 PM_OPP_SREF_IDLE_TIMER  "多少 DCLK 内没有事务就进 self refresh"
 *          → 这正是"row 被读完就不保持打开"的机制嫌疑
 *   0xD8C0 PWM_ACT_COUNT           "统计 MC 发出的 ACT 命令条数"
 *          → 现成的激活速率仪表，throughput 法不用再靠统计推断
 *   0xE048/E04C ECCERRLOG0/1       记录出错访问的 bank/rank/row/col
 *          → DDR5 on-die ECC 的 oracle，阶段 3 的观测手段
 *   0xE138 TC_ACT                  tRCD / tRRD_sg / tRRD_dg / tFAW
 *   0xE438 RFP                     refresh 参数
 *   0xE40C TC_REFm                 tRFM
 *   0xE050 TC_PWRDN                tXP / tCKE
 */
static void dump_extended(volatile uint8_t *base)
{
    printf("\n=== MC0 共享区：影响实验设计的寄存器 ===\n");

    uint32_t sref = rd32(base, 0xD838);
    printf("\n0xD838  PM_OPP_SREF_IDLE_TIMER = 0x%08x  (%u)\n", sref, sref);
    printf("        空闲 %u 个 DCLK 无事务 -> 进 self refresh（默认 0x200）\n", sref);

    printf("\n0xD840  PWM_TOTAL_REQCOUNT    = %" PRIu64 "\n", rd64(base, 0xD840));
    printf("0xD858  PWM_RDCAS_COUNT       = %" PRIu64 "\n", rd64(base, 0xD858));
    printf("0xD8A0  PWM_WRCAS_COUNT       = %" PRIu64 "\n", rd64(base, 0xD8A0));
    printf("0xD8B0  PWM_NON_SR_COUNT      = %" PRIu64 "\n", rd64(base, 0xD8B0));
    printf("0xD8C0  PWM_ACT_COUNT         = %" PRIu64 "   <- 硬件 ACT 计数器\n",
           rd64(base, 0xD8C0));

    printf("\n0xDA10  OS_TELEMETRY_CONTROL MC0 = 0x%08x   EnableOSTelemetry = %u\n",
           rd32(base, 0xDA10), rd32(base, 0xDA10) & 1u);
    printf("0x1DA10 OS_TELEMETRY_CONTROL MC1 = 0x%08x   EnableOSTelemetry = %u\n",
           rd32(base, 0x1DA10), rd32(base, 0x1DA10) & 1u);
    printf("0x1D8C0 PWM_ACT_COUNT      MC1 = %" PRIu64 "\n", rd64(base, 0x1D8C0));

    printf("\n0xE048  ECCERRLOG0            = 0x%08x\n", rd32(base, 0xE048));
    printf("0xE04C  ECCERRLOG1            = 0x%08x   (ERRBANKGROUP / ERRCOL / ERRROW)\n",
           rd32(base, 0xE04C));

    printf("\n0xE138  TC_ACT                = 0x%016" PRIx64 "  (tRCD/tRRD_sg/tRRD_dg/tFAW)\n",
           rd64(base, 0xE138));
    printf("0xE438  RFP                   = 0x%08x    (refresh 参数)\n", rd32(base, 0xE438));
    printf("0xE40C  TC_REFm               = 0x%08x    (tRFM)\n", rd32(base, 0xE40C));
    printf("0xE050  TC_PWRDN              = 0x%016" PRIx64 "  (tXP / tCKE)\n",
           rd64(base, 0xE050));
}


/*
 * 写 MMIO 前的最后一道闸：确认目标物理区间不是 System RAM。
 *
 * 唯一的真实破坏场景是"MCHBAR 基址算错，结果写进了内存"。这里直接读
 * /proc/iomem，只要该区间与任何一条 System RAM 重叠，就拒绝写入。
 */
static int range_is_system_ram(uint64_t base, uint64_t len, char *hit, size_t hitlen)
{
    FILE *f = fopen("/proc/iomem", "r");
    if (!f) return -1;              /* 读不到就不敢下结论 */

    char line[256];
    uint64_t end = base + len;
    int overlapped = 0;
    int valid = 0;      /* 见到过至少一个非零区间才敢下"安全"结论 */

    while (fgets(line, sizeof(line), f)) {
        unsigned long long s, e;
        int n = 0;
        if (sscanf(line, "%llx-%llx : %n", &s, &e, &n) != 2) continue;
        if (s == 0 && e == 0) continue;   /* kptr_restrict 打码后的假区间 */
        valid = 1;
        if (!strstr(line + n, "System RAM")) continue;
        if ((uint64_t)s < end && base < (uint64_t)e) {
            overlapped = 1;
            if (hit && hitlen) {
                snprintf(hit, hitlen, "%s", line);
                if (hit[0] && hit[strlen(hit) - 1] == '\n')
                    hit[strlen(hit) - 1] = 0;
            }
            break;
        }
    }
    fclose(f);
    if (!valid) return -1;      /* 全是 0-0，说明地址被打码，判不了 */
    return overlapped;
}

/*
 * OS_TELEMETRY_CONTROL (0xDA10) bit0 = EnableOSTelemetry
 *   手册："Enable OS Telemetry of: PWM_ACT_COUNT, PWM_DDR_SUBCHx_REQ_OCCUPANCY"
 * 默认值为 0 —— 这就是 PWM_ACT_COUNT 看上去几乎不动的根因：
 * 不清这一位，计数器只在它自己的 PWM 窗口里累加，不反映真实 ACT 流量。
 */
static int set_telemetry(volatile uint8_t *base, int on)
{
    /* OS_TELEMETRY_CONTROL 每个 MC 一份：MC0 @0xDA10，MC1 @0x1DA10 */
    const uint64_t offs[2] = { 0xDA10, 0x1DA10 };
    int enabled = 0;

    for (int i = 0; i < 2; i++) {
        uint32_t v  = rd32(base, offs[i]);
        uint32_t nv = on ? (v | 1u) : (v & ~1u);
        if (nv != v)
            *(volatile uint32_t *)(base + offs[i]) = nv;
        if (rd32(base, offs[i]) & 1u) enabled++;
    }
    return enabled;
}

/* --act SEC：在给定时间窗内采样 PWM_ACT_COUNT，得到真实激活速率 */
static int sample_act_rate(volatile uint8_t *base, int seconds)
{
    uint64_t a0 = rd64(base, 0xD8C0);
    printf("采样 %d 秒 ...\n", seconds);
    sleep((unsigned)seconds);
    uint64_t a1 = rd64(base, 0xD8C0);

    if (a1 == a0) {
        printf("PWM_ACT_COUNT 未变化（= %" PRIu64 "）\n", a0);
        printf("  → 计数器可能默认关闭，或 PMON 未使能\n");
        return 1;
    }
    printf("ACT: %" PRIu64 " -> %" PRIu64 "  增量 %" PRIu64 "  = %.2f M ACT/s\n",
           a0, a1, a1 - a0, (double)(a1 - a0) / (double)seconds / 1e6);
    return 0;
}

/* ── main ─────────────────────────────────────────────────────────── */

int main(int argc, char **argv)
{
    int  act_sec = 0;
    int  tel     = -1;          /* -1 = 不改, 0 = 关, 1 = 开 */
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--act") && i + 1 < argc) {
            act_sec = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--telemetry") && i + 1 < argc) {
            tel = strcmp(argv[++i], "off") ? 1 : 0;
        } else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            printf("用法: mchbar_dump [--act SEC] [--telemetry on|off]\n");
            printf("  --act SEC             采样 PWM_ACT_COUNT 得到激活速率\n");
            printf("  --telemetry on|off    开关 OS_TELEMETRY_CONTROL(0xDA10).bit0\n");
            return 0;
        } else {
            fprintf(stderr, "未知参数: %s\n", argv[i]);
            return 1;
        }
    }

    /* 1) 从 PCI 配置空间取 MCHBAR */
    int cfg = open(PCI_CFG_PATH, O_RDONLY);
    if (cfg < 0) {
        fprintf(stderr, "打不开 %s（需要 root）\n", PCI_CFG_PATH);
        return 1;
    }
    uint32_t lo = 0, hi = 0;
    if (pread(cfg, &lo, 4, MCHBAR_OFF) != 4 ||
        pread(cfg, &hi, 4, MCHBAR_OFF + 4) != 4) {
        fprintf(stderr, "读 PCI 配置空间失败（offset 0x48 超出非特权可见的 64 字节，需 root）\n");
        return 1;
    }
    close(cfg);

    uint64_t raw = ((uint64_t)hi << 32) | lo;
    uint64_t mchbar = raw & MCHBAR_MASK;

    printf("== MCHBAR\n");
    printf("   PCI 0:0.0 +0x48 = 0x%016" PRIx64 "\n", raw);
    printf("   MCHBAREN (bit0) = %" PRIu64 "\n", raw & 1);
    printf("   MCHBAR 基址     = 0x%012" PRIx64 "\n", mchbar);

    if (!(raw & 1)) {
        fprintf(stderr, "MCHBAREN=0，寄存器窗口未使能\n");
        return 1;
    }
    {
        char hit[256] = { 0 };
        int bad = range_is_system_ram(mchbar, MCHBAR_SIZE, hit, sizeof(hit));
        printf("   与 System RAM 重叠  : %s\n",
               bad < 0 ? "无法判定（读不到 /proc/iomem）" : bad ? "是 —— 危险，禁止写入" : "否（安全）");
        if (bad > 0) printf("   重叠区间            : %s\n", hit);
    }
    if (!mchbar) {
        fprintf(stderr, "MCHBAR 基址为 0\n");
        return 1;
    }

    /* 2) 映射 MCHBAR */
    int rw  = 1;
    int mem = open("/dev/mem", O_RDWR | O_SYNC);
    if (mem < 0) {
        rw = 0;
        mem = open("/dev/mem", O_RDONLY | O_SYNC);
    }
    if (mem < 0) {
        fprintf(stderr, "打不开 /dev/mem（需要 root）\n");
        return 1;
    }
    void *m = mmap(NULL, MCHBAR_SIZE, rw ? (PROT_READ | PROT_WRITE) : PROT_READ,
                   MAP_SHARED, mem, (off_t)mchbar);
    if (m == MAP_FAILED) {
        fprintf(stderr, "mmap MCHBAR 失败（CONFIG_STRICT_DEVMEM 可能拦住了）\n");
        return 1;
    }
    volatile uint8_t *base = (volatile uint8_t *)m;

    /* 3) 转储 */
    for (int mc = 0; mc < 2; mc++) {
        uint64_t off = (mc == 0) ? MC0_SHARED : MC1_SHARED;
        printf("\n═══ Memory Controller %d ═══\n", mc);
        dump_inter_channel(base, off + 0x00, mc);
        for (int ch = 0; ch < 2; ch++) {
            uint64_t o = off + 0x04 + (uint64_t)ch * 4;
            dump_intra(o, rd32(base, o), mc, ch);
        }
        for (int ch = 0; ch < 2; ch++) {
            uint64_t o = off + 0x0C + (uint64_t)ch * 4;
            dump_dimm(o, rd32(base, o), mc, ch);
        }
    }

    if (tel >= 0) {
        printf("\n=== OS Telemetry 开关 ===\n");
        if (!rw) {
            printf("  /dev/mem 只读，无法改 0xDA10\n");
        } else {
            char hit[256] = { 0 };
            int bad = range_is_system_ram(mchbar, MCHBAR_SIZE, hit, sizeof(hit));
            if (bad != 0) {
                fprintf(stderr, "  拒绝写入：MCHBAR 区间与 System RAM 重叠或无法确认\n");
                if (bad > 0) fprintf(stderr, "    重叠行: %s\n", hit);
                munmap(m, MCHBAR_SIZE);
                close(mem);
                return 1;
            }
            uint32_t b0 = rd32(base, 0xDA10), b1 = rd32(base, 0x1DA10);
            int now = set_telemetry(base, tel);
            printf("  MC0 0xDA10 : 0x%08x -> 0x%08x\n", b0, rd32(base, 0xDA10));
            printf("  MC1 0x1DA10: 0x%08x -> 0x%08x\n", b1, rd32(base, 0x1DA10));
            printf("  已使能 %d / 2 个 MC\n", now);
        }
    }

    if (act_sec > 0) {
        printf("\n=== 激活速率采样 ===\n");
        sample_act_rate(base, act_sec);
    } else {
        dump_extended(base);
    }

    printf("\n提示\n");
    printf("  - 全 0 说明 BIOS 未配置该通道（该通道没插内存），或寄存器被 TXT 锁住只读返回 0\n");
    printf("  - CH_WIDTH 对 DDR5 SODIMM 应为 x32（一条 DIMM 的两个 32-bit 半区 = MC 的 Ch0/Ch1）\n");
    printf("  - bg*hash 非 0 时，bank 选择依赖 DRAM 列地址位 A[6..11]，\n");
    printf("    换算成系统物理地址位再喂给 dram-probe 做交叉验证\n");
    printf("  - PM_OPP_SREF_IDLE_TIMER 很小 + 空闲即进 self refresh => row 不可能保持打开\n");
    printf("  - PWM_ACT_COUNT 默认不在统计真实 ACT！先 --telemetry on 打开 0xDA10.bit0\n");

    munmap(m, MCHBAR_SIZE);
    close(mem);
    return 0;
}
