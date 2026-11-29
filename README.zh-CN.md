# plyfs-plugins-gpl（中文文档）

> 面向 `plyfs` Full 版的 Windows FUSE（`WinFsp` / `Dokany 2`）、高压缩归档（`DwarFS`）与 Ext4/NTFS 扩展插件合集（GPL / LGPL 物理隔离）

[English](README.md) | [安全策略](SECURITY.md) | [贡献指南](CONTRIBUTING.md) | [更新日志](CHANGELOG.md)

本仓库承载与纯 MIT 核心（`plyfs`、`plyfs-backends`）严格物理隔离的 GPL / LGPL 扩展插件，主仓 `plyfs` **不挂接任何 GPL Git submodule**：

| 插件 DLL | 功能 | 许可证 | 外部运行环境 / 源码前置 |
|---|---|---|---|
| `winfsp-frontend.dll` | WinFsp 盘符与目录挂载前端 | `GPL-3.0-only WITH WinFsp-FLOSS-exception OR Commercial` | 需本机安装 WinFsp v2.0+ 驱动 |
| `dokany-frontend.dll` | Dokany 2.x 用户态文件系统前端 | `LGPL-3.0-or-later` | 需本机安装 Dokany 2.x 驱动与 `dokan2.dll`（支持用户替换） |
| `dwarfs-backend.dll` | `.dwarfs` 高压缩镜像只读后端 | MIT 桥接 + 外部 `GPL-3.0-or-later` `dwarfs.dll` | 需附带外部 `dwarfs.dll` |
| `ntfs-backend.dll` | 基于 `ntfs-3g` 的 NTFS 镜像引擎 | `GPL-2.0-or-later` | 通过 `scripts/fetch_third_party_full.py` 拉取源码 |
| `fuse2fs-backend.dll` | 基于 `e2fsprogs` 的 Ext2/3/4 镜像引擎 | `GPL-2.0-or-later` | 通过 `scripts/fetch_third_party_full.py` 拉取源码 |

## 使用方式（[**plyfs Releases**](https://github.com/plyfs/plyfs/releases) 同页分发）

- **方式 A（推荐直接下载 Full GPLv3 整包）**：直接下载 `plyfs-windows-x64-full-gpl-0.1.1.zip`（明确按 GPLv3 分发，开箱即用）；
- **方式 B（纯 MIT 基础包按需叠加）**：
  1. 通过安装向导 `plyfs-setup-0.1.1-x64.exe`（可勾选按需拉取插件）、`plyfs-windows-x64-mit-0.1.1.zip` 或 PowerShell / Scoop 安装（`irm https://plyfs.github.io/install.ps1 | iex`；`scoop bucket add plyfs https://github.com/plyfs/scoop-bucket && scoop install plyfs`；`winget install PlyFS.PlyFS` *Pending winget-pkgs PR*）；
  2. 解压 `plyfs-plugins-gpl-windows-x64-0.1.1.zip`，按需将 `plugins\*.dll` 放入 `bin\plugins\`；
  3. 保留 `licenses\` 许可原文并安装对应的系统前置运行库（如 WinFsp / Dokany / `dwarfs.dll`）。

## 投票决定 Wave-2 优先方向

欢迎在 GitHub Discussions 置顶投票中选择下一波优先特性（**PlyFS 桌面端 GUI** vs **CowGit AI Agent 零拷贝工作区** vs **新文件系统支持**）！
