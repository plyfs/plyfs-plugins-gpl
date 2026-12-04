#requires -Version 7.4
[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $DwarfsSource,
    [Parameter(Mandatory)] [string] $BuildRoot,
    [Parameter(Mandatory)] [string] $VcpkgRoot
)

$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $true

$DwarfsSource = (Resolve-Path -LiteralPath $DwarfsSource).Path
$VcpkgRoot = (Resolve-Path -LiteralPath $VcpkgRoot).Path
$BuildRoot = [IO.Path]::GetFullPath($BuildRoot)
$triplet = 'x64-windows-static'
$installed = Join-Path $BuildRoot 'vcpkg-installed'
$upstreamBuild = Join-Path $BuildRoot 'upstream-build'
$sdk = Join-Path $BuildRoot 'dwarfs-sdk'
$readerBuild = Join-Path $BuildRoot 'reader-build'

# 使用上游清单的依赖版本，并确保 pkg-config 只读取同一 MSVC triplet。
& (Join-Path $VcpkgRoot 'vcpkg.exe') install "--x-manifest-root=$DwarfsSource" "--x-install-root=$installed" "--triplet=$triplet"
$tripletDir = Join-Path $installed $triplet
$pkgconf = Join-Path $tripletDir 'tools/pkgconf/pkgconf.exe'
$pkgConfigDir = Join-Path $tripletDir 'lib/pkgconfig'
$cmakeArgs = @(
    '-G', 'Ninja', '-DCMAKE_BUILD_TYPE=Release',
    '-DCMAKE_CXX_COMPILER=cl',
    "-DCMAKE_TOOLCHAIN_FILE=$VcpkgRoot/scripts/buildsystems/vcpkg.cmake",
    "-DVCPKG_TARGET_TRIPLET=$triplet", "-DVCPKG_MANIFEST_DIR=$DwarfsSource",
    "-DVCPKG_INSTALLED_DIR=$installed", '-DVCPKG_MANIFEST_INSTALL=OFF',
    "-DPKG_CONFIG_EXECUTABLE=$pkgconf", '-DPKG_CONFIG_ARGN=--static'
)

cmake -E env --unset=PKG_CONFIG_PATH "PKG_CONFIG_LIBDIR=$pkgConfigDir" cmake @cmakeArgs `
    -S $DwarfsSource -B $upstreamBuild -DCMAKE_C_COMPILER=cl `
    -DWITH_LIBDWARFS=ON -DWITH_TOOLS=OFF -DWITH_FUSE_DRIVER=OFF `
    -DWITH_TESTS=OFF -DWITH_BENCHMARKS=OFF -DWITH_DESKTOP_INTEGRATION=OFF -DWITH_MAN_OPTION=OFF `
    -DENABLE_STACKTRACE=OFF -DWITH_UNIVERSAL_BINARY=ON
cmake --build $upstreamBuild --parallel 4
cmake --install $upstreamBuild --prefix $sdk

cmake -E env --unset=PKG_CONFIG_PATH "PKG_CONFIG_LIBDIR=$pkgConfigDir" cmake @cmakeArgs `
    -S $PSScriptRoot -B $readerBuild "-Ddwarfs_DIR=$sdk/lib/cmake/dwarfs"
cmake --build $readerBuild --parallel 4
