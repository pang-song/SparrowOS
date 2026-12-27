# scripts/run/tcg-trace.sh 与离线回归共用。由调用方开启 pipefail。

# grep -m1 限制行数，-o 仍可能返回同一行的多次命中；只记触发停止的第一项。
trace_first_match() {
  local hits
  hits=$(grep -aEom1 -- "$1" "$2") || return $?
  printf '%s' "${hits%%$'\n'*}"
}

# REASON 来自轮询，之后的串口输出只能否决启动，不能把一次无关的停点补成成功。
# 输出 RESULT，返回本轮退出码；过滤影响取证连跑和转储，不覆盖故障证据。
trace_classify() {
  local reason=$1 hit=$2 ser=$3 flag=$4 tr=$5 cap=$6
  local markers size rc noise=0 res
  if [[ $reason == READ_ERROR ]]; then echo READ_ERROR; return 2; fi
  markers=$(LC_ALL=C grep -aoE 'PANIC|#WF#|#TB#|##SYNC_FAIL|##SYNC_PASS##|##KSH_ABSENT##|##KSH_READY##' \
            -- "$ser" | sort -u)
  rc=$?
  if (( rc > 1 )); then echo READ_ERROR; return 2; fi
  size=$(stat -c %s -- "$tr") || { echo READ_ERROR; return 2; }
  if [[ -n $SKIP_NOISE_RE ]]; then
    grep -aE -- "$SKIP_NOISE_RE" "$ser" >/dev/null
    case $? in 0) noise=1;; 1) ;; *) echo READ_ERROR; return 2;; esac
  fi

  if [[ $reason == MAGICBP || -e $flag || $markers == *'#WF#'* || $markers == *'#TB#'* ]]; then res=FAULT
  elif [[ $markers == *PANIC* ]]; then res=PANIC
  elif [[ $markers == *'##SYNC_FAIL'* ]]; then res=SYNC_FAIL
  elif [[ $reason == TIMEOUT ]]; then res=HANG
  elif [[ $reason == SIZECAP || $size -ge $cap ]]; then res=SIZECAP
  elif [[ $reason == EXIT ]]; then res=EARLY_EXIT
  elif (( noise )); then res=NOISE
  elif [[ $markers == *'##KSH_ABSENT##'* && $markers == *'##KSH_READY##'* ]]; then res=CONFLICT
  elif [[ $markers == *'##SYNC_PASS##'* ]]; then res=SYNC_PASS
  elif [[ $markers != *'##KSH_ABSENT##'* && $markers != *'##KSH_READY##'* ]]; then res=NO_ANCHOR
  elif [[ $reason == MATCH && $hit == '##KSH_ABSENT##' && $markers == *"$hit"* ]]; then res=BOOT_OK
  elif [[ $reason == MATCH && $hit == '##KSH_READY##' && $markers == *"$hit"* ]]; then res=KSHELL
  else res=WRONG_STOP
  fi

  echo "$res"
  case $res in BOOT_OK|KSHELL) return 0;; esac
  if [[ $MODE == forensic ]]; then
    if (( noise )); then return 11; fi
    case $res in NO_ANCHOR|WRONG_STOP|EARLY_EXIT) return 11;; esac
  fi
  return 10
}

# 一轮非目标样本不能被后面的正常轮冲掉。装盘失败等环境错误原样上抛。
trace_repeat() {
  local tag=$1 count=$2 i sample suffix rc skipped=0
  for ((i=1; i<=count; ++i)); do
    suffix=''
    if (( count > 1 )); then printf -v suffix '%0*d' "${#count}" "$i"; fi
    sample=$tag$suffix
    run_one "$sample"
    rc=$?
    case $rc in
      0) ;;
      11) skipped=11;;
      10) echo ">>> 抓到样本: $sample"; return 10;;
      *) return "$rc";;
    esac
  done
  return "$skipped"
}
