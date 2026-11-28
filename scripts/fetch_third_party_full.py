#!/usr/bin/env python3
"""
按需拉取并准备 full 包型所需的未入库 third_party 上游源码树（FA15.01）。

说明：
  - ntfs-3g (https://github.com/tuxera/ntfs-3g.git @ 78414d93613532fd82f3a82aba5d4a1c32898781)
    + 补丁 third_party/patches/ntfs-3g-mingw-gcc.patch（3 处 MinGW GCC 兼容修复）
  - e2fsprogs (https://github.com/tytso/e2fsprogs.git @ 7ee1d505ef3b37831215f490411f346fe57e9053)
  - 历史残留的 btrfs-progs 与 xfsprogs 已不再需要：btrfs-backend 与 xfs-backend 均为仓内纯 MIT 实现。
"""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parent.parent

NTFS3G_SPEC = {
    "name": "ntfs-3g",
    "dir": ROOT / "third_party" / "ntfs-3g",
    "url": "https://github.com/tuxera/ntfs-3g.git",
    "commit": "78414d93613532fd82f3a82aba5d4a1c32898781",
    "sentinel": Path("libntfs-3g") / "volume.c",
    "patch": ROOT / "third_party" / "patches" / "ntfs-3g-mingw-gcc.patch",
}

E2FSPROGS_SPEC = {
    "name": "e2fsprogs",
    "dir": ROOT / "third_party" / "e2fsprogs",
    "url": "https://github.com/tytso/e2fsprogs.git",
    "commit": "7ee1d505ef3b37831215f490411f346fe57e9053",
    "sentinel": Path("lib") / "ext2fs" / "openfs.c",
    "patch": None,
}

SPECS = [NTFS3G_SPEC, E2FSPROGS_SPEC]


def run_git(args: list[str], cwd: Path | None = None, check: bool = True) -> subprocess.CompletedProcess[str]:
    git_exe = (
        os.environ.get("GIT_EXE")
        or shutil.which("git")
        or r"C:\Program Files\Git\cmd\git.exe"
    )
    return subprocess.run(
        [git_exe, *args],
        cwd=str(cwd) if cwd else None,
        text=True,
        capture_output=True,
        check=check,
    )


def head_commit(repo_dir: Path) -> str | None:
    if not (repo_dir / ".git").exists():
        return None
    cp = run_git(["rev-parse", "HEAD"], cwd=repo_dir, check=False)
    if cp.returncode != 0:
        return None
    return cp.stdout.strip()


def is_patch_applied(repo_dir: Path, patch_file: Path) -> bool:
    cp = run_git(["apply", "--reverse", "--check", str(patch_file)], cwd=repo_dir, check=False)
    return cp.returncode == 0


def apply_patch_idempotent(repo_dir: Path, patch_file: Path) -> None:
    if not patch_file.is_file():
        raise FileNotFoundError(f"Patch file missing: {patch_file}")
    if is_patch_applied(repo_dir, patch_file):
        print(f"[ok] patch already applied: {patch_file.name}")
        return
    cp_chk = run_git(["apply", "--check", str(patch_file)], cwd=repo_dir, check=False)
    if cp_chk.returncode != 0:
        raise RuntimeError(f"Patch check failed for {repo_dir}:\n{cp_chk.stderr}")
    run_git(["apply", str(patch_file)], cwd=repo_dir, check=True)
    print(f"[ok] applied patch: {patch_file.name}")


def check_spec(spec: dict) -> bool:
    repo_dir: Path = spec["dir"]
    sentinel: Path = repo_dir / spec["sentinel"]
    name: str = spec["name"]
    if not sentinel.is_file():
        print(f"[MISSING] {name}: {sentinel} not found")
        return False
    cur = head_commit(repo_dir)
    if cur != spec["commit"]:
        print(f"[MISMATCH] {name}: HEAD={cur!r}, expected={spec['commit']}")
        return False
    patch_file: Path | None = spec["patch"]
    if patch_file is not None and not is_patch_applied(repo_dir, patch_file):
        print(f"[UNPATCHED] {name}: {patch_file.name} not applied")
        return False
    print(f"[OK] {name} @ {spec['commit'][:12]}" + (" (patched)" if patch_file else ""))
    return True


def fetch_spec(spec: dict) -> None:
    repo_dir: Path = spec["dir"]
    name: str = spec["name"]
    commit: str = spec["commit"]
    url: str = spec["url"]

    if not repo_dir.exists():
        print(f"[fetch] cloning {name} from {url} ...")
        repo_dir.parent.mkdir(parents=True, exist_ok=True)
        run_git(["clone", "--filter=blob:none", url, str(repo_dir)], check=True)
        run_git(["checkout", "--detach", commit], cwd=repo_dir, check=True)
    else:
        cur = head_commit(repo_dir)
        if cur != commit:
            print(f"[fetch] updating {name} to {commit[:12]} ...")
            run_git(["fetch", "--depth=1", "origin", commit], cwd=repo_dir, check=False)
            run_git(["checkout", "--detach", commit], cwd=repo_dir, check=True)
        else:
            print(f"[ok] {name} already at {commit[:12]}")

    if spec["patch"] is not None:
        apply_patch_idempotent(repo_dir, spec["patch"])


def main() -> int:
    ap = argparse.ArgumentParser(description="Fetch and verify full-mode third_party sources.")
    ap.add_argument("--only", choices=["all", "ntfs-3g", "e2fsprogs"], default="all")
    ap.add_argument("--check", action="store_true", help="Verify presence, commit SHA, and patches only.")
    ap.add_argument("--apply-patch-only", action="store_true", help="Only apply ntfs-3g patch to existing checkout.")
    args = ap.parse_args()

    selected = SPECS if args.only == "all" else [s for s in SPECS if s["name"] == args.only]

    if args.check:
        ok = all(check_spec(s) for s in selected)
        return 0 if ok else 1

    if args.apply_patch_only:
        for s in selected:
            if s["patch"] is not None:
                if not s["dir"].exists():
                    print(f"[MISSING] {s['name']}: {s['dir']}", file=sys.stderr)
                    return 1
                apply_patch_idempotent(s["dir"], s["patch"])
        return 0

    for s in selected:
        fetch_spec(s)
    return 0


if __name__ == "__main__":
    sys.exit(main())
