#!/usr/bin/env python3
"""iOS build profiles (SYS-35): where the kernel's in-memory patches of iOS userland go, per iOS build.

  ios_profile.py resolve --version 27.3 --build 24C69 --cache NAME=DIR/dyld_shared_cache_arm64e
                         --macho /usr/libexec/locationd=FILE [...] [--out FILE | --check]
      find every site of profiles/sites.toml in those images and write profiles/ios-<version>-<build>/profile.toml
      (--check: compare with that file instead). Exit 1 if a site was not found; the others are still written, and
      the kernel leaves the features without a site off.
  ios_profile.py list    [PROFILE...]    what each profile covers

The images must be the ones the phone runs, that is, after tools/pacstrip: it changes some of the compared words.
The kernel picks sites by image UUID (the cache's, or LC_UUID), so one profile may hold several caches of a build.
Images are not in git: they come from the user's own IPSW.
"""
import argparse
import re
import struct
import sys
import tomllib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

REPO = Path(__file__).resolve().parent.parent

# Same layout as struct nami_ios_site / nami_ios_blob_hdr in xnu/src/bsd/dev/nami/core/nami_ios_profile.h
BLOB_MAGIC = 0x3150494e         # "NIP1"
BLOB_VERSION = 1
MAX_SITES = 96
MAX_WORDS = 6
FEATURE_LEN = 24
SITE_FMT = f'<16s{FEATURE_LEN}sQII{MAX_WORDS}I'
SITE_SIZE = struct.calcsize(SITE_FMT)

# Same layout as struct nami_ios_fp_cfg / nami_ios_fp_seg in core/nami_ios_profile.h (SYS-68)
FP_MAGIC = 0x3150464e           # "NFP1"
FP_VERSION = 1
FP_MAX_SEGS = 8
FP_BASE_SLOTS = 168
FP_MAX_SLOT = 255
FP_HDR_FMT = '<IIIIQIIII'
FP_SEG_FMT = '<QQQQII'
FP_CFG_SIZE = struct.calcsize(FP_HDR_FMT) + FP_MAX_SEGS * struct.calcsize(FP_SEG_FMT)

_TOKENS = {
    'bl': (0xfc000000, 0x94000000),
    'adrp': (0x9f000000, 0x90000000),
    'ret': (0xfffff000, 0xd65f0000),    # ret (d65f03c0), retaa, retab (d65f0bff, d65f0fff)
}


class ProfileError(ValueError):
    pass


# ---- images -------------------------------------------------------------------------------------------------------

def parse_pattern(text):
    """[(mask, value)] of a sites.toml pattern"""
    out = []
    for t in text.split():
        if t in _TOKENS:
            out.append(_TOKENS[t])
        elif re.fullmatch(r'[0-9a-f?]{8}', t):
            out.append((int(re.sub('[0-9a-f]', 'f', t).replace('?', '0'), 16), int(t.replace('?', '0'), 16)))
        else:
            raise ProfileError(f'bad pattern word {t!r}')
    return out


def match_at(words, i, pattern):
    return i + len(pattern) <= len(words) and all((words[i + k] & m) == v for k, (m, v) in enumerate(pattern))


def find_pattern(code, pattern):
    """word indexes in code (bytes) where pattern matches; found by its longest run of exact words"""
    best, start = (0, 0), None      # (length, index) of the longest run of exact words
    for n, (m, _) in enumerate(pattern + [(0, 0)]):
        if m == 0xffffffff:
            start = n if start is None else start
        elif start is not None:
            best, start = max(best, (n - start, start), key=lambda r: r[0]), None
    cnt, k = best
    if cnt == 0:
        raise ProfileError('a search pattern needs at least one exact word')
    needle = struct.pack(f'<{cnt}I', *(v for _, v in pattern[k:k + cnt]))
    hits, at = [], code.find(needle)
    while at >= 0:
        s = at - 4 * k
        if at % 4 == 0 and s >= 0 and s + 4 * len(pattern) <= len(code):
            if match_at(struct.unpack_from(f'<{len(pattern)}I', code, s), 0, pattern):
                hits.append(s // 4)
        at = code.find(needle, at + 1)
    return hits


def needs_pacstrip(w):
    """an instruction tools/pacstrip replaces: the phone would not have this word"""
    return (w & 0x3ffffc00) == 0x38bfc000 or w in (0xd65f0bff, 0xd65f0fff) or (w & 0xfefff800) == 0xd61f0800


class CacheImage:
    kind = 'cache'

    def __init__(self, main):
        import dsc_reader
        self.c = dsc_reader.Cache(str(main))
        self.path = str(main)
        if not hasattr(self.c, 'main'):
            raise ProfileError(f'{main}: not a dyld shared cache')
        self.uuid = bytes(self.c.main[0x58:0x68])
        self._objc = None

    def words(self, va, n):
        return struct.unpack(f'<{n}I', self.c.read(va, 4 * n))

    def _sections(self, lib):
        if lib not in self.c.path2va:
            raise ProfileError(f'{lib} is not in the cache')
        return [(seg[0], *s) for seg in self.c.segments(self.c.path2va[lib]) for s in seg[5]]

    def _local(self, lib, name):
        """address of a local symbol, from the .symbols file"""
        p = Path(self.path + '.symbols')
        if not p.is_file():
            raise ProfileError(f'{p.name} is missing (needed for Objective-C method names)')
        import mmap
        with p.open('rb') as f, mmap.mmap(f.fileno(), 0, prot=mmap.PROT_READ) as m:
            off = struct.unpack_from('<Q', m, 0x48)[0]
            nl, _, strs, _, ent, cnt = struct.unpack_from('<6I', m, off)
            want = self.c.path2va[lib] - 0x180000000
            for i in range(cnt):
                dylib, start, n = struct.unpack_from('<QII', m, off + ent + 16 * i)
                if dylib != want:
                    continue
                hits = set()
                for k in range(start, start + n):
                    sx, _, _, _, v = struct.unpack_from('<IBBHQ', m, off + nl + 16 * k)
                    q = off + strs + sx
                    if m[q:q + len(name) + 1] == name.encode() + b'\0':
                        hits.add(v)
                return hits
        return set()

    def find(self, lib, s):
        secs = self._sections(lib)
        if 'symbol' in s:
            e = self.c.exports(lib)[1].get(s['symbol'].encode())
            hits = {e[1]} if e and e[1] else set()
        elif 'objc' in s:
            hits = self._local(lib, s['objc'])
        elif 'table_key' in s:
            key = s['table_key'].encode() + b'\0'
            strs = [va + i for _, n, va, sz, *_ in secs if n == '__cstring'
                    for i in [(b'\0' + self.c.read(va, sz)).find(b'\0' + key)] if i >= 0]
            if len(strs) != 1:
                raise ProfileError(f'table key found {len(strs)} times')
            rows = []
            for seg, n, va, sz, *_ in secs:
                if seg in ('__AUTH_CONST', '__DATA_CONST') and n == '__const':
                    # low 34 bits of a slide-v5 pointer are the target's offset from the cache base
                    want, raw = strs[0] - 0x180000000, self.c.read(va, sz & ~7)
                    rows += [va + 8 * i for i, (v,) in enumerate(struct.iter_unpack('<Q', raw)) if v & 0x3ffffffff == want]
            hits = {r + s.get('offset', 0) for r in rows}
            if s.get('deref'):
                hits = {self.c.ptr(h) for h in hits}
        else:
            pat = parse_pattern(s['pattern'])
            hits = {va + 4 * i for _, n, va, sz, *_ in secs if n == '__text' for i in find_pattern(self.c.read(va, sz), pat)}
        return hits


class MachoImage:
    """a main executable; addresses are offsets from its Mach-O header"""
    kind = 'macho'

    def __init__(self, path):
        self.path = str(path)
        self.b = Path(path).read_bytes()
        if struct.unpack_from('<I', self.b)[0] != 0xfeedfacf:
            raise ProfileError(f'{path}: not a thin 64-bit Mach-O')
        self.uuid, self.text, base = None, None, None
        o = 32
        for _ in range(struct.unpack_from('<I', self.b, 16)[0]):
            c, sz = struct.unpack_from('<II', self.b, o)
            if c == 0x1b:
                self.uuid = self.b[o + 8:o + 24]
            elif c == 0x19:
                name = self.b[o + 8:o + 24].rstrip(b'\0')
                if name == b'__TEXT':
                    base = struct.unpack_from('<Q', self.b, o + 24)[0]
                    for k in range(struct.unpack_from('<I', self.b, o + 64)[0]):
                        q = o + 72 + 80 * k
                        if self.b[q:q + 16].rstrip(b'\0') == b'__text':
                            va, n, fo = struct.unpack_from('<QQI', self.b, q + 32)
                            self.text = (va - base, n, fo)
            o += sz
        if self.uuid is None or self.text is None:
            raise ProfileError(f'{path}: no LC_UUID or __text')

    def words(self, off, n):
        va, _, fo = self.text
        return struct.unpack_from(f'<{n}I', self.b, fo + off - va)

    def find(self, _lib, s):
        if set(s) & {'symbol', 'objc', 'table_key'}:
            raise ProfileError('main executables are searched by pattern or caller only')
        va, n, fo = self.text
        hits = {va + 4 * i for i in find_pattern(self.b[fo:fo + n], parse_pattern(s.get('caller') or s['pattern']))}
        if 'caller' not in s:
            return hits
        if len(hits) != 1:
            raise ProfileError(f'caller matches {len(hits)} times')
        at = hits.pop() + 4 * s['call']
        w = self.words(at, 1)[0]
        if w >> 26 != 0x25:
            raise ProfileError(f'{at:#x} in the caller is not a bl')
        t = at + 4 * ((w & 0x3ffffff) - ((w & 0x2000000) << 1))
        if not va <= t < va + n:
            raise ProfileError(f'{at:#x} calls out of __text')
        return {t}


# ---- resolve ------------------------------------------------------------------------------------------------------

def load_sites(repo=REPO):
    with (Path(repo) / 'profiles/sites.toml').open('rb') as f:
        sites = tomllib.load(f)['site']
    seen = set()
    for s in sites:
        f, n = s['feature'], s['words']
        if f in seen or not re.fullmatch(r'[a-z0-9-]+', f) or len(f) >= FEATURE_LEN:
            raise ProfileError(f'sites.toml: bad or repeated feature {f!r}')
        if not 1 <= n <= MAX_WORDS:
            raise ProfileError(f'sites.toml: {f}: words must be 1..{MAX_WORDS}')
        parse_pattern(s.get('pattern', ''))
        seen.add(f)
    return sites


def resolve_site(img, lib, s):
    """(address, words) or ProfileError"""
    hits = img.find(lib, s)
    if len(hits) != 1:
        raise ProfileError('not found' if not hits else f'{len(hits)} candidates: ' + ' '.join(map(hex, sorted(hits)[:6])))
    at = hits.pop()
    if 'pattern' in s:
        pat = parse_pattern(s['pattern'])
        if not match_at(img.words(at, len(pat)), 0, pat):
            raise ProfileError(f'{at:#x} does not match the pattern')
    w = img.words(at, s['words'])
    if any(needs_pacstrip(x) for x in w) and 'table_key' not in s:
        raise ProfileError(f'{at:#x}: this image has not been through tools/pacstrip')
    return at, w


def resolve(sites, caches, machos):
    """([{name, path, kind, uuid, site: [...]}], [problem])"""
    images, problems = [], []
    for name, img in caches:
        found = []
        for s in sites:
            if not s['image'].startswith('cache:'):
                continue
            try:
                at, w = resolve_site(img, s['image'][6:], s)
                found.append({'feature': s['feature'], 'addr': at, 'words': list(w)})
            except ProfileError as e:
                problems.append(f'{name}: {s["feature"]}: {e}')
        images.append({'name': name, 'kind': 'cache', 'uuid': img.uuid.hex(), 'site': found})
    want = {s['image'] for s in sites if not s['image'].startswith('cache:')}
    for p in sorted(want - set(machos)):
        problems.append(f'{p}: no --macho given')
    for p in sorted(set(machos) - want):
        problems.append(f'{p}: no site in sites.toml is in this image')
    for path in sorted(want & set(machos)):
        img, found = machos[path], []
        for s in sites:
            if s['image'] != path:
                continue
            try:
                at, w = resolve_site(img, path, s)
                found.append({'feature': s['feature'], 'addr': at, 'words': list(w)})
            except ProfileError as e:
                problems.append(f'{path}: {s["feature"]}: {e}')
        images.append({'name': path.rsplit('/', 1)[1], 'kind': 'macho', 'uuid': img.uuid.hex(), 'site': found})
    return images, problems


def dump(version, build, images, fairplay=None):
    out = [f'# iOS {version} ({build}): made by tools/ios_profile.py resolve from profiles/sites.toml. Do not edit.',
           '# addr: unslid address in the cache, or offset from the Mach-O header.', '',
           '[ios]', f'version = "{version}"', f'build = "{build}"']
    for im in images:
        out += ['', '[[image]]', f'name = "{im["name"]}"', f'kind = "{im["kind"]}"', f'uuid = "{im["uuid"]}"', 'site = [']
        for s in im['site']:
            words = ', '.join(f'0x{w:08x}' for w in s['words'])
            out.append(f'  {{ feature = "{s["feature"]}", addr = {s["addr"]:#x}, words = [{words}] }},')
        out.append(']')
    if fairplay:
        out += [
            '',
            '[fairplay]',
            f'min_filesize = {int(fairplay["min_filesize"]):#x}',
            f'mod_init_va = {int(fairplay["mod_init_va"]):#x}',
            f'mod_init_count = {int(fairplay["mod_init_count"])}',
            f'aes_perform_slot = {int(fairplay["aes_perform_slot"])}',
            f'aes_caps_slot = {int(fairplay["aes_caps_slot"])}',
            f'aes_capabilities = {int(fairplay["aes_capabilities"]):#x}',
            'seg = [',
        ]
        for seg in fairplay['seg']:
            out.append(
                f'  {{ name = "{seg["name"]}", va = {int(seg["va"]):#x}, fileoff = {int(seg["fileoff"]):#x}, '
                f'filesize = {int(seg["filesize"]):#x}, vmsize = {int(seg["vmsize"]):#x}, prot = {int(seg["prot"])} }},'
            )
        out.append(']')
    return '\n'.join(out) + '\n'


def pack_fairplay(fp):
    """Pack [fairplay] from profile.toml into the 360-byte struct nami_ios_fp_cfg blob (/chosen/nami-ios "fairplay")."""
    segs = list(fp.get('seg') or ())
    if not 1 <= len(segs) <= FP_MAX_SEGS:
        raise ProfileError(f'fairplay: expected 1..{FP_MAX_SEGS} segments, got {len(segs)}')
    mod_init_va = int(fp['mod_init_va'])
    mod_init_count = int(fp['mod_init_count'])
    aes_perform_slot = int(fp['aes_perform_slot'])
    aes_caps_slot = int(fp['aes_caps_slot'])
    aes_capabilities = int(fp.get('aes_capabilities', 0x1d))
    if mod_init_va <= 0 or not 1 <= mod_init_count <= 32:
        raise ProfileError('fairplay: invalid mod_init_va or mod_init_count')
    if not (FP_BASE_SLOTS <= aes_perform_slot <= FP_MAX_SLOT and FP_BASE_SLOTS <= aes_caps_slot <= FP_MAX_SLOT):
        raise ProfileError('fairplay: IOAESAccelerator vtable slots out of bounds')
    if aes_perform_slot == aes_caps_slot:
        raise ProfileError('fairplay: aes_perform_slot and aes_caps_slot must differ')
    packed_segs = []
    max_end = 0
    for seg in segs:
        va = int(seg['va'])
        fileoff = int(seg['fileoff'])
        filesize = int(seg['filesize'])
        vmsize = int(seg['vmsize'])
        prot = int(seg['prot'])
        if va <= 0 or vmsize <= 0 or filesize < 0 or filesize > vmsize or fileoff < 0:
            raise ProfileError(f'fairplay: invalid segment bounds {seg!r}')
        if (prot & ~7) != 0 or (prot & 1) == 0:
            raise ProfileError(f'fairplay: invalid segment prot {prot:#x}')
        max_end = max(max_end, fileoff + filesize)
        packed_segs.append(struct.pack(FP_SEG_FMT, va, fileoff, filesize, vmsize, prot, 0))
    min_filesize = int(fp.get('min_filesize', max_end))
    if min_filesize < max_end or min_filesize > 0xffffffff:
        raise ProfileError(f'fairplay: invalid min_filesize {min_filesize:#x} (max segment end {max_end:#x})')
    while len(packed_segs) < FP_MAX_SEGS:
        packed_segs.append(struct.pack(FP_SEG_FMT, 0, 0, 0, 0, 0, 0))
    hdr = struct.pack(
        FP_HDR_FMT,
        FP_MAGIC,
        FP_VERSION,
        len(segs),
        min_filesize,
        mod_init_va,
        mod_init_count,
        aes_perform_slot,
        aes_caps_slot,
        aes_capabilities,
    )
    blob = hdr + b''.join(packed_segs)
    assert len(blob) == FP_CFG_SIZE
    return blob


# ---- packing into the device tree -----------------------------------------------------------------------------------

def profile_rel(version, build):
    return f'profiles/ios-{version}-{build}/profile.toml'


def load_profile(version, build, repo_dir=None, git_sha=None):
    """the parsed profile, or None if there is none for this build (prefers git_sha, like mkadt.load_device_toml)"""
    import mkadt
    repo = Path(repo_dir) if repo_dir is not None else REPO
    rel = profile_rel(version, build)
    txt = mkadt._git_show_text(repo, git_sha, rel) if git_sha else None
    if txt is None:
        p = repo / rel
        if not p.is_file():
            return None
        txt = p.read_text(encoding='utf-8')
    d = tomllib.loads(txt)
    if d['ios'] != {'version': version, 'build': build}:
        raise ProfileError(f'{rel} is for {d["ios"]}')
    return d


def pack(profile):
    """the /chosen/nami-ios "sites" property"""
    ents, seen = [], set()
    for im in profile.get('image', []):
        uuid = bytes.fromhex(im['uuid'])
        if len(uuid) != 16 or uuid == bytes(16):
            raise ProfileError(f'{im["name"]}: bad uuid')
        for s in im['site']:
            f, w = s['feature'].encode('ascii'), s['words']
            if (uuid, f) in seen or len(f) >= FEATURE_LEN or not 1 <= len(w) <= MAX_WORDS or not s['addr'] or s['addr'] % 4:
                raise ProfileError(f'{im["name"]}: bad or repeated site {s["feature"]}')
            seen.add((uuid, f))
            ents.append(struct.pack(SITE_FMT, uuid, f, s['addr'], len(w), 0, *(w + [0] * (MAX_WORDS - len(w)))))
    if len(ents) > MAX_SITES:
        raise ProfileError(f'{len(ents)} sites, the kernel takes {MAX_SITES}')
    return struct.pack('<IIII', BLOB_MAGIC, BLOB_VERSION, SITE_SIZE, len(ents)) + b''.join(ents)


def apply_nami_ios(root, device_data, repo_dir=None, git_sha=None):
    """Install /chosen/nami-ios for the build in device.toml [ios]. Returns a note, or None if nothing changed.

    A build without a profile gets no node: the kernel then leaves every patch of iOS userland off and says so.
    """
    import adt
    import mkadt
    ios = device_data.get('ios') or {}
    version, build = str(ios.get('version', '')), str(ios.get('build', ''))
    chosen = next((c for c in root.children if c.name == 'chosen'), None)
    if chosen is None:
        raise ValueError('ADT has no /chosen node')
    old = next((c for c in chosen.children if c.name == 'nami-ios'), None)
    prof = load_profile(version, build, repo_dir, git_sha) if version and build else None
    if prof is None:
        if old is not None:
            chosen.children.remove(old)
        return f'/chosen/nami-ios: NO PROFILE for iOS {version or "?"} ({build or "?"}): the iOS patches stay off'
    ph = old.prop('AAPL,phandle') if old else struct.pack('<I', mkadt._max_phandle(root) + 1)
    new = adt.Node()
    new.props = [('name', 0, b'nami-ios\0'), ('AAPL,phandle', 0, ph), ('build', 0, build.encode() + b'\0'),
                 ('sites', 0, pack(prof))]
    adt_cfg = device_data.get('adt') or {}
    if 'baseband_chipset' in ios:
        bb_chipset = str(ios['baseband_chipset']).strip()
    elif 'baseband' in adt_cfg:
        bb_chipset = str(adt_cfg['baseband']).strip()
    else:
        bb_chipset = None
    if bb_chipset is not None:
        new.props.append(('baseband-chipset', 0, bb_chipset.encode('ascii') + b'\0'))
    if prof.get('fairplay'):
        new.props.append(('fairplay', 0, pack_fairplay(prof['fairplay'])))
    if old is not None:
        if old.props == new.props:
            return None
        chosen.children[chosen.children.index(old)] = new
    else:
        chosen.children.append(new)
    return f'/chosen/nami-ios={build} ({sum(len(i["site"]) for i in prof["image"])} sites, {len(prof["image"])} images)'


# ---- command line ---------------------------------------------------------------------------------------------------

def _pair(text):
    k, sep, v = text.partition('=')
    if not sep or not k or not v:
        raise argparse.ArgumentTypeError(f'expected NAME=FILE, got {text!r}')
    return k, v


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='cmd', required=True)
    r = sub.add_parser('resolve')
    r.add_argument('--version', required=True)
    r.add_argument('--build', required=True)
    r.add_argument('--cache', type=_pair, action='append', default=[], metavar='NAME=FILE')
    r.add_argument('--macho', type=_pair, action='append', default=[], metavar='PATH=FILE')
    r.add_argument('--out', type=Path)
    r.add_argument('--check', action='store_true')
    ls = sub.add_parser('list')
    ls.add_argument('profile', nargs='*', type=Path)
    a = ap.parse_args()

    if a.cmd == 'list':
        want = [s['feature'] for s in load_sites()]
        for p in a.profile or sorted((REPO / 'profiles').glob('ios-*/profile.toml')):
            d = tomllib.loads(p.read_text())
            print(f'iOS {d["ios"]["version"]} ({d["ios"]["build"]})')
            for im in d['image']:
                print(f'  {im["name"]:<12} {im["uuid"]}  ' + ' '.join(s['feature'] for s in im['site']))
            have = {s['feature'] for im in d['image'] for s in im['site']}
            if set(want) - have:
                print('  not covered: ' + ' '.join(f for f in want if f not in have))
        return 0

    out = a.out or REPO / profile_rel(a.version, a.build)
    existing_fp = None
    if out.is_file():
        try:
            existing_fp = tomllib.loads(out.read_text()).get('fairplay')
        except Exception:
            existing_fp = None
    try:
        images, problems = resolve(load_sites(), [(n, CacheImage(p)) for n, p in a.cache],
                                   {n: MachoImage(p) for n, p in a.macho})
        text = dump(a.version, a.build, images, fairplay=existing_fp)
        parsed = tomllib.loads(text)
        pack(parsed)
        if parsed.get('fairplay'):
            pack_fairplay(parsed['fairplay'])
    except (ProfileError, OSError) as e:
        print(f'ios_profile: {e}', file=sys.stderr)
        return 2
    n = sum(len(i['site']) for i in images)
    rc = 1 if problems else 0
    if a.check:
        same = out.is_file() and out.read_text() == text
        print(f'{out}: {"same" if same else "DIFFERS"} ({n} sites)')
        rc = rc or (0 if same else 1)
    else:
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_text(text)
        print(f'{out}: {n} sites in {len(images)} images')
    for p in problems:
        print(f'NOT RESOLVED {p}', file=sys.stderr)
    return rc


if __name__ == '__main__':
    sys.exit(main())
