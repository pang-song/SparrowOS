#include "init/phase_3.h"
#include "abi/asset_names.h"
#include "abi/kernel_identity.h"              // kernel_identity_t（身份资产）
#include "abi/sparrowos_vmcore.h"             // SPARROWOS_KSEG_*（段下标契约）
#include "init/page_allocator_v2.h"
#include "init/init_fatal.h"
#include "init/initramfs_lookup.h"
#include "init/panic_prepare.h"               // PANIC_TRAMPOLINE_PA
#include "init/util/printk.h"
#include "unifont_embed.h"                    // UNIFONT_* 字库布局契约
#include <elf.h>

// ============================================================================
// Phase 3a (串行): 借用 kernel.elf → 精确狙击 4 段 map 进 kernel_partition +
//                  低半段/蹦床落位 + 正式元数据资产 → 归还借用缓冲
// ============================================================================
//
// 本函数是纯"产出方"：产物全部进资产容器（隐式状态）。
// 失败语义统一为 fatal：任一环节出错（无 initramfs / ELF 损坏 / OOM / 段缺失 /
// 低半段/蹦床契约不满足 / 分区 map 失败 / 资产重复）都直接
// init_fatal::halt(SRC_LOC())，仅成功路径返回 0。
// 产出：
//   - 四段 kernel_code/data/rodata/bss → "kernel_* mem"（vm_interval desc）
//   - 低半段（ap_bootstrap_text/rodata/data/stack + panic_trampoline）在借用
//     期间直接拷到固定物理地址，并产出 "kernel_low_segments blob 0x108" 描述
//   - 字库元数据（unifont_plane0 / unifont_width 的 PA/字节/有效位）→
//     "kernel_font_meta blob 0x28"（在归还向前从 .symtab 提取并换算 PA）
//   - kernel 身份（NT_GNU_BUILD_ID + 四段源字节 FNV-1a）→
//     "kernel_build_id_struct blob 0x70"（kernel_identity_t，载体 kernel_persisit）
//   - 入口点 → 经 entry_vaddr_out 直出（init 内部消费，不进 handoff 资产注册表）
//   - 四段最高 VA → 经 kernel_vaddr_top_out 直出（init_main 转交 phase_3b set_arena）
// ctx/header 管线退居幕后（偶然复杂度），调用点从容器按 arg0 取资产。
//
// 设计（2026-12-14 vfs 0.2.1 A1：/kernel.elf 借用化）：
//   1. kernel.elf 只做**短命借用**：page_allocator_v2 分配页对齐页，标
//      kernel_file_property 占用，拷入文件内容；Phase 3a 结束前 pages_set(free)
//      归还，绝不留下跨世界资产（kimg 已删除）。
//   2. 按段名精确命中 4 个高半段：
//        .text(.text_main) / .data / .rodata / .bss
//      每段三关：名字匹配 → 确认在 PT_LOAD 内 → is_kernel_address 确认内核区间
//   3. 独立分配物理页 + 拷贝/清零 + map 进 kernel_partition（高半槽 256..511）
//      不再回写 owner->p_paddr（借用缓冲只读；元数据走正式资产）。
//   4. 同一借用窗口内遍历全部低半 PT_LOAD（!is_kernel_address），按 p_paddr 直接
//      拷到固定物理地址并清零余量；校验 .panic_trampoline 契约（地址/可执行/大小）
//      且确认它被某个低半段覆盖；产出 kernel_low_segments 描述。
//   5. 从借用 ELF 的 .symtab 提取字库符号，按刚建立的四段映射账本算 PA，
//      产出 kernel_font_meta。缺 symtab/尺寸不符/越界只置 valid=0 + reason，
//      不 halt（屏幕文字不可用，panic 本体照旧）。
//   6. 归还借用页（pages_set(free) 恰好一次）。
//
// 依赖：kld.ld 下每个主段独立成 LOAD（section ⊇ LOAD 1:1）。
//
// ════════════════════════════════════════════════════════════════════════
// kernel 身份采集
// ════════════════════════════════════════════════════════════════════════
// 本函数是**唯一**同时握着"kernel.elf 完整文件映像（借用缓冲）"与"四段真实
// 物理安置"的时刻，所以身份指纹必须在这里抄出来：
//   · NT_GNU_BUILD_ID 位于 PT_NOTE 段，**不是 PT_LOAD** —— 我们只搬四个内核段，
//     不在这里抄一份，那 20 字节永远进不了 DRAM，也就永远不在转储里；
//   · 借用缓冲在函数结束前就归还 free，更不能当持久载体。
// 落地：一个 kernel_persisit 页 + 资产 "kernel_build_id_struct blob 0x70"。
// 消费方：kernel（KImage_Introspection 拷进 .bss 自检）、以后的 panic（搬进
// SPARROW note 给离线工具认祖归宗）。
//
namespace {

/// ELF note 头。gnu-efi 的 elf.h 没带 Nhdr，本文件自己定义（只有这里用）。
struct elf_note_hdr_t { uint32_t namesz; uint32_t descsz; uint32_t type; };

constexpr uint32_t k_nt_gnu_build_id = 3;   ///< NT_GNU_BUILD_ID（desc = 原始哈希字节）
constexpr uint64_t k_note_align      = 4;   ///< name/desc 均 4B 对齐

inline uint64_t note_align4(uint64_t v) { return (v + k_note_align - 1) & ~(k_note_align - 1); }

/// 从借用 kernel.elf 的 ELF 文件映像里读 NT_GNU_BUILD_ID。
/// 返回 false **不 halt**：老构建可能没打 build-id，此时身份退化成"只有段指纹"，
/// 工具侧有对应的降级判读（见 Docs/Panic/postmortem_automation_draft.md 2×2 表）。
bool read_gnu_build_id(const uint8_t* elf, uint64_t elf_bytes,
                       uint8_t out[KERNEL_BUILD_ID_MAX], uint32_t* out_len)
{
    if (out_len) *out_len = 0;
    if (elf == nullptr || elf_bytes < sizeof(Elf64_Ehdr)) return false;
    const Elf64_Ehdr* eh = reinterpret_cast<const Elf64_Ehdr*>(elf);
    if (eh->e_phentsize != sizeof(Elf64_Phdr)) return false;

    const uint64_t ph_tbl = eh->e_phoff;
    const uint64_t ph_end = ph_tbl + uint64_t(eh->e_phnum) * sizeof(Elf64_Phdr);
    if (ph_tbl > elf_bytes || ph_end > elf_bytes) return false;

    for (Elf64_Half i = 0; i < eh->e_phnum; ++i) {
        const Elf64_Phdr* ph = reinterpret_cast<const Elf64_Phdr*>(
            elf + ph_tbl + uint64_t(i) * sizeof(Elf64_Phdr));
        if (ph->p_type != PT_NOTE) continue;
        const uint64_t off = ph->p_offset, bytes = ph->p_filesz;
        if (off > elf_bytes || bytes > elf_bytes - off) continue;

        const uint8_t* cur = elf + off;
        uint64_t remain = bytes;
        while (remain >= sizeof(elf_note_hdr_t)) {
            elf_note_hdr_t nh;
            __builtin_memcpy(&nh, cur, sizeof(nh));
            const uint64_t desc_at = sizeof(nh) + note_align4(nh.namesz);
            const uint64_t total   = desc_at + note_align4(nh.descsz);
            if (total > remain) break;              // 尾部残片：不信，退出

            const char* name = reinterpret_cast<const char*>(cur + sizeof(nh));
            const bool is_gnu = (nh.namesz == 4) && name[0] == 'G' && name[1] == 'N' &&
                                name[2] == 'U' && name[3] == '\0';
            if (is_gnu && nh.type == k_nt_gnu_build_id) {
                const uint32_t n = (nh.descsz > KERNEL_BUILD_ID_MAX)
                                   ? KERNEL_BUILD_ID_MAX : nh.descsz;
                __builtin_memcpy(out, cur + desc_at, n);
                if (out_len) *out_len = n;
                return n != 0;
            }
            cur    += total;
            remain -= total;
        }
    }
    return false;
}

/// 字库符号锚点：{st_value, st_size}。
struct font_symbol_t {
    uint64_t va;
    uint64_t size;
};

/// 从借用 kernel.elf 的 .symtab 按名字取 {st_value, st_size}。
/// 带完整边界检查；未定义符号跳过。只取带 st_size 的少量锚点（与旧 phase4 的
/// kimg_lookup_symbol 同语义），与运行期 ksymmanager（/ksym_kernel.ksym）独立。
bool font_lookup_symbol(const uint8_t* elf, uint64_t elf_bytes,
                        const Elf64_Ehdr* eh, const char* want,
                        font_symbol_t* out)
{
    if (elf == nullptr || eh == nullptr || want == nullptr || out == nullptr)
        return false;
    if (elf_bytes < sizeof(Elf64_Ehdr)) return false;
    if (eh->e_shnum == 0 || eh->e_shoff == 0) return false;
    if (eh->e_shentsize != sizeof(Elf64_Shdr)) return false;
    const uint64_t sh_bytes = uint64_t(eh->e_shnum) * sizeof(Elf64_Shdr);
    if (eh->e_shoff > elf_bytes || sh_bytes > elf_bytes - eh->e_shoff) return false;
    const auto* sh = reinterpret_cast<const Elf64_Shdr*>(elf + eh->e_shoff);

    for (Elf64_Half i = 0; i < eh->e_shnum; ++i) {
        if (sh[i].sh_type != SHT_SYMTAB) continue;
        if (sh[i].sh_link >= eh->e_shnum) return false;
        const Elf64_Shdr& str_h = sh[sh[i].sh_link];
        if (str_h.sh_offset > elf_bytes ||
            str_h.sh_size > elf_bytes - str_h.sh_offset) return false;
        if (sh[i].sh_offset > elf_bytes ||
            sh[i].sh_size > elf_bytes - sh[i].sh_offset) return false;
        const char* strtab = reinterpret_cast<const char*>(elf + str_h.sh_offset);
        const auto* syms = reinterpret_cast<const Elf64_Sym*>(elf + sh[i].sh_offset);
        const uint64_t n = sh[i].sh_size / sizeof(Elf64_Sym);
        for (uint64_t k = 0; k < n; ++k) {
            if (syms[k].st_shndx == SHN_UNDEF || syms[k].st_name == 0) continue;
            if (syms[k].st_name >= str_h.sh_size) continue;
            if (strcmp_in_kernel(strtab + syms[k].st_name, want) != 0) continue;
            out->va   = syms[k].st_value;
            out->size = syms[k].st_size;
            return true;
        }
        return false;   // 只有一个 .symtab
    }
    return false;
}

/// kernel 符号 VA → PA：四段是各自独立分配的物理页（phase_3a 逐段
/// free_ram_explore），不存在"减链接基址"的线性关系；直接按本次刚登记的
/// 四段映射账本（loaded_segs[SPARROWOS_KSEG_*]）换算。
bool loaded_kernel_va_to_pa(vaddr_t va, uint64_t size,
                            const vm_interval loaded[SPARROWOS_KSEG_COUNT],
                            phyaddr_t* pa_out)
{
    for (uint32_t i = 0; i < SPARROWOS_KSEG_COUNT; ++i) {
        const vm_interval& iv = loaded[i];
        const uint64_t span = iv.byte_cnt();
        if (span == 0) continue;
        const vaddr_t vb = iv.vbase();
        if (va < vb) continue;
        const uint64_t off = va - vb;
        if (size > span || off > span - size) continue;
        *pa_out = iv.pbase() + off;
        return true;
    }
    return false;
}

} // namespace

loc_code_t phase_3a_load_kernel(mmu_partition* kernel_partition, const ctx_early_mem* em,
                                const BootInfoHeader_v2* /*header*/, uint64_t* entry_vaddr_out,
                                vaddr_t* kernel_vaddr_top_out) {
    phyaddr_t kelf_buf_pbase = 0;
    if (!kernel_partition) return SRC_LOC();

    // ---- 1. 从 initramfs 定位 kernel.elf，拷入短命借用缓冲 ----
    if (em->ramfs_base == 0) {
        init_printk("Phase 3a: initramfs not present"); init_fatal::halt(SRC_LOC());
    }
    // v4：ramfs_base / kelf_buf_pbase 都是 PA，一切解引用经 init 世界窗口（PHYACC_VA）
    const initramfs_header* rh =
        (const initramfs_header*)(uint64_t)PHYACC_VA(em->ramfs_base);
    uint64_t kelf_sz = 0;
    uint64_t kelf_in_ramfs_va = initramfs_lookup(rh, "/kernel.elf", &kelf_sz);
    if (kelf_in_ramfs_va == 0 || kelf_sz == 0) {
        init_printk("Phase 3a: initramfs_lookup failed"); init_fatal::halt(SRC_LOC());
    }
    uint64_t kelf_pages = align_up(kelf_sz, 4096) >> 12;
    kelf_buf_pbase = page_allocator_v2::free_ram_explore(kelf_pages, 12);
    if (kelf_buf_pbase == 0) {
        init_printk("Phase 3a: transient OOM: %lx pages", (unsigned long)kelf_pages); init_fatal::halt(SRC_LOC());
    }
    // 借用缓冲 = 从 initramfs 拷出的 kernel.elf 内容：使用期间按
    // kernel_file_property 占用，Phase 3a 结束前 pages_set(free) 归还（恰好一次）。
    if (page_allocator_v2::pages_set({kelf_buf_pbase, kelf_pages << 12},
                                     page_state_t::kernel_file_property) != 0) {
        init_printk("Phase 3a: borrowed kernel.elf pages_set(occupy) failed"); init_fatal::halt(SRC_LOC());
    }
    // lookup 返回与 rh 同一地址空间（rh 是窗口 VA，故这里也是 VA），不能再套窗口
    memmove((void*)(uint64_t)PHYACC_VA(kelf_buf_pbase), (void*)(uint64_t)kelf_in_ramfs_va, kelf_sz);
    ksetmem_8((void*)(uint64_t)PHYACC_VA(kelf_buf_pbase + kelf_sz), 0, (kelf_pages << 12) - kelf_sz);
    init_printk("Phase 3a: kernel.elf (borrowed) at 0x%lx size=%lx",
                (unsigned long)kelf_buf_pbase, (unsigned long)kelf_sz);

    // ---- 2. ELF header 校验 ----
    uint8_t* elf_base = (uint8_t*)(uint64_t)PHYACC_VA(kelf_buf_pbase);
    Elf64_Ehdr* ehdr = (Elf64_Ehdr*)elf_base;
    if (ehdr->e_ident[EI_MAG0]!=ELFMAG0||ehdr->e_ident[EI_MAG1]!=ELFMAG1||
        ehdr->e_ident[EI_MAG2]!=ELFMAG2||ehdr->e_ident[EI_MAG3]!=ELFMAG3) {
        init_printk("Phase 3a: bad magic"); init_fatal::halt(SRC_LOC());
    }
    init_printk("Phase 3a: phnum=%x shnum=%x entry=0x%lx",
                (unsigned)ehdr->e_phnum, (unsigned)ehdr->e_shnum, (unsigned long)ehdr->e_entry);

    // 入口点经 out-param 直出（仅 init 侧 phase_4.5 跳转消费，kernel.elf 无此消费方，
    // 不进 handoff 资产注册表）
    if (entry_vaddr_out) *entry_vaddr_out = ehdr->e_entry;

    // ---- 3. 段表解析 + 精确狙击 4 段 ----
    if (ehdr->e_shnum == 0 || ehdr->e_shstrndx == SHN_UNDEF) {
        init_printk("Phase 3a: no section headers"); init_fatal::halt(SRC_LOC());
    }
    Elf64_Shdr* shdr = (Elf64_Shdr*)(elf_base + ehdr->e_shoff);
    Elf64_Shdr& shstr_hdr = shdr[ehdr->e_shstrndx];
    const char* shstrtab = (const char*)(elf_base + shstr_hdr.sh_offset);

    struct sec_target_t {
        const char* name_key;    // 段名匹配键
        bool        prefix;      // true=前缀匹配（.text 兼容 .text_main）
        const char* log_name;    // 日志/失败提示用的段名（资产树名另记 asset_name）
        const char* asset_name;  // 进资产树的多arg 名字（arg0 + arg1 路由）
        uint32_t    kseg;        // SPARROWOS_KSEG_*：身份指纹 seg_fnv64[] 的下标契约
    };
    // 段语义与 memory_base.h 的 KSPACE_* 常量对齐：
    //   .text→KSPACE_RX（RX） / .rodata→KSPACE_R（R） / .data·.bss→KSPACE_RW（RW）。
    // 这里按 sh_flags 现算而不是硬查表：既覆盖同样语义，又能兼容
    // .text_main 这类前缀命中的变体段（flags 真值源在 ELF 里，不在我们手里）。
    const sec_target_t k_sec_targets[] = {
        { ".text",   true,  "kernel_code",   asset_names::kernel_code,   SPARROWOS_KSEG_TEXT   },
        { ".data",   false, "kernel_data",   asset_names::kernel_data,   SPARROWOS_KSEG_DATA   },
        { ".rodata", false, "kernel_rodata", asset_names::kernel_rodata, SPARROWOS_KSEG_RODATA },
        { ".bss",    false, "kernel_bss",    asset_names::kernel_bss,    SPARROWOS_KSEG_BSS    },
    };
    constexpr int k_sec_count = 4;

    // 身份指纹累加器：load_section 边拷边算，不额外扫一遍借用缓冲。
    kernel_identity_t ident{};
    ident.struct_bytes   = sizeof(kernel_identity_t);
    ident.layout_version = KERNEL_IDENTITY_LAYOUT_VERSION;

    // 本次已加载的四段映射账本：字库符号 VA→PA 换算直接用它（不回头查资产树）。
    vm_interval loaded_segs[SPARROWOS_KSEG_COUNT]{};

    // 名字匹配：prefix ? 前缀 : 精确
    auto sec_name_hit = [](const char* sname, const sec_target_t& tg) -> bool {
        if (tg.prefix) {
            return strncmp_in_kernel(sname, tg.name_key, strlen_in_kernel(tg.name_key)) == 0;
        }
        return strcmp_in_kernel(sname, tg.name_key) == 0;
    };

    uint64_t kernel_vaddr_top = 0;

    // 加载单个命中段：PT_LOAD 确认 → 内核区间确认 → 分配/拷贝/清零 →
    // kernel_partition->map → 资产树
    // 失败即 halt（无降级路径）：打印出错点 + 位置戳后停机，仅成功路径正常返回。
    auto load_section = [&](Elf64_Shdr& sh, const char* log_name, const char* asset_name,
                            uint32_t kseg) -> void {
        auto fail_halt = [&](const char* why) {
            init_printk("Phase 3a: %s: %s", log_name, why);
            init_fatal::halt(SRC_LOC());
        };
        if (sh.sh_size == 0) fail_halt("section size 0");

        // ---- a. 确认属于某个 PT_LOAD ----
        bool in_load = false;
        for (Elf64_Half i = 0; i < ehdr->e_phnum; i++) {
            Elf64_Phdr* ph = (Elf64_Phdr*)(elf_base + ehdr->e_phoff + i * ehdr->e_phentsize);
            if (ph->p_type != PT_LOAD) continue;
            if (sh.sh_addr >= ph->p_vaddr &&
                sh.sh_addr + sh.sh_size <= ph->p_vaddr + ph->p_memsz) {
                in_load = true;
                break;
            }
        }
        if (!in_load) fail_halt("not in any PT_LOAD");

        // ---- b. 内核区间确认（is_kernel_address） ----
        uint64_t sz  = align_up(sh.sh_size, 4096);
        uint64_t npg = sz >> 12;
        pgaccess acc;
        acc.is_kernel     = 1;
        acc.is_writeable  = (sh.sh_flags & SHF_WRITE) ? 1 : 0;
        acc.is_readable   = 1;
        acc.is_executable = (sh.sh_flags & SHF_EXECINSTR) ? 1 : 0;
        acc.is_global     = 1;
        acc.cache_strategy = WB;
        vm_interval iv = {.vpn = sh.sh_addr >> 12, .ppn = 0, .npages = npg, .access = acc};
        if (!iv.is_kernel_address()) {
            init_printk("Phase 3a: %s not kernel range 0x%lx", log_name, (unsigned long)sh.sh_addr);
            init_fatal::halt(SRC_LOC());
        }

        // ---- c. 独立分配物理页 + 内容安置 ----
        if (sh.sh_type != SHT_NOBITS) {
            if (sh.sh_offset + sh.sh_size > kelf_pages * 4096ULL)
                fail_halt("offset out of borrowed ELF range");
        }
        // 物理分配对齐上调：取 min(段虚拟基址自然对齐, 段大小上界 2 的幂)，封顶 1GB。
        // 例：.text_main sh_addr=0xFFFF800000000000 基址 2MB 对齐 → 分配也 2MB 对齐，
        //     使 map 能上 2MB/1GB 大页（kld.ld 中主段起始均按 ALIGN(2M) 布局）。
        int align_log2 = 12;
        while (align_log2 < 30 && (sh.sh_addr & (1ULL << align_log2)) == 0) {
            align_log2++;   // sh_addr 最低置位位 → 自然基址对齐
        }
        int sz_log = 12;
        while (sz_log < 30 && (sz >> sz_log) > 1) {
            sz_log++;       // floor(log2(sz))：页面粒度上界
        }
        if (sz_log < align_log2) align_log2 = sz_log;
        phyaddr_t pa = page_allocator_v2::free_ram_explore(npg, align_log2);
        if (pa == 0) fail_halt("alloc OOM");
        // kernel.elf 四大核心段 = 内核持久元数据 → kernel_persisit
        if (page_allocator_v2::pages_set({pa, npg << 12},
                                         page_state_t::kernel_persisit) != 0)
            fail_halt("pages_set failed");
        if (sh.sh_type == SHT_NOBITS) {
            ksetmem_8((void*)(uint64_t)PHYACC_VA(pa), 0, sz);   // .bss：清零
            // NOBITS 在文件里没有源字节，对它算 FNV 没有意义 → 只记大小，掩码位留 0。
        } else {
            void* src = (void*)(uint64_t)PHYACC_VA(kelf_buf_pbase + sh.sh_offset);
            memmove((void*)(uint64_t)PHYACC_VA(pa), src, sh.sh_size);
            if (sz > sh.sh_size) {
                ksetmem_8((void*)(uint64_t)PHYACC_VA(pa + sh.sh_size), 0, sz - sh.sh_size);
            }
            // 身份指纹：算的是**源字节**（借用缓冲里那份刚要搬进去的东西），
            // 与搬运共用同一个指针，不额外扫一遍文件。
            ident.seg_fnv64[kseg] = kernel_identity_fnv1a64(src, sh.sh_size);
            ident.seg_hash_mask  |= KERNEL_IDENTITY_HASH_VALID(kseg);
        }
        ident.seg_bytes[kseg] = sh.sh_size;

        // 注意：绝不回写 ELF 的 p_paddr（借用缓冲只读，元数据一律走正式资产）。

        // ---- d. map 进 kernel_partition（高半槽 256..511） ----
        // 台账键就是这段 VA 区间本身（VM_desc_cmp 重叠即拒绝），不再有
        // property_name / PERSISTENT flag —— "交给 kernel 认领"这件事由
        // 资产树的同名 desc 承担，页表与账本只管映射事实。
        if (kernel_partition->map(vm_interval{ .vpn    = sh.sh_addr >> 12,
                                               .ppn    = pa >> 12,
                                               .npages = npg,
                                               .access = acc }) != 0)
            fail_halt("kernel_partition map fail");

        // ---- e. 登记资产树（handoff 清单）：持久 desc，路由 arg1 = "mem" ----
        //      desc = vm_interval（init 堆分配，随条目生命周期持久）。
        vm_interval* adesc = new vm_interval{ .vpn   = sh.sh_addr >> 12,
                                              .ppn   = pa >> 12,
                                              .npages = npg,
                                              .access = acc };
        if (!asset_reg_add(asset_name, adesc)) fail_halt("asset dup");

        loaded_segs[kseg] = vm_interval{ .vpn = sh.sh_addr >> 12,
                                         .ppn = pa >> 12,
                                         .npages = npg,
                                         .access = acc };
        uint64_t vend = sh.sh_addr + sh.sh_size;
        if (vend > kernel_vaddr_top) kernel_vaddr_top = vend;
        init_printk("Phase 3a: %s: v=0x%lx p=0x%lx sz=0x%lx",
                    log_name, (unsigned long)sh.sh_addr, (unsigned long)pa, (unsigned long)sz);
    };

    // 对四个目标段分别命中（每个命中首个匹配段）并加载
    for (int t = 0; t < k_sec_count; t++) {
        const sec_target_t& tg = k_sec_targets[t];
        bool matched = false;
        for (Elf64_Half si = 0; si < ehdr->e_shnum; si++) {
            if (shdr[si].sh_type == SHT_NULL) continue;
            const char* sname = shstrtab + shdr[si].sh_name;
            if (!sec_name_hit(sname, tg)) continue;
            matched = true;
            load_section(shdr[si], tg.log_name, tg.asset_name, tg.kseg);   // 失败内部 halt
            break;
        }
        if (!matched) {
            init_printk("Phase 3a: section not found: %s", tg.name_key);
            init_fatal::halt(SRC_LOC());
        }
    }

    // ---- 3.5 低半段 / panic 蹦床：同一借用窗口内落到固定物理地址 ----
    // 先说清契约：低半 PT_LOAD 是 ap_bootstrap_*（0x4000..0x7fff）与
    // .panic_trampoline（0x80000），VA==PA、全部 <1MB、页对齐。Phase 3a 直接
    // 拷到 p_paddr；kernel 侧只按 kernel_low_segments 描述映射，不再碰 ELF。
    //
    // 蹦床 section 的三关（原 phase_4 copy_trampoline_from_kimg 的检查前移到
    // 这里：ELF 只在借用窗口内可见，失败必须 fail-closed）：
    // 记录 section 的 addr/offset/size，后面还要核它与覆盖它的低半 PT_LOAD
    // 的装载映射一致（section 校验与 PT_LOAD 拷贝不能是两套互不校准的口径）。
    uint64_t tramp_sec_addr = 0;
    uint64_t tramp_sec_off  = 0;
    uint64_t tramp_sec_size = 0;
    {
        bool tramp_sec_found = false;
        for (Elf64_Half si = 0; si < ehdr->e_shnum; ++si) {
            if (shdr[si].sh_type == SHT_NULL) continue;
            const char* sname = shstrtab + shdr[si].sh_name;
            if (strcmp_in_kernel(sname, ".panic_trampoline") != 0) continue;
            tramp_sec_found = true;
            if (shdr[si].sh_addr != PANIC_TRAMPOLINE_PA) {
                init_printk("Phase 3a: trampoline sh_addr=0x%lx != 0x%lx",
                            (unsigned long)shdr[si].sh_addr,
                            (unsigned long)PANIC_TRAMPOLINE_PA);
                init_fatal::halt(SRC_LOC());
            }
            if ((shdr[si].sh_flags & SHF_EXECINSTR) == 0) {
                init_printk("Phase 3a: trampoline not executable");
                init_fatal::halt(SRC_LOC());
            }
            if (shdr[si].sh_size == 0 || shdr[si].sh_size > 0x1000) {
                init_printk("Phase 3a: trampoline size bad: 0x%lx",
                            (unsigned long)shdr[si].sh_size);
                init_fatal::halt(SRC_LOC());
            }
            if (shdr[si].sh_offset > kelf_sz ||
                shdr[si].sh_size > kelf_sz - shdr[si].sh_offset) {
                init_printk("Phase 3a: trampoline section beyond borrowed ELF");
                init_fatal::halt(SRC_LOC());
            }
            tramp_sec_addr = shdr[si].sh_addr;
            tramp_sec_off  = shdr[si].sh_offset;
            tramp_sec_size = shdr[si].sh_size;
            break;
        }
        if (!tramp_sec_found) {
            init_printk("Phase 3a: section '.panic_trampoline' not found");
            init_fatal::halt(SRC_LOC());
        }
    }

    kernel_low_segments* low_segs = new kernel_low_segments{};
    if (low_segs == nullptr) {
        init_printk("Phase 3a: low segments OOM");
        init_fatal::halt(SRC_LOC());
    }
    bool tramp_covered = false;
    if (ehdr->e_phentsize != sizeof(Elf64_Phdr)) {
        init_printk("Phase 3a: bad e_phentsize %u", (unsigned)ehdr->e_phentsize);
        init_fatal::halt(SRC_LOC());
    }
    for (Elf64_Half i = 0; i < ehdr->e_phnum; ++i) {
        Elf64_Phdr* ph = (Elf64_Phdr*)(elf_base + ehdr->e_phoff + i * sizeof(Elf64_Phdr));
        if (ph->p_type != PT_LOAD || ph->p_memsz == 0) continue;
        const uint64_t sz = align_up(ph->p_memsz, 4096);
        // 跳过 phase_3a 已加载的高半内核段（以及高半 note LOAD）
        vm_interval probe = {.vpn = ph->p_vaddr >> 12, .ppn = 0,
                             .npages = sz >> 12, .access = {}};
        if (probe.is_kernel_address()) continue;

        auto fail_low = [&](const char* why) {
            init_printk("Phase 3a: low seg[%u]: %s", (unsigned)i, why);
            init_fatal::halt(SRC_LOC());
        };
        if ((ph->p_vaddr & 0xFFF) != 0 || (ph->p_paddr & 0xFFF) != 0)
            fail_low("vaddr/paddr not page aligned");
        if (ph->p_vaddr != ph->p_paddr) fail_low("vaddr != paddr (low half must be identity)");
        if (ph->p_filesz > ph->p_memsz) fail_low("filesz > memsz");
        if (ph->p_offset > kelf_sz || ph->p_filesz > kelf_sz - ph->p_offset)
            fail_low("beyond borrowed ELF");
        if (ph->p_paddr >= 0x100000ULL || sz > 0x100000ULL - ph->p_paddr)
            fail_low("outside low 1MB physical range");
        if (low_segs->count >= KERNEL_LOW_MAX_SEGS) fail_low("too many low segments");
        for (uint32_t j = 0; j < low_segs->count; ++j) {
            const uint64_t a0 = low_segs->segs[j].paddr;
            const uint64_t a1 = a0 + (low_segs->segs[j].npages << 12);
            if (ph->p_paddr < a1 && a0 < ph->p_paddr + sz)
                fail_low("overlaps another low segment");
        }

        uint32_t fl = 0;
        if (ph->p_flags & PF_X) fl |= KERNEL_LOW_SEG_FLAG_X;
        if (ph->p_flags & PF_W) fl |= KERNEL_LOW_SEG_FLAG_W;
        if (ph->p_flags & PF_R) fl |= KERNEL_LOW_SEG_FLAG_R;

        // 直接落位到固定物理地址（经 init 世界窗口访问）。整段先清零，
        // 再拷 p_filesz；p_memsz-p_filesz 的余量（以及页尾）自然为零。
        void* dst = (void*)(uint64_t)PHYACC_VA(ph->p_paddr);
        ksetmem_8(dst, 0, sz);
        if (ph->p_filesz > 0) {
            memmove(dst, elf_base + ph->p_offset, ph->p_filesz);
        }

        kernel_low_segment_desc& d = low_segs->segs[low_segs->count++];
        d.vaddr  = ph->p_vaddr;
        d.paddr  = ph->p_paddr;
        d.npages = sz >> 12;
        d.flags  = fl;
        d.reserved = 0;

        // 蹦床覆盖校验：覆盖段不仅要盖住蹦床页且可执行，还必须真正把 section
        // 字节装进蹦床页——即 [sh_addr, sh_addr+sh_size) 落在段 p_filesz 范围内，
        // 且 ELF 的“VA→文件偏移”关系与 PT_LOAD 一致（否则 section 校验过的
        // 内容与拷贝进 0x80000 的字节可能不是同一份）。
        if (ph->p_vaddr <= tramp_sec_addr &&
            tramp_sec_addr + tramp_sec_size <= ph->p_vaddr + sz &&
            tramp_sec_addr + tramp_sec_size <= ph->p_paddr + ph->p_filesz &&
            (fl & KERNEL_LOW_SEG_FLAG_X) != 0) {
            const uint64_t rel = tramp_sec_addr - ph->p_vaddr;
            if (ph->p_offset + rel != tramp_sec_off) {
                fail_low("trampoline section offset does not match covering PT_LOAD");
            }
            tramp_covered = true;
        }
        init_printk("Phase 3a: low seg[%u]: v=0x%lx p=0x%lx npg=%lu filesz=0x%lx flags=0x%x",
                    (unsigned)i, (unsigned long)ph->p_vaddr,
                    (unsigned long)ph->p_paddr, (unsigned long)(sz >> 12),
                    (unsigned long)ph->p_filesz, (unsigned)fl);
    }
    if (low_segs->count == 0) {
        init_printk("Phase 3a: no low-half PT_LOAD segments found");
        init_fatal::halt(SRC_LOC());
    }
    if (!tramp_covered) {
        init_printk("Phase 3a: panic trampoline not covered by low-half PT_LOAD");
        init_fatal::halt(SRC_LOC());
    }
    if (!asset_reg_add(asset_names::kernel_low_segments, low_segs)) {
        init_printk("Phase 3a: asset dup: kernel_low_segments");
        init_fatal::halt(SRC_LOC());
    }

    // ---- 3.6 字库元数据资产（kernel_font_meta blob 0x28）----
    // 在归还借用缓冲前从 .symtab 摘 unifont_plane0 / unifont_width；PA 按
    // loaded_segs 换算（四段各自独立分配，无线性关系）。失败不 halt（与旧
    // phase4 handover_font 同语义）：valid=0 + reason 交 phase4 打日志。
    {
        kernel_font_meta* fm = new kernel_font_meta{};
        if (fm == nullptr) {
            init_printk("Phase 3a: font meta OOM");
            init_fatal::halt(SRC_LOC());
        }
        fm->reason = KERNEL_FONT_META_SYMTAB_MISSING;

        font_symbol_t plane{};
        font_symbol_t width{};
        if (!font_lookup_symbol(elf_base, kelf_sz, ehdr, "unifont_plane0", &plane) ||
            !font_lookup_symbol(elf_base, kelf_sz, ehdr, "unifont_width", &width)) {
            init_printk("Phase 3a font: symbol not found in kernel.elf .symtab "
                        "(stripped kernel?); screen text unavailable");
        } else {
            // st_size == 0 说明工具链没给尺寸：退回契约常量（shell_screen.h 布局规范）
            const uint64_t plane_bytes = plane.size ? plane.size : UNIFONT_PLANE0_BYTES;
            const uint64_t width_bytes = width.size ? width.size : UNIFONT_WIDTH_BYTES;
            fm->plane_bytes = plane_bytes;
            fm->width_bytes = width_bytes;
            if (plane.size != 0 && plane.size != UNIFONT_PLANE0_BYTES) {
                fm->reason = KERNEL_FONT_META_PLANE_SIZE_MISMATCH;
                fm->plane_bytes = plane.size;
                init_printk("Phase 3a font: unifont_plane0 size 0x%lx != contract 0x%lx",
                            (unsigned long)plane.size,
                            (unsigned long)UNIFONT_PLANE0_BYTES);
            } else if (width.size != 0 && width.size != UNIFONT_WIDTH_BYTES) {
                fm->reason = KERNEL_FONT_META_WIDTH_SIZE_MISMATCH;
                fm->width_bytes = width.size;
                init_printk("Phase 3a font: unifont_width size 0x%lx != contract 0x%lx",
                            (unsigned long)width.size,
                            (unsigned long)UNIFONT_WIDTH_BYTES);
            } else {
                phyaddr_t plane_pa = 0;
                phyaddr_t width_pa = 0;
                if (!loaded_kernel_va_to_pa(plane.va, plane_bytes, loaded_segs, &plane_pa) ||
                    !loaded_kernel_va_to_pa(width.va, width_bytes, loaded_segs, &width_pa)) {
                    fm->reason = KERNEL_FONT_META_OUTSIDE_SEGMENTS;
                    init_printk("Phase 3a font: symbol outside kernel segments "
                                "(plane va=0x%lx width va=0x%lx)",
                                (unsigned long)plane.va, (unsigned long)width.va);
                } else {
                    fm->plane_pa = plane_pa;
                    fm->width_pa = width_pa;
                    fm->valid = 1;
                    fm->reason = KERNEL_FONT_META_OK;
                    init_printk("Phase 3a font: plane0 pa=0x%lx (0x%lx B) "
                                "width pa=0x%lx (0x%lx B)",
                                (unsigned long)plane_pa, (unsigned long)plane_bytes,
                                (unsigned long)width_pa, (unsigned long)width_bytes);
                }
            }
        }
        if (!asset_reg_add(asset_names::kernel_font_meta, fm)) {
            init_printk("Phase 3a: asset dup: kernel_font_meta");
            init_fatal::halt(SRC_LOC());
        }
    }

    // ---- 4. 产出 P3 arena 起点（四段最高 VA 上调到 2MB，沿用旧计算口径）----
    //     交 init_main 转交 phase_3b：kernel_partition->set_arena(top, 2^48)。
    //     此后高半 VA 分配一律走 vbase_alloc_map 的 gap search，不再有全局
    //     bump 指针（旧 g_va_alloc_base 已随 legacy VA 分配器一并退场）。
    if (kernel_vaddr_top_out) *kernel_vaddr_top_out = align_up(kernel_vaddr_top, 0x200000);

    // ---- 4.5 kernel 身份资产（kernel_build_id_struct blob 0x70）----
    //      为什么放在四段加载之后：段指纹是在 load_section 里边拷边算的，
    //      到这里才凑齐。为什么放在这里而不是 phase_4：phase_4 手里没有
    //      kernel.elf 文件映像（build-id 只在 PT_NOTE 里，全流程只有本函数能看到它）。
    {
        ident.image_bytes = kelf_sz;
        uint32_t bid_len = 0;
        if (!read_gnu_build_id(elf_base, kelf_sz, ident.build_id, &bid_len)) {
            // 不 halt：没有 build-id 只意味着身份退化成"只有段指纹"，
            // 转储本身仍然有价值。工具侧据此降级（见 2×2 判读表）。
            init_printk("Phase 3a: kernel.elf has no NT_GNU_BUILD_ID "
                        "(identity = seg hashes only)");
        }
        ident.build_id_len = bid_len;

        // 载体必须是 kernel_persisit：资产树只是"名字→指针"，不保页；
        // 落在 kernel_file_property / tmp 上的话，清算一到就成悬垂指针。
        phyaddr_t id_pa = page_allocator_v2::free_ram_explore(1, 12);
        if (id_pa == 0) {
            init_printk("Phase 3a: kernel identity OOM");
            init_fatal::halt(SRC_LOC());
        }
        if (page_allocator_v2::pages_set({id_pa, 4096},
                                         page_state_t::kernel_persisit) != 0) {
            init_printk("Phase 3a: kernel identity pages_set failed");
            init_fatal::halt(SRC_LOC());
        }
        kernel_identity_t* id = reinterpret_cast<kernel_identity_t*>(
            (uint64_t)PHYACC_VA(id_pa));
        *id = ident;

        if (!asset_reg_add(asset_names::kernel_build_id_struct, id)) {
            init_printk("Phase 3a: asset dup: kernel_build_id_struct");
            init_fatal::halt(SRC_LOC());
        }

        // 一行说清"这次跑的到底是哪份 kernel.elf"——CI 与实机复盘的第一手证据。
        char hex[2 * KERNEL_BUILD_ID_MAX + 1];
        static const char k_digits[] = "0123456789abcdef";
        for (uint32_t i = 0; i < bid_len; ++i) {
            hex[2 * i]     = k_digits[(ident.build_id[i] >> 4) & 0xF];
            hex[2 * i + 1] = k_digits[ident.build_id[i] & 0xF];
        }
        hex[2 * bid_len] = '\0';
        init_printk("Phase 3a: kernel identity: build_id=%s segs=%u/4 "
                    "image_bytes=0x%lx p=0x%lx",
                    (bid_len != 0) ? hex : "(none)",
                    (unsigned)__builtin_popcount(ident.seg_hash_mask),
                    (unsigned long)ident.image_bytes, (unsigned long)id_pa);
    }

    // ---- 5. 归还短命借用缓冲（恰好一次；不再登记 kimg movable 资产）----
    //      此刻借用内容已全部消费完：四段已拷入独立物理页、低半/蹦床已落位到
    //      固定物理地址、字库元数据/身份指纹/描述 blob 均已入资产树。
    if (page_allocator_v2::pages_set({kelf_buf_pbase, kelf_pages << 12},
                                     page_state_t::free) != 0) {
        init_printk("Phase 3a: borrowed kernel.elf pages_set(free) failed");
        init_fatal::halt(SRC_LOC());
    }
    init_printk("Phase 3a: borrowed kernel.elf released p=0x%lx pages=%lu",
                (unsigned long)kelf_buf_pbase, (unsigned long)kelf_pages);

    init_printk("Phase 3a: done: borrowed=%p size=%lu vaddr_top=%p",
                (void*)kelf_buf_pbase, (unsigned long)kelf_sz, (void*)kernel_vaddr_top);

    // 资产树 dump（handoff 清单，字典序）
    if (g_asset_registry) {
        char line[512]; uint32_t o = 0;
        o += init_format(line + o, sizeof(line) - o, "Phase 3a: asset tree (%lu):",
                         (unsigned long)g_asset_registry->size());
        for (auto it = g_asset_registry->begin(); it != g_asset_registry->end(); ++it) {
            o += init_format(line + o, sizeof(line) - o, " [%s]", it->name);
        }
        init_printk("%s", line);
    }
    return 0;
}
