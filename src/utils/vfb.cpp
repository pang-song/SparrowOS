/**
 * @file vfb.cpp
 * @brief vFB 验收层实现：RawFB_t 多实例的名录 + 生命周期（kshell `vfb` 命令组）
 *
 * 设计意图 / 决策依据见 include/shell/vfb.h 头注释。此处只记实现侧的坑：
 *
 *   · 内存走 `__wrapped_pgs_valloc/vfree`（FPA 页 + 内核 VM 映射，返回可写 VA）——
 *     与真 FB 的「UEFI 继承物理页」路线不同，这里是我们自己造的一块普通内存。
 *   · 出生即全零：既给宿主一个确定的初始态（黑屏），也避免把残留 RAM 泄给宿主/模型。
 *   · `fb_paddr` 经 v_to_phyaddrtraslation 取（宿主想走 pmemsave 时好用）；
 *     RawFB_t 自己【不读】该字段，取不到时置 0 无害。
 *   · 本层【不自造 error-tree 叶】：内部逻辑错误一律用占位 FAIL（module=MEMORY、
 *     location/event 留 0），错误码拓扑归设计方编排（见 KERNEL_DISCIPLINE §十）。
 *     纯参数错误镜像 mem_kshell_commands.cpp 的既有风格：打印 + 返回 KURD_t{}。
 *   · 不用 STL / libc；tag 拷贝与比对全部内联手写。
 *
 * 验证：ninja -C build kernel.elf（见文件尾「验证」注记）。
 */
#include "shell/vfb.h"
#include "shell/kshell_v2.h"
#include "shell/kshell_commands.h"     // token_to_uint64
#include "log/exec_log_slice.h"
#include "memory/kpoolmemmgr.h"        // 全局 operator new（placement new 声明）
#include "memory/all_pages_arr.h"      // __wrapped_pgs_valloc / __wrapped_pgs_vfree
#include "memory/AddresSpace.h"        // KspacePageTable::v_to_phyaddrtraslation
#include "arch/x86_64/core_hardwares/primitive_gop.h"  // RawFB_t 完整类型
#include "efi.h"                       // EFI_GRAPHICS_PIXEL_FORMAT 枚举（本文件唯一 EFI 依赖）
#include "util/OS_utils.h"             // ksetmem_32 / strlen_in_kernel / strcmp_in_kernel

// ════════════════════════════════════════════════════════════════
// 名录 + 实例存储
//
//   名录（POD，宿主可寻址）与实例对象分开：
//     · g_vfb_roster  = 对外快照（无 RawFB_t 依赖，可用于 gdb 直接读）
//     · g_vfb_storage = RawFB_t 的对象存储（.bss + placement new，全局构造被禁）
//     · g_vfb_inst    = 槽位占用标记（nullptr = 空槽）
// ════════════════════════════════════════════════════════════════
vfb_entry_t g_vfb_roster[vfb_cfg::MAX_VFB] = {};

alignas(RawFB_t) static uint8_t g_vfb_storage[vfb_cfg::MAX_VFB][sizeof(RawFB_t)];
static RawFB_t*                 g_vfb_inst[vfb_cfg::MAX_VFB];   // nullptr = 空槽

// ════════════════════════════════════════════════════════════════
// 策略叶 / 策略树
// ════════════════════════════════════════════════════════════════
static const vfb_policy_t POL_DEFAULT  = { page_state_t::kernel_pinned, 12, true };
// 大帧：4MB 对齐（大 FB 用大页对齐，减少映射项；tag 以 "big" 开头触发）
static const vfb_policy_t POL_BIGFRAME = { page_state_t::kernel_pinned, 22, true };

struct vfb_policy_node
{
    const char*         prefix;
    const vfb_policy_t* leaf;
};
static const vfb_policy_node g_policy_table[] = {
    { "big", &POL_BIGFRAME },
};

// ── 小工具：全手写，零 libc ─────────────────────────────────────
static size_t vfb_strlen(const char* s)
{
    if (!s) return 0;
    return (size_t)strlen_in_kernel(s);
}

static bool vfb_streq(const char* a, const char* b)
{
    if (!a || !b) return a == b;
    size_t la = vfb_strlen(a);
    if (la != vfb_strlen(b)) return false;
    return strcmp_in_kernel(a, b, (uint32_t)la + 1) == 0;
}

static bool vfb_prefix(const char* s, const char* prefix)
{
    if (!s || !prefix) return false;
    size_t i = 0;
    for (; prefix[i] != '\0'; ++i) {
        if (s[i] == '\0' || s[i] != prefix[i]) return false;
    }
    return true;
}

// 十进制无符号解析；整串都必须是数字，否则 false。
static bool vfb_parse_dec(const char* s, uint64_t* out)
{
    if (!s || s[0] == '\0' || !out) return false;
    uint64_t v = 0;
    for (size_t i = 0; s[i] != '\0'; ++i) {
        if (s[i] < '0' || s[i] > '9') return false;
        v = v * 10 + (uint64_t)(s[i] - '0');
    }
    *out = v;
    return true;
}

static void vfb_copy_tag(char* dst, const char* src)
{
    size_t i = 0;
    if (src) {
        for (; src[i] != '\0' && i < vfb_cfg::TAG_MAX - 1; ++i) dst[i] = src[i];
    }
    dst[i] = '\0';
}

static KURD_t vfb_fail()
{
    // 占位 FAIL：location/event 留 0，error-tree 叶归设计方编排。
    return KURD_t(result_code::FAIL, 0, module_code::MEMORY, 0, 0,
                  level_code::ERROR, err_domain::CORE_MODULE);
}

const vfb_policy_t* vfb_policy_for(const char* tag)
{
    for (size_t i = 0; i < sizeof(g_policy_table) / sizeof(g_policy_table[0]); ++i) {
        if (vfb_prefix(tag, g_policy_table[i].prefix)) return g_policy_table[i].leaf;
    }
    return &POL_DEFAULT;
}

// ── 名录查找：先试十进制 id，再按 tag 精确匹配 ──────────────────
static int vfb_find(const char* key)
{
    if (!key) return -1;
    uint64_t n = 0;
    if (vfb_parse_dec(key, &n)) {
        if (n < vfb_cfg::MAX_VFB && g_vfb_inst[n] != nullptr) return (int)n;
        return -1;
    }
    for (size_t i = 0; i < vfb_cfg::MAX_VFB; ++i) {
        if (g_vfb_inst[i] != nullptr && vfb_streq(g_vfb_roster[i].tag, key)) return (int)i;
    }
    return -1;
}

// ════════════════════════════════════════════════════════════════
// 生命周期 API
// ════════════════════════════════════════════════════════════════
int vfb_create(uint32_t w, uint32_t h, const char* tag, KURD_t* kurd_out)
{
    KURD_t local;
    if (!kurd_out) kurd_out = &local;

    // 尺寸闸门：与 vision API 每边 8192px 上限对齐（>8192 宿主也被拒）
    if (w == 0 || h == 0 || w > 8192 || h > 8192) {
        *kurd_out = vfb_fail();
        return -1;
    }

    // 空槽
    int idx = -1;
    for (size_t i = 0; i < vfb_cfg::MAX_VFB; ++i) {
        if (g_vfb_inst[i] == nullptr) { idx = (int)i; break; }
    }
    if (idx < 0) { *kurd_out = vfb_fail(); return -1; }   // 名录满

    // tag 去重（同 tag 不允许并存，否则名录点名歧义）
    if (tag && tag[0] != '\0' && vfb_find(tag) >= 0) { *kurd_out = vfb_fail(); return -1; }

    const vfb_policy_t* pol = vfb_policy_for(tag);
    uint32_t pitch = pol->pitch_eq_width ? w : w;   // 目前恒 = width（无 padding）
    uint64_t bytes = (uint64_t)pitch * (uint64_t)h * 4ull;
    uint64_t pages = (bytes + 0xFFFull) >> 12;
    if (pages == 0 || pages > 0x100000ull) { *kurd_out = vfb_fail(); return -1; }

    KURD_t k;
    void* va = __wrapped_pgs_valloc(&k, pages, pol->state, pol->align_log2,
                                    "vfb");
    if (error_kurd(k) || va == nullptr) { *kurd_out = k; return -1; }

    // 出生即全零（黑）：确定初始态 + 不泄残留 RAM
    ksetmem_32(va, 0x00000000u, bytes);

    // paddr（仅给宿主方便；RawFB_t 不读它）
    phyaddr_t pa = 0;
    KURD_t tk = KspacePageTable::v_to_phyaddrtraslation((vaddr_t)va, pa);

    RawFB_t::Info fi = {};
    fi.width        = w;
    fi.height       = h;
    fi.pitch_pixels = pitch;
    fi.format       = (uint32_t)EFI_GRAPHICS_PIXEL_FORMAT::PixelBlueGreenRedReserved8BitPerColor;
    fi.fb_paddr     = (uintptr_t)(error_kurd(tk) ? 0ull : (uint64_t)pa);
    fi.fb_vaddr     = (uintptr_t)va;

    g_vfb_inst[idx] = new (g_vfb_storage[idx]) RawFB_t(&fi);

    // 登记名录快照
    vfb_entry_t& e = g_vfb_roster[idx];
    for (size_t i = 0; i < sizeof(e.tag); ++i) e.tag[i] = '\0';
    if (tag && tag[0] != '\0') {
        vfb_copy_tag(e.tag, tag);
    } else {
        // 自动 "vfb<idx>"
        e.tag[0] = 'v'; e.tag[1] = 'f'; e.tag[2] = 'b';
        e.tag[3] = (char)('0' + (idx % 10));
        e.tag[4] = '\0';
    }
    e.width        = w;
    e.height       = h;
    e.pitch_pixels = pitch;
    e.format       = fi.format;
    e.pages        = (uint32_t)pages;
    e.active       = 1;
    e.fb_vaddr     = (uint64_t)va;
    e.fb_paddr     = (uint64_t)fi.fb_paddr;

    *kurd_out = k;   // 一手成功 KURD
    return idx;
}

KURD_t vfb_destroy(const char* tag_or_id)
{
    int idx = vfb_find(tag_or_id);
    if (idx < 0) return vfb_fail();

    vfb_entry_t& e = g_vfb_roster[idx];
    uint64_t pages = e.pages;
    void*    va    = (void*)e.fb_vaddr;

    g_vfb_inst[idx]->~RawFB_t();
    g_vfb_inst[idx] = nullptr;

    KURD_t k = __wrapped_pgs_vfree(va, pages);

    // 清名录（保留 tag 无所谓，active=0 即视为空）
    e.active = 0;
    e.pages  = 0;
    e.fb_vaddr = 0;
    e.fb_paddr = 0;
    return k;
}

RawFB_t* vfb_at(const char* tag_or_id)
{
    int idx = vfb_find(tag_or_id);
    return (idx < 0) ? nullptr : g_vfb_inst[idx];
}

// ════════════════════════════════════════════════════════════════
// kshell `vfb` 命令组（一条命令 + 后缀分派）
//
//   后缀（本期）：
//     vfb                      → 打印名录（等价 list）
//     vfb list                 → 打印名录：id / tag / w×h / pitch / pages / vaddr
//     vfb new <w> <h> [tag]    → 造一块 vFB（valloc 页 + 出生 RawFB_t + 登记）
//     vfb del <tag|id>         → 销一块（析构 + vfree + 清名录）
//     vfb info <tag|id>        → 单条详情
//   预留（实现待定，勿提前造）：
//     vfb dump …   → 「测试导出」：把像素/描述符推给宿主（可并 ShellScreen 侧一起设计）
// ════════════════════════════════════════════════════════════════
namespace
{

void print_roster(exec_log_slice& out)
{
    size_t active = 0;
    for (size_t i = 0; i < vfb_cfg::MAX_VFB; ++i) if (g_vfb_inst[i]) ++active;

    out.print(klog::level::INFO, "[vfb] roster: %llu/%llu active\n",
              (unsigned long long)active, (unsigned long long)vfb_cfg::MAX_VFB);
    out.print(klog::level::INFO, "  id  tag                 w     h     pitch  pages   vaddr               paddr\n");
    for (size_t i = 0; i < vfb_cfg::MAX_VFB; ++i) {
        if (!g_vfb_inst[i]) continue;
        const vfb_entry_t& e = g_vfb_roster[i];
        out.print(klog::level::INFO,
                  "  %-3llu %-19s %-5u %-5u %-6u %-7u 0x%016llx  0x%016llx\n",
                  (unsigned long long)i, e.tag,
                  (unsigned)e.width, (unsigned)e.height, (unsigned)e.pitch_pixels,
                  (unsigned)e.pages,
                  (unsigned long long)e.fb_vaddr, (unsigned long long)e.fb_paddr);
    }
}

void print_one(exec_log_slice& out, int idx)
{
    const vfb_entry_t& e = g_vfb_roster[idx];
    out.print(klog::level::INFO, "[vfb] #%d tag=%s %ux%u pitch=%u format=%u pages=%u\n",
              idx, e.tag, (unsigned)e.width, (unsigned)e.height,
              (unsigned)e.pitch_pixels, (unsigned)e.format, (unsigned)e.pages);
    out.print(klog::level::INFO, "      fb_vaddr=0x%llx fb_paddr=0x%llx bytes=%llu\n",
              (unsigned long long)e.fb_vaddr, (unsigned long long)e.fb_paddr,
              (unsigned long long)((uint64_t)e.pitch_pixels * e.height * 4ull));
}

KURD_t cmd_vfb(const line_t* line, exec_log_slice& out)
{
    // 无后缀 → 相当于 list
    if (line->token_count < 2) { print_roster(out); return KURD_t{}; }

    const token_t& sub = line->tokens[1];

    auto sub_is = [&](const char* s) {
        size_t n = (size_t)strlen_in_kernel(s);
        return sub.len == n && strcmp_in_kernel(sub.str, s, (uint32_t)n) == 0;
    };

    // ── list ──
    if (sub_is("list")) { print_roster(out); return KURD_t{}; }

    // ── new <w> <h> [tag] ──
    if (sub_is("new") || sub_is("create")) {
        if (line->token_count < 4) {
            out.print(klog::level::ERROR, "[ERROR] Usage: vfb new <w> <h> [tag]\n");
            return KURD_t{};
        }
        uint64_t w = 0, h = 0;
        if (!token_to_uint64(line->tokens[2], &w) || !token_to_uint64(line->tokens[3], &h)) {
            out.print(klog::level::ERROR, "[ERROR] w/h 必须是十进制数字\n");
            return KURD_t{};
        }
        // tag：从第 4 个 token 起原样拼（本项目 tag 无空格，取单个 token 即可）
        char tagbuf[vfb_cfg::TAG_MAX];
        tagbuf[0] = '\0';
        if (line->token_count >= 5) {
            const token_t& t = line->tokens[4];
            size_t n = t.len < (vfb_cfg::TAG_MAX - 1) ? t.len : (vfb_cfg::TAG_MAX - 1);
            for (size_t i = 0; i < n; ++i) tagbuf[i] = t.str[i];
            tagbuf[n] = '\0';
        }

        KURD_t k;
        int id = vfb_create((uint32_t)w, (uint32_t)h, (tagbuf[0] ? tagbuf : nullptr), &k);
        if (id < 0) {
            out.print(klog::level::ERROR, "[ERROR] vfb new failed (result=%u reason=%u)\n",
                      (unsigned)k.result, (unsigned)k.reason);
            return k;
        }
        print_one(out, id);
        return k;
    }

    // ── del <tag|id> ──
    if (sub_is("del") || sub_is("destroy")) {
        if (line->token_count < 3) {
            out.print(klog::level::ERROR, "[ERROR] Usage: vfb del <tag|id>\n");
            return KURD_t{};
        }
        char key[vfb_cfg::TAG_MAX];
        const token_t& t = line->tokens[2];
        size_t n = t.len < (vfb_cfg::TAG_MAX - 1) ? t.len : (vfb_cfg::TAG_MAX - 1);
        for (size_t i = 0; i < n; ++i) key[i] = t.str[i];
        key[n] = '\0';

        KURD_t k = vfb_destroy(key);
        if (error_kurd(k)) {
            out.print(klog::level::ERROR, "[ERROR] vfb del '%s' failed (result=%u reason=%u)\n",
                      key, (unsigned)k.result, (unsigned)k.reason);
            return k;
        }
        out.print(klog::level::INFO, "[vfb] destroyed '%s'\n", key);
        return k;
    }

    // ── info <tag|id> ──
    if (sub_is("info")) {
        if (line->token_count < 3) {
            out.print(klog::level::ERROR, "[ERROR] Usage: vfb info <tag|id>\n");
            return KURD_t{};
        }
        char key[vfb_cfg::TAG_MAX];
        const token_t& t = line->tokens[2];
        size_t n = t.len < (vfb_cfg::TAG_MAX - 1) ? t.len : (vfb_cfg::TAG_MAX - 1);
        for (size_t i = 0; i < n; ++i) key[i] = t.str[i];
        key[n] = '\0';

        int idx = vfb_find(key);
        if (idx < 0) {
            out.print(klog::level::ERROR, "[ERROR] vfb '%s' not found\n", key);
            return vfb_fail();
        }
        print_one(out, idx);
        return KURD_t{};
    }

    // 未知后缀 → 用法提示
    out.print(klog::level::ERROR,
              "[ERROR] unknown vfb subcommand. Usage: vfb [list|new <w> <h> [tag]|del <tag|id>|info <tag|id>]\n");
    return KURD_t{};
}

}  // namespace

static const kshell_v2_cmd_t g_vfb_v2_command_table[] = {
    {"vfb", "vFB acceptance layer [list|new <w> <h> [tag]|del <tag|id>|info <tag|id>]",
        cmd_vfb, command_risk_level_t::SAFE, false},
};

void register_vfb_kshell_v2_commands()
{
    kshell_v2::command_register_table(g_vfb_v2_command_table,
                                      sizeof(g_vfb_v2_command_table) / sizeof(g_vfb_v2_command_table[0]));
}
