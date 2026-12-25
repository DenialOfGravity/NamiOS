#!/bin/bash
# SYS-04: build SweetCamera.dylib (cameracaptured ISP device vendor & hooks for Pixel 5 on iOS 27.3) into out/.
# arm64e cpusubtype 0x80000002 + 8-byte LC_SYMTAB.stroff + ad hoc signature (learnings macho L1).
# Adapted from ios-redfin phone/audio + HakiOS components/camera (MIT, see CREDITS.md).
set -euo pipefail
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)
. "$ROOT/tools/agent/localbuild/env.sh"
CC="${IOS_CC:-$LBIN/ios-cc}"
LDID="${LDID:-$TC/bin/ldid}"
rm -rf out; mkdir -p out
O=out/SweetCamera.dylib
"$CC" -O2 -Wall -Wno-unused-parameter -Wno-unused-function -Wno-deprecated-declarations \
	-Wno-unguarded-availability-new -dynamiclib \
	-install_name "/var/local/lib/SweetCamera.dylib" \
	-framework CoreFoundation -framework CoreMedia -framework CoreVideo -framework IOSurface -lobjc \
	-o "$O" inject_media.c camera_device.c camera_isp.c 2>&1 \
	| { grep -v -e "was built for newer 'iOS' version" -e "does not support linking for platform iOS" || true; }
[ -f "$O" ] || { echo "FAILED: $O"; exit 1; }
python3 -I "$ROOT/tools/fix-ios27-macho.py" --arm64e "$O"
if [ -x "$LDID" ]; then "$LDID" -Cadhoc -S "$O"; else codesign -f -s - "$O"; fi
ls -lh "$O"
