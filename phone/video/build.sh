#!/bin/bash
# SYS-04: build the VideoToolbox hardware decoder and encoder plug-ins for iOS 27.3 into out/.
#   out/ExampleIPB.videodecoder   goes to /System/Library/VideoDecoders/ExampleIPB.videodecoder, a slot that
#     VideoToolbox (24C69 vtLoadVideoDecodersGuts, 0x18f3b20a8) dlopens in every process that decodes and that iOS
#     leaves empty. H.264, HEVC Main and Main 10.
#   out/ExampleIPB.videoencoder   the same for /System/Library/VideoEncoders/ (ExampleIPBEncoderRegister): H.264, HEVC.
# Both run in videocodecd. Each is a client of the kernel driver (IOService SweetVenus, xnu/src/bsd/dev/nami/qcom/nami_venus.c).
# arm64e cpusubtype 0x80000002 + 8-byte LC_SYMTAB.stroff as for every library loaded into iOS processes (learnings
# macho L1), then an ad hoc signature. Sources from ios-redfin phone/video (MIT, see CREDITS.md).
set -euo pipefail
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)
. "$ROOT/tools/agent/localbuild/env.sh"
CC="${IOS_CC:-$LBIN/ios-cc}"
LDID="${LDID:-$TC/bin/ldid}"
rm -rf out; mkdir -p out
plugin() {	# decoder|encoder SOURCES...
	local kind=$1 o=out/ExampleIPB.video$1; shift
	"$CC" -O2 -Wall -Wextra -Wno-unused-parameter -Wno-unguarded-availability-new -fvisibility=hidden -dynamiclib \
		-install_name "/System/Library/Video${kind^}s/ExampleIPB.video$kind" \
		-framework CoreFoundation -framework CoreMedia -framework CoreVideo -framework IOSurface -framework VideoToolbox \
		-framework IOKit -I../tools -o "$o" "$@" 2>&1 | { grep -v -e "was built for newer 'iOS' version" -e "does not support linking for platform iOS" || true; }
	[ -f "$o" ] || { echo "FAILED: $o"; exit 1; }
	python3 -I ../../tools/fix-ios27-macho.py --arm64e "$o"
	if [ -x "$LDID" ]; then "$LDID" -Cadhoc -S "$o"; else codesign -f -s - "$o"; fi
}
plugin decoder vtvenus.c venus_hevc.c ../tools/venus_h264.c
plugin encoder vtvenc.c
ls -l out
