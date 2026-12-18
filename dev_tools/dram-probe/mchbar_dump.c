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
#include <time.h>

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


/* ════════════════════════════════════════════════════════════════════
 * 刷新窗口：per-row 刷新间隔到底是 64 ms 还是 32 ms
 *
 * 为什么这值得一个专门的小节
 * --------------------------
 * 行锤的判据是"一条 row 在一个刷新窗口里被开合多少次"。窗口取错 2 倍，
 * 对外报的倍数（×1.79 之类）就全错。这个数不能靠"JEDEC 说是 64ms"糊过去，
 * 也不能靠"tREFI 只有一半所以是 2× 刷新"猜 —— 两者差着密度和刷新率两件事。
 *
 * 三处独立读数，缺一不可：
 *
 *   ① TC_RFTP.tREFI（每个通道一份）—— MC **实际**编程的平均刷新间隔。
 *      注意它是"每发一条 REF 的间隔"，不是"某条 row 的刷新间隔"；
 *      两者差着 rows_per_bank 倍，别混。
 *
 *   ② DDR_PTM_CTL(0x5880).REFRESH_2X_MODE[3:2] —— 2× 刷新**允许不允许**。
 *      00 = 永不 2×；01 = WARM/HOT 时 2×；10 = 只有 HOT 时 2×。
 *      这是 pcode 的温控策略，不是我们能改的，但读出来就知道"会不会被暗中加倍"。
 *
 *   ③ RANK_TEMPERATURE(通道+0x424) —— 每 rank 一个字节，手册原文：
 *      "DIMM/Subchannel X Rank Y Refresh Rate ... 例如 DDR5 1x ref rate 是 0x2"。
 *      → 直接读它就知道 MC 认的是 1× 还是 2×，不用再推。
 *
 * 判读规则：① 给出间隔，②③ 给出倍率。
 *   1× ⇒ per-row 窗口 = tREFW = 64 ms（这是 1× 的定义，与 rows_per_bank 无关，
 *         因为 tREFI 本身就是按 tREFW/rows_per_bank 定的）。
 *   2× ⇒ 窗口 = 32 ms。
 * 所以**不需要知道行数**也能定窗口；行数只用于反算自洽性（tREFI×rows 应该落在
 * tREFW 附近，对不上就说明密度/字宽假设错了）。
 * ════════════════════════════════════════════════════════════════════ */

/* 通道窗口基址：MC0 ch0=0xE000, ch1=0xE800；MC1 整体 +0x10000 */
static uint64_t chan_base(int mc, int ch)
{
    return 0xE000ULL + (uint64_t)mc * 0x10000ULL + (uint64_t)ch * 0x800ULL;
}

static const char *refresh_2x_str(unsigned v)
{
    switch (v) {
    case 0: return "00 = 禁用（永不 2× 刷新）";
    case 1: return "01 = 热状态 WARM/HOT 时启用 2×";
    case 2: return "10 = 只有 HOT 时启用 2×";
    default: return "11 = 非法（iMC 会断言）";
    }
}

/* 手册只说 DDR5 1x = 0x2、默认 0x9 是 LPDDR5 1x；其余取值不猜，原样打出来。 */
static const char *rate_code_str(unsigned v)
{
    switch (v) {
    case 0x2: return "DDR5 1×（手册原文举例值）";
    case 0x9: return "LPDDR5 1×（复位默认值）";
    default:  return "未列值（原样落盘，不猜）";
    }
}

static void dump_refresh_window(volatile uint8_t *base, double tck_ns, int tck_ok)
{
    printf("\n=== 刷新窗口：per-row 间隔是 64 还是 32 ms ===\n");
    if (tck_ok)
        printf("   tCK = %.4f ns（由 DCLK × gear 换算；见 --dclk）\n", tck_ns);
    else
        printf("   tCK **不可信** → 本节的 ns/µs 列一律不打印，只看 tCK 计数。\n"
               "   （宁可缺一列，也不让一个\"看起来合理\"的换算数混进日志——\n"
               "     上一次就是 0.88%% 与 88.57%% 这种错，比崩溃难抓。）\n");

    /* ② 2× 刷新策略 */
    uint32_t ptm = rd32(base, 0x5880);
    unsigned mode = (ptm >> 2) & 3u;
    printf("\n0x5880  DDR_PTM_CTL          = 0x%08x\n", ptm);
    printf("        REFRESH_2X_MODE(3:2) = %u  %s\n", mode, refresh_2x_str(mode));
    printf("        其余策略位：CLTM(1)=%u OLTM(0)=%u EXTTS(4)=%u DISABLE_DRAM_TS(7)=%u"
           " LOCK_PTM_REGS(5)=%u\n",
           (ptm >> 1) & 1u, ptm & 1u, (ptm >> 4) & 1u, (ptm >> 7) & 1u, (ptm >> 5) & 1u);
    if (mode != 0)
        printf("        ⚠ 非 0：热状态到了会**自动**把 tREFI 砍半 → 窗口变 32 ms。"
               "每次跑必须同屏记热状态，否则跨跑不可比。\n");

    for (int mc = 0; mc < 2; mc++) {
        for (int ch = 0; ch < 2; ch++) {
            uint64_t cb = chan_base(mc, ch);
            uint64_t v  = rd64(base, cb + 0x4A0);
            uint32_t rt = rd32(base, cb + 0x424);
            uint32_t rfp = rd32(base, cb + 0x438);

            unsigned t_refi   = (unsigned)(v & 0x3FFFFu);
            unsigned t_rfc    = (unsigned)((v >> 18) & 0x1FFFu);
            unsigned t_refi9  = (unsigned)((v >> 32) & 0xFFu);
            unsigned t_rfcpb  = (unsigned)((v >> 40) & 0x7FFu);
            unsigned t_refsbrd= (unsigned)((v >> 51) & 0xFFu);

            printf("\n── MC%d CH%d  TC_RFTP @0x%" PRIx64 " = 0x%016" PRIx64 "\n",
                   mc, ch, cb + 0x4A0, v);
            if (v == 0 || t_refi == 0) {
                printf("   tREFI = 0 —— 该通道未配置（没插内存），跳过\n");
                continue;
            }
            if (tck_ok) {
                printf("   tREFI   (17:0)  = %u tCK = %.1f ns  ← 刷新**命令**间隔\n",
                       t_refi, t_refi * tck_ns);
                printf("   tRFC    (30:18) = %u tCK = %.1f ns\n", t_rfc, t_rfc * tck_ns);
                printf("   tREFIx9 (39:32) = %u ×1024 tCK = %.1f us（= %.2f × tREFI，"
                       "刷新可被推迟的上限，**不是窗口**）\n",
                       t_refi9, t_refi9 * 1024.0 * tck_ns / 1000.0,
                       (double)t_refi9 * 1024.0 / (double)t_refi);
                printf("   tRFCpb  (50:40) = %u tCK = %.1f ns（per-bank 刷新时序；非 0 只说明"
                       "该时序被编程，不代表当前用 REFpb）\n", t_rfcpb, t_rfcpb * tck_ns);
                printf("   tREFSBRD(58:51) = %u tCK = %.1f ns（REFsb → ACT）\n",
                       t_refsbrd, t_refsbrd * tck_ns);
                /* 自洽性反查：1x 时 rows/bank = tREFW / tREFI */
                printf("   ⇒ rows/bank ≈ 64ms / tREFI = %.0f（应落在 32768 = 2^15 附近；"
                       "若算出 65536 说明这个密度不可能按 1x 刷完 64ms）\n",
                       64000000.0 / (t_refi * tck_ns));
            } else {
                printf("   tREFI(17:0)=%u  tRFC(30:18)=%u  tREFIx9(39:32)=%u"
                       "  tRFCpb(50:40)=%u  tREFSBRD(58:51)=%u\n",
                       t_refi, t_rfc, t_refi9, t_rfcpb, t_refsbrd);
            }

            printf("   RANK_TEMPERATURE @0x%" PRIx64 " = 0x%08x\n", cb + 0x424, rt);
            for (int b = 0; b < 4; b++) {
                unsigned code = (rt >> (b * 8)) & 0xFFu;
                const char *name = (b == 0) ? "SCH0/Rank0" : (b == 1) ? "SCH0/Rank1"
                                 : (b == 2) ? "SCH1/Rank0" : "SCH1/Rank1";
                printf("      %s 刷新率码 = 0x%x  %s\n", name, code, rate_code_str(code));
            }
            printf("   RFP @0x%" PRIx64 " = 0x%08x  (oref_ri=%u  hp_wm=%u  panic_wm=%u)\n",
                   cb + 0x438, rfp, rfp & 0xFFu, (rfp >> 8) & 0xFu, (rfp >> 12) & 0xFu);
        }
    }

    printf("\n判读\n");
    printf("  · **窗口 = tREFW**：1× ⇒ 64 ms；2× ⇒ 32 ms。与 rows_per_bank 无关 ——\n"
           "    tREFI 本来就是按 tREFW / rows_per_bank 定额的（所以 tREFI 随密度减半\n"
           "    ≠ 开了 2×：前者是行数变多，后者是刷新变勤。这两件事混在一起就是\n"
           "    \"本机 2× 刷新\"那次误判的来源）。\n");
    if (mode == 0)
        printf("  · REFRESH_2X_MODE=00 ⇒ 温控加倍**永远不会**发生，tREFI 是最终值 → "
               "窗口 = 64 ms。\n");
    printf("  · RANK_TEMPERATURE 只有\"DDR5 1×=0x2\"一个手册举例；读到 0x0/0x1 属未列值，\n"
           "    **不作为判据**（判据是 tREFI + REFRESH_2X_MODE，两个都是硬的）。\n");
    printf("  · 别把 tREFI 当 row 刷新间隔：差着 rows_per_bank 倍（一次真实的口径事故）。\n");
}

/* 自测 DCLK：空闲 500 ns 就进自刷新，计数器会停走，所以先让 MC 一直有请求。
 * 读 PWM_NON_SR_COUNT(0xD8B0) 的增量 / 实际秒数 = DCLK。
 * gear 从 SC_GS_CFG(0xE088).bit31 取：0=Gear2, 1=Gear4；tCK 频率 = gear × DCLK。 */
static double measure_dclk(volatile uint8_t *base, int seconds, unsigned *gear_out)
{
    size_t sz = 64u << 20;
    unsigned char *buf = malloc(sz);
    if (!buf) return 0.0;
    memset(buf, 1, sz);

    uint64_t c0 = rd64(base, 0xD8B0);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    double el = 0.0;
    while (el < (double)seconds) {
        for (size_t i = 0; i < sz; i += 64) buf[i] ^= 1u;
        clock_gettime(CLOCK_MONOTONIC, &t1);
        el = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
    }
    uint64_t c1 = rd64(base, 0xD8B0);

    uint64_t gs = rd64(base, 0xE088);
    unsigned gear = ((gs >> 31) & 1u) ? 4u : 2u;
    if (gear_out) *gear_out = gear;

    free(buf);
    printf("  PWM_NON_SR_COUNT 0x%016" PRIx64 " -> 0x%016" PRIx64 "  增量 %" PRIu64
           " / %.3f s\n", c0, c1, c1 - c0, el);
    if (el <= 0.0) return 0.0;
    return (double)(c1 - c0) / el / 1e6;   /* MHz */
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

/* 只改一位再读回：恢复用户的原始 telemetry 设置用 */
static void set_telemetry_bit(volatile uint8_t *base, uint64_t off, int on)
{
    uint32_t v  = rd32(base, off);
    uint32_t nv = on ? (v | 1u) : (v & ~1u);
    if (nv != v) *(volatile uint32_t *)(base + off) = nv;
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
    int  dclk_sec = 0;          /* >0 则自测 DCLK */
    double tck_ps = 358.0;      /* 默认值来自 init.elf 实测（DDR5-5600） */
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--act") && i + 1 < argc) {
            act_sec = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--telemetry") && i + 1 < argc) {
            tel = strcmp(argv[++i], "off") ? 1 : 0;
        } else if (!strcmp(argv[i], "--dclk") && i + 1 < argc) {
            dclk_sec = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--tck-ps") && i + 1 < argc) {
            tck_ps = atof(argv[++i]);
        } else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            printf("用法: mchbar_dump [--act SEC] [--telemetry on|off] [--dclk SEC] [--tck-ps PS]\n");
            printf("  --act SEC             采样 PWM_ACT_COUNT 得到激活速率\n");
            printf("  --telemetry on|off    开关 OS_TELEMETRY_CONTROL(0xDA10).bit0\n");
            printf("  --dclk SEC            自测 DCLK（忙等 SEC 秒），并据此算 tCK\n");
            printf("  --tck-ps PS           直接给 tCK 皮秒（默认 358，DDR5-5600）\n");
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

    /* 刷新窗口：tCK 可由 --dclk 自测（忙等 + PWM_NON_SR_COUNT），否则用 --tck-ps */
    {
        double tck_ns = tck_ps / 1000.0;
        int    tck_ok = 1;
        if (dclk_sec > 0) {
            printf("\n=== DCLK 自测（%d s）===\n", dclk_sec);
            /* ⚠ 必须先开 telemetry：OS_TELEMETRY_CONTROL.bit0=0 时，PWM_NON_SR_COUNT
             *   只在它自己的 PWM 窗口里累加 —— 关着测会读出 20 kHz 量级的垃圾，
             *   然后一路换算成 tCK=11 µs 这种"看起来像个数"的假值。 */
            char hit[256] = { 0 };
            int bad = range_is_system_ram(mchbar, MCHBAR_SIZE, hit, sizeof(hit));
            uint32_t prev0 = rd32(base, 0xDA10) & 1u;
            uint32_t prev1 = rd32(base, 0x1DA10) & 1u;
            int wrote = 0;
            if (rw && bad == 0) {
                set_telemetry(base, 1);
                wrote = 1;
                printf("  已临时打开 OS_TELEMETRY_CONTROL.bit0（结束后原样恢复）\n");
            } else {
                printf("  ⚠ 无法打开 telemetry（/dev/mem 只读或区间不安全）→ "
                       "读数不可信，改用 --tck-ps\n");
            }

            unsigned gear = 0;
            double dclk_mhz = wrote ? measure_dclk(base, dclk_sec, &gear) : 0.0;

            if (wrote) {   /* 恢复原值 */
                if (!prev0) set_telemetry_bit(base, 0xDA10, 0);
                if (!prev1) set_telemetry_bit(base, 0x1DA10, 0);
            }

            /* 闸门：DCLK 落在 [100, 4000) MHz 之外一律判不可信，绝不换算 */
            if (dclk_mhz >= 100.0 && dclk_mhz < 4000.0) {
                tck_ns = 1000.0 / (dclk_mhz * (double)gear);
                printf("  DCLK = %.1f MHz   gear = %u   tCK = %.4f ns (= %.0f ps)\n",
                       dclk_mhz, gear, tck_ns, tck_ns * 1000.0);
                if (tck_ns > 0.2 && tck_ns < 2.0) {
                    printf("  自检 PASS：DDR5-5600 应为 357~358 ps；CL46 应落在 16.4~16.5 ns\n");
                } else {
                    printf("  自检 FAIL：%.0f ps 不是任何 DDR5 的 tCK → 丢弃自测值，"
                           "退回 --tck-ps=%.0f\n", tck_ns * 1000.0, tck_ps);
                    tck_ns = tck_ps / 1000.0;
                }
            } else {
                printf("  ⚠ DCLK 读数 %.3f MHz 不可信（计数器未使能或 MC 在自刷新），"
                       "退回 --tck-ps=%.0f\n", dclk_mhz, tck_ps);
                tck_ns = tck_ps / 1000.0;
            }
            if (tck_ns < 0.2 || tck_ns > 2.0) tck_ok = 0;
        }
        dump_refresh_window(base, tck_ns, tck_ok);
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
