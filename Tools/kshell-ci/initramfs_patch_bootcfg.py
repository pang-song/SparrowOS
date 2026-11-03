#!/usr/bin/env python3
# ════════════════════════════════════════════════════════════════
# initramfs_patch_bootcfg.py —— 后补 initramfs.img 里的 /boot.cfg（只改副本）
#
# 为什么后补而不改源配置：
#   人类路径（VMtest.sh / installandtestonthismechain.sh）吃的就是
#   kernel/initramfs.img；CI 需要 kshell.frontend=3 又不能污染它。
#   故 CI 路径：cp 一份改名 → 只对副本做 /boot.cfg 后补 → 专用启动脚本。
#
# /boot.cfg 是纯文本键值（语法见 Docs/text_config_syntax_draft.md）：
#   · 本工具只做"读文本 → 改一条 → 按 key 字节序重排 → 写文本"，
#     **不维护任何键表**（旧版的 KEY_IDS 第三份契约就是这样漂移的）；
#   · 键名拼错时运行期会在启动横幅报 unknown，这里只对明显非法字符报错；
#   · 文本长度会变，仍要按 builder 的布局重排整张 img（file_size/偏移全变）。
#
# 用法:
#   initramfs_patch_bootcfg.py <src.img> <dst.img> --set kshell.frontend=3
#   initramfs_patch_bootcfg.py <img> --dump        # 打印文件列表 + /boot.cfg
#
# 格式常量必须与 kernel/src/include/initramfs/fs_format.h 一致。
# ════════════════════════════════════════════════════════════════
import argparse
import struct
import sys

INITRAMFS_MAGIC = 0x34A6346ADB9E0FE2
HDR_FMT = "<8Q"   # magic,version,flags,count,meta_off,meta_sz,data_off,data_sz
ENT_FMT = "<3Q"   # file_size,path_off,data_off
HDR_SZ = struct.calcsize(HDR_FMT)   # 64
ENT_SZ = struct.calcsize(ENT_FMT)   # 24

MAX_KEY = 64
MAX_VAL = 256
KEY_CHARS = set(
    "abcdefghijklmnopqrstuvwxyz"
    "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
    "0123456789._-"
)


def pad8(x):
    return (x + 7) & ~7


def parse_img(img):
    magic, ver, flags, count, meta_off, meta_sz, data_off, data_sz = \
        struct.unpack_from(HDR_FMT, img, 0)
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


def build_img(meta, files):
    ver, flags = meta
    n = len(files)
    path_offs, cur = [], n * ENT_SZ
    for i in range(n):
        path_offs.append(cur)
        cur += len(files[i][0].encode()) + 1
    meta_sz = cur
    data_off = HDR_SZ + pad8(meta_sz)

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


def parse_cfg(blob):
    """打包形态 / 源形态都认：# 注释、行内注释、两侧空白。"""
    try:
        text = blob.decode("ascii")
    except UnicodeDecodeError:
        raise SystemExit("/boot.cfg is not ASCII (run builder to re-canonicalize)")
    entries = []
    for lineno, raw in enumerate(text.split("\n"), 1):
        line = raw.strip(" \t\r")
        if not line or line.startswith("#"):
            continue
        if "=" not in line:
            raise SystemExit("/boot.cfg line %d: no '='" % lineno)
        k, v = line.split("=", 1)
        k = k.strip(" \t")
        v = v.split("#", 1)[0].strip(" \t")
        if not k or len(k) > MAX_KEY or any(c not in KEY_CHARS for c in k):
            raise SystemExit("/boot.cfg line %d: bad key %r" % (lineno, k))
        if len(v) > MAX_VAL:
            raise SystemExit("/boot.cfg line %d: value too long (%d)" % (lineno, len(v)))
        entries.append((k, v))
    seen = set()
    for k, _ in entries:
        if k in seen:
            raise SystemExit("/boot.cfg: duplicate key %r" % k)
        seen.add(k)
    return entries


def emit_cfg(entries):
    # 排序口径 = 运行期 text_cfg_key_cmp：key 字节序、前缀短的在前。
    ordered = sorted(entries, key=lambda kv: kv[0].encode("ascii"))
    return "".join("%s=%s\n" % (k, v) for k, v in ordered).encode("ascii")


def set_cfg(entries, sets):
    cur = dict(entries)
    for k, v in sets.items():
        if k not in cur:
            print("[warn] key '%s' not present in /boot.cfg; appending "
                  "(runtime will report it as unknown if misspelled)" % k)
        cur[k] = v
    return list(cur.items())


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("src")
    ap.add_argument("dst", nargs="?")
    ap.add_argument("--set", action="append", default=[], metavar="key=value",
                    help="键名=值（不做键表校验；拼错由运行期 unknown 计数暴露）")
    ap.add_argument("--dump", action="store_true")
    args = ap.parse_args()

    img = open(args.src, "rb").read()
    meta, files = parse_img(img)

    if args.dump:
        print("[initramfs] %d files" % len(files))
        for p, c in files:
            print("  %-24s %d bytes" % (p, len(c)))
            if p == "/boot.cfg":
                for k, v in parse_cfg(c):
                    print("        %-52s = %s" % (k, v))
        return

    if not args.dst:
        raise SystemExit("dst required unless --dump")

    sets = {}
    for s in args.set:
        k, _, v = s.partition("=")
        k = k.strip()
        if not k or any(c not in KEY_CHARS for c in k):
            raise SystemExit("bad key %r (allowed: A-Za-z0-9._-)" % k)
        if len(v) > MAX_VAL:
            raise SystemExit("value too long for %r" % k)
        sets[k] = v.strip()

    patched = False
    for f in files:
        if f[0] == "/boot.cfg":
            f[1] = bytearray(emit_cfg(set_cfg(parse_cfg(f[1]), sets)))
            patched = True
    if not patched:
        raise SystemExit("/boot.cfg not found in src img (nothing to patch)")

    out = build_img(meta, files)
    with open(args.dst, "wb") as fp:
        fp.write(out)
    print("[initramfs] patched %s -> %s (%d files, %d bytes); set: %s"
          % (args.src, args.dst, len(files), len(out),
             ", ".join("%s=%s" % (k, v) for k, v in sets.items())))


if __name__ == "__main__":
    main()
