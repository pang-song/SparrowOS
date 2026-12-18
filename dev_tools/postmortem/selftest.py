#!/usr/bin/env python3
"""selftest.py —— postmortem stage 0/2 的宿主自测（合成一份"完美匹配"的转储）

为什么需要它：真机 dump 的 kernel.elf 往往已经丢了（或者又被重编过），
而 stage 2/3 的符号路径**只有在镜像匹配时才该跑**。没有一份匹配的样本，
这条路就永远没被验证过 —— 这正是"工具写完就算完"的典型事故。

做法：拿一份真实 kernel.elf，按它自己的段与符号，合成一份最小转储：
  · note v2（真 build_id + 四段源字节 FNV，取段规则与 phase_3a 一致）；
  · .text/.data/.rodata 原样、.bss 全零；
  · 一页 bbs（magic/version/will/whistle/kernel_4_sges/窗口）；
  · .bss 里塞 g_panic_ncpu / g_panic_owner / g_panic_slots 与 4 个槽位
    （2 = 赢家 FILLED，1 = GATED，3 = 败犬 HALTED，0 = 无事）；
  · 每核 running 的宿主是**运行期指针** g_each_cpu_sched_cmplx（收归跳 1）：
    .bss 里写指针值，数组页另起虚拟页 + 页表映射，running[0] 按
    pm-dump --print-layout 给的编译期 offsetof 落位。
然后跑 pm-dump + stage_0 + stage_2，断言判读结果。

这不是"用合成数据糊弄验收"：合成的是**输入形状**，判据仍然走真实代码路径。
真机样本的验收仍是文档 §7 的"三份真机 dump"。
"""
import argparse
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile

PT_LOAD, PT_NOTE = 1, 4
ET_CORE, EM_X86_64 = 4, 62
NOTE_TYPE = 0x53504D44
OWNER = b"SPARROW\x00"
PANIC_BBS_MAGIC = 0x50414E4943424253
PANIC_BBS_VERSION = 11
HALTED, FILLED, GATED = 1, 2, 4
FAKE_NCPU = 4          # 合成 dump 的核数（g_panic_ncpu）；阶段判据靠它落 AP_BRINGUP


def fnv1a64(buf):
    h = 0xCBF29CE484222325
    for b in buf:
        h = ((h ^ b) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


def read_elf(path):
    with open(path, "rb") as fp:
        f = fp.read()
    if f[:4] != b"\x7fELF":
        raise SystemExit("%s: 不是 ELF" % path)
    e_shoff = struct.unpack_from("<Q", f, 0x28)[0]
    e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", f, 0x3A)
    shstr_off = struct.unpack_from("<Q", f, e_shoff + e_shstrndx * e_shentsize + 0x18)[0]
    shstr = f[shstr_off:]
    secs = {}
    for i in range(e_shnum):
        o = e_shoff + i * e_shentsize
        name, typ, flags, addr, off, size = struct.unpack_from("<IIQQQQ", f, o)
        nm = shstr[name:].split(b"\x00")[0].decode()
        secs[nm] = {"type": typ, "addr": addr, "off": off, "size": size}
    syms = {}
    for i in range(e_shnum):
        o = e_shoff + i * e_shentsize
        typ = struct.unpack_from("<I", f, o + 4)[0]
        if typ != 2:  # SHT_SYMTAB
            continue
        stridx = struct.unpack_from("<I", f, o + 0x28)[0]
        so = struct.unpack_from("<Q", f, e_shoff + stridx * e_shentsize + 0x18)[0]
        ss = struct.unpack_from("<Q", f, e_shoff + stridx * e_shentsize + 0x20)[0]
        strs = f[so:so + ss]
        ent_off = struct.unpack_from("<Q", f, o + 0x18)[0]
        ent_sz = struct.unpack_from("<Q", f, o + 0x20)[0]
        cnt = ent_sz // 24
        for k in range(cnt):
            nm, info, _oth, shndx, val, _sz = struct.unpack_from(
                "<IBBHQQ", f, ent_off + k * 24)
            if shndx == 0 or nm == 0 or nm >= ss:
                continue
            name = strs[nm:].split(b"\x00")[0].decode()
            if name and (name not in syms or (info >> 4) == 1):
                syms[name] = val
        break
    # build-id
    e_phoff = struct.unpack_from("<Q", f, 0x20)[0]
    e_phnum = struct.unpack_from("<H", f, 0x38)[0]
    build_id = b""
    for i in range(e_phnum):
        o = e_phoff + i * 56
        p_type, _, p_off, _, _, p_filesz, _, _ = struct.unpack_from("<IIQQQQQQ", f, o)
        if p_type != PT_NOTE:
            continue
        pos = 0
        while pos + 12 <= p_filesz:
            namesz, descsz, ntype = struct.unpack_from("<III", f, p_off + pos)
            na = pos + 12
            da = na + ((namesz + 3) & ~3)
            nx = da + ((descsz + 3) & ~3)
            if da > p_filesz or nx > p_filesz:
                break
            if ntype == 3 and namesz == 4 and f[p_off + na:p_off + na + 3] == b"GNU":
                build_id = f[p_off + da:p_off + da + descsz]
            pos = nx
    return f, secs, syms, build_id


def align_up(v, a):
    return (v + a - 1) & ~(a - 1)


def main(argv):
    ap = argparse.ArgumentParser()
    ap.add_argument("--elf", default="kernel.elf")
    ap.add_argument("--pm-dump", default="build-postmortem/pm-dump")
    ap.add_argument("--keep", action="store_true", help="保留中间产物便于排查")
    args = ap.parse_args(argv)

    self_dir = os.path.dirname(os.path.abspath(__file__))
    repo = os.path.abspath(os.path.join(self_dir, "../.."))
    elf_path = args.elf if os.path.isabs(args.elf) else os.path.join(repo, args.elf)
    pm_dump = args.pm_dump if os.path.isabs(args.pm_dump) else os.path.join(repo, args.pm_dump)
    if not os.path.isfile(pm_dump):
        raise SystemExit("缺 %s（先 cmake -S dev_tools/postmortem -B build-postmortem && cmake --build）"
                         % pm_dump)

    # ── 编译期布局（每核调度域 + task）──
    # 收归跳 1 之后每核 running 不再是 .bss 数组：.bss 里只有指针
    # g_each_cpu_sched_cmplx，值 = 数组基址，running[i] 的地址要按
    # 基址 + i*sizeof + offsetof(…, running) 求。Python 拿不到 offsetof，
    # 也不硬编码（结构体一改就静默错位）—— 唯一真源是 C++ 头，问 pm-dump 要。
    # task 的偏移同理：2026-12-08 剪 u_ctx_t 字段后，本文件里那批手写常量
    # 全部错位（合成转储的 task 全是 0），一并改成问 pm-dump 要。
    try:
        lay = json.loads(subprocess.check_output(
            [pm_dump, "--print-layout"], text=True))
        cplx = lay["each_cpu_sched_cmplx"]
        T = lay["task"]
        cplx_size = int(cplx["size"])
        off_running = int(cplx["running"])
        task_size = int(T["size"])
    except (subprocess.CalledProcessError, OSError, ValueError, KeyError) as e:
        raise SystemExit("pm-dump --print-layout 失败（先构建 build-postmortem）: %s" % e)
    if not (0 < off_running and off_running + 8 <= cplx_size):
        raise SystemExit("each_cpu_sched_cmplx 布局不合理: %r" % cplx)
    if not (0 < task_size and task_size <= 0x1000):
        raise SystemExit("task 布局不合理: %r" % T)
    TASK = {k: int(v) for k, v in T.items()}

    raw, secs, syms, build_id = read_elf(elf_path)
    seg_names = [".text", ".data", ".rodata", ".bss"]
    for n in seg_names:
        if n not in secs:
            raise SystemExit("elf 缺少 %s" % n)

    text_pa = 0x1000000
    pas = {}
    cur = text_pa
    for n in seg_names[:3]:
        pas[n] = cur
        cur = align_up(cur + secs[n]["size"], 0x1000)
    bss_pa = 0x2000000
    pas[".bss"] = bss_pa
    bss_end = bss_pa + secs[".bss"]["size"]
    bbs_pa = align_up(bss_end, 0x1000)
    # 页表三页：PD / PT / "堆"（槽位数组住在这里 —— 故意不放 .bss，
    # 这样 stage 2 必须真的走页表才能读到，而不是靠四段贴图蒙对）。
    ptbl_pa = align_up(bbs_pa + 0x1000, 0x1000)
    pd_pa, pt_pa, heap_pa = ptbl_pa, ptbl_pa + 0x1000, ptbl_pa + 0x2000
    gs_pa = ptbl_pa + 0x3000
    GS_COMPLEX_BYTES = 24576          # sizeof(gs_complex_t) = 6 页（stride 同值）
    ring_pa = ptbl_pa + 0x9000        # PT 环（2 页）：前 0x100 是"垃圾"，尾部是真包
    RING_BYTES = 0x2000
    dram_top = ring_pa + RING_BYTES

    # ── 每核调度域数组（g_each_cpu_sched_cmplx 指向的运行期数组）──
    # 物理页接在 ring 之后（窗口末尾 dram_top 跟着抬），虚拟页紧挨槽位页
    # （array_va / task_va 在 slots_va 定义处给）。两者都要真的进 dump 并被
    # 页表映射：pm-dump 先解引用 .bss 里的指针拿到基址，再按
    # offsetof(…, running) 走页表逐核读字段 —— 读不到就当"该核没登记"。
    # 页数按 FAKE_NCPU 个元素的最后一个 running 字段算，布局来自 pm-dump。
    cplx_pages = (off_running + (FAKE_NCPU - 1) * cplx_size + 8 + 0xFFF) // 0x1000
    array_pa = dram_top
    # task 独占一页（sizeof(task) 1 KiB 量级，塞不进槽位页尾）：跟在数组页之后。
    task_pa = array_pa + cplx_pages * 0x1000
    dram_top = task_pa + 0x1000

    # ── 四段源字节 FNV（.bss 是 NOBITS，掩码位留 0） ──
    seg_fnv, seg_bytes, mask = [0] * 4, [0] * 4, 0
    for i, n in enumerate(seg_names):
        s = secs[n]
        seg_bytes[i] = s["size"]
        if s["type"] != 8:  # SHT_NOBITS
            seg_fnv[i] = fnv1a64(raw[s["off"]:s["off"] + s["size"]])
            mask |= 1 << i

    note_desc = bytearray(288)
    struct.pack_into("<Q", note_desc, 0, 1794200000)   # t0
    struct.pack_into("<I", note_desc, 8, 1000)         # t0_ns
    struct.pack_into("<I", note_desc, 12, 5000)        # t1_ns
    struct.pack_into("<Q", note_desc, 16, 1794200001)  # t1
    struct.pack_into("<Q", note_desc, 32, 4)           # lpc
    struct.pack_into("<I", note_desc, 36, 2)           # executor x2apic
    struct.pack_into("<Q", note_desc, 40, gs_pa)  # GS_complex_base
    for i, n in enumerate(seg_names):
        vb = secs[n]["addr"]
        base = i * 32 + 48
        struct.pack_into("<QQQ", note_desc, base, vb >> 12, pas[n] >> 12,
                         align_up(secs[n]["size"], 0x1000) >> 12)
        struct.pack_into("<H", note_desc, base + 24, 0x61D)
    # kernel_id @176
    struct.pack_into("<II", note_desc, 176, 0x70, 1)
    struct.pack_into("<I", note_desc, 184, len(build_id))
    note_desc[188:188 + len(build_id)] = build_id
    struct.pack_into("<I", note_desc, 208, mask)
    struct.pack_into("<Q", note_desc, 216, len(raw))   # image_bytes
    for i in range(4):
        struct.pack_into("<Q", note_desc, 224 + i * 8, seg_fnv[i])
        struct.pack_into("<Q", note_desc, 256 + i * 8, seg_bytes[i])

    # ── bbs 页 ──
    bbs = bytearray(0x1000)
    struct.pack_into("<QIIIII", bbs, 0, PANIC_BBS_MAGIC, PANIC_BBS_VERSION, 4, 2, 0, 0)
    for i, n in enumerate(seg_names):
        vb = secs[n]["addr"]
        base = 32 + i * 32
        struct.pack_into("<QQQ", bbs, base, vb >> 12, pas[n] >> 12,
                         align_up(secs[n]["size"], 0x1000) >> 12)
        struct.pack_into("<H", bbs, base + 24, 0x61D)
    struct.pack_into("<QQQ", bbs, 160, 0x3FFD40000000 >> 12, 0, dram_top >> 12)  # window
    struct.pack_into("<Q", bbs, 192, 0x400000000000)   # entry
    struct.pack_into("<Q", bbs, 200, bbs_pa - 0x1000)  # table root（随便一个 PA）
    struct.pack_into("<Q", bbs, 208, 0x400000050000)   # stack top
    struct.pack_into("<QQ", bbs, 216, 0, 0)
    struct.pack_into("<IIQ", bbs, 232, 0, 7, dram_top)  # segs_cnt / flags / dram_top
    struct.pack_into("<Q", bbs, 248, gs_pa)             # GS_complex_base
    struct.pack_into("<Q", bbs, 256, 0)                 # pages_arr_base
    will = b"selftest: synthetic will (#PF in kernel_context)"
    bbs[352:352 + len(will)] = will

    # ── .bss 里的符号与槽位 ──
    bss = bytearray(secs[".bss"]["size"])
    slots_va = 0xFFFF800002000000      # 四段之外的内核 VA（故意选在 .bss 之外，逼着走页表）
    slot_bytes = bytearray(784 * 4)
    specs = [(0, 0, b""),
             (1, HALTED | GATED, b""),
             (2, HALTED | FILLED, b"selftest: winner will"),
             (3, HALTED, b"")]
    for i, flags, w in specs:
        base = i * 784
        slot_bytes[base + 264] = flags
        if w:
            slot_bytes[base + 265:base + 265 + len(w)] = w
        struct.pack_into("<Q", slot_bytes, base + 136, 0xFFFF800000D9404F if i == 2 else 0)
    # PT triage 的假对象：两个环，一个 running、一个 prepared。
    boxes_va = slots_va + 0xF00
    # 每核调度域数组的虚拟页 + task 独占页：紧挨槽位页（同 2 MiB 区 ⇒ 复用同一个 PD 项）
    array_va = slots_va + 0x1000
    task_va = array_va + cplx_pages * 0x1000
    for name, val in (("g_panic_slots", slots_va), ("g_panic_ncpu", FAKE_NCPU),
                      ("g_panic_owner", 3),
                      ("global_pt_blackboxes", boxes_va), ("g_pt_blackbox_count", 2),
                      ("g_pt_capable", 1), ("kspace_vm_table", slots_va + 0xFE0)):
        va = syms.get(name)
        if va is None:
            raise SystemExit("elf 里找不到符号 %s（需要带 .symtab 的 kernel.elf）" % name)
        off = va - secs[".bss"]["addr"]
        if name in ("g_panic_owner", "g_panic_ncpu", "g_pt_blackbox_count"):
            struct.pack_into("<I", bss, off, val)
        elif name == "g_pt_capable":
            bss[off] = val
        else:
            struct.pack_into("<Q", bss, off, val)
    # 每核 running 的宿主（收归跳 1）：.bss 里存的是**指针** g_each_cpu_sched_cmplx，
    # 值 = 数组基址；running[0] 在 array_va + offsetof(…, running)，由下面的数组页承载。
    cplx_ptr_va = syms.get("g_each_cpu_sched_cmplx")
    if cplx_ptr_va is None:
        raise SystemExit("elf 里找不到符号 g_each_cpu_sched_cmplx —— g_cpu_running[] "
                         "已随收归跳 1 溶解，这份 kernel.elf 太老（或没带 .symtab）")
    bss_lo, bss_hi = secs[".bss"]["addr"], secs[".bss"]["addr"] + secs[".bss"]["size"]
    if not (bss_lo <= cplx_ptr_va and cplx_ptr_va + 8 <= bss_hi):
        raise SystemExit("g_each_cpu_sched_cmplx 不在 .bss 里（0x%x）—— 布局变了？"
                         % cplx_ptr_va)
    struct.pack_into("<Q", bss, cplx_ptr_va - secs[".bss"]["addr"], array_va)

    # 页表：PDPT 住在 .bss 的 kspace_up_half 符号处；PD/PT 指向 ptbl 的两页。
    #   index = (va - KSPACE_BASE) >> 30 = 0
    #   PD 索引 = (va >> 21) & 0x1FF = 6 ，PT 索引 = (va >> 12) & 0x1FF = 0
    kuh_va = syms.get("kspace_up_half")
    if kuh_va is None:
        raise SystemExit("elf 里找不到符号 kspace_up_half")
    pdpt_off = kuh_va - secs[".bss"]["addr"]
    pdpt = bytearray(4096)
    pd_idx = (slots_va >> 30) if False else ((slots_va - 0xFFFF800000000000) >> 30)
    struct.pack_into("<Q", pdpt, pd_idx * 8, pd_pa | 1)
    bss[pdpt_off:pdpt_off + 4096] = pdpt
    pd = bytearray(4096)
    pt = bytearray(4096)
    pde_i = (slots_va >> 21) & 0x1FF
    pte_i = (slots_va >> 12) & 0x1FF
    struct.pack_into("<Q", pd, pde_i * 8, pt_pa | 1)
    struct.pack_into("<Q", pt, pte_i * 8, heap_pa | 1)
    # 每核调度域数组 + task 独占页的虚拟页 → array_pa 起的连续物理页
    for k in range(cplx_pages + 1):
        struct.pack_into("<Q", pt, (pte_i + 1 + k) * 8, (array_pa + k * 0x1000) | 1)

    # ── 拼 ELF core ──
    # 每个 PT_LOAD 各自带 p_offset（core dump 不要求段间 offset 连续或同 delta）。
    note_blob = struct.pack("<III", 8, 288, NOTE_TYPE) + OWNER + bytes(note_desc)
    phnum = 5
    ehdr_sz = 64
    note_off = ehdr_sz + phnum * 56
    data_off = align_up(note_off + len(note_blob), 0x1000)

    seg1 = (raw[secs[".text"]["off"]:][:secs[".text"]["size"]]
            + raw[secs[".data"]["off"]:][:secs[".data"]["size"]]
            + raw[secs[".rodata"]["off"]:][:secs[".rodata"]["size"]])
    bss_off = align_up(data_off + len(seg1), 0x1000)
    bbs_off = align_up(bss_off + len(bss), 0x1000)
    ptbl_off = align_up(bbs_off + len(bbs), 0x1000)
    slot_page = bytearray(0x1000)
    slot_page[:len(slot_bytes)] = slot_bytes

    # task 结构（独占一页；sizeof(task) 已到 1 KiB 量级，塞不进槽位页尾）：
    # public 字段 + priv_ctx.core_ctx.idtctx.iret。
    # 所有偏移来自 pm-dump --print-layout —— 与读取侧（pm-dump）同一份头；
    # 手写常量在 2026-12-08 剪 u_ctx_t 字段后全错位过一次，不再硬编码。
    task_page = bytearray(0x1000)
    task_name = b"kthread_ymir"
    task_name_off = task_size + 8                  # 紧跟 task 结构之后
    if task_name_off + len(task_name) > 0x800:
        raise SystemExit("task 结构太大，同页放不下线程名与栈窗")
    task_page[task_name_off:task_name_off + len(task_name)] = task_name
    struct.pack_into("<I", task_page, TASK["belonged_processor_id"], 0)  # belonged_processor_id
    struct.pack_into("<I", task_page, TASK["choose"], 0)                 # choose = priv
    struct.pack_into("<Q", task_page, TASK["priv_stack_base"], task_va)  # 1 页栈
    struct.pack_into("<I", task_page, TASK["priv_stack_pages"], 1)
    # name：指向本页内的堆字符串（人机共同锚点）
    struct.pack_into("<Q", task_page, TASK["name"], task_va + task_name_off)
    # iret 帧：rip / cs / rsp（rsp 落在本页 [0x800, 0x1000)，栈体检扫它上方 256 B）
    struct.pack_into("<Q", task_page, TASK["iret_rip"], 0xFFFF800000000000)  # rip
    struct.pack_into("<Q", task_page, TASK["iret_cs"], 0x08)                 # cs
    struct.pack_into("<Q", task_page, TASK["iret_rsp"], task_va + 0x800)     # rsp

    # pt_blackbox 两个（48 B each）：ring_interval(32) ctl(8) tail(4) verify(1) state(1)
    box_off = 0xF00
    # ring0：真包流，tail 指向垃圾之后（验证环形拼接）
    struct.pack_into("<QQQ", slot_page, box_off, (ring_pa >> 12), (ring_pa >> 12),
                     (RING_BYTES >> 12))
    struct.pack_into("<Q", slot_page, box_off + 32, (1 << 0) | (1 << 2) | (1 << 7) |
                     (1 << 9) | (1 << 10))
    struct.pack_into("<I", slot_page, box_off + 40, 0x100)   # tail_offset
    slot_page[box_off + 45] = 2  # running（state @ ring32 + ctl 8 + tail 4 + verify 1）
    box1 = box_off + 48
    struct.pack_into("<QQQ", slot_page, box1, (ring_pa >> 12), (ring_pa >> 12),
                     (RING_BYTES >> 12))
    struct.pack_into("<Q", slot_page, box1 + 32, 0)
    slot_page[box1 + 45] = 1  # prepared

    # kspace_vm_table：一个 RBTree 节点 + 一个区间名（验证名字锚点管线）。
    # Node{parent,left,right,is_red,data}：data @32；kernel_vm_desc @data：
    # palloc@+0 / full@+1 / vm_interval@+8（vpn,ppn,npages,access）/ name@+40
    vm_node_off = 0xF80
    vm_name = b"pcie0_ecam"
    vm_name_off = 0xFD0
    slot_page[vm_name_off:vm_name_off + len(vm_name)] = vm_name
    vm_data = vm_node_off + 32
    slot_page[vm_data + 0] = 1          # is_pinterval_alloced
    slot_page[vm_data + 1] = 1          # committed_full
    struct.pack_into("<Q", slot_page, vm_data + 8, slots_va >> 12)
    struct.pack_into("<Q", slot_page, vm_data + 16, (heap_pa + 0x1000) >> 12)
    struct.pack_into("<Q", slot_page, vm_data + 24, 1)
    struct.pack_into("<Q", slot_page, vm_data + 40,
                     slots_va + vm_name_off)
    # 假 table 对象：只需 root 字段（对象起始 +8）；root = 节点 VA
    struct.pack_into("<Q", slot_page, 0xFE8, slots_va + vm_node_off)
    if os.environ.get("PM_SELFTEST_DEBUG"):
        print("[debug] slot_bytes[1568+264]=%d page[1568+264]=%d len=%d"
              % (slot_bytes[1568 + 264], slot_page[1568 + 264], len(slot_bytes)))
    gs_page = bytearray(GS_COMPLEX_BYTES)
    struct.pack_into("<Q", gs_page, 21416, slots_va + 0xE00)  # gs_complex_t::stacks_ptr
    # PT 包流（编码按 libipt 的 pt_opcodes.h：PSB=02 82×8 —— 注意是 82 不是 83，
    # 02 83 是 ext-stop；MTC=59+1、TSC=19+7、TIP=(ipc<<5)|0x0d + 8B、
    # TIP.PGD=(ipc<<5)|0x01 + 8B、PSBEND=02 23）
    psb = b"\x02\x82" * 8
    mtc = bytes([0x59, 0x09])
    tsc = bytes([0x19]) + struct.pack("<Q", 0x11223344556677)[:7]
    tip = bytes([0xC0 | 0x0D]) + struct.pack("<Q", 0xFFFF800000005F64)
    tip_pgd = bytes([0xC0 | 0x01]) + struct.pack("<Q", 0xFFFF80000000666D)
    psbend = b"\x02\x23"
    ring = b"\xff" * 0x100 + psb + mtc + tsc + tip + tip_pgd + psbend \
        + psb + mtc + tsc + tip + psbend
    ring = ring.ljust(RING_BYTES, b"\x00")
    ptbl = bytes(pd) + bytes(pt) + bytes(slot_page) + bytes(gs_page) + ring
    # 数组页 + task 页物理上接在 ptbl 尾部 ⇒ PA 与上面算的 array_pa / task_pa 对齐
    if len(ptbl) != array_pa - pd_pa:
        raise SystemExit("数组页 PA 漂移：ptbl=%#x array_pa=%#x"
                         % (len(ptbl), array_pa - pd_pa))
    array_bytes = bytearray(cplx_pages * 0x1000)
    struct.pack_into("<Q", array_bytes, off_running, task_va)   # pid 0 的 running
    ptbl += bytes(array_bytes) + bytes(task_page)
    if pd_pa + len(ptbl) != dram_top:
        raise SystemExit("dram_top 与实际页数不符：%#x != %#x"
                         % (dram_top, pd_pa + len(ptbl)))
    total_bytes = len(seg1) + len(bss) + len(bbs) + len(ptbl)
    struct.pack_into("<Q", note_desc, 24, total_bytes)
    note_blob = struct.pack("<III", 8, 288, NOTE_TYPE) + OWNER + bytes(note_desc)

    def ph(p_type, p_off, p_vaddr, p_filesz, p_flags=0):
        return struct.pack("<IIQQQQQQ", p_type, p_flags, p_off, p_vaddr, p_vaddr,
                           p_filesz, p_filesz, 0)

    phdrs = b"".join([
        ph(PT_NOTE, note_off, 0, len(note_blob), 4),
        ph(PT_LOAD, data_off, text_pa, len(seg1)),
        ph(PT_LOAD, bss_off, bss_pa, len(bss)),
        ph(PT_LOAD, bbs_off, bbs_pa, len(bbs)),
        ph(PT_LOAD, ptbl_off, pd_pa, len(ptbl)),
    ])

    ehdr = bytearray(64)
    ehdr[0:4] = b"\x7fELF"
    ehdr[4], ehdr[5], ehdr[6] = 2, 1, 1
    struct.pack_into("<HHI", ehdr, 16, ET_CORE, EM_X86_64, 1)
    struct.pack_into("<QQQ", ehdr, 24, 0, ehdr_sz, 0)
    struct.pack_into("<HHHHHH", ehdr, 52, 64, 56, phnum, 0, 0, 0)

    tmp = tempfile.mkdtemp(prefix="pm-selftest-")
    dump = os.path.join(tmp, "synth.vmcore")
    with open(dump, "wb") as fp:
        fp.write(bytes(ehdr) + phdrs + note_blob)
        fp.write(b"\x00" * (data_off - fp.tell()))
        fp.write(seg1)
        fp.write(b"\x00" * (bss_off - fp.tell()))
        fp.write(bytes(bss))
        fp.write(b"\x00" * (bbs_off - fp.tell()))
        fp.write(bytes(bbs))
        fp.write(b"\x00" * (ptbl_off - fp.tell()))
        fp.write(ptbl)

    facts_path = os.path.join(tmp, "facts.json")
    subprocess.run([pm_dump, dump, "--elf", elf_path, "--json", facts_path,
                    "--quiet"], check=True)
    facts = json.load(open(facts_path))

    fails = []

    def want(cond, what):
        if not cond:
            fails.append(what)

    want(all(c["grade"] != "fail" for c in facts["checks"]),
         "有 fail 检查：%s" % [c["id"] for c in facts["checks"] if c["grade"] == "fail"])
    want(facts["identity"]["verdict"] == "same_file",
         "身份判读应为 same_file，实际 %s" % facts["identity"]["verdict"])
    want(facts["bbs"]["found"], "bbs 未找到")
    want(facts["bbs"]["will"] == will.decode(), "bbs 遗言不符")
    want(facts["bbs"]["whistle_x2apic_id"] == 2, "吹哨核不符")
    want(facts["panic"]["available"], "槽位不可读：%s" % facts["panic"].get("why"))
    want(facts["panic"]["ncpu"] == FAKE_NCPU, "ncpu 不符")
    want(facts["panic"]["owner_raw"] == 3, "owner 不符")
    slots = {s["index"]: s["flags"] for s in facts["panic"]["slots"]}
    want(slots.get(2) == HALTED | FILLED, "槽 2 应为 HALTED|FILLED")
    want(slots.get(1) == HALTED | GATED, "槽 1 应为 HALTED|GATED")
    want(slots.get(3) == HALTED, "槽 3 应为 HALTED-only")

    sd = os.path.join(tmp, "stages")
    stage0 = os.path.join(sd, "stage0.json")
    subprocess.run([sys.executable, os.path.join(self_dir, "stage_0.py"), facts_path,
                    "--out", stage0], check=True, stdout=subprocess.DEVNULL)
    s0 = json.load(open(stage0))
    want(s0["status"] == "ok", "stage0 status 应为 ok，实际 %s" % s0["status"])
    want(s0["gates"]["B"] == "run", "gate B 应放行")

    stage2 = os.path.join(sd, "stage2.json")
    subprocess.run([sys.executable, os.path.join(self_dir, "stage_2.py"), facts_path,
                    "--out", stage2], check=True, stdout=subprocess.DEVNULL)
    s2 = json.load(open(stage2))
    want(s2["status"] == "ok", "stage2 status 应为 ok，实际 %s" % s2["status"])
    want(s2["counts"]["filled"] == 1, "FILLED 计数应为 1")
    want(s2["counts"]["gated"] == 1, "GATED 计数应为 1")
    want(s2["counts"]["halted_only"] == 1, "败犬计数应为 1")
    want(s2["who"]["owner_pid"] == 2, "赢家 pid 应为 2")

    stage1 = os.path.join(sd, "stage1.json")
    subprocess.run([sys.executable, os.path.join(self_dir, "stage_1.py"),
                    "--facts", facts_path, "--stage0", stage0,
                    "--elf", elf_path, "--out-dir", tmp],
                   check=True, stdout=subprocess.DEVNULL)
    s1 = json.load(open(stage1))
    want(s1["status"] in ("ok", "partial"), "stage1 不应失败：%s" % s1.get("status"))
    want(s1.get("core") and os.path.getsize(s1["core"]) > 0, "stage1 应产出非空 core")

    stage3 = os.path.join(sd, "stage3.json")
    subprocess.run([sys.executable, os.path.join(self_dir, "stage_3.py"), facts_path,
                    "--out", stage3], check=True, stdout=subprocess.DEVNULL)
    s3 = json.load(open(stage3))
    want(s3["status"] == "ok", "stage3 status 应为 ok，实际 %s" % s3["status"])
    want(s3["phase"] == "AP_BRINGUP", "阶段判据应为 AP_BRINGUP，实际 %s" % s3["phase"])
    c0 = next((c for c in s3["cores"] if c["pid"] == 0), None)
    want(c0 and c0.get("has_task"), "pid 0 应登记在跑任务")
    want(c0 and c0.get("name_read") and c0.get("name") == "kthread_ymir",
         "pid 0 的线程名应读出 kthread_ymir，实际 %r" % (c0 or {}).get("name"))
    want(c0 and c0.get("rsp_in_stack"), "pid 0 的 rsp 应落在登记栈内")

    facts = json.load(open(facts_path))
    vm = facts.get("vm_intervals") or {}
    want(vm.get("available"), "vm_intervals 应可读：%s" % (vm.get("why") or ""))
    vi = (vm.get("intervals") or [{}])[0]
    want(vi.get("name_read") and vi.get("name") == "pcie0_ecam",
         "VM 区间名应读出 pcie0_ecam，实际 %r" % vi.get("name"))

    stage4 = os.path.join(sd, "stage4.json")
    subprocess.run([sys.executable, os.path.join(self_dir, "stage_4.py"), facts_path,
                    "--out", stage4], check=True, stdout=subprocess.DEVNULL)
    s4 = json.load(open(stage4))
    want(s4["status"] == "ok", "stage4 status 应为 ok，实际 %s" % s4["status"])
    want(s4["triage"]["enabled_boxes"] == 1, "应恰好 1 个环使能")
    want(s4["triage"]["count"] == 2, "应看到 2 个环")
    fd = s4.get("full_decode") or {}
    want(fd.get("status") in ("ok", "unavailable"),
         "全解状态应是 ok/unavailable，实际 %s" % fd.get("status"))
    if fd.get("status") == "ok":
        want(sum(r.get("packets", 0) for r in fd.get("rings", [])) > 0,
             "全解应至少解出一个包")
    else:
        # 没接 libipt 时只能 unavailable，不能假装解过
        want("libipt" in (fd.get("reason") or "") or "pm-pt" in (fd.get("reason") or ""),
             "全解 unavailable 要写清是 libipt/pm-pt 的原因：%s" % fd.get("reason"))

    if fails:
        print("SELFTEST FAILED（产物在 %s）" % tmp)
        for f in fails:
            print("  - " + f)
        return 1
    print("SELFTEST OK（合成转储 %d B，%s）" % (os.path.getsize(dump),
                                               "产物保留在 " + tmp if args.keep else "已清理"))
    if not args.keep:
        shutil.rmtree(tmp, ignore_errors=True)
    else:
        print("  dump=%s" % dump)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
