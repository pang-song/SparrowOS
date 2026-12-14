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
# 格式常量必须与以下三处一致：
#   · kernel/src/include/initramfs/fs_format.h     （initramfs v0 容器，兼容保留）
#   · kernel/src/include/initramfs/fs_format_v2.h  （initramfs v2 容器，当前产出）
#   · kernel/src/include/abi/boot_cfg_blob.h       （/boot.cfg.blob）
#   按镜像 header.version 分流：0 = 旧 v0 重打包；1 = v2 仅重建 data 段并
#   更新 inode 偏移/镜像 checksum（保留原目录树元数据与权限位）。
# ════════════════════════════════════════════════════════════════
import argparse
import struct
import sys

INITRAMFS_MAGIC = 0x34A6346ADB9E0FE2
HDR_FMT = "<8Q"   # magic,version,flags,count,meta_off,meta_sz,data_off,data_sz
ENT_FMT = "<3Q"   # file_size,path_off,data_off
HDR_SZ = struct.calcsize(HDR_FMT)   # 64
ENT_SZ = struct.calcsize(ENT_FMT)   # 24

# ── initramfs v2（header.version == 1，见 format_v2_draft.md）──
V2_HDR_FMT = "<16Q"   # magic,version,flags,header_bytes,image_size,checksum,
                      # inode_count,inode_table_off,inode_table_size,
                      # dentry_count,dentry_table_off,dentry_table_size,
                      # name_seg_off,name_seg_size,data_seg_off,data_seg_size
V2_HDR_SZ = 128
V2_INODE_FMT = "<IIIIQQQQ"   # mode,uid,gid,reserved,size,data_off,child_first,child_count
V2_INODE_SZ = 48
V2_DENTRY_FMT = "<QQ"        # name_off,inode_index
V2_DENTRY_SZ = 16
V2_S_IFMT = 0o170000
V2_S_IFDIR = 0o40000
V2_S_IFREG = 0o100000
V2_PERM_MASK = 0o7777
V2_FNV_OFFSET = 0xCBF29CE484222325
V2_FNV_PRIME = 0x00000100000001B3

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


# ── initramfs v2 容器 ────────────────────────────────────────────

def fnv1a64_v2(data):
    h = V2_FNV_OFFSET
    for byte in data:
        h ^= byte
        h = (h * V2_FNV_PRIME) & 0xFFFFFFFFFFFFFFFF
    return h


def parse_img_v2(img):
    """解析并校验 v2 镜像，返回 (hdr dict, inodes list, dentries list)。"""
    if len(img) < V2_HDR_SZ:
        raise SystemExit("v2 initramfs shorter than 128-byte header")
    names = [
        "magic", "version", "flags", "header_bytes", "image_size",
        "checksum", "inode_count", "inode_table_off", "inode_table_size",
        "dentry_count", "dentry_table_off", "dentry_table_size",
        "name_seg_off", "name_seg_size", "data_seg_off", "data_seg_size",
    ]
    hdr = dict(zip(names, struct.unpack_from(V2_HDR_FMT, img, 0)))
    if hdr["magic"] != INITRAMFS_MAGIC:
        raise SystemExit("bad initramfs magic: 0x%x" % hdr["magic"])
    if hdr["version"] != 1:
        raise SystemExit("unsupported initramfs version: %d" % hdr["version"])
    if hdr["flags"] != 0 or hdr["header_bytes"] != V2_HDR_SZ:
        raise SystemExit("bad v2 header flags/header_bytes")
    if hdr["image_size"] != len(img):
        raise SystemExit("v2 image_size=%d != loaded=%d" %
                         (hdr["image_size"], len(img)))
    if hdr["inode_table_size"] != hdr["inode_count"] * V2_INODE_SZ:
        raise SystemExit("v2 inode_table_size mismatch")
    if hdr["dentry_table_size"] != hdr["dentry_count"] * V2_DENTRY_SZ:
        raise SystemExit("v2 dentry_table_size mismatch")
    buf = bytearray(img)
    buf[0x28:0x30] = b"\0" * 8
    if fnv1a64_v2(buf) != hdr["checksum"]:
        raise SystemExit("v2 checksum mismatch")

    inodes = []
    for i in range(hdr["inode_count"]):
        off = hdr["inode_table_off"] + i * V2_INODE_SZ
        mode, uid, gid, reserved, size, data_off, child_first, child_count = \
            struct.unpack_from(V2_INODE_FMT, img, off)
        inodes.append({
            "mode": mode, "uid": uid, "gid": gid, "reserved": reserved,
            "size": size, "data_off": data_off,
            "child_first": child_first, "child_count": child_count,
        })
    dentries = []
    for i in range(hdr["dentry_count"]):
        off = hdr["dentry_table_off"] + i * V2_DENTRY_SZ
        name_off, inode_index = struct.unpack_from(V2_DENTRY_FMT, img, off)
        dentries.append({"name_off": name_off, "inode_index": inode_index})
    return hdr, inodes, dentries


def v2_dentry_name(img, hdr, dentry):
    off = dentry["name_off"]
    end = hdr["name_seg_off"] + hdr["name_seg_size"]
    if off < hdr["name_seg_off"] or off >= end:
        raise SystemExit("v2 dentry name_off out of name segment")
    nul = img.find(b"\0", off, end)
    if nul < 0:
        raise SystemExit("v2 dentry name missing NUL")
    return img[off:nul].decode("utf-8", errors="strict")


def walk_v2(img, hdr, inodes, dentries):
    """从根 inode 0 遍历，返回 [(path, inode_index, inode)]（preorder）。"""
    result = []
    stack = [("", 0)]
    seen = set()
    while stack:
        path, idx = stack.pop()
        if idx in seen or idx < 0 or idx >= len(inodes):
            raise SystemExit("v2 tree corrupt")
        seen.add(idx)
        ino = inodes[idx]
        result.append((path if path else "/", idx, ino))
        ftype = ino["mode"] & V2_S_IFMT
        if ftype == V2_S_IFDIR:
            children = []
            for k in range(ino["child_count"]):
                di = ino["child_first"] + k
                if di >= len(dentries):
                    raise SystemExit("v2 directory child range out of bounds")
                d = dentries[di]
                name = v2_dentry_name(img, hdr, d)
                child_path = (path if path != "/" else "") + "/" + name
                children.append((child_path, d["inode_index"]))
            stack.extend(reversed(children))
        elif ftype != V2_S_IFREG:
            raise SystemExit("v2 inode type not DIR/REG")
    return result


def v2_dump(img):
    hdr, inodes, dentries = parse_img_v2(img)
    entries = walk_v2(img, hdr, inodes, dentries)
    files = [(p, idx, ino) for p, idx, ino in entries
             if (ino["mode"] & V2_S_IFMT) == V2_S_IFREG]
    print("[initramfs] %d files (format v2, header.version=1)" % len(files))
    for p, idx, ino in files:
        size = ino["size"]
        doff = ino["data_off"]
        content = img[doff:doff + size]
        perm = ino["mode"] & V2_PERM_MASK
        print("  %-24s %d bytes mode=%04o uid=%d gid=%d" %
              (p, size, perm, ino["uid"], ino["gid"]))
        if p == BLOB_PATH:
            for k, v in parse_blob(content):
                print("        %-52s = %s" % (k, v))


def patch_v2(img, sets):
    """只改 /boot.cfg.blob 内容，重建 data 段并更新 inode 偏移与全镜像 checksum。"""
    hdr, inodes, dentries = parse_img_v2(img)
    entries = walk_v2(img, hdr, inodes, dentries)
    blob_idx = None
    for p, idx, ino in entries:
        if p == BLOB_PATH and (ino["mode"] & V2_S_IFMT) == V2_S_IFREG:
            blob_idx = idx
            break
    if blob_idx is None:
        raise SystemExit("%s not found in src img (rebuild initramfs with the "
                         "blob builder first)" % BLOB_PATH)

    # 按原 data_off 顺序重建数据段：保持未改文件相对顺序，仅更新被改文件。
    file_idxs = [i for i, ino in enumerate(inodes)
                 if (ino["mode"] & V2_S_IFMT) == V2_S_IFREG]
    file_idxs.sort(key=lambda i: (inodes[i]["data_off"], i))

    new_data = bytearray()
    new_layout = {}
    data_seg_end = hdr["data_seg_off"] + hdr["data_seg_size"]
    for i in file_idxs:
        ino = inodes[i]
        # v2 的 inode.data_off 是相对镜像 base 的绝对偏移（format_v2 §3.1）。
        off = ino["data_off"]
        if off < hdr["data_seg_off"] or off > data_seg_end or \
           ino["size"] > data_seg_end - off:
            raise SystemExit("v2 file inode data range out of segment")
        old = img[off:off + ino["size"]]
        if i == blob_idx:
            payload = emit_blob(set_cfg(parse_blob(old), sets))
        else:
            payload = old
        new_off = hdr["data_seg_off"] + len(new_data)
        new_data += payload
        new_layout[i] = (new_off, len(payload))

    if hdr["data_seg_off"] + hdr["data_seg_size"] != hdr["image_size"]:
        raise SystemExit("v2 image has trailing bytes after data segment")
    if hdr["data_seg_off"] > len(img):
        raise SystemExit("v2 data_seg_off out of bounds")

    out = bytearray(img[:hdr["data_seg_off"]])
    out += new_data

    for i in file_idxs:
        ino = inodes[i]
        new_off, new_size = new_layout[i]
        off = hdr["inode_table_off"] + i * V2_INODE_SZ
        struct.pack_into(V2_INODE_FMT, out, off,
                         ino["mode"], ino["uid"], ino["gid"], ino["reserved"],
                         new_size, new_off, ino["child_first"], ino["child_count"])

    # header: image_size / data_seg_size / checksum（checksum 按 0 代入重算）
    struct.pack_into("<Q", out, 0x20, len(out))
    struct.pack_into("<Q", out, 0x78, len(new_data))
    struct.pack_into("<Q", out, 0x28, 0)
    checksum = fnv1a64_v2(out)
    struct.pack_into("<Q", out, 0x28, checksum)

    # 写回前自检：结构与 checksum 必须重新通过。
    parse_img_v2(bytes(out))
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
    if len(img) < 16:
        raise SystemExit("initramfs too short")
    magic, ver = struct.unpack_from("<2Q", img, 0)
    if magic != INITRAMFS_MAGIC:
        raise SystemExit("bad initramfs magic: 0x%x" % magic)

    if args.dump:
        if ver == 1:
            v2_dump(img)
            return
        meta, files = parse_img(img)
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

    if ver == 1:
        out = patch_v2(img, sets)
        nfiles = sum(1 for i, ino in enumerate(parse_img_v2(img)[1])
                     if (ino["mode"] & V2_S_IFMT) == V2_S_IFREG)
    else:
        meta, files = parse_img(img)
        patched = False
        for f in files:
            if f[0] == BLOB_PATH:
                f[1] = bytearray(emit_blob(set_cfg(parse_blob(f[1]), sets)))
                patched = True
        if not patched:
            raise SystemExit("%s not found in src img (rebuild initramfs with the "
                             "blob builder first)" % BLOB_PATH)
        out = build_img(meta, files)
        nfiles = len(files)

    with open(args.dst, "wb") as fp:
        fp.write(out)
    print("[initramfs] patched %s -> %s (%d files, %d bytes); set: %s"
          % (args.src, args.dst, nfiles, len(out),
             ", ".join("%s=%s" % (k, v) for k, v in sets.items())))


if __name__ == "__main__":
    main()
