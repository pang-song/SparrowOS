#!/usr/bin/env python3
"""汇总发病率 TSV：计数 + 比例 + Wilson 95% 置信区间（按 class 分组，附命中现场去重明细）。

用法: summarize.py a.tsv [b.tsv ...]
  --bug-re 'RE'   把 class 匹配 RE 的行算作「命中 bug」（默认 ^BUG_）
最后一份多文件时会打印「合计」行。

口径出处: Docs/Debug/BUG_ap_bringup_iret_race_incidence.md §3
"""
import math
import re
import sys
from collections import Counter

BUG_RE = re.compile(r"^BUG_")
if "--bug-re" in sys.argv:
    i = sys.argv.index("--bug-re")
    BUG_RE = re.compile(sys.argv[i + 1])
    del sys.argv[i:i + 2]


def wilson(k, n, z=1.96):
    """Wilson score 区间：n 小或 k=0 时比正态近似稳（0/100 的上界 3.7% 靠它）。"""
    if n == 0:
        return (0.0, 0.0)
    p = k / n
    d = 1 + z * z / n
    c = p + z * z / (2 * n)
    m = z * math.sqrt(p * (1 - p) / n + z * z / (4 * n * n))
    return ((c - m) / d, (c + m) / d)


def load(path):
    rows = []
    with open(path, encoding="utf-8") as f:
        header = f.readline().rstrip("\n").split("\t")
        for line in f:
            line = line.rstrip("\n")
            if line:
                rows.append(dict(zip(header, line.split("\t"))))
    return rows


def report(name, rows):
    n = len(rows)
    if not n:
        print(f"## {name}: 0 轮")
        return
    cls = Counter(r["class"] for r in rows)
    res = Counter(r.get("tool_result", "?") for r in rows)
    bug = sum(v for k, v in cls.items() if BUG_RE.match(k))
    lo, hi = wilson(bug, n)
    walls = [int(r["wall_s"]) for r in rows if r.get("wall_s", "").isdigit()]
    print(f"## {name}: {n} 轮   命中 {bug} → {bug/n*100:.1f}% "
          f"(Wilson95% [{lo*100:.1f}, {hi*100:.1f}])"
          + (f"   总耗时 {sum(walls)/60:.1f} min" if walls else ""))
    print("   分类: " + "  ".join(f"{k}={v}" for k, v in cls.most_common()))
    print("   工具: " + "  ".join(f"{k}={v}" for k, v in res.most_common()))
    det = Counter()
    for r in rows:
        if not BUG_RE.match(r["class"]):
            continue
        d = r["detail"]
        m = re.search(r"(v=[0-9a-f?]+|panic) ip=\S+ [^ |]*", d)
        key = m.group(0) if m else d[:60]
        det[key] += 1
    for k, v in det.most_common(8):
        print(f"     - {v}x {k}")


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return
    all_rows = []
    for p in sys.argv[1:]:
        rows = load(p)
        all_rows += rows
        report(p, rows)
    if len(sys.argv) > 2:
        report("合计", all_rows)


main()
