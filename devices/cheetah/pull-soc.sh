#!/bin/bash
# Pull this device's live FDT (/sys/firmware/fdt) over adb (Android with su, or TWRP)
# and run tools/soc-args.py or inspect the live tree.
#
#   ./devices/cheetah/pull-soc.sh            # write devices/cheetah/soc.args (or inspect FDT)
#   ./devices/cheetah/pull-soc.sh --dump OUT # save raw live FDT to OUT (keep out of git: contains serials)
#   ./devices/cheetah/pull-soc.sh --check    # compare against device.toml
#
# Read-only on the phone; temporary FDT dumps (which carry device serials) are deleted on exit.
set -e -o pipefail
here=$(cd "$(dirname "$0")" && pwd)
dev=$(basename "$here")
cd "$here/../.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
adb get-state >/dev/null
if ! adb pull /sys/firmware/fdt "$tmp/fdt" >/dev/null 2>&1; then
	stage="/data/local/tmp/${dev}-fdt"
	adb shell "su -c 'cat /sys/firmware/fdt > $stage && chmod 644 $stage'" >/dev/null 2>&1 || true
	got=0; adb pull "$stage" "$tmp/fdt" >/dev/null 2>&1 || got=1
	adb shell "su -c 'rm -f $stage'" >/dev/null 2>&1 || true
	[ "$got" -eq 0 ] || { echo "pull-soc.sh: cannot read /sys/firmware/fdt over adb, with or without su"; exit 1; }
fi
if [ "${1:-}" = --dump ] && [ -n "${2:-}" ]; then
	cp "$tmp/fdt" "$2"
	echo "pull-soc.sh: saved live FDT to $2 (contains device serial — keep out of git)"
	exit 0
fi
if [ "${1:-}" = --check ] || [ "${1:-}" = --emit-toml ]; then
	exec python3 -I tools/soc-args.py "$tmp/fdt" "$1"
fi
python3 -I tools/soc-args.py "$tmp/fdt" > "$tmp/soc.args"
cp "$tmp/soc.args" "$here/soc.args"
cat "$here/soc.args"
echo "pull-soc.sh: wrote ${here#$PWD/}/soc.args"
