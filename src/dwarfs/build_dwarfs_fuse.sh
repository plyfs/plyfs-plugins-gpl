#!/usr/bin/bash
# Build MinGW dwarfs.exe (FUSE mounter) — equivalent to MSVC dwarfs.exe
# Output: bin/dwarfs.exe (WinFsp-FUSE mounter, can mount .dwarfs images as drives)
set -e

UNIONFS="${UNIONFS:-$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)}"
DWARFS="${DWARFS:-$(CDPATH= cd -- "$UNIONFS/.." && pwd)/dwarfs}"
BUILD="${BUILD:-$DWARFS/build/mingw}"
OUT=$UNIONFS/bin
WINFSP_INC="/c/Program Files (x86)/WinFsp/inc"
WINFSP_LIB="/c/Program Files (x86)/WinFsp/lib/winfsp-x64.lib"

echo "=== Step 1: Collect dwarfs objects ==="
rm -rf /tmp/dw_fuse_obj
mkdir -p /tmp/dw_fuse_obj
idx=0
find $BUILD/CMakeFiles -name "*.obj" -not -path "*test*" -not -path "*tool*" | while read f; do
    cp "$f" "/tmp/dw_fuse_obj/$(printf '%03d' $idx)_$(basename "$f")"
    idx=$((idx+1))
done

# Inject fixed thread_util
if [ -f /tmp/ufs_thread_util_fixed.obj ]; then
    rm -f /tmp/dw_fuse_obj/*thread_util* 2>/dev/null
    cp /tmp/ufs_thread_util_fixed.obj /tmp/dw_fuse_obj/
fi

echo "Objects: $(ls /tmp/dw_fuse_obj/*.obj 2>/dev/null | wc -l)"

echo ""
echo "=== Step 1.5: Recompile util.cpp (canonical_path fix) ==="
# canonical_path 已修复为幂等（\\?\ 前缀直接返回），需重新编译 util.cpp
g++ -std=c++23 -O3 -march=native \
  -I$DWARFS/include \
  -I$DWARFS \
  -I$BUILD/include \
  -c $DWARFS/src/util.cpp \
  -o /tmp/dw_util_fixed.obj 2>&1

# 精确替换 util.cpp.obj（不误删 file_util / FrozenUtil）
rm -f /tmp/dw_fuse_obj/*_util.cpp.obj 2>/dev/null
rm -f /tmp/dw_fuse_obj/999_util_cpp.obj 2>/dev/null
cp /tmp/dw_util_fixed.obj /tmp/dw_fuse_obj/999_util_cpp.obj
echo "util.cpp recompiled with canonical_path fix"

echo ""
echo "=== Step 2: Compile dwarfs_main and tool support ==="

# Compile dwarfs_main.cpp (FUSE mounter core)
g++ -std=c++23 -O3 -march=native \
  -DFUSE_USE_VERSION=32 \
  -DDWARFS_FUSE_LOWLEVEL=0 \
  -DWITH_FUSE_DRIVER \
  -DDWARFS_PERFMON_ENABLED=1 \
  -DDWARFS_BUILD_ID='"x86_64 MinGW using MinGW-w64"' \
  -I$DWARFS/include \
  -I$DWARFS/tools/include \
  -I$DWARFS \
  -I$BUILD/include \
  -I"$WINFSP_INC" \
  -c $DWARFS/tools/src/dwarfs_main.cpp \
  -o /tmp/dw_fuse_main.o 2>&1

echo "dwarfs_main.o: $(ls -la /tmp/dw_fuse_main.o | awk '{print $5}') bytes"

# Compile MinGW entry point (uses main + GetCommandLineW, avoids wmain bug)
g++ -std=c++23 -O3 -march=native \
  -DWITH_FUSE_DRIVER \
  -I$DWARFS/include \
  -I$DWARFS/tools/include \
  -I$DWARFS \
  -I$BUILD/include \
  -I"$WINFSP_INC" \
  -c $UNIONFS/src/dwarfs/dwarfs_mingw_entry.cpp \
  -o /tmp/dw_fuse_entry.o 2>&1

echo "dwarfs entry: $(ls -la /tmp/dw_fuse_entry.o | awk '{print $5}') bytes"

# Compile tool support files
for src in \
    tools/src/tool/iolayer.cpp \
    tools/src/tool/main_adapter.cpp \
    tools/src/tool/pager.cpp \
    tools/src/tool/render_manpage.cpp \
    tools/src/tool/safe_main.cpp \
    tools/src/tool/sys_char.cpp \
    tools/src/tool/sysinfo.cpp \
    tools/src/tool/tool.cpp; do

    out=$(basename "$src" .cpp).o
    g++ -std=c++23 -O3 -march=native \
      -DWITH_FUSE_DRIVER \
      -DDWARFS_BUILD_ID='"x86_64 MinGW using MinGW-w64"' \
      -I$DWARFS/include \
      -I$DWARFS/tools/include \
      -I$DWARFS \
      -I$BUILD/include \
      -I"$WINFSP_INC" \
      -c $DWARFS/$src \
      -o /tmp/dw_fuse_$out 2>&1
done

# 编译 CMake 生成的 manpage cpp
g++ -std=c++23 -O3 -march=native \
  -DWITH_FUSE_DRIVER \
  -DDWARFS_BUILD_ID='"x86_64 MinGW using MinGW-w64"' \
  -I$DWARFS/include \
  -I$DWARFS/tools/include \
  -I$DWARFS \
  -I$BUILD/include \
  -I"$WINFSP_INC" \
  -c $BUILD/tools/src/dwarfs_manpage.cpp \
  -o /tmp/dw_fuse_dwarfs_manpage.o 2>&1

# 收集 ricepp obj（fallback + core）
cp $BUILD/ricepp/CMakeFiles/ricepp_fallback.dir/ricepp_cpuspecific.cpp.obj /tmp/dw_fuse_ricepp_fallback.o 2>/dev/null
cp $BUILD/ricepp/CMakeFiles/ricepp-core.dir/ricepp.cpp.obj /tmp/dw_fuse_ricepp_core.o 2>/dev/null
cp $BUILD/ricepp/CMakeFiles/ricepp-core.dir/cpu_variant.cpp.obj /tmp/dw_fuse_ricepp_cpu.o 2>/dev/null

echo ""
echo "=== Step 3: Link dwarfs.exe (FUSE mounter, fully static) ==="
MINGW_LIB="${MINGW_LIB:-${MINGW_PREFIX:-/mingw64}/lib}"
g++ -std=c++23 -O3 -march=native \
  -o $OUT/dwarfs.exe \
  /tmp/dw_fuse_entry.o \
  /tmp/dw_fuse_main.o \
  /tmp/dw_fuse_iolayer.o \
  /tmp/dw_fuse_main_adapter.o \
  /tmp/dw_fuse_dwarfs_manpage.o \
  /tmp/dw_fuse_pager.o \
  /tmp/dw_fuse_render_manpage.o \
  /tmp/dw_fuse_safe_main.o \
  /tmp/dw_fuse_sys_char.o \
  /tmp/dw_fuse_sysinfo.o \
  /tmp/dw_fuse_tool.o \
  /tmp/dw_fuse_ricepp_fallback.o \
  /tmp/dw_fuse_ricepp_core.o \
  /tmp/dw_fuse_ricepp_cpu.o \
  /tmp/dw_fuse_obj/*.obj \
  -L$MINGW_LIB \
  -lboost_filesystem-mt -lboost_chrono-mt -lboost_thread-mt -lboost_program_options-mt \
  -lfmt -lzstd -llz4 -llzma -lxxhash \
  -lbrotlidec -lbrotlienc -lbrotlicommon \
  -lcrypto -lssl -lbcrypt -lcrypt32 \
  -lIphlpapi -lpsapi -lws2_32 -lole32 -lntdll -lsynchronization \
  -lwinpthread \
  "$WINFSP_LIB" \
  -static -static-libgcc -static-libstdc++ \
  2>&1 | tail -20

echo ""
echo "=== Results ==="
ls -lh $OUT/dwarfs.exe $OUT/dwarfs.dll $OUT/dwarfs-cli.exe 2>/dev/null
echo ""
echo "=== DLL imports (should be minimal) ==="
python3 -c "
import struct
def parse_pe_imports(path):
    with open(path, 'rb') as f:
        data = f.read()
    e_lfanew = struct.unpack_from('<I', data, 0x3C)[0]
    coff_off = e_lfanew + 4
    opt_header_size = struct.unpack_from('<H', data, coff_off + 16)[0]
    opt_off = coff_off + 20
    magic = struct.unpack_from('<H', data, opt_off)[0]
    data_dirs_off = opt_off + (112 if magic == 0x20b else 96)
    import_rva = struct.unpack_from('<I', data, data_dirs_off + 8)[0]
    num_sections = struct.unpack_from('<H', data, coff_off + 2)[0]
    sections_off = opt_off + opt_header_size
    sections = []
    for i in range(num_sections):
        s_off = sections_off + i * 40
        vaddr = struct.unpack_from('<I', data, s_off + 12)[0]
        vsize = struct.unpack_from('<I', data, s_off + 8)[0]
        raw_ptr = struct.unpack_from('<I', data, s_off + 20)[0]
        raw_size = struct.unpack_from('<I', data, s_off + 16)[0]
        sections.append((vaddr, vsize, raw_ptr, raw_size))
    def rva_to_offset(rva):
        for vaddr, vsize, raw_ptr, raw_size in sections:
            if vaddr <= rva < vaddr + max(vsize, raw_size):
                return raw_ptr + (rva - vaddr)
        return None
    dlls = []
    off = rva_to_offset(import_rva)
    if off is None: return dlls
    while True:
        name_rva = struct.unpack_from('<I', data, off + 12)[0]
        if name_rva == 0: break
        name_off = rva_to_offset(name_rva)
        if name_off:
            end = data.index(b'\x00', name_off)
            dlls.append(data[name_off:end].decode('ascii','replace'))
        off += 20
    return dlls
for dll in parse_pe_imports('$OUT/dwarfs.exe'):
    print(f'  {dll}')
"
echo ""
echo "=== Verify exports ==="
strings $OUT/dwarfs.exe 2>/dev/null | grep -c "dwarfs\|fuse\|FUSE" || true
echo "lines contain dwarfs/fuse keywords"