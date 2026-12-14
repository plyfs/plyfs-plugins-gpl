# plyfs-plugins-gpl

> Optional Windows FUSE (`WinFsp` / `Dokany 2`), Compressed Archive (`DwarFS`) & Filesystem Plugins for `plyfs` (GPL / LGPL Isolated)

[English](README.md) | [中文](README.zh-CN.md)

[Website](https://plyfs.github.io) | [Core CLI](https://github.com/plyfs/plyfs) | [CLI Guide](https://github.com/plyfs/plyfs/blob/main/docs/CLI.md) | [Security](SECURITY.md) | [Contributing](CONTRIBUTING.md) | [Changelog](CHANGELOG.md)

This repository isolates copyleft frontend and backend plugins physically separated from the pure-MIT core repositories (`plyfs`, `plyfs-backends`)—with **no GPL git submodules** inside `plyfs`:

| Plugin DLL | Purpose | License | External Host / Source Prerequisite |
|---|---|---|---|
| `winfsp-frontend.dll` | Primary Windows FUSE & dynamic-metadata COW Overlay frontend (powers CowGit FSMonitor v2 & `.plyenv` submounts) | `GPL-3.0-only WITH WinFsp-FLOSS-exception OR Commercial` | WinFsp v2.0+ driver & SDK (`winfsp-x64.lib`) |
| `dokany-frontend.dll` | Dokany 2.x LGPL secondary frontend | `LGPL-3.0-or-later` | Dokany 2.x driver & `dokan2.dll` (user-replaceable) |
| `dwarfs-backend.dll` | High-ratio `.dwarfs` compressed archive & `.plyenv` snapshot segment backend | MIT bridge + external `GPL-3.0-or-later` `dwarfs.dll` | Bundled static MSVC x64 `dwarfs.dll` in `v0.4.0` Full-GPL & plugin bundles (zero extra runtime DLLs) |
| `ntfs-backend.dll` | Read/write NTFS image backend via `ntfs-3g` | `GPL-2.0-or-later` | Bundled via `scripts/fetch_third_party_full.py` (`ntfs-3g 2022.10.3`) |
| `fuse2fs-backend.dll` | Read/write Ext2/3/4 image backend via `e2fsprogs` | `GPL-2.0-or-later` | Bundled via `scripts/fetch_third_party_full.py` (`e2fsprogs v1.47.4`) |

## Usage With Prebuilt Releases (`v0.4.0`)

- **One-Line Full Desktop Installer (Recommended)**: Run `irm https://plyfs.github.io/install-full.ps1 | iex` (downloads and verifies `plyfs-setup-0.4.0-x64.exe` with WinFsp 2.2 + GPL plugins preselected), or download `plyfs-windows-x64-full-gpl-0.4.0.zip` directly from [**plyfs Releases**](https://github.com/plyfs/plyfs/releases) (includes GPL-enabled `plyfs.exe` & `cowgit.exe`, `plugins.manifest`, bundled static MSVC x64 `dwarfs.dll`, all copyleft plugins, and full license notices).
- **Or Upgrade An Existing Install**:
  1. Run `plyfs-setup-0.4.0-x64.exe` and check **Optional: Download GPL/LGPL plugins**, or run `& ([scriptblock]::Create((irm https://plyfs.github.io/install.ps1))) -WithGplPlugins` (upgrades `bin\` + `plugins.manifest` from the SHA-256-verified `full-gpl` bundle; pure-MIT `plyfs.exe` enforces compile-time license policy and refuses copyleft DLLs copied manually into a pure-MIT install).
  2. `plyfs-plugins-gpl-windows-x64-0.4.0.zip` is provided as a standalone plugin reference & license archive for custom Full builds.
  3. Install external drivers if required (`WinFsp v2.0+` or `Dokany 2.x`) and keep `licenses\` notices intact.

## Vote on the Wave-2 Roadmap

With **CowGit + WinFsp FSMonitor v2 + `.plyenv` DwarFS snapshots** and **live RW NTFS/Ext4 plugins** shipped in `v0.4.0`, share feedback and vote on Wave-2 priorities in GitHub Discussions!
