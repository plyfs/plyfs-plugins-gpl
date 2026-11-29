# plyfs-plugins-gpl

> Optional Windows FUSE (`WinFsp` / `Dokany 2`), Compressed Archive (`DwarFS`) & Filesystem Plugins for `plyfs` (GPL / LGPL Isolated)

[中文文档](README.zh-CN.md) | [Security](SECURITY.md) | [Contributing](CONTRIBUTING.md) | [Changelog](CHANGELOG.md)

This repository isolates copyleft frontend and backend plugins physically separated from the pure-MIT core repositories (`plyfs`, `plyfs-backends`)—with **no GPL git submodules** inside `plyfs`:

| Plugin DLL | Purpose | License | External Host / Source Prerequisite |
|---|---|---|---|
| `winfsp-frontend.dll` | WinFsp drive-letter & directory Overlay frontend | `GPL-3.0-only WITH WinFsp-FLOSS-exception OR Commercial` | WinFsp v2.0+ driver & SDK (`winfsp-x64.lib`) |
| `dokany-frontend.dll` | Dokany 2.x user-mode filesystem frontend | `LGPL-3.0-or-later` | Dokany 2.x driver & `dokan2.dll` (user-replaceable) |
| `dwarfs-backend.dll` | High-ratio `.dwarfs` compressed archive backend | MIT bridge + external `GPL-3.0-or-later` `dwarfs.dll` | Upstream `dwarfs` / `libdwarfs` shared library (`dwarfs.dll`) |
| `ntfs-backend.dll` | Read/write NTFS image backend via `ntfs-3g` | `GPL-2.0-or-later` | Bundled via `scripts/fetch_third_party_full.py` (`ntfs-3g 2022.10.3`) |
| `fuse2fs-backend.dll` | Read/write Ext2/3/4 image backend via `e2fsprogs` | `GPL-2.0-or-later` | Bundled via `scripts/fetch_third_party_full.py` (`e2fsprogs v1.47.4`) |

## Usage With Prebuilt Wave-1 Releases

- **All-in-One Full GPLv3 Bundle**: Download `plyfs-windows-x64-full-gpl-0.1.1.zip` directly from [**plyfs Releases**](https://github.com/plyfs/plyfs/releases).
- **Or Add On Top of Pure-MIT Package**:
  1. Install via `plyfs-setup-0.1.1-x64.exe` (opt-in GPL task included), `irm https://plyfs.github.io/install.ps1 | iex`, Scoop (`scoop bucket add plyfs https://github.com/plyfs/scoop-bucket && scoop install plyfs`), `plyfs-windows-x64-mit-0.1.1.zip`, or `winget install PlyFS.PlyFS` (*Pending winget-pkgs PR*).
  2. Extract `plyfs-plugins-gpl-windows-x64-0.1.1.zip` and copy desired `plugins\*.dll` into `bin\plugins\`.
  3. Install external drivers/runtimes if required (`WinFsp`, `Dokany`, or `dwarfs.dll`) and verify SHA-256 / notices under `licenses\`.

## Vote on the Wave-2 Roadmap

Have feedback on Copyleft plugins or Wave-2 priorities (**PlyFS Desktop (GUI + Pro CLI)** vs **CowGit AI Agent Zero-Copy Workspaces**)? Join the pinned poll in GitHub Discussions!
