#!/usr/bin/env python3
"""irq-pc.py TRACE.swtr --kernel BUILD_DIR --slide 0xN [--image-dir DIR] [--kexts DIR] [--tid N | --proc NAME] [--top N]

CPU-01: where a thread spends its CPU, from the interrupted PC that every DBG_MACH_EXCP_INTR start event carries
(arg2 = pc, arg3 = 1 for user mode). A free sampler for kernel threads, which 'p prof' cannot see (tooling L21): the
samples are the interrupts that hit the thread, so code that runs with interrupts masked shows up at the unmask point.
--slide: the first line of nami.power.wake_top. Kernel symbols come from BUILD_DIR/kernel.{release,development}.nami(.gz), with
drop-in .kext symbols merged via kext_syms.py when --image-dir (or the active booted image) has mkpayload.log.
"""
import argparse, bisect, collections, gzip, importlib.util, os, re, subprocess, sys, tempfile

here = os.path.dirname(os.path.abspath(__file__))
if here not in sys.path:
    sys.path.insert(0, here)
import kext_syms

spec = importlib.util.spec_from_file_location('st', os.path.join(here, 'nami-trace.py'))
st = importlib.util.module_from_spec(spec)
spec.loader.exec_module(st)


def symbols(kdir):
    kpath = next(
        (os.path.join(kdir, n) for n in (
            'kernel.release.nami.gz', 'kernel.development.nami.gz',
            'kernel.release.nami', 'kernel.development.nami',
            'kernel.release.sweet.gz', 'kernel.development.sweet.gz',
        ) if os.path.exists(os.path.join(kdir, n))),
        os.path.join(kdir, 'kernel.release.nami.gz'),
    )
    if kpath.endswith('.gz'):
        with tempfile.NamedTemporaryFile() as f:
            f.write(gzip.open(kpath).read())
            f.flush()
            out = subprocess.run(['llvm-nm', '-n', '--defined-only', f.name], capture_output=True, text=True).stdout
    else:
        out = subprocess.run(['llvm-nm', '-n', '--defined-only', kpath], capture_output=True, text=True).stdout
    rows = [l.split() for l in out.splitlines()]
    rows = [(int(r[0], 16), r[2]) for r in rows if len(r) == 3 and r[1] in 'tTsS']
    return [r[0] for r in rows], [r[1] for r in rows]


def resolve_pc(pc_raw, slide, addrs, names, kext_table=None):
    """Resolve an interrupted kernel PC against loaded .kext symbols first, then base kernel symbols."""
    u = pc_raw - slide
    if kext_table:
        kres = kext_syms.resolve_addr(kext_table, u, max_off=0x20000, fmt='name')
        if kres is not None:
            return kres
    i = bisect.bisect_right(addrs, u) - 1
    return names[i] if i >= 0 and u - addrs[i] < 0x20000 else hex(pc_raw)


def _auto_image_dir(kdir):
    """Return the active booted image dir only if its README.txt matches kdir."""
    cand = kext_syms.find_booted_image_dir()
    if not cand:
        return None
    readme = os.path.join(cand, 'README.txt')
    if not os.path.isfile(readme):
        return None
    try:
        m = re.search(r'^kernel\s+builds/xnu/([^/\s]+)', open(readme, errors='replace').read(), re.M)
    except OSError:
        return None
    if m and m.group(1) == os.path.basename(os.path.abspath(kdir)):
        return cand
    return None


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('trace')
    ap.add_argument('--kernel', required=True)
    ap.add_argument('--image-dir', help='boot image directory containing mkpayload.log for .kext symbolication')
    ap.add_argument('--kexts', help='directory containing .kext Mach-O files (overrides README.txt / $NAMI_KEXTS_DIR)')
    ap.add_argument('--slide', type=lambda x: int(x, 0), default=0)
    ap.add_argument('--tid', type=int)
    ap.add_argument('--proc')
    ap.add_argument('--top', type=int, default=20)
    a = ap.parse_args()
    T = st.Trace(a.trace)
    addrs, names = symbols(a.kernel)
    imgdir = a.image_dir or _auto_image_dir(a.kernel)
    ktab = kext_syms.load_kext_symbols(image_dir=imgdir, kexts_dir=a.kexts) if imgdir else None
    idle = {e[5] for e in T.events if (e[6] & ~3) == st.MACH_IDLE}
    c, user, n = collections.Counter(), 0, 0
    for ts, a1, a2, a3, a4, tid, dbg, cpu, _ in T.events:
        if dbg != (st.INTR | 1) or tid in idle:
            continue
        if a.tid is not None and tid != a.tid:
            continue
        if a.proc and T.threads.get(tid, [0, ''])[1] != a.proc:
            continue
        n += 1
        if a3 == 1:
            user += 1
            continue
        c[resolve_pc(a2, a.slide, addrs, names, ktab)] += 1
    print(f'{n} samples, {user} in user mode')
    for nm, v in c.most_common(a.top):
        print(f'  {v:6d} {100 * v / max(n, 1):5.1f}%  {nm}')


if __name__ == '__main__':
    main()
