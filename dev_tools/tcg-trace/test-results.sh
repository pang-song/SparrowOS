#!/usr/bin/env bash
# 只用合成串口和停止原因；不构建镜像，不启动 QEMU / SpDB。
set -euo pipefail
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
source "$here/trace-result.sh"
base="${TMPDIR:-/tmp/opencode}"
mkdir -p "$base"
work=$(mktemp -d "$base/tcg-trace-test.XXXXXX")
trap 'rm -rf "$work"' EXIT
serial="$work/test.serial" trace="$work/test.trace" flag="$work/qmp-stop"
: >"$trace"
MODE=strict SKIP_NOISE_RE='known noise'
boot='##KSH_ABSENT##' ready='##KSH_READY##'
checks=0

check() {
  if [[ $2 != "$3" ]]; then
    printf 'FAIL %s: expected %s, got %s\n' "$1" "$2" "$3" >&2
    exit 1
  fi
  ((++checks))
}

# 参数：场景、预期 RESULT/退出码、停止原因、停止时实际命中、完整串口。
sample() {
  local result rc=0
  printf '%s' "$5" >"$serial"
  result=$(trace_classify "$3" "$4" "$serial" "$flag" "$trace" 4) || rc=$?
  check "$1" "$2" "$result/$rc"
}

sample boot       BOOT_OK/0    MATCH   "$boot"  "init $boot"
sample shell      KSHELL/0     MATCH   "$ready" "$ready"
sample timeout    HANG/10      TIMEOUT ''       ''
sample late       HANG/10      TIMEOUT ''       "$boot"
sample wrong-stop HANG/10      TIMEOUT ''       "$ready"
sample cap        SIZECAP/10   SIZECAP ''       "$boot"
sample exited     EARLY_EXIT/10 EXIT   ''       ''
sample exit-late  EARLY_EXIT/10 EXIT   ''       "$boot"
sample no-anchor  NO_ANCHOR/10 MATCH   'custom' 'custom'
sample missing    NO_ANCHOR/10 MATCH   "$boot"  ''
sample wrong-hit  WRONG_STOP/10 MATCH  "$boot"  "$ready"
sample conflict   CONFLICT/10  MATCH   "$boot"  "$boot$ready"
sample panic      PANIC/10     MATCH   'PANIC'  "PANIC $boot"
sample panic-late PANIC/10     MATCH   "$ready" "$ready"$'\r\nPANIC'
sample fault      FAULT/10     MAGICBP ''       "$boot"
sample wf         FAULT/10     MATCH   "$boot"  "$boot#WF#"
sample tb         FAULT/10     MATCH   "$boot"  "$boot#TB#"
sample sync-fail  SYNC_FAIL/10 MATCH   "$boot"  "$boot ##SYNC_PASS## ##SYNC_FAIL:err##"
sample sync-only  SYNC_PASS/10 MATCH   '##SYNC_PASS##' '##SYNC_PASS##'
sample noise      NOISE/10     MATCH   "$boot"  "$boot known noise"
sample mixed      PANIC/10     MATCH   "$boot"  "$boot PANIC known noise"
sample noisy-hang HANG/10      TIMEOUT ''       'known noise'
sample read-error READ_ERROR/2 READ_ERROR ''    "$boot"
: >"$flag"
sample qmp-late   FAULT/10     MATCH   "$boot"  "$boot"
rm "$flag"
printf '1234' >"$trace"
sample cap-late   SIZECAP/10   MATCH   "$boot"  "$boot"
: >"$trace"

printf 'custom %s\n' "$boot" >"$serial"
hit=$(trace_first_match "custom|$boot" "$serial")
check first-match custom "$hit"
sample later-anchor WRONG_STOP/10 MATCH "$hit" "custom $boot"
printf '\0%s\r\n' "$ready" >"$serial"
check binary-serial "$ready" "$(trace_first_match "PANIC|$ready" "$serial")"

MODE=forensic
sample observe-ok    BOOT_OK/0 MATCH "$boot" "$boot"
sample observe-other NO_ANCHOR/11 MATCH 'stop' 'stop'
sample observe-noise NOISE/11  MATCH "$boot" "$boot known noise"
sample observe-mixed PANIC/11  MATCH 'PANIC' 'PANIC known noise'
sample observe-panic PANIC/10  MATCH 'PANIC' 'PANIC'

# 复用启动器的批次控制，只替换真正启动 VM 的 run_one。
run_one() {
  seen+="$1 "
  return "${codes[index++]}"
}
batch() {
  local expected=$1 seen='' index=0 rc=0
  shift
  local codes=("$@")
  trace_repeat t "$#" >/dev/null || rc=$?
  check "repeat $*" "$expected" "$rc ${seen% }"
}
batch '0 t' 0
batch '0 t1 t2' 0 0
batch '10 t1' 10 0
batch '11 t1 t2' 11 0
batch '10 t1 t2' 11 10 0
batch '2 t1 t2' 0 2 0

echo "PASS: $checks offline checks"
