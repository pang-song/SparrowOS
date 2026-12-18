#!/usr/bin/env bash
# =============================================================================
# run.sh —— postmortem 唯一入口
#
#   契约：Docs/Postmortem/postmortem_automation_draft.md §2 / §3
#   产物：<out>/facts.json、<out>/meta.json、<out>/stages/stageN.json、
#         <out>/report.md —— 每份 dump 一个目录，可 diff、可复跑。
#
# 用法:
#   ./run.sh <dump.vmcore> [选项]
#     --elf PATH          候选 kernel.elf（给了才做镜像身份对账）
#     --out DIR           输出目录（默认 out/<dump 文件名去后缀>）
#     --stage LIST        只跑这些阶段，逗号分隔（当前：0,2,1,3,4）
#     --all               跑全部已实现阶段（当前：0,2,1,3,4）
#     --allow-mismatch    镜像未验明仍放行 gate B（报告打水印）
#     --no-build          不自动构建（默认缺二进制时 cmake 构建一次）
#     --quiet             少打印
#
# 退出码：0 = 报告已生成（结论在 JSON/MD 里，不在退出码里）
#         2 = 用法 / IO / 构建失败
# =============================================================================
set -uo pipefail

SELF_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SELF_DIR/../.." && pwd)"
BUILD_DIR="${PM_BUILD_DIR:-$ROOT/build-postmortem}"
PM_DUMP="$BUILD_DIR/pm-dump"

DUMP=""
ELF=""
OUT=""
STAGES="0,2,1,3,4"
ALL=0
ALLOW_MISMATCH=0
DO_BUILD=1
QUIET=0

die() { echo "run.sh: $*" >&2; exit 2; }
say() { [ "$QUIET" -eq 1 ] || echo "$*"; }

while [ $# -gt 0 ]; do
    case "$1" in
        --elf)            ELF="${2:-}"; shift 2 ;;
        --out)            OUT="${2:-}"; shift 2 ;;
        --stage)          STAGES="${2:-}"; shift 2 ;;
        --all)            ALL=1; shift ;;
        --allow-mismatch) ALLOW_MISMATCH=1; shift ;;
        --no-build)       DO_BUILD=0; shift ;;
        --quiet|-q)       QUIET=1; shift ;;
        -h|--help)        sed -n '2,20p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
        -*)               die "未知选项 $1（--help 查看用法）" ;;
        *)                [ -z "$DUMP" ] || die "多余的参数 $1"; DUMP="$1"; shift ;;
    esac
done

[ -n "$DUMP" ] || die "缺少输入文件（--help 查看用法）"
[ -f "$DUMP" ] || die "找不到 $DUMP"
if [ -n "$ELF" ]; then
    [ -f "$ELF" ] || die "找不到 --elf $ELF"
    ELF="$(readlink -f "$ELF")"      # 绝对路径：后面要交给 addr2line / pm-dump
fi

if [ -z "$OUT" ]; then
    stem="$(basename "$DUMP")"
    stem="${stem%.vmcore}"
    stem="${stem%.core}"
    OUT="$ROOT/out/$stem"
fi
mkdir -p "$OUT/stages" || die "建不了输出目录 $OUT"

# ── 构建（缺二进制或源码更新时做一次；工具是宿主的，不进内核构建） ──
STALE=0
if [ -x "$PM_DUMP" ] && [ "$SELF_DIR/pm-dump.cpp" -nt "$PM_DUMP" ]; then STALE=1; fi
if { [ ! -x "$PM_DUMP" ] || [ "$STALE" -eq 1 ]; } && [ "$DO_BUILD" -eq 1 ]; then
    say "run.sh: 构建 dev_tools/postmortem → $BUILD_DIR"
    cmake -S "$SELF_DIR" -B "$BUILD_DIR" -DCMAKE_BUILD_TYPE=Release >/dev/null || die "cmake 配置失败"
    cmake --build "$BUILD_DIR" -j >/dev/null || die "构建失败"
fi
[ -x "$PM_DUMP" ] || die "缺少 $PM_DUMP（去掉 --no-build 或手动 cmake --build $BUILD_DIR）"

# ── meta：输入指纹 + 完整命令行（可复跑的第一现场） ──
python3 - "$OUT/meta.json" "$DUMP" "$ELF" "$*" <<'PY' || die "写 meta.json 失败"
import json, os, sys, datetime
out, dump, elf, cmd = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4]
st = os.stat(dump)
json.dump({
    "dump": os.path.abspath(dump),
    "dump_bytes": st.st_size,
    "dump_mtime": datetime.datetime.fromtimestamp(st.st_mtime).isoformat(),
    "elf": os.path.abspath(elf) if elf else None,
    "argv": cmd,
    "tool": {"name": "postmortem/run.sh", "version": "0.1.0"},
    "generated": datetime.datetime.now(datetime.timezone.utc).isoformat(),
}, open(out, "w"), ensure_ascii=False, indent=2)
PY

# ── stage 0：读事实 ──
say "run.sh: pm-dump → $OUT/facts.json"
mm_flag=""
[ "$ALLOW_MISMATCH" -eq 1 ] && mm_flag="--allow-mismatch"
if [ -n "$ELF" ]; then
    "$PM_DUMP" "$DUMP" --elf "$ELF" --json "$OUT/facts.json" $mm_flag || die "pm-dump 失败"
else
    "$PM_DUMP" "$DUMP" --json "$OUT/facts.json" $mm_flag || die "pm-dump 失败"
fi

want_stage() {
    if [ "$ALL" -eq 1 ]; then return 0; fi
    case ",$STAGES," in *",$1,"*) return 0 ;; *) return 1 ;; esac
}

if want_stage 0; then
    extra=""
    [ "$ALLOW_MISMATCH" -eq 1 ] && extra="--allow-mismatch"
    python3 "$SELF_DIR/stage_0.py" "$OUT/facts.json" \
        --out "$OUT/stages/stage0.json" $extra || die "stage 0 失败"
fi

if want_stage 2; then
    python3 "$SELF_DIR/stage_2.py" "$OUT/facts.json" \
        --out "$OUT/stages/stage2.json" || die "stage 2 失败"
fi

if want_stage 3; then
    python3 "$SELF_DIR/stage_3.py" "$OUT/facts.json" \
        --out "$OUT/stages/stage3.json" || die "stage 3 失败"
fi

if want_stage 4; then
    python3 "$SELF_DIR/stage_4.py" "$OUT/facts.json" \
        --out "$OUT/stages/stage4.json" || die "stage 4 失败"
fi

if want_stage 1; then
    [ -f "$OUT/stages/stage0.json" ] || die "stage 1 需要 stage 0 的 gate 结论（先跑 --stage 0）"
    python3 "$SELF_DIR/stage_1.py" --facts "$OUT/facts.json" \
        --stage0 "$OUT/stages/stage0.json" --elf "$ELF" --out-dir "$OUT" \
        || die "stage 1 失败"
fi

# ── 渲染（总是渲染：哪怕只有 stage 0，也要有一份可贴的报告骨架） ──
python3 "$SELF_DIR/render.py" --out-dir "$OUT" || die "render 失败"
say "run.sh: 完成 → $OUT"
