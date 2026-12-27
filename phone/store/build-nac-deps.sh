#!/bin/bash
# Cross-compile standalone ARM64 NAC dependencies for iOS 27.3 (arm64 non-PAC):
#   1. Unicorn 2.1.1 (aarch64 target only, strict W^X mprotect RW<->RX)
#   2. WindySha/iOSStore (MIT; core/emu/assets/sap NAC subset)
#
# All fetched sources and built static libraries stay out of git under
# $BR/nac-deps (default: ~/redfin27-build/nac-deps).
set -euo pipefail

DIR="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$DIR/../.." && pwd)"

# shellcheck source=../../tools/agent/localbuild/env.sh
. "$REPO/tools/agent/localbuild/env.sh"

NAC_ROOT="${NAC_ROOT:-$BR/nac-deps}"
DEPS="$NAC_ROOT/src"
BUILD="$NAC_ROOT/build"
export TMPDIR="${TMPDIR:-$BR/tmp}"
mkdir -p "$DEPS" "$BUILD/lib" "$BUILD/include" "$BUILD/obj" "$TMPDIR"

IOS_CLANG="${IOS_CLANG:-$LBIN/ios-clang}"
IOS_CLANGXX="${IOS_CLANGXX:-$LBIN/ios-clang++}"
LLVM_AR="${LLVM_AR:-$(command -v llvm-ar || echo "$LBIN/ar")}"
IOS_MIN_VER="${IOS_MIN_VER:-27.0}"

[ -x "$IOS_CLANG" ] || die "ios-clang not found at $IOS_CLANG"
[ -x "$IOS_CLANGXX" ] || die "ios-clang++ not found at $IOS_CLANGXX"
[ -d "$IOS_SDK" ] || die "IOS_SDK not found: $IOS_SDK"

UNICORN_URL="https://github.com/unicorn-engine/unicorn.git"
UNICORN_SHA="d568885d64c89db5b9a722f0c1bef05aa92f84ca"

IOSSTORE_URL="https://github.com/WindySha/iOSStore.git"
IOSSTORE_SHA="9883225cbacb7af257477d009eaa2ef1dda2abba"

fetch_git_sha() {
	local dst="$1" url="$2" sha="$3" label="$4"
	if [ -d "$dst/.git" ] && [ "$(git -C "$dst" rev-parse HEAD 2>/dev/null || true)" = "$sha" ]; then
		say "$label already at ${sha:0:12}"
		return 0
	fi
	say "Fetching $label (${sha:0:12})..."
	rm -rf "$dst"
	mkdir -p "$dst"
	git -C "$dst" init -q
	git -C "$dst" remote add origin "$url"
	git -C "$dst" fetch -q --depth 1 origin "$sha"
	git -C "$dst" checkout -q FETCH_HEAD
}

fetch_git_sha "$DEPS/unicorn-2.1.1" "$UNICORN_URL" "$UNICORN_SHA" "unicorn-2.1.1"
fetch_git_sha "$DEPS/iOSStore" "$IOSSTORE_URL" "$IOSSTORE_SHA" "WindySha/iOSStore"

# 1. Unicorn 2.1.1 (aarch64 target only, arm64 iOS strict W^X mprotect)
if [ ! -f "$BUILD/lib/libunicorn_arm64.a" ] || [ ! -f "$BUILD/include/unicorn/unicorn.h" ]; then
	say "Building Unicorn 2.1.1 aarch64 (arm64 iOS W^X)..."
	python3 - "$DEPS/unicorn-2.1.1" "$BUILD" "$IOS_SDK" "$JOBS" "$IOS_MIN_VER" "$IOS_CLANG" "$LLVM_AR" <<'PY'
import os, shutil, stat, subprocess, sys, tempfile
from pathlib import Path

src_orig = Path(sys.argv[1])
build_root = Path(sys.argv[2])
sdk = sys.argv[3]
jobs = sys.argv[4]
ios_min_ver = sys.argv[5]
ios_clang = sys.argv[6]
llvm_ar = sys.argv[7]

def replace_once(path: Path, old: str, new: str, label: str) -> None:
    text = path.read_text(encoding="utf-8")
    n = text.count(old)
    if n != 1:
        raise SystemExit(f"Unicorn patch mismatch ({label}) in {path}: found {n}")
    path.write_text(text.replace(old, new, 1), encoding="utf-8")

with tempfile.TemporaryDirectory(prefix="unicorn-ios-arm64-", dir=build_root) as td:
    work = Path(td)
    src = work / "src"
    bld = work / "bld"
    shutil.copytree(src_orig, src, ignore=shutil.ignore_patterns(".git"))

    # Strict W^X mprotect(RW <-> RX) patches for iOS arm64 (no MAP_JIT / SPRR)
    replace_once(
        src / "qemu/include/qemu/osdep.h",
        "#if defined(__APPLE__) && defined(HAVE_PTHREAD_JIT_PROTECT) && (defined(__arm__) || defined(__aarch64__))\n"
        "#define USE_MAP_JIT\n"
        "#endif",
        "#if 0 /* iOS arm64 strict W^X */\n"
        "#define USE_MAP_JIT\n"
        "#endif",
        "osdep.h USE_MAP_JIT",
    )
    ta = src / "qemu/accel/tcg/translate-all.c"
    replace_once(ta, "#define DEFAULT_CODE_GEN_BUFFER_SIZE_1 (1 * GiB)",
                 "#define DEFAULT_CODE_GEN_BUFFER_SIZE_1 (32 * MiB)", "code_gen_buf_size")
    replace_once(ta,
                 "    int prot = PROT_WRITE | PROT_READ | PROT_EXEC;\n"
                 "    int flags = MAP_PRIVATE | MAP_ANONYMOUS;",
                 "    int prot = PROT_WRITE | PROT_READ;\n"
                 "    int flags = MAP_PRIVATE | MAP_ANONYMOUS;", "alloc prot")
    replace_once(ta,
                 "#ifdef HAVE_PTHREAD_JIT_PROTECT\n"
                 "    tb_exec_unlock(cpu->uc);\n"
                 "#endif",
                 "    tb_exec_unlock(cpu->uc);", "tb_gen_code unlock")
    replace_once(ta,
                 "#if defined(__APPLE__) && defined(HAVE_PTHREAD_JIT_PROTECT) && defined(HAVE_SPRR) && (defined(__arm__) || defined(__aarch64__))\n"
                 "static bool tb_exec_is_locked(struct uc_struct *uc)\n"
                 "{\n"
                 "    return uc->current_executable;\n"
                 "}\n"
                 "\n"
                 "static void tb_exec_change(struct uc_struct *uc, bool executable)\n"
                 "{\n"
                 "    assert(uc->current_executable == thread_executable());\n"
                 "    if (uc->current_executable != executable) {\n"
                 "        jit_write_protect(executable);\n"
                 "        uc->current_executable = executable;\n"
                 "        assert(\n"
                 "            executable == thread_executable()\n"
                 "        );\n"
                 "    }\n"
                 "}\n"
                 "#else /* not needed on non-Darwin platforms */",
                 "#if defined(__APPLE__) && (defined(__arm__) || defined(__aarch64__))\n"
                 "static bool tb_exec_is_locked(struct uc_struct *uc)\n"
                 "{\n"
                 "    return uc->current_executable;\n"
                 "}\n"
                 "\n"
                 "static void tb_exec_change(struct uc_struct *uc, bool executable)\n"
                 "{\n"
                 "    if (!uc || !uc->tcg_ctx || !uc->tcg_ctx->initial_buffer || !uc->tcg_ctx->initial_buffer_size) {\n"
                 "        return;\n"
                 "    }\n"
                 "    if (uc->current_executable != executable) {\n"
                 "        int prot = executable ? (PROT_READ | PROT_EXEC) : (PROT_READ | PROT_WRITE);\n"
                 "        if (mprotect(uc->tcg_ctx->initial_buffer, uc->tcg_ctx->initial_buffer_size, prot) == 0) {\n"
                 "            uc->current_executable = executable;\n"
                 "        }\n"
                 "    }\n"
                 "}\n"
                 "#else /* not needed on non-Darwin platforms */",
                 "tb_exec_change")
    replace_once(
        src / "qemu/accel/tcg/cpu-exec.c",
        "    /* See if we can patch the calling TB. */\n"
        "    if (last_tb) {\n"
        "        tb_add_jump(last_tb, tb_exit, tb);\n"
        "    }",
        "    /* See if we can patch the calling TB. */\n"
        "    if (last_tb) {\n"
        "        tb_exec_unlock(cpu->uc);\n"
        "        tb_add_jump(last_tb, tb_exit, tb);\n"
        "    }",
        "cpu-exec.c tb_add_jump unlock",
    )

    wrapper = work / "ios-arm64-clang"
    wrapper.write_text(
        "#!/bin/sh\nset -e\nout=\"\"\nskip=0\n"
        "for a in \"$@\"; do\n"
        "  if [ \"$skip\" = 1 ]; then skip=0; continue; fi\n"
        "  case \"$a\" in -m64|-mcx16|-dynamiclib) continue;; -arch|-isysroot|-mmacosx-version-min*) skip=1; continue;; -mmacosx-version-min=*) continue;; esac\n"
        "  esc=$(printf \"%s\" \"$a\" | sed \"s/'/'\\\\\\\\''/g\")\n"
        "  out=\"$out '$esc'\"\n"
        "done\n"
        f"eval \"exec '{ios_clang}' -target arm64-apple-ios{ios_min_ver} -isysroot '{sdk}' $out\"\n",
        encoding="utf-8",
    )
    wrapper.chmod(wrapper.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)

    lt = work / "libtool"
    lt.write_text(
        f"#!/usr/bin/env python3\n"
        f"import subprocess, sys, os\n"
        f"args = sys.argv[1:]\n"
        f"out = None; libs = []\n"
        f"i = 0\n"
        f"while i < len(args):\n"
        f"    if args[i] == '-o': out = args[i+1]; i += 2\n"
        f"    elif args[i].startswith('-'): i += 1\n"
        f"    else: libs.append(args[i]); i += 1\n"
        f"if out and os.path.exists(out): os.unlink(out)\n"
        f"mri = f'CREATE {{out}}\\n' + ''.join(f'ADDLIB {{l}}\\n' for l in libs) + 'SAVE\\nEND\\n'\n"
        f"subprocess.run([{llvm_ar!r}, '-M'], input=mri, text=True, check=True)\n",
        encoding="utf-8",
    )
    lt.chmod(lt.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)

    env = dict(os.environ, IOS_SDK=sdk, IOS_MIN_VER=ios_min_ver, PATH=f"{work}:{os.environ.get('PATH', '')}")
    gen = ["-G", "Ninja"] if shutil.which("ninja") else []
    subprocess.run([
        "cmake", "-S", str(src), "-B", str(bld), *gen,
        "-DCMAKE_BUILD_TYPE=Release",
        "-DCMAKE_SYSTEM_NAME=Darwin",
        "-DCMAKE_SYSTEM_PROCESSOR=arm64",
        "-DCMAKE_C_COMPILER_WORKS=1",
        f"-DCMAKE_C_COMPILER={wrapper}",
        f"-DCMAKE_AR={llvm_ar}",
        f"-DCMAKE_RANLIB={shutil.which('llvm-ranlib') or 'true'}",
        f"-Dlib_tool={lt}",
        "-DBUILD_SHARED_LIBS=OFF",
        "-DUNICORN_BUILD_TESTS=OFF",
        "-DUNICORN_INSTALL=OFF",
        "-DUNICORN_ARCH=aarch64",
    ], env=env, check=True)

    cfg_h = bld / "config-host.h"
    cfg_txt = cfg_h.read_text(encoding="utf-8")
    if "HOST_AARCH64" not in cfg_txt:
        cfg_h.write_text(cfg_txt + "\n#define HOST_AARCH64 1\n", encoding="utf-8")

    subprocess.run(["cmake", "--build", str(bld), "--parallel", jobs], env=env, check=True)

    archives = [
        bld / "libunicorn-static.a",
        bld / "libunicorn-common.a",
        bld / "libaarch64-softmmu.a",
    ]
    out_lib = build_root / "lib/libunicorn_arm64.a"
    if out_lib.exists():
        out_lib.unlink()
    mri = f"CREATE {out_lib}\n" + "".join(f"ADDLIB {a}\n" for a in archives) + "SAVE\nEND\n"
    subprocess.run([llvm_ar, "-M"], input=mri, text=True, check=True)
    print(f"Built {out_lib} ({out_lib.stat().st_size} bytes)")

    inc_dst = build_root / "include/unicorn"
    if inc_dst.exists():
        shutil.rmtree(inc_dst)
    shutil.copytree(src / "include/unicorn", inc_dst)
PY
fi

# 2. WindySha/iOSStore MIT NAC subset (core + emu + assets + sap, arm64 iOS)
if [ ! -f "$BUILD/lib/libipa_nac_ios.a" ]; then
	say "Building WindySha/iOSStore MIT NAC subset (arm64 iOS)..."
	IPA_CPP="$DEPS/iOSStore/app/src/main/cpp"
	mkdir -p "$BUILD/obj/ipa_nac"
	IPA_CXXFLAGS="-target arm64-apple-ios${IOS_MIN_VER} -isysroot $IOS_SDK -std=c++20 -O2 -fPIC -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -I$IPA_CPP -isystem $BUILD/include"

	IPA_SRCS="
		core/bytes.cpp
		core/compress.cpp
		core/crypto.cpp
		core/crypto_aes.cpp
		core/crypto_p256.cpp
		core/crypto_rsa.cpp
		core/der.cpp
		core/error.cpp
		core/fmt.cpp
		core/fs.cpp
		core/http.cpp
		core/io.cpp
		core/json.cpp
		core/log.cpp
		core/operation.cpp
		core/strings.cpp
		core/timeutil.cpp
		core/url.cpp
		core/zip.cpp
		emu/unicorn_engine.cpp
		assets/apfs.cpp
		assets/decmpfs.cpp
		assets/dyld_cache.cpp
		assets/dyld_export.cpp
		assets/lzbitmap.cpp
		assets/lzfse.cpp
		assets/sap_aea.cpp
		assets/sap_archive.cpp
		assets/sap_remote.cpp
		assets/sap_system_os.cpp
		sap/arm64_compat.cpp
		sap/machfixups.cpp
		sap/machimage.cpp
		sap/sap_images.cpp
		sap/sap_machine.cpp
		sap/sap_prelinked.cpp
		sap/sap_shims.cpp
		sap/sap_util.cpp
	"

	IPA_OBJS=""
	ILIST="$BUILD/ipa_nac.list"
	: > "$ILIST"
	for rel in $IPA_SRCS; do
		flat="$(echo "$rel" | tr '/' '_')"
		obj="$BUILD/obj/ipa_nac/${flat%.cpp}.o"
		IPA_OBJS="$IPA_OBJS $obj"
		if [ ! -f "$obj" ]; then
			printf '%s\n' "$IPA_CPP/$rel|$obj" >> "$ILIST"
		fi
	done
	if [ -s "$ILIST" ]; then
		xargs -P "$JOBS" -I{} sh -c '
			src="${1%|*}"; obj="${1#*|}"
			'"$IOS_CLANGXX"' '"$IPA_CXXFLAGS"' -c "$src" -o "$obj"
		' _ {} < "$ILIST"
	fi

	rm -f "$BUILD/lib/libipa_nac_ios.a"
	"$LLVM_AR" rcs "$BUILD/lib/libipa_nac_ios.a" $IPA_OBJS
	say "Built $BUILD/lib/libipa_nac_ios.a"
fi

ls -lh "$BUILD/lib/libunicorn_arm64.a" "$BUILD/lib/libipa_nac_ios.a"
