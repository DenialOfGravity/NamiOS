#!/bin/bash
# wake-top.sh [--kernel BUILD_DIR] [--image-dir IMG_DIR] [--kexts KEXTS_DIR] [--file SAVED] [--irq] [--reset] [--secs N]
# Symbolised nami.power.wake_top (xnu 1310 kernel_task wakeup profiler) from the phone.
#   nami.power.wake_prof must be 1 (pa27 state set nami.power.wake_prof 1 --temp); --reset clears the counts first and,
#   with --secs N, waits N s before reading (rates per second are shown from the header's "ms").
#   --file reads a saved `sctl nami.power.wake_top` output instead of the phone (no pa27 call).
#   --irq also prints nami.power.irq_top (INTID counts).
# Addresses: raw (slid) kernel VAs; the header's "slide" (vm_kernel_slide) is subtracted, then looked up with llvm-nm in
# BUILD_DIR/kernel.{release,development}.nami.gz plus prelinked drop-in .kext symbols merged via tools/agent/kext_syms.py from
# IMG_DIR/mkpayload.log (default: the active booted image from phonelog.py / agent/last-boot.txt + its README.txt).
# Events are data addresses (a driver's wait channel), cont/bt are code. Unresolved heap addresses stay raw.
set -uo pipefail
HERE=$(dirname "$(readlink -f "$0")")
. "$HERE/pf-env.sh"
PA_BIN=${PA_BIN:-$(dirname "$(readlink -f "${BASH_SOURCE[0]}")")/pa}
pa27() { "$PA_BIN" "$@"; }	# pa27 of this checkout, never ~/bin/pa (iOS 16)
KDIR= IMGDIR= KEXTS_DIR= FILE= IRQ=0 RESET=0 SECS=0
while [ $# -gt 0 ]; do
	case $1 in
	--kernel) KDIR=$2; shift;;
	--image-dir) IMGDIR=$2; shift;;
	--kexts) KEXTS_DIR=$2; shift;;
	--file) FILE=$2; shift;;
	--irq) IRQ=1;;
	--reset) RESET=1;;
	--secs) SECS=$2; shift;;
	-h|--help) sed -n 2,12p "$0"; exit 0;;
	*) echo "unknown arg $1"; exit 2;;
	esac
	shift
done
if [ -z "$IMGDIR" ]; then
	lb=$(python3 -c 'import sys; sys.path.insert(0, sys.argv[1]); import phonelog; print(phonelog.running_image() or "")' "$HERE" 2>/dev/null || true)
	[ -n "$lb" ] || lb=$(cat "$PF/agent/last-boot.txt" 2>/dev/null || true)
	[ -n "$lb" ] && [ -d "$PF/$lb" ] && IMGDIR=$PF/$lb
fi
if [ -z "$KDIR" ] && [ -n "$IMGDIR" ]; then
	KDIR=$(sed -n 's|^kernel[[:space:]]\+\(builds/xnu/[^/[:space:]]*\).*|\1|p' "$IMGDIR/README.txt" 2>/dev/null | head -1)
	[ -n "$KDIR" ] && KDIR=$PF/$KDIR
fi
KGZ=""
for _kn in kernel.release.nami.gz kernel.development.nami.gz kernel.release.sweet.gz kernel.development.sweet.gz; do
	[ -f "$KDIR/$_kn" ] && { KGZ="$KDIR/$_kn"; break; }
done
[ -n "$KGZ" ] || { echo "no kernel.{development,release}.{nami,sweet}.gz in '$KDIR' (use --kernel builds/xnu/DIR)"; exit 1; }
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
if [ -n "$FILE" ]; then
	cp "$FILE" "$TMP/top.txt"
else
	if [ "$RESET" = 1 ]; then
		pa27 sh '/var/local/bin/sctl nami.power.wake_reset 1' >/dev/null
		[ "$SECS" -gt 0 ] && sleep "$SECS"
	fi
	pa27 sh '/var/local/bin/sctl nami.power.wake_top' > "$TMP/top.txt" || { echo "pa27 sh failed"; exit 1; }
	[ "$IRQ" = 1 ] && pa27 sh '/var/local/bin/sctl nami.power.irq_top' > "$TMP/irq.txt"
fi
# symbol table (cached beside the other symbolisers' kernels)
SYMS=$PF/work/syms/$(basename "$KDIR").nm
mkdir -p "$PF/work/syms"
if [ ! -s "$SYMS" ]; then
	gzip -dc "$KGZ" > "$TMP/kernel"
	llvm-nm -n --defined-only "$TMP/kernel" 2>/dev/null | awk 'NF==3 && $2!~/[aA]/' > "$SYMS"
	[ -s "$SYMS" ] || { echo "llvm-nm found no symbols in $KDIR's kernel"; exit 1; }
fi
KEXT_SYMS=$TMP/kext.nm
: > "$KEXT_SYMS"
if [ -n "$IMGDIR" ] && [ -f "$IMGDIR/mkpayload.log" ]; then
	if [ -n "$KEXTS_DIR" ]; then
		python3 "$HERE/kext_syms.py" --image-dir "$IMGDIR" --kexts "$KEXTS_DIR" --include-data --dump-nm > "$KEXT_SYMS" 2>/dev/null || : > "$KEXT_SYMS"
	else
		python3 "$HERE/kext_syms.py" --image-dir "$IMGDIR" --include-data --dump-nm > "$KEXT_SYMS" 2>/dev/null || : > "$KEXT_SYMS"
	fi
fi
python3 - "$SYMS" "$KEXT_SYMS" "$TMP/top.txt" "$TMP/irq.txt" "$KDIR" <<'PY'
import bisect, os, re, sys
syms, kext_syms_path, top, irq, kdir = sys.argv[1:6]
rows = []
for path in (syms, kext_syms_path):
    if path and os.path.isfile(path):
        for l in open(path):
            parts = l.split(None, 2)
            if len(parts) == 3:
                rows.append((int(parts[0], 16), parts[2].strip()))
rows.sort(key=lambda r: r[0])
A = [r[0] for r in rows]
N = [r[1] for r in rows]
txt = open(top).read()
txt = re.sub(r'^nami\.power\.wake_top:\s*', '', txt)
m = re.search(r'prof (\d+) ms (\d+) slide 0x([0-9a-f]+)', txt)
if not m:
    print(txt); sys.exit('no nami.power.wake_top header (kernel without 1310?)')
prof, ms, slide = int(m.group(1)), int(m.group(2)), int(m.group(3), 16)
def sym(x):
    if x == 0:
        return '0'
    u = x - slide
    i = bisect.bisect_right(A, u) - 1
    if i < 0 or u - A[i] > 0x100000:
        return hex(x)
    off = u - A[i]
    return N[i] + ('+0x%x' % off if off else '')
print('kernel %s  slide 0x%x  profiler %s  counted %.1f s' % (os.path.basename(kdir), slide, 'on' if prof else 'OFF', ms / 1000))
sec = max(ms / 1000.0, 0.001)
for l in txt.splitlines():
    f = l.split()
    if len(f) == 7 and f[0].startswith('0x'):
        ev, cont = int(f[0], 16), int(f[1], 16)
        aw, to, ot, tid = int(f[2]), int(f[3]), int(f[4]), f[5]
        bt = [int(x, 16) for x in f[6].split(',')]
        print('%7.1f/s  aw %-7d to %-7d ot %-4d tid %-6s ev %s%s' % ((aw + to + ot) / sec, aw, to, ot, tid, sym(ev),
              ('  cont ' + sym(cont)) if cont else ''))
        print('           <- ' + ' <- '.join(sym(b) for b in bt if b))
    elif not l.startswith('#'):
        print(l)
if os.path.exists(irq):
    t = re.sub(r'^nami\.power\.irq_top:\s*', '', open(irq).read())
    print('\nIRQs by INTID (SPI n = INTID - 32):')
    for l in t.splitlines():
        f = l.split()
        if len(f) == 2 and f[0].isdigit():
            print('  %4s  %8s  %7.1f/s' % (f[0], f[1], int(f[1]) / sec))
        elif not l.startswith('#'):
            print('  ' + l)
PY
