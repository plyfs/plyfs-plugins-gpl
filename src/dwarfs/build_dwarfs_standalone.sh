#!/usr/bin/bash
# Build standalone dwarfs_reader.dll + dwarfs.exe (pure MinGW, no overlay code)
set -e

UNIONFS="${UNIONFS:-$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)}"
DWARFS="${DWARFS:-$(CDPATH= cd -- "$UNIONFS/.." && pwd)/dwarfs}"
BUILD="${BUILD:-$DWARFS/build/mingw}"
OUT=$UNIONFS/bin

echo "=== Step 1: Collect dwarfs objects ==="
rm -rf /tmp/dw_obj
mkdir -p /tmp/dw_obj
idx=0
find $BUILD/CMakeFiles -name "*.obj" -not -path "*test*" -not -path "*tool*" | while read f; do
    cp "$f" "/tmp/dw_obj/$(printf '%03d' $idx)_$(basename "$f")"
    idx=$((idx+1))
done

# ricepp 是 dwarfs 的 Rice 编解码子项目，reader 依赖其 create_decoder/create_encoder；
# 它位于 $BUILD/ricepp 而非 $BUILD/CMakeFiles，需单独收集，否则链接期报未定义符号。
RICEPP=$BUILD/ricepp/CMakeFiles
if [ -d "$RICEPP" ]; then
    for f in $RICEPP/ricepp-core.dir/*.obj $RICEPP/ricepp_fallback.dir/*.obj; do
        [ -f "$f" ] || continue
        cp "$f" "/tmp/dw_obj/$(printf '%03d' $idx)_ricepp_$(basename "$f")"
        idx=$((idx+1))
    done
fi

# 注意：早期版本在这里用本地重编的 util.cpp 覆盖 dwarfs 的对象（历史
# canonical_path 修正）。该修正在当前 dwarfs 版本已合入上游，而本地重编会
# 丢失 _WIN32 分支的 std_to_win_thread_id 等符号，导致 reader 链接失败；
# 因此直接使用 dwarfs 自身构建产物，不再替换。

echo "Objects: $(ls /tmp/dw_obj/*.obj 2>/dev/null | wc -l)"

echo ""
echo "=== Step 2: Compile wrap_dwarfs.c (no unionfs code) ==="
g++ -std=c++23 -O3 -march=native -DWRAP_DWARFS_BUILD \
  -I$UNIONFS/src/dwarfs \
  -I$DWARFS/include \
  -I$DWARFS \
  -I$BUILD/include \
  -c $UNIONFS/src/dwarfs/wrap_dwarfs.cpp \
  -o /tmp/dw_wrap.o

echo ""
echo "=== Step 3: Link dwarfs.dll ==="
g++ -std=c++23 -O3 -march=native -shared \
  -o $OUT/dwarfs.dll \
  -Wl,--out-implib,$OUT/libdwarfs.dll.a \
  /tmp/dw_wrap.o \
  /tmp/dw_obj/*.obj \
  -L/mingw64/lib \
  -lboost_filesystem-mt -lboost_chrono-mt -lboost_thread-mt \
  -lfmt -lzstd -llz4 -llzma -lxxhash \
  -lcrypto -lssl -lbcrypt -lpthread \
  -lbrotlidec -lbrotlienc -lbrotlicommon -lsynchronization \
  -lIphlpapi -lpsapi -lws2_32 -lole32 -lntdll \
  2>&1 | tail -5

echo ""
echo "=== Step 4: Compile CLI tool (with Win32 raw argv) ==="
g++ -std=c++23 \
  -I$UNIONFS/src/dwarfs \
  -o $OUT/dwarfs-cli.exe \
  $UNIONFS/tests/dwarfs_cli.cpp \
  -L$OUT -ldwarfs \
  -L/mingw64/lib -lole32 -ladvapi32 -lshlwapi \
  -static-libgcc -static-libstdc++ \
  2>&1 | tail -5

echo ""
echo "=== Results ==="
ls -lh $OUT/dwarfs.dll $OUT/dwarfs-cli.exe $OUT/libdwarfs.dll.a 2>/dev/null
echo ""
echo "=== Exports ==="
objdump -p $OUT/dwarfs.dll | grep -E "^\s+\[[0-9]+\].* (dwarfs_|unionfs_)" | head -20
