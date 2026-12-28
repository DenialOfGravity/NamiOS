#!/usr/bin/env python3
"""Links between driver kexts (SYS-62): tools/nami_links.py, its callers and the exception list.

Each refusal has a test: a loop, a link that does not point to a platform kext, an import `depends` does not name,
a `depends` entry nothing uses, a listed link that is gone, and a new line in the exception list.
"""
from __future__ import annotations

import importlib.util
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
TOOLS_DIR = REPO_ROOT / "tools"

# The links that existed when the rule was made. tools/layer-audit.allow may list only these, and fewer over time.
BASELINE_LINKS = {
    ("QcomAdrenoA6xx", "QcomDisplayMDSS"),
    ("QcomDisplayMDSS", "QcomAdrenoA6xx"),
    ("QcomModemIPA", "QcomAudioADSP"),
    ("QcomAudioADSP", "QcomModemIPA"),
    ("QcomWCN399x", "QcomModemIPA"),
}


def _load(name: str, filename: str):
    if name in sys.modules:
        return sys.modules[name]
    spec = importlib.util.spec_from_file_location(name, TOOLS_DIR / filename)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


nl = _load("nami_links_test", "nami_links.py")
nkl = _load("nami_kext_link", "nami-kext-link.py")
mk = _load("mk_nami_kext", "mk-nami-kext.py")
bdk = _load("build_device_kexts_test", "build-device-kexts.py")


class TestLinkRules(unittest.TestCase):
    PLAT = {"Soc"}

    def errors(self, declared, allowed=frozenset()):
        return nl.link_errors(declared, self.PLAT, set(allowed))

    def test_platform_links_are_fine(self):
        self.assertEqual(self.errors({"A": {"Soc"}, "B": {"Soc"}, "Soc": set()}), [])

    def test_new_direct_link_is_refused(self):
        errs = self.errors({"A": {"B"}, "B": set()})
        self.assertEqual(len(errs), 1)
        self.assertIn("link A -> B", errs[0])
        self.assertEqual(self.errors({"A": {"B"}, "B": set()}, {("A", "B")}), [])

    def test_loop_is_refused(self):
        errs = self.errors({"A": {"B"}, "B": {"C"}, "C": {"A"}})
        self.assertTrue(any("dependency loop: A -> B -> C -> A" in e for e in errs), errs)

    def test_platform_kext_needing_a_driver_is_a_loop(self):
        errs = self.errors({"A": {"Soc"}, "Soc": {"A"}})
        self.assertTrue(any("dependency loop" in e for e in errs), errs)

    def test_listed_link_that_is_gone_must_be_removed(self):
        errs = self.errors({"A": set(), "B": set()}, {("A", "B")})
        self.assertEqual(len(errs), 1)
        self.assertIn("may only shrink", errs[0])

    def test_undeclared_import(self):
        errs = nl.import_errors({"A": {"Soc": ["_s"]}, "Soc": {}}, {"A": set(), "Soc": set()}, self.PLAT, set())
        self.assertEqual(len(errs), 1)
        self.assertIn("undeclared: A imports _s from Soc", errs[0])

    def test_unused_dependency(self):
        errs = nl.import_errors({"A": {}, "Soc": {}}, {"A": {"Soc"}, "Soc": set()}, self.PLAT, set())
        self.assertEqual(len(errs), 1)
        self.assertIn("unused: A depends on Soc", errs[0])

    def test_dependency_outside_the_checked_set_is_not_called_unused(self):
        self.assertEqual(nl.import_errors({"A": {}}, {"A": {"Soc"}}, self.PLAT, set()), [])

    def test_vague_linkage_needs_one_declared_owner(self):
        imports = {"A": {"Soc|B": ["_inline"]}, "B": {}, "Soc": {}}
        self.assertEqual(nl.import_errors(imports, {"A": {"Soc"}}, self.PLAT, set()), [])

    def test_exception_list_only_shrinks(self):
        listed = nl.read_allowed_links()
        self.assertLessEqual(listed, BASELINE_LINKS, f"new link exceptions: {sorted(listed - BASELINE_LINKS)}")

    def test_check_sync_refuses_a_new_link(self):
        defs = [{"name": "A", "depends": ["B"]}, {"name": "B", "depends": []}]
        with tempfile.TemporaryDirectory() as td:
            with self.assertRaisesRegex(RuntimeError, "link A -> B"):
                bdk._check_links(defs, "test", repo_root=Path(td))


class TestBuiltKexts(unittest.TestCase):
    """The same rules read from real .kext files."""

    def setUp(self):
        try:
            mk.find_toolchain()
        except FileNotFoundError:
            self.skipTest("XNU cross-toolchain not installed")
        if not mk.default_xnu_sdk().is_dir():
            self.skipTest("xnu-sdk not built")
        self.tmp = tempfile.TemporaryDirectory(prefix="nami-links-")
        self.dir = Path(self.tmp.name)
        self.addCleanup(self.tmp.cleanup)

    def build(self, name: str, body: str, *, platform: bool = False):
        src = self.dir / f"{name}.c"
        src.write_text(body, encoding="utf-8")
        out = self.dir / f"{name}.kext"
        mk.compile_kext([src], out, bundle_meta=(name, "2.0.0"), platform=platform, check_kpi=False)
        return nkl.parse_kext(out)

    def test_imports_and_platform_flag_come_from_the_kext(self):
        soc = self.build("Soc", "int soc_call(void) { return 1; }\n", platform=True)
        peer = self.build("Peer", "int peer_call(void) { return 2; }\n")
        user = self.build("User", "int soc_call(void); int peer_call(void);\n"
                                  "int user(void) { return soc_call() + peer_call(); }\n")
        parsed = [soc, peer, user]
        self.assertTrue(soc.meta_flags & nkl.NAMI_KEXT_F_PLATFORM)
        self.assertFalse(peer.meta_flags & nkl.NAMI_KEXT_F_PLATFORM)
        imports = nl.peer_imports(parsed)
        self.assertEqual(imports["User"], {"Soc": ["_soc_call"], "Peer": ["_peer_call"]})
        platform = {k.meta_name for k in parsed if k.meta_flags & nkl.NAMI_KEXT_F_PLATFORM}

        errs = nl.import_errors(imports, {"User": {"Soc"}, "Peer": {"Soc"}, "Soc": set()}, platform, set())
        self.assertTrue(any(e.startswith("undeclared: User imports _peer_call") for e in errs), errs)
        self.assertTrue(any(e.startswith("unused: Peer depends on Soc") for e in errs), errs)
        self.assertTrue(any("link User -> Peer" in e for e in errs), errs)


if __name__ == "__main__":
    unittest.main()
