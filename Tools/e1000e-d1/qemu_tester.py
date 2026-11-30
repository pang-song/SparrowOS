#!/usr/bin/env python3
"""qemu_tester.py — D1 的 QEMU socket-netdev 帧注入器。

QEMU 的 `-netdev socket` 帧格式：4 B 大端长度 + 以太帧。
本程序监听一个 TCP 端口，等 QEMU 以 `connect=` 连上来；收到 guest 发出的
SpDB `rx_req`（0x88B5 / stream=5 / op=1）后，按 D1 draft §6.3 的暂定格式
回灌 `seq = 0..id_limit-1` 的数据帧。

这样 guest 里的 `e1000e rx_d1` 脚本与实机完全同一份；差别只在 tester
这一侧是 QEMU socket 还是物理网卡。

用法：
    qemu_tester.py --listen 127.0.0.1:12345 --log /tmp/tester.log
    qemu_tester.py --listen ... --manual 64 1514 02:00:00:00:00:01

退出码：0 = 收到 rx_req 并发完；2 = 超时/连接失败。
"""

import argparse
import socket
import struct
import sys
import time

ETH_P_SPDB = 0x88B5
MAGIC = ord('S')
VERSION = 1
STREAM = 5
OP_REQ = 1
OP_DATA = 2
HDR_REQ = 24
HDR_DATA = 16

TESTER_MAC = bytes.fromhex('020000000001')
BROADCAST = b'\xff' * 6


def log(fh, msg):
    line = f"[tester] {msg}\n"
    sys.stderr.write(line)
    sys.stderr.flush()
    if fh is not None:
        fh.write(line)
        fh.flush()


def recv_exact(sock, n):
    buf = b''
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            return None
        buf += chunk
    return buf


def recv_frame(sock):
    hdr = recv_exact(sock, 4)
    if hdr is None:
        return None
    (n,) = struct.unpack('>I', hdr)
    if n == 0 or n > 65536:
        raise ValueError(f'bad frame length {n}')
    return recv_exact(sock, n)


def send_frame(sock, frame):
    sock.sendall(struct.pack('>I', len(frame)) + frame)


def parse_req(frame):
    """返回 (dst_tester, src_guest, len, id_limit, session)，非 rx_req 返回 None。"""
    if len(frame) < 14 + HDR_REQ:
        return None
    if frame[12:14] != b'\x88\xb5':
        return None
    h = frame[14:]
    if h[0] != MAGIC or h[1] != VERSION or h[2] != STREAM or h[3] != OP_REQ:
        return None
    if struct.unpack_from('<H', h, 6)[0] != HDR_REQ:
        return None
    plen = struct.unpack_from('<H', h, 12)[0]
    id_limit = struct.unpack_from('<I', h, 16)[0]
    session = struct.unpack_from('<I', h, 20)[0]
    return frame[0:6], frame[6:12], plen, id_limit, session


def build_data_frame(dst, src, plen, session, seq):
    if plen < 14 + HDR_DATA:
        plen = 14 + HDR_DATA
    f = bytearray(plen)
    f[0:6] = dst
    f[6:12] = src
    f[12:14] = b'\x88\xb5'
    h = 14
    f[h + 0] = MAGIC
    f[h + 1] = VERSION
    f[h + 2] = STREAM
    f[h + 3] = OP_DATA
    struct.pack_into('<H', f, h + 4, 0)          # flags
    struct.pack_into('<H', f, h + 6, HDR_DATA)   # hdr_bytes
    struct.pack_into('<I', f, h + 8, session)
    struct.pack_into('<I', f, h + 12, seq)       # 以太偏移 26..29
    for i in range(h + HDR_DATA, plen):
        f[i] = 0x40 + (i & 0x3F)
    return bytes(f)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--listen', default='127.0.0.1:12345')
    ap.add_argument('--log', default=None)
    ap.add_argument('--timeout', type=float, default=60.0,
                    help='等 rx_req 的超时（秒）')
    ap.add_argument('--manual', nargs=3, metavar=('LIMIT', 'LEN', 'MAC'),
                    help='不等 rx_req，直接按参数发（rx_req 丢失时的兜底）')
    args = ap.parse_args()

    host, port = args.listen.rsplit(':', 1)
    port = int(port)
    fh = open(args.log, 'w') if args.log else None

    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind((host, port))
    srv.listen(1)
    log(fh, f'LISTENING {host}:{port}')

    srv.settimeout(args.timeout)
    try:
        conn, peer = srv.accept()
    except socket.timeout:
        log(fh, 'TIMEOUT waiting for QEMU connection')
        return 2
    conn.settimeout(1.0)
    log(fh, f'CONNECTED {peer}')

    manual = None
    if args.manual:
        limit = int(args.manual[0])
        plen = int(args.manual[1])
        dst = bytes.fromhex(args.manual[2].replace(':', ''))
        manual = (limit, plen, dst)

    deadline = time.time() + args.timeout
    pending = manual
    served = 0
    try:
        while time.time() < deadline:
            try:
                frame = recv_frame(conn)
            except socket.timeout:
                if pending is not None:
                    limit, plen, dst = pending
                    log(fh, f'MANUAL sending {limit} frames len={plen}')
                    for seq in range(limit):
                        send_frame(conn, build_data_frame(dst, TESTER_MAC, plen, 0, seq))
                    log(fh, f'SENT {limit} frames')
                    return 0
                # 不要因为一段空闲就退出：两个 RX 窗口之间还有 offline/online
                # 的 PHY 等待（秒级），rx_req 会晚到。只在总 deadline 收尾。
                continue

            if frame is None:
                log(fh, 'peer closed')
                break

            req = parse_req(frame)
            if req is None:
                log(fh, f'RX non-req ethertype=0x{frame[12]:02x}{frame[13]:02x} len={len(frame)}')
                continue

            dst, src, plen, limit, session = req
            log(fh, f'RX_REQ dst={dst.hex(":")} src={src.hex(":")} '
                    f'len={plen} limit={limit} session={session:#x}')
            if limit == 0 or limit > 64 * 1024 * 1024:
                log(fh, f'BAD id_limit={limit}')
                return 2

            # tester -> guest：目的用 guest 的源 MAC（单播），源用固定 tester MAC。
            for seq in range(limit):
                send_frame(conn, build_data_frame(src, TESTER_MAC, plen, session, seq))
            log(fh, f'SENT {limit} frames')
            served += 1

        log(fh, f'DEADLINE served={served} windows')
        return 0 if served > 0 else 2
    finally:
        try:
            conn.close()
        except OSError:
            pass
        srv.close()
        if fh is not None:
            fh.close()


if __name__ == '__main__':
    sys.exit(main())
