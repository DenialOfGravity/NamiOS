#!/bin/bash
# Build the board-agnostic ARM64 NamiOS boot shim (`shim/out/Image` + `Image.lz4`)
# and wrap it into an Android boot image using `[boot]` packaging parameters from
# `devices/${NAMI_DEVICE:-redfin}/device.toml` (supporting header v2/v3/v4,
# partition_size, os_version, os_patch_level, header_cmdline, and optional AVB footer).
#
#   shim/build.sh [PAYLOAD] [OUT]   PAYLOAD: tools/mkpayload.py output (ramdisk);
#                                   none -> probe-only image
#   NAMI_DEVICE=redfin shim/build.sh "" OUT
#                                   select device.toml for packaging (Image itself is board-agnostic)
#   SHIM_CFLAGS=-DSHIM_SHOWLOG shim/build.sh "" OUT
#                                   show the logs on UFS on screen (showlog.c)
#   SHIM_CFLAGS="-DSHIM_NO_UFS_WRITE -DSHIM_HOLDLOG" shim/build.sh "" OUT
#                                   first-probe mode: never write UFS, hold log on screen
#
# Needs llvm + lld + lz4 + mkbootimg (AOSP) + avbtool (when avb_footer is enabled).
set -euo pipefail
cd "$(dirname "$0")"
ROOT=$(cd .. && pwd)
if [ -d /opt/homebrew/opt/llvm/bin ]; then
	LLVM=/opt/homebrew/opt/llvm/bin LLD=/opt/homebrew/opt/lld/bin
else
	LLVM=$(dirname "$(command -v clang)") LLD=$(dirname "$(command -v ld.lld)")
fi
CC="$LLVM/clang --target=aarch64-none-elf"
CFLAGS="-O2 -ffreestanding -nostdlib -fno-builtin -fno-pic -fno-pie -mgeneral-regs-only -mstrict-align
	-fno-stack-protector -fno-asynchronous-unwind-tables -Wall -Wextra ${SHIM_CFLAGS:-}"
SRCS="start.S shim.c copy.c bootscreen.c console.c decon.c log.c util.c mmu.c fdt.c adt.c loader.c ufs.c spmi.c sde.c showlog.c diag.c disptest.c gpuprobe.c gpufw.S smmuprobe.c ramlog.c"
mkdir -p out
objs=
for f in $SRCS; do
	$CC $CFLAGS -c "$f" -o "out/${f%.*}.o"
	objs="$objs out/${f%.*}.o"
done
# The image runs wherever the bootloader puts it with no relocation pass: only
# the header's image_size (start.o, linked at 0) may be an absolute address.
# (llvm-objdump, not readelf: the Linux toolchain has no llvm-readelf and the check passed without checking.)
rel=$($LLVM/llvm-objdump -r $(echo "$objs" | sed 's| out/start.o||'))
[[ $rel == *R_AARCH64_* ]] || { echo "error: no relocations listed: the check does not work" >&2; exit 1; }
if grep -q R_AARCH64_ABS64 <<<"$rel"; then
	grep -E 'file format|R_AARCH64_ABS64' <<<"$rel" >&2
	echo "error: absolute relocations in C objects" >&2
	exit 1
fi
$LLD/ld.lld -static -nostdlib -T shim.ld --build-id=none -N $objs -o out/shim.elf
$LLVM/llvm-objcopy -O binary out/shim.elf out/Image
# Bootloaders copy the file; pad to image_size so .bss/stacks exist as zeroed bytes.
size=$($LLVM/llvm-nm out/shim.elf | awk '$3=="_end"{print $1}')
truncate -s $((16#$size)) out/Image
# Google's ABL requires LZ4-compressed kernels (stock and TWRP are LZ4 frames).
lz4 -q -9 -B7 -f out/Image out/Image.lz4

if [ "${SHIM_IMAGE_ONLY:-0}" = "1" ]; then
	ls -l out/Image out/Image.lz4
	exit 0
fi

# Read [boot] packaging settings from devices/${NAMI_DEVICE:-redfin}/device.toml,
# falling back to safe defaults if packaging a standalone probe without a device pack.
DEV_NAME="${NAMI_DEVICE:-redfin}"
DEV_TOML="$ROOT/devices/$DEV_NAME/device.toml"
eval "$(python3 - "$DEV_TOML" <<'PY'
import os, shlex, sys, tomllib

path = sys.argv[1]
doc = {}
if os.path.isfile(path):
    with open(path, 'rb') as f:
        doc = tomllib.load(f)
boot = doc.get('boot') or {}
storage = doc.get('storage') or {}

def emit(k, v):
    print(f"{k}={shlex.quote(str(v))}")

ufs_part = str(storage.get("shim_ufs_write_partition") or "").strip()
if ufs_part.lower() == "none":
    ufs_part = ""

emit("BOOT_HDR_VER", boot.get("header_version", "3"))
emit("BOOT_PART_SIZE", boot.get("partition_size", 100663296))
emit("BOOT_EMBED_PAYLOAD", "1" if boot.get("embed_payload", False) else "0")
emit("BOOT_OS_VER", boot.get("os_version", "14.0.0"))
emit("BOOT_OS_PATCH", boot.get("os_patch_level", "2023-11"))
emit("BOOT_CMDLINE", boot.get("header_cmdline", "console=null"))
emit("BOOT_UFS_WRITE_PART", ufs_part)
emit("BOOT_AVB_FOOTER", "1" if boot.get("avb_footer", True) else "0")
emit("BOOT_AVB_NAME", boot.get("avb_partition_name", "boot"))
emit("BOOT_COMPRESS", boot.get("kernel_compression", "lz4"))
emit("BOOT_BASE", boot.get("base", ""))
emit("BOOT_PAGESIZE", boot.get("pagesize", ""))
emit("BOOT_KERNEL_OFF", boot.get("kernel_offset", ""))
emit("BOOT_RAMDISK_OFF", boot.get("ramdisk_offset", ""))
emit("BOOT_TAGS_OFF", boot.get("tags_offset", ""))
PY
)"

if [ -n "${1:-}" ] && [ "$BOOT_EMBED_PAYLOAD" != "1" ]; then
	cp "$1" out/ramdisk.bin
else
	# Bootloaders dislike a zero-size ramdisk on some builds: an empty newc cpio.
	if command -v cpio >/dev/null; then
		(cd out && rm -rf rd && mkdir rd && cd rd && find . | cpio -o -H newc --quiet | gzip -9 > ../ramdisk.bin)
	else
		python3 -I - out/ramdisk.bin <<'PY'
import gzip, sys
def ent(name, mode, nlink):
    n = name.encode() + b'\0'
    h = b'070701' + b''.join(b'%08X' % v for v in (0, mode, 0, 0, nlink, 0, 0, 0, 0, 0, 0, len(n), 0))
    h += n
    return h + b'\0' * (-len(h) % 4)
data = ent('.', 0o40755, 2) + ent('TRAILER!!!', 0, 1)
data += b'\0' * (-len(data) % 512)
open(sys.argv[1], 'wb').write(gzip.compress(data, 9))
PY
	fi
fi

find_tool() {
	local var="$1" bin="$2"
	shift 2
	if [ -n "${!var:-}" ]; then
		echo "${!var}"
		return 0
	fi
	if command -v "$bin" >/dev/null 2>&1; then
		command -v "$bin"
		return 0
	fi
	local p
	for p in "$@"; do
		if [ -f "$p" ]; then
			echo "python3 $p"
			return 0
		fi
	done
	echo "error: $bin not found (set $var)" >&2
	return 1
}

MKBOOTIMG=$(find_tool MKBOOTIMG mkbootimg \
	"$ROOT/downloads/mkbootimg/mkbootimg.py" \
	"$HOME/redfin27-build/src/mkbootimg/mkbootimg.py" \
	"$HOME/redfin-build/tools/mkbootimg/mkbootimg.py")

KERNEL_RAW="out/Image"
if [ -n "${1:-}" ] && [ "$BOOT_EMBED_PAYLOAD" = "1" ]; then
	cp out/Image out/Image.embedded
	python3 - out/Image.embedded "$1" <<'PY'
import os, struct, sys

img_path, pay_path = sys.argv[1], sys.argv[2]
with open(img_path, 'r+b') as fh:
    fh.seek(0, os.SEEK_END)
    end_off = fh.tell()
    pad = (-end_off) & 15
    if pad:
        fh.write(b'\x00' * pad)
    with open(pay_path, 'rb') as pf:
        pay = pf.read()
    fh.write(pay)
    total = fh.tell()
    if total > (96 << 20):
        raise SystemExit(f"embedded image too large for 96 MiB Boot v4 kernel slot: {total} bytes")
    fh.seek(16)
    fh.write(struct.pack('<Q', total))
PY
	KERNEL_RAW="out/Image.embedded"
fi

KERNEL_BIN="out/Image.lz4"
if [ "$BOOT_COMPRESS" = "none" ] || [ "$BOOT_COMPRESS" = "raw" ]; then
	KERNEL_BIN="$KERNEL_RAW"
elif [ "$BOOT_COMPRESS" = "gzip" ]; then
	gzip -9 -c "$KERNEL_RAW" > out/Image.gz
	KERNEL_BIN="out/Image.gz"
elif [ "$KERNEL_RAW" != "out/Image" ]; then
	lz4 -q -9 -B7 -f "$KERNEL_RAW" out/Image.embedded.lz4
	KERNEL_BIN="out/Image.embedded.lz4"
fi

# Probe-only images carry no payload ADT: pass the device pack's explicit UFS write
# partition via boot image cmdline (leaving out/Image and out/Image.lz4 board-agnostic
# and default-deny). Unknown/empty packs omit the arg -> zero UFS writes.
EFFECTIVE_CMDLINE="$BOOT_CMDLINE"
if [ -z "${1:-}" ] && [ -n "$BOOT_UFS_WRITE_PART" ]; then
	case "${SHIM_CFLAGS:-}" in
	*SHIM_NO_UFS_WRITE*|*SHIM_SKIP_UFS*) ;;
	*) EFFECTIVE_CMDLINE="${EFFECTIVE_CMDLINE:+$EFFECTIVE_CMDLINE }nami.shim_ufs_write=$BOOT_UFS_WRITE_PART" ;;
	esac
fi

OUT=${2:-out/shim-boot.img}
MK_ARGS=(
	--header_version "$BOOT_HDR_VER"
	--kernel "$KERNEL_BIN"
	--os_version "$BOOT_OS_VER"
	--os_patch_level "$BOOT_OS_PATCH"
	--cmdline "$EFFECTIVE_CMDLINE"
	-o "$OUT"
)
if [ "$BOOT_HDR_VER" != "4" ] || [ "$BOOT_EMBED_PAYLOAD" != "1" ]; then
	MK_ARGS+=(--ramdisk out/ramdisk.bin)
fi
if [ "$BOOT_HDR_VER" = "0" ] || [ "$BOOT_HDR_VER" = "1" ] || [ "$BOOT_HDR_VER" = "2" ]; then
	[ -n "$BOOT_BASE" ]        && MK_ARGS+=(--base "$BOOT_BASE")
	[ -n "$BOOT_PAGESIZE" ]    && MK_ARGS+=(--pagesize "$BOOT_PAGESIZE")
	[ -n "$BOOT_KERNEL_OFF" ]  && MK_ARGS+=(--kernel_offset "$BOOT_KERNEL_OFF")
	[ -n "$BOOT_RAMDISK_OFF" ] && MK_ARGS+=(--ramdisk_offset "$BOOT_RAMDISK_OFF")
	[ -n "$BOOT_TAGS_OFF" ]    && MK_ARGS+=(--tags_offset "$BOOT_TAGS_OFF")
	if [ "$BOOT_HDR_VER" = "2" ] && [ -n "${SHIM_DTB:-}" ]; then
		MK_ARGS+=(--dtb "$SHIM_DTB")
	fi
fi
$MKBOOTIMG "${MK_ARGS[@]}"

if [ "$BOOT_AVB_FOOTER" = "1" ]; then
	AVBTOOL=$(find_tool AVBTOOL avbtool \
		"$ROOT/downloads/avb/avbtool.py" \
		"$HOME/redfin27-build/src/avb/avbtool.py" \
		"$HOME/redfin-build/tools/avb/avbtool.py")
	$AVBTOOL add_hash_footer --image "$OUT" \
		--partition_size "$BOOT_PART_SIZE" --partition_name "$BOOT_AVB_NAME"
fi
ls -l out/Image out/Image.lz4 "$OUT"
