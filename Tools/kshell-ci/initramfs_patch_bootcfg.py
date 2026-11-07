#!/usr/bin/env python3
# ════════════════════════════════════════════════════════════════
# initramfs_patch_bootcfg.py —— 后补 initramfs.img 里的 /boot.cfg.blob（只改副本）
#
# 为什么后补而不改源配置：
#   人类路径（VMtest.sh / installandtestonthismechain.sh）吃的就是
#   kernel/initramfs.img；CI 需要 kshell.frontend=3 又不能污染它。
#   故 CI 路径：cp 一份改名 → 只对副本做 /boot.cfg.blob 后补 → 专用启动脚本。
#
# /boot.cfg.blob 是 boot_cfg_blob v1（布局契约见
# src/include/abi/boot_cfg_blob.h）：
#   [64B header][u32 key_offsets[key_count]][canonical text: key=value\n]
#   两个 FNV-1a 64 校验：偏移表一个、整文件一个（两个 checksum 字段按 0 代入）。
#
# 本工具不维护任何键表：只做
#   「读 blob → 校验 → 改一条 key=value → 按 key 字节序重排 → 重新打包」。
#   键名拼错时运行期会在启动横幅报 unknown，这里只对明显非法字符报错。
#
# 为什么在 Python 里也实现一遍打包：
#   CI 只拿到构建产物 initramfs.img，没有 var/boot.cfg 源文件；后补必须能
#   离线改镜像副本。编码逻辑与 C++ 构建器同源（同一份 abi/boot_cfg_blob.h），
#   写回前用本文件的 decode 自检，任何不一致立即失败，不产出坏 blob。
#
# 用法:
#   initramfs_patch_bootcfg.py <src.img> <dst.img> --set kshell.frontend=3
#   initramfs_patch_bootcfg.py <img> --dump        # 打印文件列表 + blob 键值
#
# 格式常量必须与以下两处一致：
#   · kernel/src/include/initramfs/fs_format.h  （initramfs 容器）
#   · kernel/src/include/abi/boot_cfg_blob.h    （/boot.cfg.blob）
# ════════════════════════════════════════════════════════════════
import argparse
import struct
import sys

INITRAMFS_MAGIC = 0x34A6346ADB9E0FE2
HDR_FMT = "<8Q"   # magic,version,flags,count,meta_off,meta_sz,data_off,data_sz
ENT_FMT = "<3Q"   # file_size,path_off,data_off
HDR_SZ = struct.calcsize(HDR_FMT)   # 64
ENT_SZ = struct.calcsize(ENT_FMT)   # 24

# ── boot_cfg_blob v1（abi/boot_cfg_blob.h）──
BLOB_PATH = "/boot.cfg.blob"
BLOB_MAGIC = 0x31474643544F4F42   # b"BOOTCFG1" 按小端读出的 u64
BLOB_VERSION = 1
BLOB_HEADER_BYTES = 64
BLOB_HDR_FMT = "<QHHIQIIIIQQQ"
# magic,version,header_bytes,flags,file_bytes,key_count,
# key_off_table_off,key_off_table_bytes,text_off,
# key_off_table_checksum,file_checksum,reserved
BLOB_KEY_OFF_BYTES = 4
BLOB_CHECKSUM_OFFSET_BASIS = 0xCBF29CE484222325
BLOB_CHECKSUM_PRIME = 0x00000100000001B3
BLOB_CHECKSUM_OFF = 0x28           # key_off_table_checksum 起始
BLOB_CHECKSUM_END = 0x38           # reserved 起始（两字段共 16B，按 0 代入）

MAX_KEY = 64
MAX_VAL = 256
KEY_CHARS = set(
    "abcdefghijklmnopqrstuvwxyz"
    "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
    "0123456789._-"
)


def pad8(x):
    return (x + 7) & ~7


# ── initramfs 容器 ────────────────────────────────────────────────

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


# ── boot_cfg_blob v1 编解码 ──────────────────────────────────────

def fnv1a64(data):
    h = BLOB_CHECKSUM_OFFSET_BASIS
    for byte in data:
        h ^= byte
        h = (h * BLOB_CHECKSUM_PRIME) & 0xFFFFFFFFFFFFFFFF
    return h


def blob_file_checksum(blob):
    """整文件校验：两个 checksum 字段按 0 代入。"""
    return fnv1a64(bytes(blob[:BLOB_CHECKSUM_OFF]) +
                   b"\0" * (BLOB_CHECKSUM_END - BLOB_CHECKSUM_OFF) +
                   bytes(blob[BLOB_CHECKSUM_END:]))


def blob_table_checksum(blob, table_off, table_bytes):
    return fnv1a64(bytes(blob[table_off:table_off + table_bytes]))


def parse_blob(blob):
    """校验并返回 [(key, value)]；任何不变量失败直接退出。"""
    if len(blob) < BLOB_HEADER_BYTES:
        raise SystemExit("%s: shorter than %d-byte header" %
                         (BLOB_PATH, BLOB_HEADER_BYTES))

    (magic, ver, hdr_bytes, flags, file_bytes, key_count,
     table_off, table_bytes, text_off, table_sum, file_sum,
     reserved) = struct.unpack_from(BLOB_HDR_FMT, blob, 0)

    if magic != BLOB_MAGIC:
        raise SystemExit("%s: bad magic 0x%x" % (BLOB_PATH, magic))
    if ver != BLOB_VERSION:
        raise SystemExit("%s: unsupported version %d" % (BLOB_PATH, ver))
    if hdr_bytes != BLOB_HEADER_BYTES or flags != 0 or reserved != 0:
        raise SystemExit("%s: bad header (header_bytes/flags/reserved)" % BLOB_PATH)
    if file_bytes != len(blob):
        raise SystemExit("%s: file_bytes=%d but entry size=%d" %
                         (BLOB_PATH, file_bytes, len(blob)))
    if table_off != BLOB_HEADER_BYTES:
        raise SystemExit("%s: key_off_table_off=%d (expected %d)" %
                         (BLOB_PATH, table_off, BLOB_HEADER_BYTES))
    if table_bytes != key_count * BLOB_KEY_OFF_BYTES:
        raise SystemExit("%s: key_off_table_bytes=%d != key_count*4" %
                         (BLOB_PATH, table_bytes))
    if text_off != table_off + table_bytes or text_off > file_bytes:
        raise SystemExit("%s: bad text_off=%d" % (BLOB_PATH, text_off))

    if blob_file_checksum(blob) != file_sum:
        raise SystemExit("%s: file_checksum mismatch" % BLOB_PATH)
    if blob_table_checksum(blob, table_off, table_bytes) != table_sum:
        raise SystemExit("%s: key_off_table_checksum mismatch" % BLOB_PATH)

    text = bytes(blob[text_off:file_bytes])
    if key_count == 0:
        if text:
            raise SystemExit("%s: key_count=0 but text is not empty" % BLOB_PATH)
        return []
    if not text.endswith(b"\n") or b"\0" in text:
        raise SystemExit("%s: text must end with '\\n' and contain no NUL" % BLOB_PATH)

    entries = []
    pos = text_off
    prev_key = None
    for i in range(key_count):
        off = struct.unpack_from("<I", blob, table_off + i * BLOB_KEY_OFF_BYTES)[0]
        if off != pos:
            raise SystemExit("%s: key_offsets[%d]=%d not contiguous (expected %d)" %
                             (BLOB_PATH, i, off, pos))
        if off >= file_bytes:
            raise SystemExit("%s: key_offsets[%d] out of range" % (BLOB_PATH, i))

        line_end = blob.find(b"\n", off)
        if line_end < 0:
            raise SystemExit("%s: record %d has no terminating newline" %
                             (BLOB_PATH, i))
        record = bytes(blob[off:line_end])
        if b"=" not in record:
            raise SystemExit("%s: record %d has no '='" % (BLOB_PATH, i))
        key_b, val_b = record.split(b"=", 1)
        try:
            key = key_b.decode("ascii")
            val = val_b.decode("ascii")
        except UnicodeDecodeError:
            raise SystemExit("%s: record %d is not ASCII" % (BLOB_PATH, i))
        if not key or len(key) > MAX_KEY or any(c not in KEY_CHARS for c in key):
            raise SystemExit("%s: record %d bad key %r" % (BLOB_PATH, i, key))
        if len(val) > MAX_VAL or any(not (0x20 <= ord(c) <= 0x7E) for c in val):
            raise SystemExit("%s: record %d bad value" % (BLOB_PATH, i))
        if prev_key is not None and not (prev_key.encode() < key.encode()):
            raise SystemExit("%s: keys not strictly ascending at %r" % (BLOB_PATH, key))

        entries.append((key, val))
        prev_key = key
        pos = line_end + 1

    if pos != file_bytes:
        raise SystemExit("%s: records do not consume the whole text" % BLOB_PATH)
    return entries


def emit_blob(entries):
    """按键字节序排序并打包成 boot_cfg_blob v1。"""
    ordered = sorted(entries, key=lambda kv: kv[0].encode("ascii"))

    text = b"".join(("%s=%s\n" % (k, v)).encode("ascii") for k, v in ordered)

    key_count = len(ordered)
    table_off = BLOB_HEADER_BYTES
    table_bytes = key_count * BLOB_KEY_OFF_BYTES
    text_off = table_off + table_bytes
    file_bytes = text_off + len(text)

    blob = bytearray(file_bytes)
    cursor = text_off
    for i, (k, v) in enumerate(ordered):
        struct.pack_into("<I", blob, table_off + i * BLOB_KEY_OFF_BYTES, cursor)
        cursor += len(k) + 1 + len(v) + 1
    if cursor != file_bytes:
        raise SystemExit("internal: record layout drift")
    blob[text_off:] = text

    # 两个 checksum 字段先留 0，再计算。
    header = struct.pack(
        BLOB_HDR_FMT, BLOB_MAGIC, BLOB_VERSION, BLOB_HEADER_BYTES, 0,
        file_bytes, key_count, table_off, table_bytes, text_off,
        0, 0, 0)
    blob[:BLOB_HEADER_BYTES] = header

    table_sum = blob_table_checksum(blob, table_off, table_bytes)
    file_sum = blob_file_checksum(blob)
    blob[:BLOB_HEADER_BYTES] = struct.pack(
        BLOB_HDR_FMT, BLOB_MAGIC, BLOB_VERSION, BLOB_HEADER_BYTES, 0,
        file_bytes, key_count, table_off, table_bytes, text_off,
        table_sum, file_sum, 0)

    # 写回前自检：decode 一遍，确保与输入 entries 语义一致。
    if parse_blob(blob) != ordered:
        raise SystemExit("internal: emitted blob does not round-trip")
    return blob


def set_cfg(entries, sets):
    cur = dict(entries)
    for k, v in sets.items():
        if k not in cur:
            print("[warn] key '%s' not present in %s; appending "
                  "(runtime will report it as unknown if misspelled)"
                  % (k, BLOB_PATH))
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
            if p == BLOB_PATH:
                for k, v in parse_blob(c):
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
        if f[0] == BLOB_PATH:
            f[1] = bytearray(emit_blob(set_cfg(parse_blob(f[1]), sets)))
            patched = True
    if not patched:
        raise SystemExit("%s not found in src img (rebuild initramfs with the "
                         "blob builder first)" % BLOB_PATH)

    out = build_img(meta, files)
    with open(args.dst, "wb") as fp:
        fp.write(out)
    print("[initramfs] patched %s -> %s (%d files, %d bytes); set: %s"
          % (args.src, args.dst, len(files), len(out),
             ", ".join("%s=%s" % (k, v) for k, v in sets.items())))


if __name__ == "__main__":
    main()
