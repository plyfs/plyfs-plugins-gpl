#!/usr/bin/bash
# Full build: dwarfs.dll + uwfs.dll (with DwarfsBackend via LoadLibrary)
set -e

UNIONFS="${UNIONFS:-$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)}"

echo "=== Full Build: dwarfs.dll + uwfs.dll ==="
echo ""

# Step 1: Build dwarfs.dll (standalone reader)
echo ">>> [1/2] Building dwarfs.dll..."
$UNIONFS/src/dwarfs/build_dwarfs_standalone.sh

# Step 2: Build uwfs.dll (lite, LoadLibrary loads dwarfs.dll at runtime)
echo ""
echo ">>> [2/2] Building uwfs.dll (lite + DwarfsBackend)..."
$UNIONFS/src/dwarfs/build_uwfs_lite.sh

echo ""
echo "=== Full build complete ==="
ls -lh $UNIONFS/bin/dwarfs.dll $UNIONFS/bin/dwarfs-cli.exe \
      $UNIONFS/bin/uwfs.dll $UNIONFS/bin/uwfs.exe 2>/dev/null