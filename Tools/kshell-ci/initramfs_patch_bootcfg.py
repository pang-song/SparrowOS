#!/usr/bin/env python3
# ════════════════════════════════════════════════════════════════
# initramfs_patch_bootcfg.py —— 后补 initramfs.img 里的 /boot.cfg（只改副本）
#
# 为什么后补而不改源配置：
#   人类路径（VMtest.sh / installandtestonthismechain.sh）吃的就是
#   kernel/initramfs.img；CI 需要 kshell.frontend=3 又不能污染它。
#   故 CI 路径：cp 一份改名 → 只对副本做 /boot.cfg 后补 → 专用启动脚本。
#
# 为什么"重新序列化整张 img"而非原地改字节：
#   /boot.cfg 加一个 key 会变长（file_size/偏移全变）。本工具解析全 img
#   （header + metadata + data）→ 改 /boot.cfg → 按 builder 的布局重排再写出。
#
# 用法:
#   initramfs_patch_bootcfg.py <src.img> <dst.img> --set kshell.frontend=3
#   initramfs_patch_bootcfg.py <img> --dump        # 打印文件列表 + /boot.cfg 记录
#
# 格式常量必须与 kernel/src/include/initramfs/fs_format.h 及
# kernel/src/include/boot/boot_cfg.h 一致。
# ════════════════════════════════════════════════════════════════
import argparse
import struct
import sys

INITRAMFS_MAGIC = 0x34A6346ADB9E0FE2
BOOT_CFG_BLOB_MAGIC = 0x67664342          # 'B''C''f''g' (LE)
HDR_FMT = "<8Q"                            # magic,version,flags,count,meta_off,meta_sz,data_off,data_sz
ENT_FMT = "<3Q"                            # file_size,path_off,data_off
REC_FMT = "<HHIQ"                          # key,reserved,pad,value  (=16B)
HDR_SZ = struct.calcsize(HDR_FMT)          # 64
ENT_SZ = struct.calcsize(ENT_FMT)          # 24
REC_SZ = struct.calcsize(REC_FMT)          # 16

# 与 boot/boot_cfg.h 的 BOOT_CFG_KEY_TABLE 对齐（后补键名 → id）
KEY_IDS = {
    "log.uart": 1, "log.gop": 2, "ymir.mode": 3, "kshell.frontend": 5,
    "init.leave_with_log": 6,
    "init.leave_with_log.target_partition_uuid": 7,
    "init.log.gop": 8,
    "init.leave_with_log.dump_full_ram": 9,
    "panic.mvp": 10,
    "panic.dump.target_volume_uuid": 12,
    "init.leave_with_log.e1000e_probe": 14,
    "init.leave_with_log.e1000e_tx_hello": 15,
}
# 与 boot/boot_cfg.h 的 BOOT_CFG_RECORD_* 对齐
REC_U64 = 0
REC_STR = 1
STRING_KEYS = {7, 12}


def pad8(x):
    return (x + 7) & ~7


def parse(img):
    magic, ver, flags, count, meta_off, meta_sz, data_off, data_sz = struct.unpack_from(HDR_FMT, img, 0)
    if magic != INITRAMFS_MAGIC:
        raise SystemExit("bad initramfs magic: 0x%x" % magic)
    files = []
    for i in range(count):
        fsize, poff, doff = struct.unpack_from(ENT_FMT, img, meta_off + i * ENT_SZ)
        pstart = meta_off + poff
        pend = img.index(b"\0", pstart)
        path = img[pstart:pend].decode()
        content = img[data_off + doff: data_off + doff + fsize]
        files.append([path, bytearray(content)])
    return (ver, flags), files


def build(meta, files):
    ver, flags = meta
    n = len(files)
    # metadata: entries + path strings
    path_offs, cur = [], n * ENT_SZ
    for _, _c in files:
        pass
    for i in range(n):
        path_offs.append(cur)
        cur += len(files[i][0].encode()) + 1
    meta_sz = cur
    data_off = HDR_SZ + pad8(meta_sz)
    # data: concat contents
    data_offs, dcur = [], 0
    for i in range(n):
        data_offs.append(dcur)
        dcur += len(files[i][1])
    data_sz = dcur

    out = bytearray()
    out += struct.pack(HDR_FMT, INITRAMFS_MAGIC, ver, flags, n,
                       HDR_SZ, meta_sz, data_off, data_sz)
    for i in range(n):
        out += struct.pack(ENT_FMT, len(files[i][1]), path_offs[i], data_offs[i])
    for i in range(n):
        out += files[i][0].encode() + b"\0"
    out += b"\0" * (pad8(meta_sz) - meta_sz)
    for i in range(n):
        out += bytes(files[i][1])
    return out


def dump_bootcfg(blob):
    """返回 [(key, type, value_or_text)]；STR 记录读出 NUL 结尾文本。"""
    bmagic, bcount = struct.unpack_from("<II", blob, 0)
    if bmagic != BOOT_CFG_BLOB_MAGIC:
        raise SystemExit("bad /boot.cfg magic: 0x%x" % bmagic)
    recs = []
    for i in range(bcount):
        k, typ, _pad, v = struct.unpack_from(REC_FMT, blob, 8 + i * REC_SZ)
        if typ == REC_STR:
            if v >= len(blob):
                raise SystemExit("boot.cfg STR offset out of range: %d" % v)
            end = blob.index(b"\0", v)
            recs.append((k, typ, blob[v:end].decode("utf-8")))
        elif typ == REC_U64:
            recs.append((k, typ, v))
        else:
            raise SystemExit("boot.cfg unknown record type %d (key %d)" % (typ, k))
    return recs


def set_bootcfg(blob, sets):
    """只覆盖 U64 键；STR 记录原样保留（重新计算 pool 偏移）。"""
    recs = dump_bootcfg(blob)
    kept = [(k, typ, val) for (k, typ, val) in recs
            if not (typ == REC_U64 and k in sets)]
    for k, v in sets.items():
        kept.append((k, REC_U64, v))

    pool_off = 8 + len(kept) * REC_SZ
    pool = bytearray()
    rec_bytes = bytearray()
    for (k, typ, val) in kept:
        if typ == REC_STR:
            rec_bytes += struct.pack(REC_FMT, k, REC_STR, 0, pool_off + len(pool))
            pool += val.encode("utf-8") + b"\0"
        else:
            rec_bytes += struct.pack(REC_FMT, k, REC_U64, 0, val)
    return bytearray(struct.pack("<II", BOOT_CFG_BLOB_MAGIC, len(kept))
                     + rec_bytes + pool)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("src")
    ap.add_argument("dst", nargs="?")
    ap.add_argument("--set", action="append", default=[], metavar="key=value",
                    help="键名=值（键名见表；可多次）")
    ap.add_argument("--dump", action="store_true")
    args = ap.parse_args()

    img = open(args.src, "rb").read()
    meta, files = parse(img)

    if args.dump:
        print("[initramfs] %d files" % len(files))
        for p, c in files:
            print("  %-24s %d bytes" % (p, len(c)))
            if p == "/boot.cfg":
                for k, typ, v in dump_bootcfg(c):
                    if typ == REC_STR:
                        print("        key=%d str=%s" % (k, v))
                    else:
                        print("        key=%d value=%d" % (k, v))
        return

    if not args.dst:
        raise SystemExit("dst required unless --dump")

    sets = {}
    for s in args.set:
        k, _, v = s.partition("=")
        if k not in KEY_IDS:
            raise SystemExit("unknown key '%s' (valid: %s)" % (k, ", ".join(KEY_IDS)))
        kid = KEY_IDS[k]
        if kid in STRING_KEYS:
            raise SystemExit("'%s' is a string key; --set 只支持整数键" % k)
        sets[kid] = int(v, 0)

    patched = False
    for f in files:
        if f[0] == "/boot.cfg":
            f[1] = set_bootcfg(f[1], sets)
            patched = True
    if not patched:
        raise SystemExit("/boot.cfg not found in src img (nothing to patch)")

    out = build(meta, files)
    with open(args.dst, "wb") as fp:
        fp.write(out)
    print("[initramfs] patched %s -> %s (%d files, %d bytes); set: %s"
          % (args.src, args.dst, len(files), len(out),
             ", ".join("%s=%d" % (k, v) for k, v in sets.items())))


if __name__ == "__main__":
    main()
