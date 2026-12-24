#!/bin/bash
# SYS-04: build the VideoToolbox hardware decoder plug-in (H.264, HEVC Main and Main 10) for iOS 27.3 into out/.
#   out/ExampleIPB.videodecoder   goes to /System/Library/VideoDecoders/ExampleIPB.videodecoder, a slot that
#     VideoToolbox (24C69 vtLoadVideoDecodersGuts, 0x18f3b20a8) dlopens in every process that decodes and that iOS
#     leaves empty. It is a client of the kernel driver (IOService SweetVenus, xnu/src/bsd/dev/sweet_venus.c).
# arm64e cpusubtype 0x80000002 + 8-byte LC_SYMTAB.stroff as for every library loaded into iOS processes (learnings
# macho L1), then an ad hoc signature. Sources from ios-redfin phone/video (MIT, see CREDITS.md).
set -euo pipefail
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)
. "$ROOT/tools/agent/localbuild/env.sh"
CC="${IOS_CC:-$LBIN/ios-cc}"
LDID="${LDID:-$TC/bin/ldid}"
O=out/ExampleIPB.videodecoder
rm -rf out; mkdir -p out
"$CC" -O2 -Wall -Wextra -Wno-unused-parameter -Wno-unguarded-availability-new -fvisibility=hidden -dynamiclib \
	-install_name /System/Library/VideoDecoders/ExampleIPB.videodecoder \
	-framework CoreFoundation -framework CoreMedia -framework CoreVideo -framework IOSurface -framework VideoToolbox \
	-framework IOKit -I../tools -o "$O" vtvenus.c venus_hevc.c ../tools/venus_h264.c 2>&1 | { grep -v "was built for newer 'iOS' version" || true; }
[ -f "$O" ] || { echo "FAILED: $O"; exit 1; }
python3 -I ../../tools/fix-ios27-macho.py --arm64e "$O"
if [ -x "$LDID" ]; then "$LDID" -Cadhoc -S "$O"; else codesign -f -s - "$O"; fi
ls -l out
