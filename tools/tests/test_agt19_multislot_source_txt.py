#!/usr/bin/env python3
"""AGT-19 host-only unit tests:
  1. tools/agent/localbuild/xnu.sh writes SOURCE.txt and BUILD.txt when invoked directly
     on a git worktree (clean SHA vs -dirty for uncommitted xnu/src edits, preserving
     pre-existing SOURCE.txt, and clean HEAD under XNU_TREE git-archive mode), plus
     track.py verified_images() compatibility (accepts clean SHA, skips -dirty).
  2. tools/build-device-kexts.py records kernel_uuid, kernel_verified, and kernel_config
     in kexts-manifest.json.
  3. tools/layer-audit.py prioritizes kexts-manifest.json kernel_uuid / kernel_verified
     in pick_nodrivers_slot() and audit_kexts_dir() even when another xnu-nodrivers-slot-*
     has a newer mtime (and is stale for the current checkout).

Run:
  python3 -m unittest tools/tests/test_agt19_multislot_source_txt.py
"""
from __future__ import annotations

import hashlib
import importlib.util
import json
import os
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import unittest
import uuid
from pathlib import Path
from unittest import mock

REPO = Path(__file__).resolve().parents[2]
TOOLS_DIR = REPO / "tools"
XNU_SH = TOOLS_DIR / "agent" / "localbuild" / "xnu.sh"


def _load(name: str, path: Path):
    if name in sys.modules:
        return sys.modules[name]
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


nkl = _load("nami_kext_link_agt19", TOOLS_DIR / "nami-kext-link.py")
bdk = _load("build_device_kexts_agt19", TOOLS_DIR / "build-device-kexts.py")
la = _load("layer_audit_agt19", TOOLS_DIR / "layer-audit.py")
track = _load("track_agt19", TOOLS_DIR / "agent" / "track.py")


def _git(repo: Path, *args: str) -> str:
    r = subprocess.run(
        [
            "git", "-C", str(repo),
            "-c", "user.name=test",
            "-c", "user.email=test@local",
            "-c", "core.hooksPath=/dev/null",
            *args,
        ],
        check=True,
        capture_output=True,
        text=True,
    )
    return r.stdout.strip()


def _make_exec(path: Path, body: str = "#!/bin/sh\nexit 0\n") -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(body, encoding="utf-8")
    path.chmod(path.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)


def _sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def _make_synth_kernel(
    path: Path,
    *,
    kernel_uuid: str,
    extra_syms: list[str] | None = None,
    kabi_count: int = 16,
    mtime: float | None = None,
) -> Path:
    """Build a minimal 64-bit ARM64 Mach-O kernel with LC_UUID, LC_SYMTAB, and __nami_kabi."""
    path.parent.mkdir(parents=True, exist_ok=True)
    page = 0x4000
    vmaddr = 0xFFFFFE0007004000
    abi_va = vmaddr + 0x100
    pol_va = vmaddr + 0x104
    base_va = vmaddr + 0x200
    kabi_off = 0x1000
    kabi_va = vmaddr + kabi_off

    names = [
        "_nami_kext_kernel_kpi_abi_version",
        "_nami_kext_kernel_build_policy",
        *(extra_syms or ["_nami_rt_param_get"]),
    ]
    strtab = bytearray(b"\x00")
    symtab = bytearray()
    for idx, nm in enumerate(names):
        soff = len(strtab)
        strtab += nm.encode("utf-8") + b"\x00"
        if nm == "_nami_kext_kernel_kpi_abi_version":
            va = abi_va
        elif nm == "_nami_kext_kernel_build_policy":
            va = pol_va
        else:
            va = base_va + idx * 0x10
        symtab += struct.pack("<IBBHQ", soff, nkl.N_SECT | nkl.N_EXT, 1, 0, va)

    kabi_entries = b"".join(struct.pack("<Q16s", i + 1, bytes([i & 0xFF]) * 16) for i in range(kabi_count))
    kabi_payload = struct.pack("<8sIIIIQ", b"NAMIKABI", 1, kabi_count, max(kabi_count, 16), 0, 0) + kabi_entries
    seg_cmdsize = 72 + 80
    sect_kabi = struct.pack(
        "<16s16sQQIIIIIIII",
        b"__nami_kabi".ljust(16, b"\0"),
        b"__DATA_CONST".ljust(16, b"\0"),
        kabi_va,
        len(kabi_payload),
        kabi_off,
        3,
        0, 0, 0, 0, 0, 0,
    )
    seg_cmd = struct.pack(
        "<II16sQQQQIIII",
        nkl.LC_SEGMENT_64,
        seg_cmdsize,
        b"__DATA_CONST".ljust(16, b"\0"),
        vmaddr,
        page,
        0,
        page,
        3,
        3,
        1,
        0,
    ) + sect_kabi
    uuid_cmd = struct.pack("<II16s", nkl.LC_UUID, 24, uuid.UUID(kernel_uuid).bytes)
    symoff = page
    stroff = symoff + len(symtab)
    sym_cmd = struct.pack("<IIIIII", nkl.LC_SYMTAB, 24, symoff, len(names), stroff, len(strtab))
    cmds = seg_cmd + uuid_cmd + sym_cmd
    hdr = struct.pack("<8I", nkl.MH_MAGIC_64, nkl.CPU_TYPE_ARM64, 0, 2, 3, len(cmds), 0, 0)

    blob = bytearray(page)
    blob[: len(hdr)] = hdr
    blob[len(hdr) : len(hdr) + len(cmds)] = cmds
    struct.pack_into("<I", blob, abi_va - vmaddr, 2)
    struct.pack_into("<I", blob, pol_va - vmaddr, 1)
    blob[kabi_off : kabi_off + len(kabi_payload)] = kabi_payload
    full = bytes(blob) + bytes(symtab) + bytes(strtab)
    path.write_bytes(full.ljust(2 * page, b"\x00"))
    if mtime is not None:
        os.utime(path, (mtime, mtime))
    return path


def _make_synth_kext(
    path: Path,
    name: str,
    version: str,
    undef_syms: list[str],
    *,
    kpi_abi: int = 2,
    flags: int = nkl.NAMI_KEXT_F_PORTABLE,
) -> Path:
    """Build a minimal relocatable ARM64 `.kext` Mach-O with NAMI_KEXT_META + undef imports."""
    path.parent.mkdir(parents=True, exist_ok=True)
    meta_data = struct.pack(
        nkl.META_FMT,
        nkl.NAMI_KEXT_MAGIC,
        nkl.NAMI_KEXT_META_VERSION,
        kpi_abi,
        flags,
        0,
        name.encode("utf-8")[:47].ljust(48, b"\x00"),
        version.encode("utf-8")[:23].ljust(24, b"\x00"),
    )
    code = bytearray()
    relocs = bytearray()
    for i, _ in enumerate(undef_syms):
        r_addr = len(code)
        code += struct.pack("<I", 0x94000000)
        r_word = (i & 0x00FFFFFF) | (1 << 24) | (2 << 25) | (1 << 27) | (nkl.ARM64_RELOC_BRANCH26 << 28)
        relocs += struct.pack("<II", r_addr, r_word)
    code += struct.pack("<I", 0xD65F03C0)

    strtab = bytearray(b"\x00")
    symtab = bytearray()
    for nm in undef_syms:
        soff = len(strtab)
        strtab += nm.encode("utf-8") + b"\x00"
        symtab += struct.pack("<IBBHQ", soff, nkl.N_UNDF | nkl.N_EXT, 0, 0, 0)

    seg_cmdsize = 72 + 2 * 80
    cmds_size = seg_cmdsize + 24
    text_off = (32 + cmds_size + 15) & ~15
    meta_off = (text_off + len(code) + 15) & ~15
    reloff = (meta_off + len(meta_data) + 7) & ~7
    symoff = (reloff + len(relocs) + 7) & ~7
    stroff = symoff + len(symtab)
    total = stroff + len(strtab)

    sec_text = struct.pack(
        "<16s16sQQIIIIIIII",
        b"__text\x00".ljust(16, b"\x00"),
        b"__TEXT\x00".ljust(16, b"\x00"),
        0, len(code), text_off, 2, reloff, len(undef_syms), 0x80000400, 0, 0, 0,
    )
    sec_meta = struct.pack(
        "<16s16sQQIIIIIIII",
        b"__nami_kext_meta".ljust(16, b"\x00"),
        b"__DATA_CONST\x00".ljust(16, b"\x00"),
        len(code), len(meta_data), meta_off, 3, 0, 0, 0, 0, 0, 0,
    )
    seg_cmd = struct.pack(
        "<II16sQQQQIIII",
        nkl.LC_SEGMENT_64, seg_cmdsize, b"\x00" * 16,
        0, len(code) + len(meta_data), text_off, meta_off + len(meta_data) - text_off,
        7, 7, 2, 0,
    ) + sec_text + sec_meta
    sym_cmd = struct.pack("<IIIIII", nkl.LC_SYMTAB, 24, symoff, len(undef_syms), stroff, len(strtab))
    hdr = struct.pack("<8I", nkl.MH_MAGIC_64, nkl.CPU_TYPE_ARM64, 0, 1, 2, cmds_size, 0, 0)

    buf = bytearray(total)
    buf[:32] = hdr
    buf[32 : 32 + len(seg_cmd)] = seg_cmd
    buf[32 + len(seg_cmd) : 32 + cmds_size] = sym_cmd
    buf[text_off : text_off + len(code)] = code
    buf[meta_off : meta_off + len(meta_data)] = meta_data
    buf[reloff : reloff + len(relocs)] = relocs
    buf[symoff : symoff + len(symtab)] = symtab
    buf[stroff : stroff + len(strtab)] = strtab
    path.write_bytes(bytes(buf))
    return path


class TestXnuShSourceTxt(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="agt19-xnu-src-"))
        self.pf = self.tmp / "pf"
        self.br = self.tmp / "br"
        self.tc = self.tmp / "tc"
        self.repo = self.tmp / "repo"
        self.out = self.tmp / "out"
        self.slot = self.tmp / "slot"
        self.sdk = self.tmp / "sdk"
        self.mac_sdk = self.tmp / "mac-sdk"
        for d in (
            self.pf,
            self.br,
            self.tc / "xnu-bin",
            self.out,
            self.slot,
            self.sdk / "usr" / "local" / "libexec",
            self.sdk / "usr" / "local" / "include" / "dyld",
            self.sdk / "usr" / "local" / "lib" / "kernel",
            self.mac_sdk / "usr" / "include",
        ):
            d.mkdir(parents=True, exist_ok=True)
        (self.mac_sdk / "usr" / "include" / "TargetConditionals.h").write_text("/* stub */\n")

        # Toolchain stubs
        _make_exec(self.tc / "llvm" / "bin" / "clang")
        _make_exec(self.tc / "CommandLineTools" / "usr" / "bin" / "clang")
        _make_exec(self.tc / "CommandLineTools" / "usr" / "bin" / "ld")
        _make_exec(self.tc / "CommandLineTools" / "usr" / "libexec" / "migcom")
        _make_exec(self.tc / "XcodeDefault.xctoolchain" / "usr" / "bin" / "iig")

        # Pre-populate shared $SDK sentinels so section 2 skips Apple fetches and hardlinks cleanly
        _make_exec(self.sdk / "usr" / "local" / "libexec" / "availability.pl")
        (self.sdk / "usr" / "local" / "include" / "dyld" / "VersionMap.h").write_text("/* stub */\n")
        (self.sdk / "usr" / "local" / "include" / "_simple.h").write_text("/* stub */\n")
        (self.sdk / "usr" / "local" / "lib" / "kernel" / "libfirehose_kernel.a").write_bytes(b"!<arch>\n")
        (self.sdk / "usr" / "local" / "lib" / "kernel" / "libcc_kext.a").write_bytes(b"!<arch>\n")
        (self.sdk / ".xnu-headers").write_text("ok\n")

        # Pre-compute FLAGS_ID so section 2 keeps our pre-populated $SDK intact
        clang_sha = hashlib.sha1((self.tc / "llvm" / "bin" / "clang").read_bytes()).hexdigest()[:12]
        clt_sha = hashlib.sha1((self.tc / "CommandLineTools" / "usr" / "bin" / "clang").read_bytes()).hexdigest()[:12]
        flags_id = (
            f"{clang_sha} arm64-apple-macos26.0 "
            "-mcpu=generic -mllvm -disable-atexit-based-global-dtor-lowering "
            f"-Wno-error=incompatible-pointer-types {clt_sha} nodrv=1\n"
        )
        (self.sdk / ".lb-flags").write_text(flags_id)

        # Stub `make`, `llvm-objdump`, `llvm-nm` in $TC/xnu-bin (first on PATH in xnu.sh)
        _make_exec(
            self.tc / "xnu-bin" / "make",
            "#!/bin/sh\n"
            "dst=''\n"
            "for a in \"$@\"; do\n"
            "  case \"$a\" in DSTROOT=*) dst=\"${a#DSTROOT=}\" ;; esac\n"
            "done\n"
            "mkdir -p \"$dst/System/Library/Kernels\"\n"
            "printf 'FAKEKERNEL' > \"$dst/System/Library/Kernels/kernel.release.nami\"\n"
            "exit 0\n",
        )
        _make_exec(self.tc / "xnu-bin" / "llvm-objdump", "#!/bin/sh\nexit 0\n")
        _make_exec(
            self.tc / "xnu-bin" / "llvm-nm",
            "#!/bin/sh\necho 'fffffe0007c4c6f8 D _sweet_log_total'\nexit 0\n",
        )

        # Minimal git repo with xnu/src
        self.repo.mkdir()
        _git(self.repo, "init", "-q", "-b", "task/AGT-19")
        (self.repo / "xnu" / "src").mkdir(parents=True)
        (self.repo / "xnu" / "src" / "Makefile").write_text("all:\n\t@true\n")
        (self.repo / "xnu" / "src" / "hello.txt").write_text("base\n")
        (self.repo / "README.md").write_text("readme\n")
        _git(self.repo, "add", "-A")
        _git(self.repo, "commit", "-q", "-m", "init synthetic xnu repo")
        self.head_sha = _git(self.repo, "rev-parse", "HEAD")

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def _run_xnu(self, extra_env: dict[str, str] | None = None):
        env = {
            **os.environ,
            "HOME": str(self.tmp),
            "PF27": str(self.pf),
            "IOS27_PF": str(self.pf),
            "PF": str(self.pf),
            "P": str(self.pf),
            "BR": str(self.br),
            "TC": str(self.tc),
            "MAC_SDK": str(self.mac_sdk),
            "XNU_SLOT_DIR": str(self.slot),
            "XNU_SDK_DIR": str(self.sdk),
        }
        for k in ("XNU_TREE", "XNU_TREE_PATH", "XNU_PRIVATE_OVERLAY", "XNU_CAMERA_REF", "XNU_SLOTS", "XNU_KERNEL_CONFIG", "KERNEL_CONFIG"):
            env.pop(k, None)
        if extra_env:
            env.update(extra_env)
        return subprocess.run(
            ["bash", str(XNU_SH), str(self.repo), str(self.out)],
            env=env,
            capture_output=True,
            text=True,
            timeout=30,
        )

    def test_direct_clean_worktree_writes_source_and_build_txt(self):
        # Uncommitted edit outside xnu/src does not dirty the kernel build
        (self.repo / "README.md").write_text("readme modified outside xnu/src\n")
        r = self._run_xnu()
        out = r.stdout + r.stderr
        self.assertEqual(r.returncode, 0, out)
        self.assertIn("kernel ok:", out)

        src_txt = (self.out / "SOURCE.txt").read_text(encoding="utf-8")
        self.assertIn(f"source {self.head_sha}\n", src_txt)
        self.assertIn("ref task/AGT-19\n", src_txt)
        self.assertIn("kernel_config RELEASE\n", src_txt)

        bld_txt = (self.out / "BUILD.txt").read_text(encoding="utf-8")
        self.assertIn(f"source {self.head_sha}\n", bld_txt)
        self.assertIn("ref task/AGT-19\n", bld_txt)
        self.assertIn("target xnu\n", bld_txt)
        self.assertIn("kernel_config RELEASE\n", bld_txt)
        self.assertIn("result ok\n", bld_txt)

    def test_direct_dirty_worktree_marks_source_dirty_and_track_skips_it(self):
        (self.repo / "xnu" / "src" / "hello.txt").write_text("dirty edit\n")
        r = self._run_xnu()
        out = r.stdout + r.stderr
        self.assertEqual(r.returncode, 0, out)

        src_txt = (self.out / "SOURCE.txt").read_text(encoding="utf-8")
        self.assertIn(f"source {self.head_sha}-dirty\n", src_txt)
        bld_txt = (self.out / "BUILD.txt").read_text(encoding="utf-8")
        self.assertIn(f"source {self.head_sha}-dirty\n", bld_txt)

        # Verify track.verified_images() accepts clean `source <sha>` and skips `source <sha>-dirty`
        fake_pf = self.tmp / "track-pf"
        (fake_pf / "logs").mkdir(parents=True)
        (fake_pf / "r27-clean-1").mkdir()
        (fake_pf / "r27-dirty-1").mkdir()
        (fake_pf / "r27-clean-1" / "README.txt").write_text(
            f"build          source {self.head_sha}\n               ref task/AGT-19\n",
            encoding="utf-8",
        )
        (fake_pf / "r27-dirty-1" / "README.txt").write_text(
            f"build          source {self.head_sha}-dirty\n               ref task/AGT-19\n",
            encoding="utf-8",
        )
        (fake_pf / "logs" / "journal.jsonl").write_text(
            json.dumps({"ts": "2027-01-02T01:00:00Z", "action": "boot-seen", "detail": "r27-clean-1 verified"}) + "\n"
            + json.dumps({"ts": "2027-01-02T01:05:00Z", "action": "boot-seen", "detail": "r27-dirty-1 verified"}) + "\n",
            encoding="utf-8",
        )
        with mock.patch.object(track, "PF", str(fake_pf)):
            imgs = track.verified_images()
        self.assertEqual([(img, src) for img, src, _, _ in imgs], [("r27-clean-1", self.head_sha)])

    def test_existing_source_txt_is_preserved(self):
        (self.out / "SOURCE.txt").write_text("source custom-preserved\n", encoding="utf-8")
        r = self._run_xnu()
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual((self.out / "SOURCE.txt").read_text(encoding="utf-8"), "source custom-preserved\n")

    def test_xnu_tree_archive_mode_stays_clean_despite_dirty_worktree(self):
        (self.repo / "xnu" / "src" / "hello.txt").write_text("uncommitted working tree edit\n")
        r = self._run_xnu(extra_env={"XNU_TREE": str(self.repo), "XNU_TREE_PATH": "xnu/src"})
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        src_txt = (self.out / "SOURCE.txt").read_text(encoding="utf-8")
        self.assertIn(f"source {self.head_sha}\n", src_txt)
        self.assertNotIn("-dirty", src_txt)


class TestBuildDeviceKextsManifestKernelUuid(unittest.TestCase):
    def test_records_kernel_uuid_verified_and_config_in_manifest(self):
        with tempfile.TemporaryDirectory(prefix="agt19-bdk-uuid-") as td:
            root = Path(td)
            repo = root / "repo"
            out_dir = root / "out"
            kern_uuid = "12345678-9ABC-4DEF-8123-456789ABCDEF"
            kern = _make_synth_kernel(
                root / "work" / "xnu-nodrivers" / "dst" / "System" / "Library" / "Kernels" / "kernel.release.nami",
                kernel_uuid=kern_uuid,
                extra_syms=["_nami_rt_param_get"],
            )
            synth_kext = _make_synth_kext(
                root / "TestPortable.kext",
                "TestPortable",
                "2.0.0",
                ["_nami_rt_param_get"],
            )

            # Minimal repo with 1 registry kext + 1 device manifest
            (repo / "xnu" / "src" / "bsd" / "dev" / "nami" / "core").mkdir(parents=True)
            (repo / "xnu" / "src" / "bsd" / "dev" / "nami" / "core" / "nami_kpi.h").write_text(
                "#define NAMI_KPI_ABI_VERSION 2u\n", encoding="utf-8"
            )
            (repo / "kexts" / "periph" / "test" / "TestPortable").mkdir(parents=True)
            (repo / "kexts" / "periph" / "test" / "TestPortable" / "test.c").write_text("int x(void){return 0;}\n")
            (repo / "kexts" / "periph" / "test" / "TestPortable" / "kext.toml").write_text(
                '[kext]\nname = "TestPortable"\nversion = "2.0.0"\nkpi_abi_version = 2\n'
                'class = "portable"\nin_tree = false\nsources = ["test.c"]\n',
                encoding="utf-8",
            )
            (repo / "devices" / "testdev").mkdir(parents=True)
            (repo / "devices" / "testdev" / "kexts.toml").write_text(
                '[pack]\ndevice = "testdev"\nkpi_abi_version = 2\nkexts = ["TestPortable"]\n',
                encoding="utf-8",
            )
            (repo / "tools").mkdir(parents=True)
            (repo / "tools" / "layer-audit.allow").write_text("# empty\n", encoding="utf-8")

            mk_mod = bdk._load_mod("mk_nami_kext", TOOLS_DIR / "mk-nami-kext.py")

            def _fake_compile(sources, out_kext, **_kw):
                shutil.copyfile(synth_kext, out_kext)
                return {"objects": len(sources) + 1, "size": out_kext.stat().st_size}

            with mock.patch.object(mk_mod, "compile_kext", side_effect=_fake_compile):
                summary = bdk.build_device_kexts(
                    "testdev",
                    out_dir,
                    kernel_path=kern,
                    repo_root=repo,
                    verify_sync=False,
                )

            manifest = json.loads((out_dir / "kexts-manifest.json").read_text(encoding="utf-8"))
            self.assertEqual(summary["kernel_uuid"], kern_uuid)
            self.assertEqual(manifest["kernel_uuid"], kern_uuid)
            self.assertEqual(manifest["kernel_verified"], str(kern))
            self.assertEqual(manifest["kernel_config"], "release")


class TestLayerAuditMultiSlotMatching(unittest.TestCase):
    def setUp(self):
        self._env_backup = {k: os.environ.get(k) for k in ("XNU_KERNEL_CONFIG", "KERNEL_CONFIG")}
        os.environ.pop("XNU_KERNEL_CONFIG", None)
        os.environ.pop("KERNEL_CONFIG", None)

    def tearDown(self):
        for k, v in self._env_backup.items():
            if v is None:
                os.environ.pop(k, None)
            else:
                os.environ[k] = v

    def test_pick_nodrivers_slot_prefers_manifest_uuid_and_verified_path_over_newer_slot(self):
        with tempfile.TemporaryDirectory(prefix="agt19-la-slot-") as td:
            work = Path(td)
            u0 = "AAAAAAAA-1111-4111-8111-000000000001"
            u2 = "BBBBBBBB-2222-4222-8222-000000000002"
            k0 = _make_synth_kernel(
                work / "xnu-nodrivers" / "dst" / "System" / "Library" / "Kernels" / "kernel.release.nami",
                kernel_uuid=u0,
                mtime=1000.0,
            )
            k2 = _make_synth_kernel(
                work / "xnu-nodrivers-slot-2" / "dst" / "System" / "Library" / "Kernels" / "kernel.release.nami",
                kernel_uuid=u2,
                mtime=5000.0,
            )
            # Without hints, newer slot-2 wins
            slot_def, kern_def = la.pick_nodrivers_slot(work_dir=str(work))
            self.assertEqual(kern_def, str(k2))
            self.assertEqual(slot_def, str(work / "xnu-nodrivers-slot-2"))

            # With want_uuid=u0, older xnu-nodrivers wins
            slot_u, kern_u = la.pick_nodrivers_slot(work_dir=str(work), want_uuid=u0)
            self.assertEqual(kern_u, str(k0))
            self.assertEqual(slot_u, str(work / "xnu-nodrivers"))

            # With prefer_path=k0 (no want_uuid), older xnu-nodrivers wins
            slot_p, kern_p = la.pick_nodrivers_slot(work_dir=str(work), prefer_path=str(k0))
            self.assertEqual(kern_p, str(k0))
            self.assertEqual(slot_p, str(work / "xnu-nodrivers"))

            # If want_uuid=u2 contradicts prefer_path=k0 (slot-0 overwritten), want_uuid wins
            slot_c, kern_c = la.pick_nodrivers_slot(work_dir=str(work), want_uuid=u2, prefer_path=str(k0))
            self.assertEqual(kern_c, str(k2))
            self.assertEqual(slot_c, str(work / "xnu-nodrivers-slot-2"))

    def _run_multislot_audit(self, *, include_uuid: bool):
        with tempfile.TemporaryDirectory(prefix="agt19-la-audit-") as td:
            root = Path(td)
            work = root / "work"
            repo = root / "repo"
            kexts_dir = root / "kexts_out"
            u0 = "CCCCCCCC-3333-4333-8333-000000000001"
            u2 = "DDDDDDDD-4444-4444-8444-000000000002"

            # Synthetic checkout with one base file in core/
            core_rel = Path("bsd/dev/nami/core/nami_kpi.c")
            (repo / "xnu" / "src" / core_rel).parent.mkdir(parents=True)
            (repo / "xnu" / "src" / core_rel).write_text("int kpi_v2(void) { return 2; }\n", encoding="utf-8")

            # Slot 0 matches our checkout (older mtime = 1000)
            slot0 = work / "xnu-nodrivers"
            (slot0 / "xnu" / core_rel).parent.mkdir(parents=True)
            (slot0 / "xnu" / core_rel).write_text("int kpi_v2(void) { return 2; }\n", encoding="utf-8")
            k0 = _make_synth_kernel(
                slot0 / "dst" / "System" / "Library" / "Kernels" / "kernel.release.nami",
                kernel_uuid=u0,
                extra_syms=["_nami_rt_param_get"],
                mtime=1000.0,
            )

            # Sibling agent's slot-2 has STALE/different base source and NEWER mtime = 5000
            slot2 = work / "xnu-nodrivers-slot-2"
            (slot2 / "xnu" / core_rel).parent.mkdir(parents=True)
            (slot2 / "xnu" / core_rel).write_text("int kpi_v2(void) { return 999; /* sibling branch */ }\n", encoding="utf-8")
            _make_synth_kernel(
                slot2 / "dst" / "System" / "Library" / "Kernels" / "kernel.release.nami",
                kernel_uuid=u2,
                extra_syms=["_nami_rt_param_get"],
                mtime=5000.0,
            )

            # Compiled kext + manifest built against slot 0
            kf = _make_synth_kext(
                kexts_dir / "NamiSample.kext",
                "NamiSample",
                "2.0.0",
                ["_nami_rt_param_get"],
            )
            manifest = {
                "schema_version": 2,
                "device": "redfin",
                "kernel_verified": str(k0),
                "kernel_config": "release",
                "depends": {"NamiSample": []},
                "kext_entries": [
                    {
                        "name": "NamiSample",
                        "filename": kf.name,
                        "sha256": _sha256(kf),
                        "dirty": False,
                        "git_sha": "0" * 40,
                        "sources": [],
                    }
                ],
            }
            if include_uuid:
                manifest["kernel_uuid"] = u0
            (kexts_dir / "kexts-manifest.json").write_text(json.dumps(manifest, indent=2), encoding="utf-8")

            # Patch WORK and DEFAULT_NODRIVERS_KERNEL so audit_kexts_dir sees only our /tmp sandbox
            with mock.patch.object(la, "WORK", str(work)), mock.patch.object(
                la, "DEFAULT_NODRIVERS_KERNEL", str(k0)
            ):
                res = la.audit_kexts_dir(
                    str(kexts_dir),
                    changed_files=["xnu/src/bsd/dev/nami/core/nami_kpi.c"],
                    repo_root=str(repo),
                    exports_dir=str(REPO / "xnu" / "src" / "config"),
                )
            self.assertEqual(res["kernel_checked"], str(k0))
            self.assertIsNone(res["prelink_error"])
            self.assertEqual(res["kpi"], set())
            self.assertEqual(res["call"], set())

    def test_audit_kexts_dir_matches_manifest_kernel_uuid_over_newer_stale_sibling_slot(self):
        self._run_multislot_audit(include_uuid=True)

    def test_audit_kexts_dir_matches_manifest_kernel_verified_when_uuid_absent(self):
        self._run_multislot_audit(include_uuid=False)


if __name__ == "__main__":
    unittest.main(verbosity=2)
