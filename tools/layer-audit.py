#!/usr/bin/env python3
"""Keep the NamiOS kernel layers separable (AGENTS.md "Keep layers separable"; task SYS-12, SYS-75).

  tools/layer-audit.py                 audit source rules + newest built .kext pack against base kernel
  tools/layer-audit.py --check         exit 1 if anything is new since tools/layer-audit.allow
  tools/layer-audit.py --check --source-only    only the checks that need no build (hw, weak, link)
  tools/layer-audit.py --check --kexts DIR [--kernel K] [--staged|--base REF]
                                       canonical kext-native audit: source hw/weak/link + .kext Mach-O
                                       kpi/deprecated/link/prelink + zero qcom->periph imports
                                       (also verifies base-kernel build freshness when base files changed)
  tools/layer-audit.py --is-kext-only [--staged|--base REF]
                                       exit 0 iff changed xnu/src/ files are 100% external kext sources
  tools/layer-audit.py --list KIND     every entry of KIND now in the tree (call, kpi, hw, weak, link, deprecated)
  tools/layer-audit.py --prune         drop allow-list entries that are gone (it never adds any)

Five checks:
  call  a qcom driver kext imports a symbol from a periph kext (base-kernel -> driver calls are structurally
        impossible because the driverless base kernel compiles zero drivers since SYS-75)
  kpi   a driver kext imports an Apple/kernel symbol not in the NamiOS KPI export allowlist (or uses
        XNU_KERNEL_PRIVATE FROM_MACROS in a portable kext)
  hw    a hardware address or interrupt number written in a source file instead of devices/<codename>/device.toml

  weak  an explicit weak definition in our own source directories (__attribute__((weak)), __weak, #pragma weak,
        .weak_definition): in a kext build nothing can replace it, or it hides the real function (SYS-58).
        weak_import, a reference without a body, is not flagged: the kext linker refuses one that resolves nowhere

  link  a driver kext that depends on, or imports from, a kext that is not a platform kext (`platform = true` in
        its kext.toml); also dependency loops, and with built kexts an import `depends` does not name or a `depends`
        entry nothing uses (tools/nami_links.py, SYS-62). Listed links may only be removed, never added

Binary checks read the compiled `.kext` Mach-Os in `--kexts DIR` (or `$NAMI_KEXTS_DIR` / the newest built pack under
`$PF27/builds/kexts/` or `~/redfin27-build/kexts*`) and prelink-verify them against the driverless base kernel in
`~/redfin27-build/work/xnu-nodrivers*` (or `--kernel PATH`).

The allow-list holds what was there when the rules were made. It should only shrink. A new entry is a decision: fix
the code, or add the printed line by hand with a "# why".
"""
import argparse
import fcntl
import fnmatch
import glob
import hashlib
import importlib.util
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tomllib
import uuid

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = os.path.join(REPO, 'xnu/src')
ALLOW = os.path.join(REPO, 'tools/layer-audit.allow')
WORK = os.path.expanduser(os.environ.get('REDFIN27_WORK', '~/redfin27-build/work'))
DEFAULT_NODRIVERS_KERNEL = os.path.join(
    WORK, 'xnu-nodrivers', 'dst', 'System', 'Library', 'Kernels', 'kernel.release.nami'
)
LAYERS = {
    'core': 'bsd/dev/nami/core',
    'qcom': 'bsd/dev/nami/qcom',
    'periph': 'bsd/dev/nami/periph',
    'osfmk': 'osfmk/platform/nami',
    'iokit': 'iokit/Kernel/arm/nami',
    'iokit_qcom': 'iokit/Kernel/arm/nami/qcom',
}
DRIVERS = ('qcom', 'periph', 'iokit_qcom')
GENERAL = ('core', 'osfmk', 'iokit', 'ours', 'apple')
TOPS = ('bsd', 'osfmk', 'iokit', 'pexpert', 'libkern', 'security', 'libsa', 'san')
SOURCES = ('.c', '.cpp', '.s')

# Names that say "address" or "interrupt number", and a value that is a plain number.
HW_NAME = re.compile(r'(_PA|_PHYS|_BASE|_MEM|_MEMORY|_INTID)(_[A-Z0-9]+)?$')
HW_DEFINE = re.compile(r'^\s*#\s*define\s+([A-Za-z_]\w*)(?:\(\w+\))?\s+(.*)$')
HW_MAP = re.compile(r'\b(ml_io_map\w*)\s*\(\s*(?:\(\w+\)\s*)?(0x[0-9a-fA-F]+)')
NUMBER = re.compile(r'\b(0x[0-9a-fA-F]+|\d+)[uUlL]*\b')
MIN_ADDRESS = 0x100000      # smaller numbers are offsets inside a block

# Put there by XNU's own macros (SYSCTL_*, LCK_*_DECLARE, TUNABLE, kalloc, IOMallocData) because our drivers are
# compiled as part of the kernel (XNU_KERNEL_PRIVATE). The macros are fine to use: built as a kext they expand to
# exported functions (_IOMallocData_external, _kalloc_data, ...).
FROM_MACROS = {'_sysctl_register_oid_early', '_lck_grp_startup_init', '_lck_attr_startup_init', '_lck_mtx_startup_init',
               '_lck_rw_startup_init', '_lck_spin_startup_init', '_kernel_startup_tunable_init', '_kalloc_ext',
               '_kfree_ext', '_IOMalloc_internal', '___zone_site_register', '_KHEAP_DATA_PRIVATE', '_KHEAP_DEFAULT'}


def die(text, code=2):
    print(f'layer-audit: {text}', file=sys.stderr)
    sys.exit(code)


def find_nm():
    for c in (os.environ.get('LLVM_NM'), shutil.which('llvm-nm'),
              os.path.expanduser('~/.local/share/swiftly/bin/llvm-nm')):
        if c and os.path.exists(c):
            return c
    die('no llvm-nm (set LLVM_NM)')


# ---------------------------------------------------------------------------------- build slots & kext packs
def lock_slot(slot):
    """Share the slot's build lock, so that a build does not replace the objects while they are read."""
    path = slot + '.lock'
    if not os.path.exists(path):
        return None
    fd = open(path)
    try:
        fcntl.flock(fd, fcntl.LOCK_SH | fcntl.LOCK_NB)
    except OSError:
        die(f'{slot} is building right now: try again when it is done')
    return fd


_MH_MAGIC_64 = 0xFEEDFACF
_CPU_TYPE_ARM64 = 0x0100000C
_LC_SEGMENT_64 = 0x19
_LC_UUID = 0x1B
_NAMI_KABI_MAGIC = b'NAMIKABI'
_NAMI_KABI_VERSION = 1
_KERNEL_CFG_RE = re.compile(r'(?:^|[-_.])kernel\.(release|development|debug)\.(?:nami|sweet)\b')
_KERNEL_CFG_RANK = {'release': 2, 'development': 1, 'debug': 0}


def _kernel_config_from_path(path):
    """Infer lowercase kernel config ('release', 'development', 'debug') from a kernel filename, or None."""
    if not path:
        return None
    m = _KERNEL_CFG_RE.search(os.path.basename(str(path)).lower())
    return m.group(1) if m else None


def _probe_kernel_meta(path):
    """Fast header-only probe of a Mach-O kernel returning `(uppercase_uuid_or_None, has_stamped_nami_kabi)`."""
    try:
        with open(path, 'rb') as fh:
            hdr = fh.read(32)
            if len(hdr) < 32:
                return None, False
            magic, cputype, _sub, _ft, ncmds, sizeofcmds, _fl, _ = struct.unpack_from('<8I', hdr, 0)
            if magic != _MH_MAGIC_64 or cputype != _CPU_TYPE_ARM64:
                return None, False
            if sizeofcmds > 4 * 1024 * 1024:
                return None, False
            cmds = fh.read(sizeofcmds)
            if len(cmds) < sizeofcmds:
                return None, False
            kuuid = None
            kabi_loc = None
            off = 0
            for _ in range(ncmds):
                if off + 8 > len(cmds):
                    break
                cmd, cmdsize = struct.unpack_from('<II', cmds, off)
                if cmdsize < 8 or off + cmdsize > len(cmds):
                    break
                if cmd == _LC_UUID and cmdsize >= 24:
                    kuuid = str(uuid.UUID(bytes=cmds[off + 8:off + 24])).upper()
                elif cmd == _LC_SEGMENT_64 and cmdsize >= 72:
                    segname = cmds[off + 8:off + 24].split(b'\0', 1)[0]
                    if segname == b'__DATA_CONST':
                        nsects = struct.unpack_from('<I', cmds, off + 64)[0]
                        soff = off + 72
                        for _ in range(nsects):
                            if soff + 80 > off + cmdsize:
                                break
                            sectname = cmds[soff:soff + 16].split(b'\0', 1)[0]
                            if sectname == b'__nami_kabi':
                                _addr, size, fileoff = struct.unpack_from('<QQI', cmds, soff + 32)
                                kabi_loc = (fileoff, size)
                                break
                            soff += 80
                off += cmdsize
            has_kabi = False
            if kabi_loc is not None:
                foff, fsize = kabi_loc
                if fsize >= 32:
                    fh.seek(foff)
                    khdr = fh.read(32)
                    if len(khdr) == 32:
                        kmagic, kver, kcount, kmax, _kfl, _kres = struct.unpack_from('<8sIIIIQ', khdr, 0)
                        if kmagic == _NAMI_KABI_MAGIC and kver == _NAMI_KABI_VERSION and 0 < kcount <= kmax:
                            has_kabi = True
            return kuuid, has_kabi
    except OSError:
        return None, False


def _manifest_kernel_hints(manifest=None, *, kernel_path=None):
    """Extract `(want_uuid, want_cfg, prefer_path)` from an explicit `kernel_path` and/or `kexts-manifest.json`."""
    want_uuid = None
    want_cfg = None
    prefer_path = None
    if isinstance(kernel_path, str) and kernel_path.strip():
        kp = os.path.expanduser(kernel_path.strip())
        want_cfg = _kernel_config_from_path(kp)
        if os.path.isfile(kp):
            prefer_path = kp
            want_uuid, _ = _probe_kernel_meta(kp)
    if isinstance(manifest, dict):
        if want_uuid is None:
            raw_uuid = manifest.get('kernel_uuid')
            if isinstance(raw_uuid, str) and raw_uuid.strip():
                want_uuid = raw_uuid.strip().upper()
        if want_cfg is None:
            raw_cfg = manifest.get('kernel_config')
            if isinstance(raw_cfg, str) and raw_cfg.strip():
                want_cfg = raw_cfg.strip().lower()
        raw_ver = manifest.get('kernel_verified')
        if isinstance(raw_ver, str) and raw_ver.strip():
            vpath = os.path.expanduser(raw_ver.strip())
            if want_cfg is None:
                want_cfg = _kernel_config_from_path(vpath)
            if prefer_path is None and os.path.isfile(vpath):
                prefer_path = vpath
    return want_uuid, want_cfg, prefer_path


def pick_nodrivers_slot(
    arg=None,
    *,
    work_dir=None,
    want_uuid=None,
    prefer_config=None,
    prefer_path=None,
    extra_candidates=None,
):
    """Return `(slot_dir, kernel_path)` for the best valid base-kernel build, or `(None, None)`.

    Ranking order across `xnu-nodrivers` and `xnu-nodrivers-slot-*`:
      1. Exact `LC_UUID` match with `want_uuid` (from `kexts-manifest.json`), if provided.
      2. Exact `kernel_verified` path match (`prefer_path`), unless contradicted by `want_uuid`.
      3. Stamped `__DATA_CONST,__nami_kabi` table (avoids older pre-`__nami_kabi` kernels).
      4. Matching kernel config (`prefer_config`, or `XNU_KERNEL_CONFIG`/`KERNEL_CONFIG` env).
      5. Newest mtime across `dst/System/Library/Kernels/kernel.{release,development,debug}.nami`.
      6. Config preference tie-breaker (`release` > `development` > `debug`).
    """
    w = os.path.expanduser(work_dir) if work_dir else WORK
    if arg:
        cands = [os.path.expanduser(arg)]
    else:
        cands = [os.path.join(w, 'xnu-nodrivers')] + sorted(glob.glob(os.path.join(w, 'xnu-nodrivers-slot-*')))

    want_uuid_u = want_uuid.strip().upper() if isinstance(want_uuid, str) and want_uuid.strip() else None
    prefer_real = (
        os.path.realpath(os.path.expanduser(prefer_path.strip()))
        if isinstance(prefer_path, str) and prefer_path.strip() and os.path.isfile(os.path.expanduser(prefer_path.strip()))
        else None
    )
    if prefer_config is None:
        env_cfg = (os.environ.get('XNU_KERNEL_CONFIG') or os.environ.get('KERNEL_CONFIG') or '').strip().lower()
        want_cfg = env_cfg or None
    else:
        want_cfg = prefer_config.strip().lower() or None

    seen_paths = set()
    found = []

    def _consider(slot_path, kcand):
        abs_k = os.path.abspath(kcand)
        if abs_k in seen_paths or not os.path.isfile(kcand):
            return
        seen_paths.add(abs_k)
        kuuid, has_kabi = _probe_kernel_meta(kcand)
        cfg = _kernel_config_from_path(kcand)
        mtime = os.path.getmtime(kcand)
        uuid_match = 1 if (want_uuid_u and kuuid == want_uuid_u) else 0
        path_match = (
            1
            if (prefer_real and os.path.realpath(kcand) == prefer_real and (not want_uuid_u or kuuid == want_uuid_u))
            else 0
        )
        rank = (
            uuid_match,
            path_match,
            1 if has_kabi else 0,
            1 if (want_cfg and cfg == want_cfg) else 0,
            mtime,
            _KERNEL_CFG_RANK.get(cfg, -1),
            slot_path,
            kcand,
        )
        found.append((rank, slot_path, kcand))

    for s in cands:
        if not os.path.isdir(s):
            continue
        s_clean = s.rstrip('/')
        for kname in ('kernel.release.nami', 'kernel.development.nami', 'kernel.debug.nami'):
            _consider(s_clean, os.path.join(s_clean, 'dst', 'System', 'Library', 'Kernels', kname))

    for extra in extra_candidates or ():
        if isinstance(extra, str) and os.path.isfile(extra):
            _consider('', extra)

    if not found:
        return None, None
    _, slot, kpath = max(found, key=lambda item: item[0])
    return (slot or None), kpath


def pick_default_kernel(manifest=None, *, slot_arg=None, work_dir=None, default_kernel=None):
    """Discover the default base kernel for `.kext` prelink checks when `--kernel` is omitted."""
    w = os.path.expanduser(work_dir) if work_dir else WORK
    def_k = os.path.expanduser(default_kernel) if default_kernel is not None else DEFAULT_NODRIVERS_KERNEL

    want_uuid, want_cfg, verified_cand = _manifest_kernel_hints(manifest)

    if slot_arg:
        _, nd_k = pick_nodrivers_slot(
            slot_arg,
            work_dir=w,
            want_uuid=want_uuid,
            prefer_config=want_cfg,
            prefer_path=verified_cand,
        )
        return nd_k

    if verified_cand is not None:
        v_uuid, v_kabi = _probe_kernel_meta(verified_cand)
        if (want_uuid is not None and v_uuid == want_uuid) or (want_uuid is None and v_kabi):
            return verified_cand
        # If verified_cand lives outside WORK (e.g. an explicit /tmp or archived kernel) and UUID wasn't mismatched:
        if want_uuid is None and not os.path.abspath(verified_cand).startswith(os.path.abspath(w) + os.sep):
            return verified_cand

    # Preserve test overrides that point DEFAULT_NODRIVERS_KERNEL outside WORK (e.g. missing sentinel path).
    if not os.path.abspath(def_k).startswith(os.path.abspath(w) + os.sep):
        if os.path.isfile(def_k):
            return def_k
        return verified_cand

    extra = [p for p in (verified_cand, def_k) if p and os.path.isfile(p)]
    _, nd_k = pick_nodrivers_slot(
        None,
        work_dir=w,
        want_uuid=want_uuid,
        prefer_config=want_cfg,
        prefer_path=verified_cand,
        extra_candidates=extra,
    )
    return nd_k


def pick_default_kexts_dir():
    """Auto-discover a compiled kext pack from $NAMI_KEXTS_DIR, $PF27/builds/kexts/*, or ~/redfin27-build/kexts*."""
    env_dir = os.environ.get('NAMI_KEXTS_DIR', '').strip()
    if env_dir:
        exp = os.path.expanduser(env_dir)
        if os.path.isdir(exp):
            return exp
        die(f'NAMI_KEXTS_DIR does not exist: {exp}')
    pf = os.path.expanduser(os.environ.get('PF27') or os.environ.get('PF') or '~/ios27-redfin-data')
    build_root = os.path.dirname(WORK.rstrip('/'))
    roots = [
        *glob.glob(os.path.join(pf, 'builds', 'kexts', '*')),
        *glob.glob(os.path.join(build_root, 'kexts*')),
    ]
    found = []
    for d in roots:
        if not os.path.isdir(d):
            continue
        mf = os.path.join(d, 'kexts-manifest.json')
        if os.path.isfile(mf) and glob.glob(os.path.join(d, '*.kext')):
            found.append((os.path.getmtime(mf), d))
    if not found:
        die(
            'no built kext pack found: run `pa27 kexts` and pass --kexts DIR '
            '(or set NAMI_KEXTS_DIR, or use --source-only)'
        )
    return max(found)[1]


def stale_base_files(slot, repo_root=None):
    """Base-kernel nami sources (excluding external kext drivers) differing between `slot` and checkout."""
    root = repo_root or REPO
    src_root = os.path.join(root, 'xnu', 'src')
    ext_srcs = external_kext_sources(root)
    out = []
    for layer, d in LAYERS.items():
        if layer in DRIVERS:
            continue
        a, b = os.path.join(slot, 'xnu', d), os.path.join(src_root, d)
        names = {n for x in (a, b) if os.path.isdir(x) for n in os.listdir(x)
                 if os.path.isfile(os.path.join(x, n))}
        for n in sorted(names):
            rel_xnu = f'xnu/src/{d}/{n}'
            if rel_xnu in ext_srcs:
                continue
            pa, pb = os.path.join(a, n), os.path.join(b, n)
            if not (os.path.isfile(pa) and os.path.isfile(pb)) or open(pa, 'rb').read() != open(pb, 'rb').read():
                out.append(f'{d}/{n}')
    return out


REMOVED_V1_SYMBOLS = frozenset({
    '_nami_kpi_io_map_unmappable',
    '_nami_kpi_io_map_wcomb',
    '_nami_kpi_clean_dcache',
    '_nami_kpi_clean_dcache64',
    '_nami_kpi_clean_poc_dcache',
    '_nami_kpi_flush_poc_dcache',
    '_nami_kpi_kernel_uuid_string',
    # Note: _nami_kpi_kmem_alloc / _nami_kpi_kmem_free reintroduced in SYS-69 as portable-safe v2 wrappers.
    '_nami_kpi_vnode_size',
    '_nami_kpi_vnode_setsize',
    '_nami_kpi_cpu_broadcast_xcall_simple',
    '_sweet_smc',
    '_sweet_spi_attach',
    '_sweet_spi_mask',
    '_sweet_spi_route_any',
    '_sweet_vmmu_alloc_kbuf',
    '_sweet_vmmu_pa',
    '_sweet_vmmu_pin_phys',
    '_sweet_vmmu_pin_surface',
    '_sweet_vmmu_pin_user',
    '_sweet_vmmu_unpin',
    '_sweet_venus_surf_acquire',
    '_sweet_venus_surf_lock',
    '_sweet_venus_surf_release',
    '_sweet_venus_surf_unlock',
    '__Z18sweet_surface_copyj',
    '__Z21sweet_surface_find_pay',
    '__Z21sweet_surface_scan_mdjPy',
    '__Z22sweet_surface_gpu_holdPKjPKyPKhjjPh',
    '__Z23sweet_surface_coh_afterPKjPKyPKhjj',
    '__Z23sweet_surface_scan_copyjPy',
    '__Z23sweet_surface_scan_modev',
    '__Z23sweet_surface_ubwc_bootv',
    '__Z24sweet_surface_coh_beforePKjPKyj',
    '__Z24sweet_surface_pin_memoryP11NamiSurface',
    '__Z24sweet_surface_xring_waitPKjPKyPKhj',
    '__Z25sweet_surface_import_statb',
    '__Z25sweet_surface_publish_useP11NamiSurface',
    '__Z25sweet_surface_submit_statbjjb',
    '__Z26sweet_surface_port_in_taskP11NamiSurfaceP4task',
    '__Z26sweet_surface_scan_find_pay',
    '__Z26sweet_surface_scan_reservev',
    '__Z26sweet_surface_unpin_memoryP11NamiSurfaceP18IOMemoryDescriptor',
    '__Z29sweet_surface_create_physicalyjjjj',
    '__ZN11NamiSurface13kernelAddressEv',
    '_sweet_surf_coh_get',
    '_sweet_surface_gpu_kick',
    '_sweet_surface_inuse_mode',
    '_sweet_surface_inuse_set',
    '_sweet_surface_keep_row',
    '_sweet_surface_limits_mask',
    '_sweet_surface_pad',
    '_sweet_surfalign_limits',
    '_sweet_surfkeep',
    '_sweet_surfpad',
    '_sweet_surfpad_grew',
})


def deprecated_v1_symbols(repo_root=None):
    """Return Mach-O symbol names removed in KPI ABI v2 plus soft-deprecated `[deprecated]` exports (SYS-73)."""
    root = repo_root or REPO
    syms = set(REMOVED_V1_SYMBOLS)
    exp_path = os.path.join(root, 'tools', 'nami-core.exports')
    if os.path.isfile(exp_path):
        in_dep = False
        for ln in open(exp_path, encoding='utf-8', errors='replace'):
            stripped = ln.strip()
            if stripped.startswith('# --- DEPRECATED v1 compat'):
                in_dep = True
                continue
            s = ln.split('#', 1)[0].strip()
            if not s:
                continue
            if s.lower() == '[deprecated]':
                in_dep = True
                continue
            if s.lower() == '[active]':
                in_dep = False
                continue
            if in_dep:
                syms.add(s)
    kpi_h = os.path.join(root, 'xnu', 'src', 'bsd', 'dev', 'nami', 'core', 'nami_kpi.h')
    if os.path.isfile(kpi_h):
        raw = strip_comments(open(kpi_h, encoding='utf-8', errors='replace').read())
        for m in re.finditer(
            r'NAMI_KPI_DEPRECATED\s*\(\s*"[^"]*"\s*\)\s*[A-Za-z_][A-Za-z0-9_\s\*]*?\b([a-zA-Z_][a-zA-Z0-9_]*)\s*\(',
            raw,
            flags=re.S,
        ):
            syms.add('_' + m.group(1))
    return syms


def exports():
    """A test for 'Apple exports this to kexts', from the arm64 lists in config/*.exports."""
    names, globs = set(), []
    for f in glob.glob(os.path.join(SRC, 'config/*.exports')):
        if re.search(r'\.x86_64|^Unused|^Kasan|^Kcov', os.path.basename(f)):
            continue
        for line in open(f):
            for n in line.split('#')[0].split(':'):
                n = n.strip()
                if '*' in n:
                    globs.append(n)
                elif n:
                    names.add(n)
    if len(names) < 1000:
        die('config/*.exports not found or empty')
    return lambda s: s in names or any(fnmatch.fnmatchcase(s, g) for g in globs)


# ---------------------------------------------------------------------------------- source text
def strip_comments(text):
    keep_lines = lambda m: '\n' * m.group(0).count('\n') or ' '
    return re.sub(r'//[^\n]*', '', re.sub(r'/\*.*?\*/', keep_lines, text, flags=re.S))


def hw_in(text):
    """Names of the hardware constants in one source text (also used by the tests)."""
    out = set()
    for line in strip_comments(text).splitlines():
        m = HW_DEFINE.match(line)
        if m and HW_NAME.search(m.group(1)):
            values = [int(n, 0) if n.startswith('0x') else int(n) for n in NUMBER.findall(m.group(2))]
            intid = '_INTID' in m.group(1)
            if any(v >= (32 if intid else MIN_ADDRESS) for v in values):
                out.add(m.group(1))
        for fn, value in HW_MAP.findall(line):
            if int(value, 16) >= MIN_ADDRESS:
                out.add(f'{fn}({value.lower()})')
    return out


def hw():
    return {f'hw {layer}/{f} {name}' for layer, d in LAYERS.items()
            if os.path.isdir(os.path.join(SRC, d))
            for f in sorted(os.listdir(os.path.join(SRC, d))) if f.endswith(SOURCES + ('.h',))
            for name in hw_in(open(os.path.join(SRC, d, f), errors='replace').read())}


OUR_DIRS = (os.path.dirname(LAYERS['core']), LAYERS['iokit'], LAYERS['osfmk'])
ATTRIBUTE = re.compile(r'__attribute__\s*\(\(((?:[^()]|\((?:[^()]|\([^()]*\))*\))*)\)\)|\[\[([^\]]*)\]\]')
WEAK_WORD = re.compile(r'\b(?:weak|__weak__|weakref|__weakref__)\b')
WEAK_MACRO = re.compile(r'\b(?:__weak|__WEAK|OS_WEAK|__weak_symbol)\b')
WEAK_PRAGMA = re.compile(r'(?:#\s*pragma\s+weak|\.weak(?:_definition)?)\s+([A-Za-z_]\w*)')


def weak_in(text):
    """Names one source text defines (or declares, which makes the definition) as weak."""
    text = strip_comments(text)
    out = set(WEAK_PRAGMA.findall(text))
    marks = [m.span() for m in ATTRIBUTE.finditer(text) if WEAK_WORD.search(m.group(1) or m.group(2) or '')]
    marks += [m.span() for m in WEAK_MACRO.finditer(text)
              if not text[text.rfind('\n', 0, m.start()) + 1:m.start()].lstrip().startswith('#')]
    for start, end in marks:
        head = max(text.rfind(c, 0, start) for c in ';{}') + 1
        tail = re.compile(r'[;{]').search(text, end)
        statement = text[head:tail.start() if tail else len(text)]
        statement = ATTRIBUTE.sub(' ', re.sub(r'(?m)^\s*#.*$', ' ', statement))
        statement = WEAK_MACRO.sub(' ', statement.split('=')[0])
        function = re.search(r'([A-Za-z_]\w*)\s*\(', statement)
        words = re.findall(r'[A-Za-z_]\w*', statement)
        out.add(function.group(1) if function else words[-1] if words else '?')
    return out


def weak():
    out = set()
    for top in OUR_DIRS:
        for folder, _dirs, files in os.walk(os.path.join(SRC, top)):
            for f in files:
                if f.endswith(SOURCES + ('.h', '.S', '.hpp', '.inc', '.m', '.mm')):
                    path = os.path.join(folder, f)
                    for name in weak_in(open(path, errors='replace').read()):
                        out.add(f'weak {os.path.relpath(path, SRC)} {name}')
    return out


# ---------------------------------------------------------------------------------- kext-only audit (SYS-39)
def _load_nami_kext_link():
    path = os.path.join(REPO, 'tools', 'nami-kext-link.py')
    spec = importlib.util.spec_from_file_location('nami_kext_link_audit', path)
    if not spec or not spec.loader:
        die(f'cannot load {path}')
    mod = importlib.util.module_from_spec(spec)
    sys.modules['nami_kext_link_audit'] = mod
    spec.loader.exec_module(mod)
    return mod


def _load_tool(name, filename):
    mod_name = f'{name}_layer_audit'
    if mod_name in sys.modules:
        return sys.modules[mod_name]
    spec = importlib.util.spec_from_file_location(mod_name, os.path.join(REPO, 'tools', filename))
    if spec is None or spec.loader is None:
        die(f'cannot load tools/{filename}')
    mod = importlib.util.module_from_spec(spec)
    sys.modules[mod_name] = mod
    spec.loader.exec_module(mod)
    return mod


def kext_depends(repo_root=None):
    """({kext: its `depends`}, {platform kexts}) from the kexts/ registry of this checkout."""
    from pathlib import Path
    bdk = _load_tool('build_device_kexts', 'build-device-kexts.py')
    root = Path(repo_root or REPO)
    if not (root / 'kexts').is_dir():   # a source tree without a registry of its own is judged by this checkout's
        root = Path(REPO)
    try:
        registry = bdk.load_kext_registry(root)
    except (OSError, RuntimeError, ValueError) as exc:
        die(f'kext registry: {exc}')
    return ({n: set(kd['depends']) for n, kd in registry.items()},
            {n for n, kd in registry.items() if kd.get('platform')})


def link_entries(declared, platform):
    """Allow-list entries for every direct link between kexts, and the loops the allow-list does not cover."""
    nl = _load_tool('nami_links', 'nami_links.py')
    links, loops = nl.links_and_loops(declared, platform, nl.read_allowed_links(ALLOW))
    return {f'link {a} {b}' for a, b in links}, [f"dependency loop: {' -> '.join(x)}" for x in loops]


def _sha256_file(path):
    h = hashlib.sha256()
    with open(path, 'rb') as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b''):
            h.update(chunk)
    return h.hexdigest()


def external_kext_sources(repo_root=None):
    """Return all repo-relative xnu/src/... paths claimed by kexts/**/kext.toml (single source of truth)."""
    root = os.path.abspath(repo_root or REPO)
    kexts_root = os.path.join(root, 'kexts')
    out = set()
    if os.path.isdir(kexts_root):
        for folder, _dirs, files in os.walk(kexts_root):
            if 'kext.toml' not in files:
                continue
            mf = os.path.join(folder, 'kext.toml')
            try:
                cfg = tomllib.loads(open(mf, encoding='utf-8').read())
            except (OSError, tomllib.TOMLDecodeError) as exc:
                die(f'unreadable {mf}: {exc}')
            kd = cfg.get('kext') if isinstance(cfg.get('kext'), dict) else cfg
            for raw in kd.get('sources') or ():
                if not isinstance(raw, str) or not raw.strip():
                    continue
                if raw.startswith('xnu/src/'):
                    out.add(raw)
                    continue
                cand = os.path.normpath(os.path.join(folder, raw))
                try:
                    rel = os.path.relpath(cand, root).replace(os.sep, '/')
                except ValueError:
                    continue
                if rel.startswith('xnu/src/'):
                    out.add(rel)
    return out


def changed_files_from_git(*, staged=False, base_ref=None, repo_root=None):
    """Return list of changed repo-relative paths from staged index or `base_ref...HEAD`."""
    root = repo_root or REPO
    if staged:
        cmd = ['git', '-C', root, 'diff', '--cached', '--name-only']
    elif base_ref:
        cmd = ['git', '-C', root, 'diff', '--name-only', f'{base_ref}...HEAD']
    else:
        return None
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        die(f'git diff failed: {(r.stderr or r.stdout).strip()}')
    return [ln.strip() for ln in r.stdout.splitlines() if ln.strip()]


def classify_xnu_changes(changed_paths, ext_sources):
    """Split changed `xnu/src/` paths into `(base_kernel_files, external_kext_files)`."""
    base_files, kext_files = [], []
    for p in sorted(set(changed_paths or [])):
        if not p.startswith('xnu/src/'):
            continue
        if p in ext_sources:
            kext_files.append(p)
        else:
            base_files.append(p)
    return base_files, kext_files


def _classify_kext_layer(name, sources):
    for s in sources or ():
        if '/qcom/' in s:
            return 'qcom'
        if '/periph/' in s:
            return 'periph'
    if name.startswith('Qcom'):
        return 'qcom'
    if name in ('NamiCoreCrypto', 'NamiAMFI'):
        return 'base'
    if name.startswith('Nami'):
        return 'periph'
    return 'other'


def audit_kexts_dir(
    kexts_dir,
    *,
    kernel_path=None,
    slot_arg=None,
    changed_files=None,
    stale_ok=False,
    repo_root=None,
    exports_dir=None,
):
    """Audit compiled `.kext` Mach-Os in `kexts_dir` for KPI compliance, prelink, and zero qcom->periph imports."""
    root = repo_root or REPO
    exp_dir = exports_dir or os.path.join(root, 'xnu', 'src', 'config')
    nkl = _load_nami_kext_link()

    if not os.path.isdir(kexts_dir):
        die(f'--kexts directory not found: {kexts_dir}')

    # AGT-19: load kexts-manifest.json before checking base-kernel build freshness so multi-slot
    # builds pick the exact xnu-nodrivers* slot matching kernel_uuid / kernel_verified rather than
    # an unrelated sibling agent's newer-mtime slot.
    manifest = None
    mpath = os.path.join(kexts_dir, 'kexts-manifest.json')
    if os.path.isfile(mpath):
        try:
            with open(mpath, encoding='utf-8') as fh:
                manifest = json.load(fh)
        except (OSError, ValueError) as exc:
            die(f'unreadable {mpath}: {exc}', code=2)

    if changed_files is not None:
        ext_sources = external_kext_sources(root)
        base_files, kext_files = classify_xnu_changes(changed_files, ext_sources)
        if base_files:
            # Base-kernel build compiles zero drivers (SYS-75), so a fresh base build proves 0
            # general->driver calls; pair with full .kext Mach-O prelink.
            want_uuid, want_cfg, prefer_path = _manifest_kernel_hints(manifest, kernel_path=kernel_path)
            nd_slot, nd_kernel = pick_nodrivers_slot(
                slot_arg,
                want_uuid=want_uuid,
                prefer_config=want_cfg,
                prefer_path=prefer_path,
            )
            if nd_slot is None or nd_kernel is None:
                shown = ', '.join(base_files[:4])
                die(
                    f'--kexts has base-kernel changes ({len(base_files)} file(s): {shown}) and no '
                    'base-kernel build was found: run `tools/agent/localbuild/build.sh xnu <ref>` + `pa27 kexts`',
                    code=2,
                )
            nd_lock = lock_slot(nd_slot)
            nd_stale = stale_base_files(nd_slot, repo_root=root)
            if nd_lock:
                nd_lock.close()
            if nd_stale and not stale_ok:
                shown = ', '.join(nd_stale[:4])
                die(
                    f'base-kernel build in {nd_slot} is stale for base-kernel source(s) '
                    f'({len(nd_stale)} file(s), e.g. {shown}): rebuild base kernel + kexts, '
                    'or pass --stale-ok',
                    code=2,
                )
            if kernel_path is None:
                kernel_path = nd_kernel
    else:
        kext_files = []

    try:
        kext_paths = nkl.collect_kext_paths(kext_dirs=[kexts_dir])
    except nkl.KextLinkError as exc:
        die(str(exc), code=2)
    if not kext_paths:
        die(f'no *.kext files found in {kexts_dir}', code=2)

    manifest_sources_by_name = {}
    covered_sources = set()
    if isinstance(manifest, dict):
        entries = manifest.get('kext_entries')
        if isinstance(entries, list):
            by_fname = {e.get('filename'): e for e in entries if isinstance(e, dict) and e.get('filename')}
            for kp in kext_paths:
                fname = os.path.basename(kp)
                ent = by_fname.get(fname)
                if ent is None:
                    continue
                want_sha = ent.get('sha256')
                if isinstance(want_sha, str) and len(want_sha) == 64:
                    got_sha = _sha256_file(kp)
                    if got_sha != want_sha:
                        die(f'{kp}: sha256 {got_sha} != {want_sha} in {mpath} (rebuild kexts)', code=2)
                srcs = [s for s in (ent.get('sources') or []) if isinstance(s, str)]
                if ent.get('name'):
                    manifest_sources_by_name[ent['name']] = srcs
                covered_sources.update(srcs)
                if not stale_ok and srcs:
                    kmtime = os.path.getmtime(kp)
                    ksha = ent.get('git_sha') if not ent.get('dirty') else None
                    stale_srcs = []
                    for rel in srcs:
                        sp = os.path.join(root, rel)
                        if os.path.isfile(sp) and os.path.getmtime(sp) > kmtime + 1e-6:
                            # git merge updates mtime of newly checked-out files; verify actual bytes against git_sha
                            if isinstance(ksha, str) and len(ksha) >= 7:
                                gr = subprocess.run(
                                    ['git', '-C', root, 'show', f'{ksha}:{rel}'],
                                    capture_output=True,
                                )
                                if gr.returncode == 0 and gr.stdout == open(sp, 'rb').read():
                                    continue
                            stale_srcs.append(rel)
                    if stale_srcs:
                        die(
                            f'{kp} is older than modified source(s) ({", ".join(stale_srcs[:3])}): '
                            'rebuild kexts or pass --stale-ok',
                            code=2,
                        )

    if kext_files and covered_sources:
        missing = [f for f in kext_files if f not in covered_sources]
        if missing:
            die(
                f'changed kext source(s) not covered by any .kext in {kexts_dir}: {", ".join(missing[:4])} '
                '(rebuild kexts)',
                code=2,
            )

    parsed = []
    for kp in kext_paths:
        try:
            parsed.append(nkl.parse_kext(kp))
        except nkl.KextLinkError as exc:
            die(f'failed to parse {kp}: {exc}', code=2)

    # Collect peer external definitions and periph-only external definitions directly from Mach-O symtabs.
    peer_defs = set()
    periph_defs = {}
    layers_by_name = {}
    for k in parsed:
        layer = _classify_kext_layer(k.meta_name, manifest_sources_by_name.get(k.meta_name))
        layers_by_name[k.meta_name] = layer
        for sym in k.symbols:
            if not (sym.is_ext and sym.name):
                continue
            if sym.is_defined or sym.is_common:
                peer_defs.add(sym.name)
                if layer == 'periph':
                    periph_defs[sym.name] = k.meta_name

    # 1. Zero qcom -> periph direct cross-imports
    call_entries = set()
    for k in parsed:
        if layers_by_name[k.meta_name] != 'qcom':
            continue
        for sym in k.symbols:
            if sym.is_undef and sym.name and sym.name in periph_defs:
                call_entries.add(f'call qcom/{k.meta_name} {sym.name} ({periph_defs[sym.name]})')

    # 2. Strict KPI allowlist check on all non-peer undefined symbols (closed list + portable class + --strict SYS-73)
    try:
        bb_allow_fn = nkl.load_kpi_allowlist(exports_dir=exp_dir, portable=False, strict=True)
        portable_allow_fn = nkl.load_kpi_allowlist(exports_dir=exp_dir, portable=True, strict=True)
    except nkl.KextLinkError as exc:
        die(str(exc), code=2)
    kpi_entries = set()
    dep_entries = set()
    dep_syms = deprecated_v1_symbols(root)
    for k in parsed:
        layer = layers_by_name[k.meta_name]
        allow_fn = portable_allow_fn if k.kext_class == 'portable' else bb_allow_fn
        for sym in k.symbols:
            if sym.is_undef and sym.name and sym.name not in peer_defs:
                if not allow_fn(sym.name):
                    kpi_entries.add(f'kpi {layer}/{k.meta_name} {sym.name}')
                if sym.name in dep_syms:
                    dep_entries.add(f'deprecated {layer}/{k.meta_name} {sym.name}')

    # 2b. SYS-62: the real imports between the .kext files against their `depends`.
    nl = _load_tool('nami_links', 'nami_links.py')
    declared, platform = kext_depends(root)
    if isinstance(manifest, dict) and isinstance(manifest.get('depends'), dict):
        declared.update({n: set(v) for n, v in manifest['depends'].items() if isinstance(v, list)})
    platform |= {k.meta_name for k in parsed if k.meta_flags & nkl.NAMI_KEXT_F_PLATFORM}
    imports = nl.peer_imports(parsed)
    link_errors = nl.import_errors(imports, declared, platform, nl.read_allowed_links(ALLOW))
    link_errors += nl.platform_abi_errors(parsed, imports, platform_flag=nkl.NAMI_KEXT_F_PLATFORM)
    link_found = {f'link {a} {b}' for a, to in imports.items() for key_ in to for b in key_.split('|')
                  if b not in platform and len(key_.split('|')) == 1}

    # 3. Full nami-kext-link.py prelink verification when a base kernel is available
    kpath = kernel_path
    if kpath:
        kpath = os.path.expanduser(kpath)
        if not os.path.isfile(kpath):
            die(f'--kernel not found: {kpath}', code=2)
    else:
        kpath = pick_default_kernel(manifest, slot_arg=slot_arg)

    prelink_info = None
    prelink_error = None
    if kpath is not None:
        try:
            _, prelink_info = nkl.prelink_kexts(
                kpath,
                kext_paths,
                base_va=0xFFFFFE0008000000,
                exports_dir=exp_dir,
                strict=True,
            )
        except nkl.KextLinkError as exc:
            prelink_error = str(exc)

    return {
        'call': call_entries,
        'kpi': kpi_entries,
        'deprecated': dep_entries,
        'link': link_found,
        'link_errors': link_errors,
        'kext_count': len(parsed),
        'kernel_checked': kpath,
        'prelink_info': prelink_info,
        'prelink_error': prelink_error,
    }


# ---------------------------------------------------------------------------------- allow-list
def key(entry):
    return ' '.join(entry.split('#')[0].split()[:3])


def read_allow():
    if not os.path.exists(ALLOW):
        return {}
    return {key(x): x.rstrip('\n') for x in open(ALLOW) if x.strip() and not x.startswith('#')}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--check', action='store_true')
    ap.add_argument('--source-only', action='store_true')
    ap.add_argument('--kexts', metavar='DIR', help='audit compiled .kext Mach-Os in DIR (default: $NAMI_KEXTS_DIR or newest pack)')
    ap.add_argument('--kernel', metavar='PATH', help='base kernel for .kext prelink validation')
    ap.add_argument('--staged', action='store_true', help='check staged git changes for kext-only scope')
    ap.add_argument('--base', metavar='REF', help='check git diff REF...HEAD for kext-only scope')
    ap.add_argument('--is-kext-only', action='store_true', help='exit 0 iff changed xnu/src/ files are 100%% external kext sources')
    ap.add_argument('--stale-ok', action='store_true')
    ap.add_argument('--list', choices=('call', 'kpi', 'hw', 'weak', 'link', 'deprecated'))
    ap.add_argument('--prune', action='store_true')
    ap.add_argument('--slot', help='base-kernel build slot directory (default: newest xnu-nodrivers* slot)')
    a = ap.parse_args()

    if a.staged and a.base:
        die('use either --staged or --base, not both')
    if a.source_only and a.kexts:
        die('use either --source-only or --kexts, not both')

    if a.is_kext_only:
        if not (a.staged or a.base):
            die('--is-kext-only requires --staged or --base REF')
        changed = changed_files_from_git(staged=a.staged, base_ref=a.base)
        base_files, kext_files = classify_xnu_changes(changed, external_kext_sources())
        if kext_files and not base_files:
            print(f'layer-audit: kext-only ({len(kext_files)} kext source(s), 0 base-kernel files)')
            return 0
        if base_files:
            print(f'layer-audit: includes base-kernel change(s) ({len(base_files)} base, {len(kext_files)} kext)')
        else:
            print('layer-audit: no xnu/src/ changes')
        return 1

    now, kext_res = {'hw': hw(), 'weak': weak()}, None
    now['link'], link_errors = link_entries(*kext_depends())
    if not a.source_only:
        kexts_dir = os.path.expanduser(a.kexts) if a.kexts else pick_default_kexts_dir()
        changed = changed_files_from_git(staged=a.staged, base_ref=a.base) if (a.staged or a.base) else None
        kext_res = audit_kexts_dir(
            kexts_dir,
            kernel_path=a.kernel,
            slot_arg=a.slot,
            changed_files=changed,
            stale_ok=a.stale_ok,
        )
        now['call'] = kext_res['call']
        now['kpi'] = kext_res['kpi']
        now['deprecated'] = kext_res['deprecated']
        now['link'] |= kext_res['link']
        link_errors = kext_res['link_errors']

    if a.list:
        if a.list not in now:
            die(f'{a.list} needs compiled kexts: leave out --source-only')
        print('\n'.join(sorted(now[a.list])))
        return 0

    allow = read_allow()
    new = []
    for kind, entries in sorted(now.items()):
        fresh = sorted(e for e in entries if key(e) not in allow)
        gone = [k for k in allow if k.startswith(kind + ' ') and k not in {key(e) for e in entries}]
        names = {key(e).split()[2] for e in entries}
        print(f'{kind:<5} {len(entries)} uses of {len(names)} names; {len(fresh)} new, {len(gone)} gone from the allow-list')
        new += fresh
        if kind == 'link' and gone and not a.prune:
            link_errors = link_errors + [f'{k} is listed in tools/layer-audit.allow but no longer exists: remove the '
                                         'line (the list may only shrink)' for k in gone]
        if a.prune and gone:
            keep = [x for x in open(ALLOW) if x.startswith('#') or not x.strip() or key(x) not in gone]
            open(ALLOW, 'w').writelines(keep)
    if kext_res is not None:
        if kext_res['prelink_info'] is not None:
            print(
                f"kexts {kext_res['kext_count']} Mach-O(s) prelink-verified against "
                f"{os.path.basename(kext_res['kernel_checked'])}"
            )
        elif kext_res['prelink_error'] is not None:
            print(f"\nkext-prelink error: {kext_res['prelink_error']}")
        else:
            print(f"kexts {kext_res['kext_count']} Mach-O(s) checked (no base kernel found for prelink)")
    if link_errors:
        print('\nkext links (tools/nami_links.py):')
        print('\n'.join('  ' + e for e in link_errors))
    if new:
        print('\nnew (AGENTS.md "Keep layers separable"):')
        print('\n'.join('  ' + e for e in new))
        print('\ncall: let the driver register a callback in core/. kpi: use an exported function, or go through nami_kpi in\n'
              'core/. hw: put it in devices/<codename>/device.toml. weak: register through an ops table in core/ instead.\n'
              'If it must stay, add the line to\n'
              'tools/layer-audit.allow with a "# why". link lines are never added: use an interface in core/.')
        return 1 if a.check else 0
    if link_errors:
        return 1 if a.check else 0
    if kext_res is not None and kext_res['prelink_error'] is not None:
        return 1 if a.check else 0
    print('layer-audit: ok')
    return 0


if __name__ == '__main__':
    sys.exit(main())
