#!/usr/bin/env python3
# =============================================================================
# tmpfs_test_spdb.py —— `.tmt` 测试脚本的 SpDB 逐条驱动 runner
#
# 设计正本：Docs/SparrowOS_user_call/tmpfs_test_cmd_draft.md §6
#   · `.tmt` 每行一条 `tmpfs_test ...`，`#` 注释、空行跳过；
#   · `expect_err <n>` / `expect_ok` 是**下一行**的断言，不发给 SUT；
#   · `expect_leak_zero` 是**下一行**的断言：要求 TMPFS_TEST_LEAK 的所有
#     key=value 数值全为 0（缺失 marker 或任一非 0 → 失败）；
#   · `expect <var> == <value>` 断言 runner 变量（`hex:` 前缀按十六进制字节串比）；
#   · `-> name` 捕获本行 marker 的主值；
#   · 逐条 `spdb-run --strict --confirm=yes "<cmd>"`，解析四列 Tab 的 BODY；
#   · 失败即停，结束/失败时 best-effort 发一次 `tmpfs_test reset`。
#
# marker 协议（tmpfs_test_cmd_draft.md §5.6）：
#   TMPFS_TEST_OK / _FD <n> / _VAL <n> / _DATA <hex> / _STAT ... / _LEAK ...
#   TMPFS_TEST_DIRENT <name_hex> <ino> <off> <type>   getdents 的逐条记录
#   TMPFS_TEST_STAT key=value key=value ...  statfs 汇总；每个数值键另存为
#       runner 变量 `stat_<key>`（如 stat_blocks / stat_bfree），供紧跟的
#       `expect stat_bfree == N` 使用。非数值/坏格式字段静默忽略（日志行不判失败）。
#   TMPFS_TEST_ERR <正数 errno>            预期内的 syscall 错误（spdb-run 仍退出 0）
#   TMPFS_TEST_HARNESS_ERR <code> [n]      命令/夹具本身失败 → 立即失败
#
# DIRENT 归并：本条命令的所有 DIRENT 按出现顺序拼成 `namehex:ino:off:type`，
#   用 `;` 连接，存进变量（`dirent`）；`-> var` 的主值优先级
#   dirent > data > fd > val（getdents 行捕获的是条目串）。
#
# 退出码：0 全过 / 1 断言或命令失败 / 2 环境或参数错误（含 daemon 不可用）。
# 输出：每条命令一行 `PASS|FAIL <line_no> <cmd>`，末尾 `RESULT=...`。
#
# 纯标准库；不解析“人看的文本”，marker 是唯一接口。
# =============================================================================
import argparse
import os
import re
import shutil
import subprocess
import sys

# spdb-run 退出码（Tools/spdb/README.md §5）
RC_GAP = 6          # 缺口 / 截断（--strict）
RC_REBOOT = 7       # 轮次中 SUT 异常复位
RC_ENV = {2, 3, 4, 5}   # 参数/IPC 协议 / 链路 / 超时 / busy：环境问题，退出 2

EXIT_PASS = 0
EXIT_FAIL = 1
EXIT_ENV = 2

# BODY 里的 marker 必须行首；后面可带一个参数串。
MARKER_RE = re.compile(r'^(TMPFS_TEST_[A-Z0-9_]+)(?:[ \t]+(.*))?$')
# `-> name` 只能出现在行尾。
CAPTURE_RE = re.compile(r'\s*->\s*([A-Za-z_][A-Za-z0-9_]*)\s*$')


class EnvProblem(Exception):
    """环境/参数错误 → 退出 2。"""


class TestFailure(Exception):
    """断言/命令失败 → 退出 1。"""


def eprint(*args):
    print(*args, file=sys.stderr)


def parse_records(stdout):
    """stdout 四列 Tab（LEVEL SEQ WALL BODY）；只返回 (marker, 参数) 列表。

    非 marker 行直接忽略（人看的文本不是接口）。
    """
    markers = []
    for raw in stdout.splitlines():
        if not raw:
            continue
        cols = raw.split('\t', 3)
        if len(cols) != 4:
            continue
        body = cols[3].rstrip('\r')
        m = MARKER_RE.match(body)
        if m:
            markers.append((m.group(1), (m.group(2) or '').strip()))
    return markers


def collect_bodies(stdout):
    """失败取证：保留每条记录的 BODY 原文。"""
    bodies = []
    for raw in stdout.splitlines():
        cols = raw.split('\t', 3)
        if len(cols) == 4:
            bodies.append(cols[3].rstrip('\r'))
    return bodies


def substitute(line, variables):
    """替换 `$var` / `${var}`；未定义变量按失败处理（不静默留字面量）。"""
    out = []
    i = 0
    n = len(line)
    while i < n:
        c = line[i]
        if c != '$':
            out.append(c)
            i += 1
            continue
        j = i + 1
        if j < n and line[j] == '{':
            k = line.find('}', j + 1)
            if k < 0:
                raise TestFailure(f'unterminated ${{...}} in: {line}')
            name = line[j + 1:k]
            i = k + 1
        else:
            k = j
            while k < n and (line[k].isalnum() or line[k] == '_'):
                k += 1
            if k == j:
                out.append('$')
                i = j
                continue
            name = line[j:k]
            i = k
        if name not in variables:
            raise TestFailure(f'undefined variable ${name} in: {line}')
        out.append(variables[name])
    return ''.join(out)


def marker_values(markers):
    """把本行 marker 归并成 capture 可用的值。

    主值优先级：DIRENT（目录条目串）> DATA（读出的字节）> FD（open 的 fd）
    > VAL（数值）。这与 `.tmt` 的用法一致：`getdents -> de` 要的是条目串，
    `readhex -> data` 要的是字节，`lseek -> pos` 要的是数值，
    `open -> fd` 要的是 fd。

    DIRENT 的每条参数是 `<name_hex> <ino> <off> <type>`（空格分隔），
    这里按出现顺序转成 `namehex:ino:off:type` 并用 `;` 连接。
    """
    fd = None
    val = None
    data = None
    dirent = None
    err = None
    harness = None
    leak = None
    ok = False
    for name, arg in markers:
        if name == 'TMPFS_TEST_FD':
            if fd is None:
                fd = arg
        elif name == 'TMPFS_TEST_VAL':
            val = arg
        elif name == 'TMPFS_TEST_DATA':
            data = arg if data is None else data + arg
        elif name == 'TMPFS_TEST_DIRENT':
            ent = ':'.join(arg.split())
            dirent = ent if dirent is None else dirent + ';' + ent
        elif name == 'TMPFS_TEST_ERR':
            err = arg
        elif name == 'TMPFS_TEST_HARNESS_ERR':
            harness = arg if harness is None else f'{harness} {arg}'
        elif name == 'TMPFS_TEST_LEAK':
            leak = arg if leak is None else f'{leak} {arg}'
        elif name == 'TMPFS_TEST_OK':
            ok = True
    primary = (dirent if dirent is not None
               else (data if data is not None
                     else (fd if fd is not None else val)))
    return {
        'fd': fd, 'val': val, 'data': data, 'dirent': dirent,
        'err': err, 'harness': harness, 'leak': leak, 'ok': ok,
        'primary': primary,
    }


def leak_not_all_zero(arg):
    """解析 `TMPFS_TEST_LEAK` 的 `key=value` 列表。

    返回非 0 的条目描述列表；全部为 0 → 空列表。缺失/无法解析也按失败
    （返回一条说明），因为 `expect_leak_zero` 的前提就是 marker 必须存在。
    """
    if arg is None:
        return ['missing TMPFS_TEST_LEAK marker']
    pairs = arg.split()
    if not pairs:
        return ['TMPFS_TEST_LEAK carries no key=value fields']
    bad = []
    for tok in pairs:
        if '=' not in tok:
            bad.append(f'{tok} (not key=value)')
            continue
        key, value = tok.split('=', 1)
        if not re.fullmatch(r'-?[0-9]+', value):
            bad.append(f'{key}={value} (not an integer)')
            continue
        if int(value) != 0:
            bad.append(f'{key}={value}')
    return bad



def run_spdb(state, command):
    """发一条命令，返回 (rc, stdout, stderr, markers)。"""
    argv = [state['spdb_run'], '--strict', '--confirm=yes', command]
    env = dict(os.environ)
    if state['socket']:
        env['SPDB_SOCKET'] = state['socket']
    try:
        proc = subprocess.run(
            argv,
            capture_output=True,
            text=True,
            timeout=state['timeout'],
            env=env,
        )
    except subprocess.TimeoutExpired as exc:
        stdout = exc.stdout or ''
        if isinstance(stdout, bytes):
            stdout = stdout.decode('utf-8', 'replace')
        stderr = exc.stderr or ''
        if isinstance(stderr, bytes):
            stderr = stderr.decode('utf-8', 'replace')
        raise TestFailure(
            f'spdb-run timeout after {state["timeout"]}s\n'
            f'  stdout:\n{stdout}  stderr:\n{stderr}'
        )
    except OSError as exc:
        raise EnvProblem(f'cannot execute {state["spdb_run"]}: {exc}')

    markers = parse_records(proc.stdout)
    return proc.returncode, proc.stdout, proc.stderr, markers


def dump_failure(state, command, stdout, stderr, reason):
    print(f'FAIL {state["line_no"]} {command}')
    eprint(f'  reason: {reason}')
    bodies = collect_bodies(stdout)
    if bodies:
        eprint('  BODY:')
        for b in bodies:
            eprint(f'    {b}')
    else:
        eprint('  BODY: <no 4-column records>')
    if stderr.strip():
        eprint('  stderr:')
        for line in stderr.rstrip('\n').splitlines():
            eprint(f'    {line}')
    else:
        eprint('  stderr: <empty>')


def execute_command(state, command, pending):
    """执行一条命令并判定；失败抛 TestFailure。"""
    rc, stdout, stderr, markers = run_spdb(state, command)

    vals = marker_values(markers)

    # statfs 汇总：把所有数值键暴露成 `stat_<key>` 变量（STAT 不参与主值优先级）。
    # 解析失败/非数值一律跳过，不让日志行把整条命令判失败。
    for name, arg in markers:
        if name != 'TMPFS_TEST_STAT':
            continue
        for tok in arg.split():
            if '=' not in tok:
                continue
            key, value = tok.split('=', 1)
            if not re.fullmatch(r'-?[0-9]+', value):
                continue
            state['vars'][f'stat_{key}'] = value

    # 1) 链路级事件：缺口 / 复位 → 立即失败，不能当 TMPFS_TEST_ERR。
    if rc == RC_GAP:
        dump_failure(state, command, stdout, stderr,
                     'spdb-run exit 6 (gap/truncation; --strict)')
        raise TestFailure('spdb-run exit 6')
    if rc == RC_REBOOT:
        dump_failure(state, command, stdout, stderr,
                     'spdb-run exit 7 (SUT rebooted)')
        raise TestFailure('spdb-run exit 7')
    if rc in RC_ENV or (rc != 0 and rc != 1):
        raise EnvProblem(
            f'spdb-run exit {rc} on line {state["line_no"]}: {command}\n'
            f'  stderr: {stderr.strip()}'
        )

    # 2) HARNESS_ERR：命令本身没跑起来，立即失败。
    if vals['harness'] is not None:
        dump_failure(state, command, stdout, stderr,
                     f'TMPFS_TEST_HARNESS_ERR {vals["harness"]}')
        raise TestFailure('harness error')

    # 3) 没有 marker → 没有可判据。
    if not markers:
        dump_failure(state, command, stdout, stderr,
                     'no TMPFS_TEST_* marker in BODY')
        raise TestFailure('no marker')

    # 4) expect_err / expect_ok（作用于本行）。
    if pending['err'] is not None:
        want = pending['err']
        if vals['err'] is None:
            dump_failure(state, command, stdout, stderr,
                         f'expected TMPFS_TEST_ERR {want}, got no TMPFS_TEST_ERR')
            raise TestFailure('expect_err missing')
        got = vals['err'].split()[0] if vals['err'] else ''
        if got != str(want):
            dump_failure(state, command, stdout, stderr,
                         f'expected TMPFS_TEST_ERR {want}, got {got}')
            raise TestFailure('expect_err mismatch')
    elif pending['ok']:
        if not vals['ok']:
            dump_failure(state, command, stdout, stderr,
                         'expected TMPFS_TEST_OK')
            raise TestFailure('expect_ok missing')
    elif pending['leak']:
        bad = leak_not_all_zero(vals['leak'])
        if bad:
            actual = vals['leak'] if vals['leak'] is not None else '<no marker>'
            dump_failure(state, command, stdout, stderr,
                         f'expected TMPFS_TEST_LEAK all-zero, got: {actual}'
                         f'  [{"; ".join(bad)}]')
            raise TestFailure('expect_leak_zero failed')
    else:
        # 无断言时，ERR marker 视为意外失败（错误必须由 expect_err 认领）。
        if vals['err'] is not None:
            dump_failure(state, command, stdout, stderr,
                         f'unexpected TMPFS_TEST_ERR {vals["err"]} '
                         f'(no expect_err)')
            raise TestFailure('unexpected err')

    return vals


def do_expect(state, rest):
    """`expect <var> == <value>`（在 expect_err / expect_ok 之后判定）。"""
    if '==' not in rest:
        raise EnvProblem(f'bad expect directive (need "=="): {rest}')
    name, expected = rest.split('==', 1)
    name = name.strip()
    expected = expected.strip()

    if name not in state['vars']:
        print(f'FAIL {state["line_no"]} expect {rest}')
        eprint(f'  reason: variable ${name} not defined')
        raise TestFailure('expect undefined variable')

    actual = state['vars'][name]
    if expected.startswith('hex:'):
        want = expected[4:].strip().lower()
        ok = actual.strip().lower() == want
        shown = f'{actual!r} == hex:{want}'
    else:
        a = actual.strip()
        # 纯十进制两边按整数比，避免 "0" vs "00" 这类噪声。
        if re.fullmatch(r'-?[0-9]+', a) and re.fullmatch(r'-?[0-9]+', expected):
            ok = int(a) == int(expected)
        else:
            ok = a == expected
        shown = f'{actual!r} == {expected!r}'

    if not ok:
        print(f'FAIL {state["line_no"]} expect {rest}')
        eprint(f'  reason: {name} mismatch: {shown}')
        raise TestFailure('expect mismatch')


def best_effort_reset(state):
    """失败/结束时 best-effort 发一次 reset；不掩盖现场、不重复。"""
    command = 'tmpfs_test reset'
    try:
        env = dict(os.environ)
        if state['socket']:
            env['SPDB_SOCKET'] = state['socket']
        subprocess.run(
            [state['spdb_run'], '--strict', '--confirm=yes', command],
            capture_output=True,
            text=True,
            timeout=state['timeout'],
            env=env,
        )
    except Exception as exc:   # noqa: BLE001 —— 清理路径绝不抛
        eprint(f'  reset (best-effort) skipped: {exc}')


def load_tmt(path):
    try:
        with open(path, encoding='utf-8') as fh:
            return fh.readlines()
    except OSError as exc:
        raise EnvProblem(f'cannot read .tmt {path}: {exc}')


def run_tmt(state, path):
    lines = load_tmt(path)
    pending = {'err': None, 'ok': False, 'leak': False}

    for idx, raw in enumerate(lines, start=1):
        state['line_no'] = idx
        line = raw.strip()
        if not line or line.startswith('#'):
            continue

        # runner 指令：expect_err <n> [command]
        #   · 只写 `<n>`：断言作用于下一行命令；
        #   · 同写成 `<n> <command>`：断言 + 本条命令（doc §6.4 的写法）。
        m = re.match(r'^expect_err[ \t]+([0-9]+)(?:[ \t]+(.*))?$', line)
        if m:
            pending['err'] = int(m.group(1))
            pending['ok'] = False
            pending['leak'] = False
            if m.group(2) is None:
                continue
            line = m.group(2).strip()
        elif line == 'expect_ok':
            pending['ok'] = True
            pending['err'] = None
            pending['leak'] = False
            continue
        elif line.startswith('expect_ok '):
            pending['ok'] = True
            pending['err'] = None
            pending['leak'] = False
            line = line[len('expect_ok '):].strip()
        elif line == 'expect_leak_zero':
            pending['leak'] = True
            pending['err'] = None
            pending['ok'] = False
            continue
        elif line.startswith('expect_leak_zero '):
            pending['leak'] = True
            pending['err'] = None
            pending['ok'] = False
            line = line[len('expect_leak_zero '):].strip()

        # runner 指令：expect <var> == <value>
        if line.startswith('expect '):
            do_expect(state, line[len('expect '):])
            state['passed'] += 1
            print(f'PASS {idx} expect {line[len("expect "):]}')
            continue

        # 普通命令：抓 `-> name`，变量替换，补 `tmpfs_test` 前缀。
        capture = None
        m = CAPTURE_RE.search(line)
        if m:
            capture = m.group(1)
            line = line[:m.start()].rstrip()

        command = substitute(line, state['vars'])
        first = command.split(None, 1)[0] if command.strip() else ''
        if first != 'tmpfs_test':
            command = 'tmpfs_test ' + command

        try:
            vals = execute_command(state, command, pending)
        except TestFailure:
            state['failed'] += 1
            return False

        want_leak_zero = pending['leak']

        if capture is not None:
            value = vals['primary']
            if value is None:
                print(f'FAIL {idx} {command}')
                eprint(f'  reason: no capture marker '
                       f'(DIRENT/DATA/FD/VAL) for -> {capture}')
                state['failed'] += 1
                return False
            state['vars'][capture] = value

        pending['err'] = None
        pending['ok'] = False
        pending['leak'] = False
        state['passed'] += 1
        suffix = '  [expect_leak_zero]' if want_leak_zero else ''
        print(f'PASS {idx} {command}{suffix}')

    return True


def parse_args(argv):
    ap = argparse.ArgumentParser(
        description='Drive .tmt tests through spdb-run (tmpfs_test marker protocol).')
    ap.add_argument('--socket', default=None,
                    help='spdbd unix socket (default: $SPDB_SOCKET)')
    ap.add_argument('--spdb-run', default=None,
                    help='path to spdb-run (default: PATH lookup)')
    ap.add_argument('--timeout', type=int, default=30,
                    help='per-command timeout in seconds (default: 30)')
    ap.add_argument('tmt', nargs='+', help='.tmt test file(s)')
    return ap.parse_args(argv)


def main(argv):
    args = parse_args(argv)

    # 被 tee / CI 捕获时保持逐行输出，避免失败现场把 stderr 挤到最前面。
    try:
        sys.stdout.reconfigure(line_buffering=True)
    except (AttributeError, ValueError):
        pass

    socket = args.socket or os.environ.get('SPDB_SOCKET')
    spdb_run = args.spdb_run or shutil.which('spdb-run')
    if not spdb_run:
        eprint('tmpfs_test_spdb: spdb-run not found (use --spdb-run or PATH)')
        return EXIT_ENV
    if not os.path.isfile(spdb_run) or not os.access(spdb_run, os.X_OK):
        eprint(f'tmpfs_test_spdb: not an executable: {spdb_run}')
        return EXIT_ENV
    if args.timeout <= 0:
        eprint('tmpfs_test_spdb: --timeout must be positive')
        return EXIT_ENV

    for path in args.tmt:
        if not os.path.isfile(path):
            eprint(f'tmpfs_test_spdb: .tmt not found: {path}')
            return EXIT_ENV

    state = {
        'socket': socket,
        'spdb_run': spdb_run,
        'timeout': args.timeout,
        'vars': {},
        'passed': 0,
        'failed': 0,
        'line_no': 0,
    }

    ok = True
    try:
        for path in args.tmt:
            if not run_tmt(state, path):
                ok = False
                break
    except EnvProblem as exc:
        eprint(f'tmpfs_test_spdb: environment error: {exc}')
        best_effort_reset(state)
        print(f'RESULT=FAIL passed={state["passed"]} failed={state["failed"] + 1}')
        return EXIT_ENV
    except TestFailure as exc:
        eprint(f'tmpfs_test_spdb: test failure: {exc}')
        ok = False
        state['failed'] += 1

    best_effort_reset(state)

    result = 'PASS' if ok else 'FAIL'
    print(f'RESULT={result} passed={state["passed"]} failed={state["failed"]}')
    return EXIT_PASS if ok else EXIT_FAIL


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
