#!/usr/bin/env python3
"""按 classify.py v2 重算 TSV 里每轮的 class/detail（tool_result/elapsed/wall 保留）。

用途：分类器判据修订后，不必重跑战役，直接对既有样本重判。
用法: reclass.py in.tsv out.tsv
环境: SPARROW_DEBUG_STORE（默认 /mnt/huge_data/sparrowos_debug）
"""
import os
import subprocess
import sys

STORE = os.environ.get("SPARROW_DEBUG_STORE", "/mnt/huge_data/sparrowos_debug")
TRACES = os.path.join(STORE, "traces")
SELF_DIR = os.path.dirname(os.path.abspath(__file__))
CLASSIFY = os.path.join(SELF_DIR, "classify.py")


def main():
    if len(sys.argv) != 3:
        print("usage: reclass.py in.tsv out.tsv", file=sys.stderr)
        sys.exit(2)
    src, dst = sys.argv[1], sys.argv[2]
    with open(src, encoding="utf-8") as f:
        header = f.readline().rstrip("\n").split("\t")
        rows = [dict(zip(header, l.rstrip("\n").split("\t")))
                for l in f if l.strip()]
    for r in rows:
        tag = r["tag"]
        out = subprocess.run(
            ["python3", CLASSIFY,
             os.path.join(TRACES, tag + ".serial"),
             os.path.join(TRACES, tag + ".trace")],
            capture_output=True, text=True, errors="replace").stdout.strip()
        cls, _, detail = out.partition("\t")
        r["class"], r["detail"] = cls or "CLASSIFY_FAIL", detail
    with open(dst, "w", encoding="utf-8") as f:
        f.write("\t".join(header) + "\n")
        for r in rows:
            f.write("\t".join(r.get(h, "") for h in header) + "\n")
    print(f"reclass {len(rows)} rounds -> {dst}")


main()
