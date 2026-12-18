#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
logtext.py — 把 leave_with_log 落盘的 init_log_*.txt 还原成全量可读文本

输入是什么
----------
宿主侧从 RavenFS 卷上拖出来的 `init_log_<16hex>.txt`，文件布局（见
src/include/init/util/leave_with_log.h）：

    [ leave_with_log_header 88B ][ ring_log 原始字节 × buffSize ]

88B 头是 `leave_with_log_header`（magic 'LWL1'、version、payload_bytes、
record_count、mileage、buffSize、target_uuid）；后面那 2 MiB 不是文本，是
DmesgRingBuffer_v2 的原始环形缓冲 —— 每条记录 = 17B 二进制头 + body：

    偏移  0  u16 len        body 字节数
          2  u8  level      level_code：0 INVALID / 1 INFO / 2 NOTICE /
                            3 WARNING / 4 ERROR / 5 FATAL
          3  u8  magic1     0xA5（扫描锚点）
          4  u32 record_seq 单调序号（= accumulate_record_count 当时的值）
          8  u64 ts_us      启动以来的微秒（now_ts_us()，可能为 0）
         16  u8  magic2     0x5A
         17  ...            body

记录基址按「里程」8 字节对齐（record_add 里 align_up8），body 可以跨环尾；
头本身不允许跨环尾 —— 放不下时整条挪到下一圈圈首（mileage 补到 buffSize
整数倍）。所以本工具**按里程线性走链**，而不是按缓冲偏移扫 magic：
偏移序 ≠ 时间序，回绕之后顺序会翻。

环语义（abi/kring_soul.h）：
    valid_bytes   = min(mileage, buffSize)
    start_mileage = mileage - valid_bytes     # 最老一条可能被覆盖一半
    写点          = mileage % buffSize
mileage 由落盘时的 header 给出；若头部快照比实际内容旧（早期版本没刷新），
尾部记录会读不到 —— 本工具会显式报 decoded vs header 的差额，不静默截断。

用法
----
    ./logtext.py /mnt/huge_data/init_log_335b1f5619dff719.txt
    ./logtext.py -o out.txt init_log_*.txt
    cat init_log_xxx.txt | ./logtext.py -

输出格式
--------
    # 头块（# 开头，可用 -q 关掉）
    [<ts_us>] [<seq>] [<LEVEL>] <body>

body 里本身带 `[INIT] ` 前缀（init_printk 的固定标记），所以整行与串口
文本同构，只多一列 level（level 只存在于二进制头里，串口文本没有）。
`--no-level` 可回到与串口逐字一致的形态。

退出码：0 = 全部文件解析出至少一条记录；1 = 有文件一条都没解析出来；
        2 = 参数/读取错误。
"""

import argparse
import os
import struct
import sys

# ── 落盘头（leave_with_log.h：static_assert 88B）──
LEAVE_HDR = struct.Struct('<IHHQQQQQ37s3s')
LEAVE_MAGIC = 0x314C574C          # 'L''W''L''1'（LE）

# ── 环记录头（kcirclebufflogMgr.h：packed，恰 17B）──
REC = struct.Struct('<HBBIQB')
REC_MAGIC1 = 0xA5
REC_MAGIC2 = 0x5A
REC_HDR_BYTES = 17

LEVEL_NAMES = {
    0: 'INVALID',
    1: 'INFO',
    2: 'NOTICE',
    3: 'WARNING',
    4: 'ERROR',
    5: 'FATAL',
}


def align8(v):
    return (v + 7) & ~7


def slice_wrap(buf, size, off, n):
    """从环形缓冲 off 处取 n 字节，自动跨环尾。"""
    off %= size
    if off + n <= size:
        return buf[off:off + n]
    first = size - off
    return buf[off:] + buf[:n - first]


def parse_header(raw, path):
    """解析 88B 落盘头；不是该格式则返回 None。"""
    if len(raw) < LEAVE_HDR.size:
        return None
    magic, ver, hdr_bytes, payload, total, records, mileage, buffsz, uuid, _ = \
        LEAVE_HDR.unpack_from(raw, 0)
    if magic != LEAVE_MAGIC:
        return None
    return {
        'version': ver,
        'header_bytes': hdr_bytes,
        'payload_bytes': payload,
        'total_bytes': total,
        'record_count': records,
        'mileage': mileage,
        'buff_size': buffsz,
        'target_uuid': uuid.split(b'\0')[0].decode('ascii', 'replace'),
    }


def read_record(buf, size, mile, mileage):
    """
    尝试在「里程」mile 处读一条记录。
    返回 (rec, next_mile) 或 (None, None)。
    rec = dict(seq, ts, level, body, truncated)
    """
    if mile + REC_HDR_BYTES > mileage:
        return None, None

    pos = mile % size
    if pos + REC_HDR_BYTES > size:          # 头放不下 → 整条挪到下一圈圈首
        mile += size - pos
        if mile + REC_HDR_BYTES > mileage:
            return None, None
        pos = 0

    head = slice_wrap(buf, size, mile, REC_HDR_BYTES)
    length, level, m1, seq, ts, m2 = REC.unpack(head)
    if m1 != REC_MAGIC1 or m2 != REC_MAGIC2:
        return None, None
    if level > 5:
        return None, None
    if length > size:
        return None, None

    avail = mileage - (mile + REC_HDR_BYTES)
    truncated = length > avail
    take = length if not truncated else avail
    body = slice_wrap(buf, size, mile + REC_HDR_BYTES, take)

    return {
        'seq': seq,
        'ts': ts,
        'level': level,
        'body': body,
        'truncated': truncated,
    }, mile + REC_HDR_BYTES + length


def walk_ring(buf, size, mileage, max_scan_slots=256):
    """
    从最老的有效位置开始按里程走链。返回 (recs, diag)。

    起点可能是「一条记录的中段」（更老的记录被覆盖了一半），所以先按 8B
    步长向前找第一条 magic 完整的记录，找到后才连续走。找不到直接返回空。
    """
    valid = min(mileage, size)
    start = mileage - valid

    recs = []
    diag = {'start_mileage': start, 'valid_bytes': valid, 'wrap': mileage // size,
            'sync_skipped': 0, 'broken_at': None}

    # ── 同步：按 8B 步长找第一个完整记录头 ──
    mile = align8(start)
    found = False
    for _ in range(max_scan_slots):
        if mile + REC_HDR_BYTES > mileage:
            break
        rec, nxt = read_record(buf, size, mile, mileage)
        if rec is not None:
            found = True
            break
        mile += 8
        diag['sync_skipped'] += 1
    if not found:
        return recs, diag

    # ── 连续走链 ──
    prev_seq = None
    while mile < mileage:
        rec, nxt = read_record(buf, size, mile, mileage)
        if rec is None:
            diag['broken_at'] = mile
            break
        # seq 必须严格递增（accumulate_record_count 单调）；倒退回绕圈前
        # 的残留记录不是本次链上的东西，直接停，避免把旧数据当新数据输出。
        if prev_seq is not None and rec['seq'] <= prev_seq:
            diag['broken_at'] = mile
            diag['broken_reason'] = 'seq 未递增（seq=%u <= %u）' % (rec['seq'], prev_seq)
            break
        prev_seq = rec['seq']
        recs.append(rec)
        mile = align8(nxt)

    return recs, diag


def render_body(raw):
    """body 是 UTF-8 文本（中文消息），仅做最小消毒。"""
    text = raw.decode('utf-8', errors='replace')
    text = text.replace('\r', '')
    # 记录 body 以 NUL 收尾是合法的；中间出现 NUL 说明有脏数据，显式标出来
    if '\0' in text:
        text = text.replace('\0', '\\0')
    return text.rstrip('\0')


def convert(path, raw, args):
    hdr = parse_header(raw, path)
    lines = []

    if hdr is None:
        print('%s: 不是 leave_with_log 落盘文件（88B 头 magic 不匹配）' % path,
              file=sys.stderr)
        return None, 0

    size = hdr['buff_size']
    mileage = hdr['mileage']
    payload = raw[hdr['header_bytes']:hdr['header_bytes'] + size]
    if len(payload) < size:
        print('%s: payload 被截断（%d < %d），按实际长度解析'
              % (path, len(payload), size), file=sys.stderr)
        size = len(payload)
        if size == 0:
            return hdr, 0, []

    recs, diag = walk_ring(payload, size, mileage)

    if not args.quiet:
        lines.append('# ── %s ──' % (path if path != '-' else '<stdin>'))
        lines.append('# leave_with_log: magic=LWL1 version=%u header_bytes=%u '
                     'payload=%u records=%u mileage=%u uuid=%s'
                     % (hdr['version'], hdr['header_bytes'], hdr['payload_bytes'],
                        hdr['record_count'], hdr['mileage'], hdr['target_uuid']))
        lines.append('# ring: buff_size=%u valid_bytes=%u start_mileage=%u wrap=%u'
                     % (size, diag['valid_bytes'], diag['start_mileage'], diag['wrap']))
        first = recs[0]['seq'] if recs else 0
        last = recs[-1]['seq'] if recs else 0
        lines.append('# decoded=%u records (seq %u..%u) sync_skipped=%u'
                     % (len(recs), first, last, diag['sync_skipped']))
        if len(recs) != hdr['record_count']:
            lines.append('# ⚠ 头部快照 record_count=%u 与实际解析 %u 条不符'
                         % (hdr['record_count'], len(recs)))
        if diag.get('broken_at') is not None:
            lines.append('# ⚠ 走链在 mileage=%u 断开：%s'
                         % (diag['broken_at'], diag.get('broken_reason', '魔数不匹配')))
        if any(r['truncated'] for r in recs):
            lines.append('# ⚠ 尾部有 %u 条记录被 mileage 截断（内容不完整）'
                         % sum(1 for r in recs if r['truncated']))

    for r in recs:
        level = LEVEL_NAMES.get(r['level'], 'LV%u' % r['level'])
        body = render_body(r['body'])
        if args.no_level:
            lines.append('[%u] [%u] %s' % (r['ts'], r['seq'], body))
        else:
            lines.append('[%u] [%u] [%-7s] %s' % (r['ts'], r['seq'], level, body))

    return hdr, len(recs), lines


def main(argv):
    ap = argparse.ArgumentParser(
        description='把 init_log_*.txt（leave_with_log 落盘件）还原成全量可读文本')
    ap.add_argument('files', nargs='+', help='落盘文件；- 表示 stdin')
    ap.add_argument('-o', '--output', help='输出文件（默认 stdout）')
    ap.add_argument('-q', '--quiet', action='store_true', help='不输出 # 头块')
    ap.add_argument('--no-level', action='store_true',
                    help='不打印 level 列（与串口文本逐字一致）')
    args = ap.parse_args(argv)

    out = sys.stdout
    if args.output:
        out = open(args.output, 'w', encoding='utf-8')

    total_ok = 0
    all_lines = []
    for path in args.files:
        if path == '-':
            raw = sys.stdin.buffer.read()
        else:
            try:
                with open(path, 'rb') as f:
                    raw = f.read()
            except OSError as e:
                print('%s: 读取失败: %s' % (path, e), file=sys.stderr)
                return 2

        res = convert(path, raw, args)
        if res[0] is None:
            continue
        hdr, n = res[0], res[1]
        lines = res[2]
        all_lines.extend(lines)
        total_ok += n

    out.write('\n'.join(all_lines))
    if all_lines:
        out.write('\n')
    if args.output:
        out.close()

    return 0 if total_ok > 0 else 1


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
