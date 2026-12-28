"""Tests for tools/build-site.py: release choice, community list checks and the finished pages. No network."""
import importlib.util
import json
import shutil
import subprocess
import tarfile
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
_spec = importlib.util.spec_from_file_location("build_site", ROOT / "tools" / "build-site.py")
bs = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(bs)

GOOD = """
[kext]
name = "MyTouch"
version = "1.0.0"
author = "someone"
description = "Touch </script><script>alert(1)</script>"
license = "MIT"
source = "https://example.com/my/kext"
kpi_abi_version = 1
devices = ["bramble"]
verification = "host-only"
[download]
url = "https://example.com/my/MyTouch.kext"
sha256 = "%s"
size_bytes = 10
""" % ("a" * 64)


def release(tag, date, *names, commit="", device="redfin", **extra):
    return {"tag_name": tag, "html_url": "https://example.com/" + tag, "published_at": date + "T00:00:00Z", "prerelease": True,
            "draft": False, "manifest": {"device": device, "git_sha": commit, "kpi_abi_version": 1, "kexts": []},
            "assets": [{"name": n, "size": 1, "digest": "sha256:00", "browser_download_url": "https://example.com/" + n}
                       for n in names], **extra}


class PickRelease(unittest.TestCase):
    def test_newest_release_with_both_packs_for_this_phone(self):
        rels = [release("v1", "2026-01-01", "namios-oss-v1.tar.gz", "namios-kexts-redfin-v1.tar.gz"),
                release("v2", "2026-02-01", "namios-oss-v2.tar.gz", "namios-kexts-redfin-v2.tar.gz"),
                release("v3", "2026-03-01", "namios-oss-v3.tar.gz", "namios-kexts-bramble-v3.tar.gz", device="bramble"),
                release("v4", "2026-04-01", "namios-kexts-redfin-v4.tar.gz"),
                release("v5", "2026-05-01", "namios-oss-v5.tar.gz", "namios-kexts-redfin-v5.tar.gz", draft=True)]
        got = bs.pick_release(rels, "redfin")
        self.assertEqual((got["tag"], got["files"]["oss"]["name"], got["kexts_in_oss"]), ("v2", "namios-oss-v2.tar.gz", True))
        self.assertEqual(bs.pick_release(rels, "bramble")["tag"], "v3")
        self.assertIsNone(bs.pick_release(rels, "sunfish"))


class Community(unittest.TestCase):
    def load(self, text, name="MyTouch"):
        with tempfile.TemporaryDirectory() as td:
            folder = Path(td) / "kexts" / "community"
            folder.mkdir(parents=True)
            (folder / f"{name}.toml").write_text(text, encoding="utf-8")
            return bs.load_community(Path(td), {"NamiFPC": {}}, {"redfin", "bramble"})

    def test_good_entry(self):
        self.assertEqual(self.load(GOOD)[0]["name"], "MyTouch")

    def test_bad_entries(self):
        for old, new, want in (
                ('"https://example.com/my/MyTouch.kext"', '"http://example.com/x"', "url must start with https"),
                ('source = "https://example.com/my/kext"', 'source = "javascript:alert(1)"', "source must start with https"),
                ("a" * 64, "A" * 64, "sha256"), ('["bramble"]', '["pixel9"]', "unknown phones: pixel9"),
                ('"host-only"', '"works"', "verification"), ('"host-only"', '"human-verified"', "tested_on"),
                ('license = "MIT"\n', "", "'license' is missing"), ("kpi_abi_version = 1", "kpi_abi_version = true", "kpi_abi_version"),
                ('license = "MIT"', 'license = "MIT"\nreplaces = "Nope"', "unknown kext: Nope")):
            with self.subTest(want), self.assertRaisesRegex(bs.SiteError, want):
                self.assertIn(old, GOOD)
                self.load(GOOD.replace(old, new))

    def test_official_name_is_refused(self):
        with self.assertRaisesRegex(bs.SiteError, "name of a NamiOS kext"):
            self.load(GOOD.replace('name = "MyTouch"', 'name = "NamiFPC"'), "NamiFPC")


class Build(unittest.TestCase):
    def test_repository_sources(self):
        data = bs.load_sources(ROOT)
        self.assertEqual(data["devices"][0]["codename"], "redfin")
        self.assertNotRegex(json.dumps(data["status"]), r"tasks/|\*\*|\]\(")

    def test_pages_and_installer(self):
        with tempfile.TemporaryDirectory() as td:
            root, out = Path(td) / "repo", Path(td) / "out"
            for p in ("site", "docs/assets", "devices", "kexts"):
                shutil.copytree(ROOT / p, root / p)
            shutil.copy(ROOT / "README.md", root)
            for p in bs.INSTALLER_PATHS:
                if not (root / p).exists():
                    (root / p).parent.mkdir(parents=True, exist_ok=True)
                    (root / p).write_text("x")
            (root / "kexts/community/MyTouch.toml").write_text(GOOD, encoding="utf-8")
            git = ["git", "-C", str(root), "-c", "user.name=t", "-c", "user.email=t@example.com"]
            for cmd in (["init", "-q"], ["add", "-A"], ["commit", "-qm", "x"], ["tag", "v1"]):
                subprocess.run(git + cmd, check=True)
            rels = [release("v1", "2026-01-01", "namios-oss-v1.tar.gz", "namios-kexts-redfin-v1.tar.gz")]
            data = bs.build(root, out, rels, "o/r")
            inst = data["devices"][0]["release"]["files"]["installer"]
            with tarfile.open(out / inst["url"]) as tar:
                self.assertIn("namios-installer-v1/xnu/src/pexpert/pexpert/arm64/nami_board_gen.h", tar.getnames())
            for page in bs.PAGES:
                html = (out / page).read_text(encoding="utf-8")
                self.assertNotIn("alert(1)</script>", html)
                self.assertRegex(html, r'src="app\.js\?v=[0-9a-f]{10}"')
                self.assertRegex(html, r'href="style\.css\?v=[0-9a-f]{10}"')
                blob = html.split('id="data">')[1].split("</script>")[0]
                self.assertEqual(json.loads(blob)["community"][0]["name"], "MyTouch")
            bs.build(root, out, [], "o/r")                      # its own output may be replaced
            (out / ".nojekyll").unlink()
            with self.assertRaisesRegex(bs.SiteError, "not made by this tool"):
                bs.build(root, out, [], "o/r")


if __name__ == "__main__":
    unittest.main()
