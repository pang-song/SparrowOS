#!/usr/bin/env python3
"""vm_qemu_args.py — 读取 vm_resources/machine.cfg，生成 QEMU 机器参数。

为什么单独抽一个工具：
  · 仓库里启动 QEMU 的脚本有 bash / python 多种类型，机器描述只应有一份；
  · machine.cfg 是纯文本 key=value（语法见 Docs/text_config_syntax_draft.md），
    本工具是唯一解析/展开入口，脚本不再各自拼 -machine/-device/nvme/drive 参数。

用法：
  vm_qemu_args.py --cfg PATH [--accel tcg|kvm] [选项]

常用选项：
  --accel tcg|kvm     选择 cpu.tcg / cpu.kvm；kvm 额外输出 -enable-kvm
  --set KEY=VALUE     覆盖任意配置键（可重复；用于脚本级差异，如 nic.netdev）
  --a-file PATH       覆盖 disk.a.file（实际传给 QEMU 的盘路径；支持绝对/相对）
  --b-file PATH       覆盖 disk.b.file 并强制启用 B 盘
  --no-b / --no-c     强制不挂 B / C 盘
  --no-nic / --no-audio  去掉对应外设
  --no-disks          只输出平台参数（不含 A/B/C 盘）
  --get KEY           只打印某键展开后的值（相对 machine.cfg 目录的路径转绝对）
  --debugcon DEV      追加 -debugcon DEV（isa-debugcon / 0xE9 的 chardev 规格，
                      如 file:/path/fifo；不给则不加该设备）
  --nul               以 NUL 分隔参数（供 mapfile -d '' 使用）；默认每行一个参数
  -h, --help

输出顺序稳定：平台 → CPU/内存 → 外设 → A → B → C。
退出码：0 正常；2 参数/配置/缺文件；3 配置语法错误。
"""

import os
import sys


def parse_cfg(path):
    cfg = {}
    with open(path, "r", encoding="utf-8") as f:
        for lineno, raw in enumerate(f, 1):
            line = raw.strip()
            if not line or line.startswith("#"):
                continue
            if "#" in line:
                line = line.split("#", 1)[0].strip()
            if "=" not in line:
                raise ValueError(f"{path}:{lineno}: missing '='")
            k, v = line.split("=", 1)
            k = k.strip()
            v = v.strip()
            if not k:
                raise ValueError(f"{path}:{lineno}: empty key")
            if k in cfg:
                raise ValueError(f"{path}:{lineno}: duplicate key '{k}'")
            cfg[k] = v
    return cfg


def resolve_path(cfg_dir, p):
    if not p:
        return p
    if os.path.isabs(p):
        return p
    return os.path.normpath(os.path.join(cfg_dir, p))


def get_bool(cfg, key, default=False):
    v = cfg.get(key)
    if v is None or v == "":
        return default
    if v == "1":
        return True
    if v == "0":
        return False
    raise ValueError(f"key '{key}' must be 0 or 1, got '{v}'")


def build_args(cfg, cfg_dir, accel, a_file, b_file, no_b, no_c, no_nic, no_audio, no_disks,
               debugcon=None):
    if accel not in ("tcg", "kvm"):
        raise ValueError(f"--accel must be tcg or kvm, got '{accel}'")

    out = []

    def append(*tokens):
        out.extend(tokens)

    def need(key):
        v = cfg.get(key, "")
        if v == "":
            raise ValueError(f"missing required key '{key}'")
        return v

    # ── 平台 ──────────────────────────────────────────────────
    append("-no-reboot")
    fw = resolve_path(cfg_dir, need("firmware"))
    if not os.path.isfile(fw):
        raise ValueError(f"firmware not found: {fw}")
    append("-bios", fw)
    append("-smp", need("smp"))
    append("-machine", need("machine"))
    iommu = cfg.get("iommu", "")
    if iommu:
        append("-device", iommu)

    # ── CPU / 内存 / 加速 ─────────────────────────────────────
    cpu_key = "cpu.tcg" if accel == "tcg" else "cpu.kvm"
    append("-cpu", need(cpu_key))
    if accel == "kvm":
        append("-enable-kvm")
    append("-m", need("memory_mb"))

    # ── 通用外设 ─────────────────────────────────-------------─
    if not no_disks:
        nic_dev = cfg.get("nic.device", "")
        if not no_nic and nic_dev:
            nic_bus = cfg.get("nic.bus", "")
            spec = nic_dev if not nic_bus else f"{nic_dev},bus={nic_bus}"
            nic_mac = cfg.get("nic.mac", "")
            if nic_mac:
                spec = f"{spec},mac={nic_mac}"
            append("-device", f"{spec},netdev=net0")
            append("-netdev", need("nic.netdev"))
        audio = cfg.get("audio", "")
        if not no_audio and audio:
            append("-device", f"{audio},bus=pcie.0")

        # ── A 盘（必有）────────────────────────────────────────
        a_path = a_file if a_file is not None else resolve_path(cfg_dir, need("disk.a.file"))
        a_lbs = cfg.get("disk.a.lbs", "4096")
        a_pbs = cfg.get("disk.a.pbs", a_lbs)
        a_serial = cfg.get("disk.a.serial", "beefdead")
        append("-drive", f"file={a_path},format=qcow2,if=none,id=disk_a")
        append("-device",
               f"nvme,serial={a_serial},drive=disk_a,"
               f"logical_block_size={a_lbs},physical_block_size={a_pbs}")

        # ── B 盘（可选）────────────────────────────────────────
        b_enabled = get_bool(cfg, "disk.b.enabled") or (b_file is not None)
        if b_enabled and not no_b:
            b_path = b_file if b_file is not None else resolve_path(cfg_dir, need("disk.b.file"))
            b_lbs = cfg.get("disk.b.lbs", "4096")
            b_pbs = cfg.get("disk.b.pbs", b_lbs)
            b_serial = cfg.get("disk.b.serial", "0xdead0002")
            append("-drive", f"file={b_path},format=qcow2,if=none,id=disk_b")
            append("-device",
                   f"nvme,serial={b_serial},drive=disk_b,"
                   f"logical_block_size={b_lbs},physical_block_size={b_pbs}")

        # ── C 盘（可选 vfio 直通 NVMe）────────────────────────
        if get_bool(cfg, "disk.c.enabled") and not no_c:
            c_dev = cfg.get("disk.c.device", "vfio-pci")
            c_host = need("disk.c.host")
            append("-device", f"{c_dev},host={c_host}")

        # ── isa-debugcon（0xE9 字节流）：仅调用方显式给 --debugcon 才挂 ──
        #    不给 = 无该设备 = guest 的 outb(0xE9) 被硬件静默丢弃（同真机）。
        if debugcon:
            append("-debugcon", debugcon)

    return out


def main(argv):
    cfg_path = None
    accel = "tcg"
    overrides = []
    a_file = None
    b_file = None
    debugcon = None
    no_b = no_c = no_nic = no_audio = no_disks = False
    get_key = None
    use_nul = False

    i = 0
    while i < len(argv):
        a = argv[i]
        if a in ("-h", "--help"):
            print(__doc__)
            return 0
        elif a == "--cfg":
            i += 1; cfg_path = argv[i]
        elif a == "--accel":
            i += 1; accel = argv[i]
        elif a == "--set":
            i += 1; overrides.append(argv[i])
        elif a == "--a-file":
            i += 1; a_file = argv[i]
        elif a == "--b-file":
            i += 1; b_file = argv[i]
        elif a == "--debugcon":
            i += 1; debugcon = argv[i]
        elif a == "--no-b":
            no_b = True
        elif a == "--no-c":
            no_c = True
        elif a == "--no-nic":
            no_nic = True
        elif a == "--no-audio":
            no_audio = True
        elif a == "--no-disks":
            no_disks = True
        elif a == "--get":
            i += 1; get_key = argv[i]
        elif a == "--nul":
            use_nul = True
        else:
            print(f"unknown argument: {a}", file=sys.stderr)
            return 2
        i += 1

    if not cfg_path:
        print("--cfg is required", file=sys.stderr)
        return 2
    cfg_path = os.path.abspath(cfg_path)
    if not os.path.isfile(cfg_path):
        print(f"config not found: {cfg_path}", file=sys.stderr)
        return 2
    cfg_dir = os.path.dirname(cfg_path)

    try:
        cfg = parse_cfg(cfg_path)
        for ov in overrides:
            if "=" not in ov:
                raise ValueError(f"--set expects KEY=VALUE, got '{ov}'")
            k, v = ov.split("=", 1)
            cfg[k.strip()] = v.strip()

        if get_key is not None:
            if get_key not in cfg:
                print(f"key not found: {get_key}", file=sys.stderr)
                return 2
            val = cfg[get_key]
            if get_key in ("firmware", "disk.a.file", "disk.b.file"):
                val = resolve_path(cfg_dir, val)
            print(val)
            return 0

        args = build_args(cfg, cfg_dir, accel, a_file, b_file,
                          no_b, no_c, no_nic, no_audio, no_disks,
                          debugcon=debugcon)
    except ValueError as e:
        print(f"vm_qemu_args: {e}", file=sys.stderr)
        return 3

    if use_nul:
        sys.stdout.write("\0".join(args))
        if args:
            sys.stdout.write("\0")
    else:
        for a in args:
            print(a)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
