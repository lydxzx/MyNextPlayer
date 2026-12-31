#!/usr/bin/env python3
"""校验 git 工作区改动只命中 docs/REPO_POLICY.md 的公开白名单。"""
from __future__ import annotations

import argparse
import subprocess
import sys
from pathlib import Path

ROOT_FILES = {
    "CMakeLists.txt", "third_party_libs.cmake", "setup_ffmpeg.sh",
    "README.md", "BUILD_NOTES.md", "FFMPEG_SETUP.md", "LICENSE",
    "THIRD_PARTY_NOTICES.md", ".gitignore", ".gitattributes",
    "tests/TEST_HOOKS.md", "tools/check_logs.py",
    "tools/check_test_hooks.py", "tools/log_baseline.txt",
    "tools/check_repo_policy.py",
    ".github/workflows/build.yml",
}
DOC_FILES = {
    "docs/API_GUIDE.md", "docs/KERNEL_API.md", "docs/SWITCHES.md",
    "docs/BUILD.md", "docs/REPO_POLICY.md", "docs/NEXT_STEPS.md",
}
SCRIPT_FILES = {
    "scripts/setup_windows_deps.sh", "scripts/fetch_ffmpeg_win.sh",
    "scripts/fetch_static_deps_win.sh", "scripts/build_linux_deps.sh",
    "scripts/make_static_deps_bundle_win.sh",
    "scripts/make_appimage_linux.sh", "scripts/make_linux_packages.sh",
    # docs/REPO_POLICY.md §2「卫生门禁」行明确列为必须提交（公开白名单）
    "scripts/check_repo_hygiene.ps1",
}
PYTHON_FILES = {
    "python/mnp_sdk.py", "python/mnp_control.py",
    "python/mnp_media_client.py", "python/mnp_media_rest.py",
}
PREFIXES = ("src/", "include/", "cmake/", "assets/", "examples/",
            "third_party/GL/", "third_party/KHR/", "third_party/fontconfig/etc/")


def allowed(path: str) -> bool:
    if path in ROOT_FILES or path in DOC_FILES or path in SCRIPT_FILES or path in PYTHON_FILES:
        return True
    if path.startswith(PREFIXES):
        return True
    return path in {
        "third_party/MANIFEST.md",
        "assets/fonts/DejaVuSerif.ttf",
        "assets/fonts/LICENSE-DejaVu.txt",
    }


def changed_paths(root: Path) -> list[str]:
    raw = subprocess.check_output(
        ["git", "status", "--porcelain=v1", "-z", "--untracked-files=all"], cwd=root)
    fields = raw.decode("utf-8", "surrogateescape").split("\0")
    paths: list[str] = []
    i = 0
    while i < len(fields):
        entry = fields[i]
        i += 1
        if not entry:
            continue
        if len(entry) < 4:
            continue
        xy, path = entry[:2], entry[3:]
        # 纯删除（含 git rm --cached 的暂存删除）不会把文件带进仓库，风险方向
        # 相反；迁移私有文件时若仍按白名单卡删除会误报，故只校验新增/修改/重命名。
        if xy.replace(" ", "") == "D":
            continue
        if "R" in xy or "C" in xy:
            if i < len(fields):
                i += 1
        paths.append(path)
    return paths


def selftest() -> int:
    cases = {
        "src/a.cpp": True,
        "docs/BUILD.md": True,
        "docs/history/old.md": False,
        "tests/test_audio.cpp": False,
        "tools/check_repo_policy.py": True,
        "scripts/rebuild_linux_packages.sh": False,   # §3 本机构建脚本，不入库
        "scripts/check_repo_hygiene.ps1": True,
        "THIRD_PARTY_NOTICES.md": True,
        "python/test_mnp.py": False,
        "bench/verify_x.sh": False,
        "foo.txt": False,
    }
    bad = [p for p, want in cases.items() if allowed(p) != want]
    if bad:
        print("REPO_POLICY|FAIL|" + ",".join(bad))
        return 1
    print("REPO_POLICY|SELFTEST|OK")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", type=Path, default=Path(__file__).resolve().parent.parent)
    ap.add_argument("--selftest", action="store_true")
    args = ap.parse_args()
    if args.selftest:
        return selftest()
    try:
        paths = changed_paths(args.root)
    except (OSError, subprocess.CalledProcessError) as e:
        print(f"REPO_POLICY|FAIL|git status failed: {e}")
        return 1
    bad = sorted({p for p in paths if not allowed(p)})
    if bad:
        print("REPO_POLICY|FAIL|non-whitelisted paths:")
        for p in bad:
            print("  " + p)
        return 1
    print(f"REPO_POLICY|OK|changed={len(paths)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
