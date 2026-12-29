#!/usr/bin/env python3
"""secret-scan.py: scan repo text, staged changes, or a commit range for accidental PII, secrets, and private files.

  python3 tools/agent/secret-scan.py                  scan tracked repo files (excl. frozen xnu/patches & upstream xnu/src)
  python3 tools/agent/secret-scan.py --staged         scan staged files and paths (suitable for a git pre-commit hook)
  python3 tools/agent/secret-scan.py --range A..B     scan all added lines & touched paths in git commit range A..B
  python3 tools/agent/secret-scan.py FILE [FILE...]   scan specific files

Excludes xnu/patches/ (frozen upstream/author headers) and upstream xnu/src/ (paths without sweet, nami, redwood, flame or redfin) & phone/hmetal/mesa/.
Exits 0 when clean, 1 on any hit.
"""
import argparse
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

FORBIDDEN_PATH_RE = re.compile(
    r'(?:^|/)secrets/'
    r'|\.(?:key|ipa|sinf|supf|p12|pem|mobileprovision)$'
    r'|^xnu/patches/1257-'
    r'|NOTES\.private'
    r'|(?:^|/)private/(?:camera|store)/'
    r'|(?:^|/)[^/]*launchd\.plist'
    r'|^state/files/'
    r'|(?:^|/)(?:sweet|nami)_(?:cam_ife|icp_ipe)\.h$'
    r'|(?:^|/)(?:Sweet|Nami)FairPlay'
    r'|(?:^|/)redfin-extract-fairplay\.py$'
    r'|^phone/(?:appleid|sweetstore|namistore|installd)/'
    r'|(?:^|/)(?:(?:sweet|nami)fpdecrypt\.c|(?:sweet|nami)adhocsign\.m|(?:sweet|nami)ipa\.m|ipainstall\.m|ipainstall-ents\.plist|org\.iosonpixel\.(?:sweet|nami)ipad\.plist)$'
    r'|^tasks/STR-\d+\.md$'
    r'|^docs/learnings/(?:accounts|apsd|codesign|fairplay|ipatool|store)\.md$'
    # AGT-04: Qualcomm firmware (MBN/MDT and split .bNN parts) and rmtfs/EFS images (IMEI, calibration)
    r'|\.(?:mbn|mdt|b\d\d)$|(?:^|/)(?:modemst[12]|fsg|fsc|persist|efs\w*)\.img$'
    # AGT-11: Apple IPSW/DMG/AEA payloads, shared caches, kernelcaches, and MobileGestalt dumps/caches
    r'|\.(?:ipsw|dmg|aea)$'
    r'|(?:^|/)dyld_shared_cache[^/]*$'
    r'|(?:^|/)kernelcache[^/]*$'
    r'|(?:^|/)[^/]*MobileGestalt(?:\.(?:plist|cache|bin|dat|dump)|Cache[^/]*)?$',
    re.I,
)

EXCLUDE_PATH_RE = re.compile(r'^(?:xnu/patches/|phone/hmetal/mesa/|tools/agent/vendor/)')

TEXT_RULES = [
    ('personal-email', re.compile(
        r'\b[A-Za-z0-9._%+-]+@(?:gmail|icloud|me|mac|yahoo|hotmail|outlook|live|proton(?:mail)?)\.[A-Za-z]{2,}\b', re.I)),
    ('apple-altdsid', re.compile(
        r'\b\d{6}-\d{2}-[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}\b')),
    ('apple-dsid', re.compile(
        r'(?:\b(?:dsid|userid)(?:\s*[:=]|\s+)\s*\d{8,}\b|\bdsid\w*\s*=[^;\n]{0,40}\b\d{9,}LL\b)', re.I)),
    ('private-key', re.compile(
        r'-----BEGIN (?:RSA |EC |OPENSSH |DSA |ENCRYPTED )?PRIVATE KEY-----')),
    ('cloud-token', re.compile(
        r'\b(?:(?:ghp|gho|ghu|ghs|ghr)_[A-Za-z0-9]{30,}|github_pat_[A-Za-z0-9_]{20,}|(?:AKIA|ASIA)[0-9A-Z]{16}|AIza[0-9A-Za-z\-_]{35}|sk-(?:ant-|proj-)?[A-Za-z0-9\-_]{24,})\b')),
    ('sim-iccid', re.compile(
        r'\b89\d{17,18}[0-9F]?\b')),
]

SELF_PATH = 'tools/agent/secret-scan.py'
_PRINTABLE_RE = re.compile(rb'[\x20-\x7e]{8,}')
_STREAM_THRESHOLD = 16 * 1024 * 1024
_CHUNK_BYTES = 4 * 1024 * 1024
_CHUNK_OVERLAP = 4096


def _skip_content(norm):
    if norm == SELF_PATH or EXCLUDE_PATH_RE.match(norm):
        return True
    if norm.startswith('xnu/src/') and not re.search(r'sweet|nami|redwood|flame|redfin', norm, re.I):
        return True
    return False


def _match_line(line, prefix):
    hits = []
    for name, rx in TEXT_RULES:
        m = rx.search(line)
        if m:
            val = m.group(0)
            if len(val) > 48:
                val = val[:45] + '...'
            hits.append(f'{prefix}: [{name}] {val}')
    return hits


def scan_text(text, label='<text>'):
    """Return a list of human-readable finding strings for any secret/PII hit in text."""
    hits = []
    for lineno, line in enumerate(text.splitlines(), 1):
        hits.extend(_match_line(line, f'{label}:{lineno}'))
    return hits


def scan_bytes(raw, label='<bytes>', base_offset=0):
    """Scan raw bytes (text or binary with NULs) without truncating."""
    if b'\x00' not in raw:
        return scan_text(raw.decode('utf-8', errors='replace'), label=label)
    hits = []
    for m in _PRINTABLE_RE.finditer(raw):
        run = m.group(0).decode('ascii', errors='replace')
        hits.extend(_match_line(run, f'{label}:0x{base_offset + m.start():x}'))
    return hits


def scan_file(full, label):
    """Scan a file on disk without silent size truncation, streaming very large files."""
    try:
        size = os.path.getsize(full)
    except OSError:
        return []
    if size <= _STREAM_THRESHOLD:
        try:
            with open(full, 'rb') as fh:
                raw = fh.read()
        except OSError:
            return []
        return scan_bytes(raw, label=label)

    # Stream large files (>16 MiB) in bounded memory so nothing is truncated.
    hits = []
    seen = set()
    try:
        with open(full, 'rb') as fh:
            head = fh.read(8192)
            fh.seek(0)
            if b'\x00' not in head:
                for lineno, raw_line in enumerate(fh, 1):
                    if b'\x00' in raw_line:
                        for h in scan_bytes(raw_line, label=f'{label}:{lineno}'):
                            if h not in seen:
                                seen.add(h)
                                hits.append(h)
                    else:
                        line = raw_line.decode('utf-8', errors='replace').rstrip('\r\n')
                        hits.extend(_match_line(line, f'{label}:{lineno}'))
            else:
                offset = 0
                carry = b''
                while True:
                    chunk = fh.read(_CHUNK_BYTES)
                    if not chunk:
                        break
                    buf = carry + chunk
                    buf_base = offset - len(carry)
                    for h in scan_bytes(buf, label=label, base_offset=buf_base):
                        if h not in seen:
                            seen.add(h)
                            hits.append(h)
                    offset += len(chunk)
                    carry = buf[-_CHUNK_OVERLAP:] if len(buf) > _CHUNK_OVERLAP else buf
    except OSError:
        return []
    return hits


def scan_paths(paths, root=ROOT):
    hits = []
    for rel in paths:
        norm = rel.replace('\\', '/').lstrip('./')
        if FORBIDDEN_PATH_RE.search(norm):
            hits.append(f'{norm}: [forbidden-file] matches secret/private/store path pattern')
        if _skip_content(norm):
            continue
        full = rel if os.path.isabs(rel) else os.path.join(root, rel)
        if not os.path.isfile(full):
            continue
        hits.extend(scan_file(full, label=norm))
    return hits


def scan_staged(root=ROOT):
    """Scan staged git index blobs via `git show :path` rather than working-tree files."""
    hits = []
    raw_names = subprocess.check_output(
        ['git', '-C', root, 'diff', '--cached', '--name-only', '-z', '--diff-filter=ACMR']
    )
    staged = [p.decode('utf-8', errors='surrogateescape') for p in raw_names.split(b'\x00') if p]
    for rel in staged:
        norm = rel.replace('\\', '/').lstrip('./')
        if FORBIDDEN_PATH_RE.search(norm):
            hits.append(f'{norm}: [forbidden-file] matches secret/private/store path pattern')
        if _skip_content(norm):
            continue
        res = subprocess.run(['git', '-C', root, 'show', f':{norm}'], capture_output=True)
        if res.returncode != 0:
            # Skip gitlinks/submodules (mode 160000); anything else cannot be read as a blob.
            continue
        hits.extend(scan_bytes(res.stdout, label=norm))
    return hits


def scan_range(rev_range, root=ROOT):
    hits = []
    # 1. Check every path touched in the range
    touched = git_lines('log', '--format=', '--name-only', rev_range, root=root)
    for rel in sorted(set(p for p in touched if p.strip())):
        norm = rel.replace('\\', '/').lstrip('./')
        if FORBIDDEN_PATH_RE.search(norm):
            hits.append(f'{norm}: [forbidden-file] touched in {rev_range}')

    # 2. Scan all added lines across commits in the range
    cmd = ['git', '-C', root, 'log', '-p', '--no-color', '--format=<<<C %h>>>', rev_range]
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, errors='replace')
    cur_c = ''
    cur_f = ''
    skip_f = False
    for line in proc.stdout:
        if line.startswith('<<<C '):
            cur_c = line[5:].rstrip('>\n')
            continue
        if line.startswith('+++ b/'):
            cur_f = line[6:].strip()
            skip_f = _skip_content(cur_f)
            continue
        if skip_f or not line.startswith('+') or line.startswith('+++'):
            continue
        content = line[1:].rstrip('\n')
        hits.extend(_match_line(content, f'{cur_c}:{cur_f}'))
    proc.wait()
    return hits


def git_lines(*args, root=ROOT):
    return subprocess.check_output(['git', '-C', root, *args], text=True).splitlines()


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--staged', action='store_true', help='scan staged git files only')
    ap.add_argument('--range', dest='rev_range', help='scan commits in git revision range (e.g. origin/main..main)')
    ap.add_argument('--root', default=ROOT, help='git repository root (default: this repo)')
    ap.add_argument('files', nargs='*', help='specific files to scan')
    a = ap.parse_args(argv)

    if a.rev_range:
        hits = scan_range(a.rev_range, root=a.root)
    elif a.files:
        hits = scan_paths(a.files, root=os.getcwd())
    elif a.staged:
        hits = scan_staged(root=a.root)
    else:
        all_tracked = git_lines('ls-files', root=a.root)
        hits = scan_paths(all_tracked, root=a.root)

    for h in hits:
        print(h)
    if hits:
        print(f'secret-scan: {len(hits)} finding(s) — redact before committing/pushing', file=sys.stderr)
        return 1
    print('secret-scan: clean (0 findings)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
