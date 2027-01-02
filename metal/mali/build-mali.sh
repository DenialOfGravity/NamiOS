#!/usr/bin/env bash
# Build the standalone Mali-G710 Valhall v10 Metal plugin bundle (NamiMetalMali.bundle)
# for Google Pixel 7 Pro (cheetah, iOS 27.3 / Darwin 25) over NamiOS IOAcceleratorES v2 (0x4147).
#
# Reuses metal/plugin/HMPlugin*.m untouched + metal/mali/{c_api_mali.cpp,compile_mali.c,mali_compat.cpp}
# linked against Mesa 26.2.6 Panfrost/Valhall + AIR iOS arm64 static archives.
set -euo pipefail

cd "$(dirname "$0")"
MALI_DIR="$(pwd)"
METAL_DIR="$(cd .. && pwd)"
ROOT_DIR="$(cd ../.. && pwd)"
PLUGIN_DIR="$METAL_DIR/plugin"
LB_BIN="$ROOT_DIR/tools/agent/localbuild/bin"

IOS_CLANG="${IOS_CLANG:-$LB_BIN/ios-clang}"
IOS_CLANGXX="${IOS_CLANGXX:-$LB_BIN/ios-clang++}"
XCRUN="${XCRUN:-$LB_BIN/xcrun}"
SDK="${IOS_SDK:-$("$XCRUN" --sdk iphoneos --show-sdk-path)}"
STRIP_BIN="${STRIP_BIN:-$(command -v llvm-strip || echo "$LB_BIN/strip")}"
NM_BIN="${NM_BIN:-$(command -v llvm-nm || echo "$LB_BIN/nm")}"
LDID="${LDID:-$(command -v ldid || echo "$HOME/work/ldid/ldid")}"
[ -x "$LDID" ] || LDID="$HOME/redfin-build/toolchain/bin/ldid"

MESA_OUT="${MESA_MALI_OUT:-$HOME/redfin27-build/work/mesa26-mali/out-ios-arm64}"
OUT_DIR="${MALI_OUT_DIR:-$METAL_DIR/out/mali}"
OBJ_DIR="$OUT_DIR/obj"
BUNDLE_DIR="$OUT_DIR/NamiMetalMali.bundle"
TARGET_FLAGS=(-target arm64-apple-ios16.0 -isysroot "$SDK")

mkdir -p "$OBJ_DIR" "$BUNDLE_DIR"

# iOS 27 (Darwin 25) dyld requires 8-byte aligned LC_SYMTAB.stroff; pacstripped arm64e system processes
# (backboardd, SpringBoard) also require cpusubtype 0x80000002 (CPU_SUBTYPE_ARM64E | PTRAUTH_ABI) on bundles.
fix_ios27_macho() {
	python3 - "$1" "${2:-0}" <<'PYEOF'
import struct, sys
path, set_arm64e = sys.argv[1], int(sys.argv[2])
d = bytearray(open(path, 'rb').read())
if len(d) < 32 or struct.unpack_from('<I', d, 0)[0] != 0xfeedfacf:
    sys.exit(0)
ncmds = struct.unpack_from('<I', d, 16)[0]
off = 32
sym_off = None
cs_off = None
le_off = None
for _ in range(ncmds):
    cmd, cmdsz = struct.unpack_from('<II', d, off)
    if cmd == 0x2:
        sym_off = off
    elif cmd == 0x1d:
        cs_off = off
    elif cmd == 0x19 and bytes(d[off+8:off+24]).split(b'\x00')[0] == b'__LINKEDIT':
        le_off = off
    off += cmdsz
changed = False
if sym_off is not None:
    symo, nsyms, stro, strsz = struct.unpack_from('<4I', d, sym_off + 8)
    if stro % 8 != 0:
        pad = 8 - (stro % 8)
        strbytes = bytes(d[stro:stro + strsz])
        if cs_off is not None:
            cso = struct.unpack_from('<I', d, cs_off + 8)[0]
            if stro + strsz + pad <= cso:
                d[stro:stro + pad] = b'\x00' * pad
                d[stro + pad:stro + pad + strsz] = strbytes
            else:
                d[stro:stro] = b'\x00' * pad
                struct.pack_into('<I', d, cs_off + 8, cso + pad)
                if le_off is not None:
                    vmsz, foff, fsz = struct.unpack_from('<3Q', d, le_off + 32)
                    new_fsz = fsz + pad
                    new_vmsz = max(vmsz, (new_fsz + 0x3fff) & ~0x3fff)
                    struct.pack_into('<Q', d, le_off + 32, new_vmsz)
                    struct.pack_into('<Q', d, le_off + 48, new_fsz)
        else:
            d[stro:stro] = b'\x00' * pad
            if le_off is not None:
                vmsz, foff, fsz = struct.unpack_from('<3Q', d, le_off + 32)
                new_fsz = fsz + pad
                new_vmsz = max(vmsz, (new_fsz + 0x3fff) & ~0x3fff)
                struct.pack_into('<Q', d, le_off + 32, new_vmsz)
                struct.pack_into('<Q', d, le_off + 48, new_fsz)
        struct.pack_into('<I', d, sym_off + 16, stro + pad)
        changed = True
if set_arm64e:
    if struct.unpack_from('<I', d, 8)[0] != 0x80000002:
        struct.pack_into('<I', d, 8, 0x80000002)
        changed = True
if changed:
    open(path, 'wb').write(d)
PYEOF
}

echo "== [1/5] Compiling NamiMetal ObjC plugin modules (metal/plugin/HMPlugin*.m) =="
PLUGIN_SRCS=(
	"$PLUGIN_DIR/HMPluginEnv.m"
	"$PLUGIN_DIR/HMPluginTelemetry.m"
	"$PLUGIN_DIR/HMPluginSpec.m"
	"$PLUGIN_DIR/HMPluginReflection.m"
	"$PLUGIN_DIR/HMPluginDevice.m"
	"$PLUGIN_DIR/HMPluginResources.m"
	"$PLUGIN_DIR/HMPluginICB.m"
	"$PLUGIN_DIR/HMPluginCommandBuffer.m"
	"$PLUGIN_DIR/HMPluginEncoders.m"
	"$PLUGIN_DIR/HMPluginIO.m"
	"$PLUGIN_DIR/HMPluginMetal4.m"
)
PLUGIN_OBJS=()
for f in "${PLUGIN_SRCS[@]}"; do
	o="$OBJ_DIR/$(basename "$f" .m).o"
	"$IOS_CLANG" "${TARGET_FLAGS[@]}" -x objective-c -fno-objc-arc -O2 -g -Wall -Werror \
		-Wno-deprecated-declarations -I"$METAL_DIR/include" -I"$PLUGIN_DIR" \
		-c "$f" -o "$o"
	PLUGIN_OBJS+=("$o")
done

echo "== [2/5] Compiling Mali C++ backend & compat adapter (c_api_mali.cpp, mali_compat.cpp) =="
# Stable compiler-key hash so the Mali disk shader cache stays valid across non-compiler rebuilds
# (instead of falling back to Mach-O LC_UUID, which changes on every link and forces cold compiles).
MALI_CACHE_BUILD="$(cat "$MALI_DIR/compile_mali.c" "$MALI_DIR/compile_mali.h" "$MESA_OUT/archives" 2>/dev/null | sha256sum | cut -c1-16)"
MALI_CXXFLAGS=(
	"${TARGET_FLAGS[@]}"
	-std=c++17 -O2 -g -Wall -Wno-deprecated-declarations
	-fc++-static-destructors=thread-local
	-DHAKIOS_MALI_CACHE_BUILD="\"$MALI_CACHE_BUILD\""
	-I"$METAL_DIR/include"
	-I"$MALI_DIR"
	-I"$ROOT_DIR/xnu/src/iokit/Kernel/arm/nami"
)
"$IOS_CLANGXX" "${MALI_CXXFLAGS[@]}" -c "$MALI_DIR/c_api_mali.cpp" -o "$OBJ_DIR/c_api_mali.o"
"$IOS_CLANGXX" "${MALI_CXXFLAGS[@]}" -c "$MALI_DIR/mali_compat.cpp" -o "$OBJ_DIR/mali_compat.o"

if [ ! -f "$MESA_OUT/cflags" ] || [ ! -f "$MESA_OUT/archives" ]; then
	echo "NOTE: Mesa 26.2.6 Panfrost archives not found at $MESA_OUT; ObjC + C++ .o compilation succeeded."
	exit 0
fi

echo "== [3/5] Compiling Mali shader compiler (compile_mali.c) against Mesa 26.2.6 Panfrost =="
MESA_CFLAGS_RAW="$(cat "$MESA_OUT/cflags")"
eval "MESA_CFLAGS=($MESA_CFLAGS_RAW)"
"$IOS_CLANG" "${MESA_CFLAGS[@]}" -DAIR_MESA_NEW_NIR -I"$MALI_DIR" \
	-c "$MALI_DIR/compile_mali.c" -o "$OBJ_DIR/compile_mali.o"

echo "== [4/5] Linking NamiMetalMali.bundle =="
MESA_ARCHIVES=()
while IFS= read -r line; do
	[ -n "$line" ] && MESA_ARCHIVES+=("$line")
done < "$MESA_OUT/archives"

WEAK_BRIDGE_FLAGS=()
for s in open first_problem status formats variant_hook; do
	WEAK_BRIDGE_FLAGS+=("-Wl,-U,_native_bridge_metal_$s")
done

rm -f "$BUNDLE_DIR/NamiMetalMali"
"$IOS_CLANGXX" "${TARGET_FLAGS[@]}" -bundle -Wl,-dead_strip \
	-o "$BUNDLE_DIR/NamiMetalMali" \
	"${PLUGIN_OBJS[@]}" \
	"$OBJ_DIR/c_api_mali.o" \
	"$OBJ_DIR/mali_compat.o" \
	"$OBJ_DIR/compile_mali.o" \
	"${MESA_ARCHIVES[@]}" \
	-lz -lm -lc++ -lobjc \
	"${WEAK_BRIDGE_FLAGS[@]}" \
	-framework Foundation \
	-framework IOKit \
	-framework IOSurface \
	-framework Metal \
	-framework CoreFoundation 2>&1 | grep -v "does not support linking for platform iOS" || true
[ -f "$BUNDLE_DIR/NamiMetalMali" ]

echo "== [5/5] Stripping, fixing iOS 27 Mach-O header, and ad-hoc signing =="
cp "$MALI_DIR/Info.plist" "$BUNDLE_DIR/Info.plist"
"$STRIP_BIN" -x "$BUNDLE_DIR/NamiMetalMali"
fix_ios27_macho "$BUNDLE_DIR/NamiMetalMali" 1
if [ -x "$LDID" ]; then
	"$LDID" -Cadhoc -S -Icom.namios.NamiMetalMali "$BUNDLE_DIR/NamiMetalMali"
else
	echo "WARNING: ldid not found ($LDID); bundle left unsigned" >&2
fi

echo "== Verification =="
ls -lh "$BUNDLE_DIR/NamiMetalMali" "$BUNDLE_DIR/Info.plist"
UNDEF_CUSTOM=$("$NM_BIN" -u "$BUNDLE_DIR/NamiMetalMali" | grep -E '_hakios_metal_|_mali_|_pan_|_nir_|_air_' || true)
if [ -n "$UNDEF_CUSTOM" ]; then
	echo "ERROR: unexpected undefined driver/compiler symbols:" >&2
	echo "$UNDEF_CUSTOM" >&2
	exit 1
fi
echo "OK: NamiMetalMali.bundle built cleanly (zero undefined driver/compiler symbols)"
