#!/usr/bin/env python3
"""hygiene-check/selftest.py — 用临时目录验证 check.py 各判定能正确报红/报绿。"""
import importlib.util
import os
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location("hygiene_check", HERE / "check.py")
hc = importlib.util.module_from_spec(spec)
spec.loader.exec_module(hc)


def write(root, rel, text="", mode=0o644):
    p = root / rel
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_text(text, encoding="utf-8")
    p.chmod(mode)
    return p


def main():
    with tempfile.TemporaryDirectory(prefix="hygiene-selftest-") as td:
        root = Path(td)
        (root / "src/arch/boot").mkdir(parents=True)
        # 干净样例里放物理内存枚举与 OS_utils 路径，确认新门禁不误伤
        write(root, "src/a.cpp", "// OS_KERNEL_DATA / OS_RESERVED_MEMORY / util/OS_utils.h\n")
        write(root, "src/arch/boot/check_point.inc")
        (root / "userland/0.1/apps/x").mkdir(parents=True)
        (root / "dev_tools/toolA").mkdir(parents=True)
        write(root, "dev_tools/README.md", "# index\n")
        write(root, "dev_tools/toolA/README.md", "# tool\n")
        write(root, "dev_tools/toolA/run.py", "#!/usr/bin/env python3\nprint(1)\n", 0o755)

        for name, fn in hc.CHECKS:
            rows = fn(root)
            assert rows == [], f"clean fixture failed {name}: {rows}"

        # 逐项注入违规，确认能抓出
        write(root, "src/CMakeFiles/x.o")
        assert hc.check_src_build_residue(root)
        write(root, "src/dup.inc")
        write(root, "src/x/dup.inc")
        assert any("dup.inc" in r for r in hc.check_src_inc_unique(root))
        (root / "userland/0.1/build").mkdir()
        assert hc.check_userland_no_build_dir(root)
        (root / "dev_tools/toolB").mkdir()
        assert any("toolB" in r for r in hc.check_devtools_readme(root))
        write(root, "dev_tools/toolA/bad.py", "def x(:\n", 0o644)
        assert hc.check_devtools_py_syntax(root)
        write(root, "dev_tools/toolA/noexec.sh", "#!/bin/sh\necho hi\n", 0o644)
        assert any("noexec.sh" in r for r in hc.check_devtools_shebang_exec(root))
        (root / "dev_tools/toolA/__pycache__").mkdir()
        assert hc.check_devtools_no_pycache(root)
        bad_path = "/mnt/" + "huge_data/x"
        write(root, "dev_tools/toolA/path.py", f'X = "{bad_path}"\n')
        assert hc.check_devtools_no_machine_path(root)
        write(root, "src/bad_kurd.cpp", "int f() { return KURD_t{}; }\n")
        assert any("bad_kurd.cpp" in r for r in hc.check_src_no_kurd(root))
        write(root, "src/legacy_os.cpp", "int x = OS_OUT_OF_MEMORY;\n")
        assert any("legacy_os.cpp" in r
                   for r in hc.check_src_no_legacy_error_defs(root))
        write(root, "src/os_error_definitions.h", "// legacy\n")
        assert any("os_error_definitions.h" in r
                   for r in hc.check_src_no_legacy_error_defs(root))

    print("hygiene-check selftest: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
