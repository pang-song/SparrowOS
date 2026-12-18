#!/usr/bin/env python3
"""pm-mkcore.py —— stage 1 入口：从 SparrowOS 转储合成「虚拟视角」core

契约：Docs/Postmortem/postmortem_automation_draft.md §3.2
执行体在 dev_tools/tcg-trace/vmcore-mkcore.py（同一份页表行走 + 健全性闸，
本文件只是把"真机没有串口"这件事接上）：

  · v->p 不取串口 `[assets_remap]`，改取 SPARROW note 的 kintervals
    （四段足够定位 kspace_up_half —— 它在 .bss）；
  · 没有物理段类型表 → 非 RAM 映射记 UNKNOWN，不冒充"合法 MMIO"；
  · note 原样搬进 core（私有 type，gdb 会忽略，不影响读内存）；
  · `--skip-alias` 用 Kspace_phyaddr_access_window 变量自己描述的范围来跳过
    那 10 GB 级恒等别名（否则 core 会胀到≈全 RAM）。

用法：
  pm-mkcore.py <dump.vmcore> --elf kernel.elf [--out core.virtual]
               [--with-phys] [--report FILE]

退出码：0 成功  2 参数/输入问题  3 无法定位 pdpt（需 --pdpt-phys）
"""
import argparse
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "../.."))
MK = os.path.join(REPO, "dev_tools/tcg-trace/vmcore-mkcore.py")


def main(argv):
    ap = argparse.ArgumentParser(description="postmortem stage 1：合成虚拟视角 core")
    ap.add_argument("dump")
    ap.add_argument("--elf", default=os.path.join(REPO, "kernel.elf"))
    ap.add_argument("--out", default=None)
    ap.add_argument("--with-phys", action="store_true", help="额外加物理地址别名 LOAD")
    ap.add_argument("--report", default=None, help="可疑页表项清单写到这")
    ap.add_argument("--keep-alias", action="store_true",
                    help="保留物理窗口恒等别名（core 会≈全 RAM）")
    args = ap.parse_args(argv)

    if not os.path.isfile(MK):
        print("pm-mkcore: 找不到 %s" % MK, file=sys.stderr)
        return 2
    out = args.out or (args.dump + ".core")
    cmd = [sys.executable, MK, args.dump, "--from-note", "--kernel", args.elf,
           "--out", out]
    if not args.keep_alias:
        cmd.append("--skip-alias")
    if args.with_phys:
        cmd.append("--with-phys")
    if args.report:
        cmd += ["--report", args.report]

    rc = subprocess.call(cmd)
    if rc != 0:
        return rc
    print("pm-mkcore: %s（gdb %s %s）" % (out, args.elf, out))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
