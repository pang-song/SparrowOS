#!/usr/bin/env python3
# 从 build/kernel-rel/compile_commands.json 取 ioapic.cpp 的编译命令，
# 把 -O2 换成指定档位，输出单个 .o —— 给 mmio_asm_assert.py 做 O1/O3 对照。
#
# 用法: compile_ioapic_tu.py <0|1|2|3> <out.o> [build-dir]
import json
import re
import subprocess
import sys


def main():
    if len(sys.argv) < 3:
        sys.exit("用法: %s <0|1|2|3> <out.o> [build-dir]" % sys.argv[0])
    level, out = sys.argv[1], sys.argv[2]
    build = sys.argv[3] if len(sys.argv) > 3 else "build/kernel-rel"
    db = json.load(open(build + "/compile_commands.json"))
    entry = next((x for x in db if x["file"].endswith("ioapic.cpp")), None)
    if entry is None:
        sys.exit("compile_commands.json 里没有 ioapic.cpp（先配置 %s）" % build)
    cmd = entry["command"].replace("-O2", "-O" + level)
    cmd = re.sub(r"-o \S+ -c", "-o " + out + " -c", cmd)
    subprocess.run(cmd, shell=True, check=True, cwd=entry["directory"])
    print("built %s at -O%s" % (out, level))


if __name__ == "__main__":
    main()
