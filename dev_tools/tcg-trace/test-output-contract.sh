#!/usr/bin/env bash
# TST-07: run-ci.sh / tcg-trace.sh 结果行的离线解析契约（不启动 QEMU / SpDB）。
set -euo pipefail
checks=0

check() {
  if [[ $2 != "$3" ]]; then
    printf 'FAIL %s: expected %s, got %s\n' "$1" "$2" "$3" >&2
    exit 1
  fi
  ((++checks))
}

# run-ci PASS 没有 REASON 字段；tcg-trace 成功必须同时 RESULT=BOOT_OK/KSHELL 与 REASON=MATCH。
# 两个解析器都核对退出码与 RESULT 同向；缺字段、虚构 REASON=MATCH 一律拒绝。
parse_trace_contract() {
  local line=$1 status=$2
  local re='^TAG=([^ ]+) RESULT=([A-Z_]+) REASON=([A-Z_]+) ELAPSED=([0-9]+s) TRACE=([^ ]+) LINES=([0-9]+) SERIAL=([^ ]+) VMCORE=([^ ]+) CORE=([^ ]+)$'
  if [[ ! $line =~ $re ]]; then echo REJECT; return; fi
  local result=${BASH_REMATCH[2]} reason=${BASH_REMATCH[3]}
  case "$result:$reason:$status" in
    BOOT_OK:MATCH:0|KSHELL:MATCH:0) echo PASS;;
    BOOT_OK:*|KSHELL:*) echo REJECT;;
    *:READ_ERROR:2) echo ERROR;;
    *:READ_ERROR:*) echo REJECT;;
    *:*:10) echo FAIL;;
    *) echo REJECT;;
  esac
}
parse_run_ci_contract() {
  local line=$1 status=$2
  local pass_re='^RESULT=PASS ACCEL=(tcg|kvm) CMDS=(.+) OUTDIR=([^ ]+)$'
  local fail_re='^RESULT=FAIL ACCEL=(tcg|kvm) REASON=(.+) CMDS=(.+) OUTDIR=([^ ]+)$'
  if [[ $line =~ $pass_re ]]; then
    if (( status == 0 )); then echo PASS; else echo REJECT; fi
  elif [[ $line =~ $fail_re ]]; then
    if (( status == 1 )); then echo FAIL; else echo REJECT; fi
  else echo REJECT; fi
}
contract() {
  local label=$1 expected=$2 actual
  shift 2
  actual=$("$@")
  check "$label" "$expected" "$actual"
}
trace_line() {
  printf 'TAG=s RESULT=%s REASON=%s ELAPSED=1s TRACE=1M LINES=42 SERIAL=/tmp/s VMCORE=- CORE=-' "$1" "$2"
}

contract tcg-success PASS parse_trace_contract "$(trace_line BOOT_OK MATCH)" 0
contract tcg-shell-success PASS parse_trace_contract "$(trace_line KSHELL MATCH)" 0
contract tcg-timeout-mixed REJECT parse_trace_contract "$(trace_line BOOT_OK TIMEOUT)" 0
contract tcg-failure FAIL parse_trace_contract "$(trace_line PANIC MATCH)" 10
contract tcg-success-bad-status REJECT parse_trace_contract "$(trace_line BOOT_OK MATCH)" 10
contract tcg-failure-zero-status REJECT parse_trace_contract "$(trace_line PANIC MATCH)" 0
contract tcg-read-error ERROR parse_trace_contract "$(trace_line READ_ERROR READ_ERROR)" 2
contract tcg-missing-field REJECT parse_trace_contract \
  "$(trace_line BOOT_OK MATCH | sed 's/ CORE=-//')" 0
contract tcg-empty REJECT parse_trace_contract '' 2

run_pass='RESULT=PASS ACCEL=tcg CMDS=meminfo OUTDIR=/tmp/run-ci'
run_multi='RESULT=PASS ACCEL=kvm CMDS=meminfo ls / OUTDIR=/tmp/run-ci'
run_fail='RESULT=FAIL ACCEL=tcg REASON=command failed: ls / CMDS=meminfo OUTDIR=/tmp/run-ci'
contract run-ci-pass PASS parse_run_ci_contract "$run_pass" 0
contract run-ci-multi PASS parse_run_ci_contract "$run_multi" 0
contract run-ci-fail FAIL parse_run_ci_contract "$run_fail" 1
contract run-ci-fail-status REJECT parse_run_ci_contract "$run_fail" 0
contract run-ci-pass-status REJECT parse_run_ci_contract "$run_pass" 1
contract run-ci-env-status REJECT parse_run_ci_contract "$run_fail" 2
contract run-ci-empty REJECT parse_run_ci_contract '' 2
contract run-ci-missing-field REJECT parse_run_ci_contract 'RESULT=PASS ACCEL=tcg CMDS=meminfo' 0
contract run-ci-fake-match REJECT parse_run_ci_contract \
  'RESULT=PASS ACCEL=tcg REASON=MATCH CMDS=meminfo OUTDIR=/tmp/run-ci' 0
contract run-ci-missing-reason REJECT parse_run_ci_contract \
  'RESULT=FAIL ACCEL=tcg CMDS=meminfo OUTDIR=/tmp/run-ci' 1

echo "PASS: $checks offline checks"
