#!/usr/bin/bash
# Build uwfs.dll (lite) — pure overlay engine, loads dwarfs.dll at runtime
# dwarfs.dll must be in same directory for DwarFS support
set -e

UNIONFS="${UNIONFS:-$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)}"
DWARFS="${DWARFS:-$(CDPATH= cd -- "$UNIONFS/.." && pwd)/dwarfs}"
BUILD="${BUILD:-$DWARFS/build/mingw}"
OUT=$UNIONFS/bin
WINFSP_INC="/c/Program Files (x86)/WinFsp/inc"
WINFSP_LIB="/c/Program Files (x86)/WinFsp/lib/winfsp-x64.lib"
OPTFLAGS="-O3 -march=native -flto -fno-fat-lto-objects"

echo "=== Step 1: Compile overlay engine ==="
for src in \
    src/backends/ntfs_backend.cpp \
    src/backends/dwarfs_backend.cpp \
    src/unionfs/overlayfs.cpp \
    src/frontends/winfsp/winfsp_adapter.cpp \
    src/api/unionfs.cpp \
    src/cli/main.cpp; do

    out=$(basename "$src" .cpp).o
    echo "  $src → $out"
    g++ -std=c++23 $OPTFLAGS -fPIC \
      -I$UNIONFS/src \
      -I$DWARFS/include \
      -I$DWARFS \
      -I$BUILD/include \
      -I"$WINFSP_INC" \
      -c $UNIONFS/$src \
      -o /tmp/uwfs_$out
done

echo ""
echo "=== Step 2: Link uwfs.dll (loads dwarfs.dll at runtime) ==="
g++ -std=c++23 $OPTFLAGS -shared \
  -o $OUT/uwfs.dll \
  -Wl,--out-implib,$OUT/libuwfs.dll.a \
  /tmp/uwfs_ntfs_backend.o \
  /tmp/uwfs_dwarfs_backend.o \
  /tmp/uwfs_overlayfs.o \
  /tmp/uwfs_winfsp_adapter.o \
  /tmp/uwfs_unionfs.o \
  "$WINFSP_LIB" \
  -L/mingw64/lib -lole32 -ladvapi32 -lshlwapi -lntdll \
  2>&1 | tail -5

echo ""
echo "=== Step 3: Link uwfs.exe ==="
g++ -std=c++23 $OPTFLAGS \
  -o $OUT/uwfs.exe \
  /tmp/uwfs_main.o \
  -L$OUT -luwfs \
  -L/mingw64/lib -lole32 -ladvapi32 -lshlwapi \
  2>&1 | tail -5

echo ""
echo "=== Results ==="
ls -lh $OUT/uwfs.dll $OUT/uwfs.exe $OUT/libuwfs.dll.a 2>/dev/null
