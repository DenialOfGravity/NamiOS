#!/usr/bin/env python3
"""Host tests for SYS-35: iOS build profiles (profiles/, tools/ios_profile.py, core/nami_ios_profile.h).

No Apple file is needed: the resolver runs on a small made-up Mach-O, and the kernel's own checks and lookup are
compiled from nami_ios_profile.h and fed what the packer makes.
"""
from __future__ import annotations

import re
import struct
import subprocess
import sys
import tempfile
import tomllib
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
sys.path.insert(0, str(REPO / 'tools'))
import adt  # noqa: E402
import ios_profile as ip  # noqa: E402
import mkadt  # noqa: E402

CORE = REPO / 'xnu/src/bsd/dev/nami/core'
PROFILES = sorted((REPO / 'profiles').glob('ios-*/profile.toml'))

HARNESS = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nami_ios_profile.h"
int main(int argc, char **argv) {
    static unsigned char b[65536];
    FILE *f = fopen(argv[1], "rb");
    size_t n = fread(b, 1, sizeof(b), f);
    int c = nami_ios_blob_check(b, n);
    printf("%d\n", c);
    if (c <= 0) return 0;
    struct nami_ios_site *s = malloc((size_t)c * sizeof(*s));
    memcpy(s, b + sizeof(struct nami_ios_blob_hdr), (size_t)c * sizeof(*s));
    for (int i = 0; i < c; i++) {
        const struct nami_ios_site *r = nami_ios_site_find(s, (uint32_t)c, s[i].uuid, s[i].feature);
        printf("%s %llx %u", r->feature, (unsigned long long)r->addr, r->nwords);
        for (unsigned k = 0; k < r->nwords; k++) printf(" %08x", r->words[k]);
        printf("\n");
    }
    unsigned char none[16] = { 1 };
    printf("unknown uuid %d, unknown feature %d\n", nami_ios_site_find(s, (uint32_t)c, none, s[0].feature) != NULL,
        nami_ios_site_find(s, (uint32_t)c, s[0].uuid, "nope") != NULL);
    return 0;
}
"""

RET = 0xd65f03c0
UUID = bytes(range(1, 17))


def bl(frm, to):
    return 0x94000000 | ((to - frm) // 4 & 0x3ffffff)


def macho(words, text_off=0x1000):
    """a thin arm64 Mach-O with __TEXT/__text and LC_UUID"""
    code = struct.pack(f'<{len(words)}I', *words)
    sect = struct.pack('<16s16sQQIIIIIIII', b'__text', b'__TEXT', 0x100000000 + text_off, len(code), text_off, *[0] * 7)
    seg = struct.pack('<II16sQQQQIIII', 0x19, 72 + 80, b'__TEXT', 0x100000000, 0x4000, 0, 0x4000, 5, 5, 1, 0) + sect
    lc = seg + struct.pack('<II', 0x1b, 24) + UUID
    head = struct.pack('<IIIIIIII', 0xfeedfacf, 0x0100000c, 2, 2, 2, len(lc), 0, 0) + lc
    return head.ljust(text_off, b'\0') + code


class IosProfileTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def kernel_view(self, blob):
        exe = self.dir / 'h'
        if not exe.exists():
            (self.dir / 'h.c').write_text(HARNESS)
            subprocess.run(['cc', '-std=gnu11', '-Wall', '-Werror', f'-I{CORE}', str(self.dir / 'h.c'), '-o', str(exe)], check=True)
        (self.dir / 'b').write_bytes(blob)
        return subprocess.run([str(exe), str(self.dir / 'b')], check=True, capture_output=True, text=True).stdout.splitlines()

    def test_feature_names_match_kernel(self):
        header = (CORE / 'nami_ios_profile.h').read_text()
        names = set(re.findall(r'#define NAMI_IOS_[A-Z_]+\s+"([^"]+)"', header))
        self.assertEqual(names, {s['feature'] for s in ip.load_sites()})
        used = (CORE / 'nami_abp.c').read_text()
        for macro in re.findall(r'#define (NAMI_IOS_[A-Z_]+)\s+"', header):
            self.assertIn(macro, used)
        self.assertEqual(int(re.search(r'NAMI_IOS_MAX_SITES\s+(\d+)u', header)[1]), ip.MAX_SITES)

    def test_no_ios_addresses_in_the_kernel(self):
        for f in ('nami_abp.c', 'nami_ios_profile.c'):
            self.assertIsNone(re.search(r'0x[12][0-9a-f]{8}\b', (CORE / f).read_text()), f)

    def test_committed_profiles(self):
        self.assertTrue(PROFILES)
        features = {s['feature']: s for s in ip.load_sites()}
        for p in PROFILES:
            d = tomllib.loads(p.read_text())
            self.assertEqual(
                ip.dump(d['ios']['version'], d['ios']['build'], d['image'], fairplay=d.get('fairplay')),
                p.read_text(),
                f'{p}: edited by hand?',
            )
            self.assertEqual(p.relative_to(REPO).as_posix(), ip.profile_rel(d['ios']['version'], d['ios']['build']))
            want = []
            for im in d['image']:
                for s in im['site']:
                    self.assertEqual(len(s['words']), features[s['feature']]['words'])
                    want.append(' '.join([s['feature'], f'{s["addr"]:x}', str(len(s['words']))] + [f'{w:08x}' for w in s['words']]))
            out = self.kernel_view(ip.pack(d))
            self.assertEqual(out, [str(len(want)), *want, 'unknown uuid 0, unknown feature 0'])

    def test_every_device_has_a_profile_for_its_build(self):
        for t in sorted((REPO / 'devices').glob('*/device.toml')):
            ios = tomllib.loads(t.read_text()).get('ios') or {}
            if ios.get('build'):
                self.assertIsNotNone(ip.load_profile(ios['version'], ios['build'], REPO), t)

    def test_kernel_refuses_bad_blobs(self):
        good = ip.pack(tomllib.loads(PROFILES[0].read_text()))
        n = struct.unpack_from('<I', good, 12)[0]
        self.assertEqual(self.kernel_view(good)[0], str(n))
        site = 16
        bad = {
            'empty': b'', 'truncated': good[:-1], 'longer': good + b'\0', 'magic': b'X' + good[1:],
            'version': good[:4] + b'\2' + good[5:], 'site size': good[:8] + b'\x51' + good[9:],
            'count': good[:12] + struct.pack('<I', n + 1) + good[16:], 'huge count': good[:12] + b'\xff' * 4 + good[16:],
            'unterminated name': good[:site + 16] + b'x' * 24 + good[site + 40:],
            'zero address': good[:site + 40] + bytes(8) + good[site + 48:],
            'odd address': good[:site + 40] + struct.pack('<Q', 0x1002) + good[site + 48:],
            'seven words': good[:site + 48] + struct.pack('<I', 7) + good[site + 52:],
        }
        for name, blob in bad.items():
            self.assertEqual(self.kernel_view(blob), ['-1'], name)

    def test_resolver_on_a_macho(self):
        # 0x1000: caller (bl twin A, nop, bl twin B); 0x1010 and 0x101c: identical twins; 0x1028: a unique function
        nop, body = 0xd503201f, [0xd503237f, 0x52800020, RET]
        words = [bl(0x1000, 0x101c), nop, bl(0x1008, 0x1010), RET] + body + body + [0xd503237f, 0x52800ba0, RET]
        img = ip.MachoImage(self.write(macho(words)))
        self.assertEqual(img.uuid, UUID)
        twin = {'pattern': 'd503237f 52800020 ret', 'words': 2}
        call = {**twin, 'caller': f'bl {nop:08x} bl ret'}
        self.assertEqual(ip.resolve_site(img, '', {**call, 'call': 0}), (0x101c, (0xd503237f, 0x52800020)))
        self.assertEqual(ip.resolve_site(img, '', {**call, 'call': 2})[0], 0x1010)
        self.assertEqual(ip.resolve_site(img, '', {'pattern': 'd503237f 52800b?? ret', 'words': 3})[0], 0x1028)
        for s, why in ((twin, '2 candidates'), ({'pattern': 'd503237f 52800030', 'words': 1}, 'not found'),
                       ({**call, 'call': 1}, 'not a bl'), ({**call, 'call': 0, 'pattern': 'd503201f'}, 'does not match')):
            with self.assertRaisesRegex(ip.ProfileError, why):
                ip.resolve_site(img, '', s)

    def test_unstripped_image_is_refused(self):
        img = ip.MachoImage(self.write(macho([0x52800020, 0xd65f0fff])))
        with self.assertRaisesRegex(ip.ProfileError, 'pacstrip'):
            ip.resolve_site(img, '', {'pattern': '52800020 ret', 'words': 2})

    def test_missing_sites_are_reported_and_left_out(self):
        sites = [{'feature': 'a', 'image': '/x', 'pattern': '52800020', 'words': 1},
                 {'feature': 'b', 'image': '/x', 'pattern': '52800040', 'words': 1},
                 {'feature': 'c', 'image': '/y', 'pattern': '52800040', 'words': 1}]
        images, problems = ip.resolve(sites, [], {'/x': ip.MachoImage(self.write(macho([0x52800020, RET])))})
        self.assertEqual([s['feature'] for s in images[0]['site']], ['a'])
        self.assertEqual(problems, ['/y: no --macho given', '/x: b: not found'])

    def test_device_tree_node(self):
        dev = mkadt.load_device_toml(REPO, 'redfin')
        root = adt.Node()
        root.props, chosen = [('name', 0, b'device-tree\0')], adt.Node()
        chosen.props = [('name', 0, b'chosen\0'), ('AAPL,phandle', 0, struct.pack('<I', 7))]
        root.children = [chosen]
        self.assertIn('sites', ip.apply_nami_ios(root, dev, REPO))
        self.assertIsNone(ip.apply_nami_ios(root, dev, REPO))       # nothing to change the second time
        back = adt.parse(adt.serialize(root))[0].children[0].children
        self.assertEqual([c.name for c in back], ['nami-ios'])
        prof = ip.load_profile(dev['ios']['version'], dev['ios']['build'], REPO)
        self.assertEqual(back[0].prop('sites'), ip.pack(prof))
        self.assertEqual(back[0].prop('build'), dev['ios']['build'].encode() + b'\0')
        # an unknown build: no node, and the old one goes
        self.assertIn('NO PROFILE', ip.apply_nami_ios(root, {'ios': {'version': '99.0', 'build': '99Z1'}}, REPO))
        self.assertEqual(chosen.children, [])

    def write(self, data):
        p = self.dir / 'm'
        p.write_bytes(data)
        return p


if __name__ == '__main__':
    unittest.main()
