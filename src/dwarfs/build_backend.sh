#!/usr/bin/bash
# Build unionfs.dll with DwarfsBackend support
# Run from MSYS2 MinGW64 shell

set -e

UNIONFS="${UNIONFS:-$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)}"
DWARFS="${DWARFS:-$(CDPATH= cd -- "$UNIONFS/.." && pwd)/dwarfs}"
BUILD="${BUILD:-$DWARFS/build/mingw}"

echo "=== Step 1: Collect unique .obj files ==="
rm -rf /tmp/ufs_obj
mkdir -p /tmp/ufs_obj

# Collect ALL .obj files WITHOUT dedup by name
# Different source dirs produce different objects with same filename
idx=0
find $BUILD/CMakeFiles -name "*.obj" -not -path "*test*" -not -path "*tool*" | while read f; do
    cp "$f" "/tmp/ufs_obj/$(printf '%03d' $idx)_$(basename "$f")"
    idx=$((idx+1))
done

count=$(ls /tmp/ufs_obj/*.obj 2>/dev/null | wc -l)
echo "Objects: $count"

echo ""
echo "=== Step 2: Compile DwarfsBackend ==="
g++ -std=c++23 \
  -I$UNIONFS/src \
  -I$DWARFS/include \
  -I$DWARFS \
  -I$BUILD/include \
  -c $UNIONFS/src/backends/dwarfs_backend.cpp \
  -o /tmp/ufs_dwarfs_backend.o

g++ -std=c++23 \
  -DWRAP_DWARFS_BUILD \
  -I$UNIONFS/src/dwarfs \
  -I$DWARFS/include \
  -I$DWARFS \
  -I$BUILD/include \
  -c $UNIONFS/src/dwarfs/wrap_dwarfs.cpp \
  -o /tmp/ufs_wrap_dwarfs.o

echo "Compiled"

echo ""
echo "=== Step 3: Link unionfs_dwarfs.dll ==="
g++ -std=c++23 -shared \
  -o $UNIONFS/unionfs_dwarfs.dll \
  /tmp/ufs_dwarfs_backend.o \
  /tmp/ufs_wrap_dwarfs.o \
  /tmp/ufs_obj/*.obj \
  -L/mingw64/lib \
  -lboost_filesystem-mt -lboost_chrono-mt -lboost_thread-mt \
  -lfmt -lzstd -llz4 -llzma -lxxhash \
  -lcrypto -lssl -lbcrypt -lpthread \
  -lIphlpapi -lpsapi -lws2_32 -lole32 -lntdll \
  2>&1

echo ""
echo "=== SUCCESS ==="
ls -lh $UNIONFS/unionfs_dwarfs.dll
