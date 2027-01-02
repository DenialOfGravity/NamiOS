#!/bin/bash
# Cross-build Mesa 26.2.6's Panfrost/Bifrost/Valhall shader compiler + AIR frontend
# static archives for iOS arm64 (strictly isolated from Adreno's Mesa 25.0.7 build).
#
# Usage:
#   [MALI_MESA_ROOT=DIR] [MALI_MESA_TARBALL=FILE] [IOS_SDK=DIR] \
#       metal/compiler/build-mesa-mali.sh
#
# Output:
#   $MALI_MESA_ROOT/build-ios-arm64/...       (13 static .a archives)
#   $MALI_MESA_ROOT/out-ios-arm64/archives    (newline-separated archive paths)
#   $MALI_MESA_ROOT/out-ios-arm64/cflags      (compiler flags for compile_mali.c)
set -euo pipefail

HERE=$(cd "$(dirname "$(readlink -f "$0")")" && pwd)
REPO=$(cd "$HERE/../.." && pwd)

VERSION=${MESA_VERSION:-26.2.6}
SHA256=b9436b3e1a8be76fbd4823dc884f90596ab7c6ac5e1867a305e66ffccfb31a92
B=${MALI_MESA_ROOT:-$HOME/redfin27-build/work/mesa26-mali}
AIR_SRC=${AIR_SRC:-$HERE/air-mesa26}
BI_RA_PATCH=$HERE/patches/mesa26-bi-ra-uber-spill.patch
CTR_EL0_PATCH=$HERE/patches/mesa26-darwin-ctr-el0.patch

CC=$REPO/tools/agent/localbuild/bin/ios-clang
CXX=$REPO/tools/agent/localbuild/bin/ios-clang++

_PLAT=$HOME/.swiftpm/swift-sdks/darwin.artifactbundle/Developer/Platforms
SDK=${IOS_SDK:-$({ ls -d "$_PLAT"/iPhoneOS.platform/Developer/SDKs/iPhoneOS[0-9]*.sdk 2>/dev/null || true; } | sort -V | tail -1)}

BUILD=build-ios-arm64
OUT=out-ios-arm64
CROSS=cross-ios-arm64.ini

[ -d "$AIR_SRC" ] || { echo "build-mesa-mali.sh: missing AIR frontend at $AIR_SRC" >&2; exit 1; }
[ -f "$BI_RA_PATCH" ] || { echo "build-mesa-mali.sh: missing $BI_RA_PATCH" >&2; exit 1; }
[ -f "$CTR_EL0_PATCH" ] || { echo "build-mesa-mali.sh: missing $CTR_EL0_PATCH" >&2; exit 1; }
[ -x "$CC" ] || { echo "build-mesa-mali.sh: missing $CC" >&2; exit 1; }
[ -x "$CXX" ] || { echo "build-mesa-mali.sh: missing $CXX" >&2; exit 1; }
[ -n "$SDK" ] && [ -d "$SDK" ] || { echo "build-mesa-mali.sh: missing iPhoneOS SDK (set IOS_SDK or run xtool setup)" >&2; exit 1; }

find_tool() {
	local t=$1
	if command -v "$t" >/dev/null 2>&1; then
		command -v "$t"
		return 0
	fi
	for d in /usr/lib/llvm-21/bin /usr/lib/llvm-20/bin /usr/lib/llvm-19/bin /usr/lib/llvm-18/bin "$HOME/.local/share/swiftly/bin"; do
		if [ -x "$d/$t" ]; then
			echo "$d/$t"
			return 0
		fi
	done
	echo "build-mesa-mali.sh: required tool '$t' not found" >&2
	return 1
}

LLVM_AR=$(find_tool llvm-ar)
LLVM_RANLIB=$(find_tool llvm-ranlib)
LLVM_STRIP=$(find_tool llvm-strip)

mkdir -p "$B/$OUT"
cd "$B"

# Ensure meson >= 1.4.0, ninja, mako, pyyaml, packaging are available.
need_venv=0
for mod in mako yaml packaging; do
	python3 -c "import $mod" >/dev/null 2>&1 || need_venv=1
done
if ! command -v meson >/dev/null 2>&1 || ! python3 -c '
import subprocess, sys
v = tuple(int(x) for x in subprocess.check_output(["meson", "--version"], text=True).strip().split(".")[:2])
sys.exit(0 if v >= (1, 4) else 1)
' >/dev/null 2>&1; then
	need_venv=1
fi
command -v ninja >/dev/null 2>&1 || need_venv=1
if [ "$need_venv" = 1 ]; then
	if [ ! -x "$B/venv/bin/meson" ] || [ ! -x "$B/venv/bin/ninja" ]; then
		echo "build-mesa-mali.sh: creating private Python venv for meson >= 1.4 / ninja / mako..."
		python3 -m venv "$B/venv" || { rm -rf "$B/venv"; exit 1; }
		"$B/venv/bin/pip" -q install --upgrade pip
		"$B/venv/bin/pip" -q install "meson>=1.4.0" ninja mako pyyaml packaging
	fi
	export PATH="$B/venv/bin:$PATH"
fi

if [ ! -f "mesa-$VERSION.tar.xz" ]; then
	if [ -n "${MALI_MESA_TARBALL:-}" ] && [ -f "$MALI_MESA_TARBALL" ]; then
		cp "$MALI_MESA_TARBALL" "mesa-$VERSION.tar.xz"
	else
		echo "build-mesa-mali.sh: downloading mesa-$VERSION.tar.xz..."
		curl -sSL --fail -o "mesa-$VERSION.tar.xz.part" "https://archive.mesa3d.org/mesa-$VERSION.tar.xz"
		mv "mesa-$VERSION.tar.xz.part" "mesa-$VERSION.tar.xz"
	fi
fi
if [ "$VERSION" = "26.2.6" ]; then
	echo "$SHA256  mesa-$VERSION.tar.xz" | sha256sum -c --quiet
fi

STAMP=$( { cat "$BI_RA_PATCH" "$CTR_EL0_PATCH"; tar cf - -C "$HERE" air-mesa26; } | sha256sum | cut -c1-16 )
if [ ! -d "mesa-$VERSION" ] || [ "$(cat "mesa-$VERSION/.mali-mesa-stamp" 2>/dev/null || true)" != "$STAMP" ]; then
	echo "build-mesa-mali.sh: preparing mesa-$VERSION source tree (stamp $STAMP)..."
	rm -rf "mesa-$VERSION"
	tar xJf "mesa-$VERSION.tar.xz"

	# 1. Skip Panfrost's OpenCL precompiler (host tool) in a cross-compiled shader-compiler build.
	python3 - "mesa-$VERSION/src/panfrost/meson.build" <<'PY'
import sys
p = sys.argv[1]
s = open(p).read()
old = "if with_gallium_panfrost or with_panfrost_vk or with_tools.contains('panfrost')\n  subdir('clc')"
new = "if with_gallium_panfrost or with_panfrost_vk\n  subdir('clc')"
if old not in s:
    raise SystemExit(f"expected clc block not found in {p}")
open(p, 'w').write(s.replace(old, new, 1))
PY

	# 2. Install the Mesa 26 AIR frontend into src/compiler/air and hook it into src/compiler/meson.build.
	rm -rf "mesa-$VERSION/src/compiler/air"
	cp -r "$AIR_SRC" "mesa-$VERSION/src/compiler/air"
	python3 - "mesa-$VERSION/src/compiler/meson.build" <<'PY'
import sys
p = sys.argv[1]
s = open(p).read()
if "subdir('air')" not in s:
    old = "subdir('spirv')\n"
    new = "subdir('spirv')\n\nsubdir('air')\n"
    if old not in s:
        raise SystemExit(f"expected subdir('spirv') not found in {p}")
    open(p, 'w').write(s.replace(old, new, 1))
PY

	# 3. Batch LCRA spilling for huge CoreAnimation uber shaders (>8192 SSA nodes).
	echo "build-mesa-mali.sh: applying mesa26-bi-ra-uber-spill.patch..."
	patch -s --no-backup-if-mismatch -d "mesa-$VERSION" -p1 < "$BI_RA_PATCH"

	# 4. Guard MRS CTR_EL0 in src/util/cache_ops_aarch64.c (traps EL0 with SIGILL on XNU).
	echo "build-mesa-mali.sh: applying mesa26-darwin-ctr-el0.patch..."
	patch -s --no-backup-if-mismatch -d "mesa-$VERSION" -p1 < "$CTR_EL0_PATCH"

	echo "$STAMP" > "mesa-$VERSION/.mali-mesa-stamp"
fi

unset CFLAGS CXXFLAGS CPPFLAGS LDFLAGS
FLAGS="'-target', 'arm64-apple-ios16.0', '-isysroot', '$SDK', '-fstack-protector-strong'"

cat > "$CROSS.new" <<INI
[binaries]
c = '$CC'
cpp = '$CXX'
objc = '$CC'
ar = '$LLVM_AR'
ranlib = '$LLVM_RANLIB'
strip = '$LLVM_STRIP'
pkg-config = '/usr/bin/false'

[host_machine]
system = 'darwin'
subsystem = 'ios'
cpu_family = 'aarch64'
cpu = 'arm64'
endian = 'little'

[properties]
needs_exe_wrapper = true

[built-in options]
c_args = [$FLAGS]
cpp_args = [$FLAGS, '-fuse-cxa-atexit']
objc_args = [$FLAGS]
c_link_args = [$FLAGS]
cpp_link_args = [$FLAGS]
objc_link_args = [$FLAGS]
INI

if ! cmp -s "$CROSS.new" "$CROSS" 2>/dev/null; then
	mv "$CROSS.new" "$CROSS"
	rm -rf "$BUILD"
else
	rm -f "$CROSS.new"
fi

if [ ! -f "$BUILD/build.ninja" ]; then
	echo "build-mesa-mali.sh: configuring Mesa $VERSION (arm64-apple-ios16.0, SDK=$(basename "$SDK"))..."
	meson setup "$BUILD" "mesa-$VERSION" --cross-file "$CROSS" --wrap-mode=nofallback \
		--buildtype=release -Db_ndebug=true -Dplatforms= -Dgallium-drivers=softpipe -Dvulkan-drivers= \
		-Dglx=disabled -Degl=disabled -Dgbm=disabled -Dllvm=disabled -Dopengl=true -Dgles1=disabled \
		-Dgles2=enabled -Dzstd=disabled -Dexpat=disabled -Dvalgrind=disabled -Dlibunwind=disabled \
		-Dglvnd=disabled -Dvideo-codecs= -Dlmsensors=disabled -Dbuild-tests=false -Dshader-cache=disabled \
		-Dxmlconfig=disabled -Dtools=panfrost > "meson-ios-arm64.log" 2>&1 || {
			tail -40 "meson-ios-arm64.log" >&2
			exit 1
		}
fi

LIBS=(
	src/compiler/air/libair.a
	src/panfrost/compiler/libpanfrost_compiler.a
	src/panfrost/compiler/bifrost/libpanfrost_bifrost.a
	src/panfrost/compiler/bifrost/libpanfrost_bifrost_disasm.a
	src/panfrost/compiler/bifrost/valhall/libpanfrost_valhall_disasm.a
	src/panfrost/compiler/midgard/libpanfrost_midgard.a
	src/panfrost/compiler/midgard/libpanfrost_midgard_disasm.a
	src/panfrost/model/libpanfrost_model_lib.a
	src/compiler/nir/libnir.a
	src/compiler/libcompiler.a
	src/util/libmesa_util.a
	src/util/blake3/libblake3.a
	src/c11/impl/libmesa_util_c11.a
)

echo "build-mesa-mali.sh: building ${#LIBS[@]} Panfrost/Bifrost/Valhall/AIR archives for arm64..."
ninja -C "$BUILD" "${LIBS[@]}" > "ninja-ios-arm64.log" 2>&1 || {
	grep -A20 FAILED "ninja-ios-arm64.log" | head -40 >&2 || tail -40 "ninja-ios-arm64.log" >&2
	exit 1
}

: > "$OUT/archives"
for l in "${LIBS[@]}"; do
	[ -f "$B/$BUILD/$l" ] || { echo "build-mesa-mali.sh: missing archive $B/$BUILD/$l" >&2; exit 1; }
	echo "$B/$BUILD/$l" >> "$OUT/archives"
done

(cd "$BUILD" && python3 - <<'PY'
import json, os, shlex, sys
found = False
for e in json.load(open('compile_commands.json')):
    if e['file'].endswith('compiler/pan_compiler.c'):
        a, out, skip = shlex.split(e['command']), [], False
        for x in a[1:]:
            if skip:
                skip = False
                continue
            if x in ('-o', '-MF', '-MQ'):
                skip = True
                continue
            if x == '-c' or x.endswith('.c') or x.startswith('-M'):
                continue
            if x.startswith('-I') and len(x) > 2 and not x.startswith('-I/'):
                x = '-I' + os.path.abspath(x[2:])
            out.append(x)
        print(' '.join(shlex.quote(x) for x in out))
        found = True
        break
if not found:
    sys.exit("build-mesa-mali.sh: compiler/pan_compiler.c not found in compile_commands.json")
PY
) > "$OUT/cflags"

echo "build-mesa-mali.sh: built $(wc -l < "$OUT/archives") archives for arm64 in $B/$BUILD"
echo "  archives: $B/$OUT/archives"
echo "  cflags:   $B/$OUT/cflags"
