#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
selftest.py — logtext 解析器的合成用例（不依赖真机/TCG 产物）

为什么要合成：真实落盘件的 record_count 才 200 多条、环 2 MiB，**永远压不到
回绕**（mileage < buffSize）。而回绕恰恰是最容易写错的地方：偏移序 ≠ 时间序，
记录头还不能跨环尾。这里用 256B 的小环 + 几十条记录把三条路径都压出来：

  ① 不绕尾：直读
  ② 绕尾：mileage > buffSize，只有最后一圈有效，且起点常落在某条记录中段
     （更老的记录被覆盖一半）→ 走链前必须先按 8B 步长同步
  ③ 头贴尾：对齐后 head 放不下 → 整条挪到下一圈圈首（record_add step 2）

跑法：python3 dev_tools/logtext/selftest.py
"""

import os
import sys

sys.dont_write_bytecode = True      # 别在仓库里留 __pycache__
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import logtext as L          # noqa: E402


def put_wrap(buf, size, off, data):
    off %= size
    n = len(data)
    if off + n <= size:
        buf[off:off + n] = data
        return
    first = size - off
    buf[off:size] = data[:first]
    buf[0:n - first] = data[first:]


def write_record(buf, size, state, body, ts, level=1):
    """逐字复刻 DmesgRingBuffer_v2::record_add + putsk 的编排。"""
    m = L.align8(state['mileage'])
    pos = m % size
    if pos + L.REC_HDR_BYTES > size:        # 头放不下 → 跳下一圈圈首
        m += size - pos
        pos = 0
    seq = state['records'] + 1
    head = L.REC.pack(len(body), level, L.REC_MAGIC1, seq, ts, L.REC_MAGIC2)
    put_wrap(buf, size, m, head)
    m += L.REC_HDR_BYTES
    put_wrap(buf, size, m, body)
    m += len(body)
    state['mileage'] = m
    state['records'] = seq


def make_file(path, size, bodies, level=1):
    buf = bytearray(size)
    state = {'mileage': 0, 'records': 0}
    for i, b in enumerate(bodies):
        write_record(buf, size, state, b, ts=(i + 1) * 100, level=level)

    hdr = L.LEAVE_HDR.pack(L.LEAVE_MAGIC, 1, 88, size, 88 + size,
                           state['records'], state['mileage'], size,
                           b'5c9c74b8-ee5b-4a14-ffff-000000000000'.ljust(37, b'\0'),
                           b'\0\0\0')
    with open(path, 'wb') as f:
        f.write(hdr + bytes(buf))
    return state


def decode(path):
    raw = open(path, 'rb').read()
    hdr = L.parse_header(raw, path)
    assert hdr is not None, 'header parse failed'
    payload = raw[88:88 + hdr['buff_size']]
    recs, diag = L.walk_ring(payload, hdr['buff_size'], hdr['mileage'])
    return hdr, recs, diag


def expect(cond, what):
    print(('  ok   ' if cond else '  FAIL ') + what)
    if not cond:
        raise SystemExit(1)


def main():
    tmp = '/tmp/opencode/logtext_selftest'
    os.makedirs(tmp, exist_ok=True)

    print('① 不绕尾（20 条，环 4 KiB）')
    bodies = [('[INIT] rec %02d padding' % i).encode() for i in range(20)]
    p = os.path.join(tmp, 'nowrap.txt')
    st = make_file(p, 4096, bodies)
    hdr, recs, diag = decode(p)
    expect(len(recs) == 20, '解出 20 条（实际 %d）' % len(recs))
    expect([r['seq'] for r in recs] == list(range(1, 21)), 'seq 1..20 连续')
    expect([r['body'] for r in recs] == bodies, 'body 逐字节一致')
    expect(diag['wrap'] == 0 and diag['sync_skipped'] == 0, '无回绕、无需同步')

    print('② 绕尾（256B 环，40 条 → mileage 远超 buffSize，起点落在记录中段）')
    p = os.path.join(tmp, 'wrap.txt')
    bodies = [('[INIT] wrap rec %03d' % i).encode() for i in range(40)]
    st = make_file(p, 256, bodies)
    hdr, recs, diag = decode(p)
    expect(diag['wrap'] >= 1, '确实回绕了（wrap=%d）' % diag['wrap'])
    expect(len(recs) > 0, '至少解出一条（%d）' % len(recs))
    expect(recs[-1]['seq'] == 40, '最后一条是 seq=40（实际 %d）' % recs[-1]['seq'])
    seqs = [r['seq'] for r in recs]
    expect(seqs == list(range(seqs[0], 41)), 'seq 从 %d 连续到 40，无跳号' % seqs[0])
    for r in recs:
        expect(r['body'] == bodies[r['seq'] - 1], 'seq=%d body 一致' % r['seq'])
    expect(all(r['body'].startswith(b'[INIT]') for r in recs), '没有半条/碎条混进来')

    print('③ 头贴尾（构造让 head 正好放不下）')
    p = os.path.join(tmp, 'edge.txt')
    # 环 128B：先写一条把 mileage 推到 128 附近，再写一条必然触发跳圈
    bodies = [b'[INIT] a' * 1, b'[INIT] b', b'[INIT] c']
    st = make_file(p, 128, [b'[INIT] ' + b'x' * 60] + bodies * 6)
    hdr, recs, diag = decode(p)
    expect(len(recs) > 0, '解出记录（%d）' % len(recs))
    seqs = [r['seq'] for r in recs]
    expect(seqs == list(range(seqs[0], seqs[-1] + 1)), 'seq 连续')
    for r in recs:
        expect(r['body'].startswith(b'[INIT] '), 'body 完整（seq=%d）' % r['seq'])

    print('\n全部通过')
    return 0


if __name__ == '__main__':
    sys.exit(main())
