/* ════════════════════════════════════════════════════════════════════════
 * user/elf_image.cpp — VFS 元数据读取 + 严格 ELF 校验（H-5）
 *
 * 拆分来源：process_create.cpp（2026-12-08）。
 * H-5：不再访问 initramfs asset / FPA 整文件拷贝 / PHYACC_VA；通过调用者
 * view 打开 `/tests/*`（O_RDONLY）取得 inode，经 vfs_inode_read_kernel 读
 * ELF header 与逐条 program header（C9：不分配源页、不回填源页缓存），
 * 完成原有严格校验。校验分三段：ELF 头 → 程序头循环（逐条 PT_LOAD 规则）
 * → 全局布局（区间不重叠 + entry 落在可执行段）。三段都无锁、无副作用；
 * 文件大小取 inode i_size 快照（i_lock）。
 * ════════════════════════════════════════════════════════════════════════ */

#include "user/elf_image.h"

#include <stdint.h>
#include <elf.h>

#include "ummu/ummu.h"                     // USER_VA_ARENA_BOTTOM / _TOP

#include "vfs/inode.h"
#include "vfs/inode_read.h"                // vfs_inode_read_kernel（D6）
#include "vfs/open.h"                      // vfs_open
#include "vfs/file.h"                      // file_t / vfs_file_put
#include "abi/usercall_abi.h"              // O_RDONLY / S_ISREG / E*_V
#include "util/lock.h"                     // spinlock_interrupt_about_guard（i_lock）

#include "log/printk.h"
#include "user/uproc.h"

namespace {

/* 用 why 记录原因并返回 -ENOEXEC；已有更具体的 why 时不覆盖。 */
KURD_t reject(const char** why, const char* w)
{
    if (why && *why == nullptr) *why = w;
    return uproc::fail(uproc::ENOEXEC, uproc::ev::ELF);
}

/* 从 inode 读 [off, off+len) 完整到 kbuf（按短读循环补齐，EOF/负 errno 一律
 * 失败）。vfs_inode_read_kernel 不循环补读，由调用方按短读循环。 */
bool read_inode_exact(inode_t* ino, uint64_t off, void* buf, uint64_t len)
{
    uint8_t* dst = static_cast<uint8_t*>(buf);
    uint64_t got = 0;
    while (got < len) {
        const int64_t r = vfs_inode_read_kernel(ino, off + got, dst + got,
                                                len - got);
        if (r <= 0) return false;             // 负 errno 或 EOF 短读
        uint64_t take = static_cast<uint64_t>(r);
        if (take > len - got) take = len - got;   // 防御：契约保证 r <= len
        got += take;
    }
    return true;
}

/* ── 第一段：ELF 头 ─────────────────────────────────────────────────── */
bool ehdr_ok(const Elf64_Ehdr* eh, uint64_t size, const char** why)
{
    if (size < sizeof(Elf64_Ehdr)) { if (why) *why = "file smaller than Elf64_Ehdr"; return false; }

    if (eh->e_ident[EI_MAG0] != ELFMAG0 ||
        eh->e_ident[EI_MAG1] != ELFMAG1 ||
        eh->e_ident[EI_MAG2] != ELFMAG2 ||
        eh->e_ident[EI_MAG3] != ELFMAG3) { if (why) *why = "bad ELF magic"; return false; }
    if (eh->e_ident[EI_CLASS] != ELFCLASS64)  { if (why) *why = "not ELF64"; return false; }
    if (eh->e_ident[EI_DATA] != ELFDATA2LSB)  { if (why) *why = "not little-endian"; return false; }
    if (eh->e_type != ET_EXEC)                { if (why) *why = "e_type != ET_EXEC"; return false; }
    if (eh->e_machine != EM_X86_64)           { if (why) *why = "e_machine != EM_X86_64"; return false; }

    if (eh->e_phentsize != sizeof(Elf64_Phdr)) { if (why) *why = "bad e_phentsize"; return false; }
    if (eh->e_phnum == 0)                      { if (why) *why = "e_phnum == 0"; return false; }
    if (eh->e_phnum > ELF_MAX_PHNUM)           { if (why) *why = "e_phnum too large"; return false; }

    if (eh->e_phoff > size) { if (why) *why = "e_phoff out of file"; return false; }
    const uint64_t ph_bytes = static_cast<uint64_t>(eh->e_phnum) * sizeof(Elf64_Phdr);
    if (ph_bytes > size - eh->e_phoff) {
        if (why) *why = "program header table out of file";
        return false;
    }
    return true;
}

/* 单条 PT_LOAD 规则（p_type 已确认是 PT_LOAD）。
 * 对齐规则只保 congruence（与 Linux elf_map 一致）：
 *   p_offset ≡ p_vaddr (mod 4K)。这是唯一仍被强制的「对齐」条件——
 *   页内偏移必须一致，loader 才能用 page_align(p_vaddr) 起映射、
 *   用 off = p_offset - (p_vaddr & 0xFFF) 修正文件偏移。
 * p_filesz / p_memsz 不要求整页：文件尾/BSS 尾由懒加载按页切分处理
 * （process_map.cpp）。p_offset - delta 在 congruence 下天然非负（见下）。 */
bool phdr_ok(const Elf64_Phdr* ph, uint64_t size, const char** why)
{
    const uint64_t off_delta = ph->p_offset & ELF_PAGE_MASK;
    const uint64_t va_delta  = ph->p_vaddr  & ELF_PAGE_MASK;
    if (off_delta != va_delta) {
        if (why) *why = "p_offset and p_vaddr not congruent mod 4K";
        return false;
    }
    /* congruence ⇒ p_offset % 4K == delta ⇒ p_offset >= delta：映射基址
     * 对应的文件偏移 off = p_offset - delta 不会下溢。 */
    if (ph->p_memsz == 0)                    { if (why) *why = "p_memsz == 0"; return false; }
    if (ph->p_memsz < ph->p_filesz)          { if (why) *why = "p_memsz < p_filesz"; return false; }

    if (ph->p_offset > size)                 { if (why) *why = "p_offset beyond file"; return false; }
    if (ph->p_filesz > size - ph->p_offset)  { if (why) *why = "p_offset + p_filesz beyond file"; return false; }

    /* 用户低半区 + 无 64 位溢出（用 TOP 相减同时完成溢出判定）。
     * 越界判定按页对齐后的末端：memsz 不必整页，但映射到最后一个 PTE 页的
     * 虚拟区间（[vaddr, align_up(vaddr+memsz))）仍不得越过用户半区。 */
    if (ph->p_vaddr < USER_VA_ARENA_BOTTOM) { if (why) *why = "p_vaddr below user arena"; return false; }
    if (ph->p_vaddr >= USER_VA_ARENA_TOP)   { if (why) *why = "p_vaddr above user half"; return false; }
    if (ph->p_memsz > USER_VA_ARENA_TOP - ph->p_vaddr) {
        if (why) *why = "p_vaddr + p_memsz crosses user half";
        return false;
    }
    const uint64_t vend_aligned =
        (ph->p_vaddr + ph->p_memsz + ELF_PAGE_MASK) & ~ELF_PAGE_MASK;
    if (vend_aligned > USER_VA_ARENA_TOP) {
        if (why) *why = "align_up(p_vaddr + p_memsz) crosses user half";
        return false;
    }

    /* p_align：0/1 = 无对齐要求；否则必须是 >=4K 的 2 的幂。 */
    if (ph->p_align != 0 && ph->p_align != 1) {
        if (ph->p_align < ELF_PAGE_SIZE ||
            (ph->p_align & (ph->p_align - 1)) != 0) {
            if (why) *why = "p_align not a >=4K power of two";
            return false;
        }
    }

    /* W^X：拒绝同时可写 + 可执行。 */
    if ((ph->p_flags & PF_W) && (ph->p_flags & PF_X)) {
        if (why) *why = "p_flags W+X rejected (W^X)";
        return false;
    }
    return true;
}

/* ── 第二段：程序头循环 → 逐条读 Phdr 并收集 PT_LOAD ──────────────────── */
bool collect_segments(inode_t* ino, uint64_t size, const Elf64_Ehdr* eh,
                      load_seg* segs, uint32_t& nload, const char** why)
{
    const uint64_t ph_tbl = static_cast<uint64_t>(eh->e_phoff);
    nload = 0;

    for (uint32_t i = 0; i < static_cast<uint32_t>(eh->e_phnum); ++i) {
        Elf64_Phdr ph{};
        const uint64_t ph_off =
            ph_tbl + static_cast<uint64_t>(i) * sizeof(Elf64_Phdr);
        if (!read_inode_exact(ino, ph_off, &ph, sizeof(ph))) {
            if (why) *why = "short read program header table";
            return false;
        }

        if (ph.p_type == PT_INTERP) { if (why) *why = "PT_INTERP forbidden"; return false; }
        if (ph.p_type != PT_LOAD) continue;   // PT_NOTE / others ignored

        if (nload >= ELF_MAX_LOAD_SEGS) { if (why) *why = "too many PT_LOAD segments"; return false; }
        if (!phdr_ok(&ph, size, why)) return false;

        load_seg& s = segs[nload++];
        s.vaddr  = ph.p_vaddr;
        s.vend   = ph.p_vaddr + ph.p_memsz;
        s.offset = ph.p_offset;
        s.filesz = ph.p_filesz;
        s.memsz  = ph.p_memsz;
        s.flags  = ph.p_flags;
    }

    if (nload == 0) { if (why) *why = "no PT_LOAD segment"; return false; }
    return true;
}

/* ── 第三段：全局布局（两两不重叠 + entry 落点）────────────────────── */
bool layout_ok(const load_seg* segs, uint32_t nload, uint64_t entry, const char** why)
{
    /* 映射粒度是 PTE 页，且 vaddr 可以非页对齐（只要求 congruence）：
     * 每个段实际占 [page_align(vaddr), align_up(vend))，重叠按这个页区间判定。
     * entry 判定仍用原始 [vaddr, vend)：页首 padding 不是程序内容。 */
    for (uint32_t i = 0; i < nload; ++i) {
        const uint64_t istart = segs[i].vaddr & ~ELF_PAGE_MASK;
        const uint64_t ivend  = (segs[i].vend + ELF_PAGE_MASK) & ~ELF_PAGE_MASK;
        for (uint32_t j = i + 1; j < nload; ++j) {
            const uint64_t jstart = segs[j].vaddr & ~ELF_PAGE_MASK;
            const uint64_t jvend  = (segs[j].vend + ELF_PAGE_MASK) & ~ELF_PAGE_MASK;
            if (istart < jvend && jstart < ivend) {
                if (why) *why = "PT_LOAD page-aligned intervals overlap";
                return false;
            }
        }
    }

    for (uint32_t i = 0; i < nload; ++i) {
        if ((segs[i].flags & PF_X) && entry >= segs[i].vaddr && entry < segs[i].vend)
            return true;
    }
    if (why) *why = "e_entry not inside an executable PT_LOAD";
    return false;
}

KURD_t validate_inode(inode_t* ino, uint64_t size,
                      load_seg* segs, uint32_t& nload,
                      uint64_t& entry, uint64_t& e_phoff,
                      uint32_t& e_phentsize, uint32_t& e_phnum,
                      uint64_t& phdr_addr, const char** why)
{
    nload = 0;
    entry = 0;
    e_phoff = 0;
    e_phentsize = 0;
    e_phnum = 0;
    phdr_addr = 0;
    if (why) *why = nullptr;

    if (ino == nullptr) return reject(why, "inode is null");
    if (size < sizeof(Elf64_Ehdr)) return reject(why, "file smaller than Elf64_Ehdr");

    Elf64_Ehdr eh{};
    if (!read_inode_exact(ino, 0, &eh, sizeof(eh))) {
        return reject(why, "failed to read ELF header");
    }
    if (!ehdr_ok(&eh, size, why)) return reject(why, "bad ELF header");

    if (!collect_segments(ino, size, &eh, segs, nload, why))
        return reject(why, "bad program header");

    entry = static_cast<uint64_t>(eh.e_entry);
    if (!layout_ok(segs, nload, entry, why))
        return reject(why, "bad segment layout");

    e_phoff     = static_cast<uint64_t>(eh.e_phoff);
    e_phentsize = static_cast<uint32_t>(eh.e_phentsize);
    e_phnum     = static_cast<uint32_t>(eh.e_phnum);

    /* AT_PHDR 按 Linux `create_elf_tables` 公式：找覆盖 e_phoff 的 PT_LOAD，
     * phdr_addr = p_vaddr + (e_phoff - p_offset)；无覆盖段保持 0。
     * 多个段同时覆盖时与 Linux 一致取最后一个匹配项。 */
    for (uint32_t i = 0; i < nload; ++i) {
        const load_seg& s = segs[i];
        if (s.offset <= e_phoff && e_phoff - s.offset < s.filesz) {
            phdr_addr = s.vaddr + (e_phoff - s.offset);
        }
    }

    return uproc::ok(uproc::ev::ELF);
}

}  // namespace

KURD_t elf_image_load(vfs_view_t* view, const char* path, elf_image* out)
{
    if (out == nullptr) return uproc::fail(uproc::EINVAL, uproc::ev::IMAGE);
    *out = elf_image{};

    if (path == nullptr || path[0] != '/') {
        pr_err("[uproc] path must be absolute (/...)\n");
        return uproc::fail(uproc::EINVAL, uproc::ev::LOOKUP);
    }
    if (view == nullptr) {
        pr_err("[uproc] %s: no VFS view\n", path);
        return uproc::fail(uproc::ENOENT, uproc::ev::LOOKUP);
    }

    /* ── 1. view 内打开目标文件（O_RDONLY，不创建）── */
    file_t* f = nullptr;
    const int oret = vfs_open(view, nullptr, path, O_RDONLY, 0, &f);
    if (oret != 0 || f == nullptr || f->f_inode == nullptr) {
        pr_err("[uproc] open %s failed rc=%d\n", path, oret);
        uint16_t reason = uproc::ENOENT;
        uint8_t  ev     = uproc::ev::LOOKUP;
        if (-oret == static_cast<int>(ENOMEM_V)) {
            reason = uproc::ENOMEM;
            ev     = uproc::ev::IMAGE;
        } else if (-oret == static_cast<int>(EINVAL_V)) {
            reason = uproc::EINVAL;
            ev     = uproc::ev::LOOKUP;
        }
        return uproc::fail(reason, ev);
    }

    inode_t* ino = f->f_inode;
    if (!SPARROW_S_ISREG(ino->i_mode)) {
        pr_err("[uproc] %s: not a regular file\n", path);
        vfs_file_put(f);
        return uproc::fail(uproc::ENOEXEC, uproc::ev::IMAGE);
    }

    /* 文件大小取 inode i_size 快照（i_lock）；不白读整个文件。 */
    uint64_t file_size = 0;
    {
        spinlock_interrupt_about_guard g(ino->i_lock);
        file_size = ino->i_size;
    }
    if (file_size == 0) {
        pr_err("[uproc] %s: empty image\n", path);
        vfs_file_put(f);
        return uproc::fail(uproc::ENOEXEC, uproc::ev::IMAGE);
    }
    if (file_size > ELF_MAX_IMAGE_BYTES) {
        pr_err("[uproc] %s too large (%llu bytes)\n", path,
               static_cast<unsigned long long>(file_size));
        vfs_file_put(f);
        return uproc::fail(uproc::ENOMEM, uproc::ev::IMAGE);
    }
    pr_info("[uproc] path=%s bytes=%llu (vfs)\n", path,
            static_cast<unsigned long long>(file_size));

    /* file 的 inode 引用转交给 out；随后释放 file。 */
    vfs_inode_get(ino);
    vfs_file_put(f);

    out->inode = ino;
    out->size  = file_size;

    /* ── 2. 严格 ELF 校验（元数据经 read_kernel 读取）── */
    const char* why = nullptr;
    KURD_t vk = validate_inode(ino, file_size, out->segs, out->nload,
                               out->entry, out->e_phoff, out->e_phentsize,
                               out->e_phnum, out->phdr_addr, &why);
    if (error_kurd(vk)) {
        pr_err("[uproc] strict ELF reject: %s (-ENOEXEC)\n",
               why != nullptr ? why : "(unknown)");
        elf_image_release(out);
        return vk;
    }
    pr_info("[uproc] ELF ok: loads=%u entry=0x%llx\n",
            static_cast<unsigned>(out->nload),
            static_cast<unsigned long long>(out->entry));
    return uproc::ok(uproc::ev::ELF);
}

void elf_image_release(elf_image* img)
{
    if (img == nullptr) return;
    if (img->inode != nullptr) {
        vfs_inode_put(img->inode);
    }
    *img = elf_image{};
}
