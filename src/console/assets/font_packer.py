#!/usr/bin/env python3
# ════════════════════════════════════════════════════════════════
# font_packer.py — unifont.bdf → SparrowOS ShellScreen 字形 blob
#
# 产出（默认落到本目录 <kernel>/src/console/assets/）：
#   unifont_plane0.bin : 65536 * cell_bytes 字节，码点【恒等索引】
#   unifont_width.bin  : 8192 字节，1 bit/码点（1=全角/16，0=半角/8，MSB-first）
#
# 布局契约（权威见 kernel/src/include/shell/shell_screen.h）：
#   cell_bytes = H * row_bytes, row_bytes = H/8
#   位序：行主 + MSB-first + 每行字节对齐；半角只占每行左侧，右侧补 0
#
# 用法：python3 src/console/assets/font_packer.py [-i /usr/share/fonts/misc/unifont.bdf] [-o <outdir>]
# ════════════════════════════════════════════════════════════════
import argparse
import os
import sys


def parse_bdf(path):
    """→ {codepoint: (bbx(w,h,xoff,yoff), [row_hex, ...])}"""
    glyphs = {}
    enc = None
    bbx = None
    rows = []
    in_bmp = False
    with open(path, "r", encoding="latin-1") as f:
        for line in f:
            line = line.rstrip("\n")
            head = line.split(" ", 1)[0]
            if head == "STARTCHAR":
                enc, bbx, rows, in_bmp = None, None, [], False
            elif head == "ENCODING":
                enc = int(line.split()[1])
            elif head == "BBX":
                bbx = tuple(int(v) for v in line.split()[1:5])
            elif head == "BITMAP":
                in_bmp = True
            elif head == "ENDCHAR":
                if enc is not None and enc >= 0 and bbx is not None:
                    glyphs[enc] = (bbx, rows)
                in_bmp = False
            elif in_bmp:
                rows.append(line.strip())
    return glyphs


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    ap = argparse.ArgumentParser()
    ap.add_argument("-i", "--input", default="/usr/share/fonts/misc/unifont.bdf")
    ap.add_argument("-o", "--outdir", default=here)
    ap.add_argument("-H", "--height", type=int, default=16,
                    help="字形高度（须 8 的倍数）；Unifont 恒 16")
    args = ap.parse_args()

    H = args.height
    assert H % 8 == 0, "H 必须 8 的倍数（每行字节对齐）"
    half_w = H // 2
    row_bytes = H // 8
    cell_bytes = H * row_bytes

    glyphs = parse_bdf(args.input)
    if not glyphs:
        print("!! 未解析到任何字形", file=sys.stderr)
        return 1

    font = bytearray(0x10000 * cell_bytes)
    width = bytearray(0x10000 // 8)          # 8192 B
    n_wide = n_half = n_skip = 0

    for cp, (bbx, rows) in glyphs.items():
        if cp > 0xFFFF:
            n_skip += 1
            continue
        w, h, xoff, yoff = bbx
        if w not in (H, half_w):
            print(f"!! cp=U+{cp:04X} 宽度 {w} 既非 {H} 也非 {half_w}，跳过", file=sys.stderr)
            n_skip += 1
            continue
        wide = (w == H)
        if wide:
            width[cp >> 3] |= 1 << (7 - (cp & 7))
            n_wide += 1
        else:
            n_half += 1

        base = cp * cell_bytes
        for r in range(min(h, H)):
            if r >= len(rows):
                break
            hx = rows[r]
            if len(hx) & 1:                  # 奇数长度：左补 0
                hx = "0" + hx
            raw = bytes.fromhex(hx)
            if len(raw) > row_bytes:         # 恰好 == row_bytes（全角）或 <= （半角）
                raw = raw[:row_bytes]
            font[base + r * row_bytes: base + r * row_bytes + len(raw)] = raw

    os.makedirs(args.outdir, exist_ok=True)
    f_path = os.path.join(args.outdir, "unifont_plane0.bin")
    w_path = os.path.join(args.outdir, "unifont_width.bin")
    with open(f_path, "wb") as f:
        f.write(font)
    with open(w_path, "wb") as f:
        f.write(width)

    print(f"[font_packer] H={H} row_bytes={row_bytes} cell_bytes={cell_bytes}")
    print(f"  字形: 全角={n_wide} 半角={n_half} 跳过={n_skip}（源共 {len(glyphs)}）")
    print(f"  {f_path}  ({len(font)} B)")
    print(f"  {w_path}  ({len(width)} B)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
