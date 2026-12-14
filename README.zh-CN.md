# plyfs-plugins-gpl（中文文档）

> 面向 `plyfs` Full 版的 Windows FUSE（`WinFsp` / `Dokany 2`）、高压缩归档（`DwarFS`）与 Ext4/NTFS 扩展插件合集（GPL / LGPL 物理隔离）

[English](README.md) | [中文](README.zh-CN.md)

[官网](https://plyfs.github.io) | [核心 CLI 仓库](https://github.com/plyfs/plyfs) | [命令行指南](https://github.com/plyfs/plyfs/blob/main/docs/CLI.zh-CN.md) | [安全策略](SECURITY.md) | [贡献指南](CONTRIBUTING.md) | [更新日志](CHANGELOG.md)

本仓库承载与纯 MIT 核心（`plyfs`、`plyfs-backends`）严格物理隔离的 GPL / LGPL 扩展插件，主仓 `plyfs` **不挂接任何 GPL Git submodule**：

| 插件 DLL | 功能 | 许可证 | 外部运行环境 / 源码前置 |
|---|---|---|---|
| `winfsp-frontend.dll` | Windows 主力 FUSE 与动态元数据 COW Overlay 前端（支撑 CowGit FSMonitor v2 与 `.plyenv` 子挂载） | `GPL-3.0-only WITH WinFsp-FLOSS-exception OR Commercial` | 需本机安装 WinFsp v2.0+ 驱动 |
| `dokany-frontend.dll` | Dokany 2.x LGPL 备选挂载前端 | `LGPL-3.0-or-later` | 需本机安装 Dokany 2.x 驱动与 `dokan2.dll`（支持用户替换） |
| `dwarfs-backend.dll` | `.dwarfs` 高压缩镜像与 `.plyenv` 快照分段只读后端 | MIT 桥接 + 外部 `GPL-3.0-or-later` `dwarfs.dll` | `v0.4.0` Full-GPL 与插件包已内置静态 MSVC x64 `dwarfs.dll`（零额外运行时依赖） |
| `ntfs-backend.dll` | 基于 `ntfs-3g` 的 NTFS 读写镜像引擎 | `GPL-2.0-or-later` | 通过 `scripts/fetch_third_party_full.py` 拉取源码 |
| `fuse2fs-backend.dll` | 基于 `e2fsprogs` 的 Ext2/3/4 读写镜像引擎 | `GPL-2.0-or-later` | 通过 `scripts/fetch_third_party_full.py` 拉取源码 |

## 使用方式（[**plyfs Releases**](https://github.com/plyfs/plyfs/releases) 同页分发，`v0.4.0`）

- **方式 A（推荐一键桌面安装 / Full GPLv3 整包）**：运行 `irm https://plyfs.github.io/install-full.ps1 | iex`（自动下载校验 `plyfs-setup-0.4.0-x64.exe` 并预选 WinFsp 2.2 + GPL 插件），或直接下载 `plyfs-windows-x64-full-gpl-0.4.0.zip`（内置支持 GPL 插件的 `plyfs.exe` / `cowgit.exe`、静态 MSVC x64 `dwarfs.dll`、配套 `plugins.manifest` 与完整许可原文，开箱即用）；
- **方式 B（通过安装器 / PowerShell 脚本升级现有安装）**：
  1. 运行 `plyfs-setup-0.4.0-x64.exe` 并勾选 **Optional: Download GPL/LGPL plugins**，或执行 `& ([scriptblock]::Create((irm https://plyfs.github.io/install.ps1))) -WithGplPlugins`（会自动下载并校验对应的 `full-gpl` 包以同步更新 `bin\` 与 `plugins.manifest`；纯 MIT 构建的 `plyfs.exe` 在编译期强制拒绝 copyleft 插件，不能仅靠手动拷贝 DLL 生效）；
  2. `plyfs-plugins-gpl-windows-x64-0.4.0.zip` 作为独立的插件与许可归档包供自建 Full 构建使用；
  3. 保留 `licenses\` 许可原文并按需安装系统驱动（如 WinFsp v2.0+ 或 Dokany 2.x）。

## 投票决定 Wave-2 优先方向

随着 **CowGit + WinFsp FSMonitor v2 + `.plyenv` DwarFS 快照** 与 **NTFS/Ext4 可写插件** 已在 `v0.4.0` 落地，欢迎在 GitHub Discussions 置顶投票中反馈下一波优先特性！
