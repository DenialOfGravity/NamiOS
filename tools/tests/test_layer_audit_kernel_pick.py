#!/usr/bin/env python3
"""Unit tests for tools/layer-audit.py default base-kernel discovery (AGT-16).

  python3 -m unittest tools/tests/test_layer_audit_kernel_pick.py
"""
from __future__ import annotations

import importlib.util
import os
import struct
import sys
import tempfile
import unittest
import uuid
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
TOOL = REPO / "tools" / "layer-audit.py"
spec = importlib.util.spec_from_file_location("layer_audit_kpick", TOOL)
assert spec and spec.loader
la = importlib.util.module_from_spec(spec)
sys.modules["layer_audit_kpick"] = la
spec.loader.exec_module(la)


def _make_synth_kernel(
    path: Path,
    *,
    kernel_uuid: str | None = None,
    kabi_count: int | None = None,
    mtime: float | None = None,
) -> Path:
    """Build a minimal 64-bit ARM64 Mach-O with optional LC_UUID and __DATA_CONST,__nami_kabi."""
    path.parent.mkdir(parents=True, exist_ok=True)
    cmds = bytearray()
    ncmds = 0

    if kernel_uuid is not None:
        u = uuid.UUID(kernel_uuid)
        cmds += struct.pack("<II", 0x1B, 24) + u.bytes
        ncmds += 1

    # Reserve space for LC_SEGMENT_64(__DATA_CONST) + 1 section(__nami_kabi) when requested
    seg_cmd_size = 72 + 80
    hdr_and_cmds = 32 + len(cmds) + (seg_cmd_size if kabi_count is not None else 0)
    kabi_off = hdr_and_cmds
    kabi_payload = b""
    if kabi_count is not None:
        max_entries = max(kabi_count, 16)
        kabi_payload = struct.pack(
            "<8sIIIIQ",
            b"NAMIKABI",
            1,
            kabi_count,
            max_entries,
            0,
            0,
        )
        # LC_SEGMENT_64
        seg = struct.pack(
            "<II16sQQQQIIII",
            0x19,  # LC_SEGMENT_64
            seg_cmd_size,
            b"__DATA_CONST".ljust(16, b"\0"),
            0xFFFFFE0007000000,
            len(kabi_payload),
            kabi_off,
            len(kabi_payload),
            3,
            1,
            1,  # nsects
            0,
        )
        sect = struct.pack(
            "<16s16sQQIIIIIIII",
            b"__nami_kabi".ljust(16, b"\0"),
            b"__DATA_CONST".ljust(16, b"\0"),
            0xFFFFFE0007000000,
            len(kabi_payload),
            kabi_off,
            3,
            0,
            0,
            0,
            0,
            0,
            0,
        )
        cmds += seg + sect
        ncmds += 1

    hdr = struct.pack(
        "<8I",
        0xFEEDFACF,  # MH_MAGIC_64
        0x0100000C,  # CPU_TYPE_ARM64
        0,
        2,  # MH_EXECUTE
        ncmds,
        len(cmds),
        0,
        0,
    )
    path.write_bytes(hdr + bytes(cmds) + kabi_payload)
    if mtime is not None:
        os.utime(path, (mtime, mtime))
    return path


class TestLayerAuditKernelPick(unittest.TestCase):
    def setUp(self):
        self._env_backup = {
            k: os.environ.get(k) for k in ("XNU_KERNEL_CONFIG", "KERNEL_CONFIG")
        }
        os.environ.pop("XNU_KERNEL_CONFIG", None)
        os.environ.pop("KERNEL_CONFIG", None)

    def tearDown(self):
        for k, v in self._env_backup.items():
            if v is None:
                os.environ.pop(k, None)
            else:
                os.environ[k] = v

    def test_prefers_stamped_kabi_release_over_newer_pre_kabi_development(self):
        with tempfile.TemporaryDirectory(prefix="la-kpick-kabi-") as td:
            work = Path(td)
            rel = _make_synth_kernel(
                work / "xnu-nodrivers" / "dst" / "System" / "Library" / "Kernels" / "kernel.release.nami",
                kernel_uuid="11111111-1111-1111-1111-111111111111",
                kabi_count=4200,
                mtime=1000.0,
            )
            _make_synth_kernel(
                work / "xnu-nodrivers-slot-1" / "dst" / "System" / "Library" / "Kernels" / "kernel.development.nami",
                kernel_uuid="22222222-2222-2222-2222-222222222222",
                kabi_count=None,  # pre-__nami_kabi kernel
                mtime=5000.0,
            )
            _make_synth_kernel(
                work / "xnu-nodrivers-slot-2" / "dst" / "System" / "Library" / "Kernels" / "kernel.development.nami",
                kernel_uuid="33333333-3333-3333-3333-333333333333",
                kabi_count=0,  # unstamped __nami_kabi (count == 0)
                mtime=6000.0,
            )
            self.assertEqual(
                la._probe_kernel_meta(str(rel)),
                ("11111111-1111-1111-1111-111111111111", True),
            )
            got = la.pick_default_kernel(
                manifest=None,
                work_dir=str(work),
                default_kernel=str(rel),
            )
            self.assertEqual(got, str(rel))

    def test_prefers_release_on_equal_mtime_and_newest_across_slots(self):
        with tempfile.TemporaryDirectory(prefix="la-kpick-mtime-") as td:
            work = Path(td)
            rel0 = _make_synth_kernel(
                work / "xnu-nodrivers" / "dst" / "System" / "Library" / "Kernels" / "kernel.release.nami",
                kernel_uuid="AAAAAAAA-0000-0000-0000-000000000001",
                kabi_count=4200,
                mtime=2000.0,
            )
            _make_synth_kernel(
                work / "xnu-nodrivers-slot-1" / "dst" / "System" / "Library" / "Kernels" / "kernel.development.nami",
                kernel_uuid="AAAAAAAA-0000-0000-0000-000000000002",
                kabi_count=4200,
                mtime=2000.0,
            )
            got_tie = la.pick_default_kernel(
                manifest=None,
                work_dir=str(work),
                default_kernel=str(rel0),
            )
            self.assertEqual(got_tie, str(rel0))

            # Newer RELEASE build in slot-1 beats older RELEASE build in default xnu-nodrivers
            rel1 = _make_synth_kernel(
                work / "xnu-nodrivers-slot-1" / "dst" / "System" / "Library" / "Kernels" / "kernel.release.nami",
                kernel_uuid="AAAAAAAA-0000-0000-0000-000000000003",
                kabi_count=4241,
                mtime=3000.0,
            )
            got_newer = la.pick_default_kernel(
                manifest=None,
                work_dir=str(work),
                default_kernel=str(rel0),
            )
            self.assertEqual(got_newer, str(rel1))

    def test_matches_manifest_kernel_uuid_even_when_verified_path_missing_or_overwritten(self):
        with tempfile.TemporaryDirectory(prefix="la-kpick-uuid-") as td:
            work = Path(td)
            u_rel = "ACD2BDBD-D087-32F3-8E91-2C94B0339629"
            u_other = "BD04A1CD-3614-3F85-8963-DDADDA142838"
            rel0 = _make_synth_kernel(
                work / "xnu-nodrivers" / "dst" / "System" / "Library" / "Kernels" / "kernel.release.nami",
                kernel_uuid=u_other,
                kabi_count=4241,
                mtime=4000.0,
            )
            rel1 = _make_synth_kernel(
                work / "xnu-nodrivers-slot-1" / "dst" / "System" / "Library" / "Kernels" / "kernel.release.nami",
                kernel_uuid=u_rel,
                kabi_count=4241,
                mtime=1000.0,
            )
            # Case A: kernel_verified pointed to deleted /tmp path, but kernel_uuid matches slot-1
            got_deleted = la.pick_default_kernel(
                manifest={
                    "kernel_verified": "/tmp/deleted-sys06-kernel.release.nami",
                    "kernel_uuid": u_rel,
                },
                work_dir=str(work),
                default_kernel=str(rel0),
            )
            self.assertEqual(got_deleted, str(rel1))

            # Case B: kernel_verified pointed to xnu-nodrivers which was overwritten with u_other
            got_overwritten = la.pick_default_kernel(
                manifest={
                    "kernel_verified": str(rel0),
                    "kernel_uuid": u_rel,
                },
                work_dir=str(work),
                default_kernel=str(rel0),
            )
            self.assertEqual(got_overwritten, str(rel1))

    def test_matches_manifest_kernel_config_or_inferred_verified_config(self):
        with tempfile.TemporaryDirectory(prefix="la-kpick-cfg-") as td:
            work = Path(td)
            rel = _make_synth_kernel(
                work / "xnu-nodrivers" / "dst" / "System" / "Library" / "Kernels" / "kernel.release.nami",
                kernel_uuid="11111111-2222-3333-4444-555555555555",
                kabi_count=4241,
                mtime=1000.0,
            )
            dev = _make_synth_kernel(
                work / "xnu-nodrivers-slot-1" / "dst" / "System" / "Library" / "Kernels" / "kernel.development.nami",
                kernel_uuid="66666666-7777-8888-9999-AAAAAAAAAAAA",
                kabi_count=4292,
                mtime=5000.0,
            )
            # Explicit kernel_config="RELEASE" beats newer DEVELOPMENT
            got_rel = la.pick_default_kernel(
                manifest={"kernel_config": "RELEASE"},
                work_dir=str(work),
                default_kernel=str(rel),
            )
            self.assertEqual(got_rel, str(rel))

            # Deleted kernel_verified="/tmp/sys06-kernel.release.nami" infers RELEASE
            got_inf = la.pick_default_kernel(
                manifest={"kernel_verified": "/tmp/sys06-kernel.release.nami"},
                work_dir=str(work),
                default_kernel=str(rel),
            )
            self.assertEqual(got_inf, str(rel))

            # No manifest config + no env -> newest valid mtime wins (DEVELOPMENT)
            got_newest = la.pick_default_kernel(
                manifest=None,
                work_dir=str(work),
                default_kernel=str(rel),
            )
            self.assertEqual(got_newest, str(dev))

            # XNU_KERNEL_CONFIG=RELEASE overrides mtime when manifest has no config
            os.environ["XNU_KERNEL_CONFIG"] = "RELEASE"
            got_env = la.pick_default_kernel(
                manifest=None,
                work_dir=str(work),
                default_kernel=str(rel),
            )
            self.assertEqual(got_env, str(rel))

    def test_preserves_outside_work_default_kernel_override_guard(self):
        with tempfile.TemporaryDirectory(prefix="la-kpick-guard-") as td:
            work = Path(td) / "work"
            _make_synth_kernel(
                work / "xnu-nodrivers" / "dst" / "System" / "Library" / "Kernels" / "kernel.release.nami",
                kernel_uuid="11111111-1111-1111-1111-111111111111",
                kabi_count=4241,
            )
            # Missing default_kernel outside work_dir suppresses host auto-discovery (used by test_layer_audit.py)
            got = la.pick_default_kernel(
                manifest=None,
                work_dir=str(work),
                default_kernel=str(Path(td) / "no-kernel"),
            )
            self.assertIsNone(got)


if __name__ == "__main__":
    unittest.main()
