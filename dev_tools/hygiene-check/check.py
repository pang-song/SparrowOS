#!/usr/bin/env python3
# =============================================================================
# hygiene-check/check.py — 仓库卫生客观指标常驻检查
#
# 设计方 2026-12-19 拍板：草案 Docs/code_hygiene_review_draft.md §4.4 中
# 可机器判定的客观指标落成常驻脚本；不检查主观风格。
#
# 检查项（全部只读，不修改工作树）:
#   src-build-residue       src/ 内不得残留 CMake/Make 中间产物
#   src-inc-unique          src/ 下 *.inc 同名不得多份
#   userland-no-build-dir   userland/ 源码树内不得有 build/ 产物目录
#   devtools-readme         每个工具目录有 README.md，且 dev_tools/README.md 存在
#   devtools-py-syntax      dev_tools 下 .py 可被 compile() 语法检查
#   devtools-shebang-exec   带 shebang 的 .py/.sh 必须有可执行位
#   devtools-no-pycache     dev_tools 下无 __pycache__ / *.pyc
#   devtools-no-machine-path 脚本源码内不得硬编码机器专属绝对路径
#   src-no-kurd            src/ 下 *.h/*.cpp 大小写不敏感不得出现 kurd（退役门禁）
#   src-no-legacy-error-defs src/ 不得再出现 os_error_definitions 文件/引用与旧 OS_* 自造错误码
#
# 用法: dev_tools/hygiene-check/check.py [--root <repo-root>]
# 退出码: 0 全通过 / 1 有失败项
# =============================================================================
import argparse
import os
import re
import sys
from pathlib import Path

RESIDUE_DIR_NAMES = {"CMakeFiles"}
RESIDUE_FILE_NAMES = {"Makefile", "cmake_install.cmake"}
RESIDUE_SUFFIXES = (".o", ".o.d")
MACHINE_PATH_MARKERS = ("/mnt/" + "huge_data", "/ho" + "me/")

# 旧世界（已删除的 abi/os_error_definitions.h）自造错误码宏清单：
# 只钉旧错误树专属名字，绝不误伤物理内存枚举 OS_KERNEL_* / OS_RESERVED_MEMORY
# 与路径 OS_utils。
LEGACY_OS_ERROR_MACROS = (
    "OS_SUCCESS", "OS_ERROR_BASE", "OS_OUT_OF_MEMORY", "OS_OUT_OF_RESOURCE",
    "OS_INVALID_PARAMETER", "OS_INVALID_ADDRESS", "OS_INVALID_HANDLE",
    "OS_INVALID_OPERATION", "OS_INVALID_FILE_NAME", "OS_INVALID_FILE_TYPE",
    "OS_INVALID_FILE_SIZE", "OS_INVALID_FILE_MODE", "OS_INVALID_FILE_ACCESS",
    "OS_INVALID_FILE_POSITION", "OS_INVALID_FILE_ATTRIBUTE",
    "OS_INVALID_FILE_TIME", "OS_INVALID_FILE_PATH", "OS_OUT_OF_RANGE",
    "OS_NOT_EXIST", "OS_BAD_FUNCTION", "OS_MEMRY_ALLOCATE_FALT",
    "OS_TARGET_BUSY", "OS_NOT_SUPPORT", "OS_FILE_SYSTEM_DAMAGED",
    "OS_FILE_NOT_FOUND", "OS_INSUFFICIENT_STORAGE_SPACE",
    "OS_PERMISSON_DENIED", "OS_UNREACHABLE_CODE", "OS_TRY_LOCK_FAIL",
    "OS_INVALID_LOCK_MODE", "OS_HEAP_OBJ_EXCEPTION", "OS_HEAP_OBJ_DESTROYED",
    "OS_INHEAP_NOT_ENOUGH_MEMORY", "OS_FAIL_PAGE_ALLOC", "OS_MMIO_REGIST_FAIL",
    "OS_PAGE_STATE_ERROR", "OS_PAGE_REFCOUNT_NONZERO",
    "OS_PAGE_MAPCOUNT_NONZERO", "OS_NOT_SUPPORTED", "OS_RESOURCE_CONFILICT",
    "OS_RERELEASE_ERROR", "OS_PGTB_FREE_VALIDATION_FAIL", "OS_SIZE_TO_LARGE",
    "OS_MEMORY_FREE_FAULT", "OS_ACPI_NOT_FOUNED", "OS_EARLY_RETURN",
)
LEGACY_OS_ERROR_RE = re.compile(
    r"\b(?:" + "|".join(re.escape(x) for x in LEGACY_OS_ERROR_MACROS) + r")\b"
)


def check_src_build_residue(root):
    bad = []
    src = root / "src"
    if not src.is_dir():
        return ["missing src/"]
    for dirpath, dirnames, filenames in os.walk(src):
        for d in list(dirnames):
            if d in RESIDUE_DIR_NAMES:
                bad.append(str((Path(dirpath) / d).relative_to(root)) + "/")
                dirnames.remove(d)
        for f in filenames:
            if f in RESIDUE_FILE_NAMES or f.endswith(RESIDUE_SUFFIXES):
                bad.append(str((Path(dirpath) / f).relative_to(root)))
    return sorted(bad)


def check_src_inc_unique(root):
    seen = {}
    src = root / "src"
    if not src.is_dir():
        return ["missing src/"]
    for p in src.rglob("*.inc"):
        seen.setdefault(p.name, []).append(str(p.relative_to(root)))
    bad = []
    for name, paths in sorted(seen.items()):
        if len(paths) > 1:
            bad.append(f"{name}: " + ", ".join(sorted(paths)))
    return bad


def check_userland_no_build_dir(root):
    bad = []
    ul = root / "userland"
    if not ul.is_dir():
        return ["missing userland/"]
    for dirpath, dirnames, _ in os.walk(ul):
        for d in list(dirnames):
            if d == "build":
                bad.append(str((Path(dirpath) / d).relative_to(root)) + "/")
                dirnames.remove(d)
    return sorted(bad)


def check_devtools_readme(root):
    bad = []
    dt = root / "dev_tools"
    if not dt.is_dir():
        return ["missing dev_tools/"]
    if not (dt / "README.md").is_file():
        bad.append("dev_tools/README.md missing")
    for d in sorted(p for p in dt.iterdir() if p.is_dir()):
        if not (d / "README.md").is_file():
            bad.append(f"{d.relative_to(root)}/README.md missing")
    return bad


def check_devtools_py_syntax(root):
    bad = []
    dt = root / "dev_tools"
    if not dt.is_dir():
        return ["missing dev_tools/"]
    for p in sorted(dt.rglob("*.py")):
        try:
            src = p.read_text(encoding="utf-8")
            compile(src, str(p), "exec")
        except SyntaxError as e:
            bad.append(f"{p.relative_to(root)}: {e.msg} (line {e.lineno})")
        except OSError as e:
            bad.append(f"{p.relative_to(root)}: {e}")
    return bad


def check_devtools_shebang_exec(root):
    bad = []
    dt = root / "dev_tools"
    if not dt.is_dir():
        return ["missing dev_tools/"]
    for p in sorted(list(dt.rglob("*.py")) + list(dt.rglob("*.sh"))):
        try:
            with p.open("rb") as fh:
                first = fh.readline()
        except OSError as e:
            bad.append(f"{p.relative_to(root)}: {e}")
            continue
        if first.startswith(b"#!") and not (p.stat().st_mode & 0o111):
            bad.append(f"{p.relative_to(root)}: has shebang but no exec bit")
    return bad


def check_devtools_no_pycache(root):
    bad = []
    dt = root / "dev_tools"
    if not dt.is_dir():
        return ["missing dev_tools/"]
    for dirpath, dirnames, filenames in os.walk(dt):
        for d in list(dirnames):
            if d == "__pycache__":
                bad.append(str((Path(dirpath) / d).relative_to(root)) + "/")
                dirnames.remove(d)
        for f in filenames:
            if f.endswith(".pyc"):
                bad.append(str((Path(dirpath) / f).relative_to(root)))
    return sorted(bad)


def check_devtools_no_machine_path(root):
    bad = []
    dt = root / "dev_tools"
    if not dt.is_dir():
        return ["missing dev_tools/"]
    exts = {".py", ".sh", ".cpp", ".c", ".hpp", ".h"}
    for p in sorted(dt.rglob("*")):
        if not p.is_file() or p.suffix not in exts:
            continue
        try:
            lines = p.read_text(encoding="utf-8", errors="ignore").splitlines()
        except OSError:
            continue
        for lineno, line in enumerate(lines, 1):
            for marker in MACHINE_PATH_MARKERS:
                if marker in line:
                    bad.append(f"{p.relative_to(root)}:{lineno}: {marker}")
    return bad


def _iter_src_cpp(root):
    src = root / "src"
    if not src.is_dir():
        return
    for p in sorted(src.rglob("*")):
        if p.is_file() and p.suffix in (".h", ".cpp"):
            yield p


def check_src_no_kurd(root):
    bad = []
    for p in _iter_src_cpp(root):
        try:
            lines = p.read_text(encoding="utf-8", errors="ignore").splitlines()
        except OSError:
            continue
        for lineno, line in enumerate(lines, 1):
            if "kurd" in line.lower():
                bad.append(f"{p.relative_to(root)}:{lineno}: {line.strip()[:80]}")
    return bad


def check_src_no_legacy_error_defs(root):
    bad = []
    src = root / "src"
    if not src.is_dir():
        return ["missing src/"]
    for p in sorted(src.rglob("*")):
        if p.is_file() and "os_error_definitions" in p.name:
            bad.append(str(p.relative_to(root)))
    for p in _iter_src_cpp(root):
        try:
            lines = p.read_text(encoding="utf-8", errors="ignore").splitlines()
        except OSError:
            continue
        for lineno, line in enumerate(lines, 1):
            if "os_error_definitions" in line:
                bad.append(f"{p.relative_to(root)}:{lineno}: os_error_definitions reference")
                continue
            m = LEGACY_OS_ERROR_RE.search(line)
            if m:
                bad.append(f"{p.relative_to(root)}:{lineno}: {m.group(0)}")
    return bad


CHECKS = [
    ("src-build-residue", check_src_build_residue),
    ("src-inc-unique", check_src_inc_unique),
    ("userland-no-build-dir", check_userland_no_build_dir),
    ("devtools-readme", check_devtools_readme),
    ("devtools-py-syntax", check_devtools_py_syntax),
    ("devtools-shebang-exec", check_devtools_shebang_exec),
    ("devtools-no-pycache", check_devtools_no_pycache),
    ("devtools-no-machine-path", check_devtools_no_machine_path),
    ("src-no-kurd", check_src_no_kurd),
    ("src-no-legacy-error-defs", check_src_no_legacy_error_defs),
]


def main(argv=None):
    ap = argparse.ArgumentParser(description="SparrowOS repo hygiene objective checks")
    ap.add_argument("--root", default=str(Path(__file__).resolve().parents[2]),
                    help="repo root (default: inferred from this script location)")
    args = ap.parse_args(argv)
    root = Path(args.root).resolve()
    failed = 0
    for name, fn in CHECKS:
        try:
            rows = fn(root)
        except Exception as e:  # noqa: BLE001 - 检查器自身异常按失败处理
            rows = [f"check crashed: {e!r}"]
        if rows:
            failed += 1
            print(f"[FAIL] {name}: {len(rows)} violation(s)")
            for r in rows[:20]:
                print(f"       {r}")
            if len(rows) > 20:
                print(f"       ... ({len(rows) - 20} more)")
        else:
            print(f"[PASS] {name}")
    print("HYGIENE " + ("PASS" if failed == 0 else f"FAIL checks={failed}"))
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
