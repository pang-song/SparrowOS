#include "init/phase_3.h"
#include "abi/asset_names.h"
#include "abi/kernel_identity.h"              // kernel_identity_t（身份资产）
#include "abi/sparrowos_vmcore.h"             // SPARROWOS_KSEG_*（段下标契约）
#include "init/page_allocator_v2.h"
#include "init/init_fatal.h"
#include "init/initramfs_lookup.h"
#include "init/util/printk.h"
#include <elf.h>

// ============================================================================
// Phase 3a (串行): kernel.elf 解包 → 精确狙击 4 段 map 进 kernel_partition →
//                  产出进资产容器
// ============================================================================
//
// 本函数是纯"产出方"：产物全部进资产容器（隐式状态）。
// 失败语义统一为 fatal：任一环节出错（无 initramfs / ELF 损坏 / OOM / 段缺失 /
// 分区 map 失败 / 资产重复）都直接 init_fatal::halt(SRC_LOC())，仅成功路径返回 0。
//   - 四段 kernel_code/data/rodata/bss → "kernel_* mem"（vm_interval desc）
//   - kIMG（kernel.elf 瞬态文件映像）→ "kimg movable"（movable_file_entry_t desc）
//   - kernel 身份（NT_GNU_BUILD_ID + 四段源字节 FNV-1a）→
//     "kernel_build_id_struct blob 0x70"（kernel_identity_t，载体 kernel_persisit）
//   - 入口点 → 经 entry_vaddr_out 直出（init 内部消费，不进 handoff 资产注册表）
//   - 四段最高 VA → 经 kernel_vaddr_top_out 直出（init_main 转交 phase_3b set_arena）
// ctx/header 管线退居幕后（偶然复杂度），调用点从容器按 arg0 取资产。
//
// 设计：
//   1. kernel.elf 完整文件 → 瞬态端分配 kimg_pbase（kIMG 文件的家，经 init
//      世界窗口 PHYACC_VA 访问）
//   2. 不再遍历所有 PT_LOAD 加载；按段名精确命中 4 个段：
//        .text(.text_main) / .data / .rodata / .bss
//      每段三关：名字匹配 → 确认在 PT_LOAD 内 → is_kernel_address 确认内核区间
//   3. 独立分配物理页 + 拷贝/清零 + map 进 kernel_partition（高半槽 256..511）
//   4. 所属 LOAD 的 p_paddr 写回真实 PA（kernel.elf 经 kIMG 自省契约不变）
//   5. kIMG 不做专用映射（恒等窗口已覆盖），登记 movable 资产即可
//   ap_bootstrap 低地址段不做加载（本函数只管内核区间资产）
//
// 依赖：kld.ld 下每个主段独立成 LOAD（section ⊇ LOAD 1:1），p_paddr 写回即整段真实 PA。
//
// ════════════════════════════════════════════════════════════════════════
// kernel 身份采集（本函数顺手做的第 5 件事）
// ════════════════════════════════════════════════════════════════════════
// 本函数是**唯一**同时握着"kernel.elf 完整文件映像（kimg）"与"四段真实物理
// 安置"的时刻，所以身份指纹必须在这里抄出来：
//   · NT_GNU_BUILD_ID 位于 PT_NOTE 段，**不是 PT_LOAD** —— 我们只搬四个内核段，
//     不在这里抄一份，那 20 字节永远进不了 DRAM，也就永远不在转储里；
//   · kimg 里虽然也有它，但 kimg 的页状态是 kernel_file_property，panic 侧的
//     页框回收表里有它（只是排最后），不能当持久载体。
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

/// 从 kimg 的 ELF 文件映像里读 NT_GNU_BUILD_ID。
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

} // namespace

loc_code_t phase_3a_load_kernel(mmu_partition* kernel_partition, const ctx_early_mem* em,
                                const BootInfoHeader_v2* /*header*/, uint64_t* entry_vaddr_out,
                                vaddr_t* kernel_vaddr_top_out) {
    phyaddr_t kimg_pbase = 0;
    if (!kernel_partition) return SRC_LOC();

    // ---- 1. 从 initramfs 定位 kernel.elf，拷贝到瞬态端 ----
    if (em->ramfs_base == 0) {
        init_printk("Phase 3a: initramfs not present"); init_fatal::halt(SRC_LOC());
    }
    // v4：ramfs_base / kimg_pbase 都是 PA，一切解引用经 init 世界窗口（PHYACC_VA）
    const initramfs_header* rh =
        (const initramfs_header*)(uint64_t)PHYACC_VA(em->ramfs_base);
    uint64_t kelf_sz = 0;
    uint64_t kelf_in_ramfs_va = initramfs_lookup(rh, "/kernel.elf", &kelf_sz);
    if (kelf_in_ramfs_va == 0 || kelf_sz == 0) {
        init_printk("Phase 3a: initramfs_lookup failed"); init_fatal::halt(SRC_LOC());
    }
    uint64_t kelf_pages = align_up(kelf_sz, 4096) >> 12;
    kimg_pbase = page_allocator_v2::free_ram_explore(kelf_pages, 12);
    if (kimg_pbase == 0) {
        init_printk("Phase 3a: transient OOM: %lx pages", (unsigned long)kelf_pages); init_fatal::halt(SRC_LOC());
    }
    // kimg = 从 initramfs 解包出的 kernel.elf 瞬态文件 → kernel_file_property
    if (page_allocator_v2::pages_set({kimg_pbase, kelf_pages << 12},
                                     page_state_t::kernel_file_property) != 0) {
        init_printk("Phase 3a: kimg pages_set failed"); init_fatal::halt(SRC_LOC());
    }
    // lookup 返回与 rh 同一地址空间（rh 是窗口 VA，故这里也是 VA），不能再套窗口
    ksystemramcpy((void*)(uint64_t)kelf_in_ramfs_va,
                  (void*)(uint64_t)PHYACC_VA(kimg_pbase), kelf_sz);
    ksetmem_8((void*)(uint64_t)PHYACC_VA(kimg_pbase + kelf_sz), 0, (kelf_pages << 12) - kelf_sz);
    init_printk("Phase 3a: kernel.elf (transient) at 0x%lx size=%lx",
                (unsigned long)kimg_pbase, (unsigned long)kelf_sz);

    // ---- 2. ELF header 校验 ----
    uint8_t* elf_base = (uint8_t*)(uint64_t)PHYACC_VA(kimg_pbase);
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

    // 身份指纹累加器：load_section 边拷边算，不额外扫一遍 kimg。
    kernel_identity_t ident{};
    ident.struct_bytes   = sizeof(kernel_identity_t);
    ident.layout_version = KERNEL_IDENTITY_LAYOUT_VERSION;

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
        Elf64_Phdr* owner = nullptr;
        for (Elf64_Half i = 0; i < ehdr->e_phnum; i++) {
            Elf64_Phdr* ph = (Elf64_Phdr*)(elf_base + ehdr->e_phoff + i * ehdr->e_phentsize);
            if (ph->p_type != PT_LOAD) continue;
            if (sh.sh_addr >= ph->p_vaddr &&
                sh.sh_addr + sh.sh_size <= ph->p_vaddr + ph->p_memsz) {
                owner = ph;
                break;
            }
        }
        if (!owner) fail_halt("not in any PT_LOAD");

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
                fail_halt("offset out of kIMG range");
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
            void* src = (void*)(uint64_t)PHYACC_VA(kimg_pbase + sh.sh_offset);
            ksystemramcpy(src, (void*)(uint64_t)PHYACC_VA(pa), sh.sh_size);
            if (sz > sh.sh_size) {
                ksetmem_8((void*)(uint64_t)PHYACC_VA(pa + sh.sh_size), 0, sz - sh.sh_size);
            }
            // 身份指纹：算的是**源字节**（kimg 里那份刚要搬进去的东西），
            // 与搬运共用同一个指针，不额外扫一遍文件。
            ident.seg_fnv64[kseg] = kernel_identity_fnv1a64(src, sh.sh_size);
            ident.seg_hash_mask  |= KERNEL_IDENTITY_HASH_VALID(kseg);
        }
        ident.seg_bytes[kseg] = sh.sh_size;

        // 写回真实 PA 到所属 LOAD 的 p_paddr（kld.ld 下段⊇LOAD 1:1，整段即真实 PA）
        owner->p_paddr = pa;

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

    // ---- 4. 产出 P3 arena 起点（四段最高 VA 上调到 2MB，沿用旧计算口径）----
    //     交 init_main 转交 phase_3b：kernel_partition->set_arena(top, 2^48)。
    //     此后高半 VA 分配一律走 vbase_alloc_map 的 gap search，不再有全局
    //     bump 指针（旧 g_va_alloc_base 已随 legacy VA 分配器一并退场）。
    if (kernel_vaddr_top_out) *kernel_vaddr_top_out = align_up(kernel_vaddr_top, 0x200000);

    // ---- 4.5 kernel 身份资产（kernel_build_id_struct blob 0x70）----
    //      为什么放在四段加载之后：段指纹是在 load_section 里边拷边算的，
    //      到这里才凑齐。为什么放在这里而不是 phase_4：phase_4 手里没有
    //      kimg 文件映像（build-id 只在 PT_NOTE 里，全流程只有本函数能看到它）。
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

    // ---- 5. kIMG 作为 movable 资产（不再专用映射——init 世界窗口已覆盖） ----
    //      movable_file_entry_t{ base_ppn, size }：offset 0 起即文件内容，
    //      init 侧访问经窗口（PHYACC_VA），kernel 侧经 Kspace_phyaddr_access_window。
    {
        movable_file_entry_t* kimg_desc = new movable_file_entry_t{
            .base_ppn = kimg_pbase >> 12,
            .size     = kelf_sz,
        };
        if (!asset_reg_add(asset_names::kimg, kimg_desc)) {
            init_printk("Phase 3a: asset dup: kimg");
            init_fatal::halt(SRC_LOC());
        }
    }

    init_printk("Phase 3a: done: kIMG(transient) %p size=%lu vaddr_top=%p",
                (void*)kimg_pbase, (unsigned long)kelf_sz, (void*)kernel_vaddr_top);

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
