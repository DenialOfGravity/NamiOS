#!/bin/bash
# Cross-compile clean-room Store SAP-200 + KBSYNC dependencies for iOS 27.3 (arm64 non-PAC):
#   1. MbedTLS 3.6.2 (Apache-2.0; libmbedcrypto.a + libmbedx509.a)
#   2. apple-auth v0.1.3 (MIT; libapple_auth.a: SAP-200 + Store KBSYNC)
#
# All fetched sources and built static libraries stay out of git under
# $BR/sap-deps (default: ~/redfin27-build/sap-deps).
set -euo pipefail

DIR="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$DIR/../.." && pwd)"

# shellcheck source=../../tools/agent/localbuild/env.sh
. "$REPO/tools/agent/localbuild/env.sh"

SAP_ROOT="${SAP_ROOT:-$BR/sap-deps}"
DEPS="$SAP_ROOT/src"
BUILD="$SAP_ROOT/build"
export TMPDIR="${TMPDIR:-$BR/tmp}"
mkdir -p "$DEPS" "$BUILD/lib" "$BUILD/include/apple_auth" "$BUILD/obj/mbedtls" "$BUILD/obj/apple_auth" "$TMPDIR"

IOS_CLANG="${IOS_CLANG:-$LBIN/ios-clang}"
IOS_CLANGXX="${IOS_CLANGXX:-$LBIN/ios-clang++}"
LLVM_AR="${LLVM_AR:-$(command -v llvm-ar || echo "$LBIN/ar")}"
IOS_MIN_VER="${IOS_MIN_VER:-27.0}"

[ -x "$IOS_CLANG" ] || die "ios-clang not found at $IOS_CLANG"
[ -x "$IOS_CLANGXX" ] || die "ios-clang++ not found at $IOS_CLANGXX"
[ -d "$IOS_SDK" ] || die "IOS_SDK not found: $IOS_SDK"

APPLE_AUTH_URL="https://github.com/apple-auth/apple-auth.git"
APPLE_AUTH_SHA="98c862f7bebc8283a9b87f1578e703f0765dc81d"

MBEDTLS_VER="3.6.2"
MBEDTLS_URL="https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-${MBEDTLS_VER}/mbedtls-${MBEDTLS_VER}.tar.bz2"
MBEDTLS_SHA256="8b54fb9bcf4d5a7078028e0520acddefb7900b3e66fec7f7175bb5b7d85ccdca"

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

fetch_git_sha "$DEPS/apple-auth" "$APPLE_AUTH_URL" "$APPLE_AUTH_SHA" "apple-auth v0.1.3"

MBED_DIR="$DEPS/mbedtls-${MBEDTLS_VER}"
MBED_TAR="$DEPS/mbedtls-${MBEDTLS_VER}.tar.bz2"
if [ ! -d "$MBED_DIR/library" ]; then
	if [ ! -f "$MBED_TAR" ]; then
		say "Downloading mbedtls-${MBEDTLS_VER}.tar.bz2..."
		curl -fsSL -o "$MBED_TAR.tmp" "$MBEDTLS_URL"
		mv "$MBED_TAR.tmp" "$MBED_TAR"
	fi
	got_sha="$(sha256sum "$MBED_TAR" | awk '{print $1}')"
	if [ "$got_sha" != "$MBEDTLS_SHA256" ]; then
		rm -f "$MBED_TAR"
		die "mbedtls-${MBEDTLS_VER}.tar.bz2 SHA-256 mismatch: got $got_sha, want $MBEDTLS_SHA256"
	fi
	say "Extracting mbedtls-${MBEDTLS_VER}..."
	rm -rf "$MBED_DIR"
	tar -xjf "$MBED_TAR" -C "$DEPS"
else
	say "mbedtls-${MBEDTLS_VER} already extracted"
fi

# 1. Static export.h for apple-auth
cat > "$BUILD/include/apple_auth/export.h" <<'EOF'
#ifndef APPLE_AUTH_EXPORT_H
#define APPLE_AUTH_EXPORT_H
#define APPLE_AUTH_EXPORT
#define APPLE_AUTH_NO_EXPORT
#define APPLE_AUTH_DEPRECATED
#define APPLE_AUTH_DEPRECATED_EXPORT
#define APPLE_AUTH_DEPRECATED_NO_EXPORT
#endif
EOF

# 2. MbedTLS 3.6.2 (libmbedcrypto.a + libmbedx509.a, arm64 iOS non-PAC)
if [ ! -f "$BUILD/lib/libmbedcrypto.a" ] || [ ! -f "$BUILD/lib/libmbedx509.a" ]; then
	say "Building MbedTLS ${MBEDTLS_VER} (arm64 iOS)..."
	MBED_CFLAGS="-target arm64-apple-ios${IOS_MIN_VER} -isysroot $IOS_SDK -O2 -fPIC -I$MBED_DIR/include -I$MBED_DIR/library"

	CRYPTO_OBJS=""
	X509_OBJS=""
	MLIST="$BUILD/mbed.list"
	: > "$MLIST"
	for src in "$MBED_DIR"/library/*.c; do
		base="$(basename "$src" .c)"
		case "$base" in
			ssl_*|debug|net_sockets|mps_*) continue ;;
		esac
		obj="$BUILD/obj/mbedtls/$base.o"
		case "$base" in
			x509*|pkcs7) X509_OBJS="$X509_OBJS $obj" ;;
			*) CRYPTO_OBJS="$CRYPTO_OBJS $obj" ;;
		esac
		if [ ! -f "$obj" ]; then
			printf '%s\n' "$src|$obj" >> "$MLIST"
		fi
	done
	if [ -s "$MLIST" ]; then
		xargs -P "$JOBS" -I{} sh -c '
			src="${1%|*}"; obj="${1#*|}"
			'"$IOS_CLANG"' '"$MBED_CFLAGS"' -c "$src" -o "$obj"
		' _ {} < "$MLIST"
	fi

	rm -f "$BUILD/lib/libmbedcrypto.a" "$BUILD/lib/libmbedx509.a"
	"$LLVM_AR" rcs "$BUILD/lib/libmbedcrypto.a" $CRYPTO_OBJS
	"$LLVM_AR" rcs "$BUILD/lib/libmbedx509.a" $X509_OBJS
	say "Built libmbedcrypto.a and libmbedx509.a"
fi

# 3. apple-auth v0.1.3 (SAP-200 + Store KBSYNC + crypto, arm64 iOS non-PAC)
if [ ! -f "$BUILD/lib/libapple_auth.a" ]; then
	say "Building apple-auth v0.1.3 (arm64 iOS)..."
	AA="$DEPS/apple-auth"
	AA_CXXFLAGS="-target arm64-apple-ios${IOS_MIN_VER} -isysroot $IOS_SDK -std=c++20 -O2 -fPIC -DAPPLE_AUTH_STATIC_DEFINE -I$BUILD/include -I$AA/include -I$AA/src -I$MBED_DIR/include"

	AA_SRCS="
		src/adi/android.cpp
		src/adi/core.cpp
		src/adi/file_key/mutation.cpp
		src/adi/key_derivation.cpp
		src/adi/mac.cpp
		src/adi/otp.cpp
		src/adi/parameters.cpp
		src/adi/provisioning.cpp
		src/adi/provisioning/mixer.cpp
		src/adi/provisioning/seed.cpp
		src/adi/state.cpp
		src/crypto/crypto.cpp
		src/crypto/session_crypto.cpp
		src/crypto/srp.cpp
		src/sap/certificate.cpp
		src/sap/session.cpp
		src/store/core.cpp
	"

	AA_OBJS=""
	ALIST="$BUILD/aa.list"
	: > "$ALIST"
	for rel in $AA_SRCS; do
		flat="$(echo "$rel" | tr '/' '_')"
		obj="$BUILD/obj/apple_auth/${flat%.cpp}.o"
		AA_OBJS="$AA_OBJS $obj"
		if [ ! -f "$obj" ]; then
			printf '%s\n' "$AA/$rel|$obj" >> "$ALIST"
		fi
	done
	if [ -s "$ALIST" ]; then
		xargs -P "$JOBS" -I{} sh -c '
			src="${1%|*}"; obj="${1#*|}"
			'"$IOS_CLANGXX"' '"$AA_CXXFLAGS"' -c "$src" -o "$obj"
		' _ {} < "$ALIST"
	fi

	rm -f "$BUILD/lib/libapple_auth.a"
	"$LLVM_AR" rcs "$BUILD/lib/libapple_auth.a" $AA_OBJS
	say "Built libapple_auth.a"
fi

ls -lh "$BUILD/lib/libmbedcrypto.a" "$BUILD/lib/libmbedx509.a" "$BUILD/lib/libapple_auth.a"
