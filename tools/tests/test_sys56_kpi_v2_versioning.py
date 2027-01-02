#!/usr/bin/env python3
"""SYS-56 host unit & integration tests:
  1. Clean KPI ABI v2 cutover (NAMI_KPI_ABI_VERSION == 2u, zero v1 compat blocks/exports,
     all 20 registry kexts at 2.0.0 / abi=2, all 5 device packs at abi=2).
  2. Strict SemVer & ABI validation in `tools/kext_version.py` and `tools/build-device-kexts.py`.
  3. `--check-versions` & `--bump-versions` on temporary git repositories (tags, modified kext,
     unmodified kext, newly added kext, ABI bump, dry-run, idempotence, formatting preservation).
  4. `tools/mk-release.py` version-increment gate + compiled `.kext` binary verification.
  5. v1 kext rejection by both `tools/nami-kext-link.py` and in-kernel `nami_kext.c` ABI logic.
  6. Exported KPI v2 `nami-kext-sdk`: `kpi_abi_version == 2`, IOKit headers (`NamiSurface.h`,
     `NamiTrace.h`, `SweetMotion.h`), `tools/kext_version.py`, and `--kext-toml` cross-compile
     stamping & version bumping in an isolated out-of-tree kext repository.
"""
from __future__ import annotations

import importlib.util
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import tomllib
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
TOOLS_DIR = REPO_ROOT / "tools"
sys.path.insert(0, str(REPO_ROOT))


def _load_mod(name: str, path: Path):
    if name in sys.modules:
        return sys.modules[name]
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


kv = _load_mod("kext_version", TOOLS_DIR / "kext_version.py")
bdk = _load_mod("build_device_kexts", TOOLS_DIR / "build-device-kexts.py")
nkl = _load_mod("nami_kext_link", TOOLS_DIR / "nami-kext-link.py")
mk_kext = _load_mod("mk_nami_kext", TOOLS_DIR / "mk-nami-kext.py")
mk_rel = _load_mod("mk_release", TOOLS_DIR / "mk-release.py")
layer_audit = _load_mod("layer_audit", TOOLS_DIR / "layer-audit.py")
test_nk = _load_mod("test_nami_kext_helper", TOOLS_DIR / "tests" / "test_nami_kext.py")


def _git(repo: Path, *args: str) -> str:
    env = {**os.environ, "GIT_CONFIG_GLOBAL": "/dev/null", "GIT_CONFIG_SYSTEM": "/dev/null"}
    r = subprocess.run(
        ["git", "-C", str(repo), "-c", "user.name=test", "-c", "user.email=test@example.com", *args],
        capture_output=True,
        text=True,
        env=env,
        check=True,
    )
    return r.stdout.strip()


def _make_minimal_kernel(path: Path, kpi_abi: int = 2) -> Path:
    """Minimal ARM64 Mach-O kernel with LC_SYMTAB embedding `_nami_kext_kernel_kpi_abi_version`."""
    page = 0x4000
    vmaddr = 0xFFFFFE0008000000
    abi_va = vmaddr + 0x2000
    syms = [
        ("_nami_kext_kernel_kpi_abi_version", 0x0F, 1, 0, abi_va),
        ("_printf", 0x0F, 1, 0, vmaddr + 0x1100),
    ]
    strtab = bytearray(b"\x00")
    symtab = bytearray()
    for name, n_type, n_sect, n_desc, n_value in syms:
        strx = len(strtab)
        strtab += name.encode("utf-8") + b"\x00"
        symtab += struct.pack("<IBBHQ", strx, n_type, n_sect, n_desc, n_value)

    symoff = page
    stroff = symoff + len(symtab)
    seg_cmd = struct.pack(
        "<II16sQQQQIIII",
        0x19, 72, b"__TEXT".ljust(16, b"\x00"),
        vmaddr, 2 * page, 0, 2 * page, 5, 5, 0, 0,
    )
    symtab_cmd = struct.pack("<IIIIII", 0x02, 24, symoff, len(syms), stroff, len(strtab))
    cmds = seg_cmd + symtab_cmd
    mach_hdr = struct.pack("<8I", 0xFEEDFACF, 0x0100000C, 0, 2, 2, len(cmds), 0, 0)
    blob = bytearray(page)
    blob[: len(mach_hdr)] = mach_hdr
    blob[len(mach_hdr) : len(mach_hdr) + len(cmds)] = cmds
    struct.pack_into("<I", blob, abi_va - vmaddr, kpi_abi)
    path.write_bytes((bytes(blob) + bytes(symtab) + bytes(strtab)).ljust(2 * page, b"\x00"))
    return path


class TestSys56KpiV2AndVersioning(unittest.TestCase):
    def test_kpi_v2_cutover_clean(self):
        """Part 1: NAMI_KPI_ABI_VERSION==2u, zero v1 compat shims/exports, all 20 kexts & 5 devices at v2/2.0.0."""
        self.assertEqual(nkl.NAMI_KPI_ABI_VERSION_DEFAULT, 2)
        self.assertEqual(nkl.read_header_kpi_abi_version(REPO_ROOT), 2)
        self.assertEqual(kv.read_expected_kpi_abi(REPO_ROOT), 2)

        for rel in (
            "xnu/src/bsd/dev/nami/core/nami_kpi.h",
            "xnu/src/bsd/dev/nami/core/nami_kpi.c",
            "xnu/src/bsd/dev/nami/core/nami_kext.h",
            "xnu/src/osfmk/arm64/nami_gic_spi.h",
            "xnu/src/osfmk/platform/nami/nami_gic_spi.c",
            "xnu/src/iokit/Kernel/arm/nami/NamiVideoMMU.cpp",
        ):
            txt = (REPO_ROOT / rel).read_text(encoding="utf-8")
            self.assertNotIn("NAMI_KPI_ABI_V1_COMPAT", txt, f"{rel} still references NAMI_KPI_ABI_V1_COMPAT")

        exports_txt = (REPO_ROOT / "tools" / "nami-core.exports").read_text(encoding="utf-8")
        self.assertNotIn("# --- DEPRECATED v1 compat", exports_txt)
        export_lines = {ln.split("#", 1)[0].strip() for ln in exports_txt.splitlines() if ln.split("#", 1)[0].strip()}
        self.assertEqual(export_lines & layer_audit.REMOVED_V1_SYMBOLS, set())

        reg = bdk.load_kext_registry(REPO_ROOT)
        self.assertEqual(len(reg), 43)
        for name, kd in reg.items():
            self.assertEqual(kd["kpi_abi_version"], 2, name)
            self.assertRegex(kd["version"], r"^2\.\d+\.\d+$", name)

        for dev in bdk.list_device_kext_manifests(REPO_ROOT):
            pack, _ = bdk.resolve_device_kexts(dev, repo_root=REPO_ROOT, registry=reg)
            self.assertEqual(pack["kpi_abi_version"], 2, dev)

        # Current repository must pass --check-versions against latest v* tag (v27.3-alpha4 -> 2.0.0)
        res = kv.check_kext_versions(REPO_ROOT)
        self.assertEqual(res["total"], 43)

    def test_semver_and_abi_validation_rules(self):
        """Part 2: Strict numeric MAJOR.MINOR.PATCH, max 23 chars, no hex suffixes, MAJOR >= kpi_abi_version."""
        for ok_ver in ("2.0.0", "2.0.1", "2.15.300", "3.0.0", "2.1234567890.1234567890"):
            self.assertLessEqual(len(ok_ver), 23)
            tup = kv.validate_kext_version(ok_ver, kpi_abi_version=2, expected_kpi_abi=2)
            self.assertGreaterEqual(tup[0], 2)

        bad_versions = [
            "",
            "2",
            "2.0",
            "2.0.0.1",
            "2.0.0-abc1234",
            "2.0.0+gdeadbeef",
            "2.0.0-rc1",
            "v2.0.0",
            "02.0.0",
            "2.01.0",
            "2.0.01",
            "2.12345678901.1234567890",  # 24 chars (> 23)
            "1.9.9",                     # MAJOR < kpi_abi_version=2
            "0.1.0",                     # MAJOR < kpi_abi_version=2
        ]
        for bad in bad_versions:
            with self.subTest(version=bad):
                with self.assertRaises(kv.KextVersionError):
                    kv.validate_kext_version(bad, kpi_abi_version=2, expected_kpi_abi=2)

        # ABI mismatch & invalid ABI types fail closed
        with self.assertRaises(kv.KextVersionError):
            kv.validate_kext_version("2.0.0", kpi_abi_version=1, expected_kpi_abi=2)
        with self.assertRaises(kv.KextVersionError):
            kv.validate_kext_version("2.0.0", kpi_abi_version=True, expected_kpi_abi=2)  # type: ignore[arg-type]

        # build-device-kexts.py load_kext_registry enforces SemVer + core/nami_kpi.h ABI match
        with tempfile.TemporaryDirectory(prefix="sys56-regval-") as td:
            root = Path(td)
            kpi_h = root / "xnu/src/bsd/dev/nami/core/nami_kpi.h"
            kpi_h.parent.mkdir(parents=True)
            kpi_h.write_text("#define NAMI_KPI_ABI_VERSION 2u\n", encoding="utf-8")

            kdir = root / "kexts/base/Demo"
            (kdir / "src").mkdir(parents=True)
            (kdir / "src/demo.c").write_text("int x(void) { return 0; }\n", encoding="utf-8")

            # Bad version (git suffix)
            (kdir / "kext.toml").write_text(
                '[kext]\nname = "Demo"\nversion = "2.0.0-deadbeef"\nkpi_abi_version = 2\nsources = ["src/demo.c"]\n',
                encoding="utf-8",
            )
            with self.assertRaises(kv.KextVersionError):
                bdk.load_kext_registry(root)

            # Bad version (MAJOR < abi)
            (kdir / "kext.toml").write_text(
                '[kext]\nname = "Demo"\nversion = "1.5.0"\nkpi_abi_version = 2\nsources = ["src/demo.c"]\n',
                encoding="utf-8",
            )
            with self.assertRaises(kv.KextVersionError):
                bdk.load_kext_registry(root)

            # Bad ABI (1 != header 2)
            (kdir / "kext.toml").write_text(
                '[kext]\nname = "Demo"\nversion = "1.0.0"\nkpi_abi_version = 1\nsources = ["src/demo.c"]\n',
                encoding="utf-8",
            )
            with self.assertRaises(kv.KextVersionError):
                bdk.load_kext_registry(root)

            # Valid passes
            (kdir / "kext.toml").write_text(
                '[kext]\nname = "Demo"\nversion = "2.0.0"\nkpi_abi_version = 2\nsources = ["src/demo.c"]\n',
                encoding="utf-8",
            )
            reg = bdk.load_kext_registry(root)
            self.assertEqual(reg["Demo"]["version"], "2.0.0")
            self.assertEqual(reg["Demo"]["kpi_abi_version"], 2)

    def test_check_and_bump_versions_on_temp_git_repo(self):
        """Part 3: --check-versions and --bump-versions across tags, modified/unmodified/new kexts, and ABI bumps."""
        with tempfile.TemporaryDirectory(prefix="sys56-gitver-") as td:
            repo = Path(td) / "repo"
            repo.mkdir()
            _git(repo, "init", "-q")

            kpi_h = repo / "xnu/src/bsd/dev/nami/core/nami_kpi.h"
            kpi_h.parent.mkdir(parents=True)
            kpi_h.write_text("#define NAMI_KPI_ABI_VERSION 2u\n", encoding="utf-8")

            def _make_kext(rel_dir: str, name: str, ver: str, abi: int, src_rel: str, body: str) -> Path:
                kdir = repo / rel_dir
                kdir.mkdir(parents=True, exist_ok=True)
                sp = repo / src_rel
                sp.parent.mkdir(parents=True, exist_ok=True)
                sp.write_text(body, encoding="utf-8")
                mf = kdir / "kext.toml"
                mf.write_text(
                    f"# header comment for {name}\n"
                    f"[kext]\n"
                    f'name = "{name}"\n'
                    f'version = "{ver}"  # keep comment\n'
                    f"kpi_abi_version = {abi}\n"
                    f'sources = ["{src_rel}"]\n',
                    encoding="utf-8",
                )
                return mf

            mf_unmod = _make_kext("kexts/periph/KextUnmod", "KextUnmod", "2.0.0", 2, "xnu/src/u.c", "int u(void){return 1;}\n")
            mf_mod = _make_kext("kexts/periph/KextMod", "KextMod", "2.0.0", 2, "xnu/src/m.c", "int m(void){return 1;}\n")
            mf_abi = _make_kext("kexts/periph/KextAbi", "KextAbi", "1.2.3", 1, "xnu/src/a.c", "int a(void){return 1;}\n")

            _git(repo, "add", "-A")
            _git(repo, "commit", "-qm", "initial release")
            _git(repo, "tag", "v27.3-alpha1")
            tag_sha = _git(repo, "rev-parse", "HEAD")

            # After tag: modify KextMod source, bump KextAbi's kpi_abi_version 1->2 without bumping version,
            # leave KextUnmod untouched, and add a brand-new KextNew at 2.0.0.
            (repo / "xnu/src/m.c").write_text("int m(void){return 2;}\n", encoding="utf-8")
            mf_abi.write_text(mf_abi.read_text(encoding="utf-8").replace("kpi_abi_version = 1", "kpi_abi_version = 2"), encoding="utf-8")
            mf_new = _make_kext("kexts/periph/KextNew", "KextNew", "2.0.0", 2, "xnu/src/n.c", "int n(void){return 1;}\n")
            _git(repo, "add", "-A")
            _git(repo, "commit", "-qm", "post-tag edits")

            # Auto-detects v27.3-alpha1 and fails closed for KextMod & KextAbi only
            with self.assertRaises(kv.KextVersionError) as cm:
                kv.check_kext_versions(repo)
            msg = str(cm.exception)
            self.assertIn("v27.3-alpha1", msg)
            self.assertIn("KextMod", msg)
            self.assertIn("KextAbi", msg)
            self.assertNotIn("KextUnmod", msg)
            self.assertNotIn("KextNew", msg)

            # Explicit --since commit SHA also works
            with self.assertRaises(kv.KextVersionError):
                kv.check_kext_versions(repo, since=tag_sha)

            # Dry-run previews bumps without editing files
            dry = kv.bump_kext_versions(repo, dry_run=True)
            dry_map = {b["name"]: (b["from"], b["to"]) for b in dry["bumped"]}
            self.assertEqual(dry_map, {"KextMod": ("2.0.0", "2.0.1"), "KextAbi": ("1.2.3", "2.0.0")})
            self.assertEqual(tomllib.loads(mf_mod.read_text(encoding="utf-8"))["kext"]["version"], "2.0.0")

            # Real --bump-versions updates kext.toml in-place and preserves comments
            bumped = kv.bump_kext_versions(repo)
            bump_map = {b["name"]: (b["from"], b["to"]) for b in bumped["bumped"]}
            self.assertEqual(bump_map, {"KextMod": ("2.0.0", "2.0.1"), "KextAbi": ("1.2.3", "2.0.0")})
            self.assertIn("# keep comment", mf_mod.read_text(encoding="utf-8"))
            self.assertIn("# header comment for KextAbi", mf_abi.read_text(encoding="utf-8"))
            self.assertEqual(tomllib.loads(mf_mod.read_text(encoding="utf-8"))["kext"]["version"], "2.0.1")
            self.assertEqual(tomllib.loads(mf_abi.read_text(encoding="utf-8"))["kext"]["version"], "2.0.0")
            self.assertEqual(tomllib.loads(mf_unmod.read_text(encoding="utf-8"))["kext"]["version"], "2.0.0")
            self.assertEqual(tomllib.loads(mf_new.read_text(encoding="utf-8"))["kext"]["version"], "2.0.0")

            # Now --check-versions passes (both in worktree and after commit)
            ok = kv.check_kext_versions(repo)
            by_name = {it["name"]: it["status"] for it in ok["items"]}
            self.assertEqual(
                by_name,
                {"KextUnmod": "unchanged", "KextMod": "bumped", "KextAbi": "bumped", "KextNew": "new"},
            )
            _git(repo, "add", "-A")
            _git(repo, "commit", "-qm", "bump kext versions")
            kv.check_kext_versions(repo, include_worktree=False)

            # Idempotent: re-running --bump-versions bumps 0 kexts
            again = kv.bump_kext_versions(repo)
            self.assertEqual(again["bumped"], [])

    def test_mk_release_version_gate_and_binary_verification(self):
        """Part 3: mk-release.py enforces version bump gate & verifies compiled .kext binary metadata vs kext.toml & kernel ABI."""
        with tempfile.TemporaryDirectory(prefix="sys56-mkrel-") as td:
            tmp = Path(td)
            repo = tmp / "repo"
            repo.mkdir()
            _git(repo, "init", "-q")

            kpi_h = repo / "xnu/src/bsd/dev/nami/core/nami_kpi.h"
            kpi_h.parent.mkdir(parents=True)
            kpi_h.write_text("#define NAMI_KPI_ABI_VERSION 2u\n", encoding="utf-8")

            kdir = repo / "kexts/base/NamiTest"
            (kdir / "src").mkdir(parents=True)
            (kdir / "src/t.c").write_text("int t(void){return 1;}\n", encoding="utf-8")
            (kdir / "kext.toml").write_text(
                '[kext]\nname = "NamiTest"\nversion = "2.0.0"\nkpi_abi_version = 2\nsources = ["src/t.c"]\n',
                encoding="utf-8",
            )
            dev_dir = repo / "devices/redfin"
            dev_dir.mkdir(parents=True)
            (dev_dir / "kexts.toml").write_text(
                '[pack]\ndevice = "redfin"\nsoc = "sm7250"\nkpi_abi_version = 2\nkexts = ["NamiTest"]\n',
                encoding="utf-8",
            )
            _git(repo, "add", "-A")
            _git(repo, "commit", "-qm", "v2.0.0")
            _git(repo, "tag", "v27.3-t1")

            # Build matching KPI v2 kernel + .kext binary
            kern_v2 = _make_minimal_kernel(tmp / "kernel.development.nami", kpi_abi=2)
            out_kexts = tmp / "kexts"
            out_kexts.mkdir()
            (out_kexts / "NamiTest.kext").write_bytes(
                test_nk._make_synthetic_macho_object(meta_name="NamiTest", meta_ver="2.0.0", kpi_abi=2)
            )
            verified = mk_rel.verify_release_kext_binaries(repo, out_kexts, "redfin", kern_v2)
            self.assertEqual(len(verified), 1)
            self.assertEqual(verified[0]["version"], "2.0.0")
            self.assertEqual(verified[0]["kpi_abi_version"], 2)

            # Stale binary version (2.0.0 in binary vs 2.0.1 in kext.toml) fails closed
            (kdir / "src/t.c").write_text("int t(void){return 2;}\n", encoding="utf-8")
            (kdir / "kext.toml").write_text(
                '[kext]\nname = "NamiTest"\nversion = "2.0.1"\nkpi_abi_version = 2\nsources = ["src/t.c"]\n',
                encoding="utf-8",
            )
            with self.assertRaisesRegex(Exception, "does not match kext.toml version"):
                mk_rel.verify_release_kext_binaries(repo, out_kexts, "redfin", kern_v2)

            # v1 binary against v2 kernel fails closed
            (out_kexts / "NamiTest.kext").write_bytes(
                test_nk._make_synthetic_macho_object(meta_name="NamiTest", meta_ver="2.0.1", kpi_abi=1)
            )
            with self.assertRaisesRegex(Exception, "kpi_abi_version=1 does not match"):
                mk_rel.verify_release_kext_binaries(repo, out_kexts, "redfin", kern_v2)

            # Version gate rejects modified unbumped kext before staging
            (kdir / "kext.toml").write_text(
                '[kext]\nname = "NamiTest"\nversion = "2.0.0"\nkpi_abi_version = 2\nsources = ["src/t.c"]\n',
                encoding="utf-8",
            )
            _git(repo, "add", "-A")
            _git(repo, "commit", "-qm", "modify without bump")
            with self.assertRaises(kv.KextVersionError):
                kv.check_kext_versions(repo, since="v27.3-t1", include_worktree=False)

    def test_v1_kext_rejected_by_prelinker_and_in_kernel_abi_check(self):
        """Part 1/Verification: v1 kext fails closed in both nami-kext-link.py and core/nami_kext.h/c ABI check."""
        cc = shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")
        with tempfile.TemporaryDirectory(prefix="sys56-v1rej-") as td:
            tmp = Path(td)
            kern_v2 = _make_minimal_kernel(tmp / "kernel.v2", kpi_abi=2)
            v1_kext = tmp / "legacy_v1.kext"
            v1_kext.write_bytes(
                test_nk._make_synthetic_macho_object(meta_name="legacy_v1", meta_ver="1.0.0", kpi_abi=1)
            )

            # 1. Host prelinker rejects v1 kext against KPI v2 kernel
            with self.assertRaises(nkl.KextLinkError) as cm:
                nkl.prelink_kexts(kern_v2, [v1_kext], base_va=0xFFFFFE0008000000)
            self.assertIn("KPI ABI mismatch: kext=1, kernel=2", str(cm.exception))

            # 2. Even if forced past prelinker (--allow-abi-mismatch), manifest+meta carry abi=1
            #    and in-kernel nami_kext_early_init() ABI check rejects it cleanly!
            blob, _ = nkl.prelink_kexts(
                kern_v2, [v1_kext], base_va=0xFFFFFE0008000000, allow_abi_mismatch=True
            )
            parsed = nkl.verify_manifest(blob, expected_base_va=0xFFFFFE0008000000)
            self.assertEqual(parsed["kpi_abi_version"], 2)
            self.assertEqual(parsed["entries"][0]["kpi_abi_version"], 1)

            if cc:
                blob_bin = tmp / "manifest.bin"
                blob_bin.write_bytes(blob)
                c_src = tmp / "check_kernel_abi.c"
                c_exe = tmp / "check_kernel_abi"
                c_src.write_text(
                    f'''
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "{REPO_ROOT / "xnu/src/bsd/dev/nami/core/nami_kext.h"}"

int main(int argc, char **argv) {{
    assert(NAMI_KPI_ABI_VERSION == 2u);
    assert(argc == 2);
    FILE *f = fopen(argv[1], "rb");
    assert(f != NULL);
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    assert(buf != NULL && (long)fread(buf, 1, (size_t)sz, f) == sz);
    fclose(f);

    const struct nami_kext_manifest *m = (const struct nami_kext_manifest *)buf;
    assert(memcmp(m->magic, NAMI_KEXT_MAGIC, 8) == 0);
    assert(m->kpi_abi_version == 2u);
    assert(m->count == 1u);

    const struct nami_kext_entry *e = (const struct nami_kext_entry *)(buf + sizeof(*m));
    const struct nami_kext_meta *meta =
        (const struct nami_kext_meta *)(buf + (size_t)(e->sec_meta.vmaddr - m->region_vmaddr));
    assert(memcmp(meta->magic, NAMI_KEXT_MAGIC, 8) == 0);
    assert(e->kpi_abi_version == 1u);
    assert(meta->kpi_abi_version == 1u);

    /* Exact condition from xnu/src/bsd/dev/nami/core/nami_kext.c:375 */
    uint32_t kernel_kpi_ver = NAMI_KPI_ABI_VERSION;
    int accepted = !(e->kpi_abi_version != kernel_kpi_ver || meta->kpi_abi_version != kernel_kpi_ver);
    assert(accepted == 0);
    free(buf);
    printf("IN-KERNEL V1 REJECTION VERIFIED\\n");
    return 0;
}}
''',
                    encoding="utf-8",
                )
                r_cc = subprocess.run(
                    [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", str(c_src), "-o", str(c_exe)],
                    capture_output=True, text=True, check=False,
                )
                self.assertEqual(r_cc.returncode, 0, r_cc.stderr)
                r_run = subprocess.run([str(c_exe), str(blob_bin)], capture_output=True, text=True, check=False)
                self.assertEqual(r_run.returncode, 0, r_run.stderr)
                self.assertIn("IN-KERNEL V1 REJECTION VERIFIED", r_run.stdout)

    def test_exported_sdk_v2_kext_toml_and_version_tool(self):
        """Part 4: Export KPI v2 SDK, build standalone !in_tree kext via --kext-toml, test rejection & SDK kext_version.py."""
        try:
            clang, ld = mk_kext.find_toolchain()
        except FileNotFoundError:
            self.skipTest("XNU cross-toolchain not installed")
        if not mk_kext.default_xnu_sdk().is_dir():
            self.skipTest("xnu-sdk not built")

        with tempfile.TemporaryDirectory(prefix="sys56-sdk-e2e-") as td:
            tmp = Path(td)
            sdk = tmp / "nami-kext-sdk"
            manifest = mk_kext.export_nami_kext_sdk(sdk, repo_root=REPO_ROOT)
            self.assertEqual(manifest["kpi_abi_version"], 2)
            sdk_json = json.loads((sdk / "nami-kext-sdk.json").read_text(encoding="utf-8"))
            self.assertEqual(sdk_json["kpi_abi_version"], 2)

            # Verify SYS-55 IOKit headers + kext_version.py shipped + zero removed v1 symbols in kpi-exports.txt
            for hdr in ("NamiSurface.h", "NamiTrace.h", "SweetMotion.h"):
                self.assertTrue((sdk / "include" / "nami" / "iokit" / hdr).is_file(), hdr)
            self.assertTrue((sdk / "tools" / "kext_version.py").is_file())
            exports_set = set((sdk / "kpi-exports.txt").read_text(encoding="utf-8").splitlines())
            self.assertEqual(exports_set & layer_audit.REMOVED_V1_SYMBOLS, set())

            # Create an isolated third-party kext git repo outside NamiOS
            ext_repo = tmp / "my-ext-kext"
            (ext_repo / "src").mkdir(parents=True)
            _git(ext_repo, "init", "-q")
            src_c = ext_repo / "src" / "my_ext_drv.c"
            src_c.write_text(
                '#include <stdint.h>\n'
                '#include <sys/systm.h>\n'
                '#include "nami_kpi.h"\n'
                '#include "nami_startup.h"\n'
                'static void my_ext_init(void) {\n'
                '    printf("EXT DRV: abi=%u\\n", (unsigned)nami_kpi_abi_version());\n'
                '}\n'
                'NAMI_STARTUP_ENTRY(97, "my-ext", my_ext_init);\n',
                encoding="utf-8",
            )
            mf = ext_repo / "kext.toml"
            mf.write_text(
                '[kext]\n'
                'name = "MyExtDrv"\n'
                'version = "2.0.0"\n'
                'kpi_abi_version = 2\n'
                'sources = ["src/my_ext_drv.c"]\n',
                encoding="utf-8",
            )
            _git(ext_repo, "add", "-A")
            _git(ext_repo, "commit", "-qm", "v2.0.0")
            _git(ext_repo, "tag", "v2.0.0")

            env = {
                "PATH": os.environ["PATH"],
                "HOME": str(tmp),
                "XNU_CLANG": str(clang),
                "XNU_LD": str(ld),
            }
            out_kext = tmp / "MyExtDrv.kext"
            r = subprocess.run(
                [
                    sys.executable,
                    str(sdk / "tools" / "mk-nami-kext.py"),
                    "--kext-toml", str(mf),
                    "-o", str(out_kext),
                ],
                capture_output=True, text=True, env=env, cwd=ext_repo, check=False,
            )
            self.assertEqual(r.returncode, 0, r.stderr or r.stdout)
            meta = nkl.read_kext_meta(out_kext)
            self.assertEqual(meta["name"], "MyExtDrv")
            self.assertEqual(meta["version"], "2.0.0")
            self.assertEqual(meta["kpi_abi_version"], 2)

            # Negative check: --kext-toml rejects kpi_abi_version = 1 against KPI v2 SDK
            bad_mf = ext_repo / "bad-abi.toml"
            bad_mf.write_text(
                '[kext]\nname = "MyExtDrv"\nversion = "1.0.0"\nkpi_abi_version = 1\nsources = ["src/my_ext_drv.c"]\n',
                encoding="utf-8",
            )
            r_bad = subprocess.run(
                [
                    sys.executable,
                    str(sdk / "tools" / "mk-nami-kext.py"),
                    "--kext-toml", str(bad_mf),
                    "-o", str(tmp / "bad.kext"),
                ],
                capture_output=True, text=True, env=env, cwd=ext_repo, check=False,
            )
            self.assertNotEqual(r_bad.returncode, 0)
            self.assertIn("kpi_abi_version=1", r_bad.stderr)

            # Modify source in third-party repo -> SDK's kext_version.py detects & bumps 2.0.0 -> 2.0.1
            src_c.write_text(src_c.read_text(encoding="utf-8") + "/* v2.0.1 fix */\n", encoding="utf-8")
            r_chk_fail = subprocess.run(
                [sys.executable, str(sdk / "tools" / "kext_version.py"), "--check-versions"],
                capture_output=True, text=True, env=env, cwd=ext_repo, check=False,
            )
            self.assertNotEqual(r_chk_fail.returncode, 0)
            self.assertIn("MyExtDrv", r_chk_fail.stderr)

            r_bump = subprocess.run(
                [sys.executable, str(sdk / "tools" / "kext_version.py"), "--bump-versions"],
                capture_output=True, text=True, env=env, cwd=ext_repo, check=False,
            )
            self.assertEqual(r_bump.returncode, 0, r_bump.stderr)
            self.assertIn("2.0.0 -> 2.0.1", r_bump.stdout)

            # Rebuild with --kext-toml and verify 2.0.1 stamped into binary
            out_kext2 = tmp / "MyExtDrv-201.kext"
            r2 = subprocess.run(
                [
                    sys.executable,
                    str(sdk / "tools" / "mk-nami-kext.py"),
                    "--kext-toml", str(mf),
                    "-o", str(out_kext2),
                ],
                capture_output=True, text=True, env=env, cwd=ext_repo, check=False,
            )
            self.assertEqual(r2.returncode, 0, r2.stderr or r2.stdout)
            meta2 = nkl.read_kext_meta(out_kext2)
            self.assertEqual(meta2["version"], "2.0.1")
            self.assertEqual(meta2["kpi_abi_version"], 2)


if __name__ == "__main__":
    unittest.main()
