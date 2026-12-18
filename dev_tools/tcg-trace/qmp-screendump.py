#!/usr/bin/env python3
# qmp-screendump.py —— 停机并抓一张画面（PPM），然后让 guest 继续跑。
#
# 为什么要它：tcg-trace.sh 固定 -display none，串口只能证明"panic.elf 活着"，
# 证明不了"屏幕上真的画出了字"。QMP 的 screendump 在 -display none 下依然可用
# （QEMU 内部维护着显示面），所以这里走 HMP 的 screendump（比 QMP 直调
# screendump 命令的版本差异小）。
#
# 用法: qmp-screendump.py <qmp.sock> <out.ppm> [--timeout SEC]
# 退出码: 0 = 落盘成功；非 0 = 连不上 / 命令失败。
import json, os, socket, sys, time

sock_path = sys.argv[1]
out_path = sys.argv[2]
timeout = 10.0
for i, a in enumerate(sys.argv):
    if a == "--timeout" and i + 1 < len(sys.argv):
        timeout = float(sys.argv[i + 1])

deadline = time.time() + timeout
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
while True:
    try:
        s.settimeout(1.5)
        s.connect(sock_path)
        break
    except OSError:
        if time.time() > deadline:
            print("SCREENDUMP=FAIL reason=NOCONN")
            sys.exit(3)
        time.sleep(0.2)

f = s.makefile("rwb")

def rd():
    while True:
        ln = f.readline()
        if not ln:
            return None
        try:
            d = json.loads(ln)
        except Exception:
            continue
        if "return" in d or "error" in d:
            return d

def cmd(obj):
    f.write((json.dumps(obj) + "\n").encode()); f.flush()
    return rd()

# greeting（含 QMP 版本，无 return/error 字段，不能走 rd）
f.readline()
if (cmd({"execute": "qmp_capabilities"}) or {}).get("error"):
    print("SCREENDUMP=FAIL reason=CAPABILITIES")
    sys.exit(4)

# 停住 → 抓图 → 放开（不改变 guest 的后续行为，串口/转储都还能继续）
cmd({"execute": "stop"})
r = cmd({"execute": "human-monitor-command",
         "arguments": {"command-line": "screendump " + out_path}})
cmd({"execute": "cont"})

if not r or "return" not in r:
    print("SCREENDUMP=FAIL reason=HMP " + json.dumps(r)[:120])
    sys.exit(5)

if not os.path.exists(out_path) or os.path.getsize(out_path) == 0:
    print("SCREENDUMP=FAIL reason=EMPTY " + out_path)
    sys.exit(6)

print("SCREENDUMP=OK %s (%d B)" % (out_path, os.path.getsize(out_path)))
