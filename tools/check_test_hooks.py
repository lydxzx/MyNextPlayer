#!/usr/bin/env python3
"""校验源码中的 MNP_* 环境变量都在公开开关表或测试钩子表登记。"""
import argparse
from contextlib import redirect_stdout
from io import StringIO
import os
from pathlib import Path
import re
import tempfile

ROOT = Path(__file__).resolve().parent.parent
PAT = re.compile(r'"(MNP_[A-Z0-9_]+)"')


def code_hooks(root):
    found = {}
    for base in ("src", "include"):
        for dp, _, fs in os.walk(root / base):
            for f in fs:
                if not f.endswith((".cpp", ".c", ".h")):
                    continue
                p = Path(dp) / f
                try:
                    lines = p.read_text(encoding="utf-8", errors="ignore").splitlines()
                except OSError:
                    continue
                for n, line in enumerate(lines, 1):
                    for m in PAT.finditer(line):
                        found.setdefault(m.group(1), f"{p.relative_to(root)}:{n}")
    return found


def doc_hooks(path):
    try:
        text = path.read_text(encoding="utf-8")
    except OSError:
        return set()
    return set(re.findall(r'`(MNP_[A-Z0-9_]+)`', text))


def check_root(root):
    hooks = code_hooks(root)
    public = doc_hooks(root / "docs" / "SWITCHES.md")
    tests = doc_hooks(root / "tests" / "TEST_HOOKS.md")
    documented = public | tests
    missing = sorted(set(hooks) - documented)
    print(f"TEST_HOOKS|code={len(hooks)} public={len(public)} tests={len(tests)}")
    for name in missing:
        print(f"TEST_HOOKS|MISSING|{name}|{hooks[name]}")
    extra = sorted(tests - set(hooks))
    if extra:
        print("TEST_HOOKS|NOTE|doc-only (tests/ 或门禁脚本侧使用): " + ", ".join(extra))
    if missing:
        print("TEST_HOOKS|FAIL|未登记的 MNP_* 环境变量见上")
        return 1
    print("TEST_HOOKS|OK")
    return 0


def selftest():
    with tempfile.TemporaryDirectory(prefix="mnp_test_hooks_selftest_") as tmp:
        root = Path(tmp)
        (root / "docs").mkdir()
        (root / "tests").mkdir()
        (root / "src").mkdir()
        (root / "docs" / "SWITCHES.md").write_text(
            "`MNP_SELFTEST_GOOD`\n", encoding="utf-8")
        (root / "tests" / "TEST_HOOKS.md").write_text("", encoding="utf-8")
        (root / "src" / "good.cpp").write_text(
            'const char* hook = "MNP_SELFTEST_GOOD";\n', encoding="utf-8")

        good_out = StringIO()
        with redirect_stdout(good_out):
            good_rc = check_root(root)

        (root / "src" / "bad.cpp").write_text(
            'const char* hook = "MNP_SELFTEST_BAD";\n', encoding="utf-8")
        bad_out = StringIO()
        with redirect_stdout(bad_out):
            bad_rc = check_root(root)

        ok = good_rc == 0 and bad_rc == 1 and "MNP_SELFTEST_BAD" in bad_out.getvalue()
        if not ok:
            print("TEST_HOOKS|SELFTEST|FAIL")
            print(good_out.getvalue(), end="")
            print(bad_out.getvalue(), end="")
            return 1
        print("TEST_HOOKS|SELFTEST|OK")
        return 0


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--selftest", action="store_true")
    parser.add_argument("--root", type=Path, default=ROOT)
    args = parser.parse_args()
    if args.selftest:
        return selftest()
    return check_root(args.root.resolve())


if __name__ == "__main__":
    raise SystemExit(main())
