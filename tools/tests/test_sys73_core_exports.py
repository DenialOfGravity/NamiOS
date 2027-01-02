#!/usr/bin/env python3
"""SYS-73 host unit & integration tests:
  - tools/nami-core.exports `[deprecated]` section parsing & active surface shrinkage
    (zero _sweet_*, _redwood_*, _Sweet*/_Mini*, raw mutable globals, or vendor-leaked
    qsee/fpc symbols in the active KPI ABI v2 surface).
  - tools/nami-kext-link.py `--strict` rejects kexts importing `[deprecated]` symbols
    while default mode preserves KPI ABI v2 binary compatibility for released v2 kexts.
  - C11 host unit tests for core/nami_runtime.c, core/nami_gpu.c, and core/nami_display.c
    accessors (nami_rt_param_*, nami_rt_param64_*, nami_rt_flag_get, nami_rt_touch_state_get,
    nami_gpu_*_ops_get, nami_display_gpu_ops_get).
  - Built redfin 25-kext verification (when ~/redfin27-build/kexts-sys73 or NAMI_TEST_KEXTS_DIR
    exists): zero `[deprecated]` imports across all 25 redfin kexts under `--strict`.
"""
from __future__ import annotations

import hashlib
import importlib.util
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import uuid
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
TOOLS_DIR = REPO_ROOT / "tools"
CORE_DIR = REPO_ROOT / "xnu" / "src" / "bsd" / "dev" / "nami" / "core"
CORE_EXPORTS = TOOLS_DIR / "nami-core.exports"


def _load(name: str, path: Path):
    if name in sys.modules:
        return sys.modules[name]
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


nkl = _load("nami_kext_link_sys73", TOOLS_DIR / "nami-kext-link.py")
bdk = _load("build_device_kexts_sys73", TOOLS_DIR / "build-device-kexts.py")
mk = _load("mk_nami_kext_sys73", TOOLS_DIR / "mk-nami-kext.py")
chk_abi = _load("check_nami_abi_sys73", TOOLS_DIR / "check-nami-abi.py")
layer_audit = _load("layer_audit_sys73", TOOLS_DIR / "layer-audit.py")


def _sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def _repo_head_sha() -> str | None:
    r = subprocess.run(
        ["git", "-C", str(REPO_ROOT), "rev-parse", "--verify", "HEAD"],
        capture_output=True,
        text=True,
    )
    if r.returncode != 0:
        return None
    sha = r.stdout.strip().lower()
    return sha if len(sha) == 40 else None


def _slot_dir_for_kernel(kern: Path | None) -> Path:
    if kern is not None:
        # <slot>/dst/System/Library/Kernels/kernel.*.nami -> <slot>
        try:
            cand = kern.resolve().parents[4]
            if (cand / "build" / "xnu.obj" / "EXPORT_HDRS").is_dir():
                return cand
        except IndexError:
            pass
    return Path(
        os.environ.get("NAMI_XNU_BUILD_DIR")
        or (Path.home() / "redfin27-build" / "work" / "xnu-nodrivers")
    ).expanduser()


def _discover_local_kernels() -> tuple[dict[str, Path], Path | None]:
    """Discover local base kernels across all xnu-nodrivers* slots, keyed by uppercase LC_UUID."""
    kern_env = os.environ.get("NAMI_TEST_KERNEL")
    if kern_env:
        p = Path(kern_env).expanduser()
        if p.is_file():
            try:
                u = nkl.extract_kernel_uuid(p)
            except (OSError, nkl.KextLinkError):
                u = None
            return ({u: p} if u else {}, p)
        return {}, None

    work = Path(os.environ.get("REDFIN27_WORK") or (Path.home() / "redfin27-build" / "work")).expanduser()
    slots: list[Path] = []
    if os.environ.get("NAMI_XNU_BUILD_DIR"):
        slots.append(Path(os.environ["NAMI_XNU_BUILD_DIR"]).expanduser())
    slots.append(work / "xnu-nodrivers")
    if work.is_dir():
        slots.extend(sorted(p for p in work.glob("xnu-nodrivers-slot-*") if p.is_dir()))

    cfg_rank = {"kernel.release.nami": 2, "kernel.development.nami": 1, "kernel.debug.nami": 0}
    seen: set[Path] = set()
    cands: list[tuple[int, float, int, Path, str | None]] = []
    for slot in slots:
        if not slot.is_dir():
            continue
        kdir = slot / "dst" / "System" / "Library" / "Kernels"
        if not kdir.is_dir():
            continue
        for kname, cr in cfg_rank.items():
            cand = kdir / kname
            try:
                rp = cand.resolve()
                if rp in seen or not cand.is_file():
                    continue
                seen.add(rp)
                mt = cand.stat().st_mtime
                kuuid, has_kabi = layer_audit._probe_kernel_meta(str(cand))
            except OSError:
                continue
            cands.append((1 if has_kabi else 0, mt, cr, cand, kuuid))

    cands.sort(key=lambda item: (item[0], item[1], item[2]), reverse=True)
    by_uuid: dict[str, Path] = {}
    for _, _, _, cand, kuuid in cands:
        if kuuid and kuuid not in by_uuid:
            by_uuid[kuuid] = cand
    default_kern = cands[0][3] if cands else None
    return by_uuid, default_kern


def _verify_manifest_pack(kdir: Path, data: dict, expected_names: set[str], *, require_clean: bool) -> bool:
    """Return True iff `kdir` is a complete, uncorrupted redfin pack matching `data`."""
    if not isinstance(data, dict) or data.get("device") != "redfin":
        return False
    entries = data.get("kext_entries")
    if not isinstance(entries, list) or not entries:
        return False
    if require_clean and any(e.get("dirty") for e in entries if isinstance(e, dict)):
        return False
    if {e.get("name") for e in entries if isinstance(e, dict)} != expected_names:
        return False
    for ent in entries:
        if not isinstance(ent, dict):
            return False
        fname = ent.get("filename") or f"{ent.get('name')}.kext"
        kf = kdir / fname
        try:
            if not kf.is_file():
                return False
            want_sha = ent.get("sha256")
            if isinstance(want_sha, str) and len(want_sha) == 64:
                if _sha256_file(kf) != want_sha:
                    return False
        except OSError:
            return False
    return True


def _find_local_kernel() -> Path | None:
    _, default_kern = _discover_local_kernels()
    return default_kern


def _find_matching_kernel_and_kexts() -> tuple[Path | None, Path | None]:
    """Select a consistent `(kernel, kexts_dir)` pair isolated from concurrent sibling-agent builds."""
    kernels_by_uuid, default_kern = _discover_local_kernels()
    explicit_kernel = bool(os.environ.get("NAMI_TEST_KERNEL"))
    explicit_kuuid = next(iter(kernels_by_uuid), None) if explicit_kernel else None

    _, expected_kexts = bdk.resolve_device_kexts("redfin", repo_root=REPO_ROOT)
    expected_names = {kd["name"] for kd in expected_kexts}

    for env_key, require_manifest in (("NAMI_TEST_KEXTS_DIR", False), ("NAMI_KEXTS_DIR", True)):
        kdir_env = os.environ.get(env_key, "").strip()
        if not kdir_env:
            continue
        p = Path(kdir_env).expanduser()
        if not p.is_dir():
            if env_key == "NAMI_TEST_KEXTS_DIR":
                return default_kern, None
            continue
        mf = p / "kexts-manifest.json"
        data = None
        if mf.is_file():
            try:
                data = json.loads(mf.read_text(encoding="utf-8"))
            except (OSError, ValueError):
                data = None
        if require_manifest and (data is None or not _verify_manifest_pack(p, data, expected_names, require_clean=False)):
            continue
        kuuid = (data.get("kernel_uuid") or "").upper() if isinstance(data, dict) else ""
        if explicit_kuuid and kuuid and kuuid != explicit_kuuid:
            return default_kern, p
        return (kernels_by_uuid.get(kuuid) or default_kern), p

    pf = Path(os.environ.get("PF27") or (Path.home() / "ios27-redfin-data")).expanduser()
    roots = [pf / "builds" / "kexts", Path.home() / "redfin27-build"]
    manifests: list[tuple[float, Path]] = []
    for root in roots:
        if not root.is_dir():
            continue
        for mf in root.glob("*/kexts-manifest.json"):
            try:
                manifests.append((mf.stat().st_mtime, mf))
            except OSError:
                continue
    manifests.sort(key=lambda item: item[0], reverse=True)

    head_sha = _repo_head_sha()
    best: tuple[tuple[int, int, float], Path | None, Path] | None = None
    for mt, mf in manifests:
        try:
            data = json.loads(mf.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            continue
        kdir = mf.parent
        if not _verify_manifest_pack(kdir, data, expected_names, require_clean=True):
            continue
        kuuid = (data.get("kernel_uuid") or "").upper() if isinstance(data.get("kernel_uuid"), str) else ""
        if explicit_kuuid and kuuid != explicit_kuuid:
            continue
        matched_kern = kernels_by_uuid.get(kuuid) if kuuid else None
        if kernels_by_uuid and matched_kern is None:
            continue
        sha_match = 1 if (head_sha and data.get("git_sha") == head_sha) else 0
        kern_match = 1 if matched_kern is not None else 0
        rank = (sha_match, kern_match, mt)
        if best is None or rank > best[0]:
            best = (rank, matched_kern or default_kern, kdir)

    if best is not None:
        return best[1], best[2]
    return default_kern, None


def _find_clean_redfin_kexts_dir(kern: Path | None) -> Path | None:
    """Return NAMI_TEST_KEXTS_DIR/NAMI_KEXTS_DIR, or the newest clean redfin kext pack matching `kern`'s UUID."""
    _, kdir = _find_matching_kernel_and_kexts()
    return kdir


def _build_synthetic_kernel(path: Path, extra_syms: list[str], *, kpi_abi: int = 2) -> Path:
    """Build a minimal 64-bit ARM64 Mach-O kernel with LC_UUID + LC_SYMTAB."""
    page = 0x4000
    vmaddr = 0xFFFFFE0007004000
    abi_va = vmaddr + 0x100
    pol_va = vmaddr + 0x104
    base_va = vmaddr + 0x200

    names = [
        "_nami_kext_kernel_kpi_abi_version",
        "_nami_kext_kernel_build_policy",
        *extra_syms,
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

    seg_cmd = struct.pack(
        "<II16sQQQQIIII",
        nkl.LC_SEGMENT_64, 72, b"__DATA\x00".ljust(16, b"\x00"),
        vmaddr, page, 0, page, 3, 3, 0, 0,
    )
    uuid_bytes = uuid.UUID("11112222-3333-4444-5555-666677778888").bytes
    uuid_cmd = struct.pack("<II16s", nkl.LC_UUID, 24, uuid_bytes)
    symoff = page
    stroff = symoff + len(symtab)
    sym_cmd = struct.pack("<IIIIII", nkl.LC_SYMTAB, 24, symoff, len(names), stroff, len(strtab))
    cmds = seg_cmd + uuid_cmd + sym_cmd
    hdr = struct.pack("<8I", nkl.MH_MAGIC_64, nkl.CPU_TYPE_ARM64, 0, 2, 3, len(cmds), 0, 0)

    blob = bytearray(page)
    blob[: len(hdr)] = hdr
    blob[len(hdr) : len(hdr) + len(cmds)] = cmds
    struct.pack_into("<I", blob, abi_va - vmaddr, kpi_abi)
    struct.pack_into("<I", blob, pol_va - vmaddr, 1)  # post-SYS-61 build policy
    full = bytes(blob) + bytes(symtab) + bytes(strtab)
    path.write_bytes(full.ljust(2 * page, b"\x00"))
    return path


def _build_synthetic_kext(
    path: Path,
    name: str,
    version: str,
    undef_syms: list[str],
    *,
    kpi_abi: int = 2,
    flags: int = nkl.NAMI_KEXT_F_PORTABLE,
) -> Path:
    """Build a minimal relocatable ARM64 `.kext` Mach-O with NAMI_KEXT_META + undef imports."""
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
    # 1 NOP/BL + RET in __TEXT,__text; reloc referencing each undef symbol
    code = bytearray()
    relocs = bytearray()
    for i, _ in enumerate(undef_syms):
        r_addr = len(code)
        code += struct.pack("<I", 0x94000000)  # bl 0
        # r_sym = i, pcrel = 1, len = 2, ext = 1, type = BRANCH26 (2)
        r_word = (i & 0x00FFFFFF) | (1 << 24) | (2 << 25) | (1 << 27) | (nkl.ARM64_RELOC_BRANCH26 << 28)
        relocs += struct.pack("<II", r_addr, r_word)
    code += struct.pack("<I", 0xD65F03C0)  # ret

    strtab = bytearray(b"\x00")
    symtab = bytearray()
    for nm in undef_syms:
        soff = len(strtab)
        strtab += nm.encode("utf-8") + b"\x00"
        symtab += struct.pack("<IBBHQ", soff, nkl.N_UNDF | nkl.N_EXT, 0, 0, 0)

    # Layout: mach_header (32) + LC_SEGMENT_64 (72 + 2*80 = 232) + LC_SYMTAB (24) = 288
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


class TestSys73CoreExports(unittest.TestCase):
    def test_core_exports_classification_and_shrinkage(self):
        active, deprecated = nkl.parse_core_exports_file(CORE_EXPORTS)
        self.assertGreater(len(active), 400)
        # SYS-80/SYS-82/SYS-83 added thin portable nami_kpi_* wrappers to achieve 100% portable driver kexts (643 active)
        self.assertLess(len(active), 655)
        self.assertGreaterEqual(len(deprecated), 150)
        self.assertEqual(active & deprecated, set(), "active and [deprecated] must be disjoint")

        # Zero legacy _sweet_*, _redwood_*, _Sweet*/_Mini*, raw mutable globals, or vendor-leaked core symbols in active
        bad_active = sorted(
            s for s in active
            if s.startswith(("_sweet_", "_redwood_", "_Sweet", "_Mini"))
            or s.endswith("_ops_ptr")
            or s in {
                "_nami_pmu_active",
                "_nami_gpu_hw_flags",
                "_nami_qsee_fs_register",
                "_nami_fpc_irq_count",
                "_nami_fpc_irq_register",
                "_nami_fpc_level",
                "_nami_fpc_wait_edge",
                "_nami_fpcd_register",
                "_nami_touchid_register_fpc_kset",
                "_nami_board_soc_pa",
                "_nami_board_soc_irq",
                "_nami_board_soc_stream",
                "_sysctl__nami_board_children",
                "_sysctl__nami_children",
                "_sysctl__nami_debug_children",
                "_sysctl__nami_sec_children",
            }
        )
        self.assertEqual(bad_active, [], f"Legacy/raw/vendor symbols still in active exports: {bad_active}")

        # Key retired symbols MUST be present in [deprecated] for KPI ABI v2 binary compat
        for must_dep in (
            "_sweet_ubwc_disp",
            "_sweet_ui90_on",
            "_sweet_bl_nits",
            "_sweet_bl_fix",
            "_sweet_display_off",
            "_sweet_display_fit_x",
            "_sweet_flag_venus_on",
            "_sweet_pm_idle_flags",
            "_sweet_wake_opt",
            "_nami_qsee_fs_register",
            "_nami_fpc_irq_register",
            "_nami_fpcd_register",
            "_redwood_net_attach",
            "_redwood_audio_set_sink",
            "_SweetABPPublish",
            "_MiniIONetworkStackStart",
            "_nami_pmu_active",
            "_nami_display_gpu_ops_ptr",
        ):
            self.assertIn(must_dep, deprecated, f"{must_dep} missing from [deprecated]")

        # Key new consolidated accessors MUST be in active
        for must_act in (
            "_nami_rt_param_get",
            "_nami_rt_param_set",
            "_nami_rt_flag_get",
            "_nami_rt_touch_state_get",
            "_nami_stall_ctl",
            "_nami_mmio_trace",
            "_nami_tee_fs_register",
            "_nami_bio_daemon_register",
            "_nami_bio_irq_register",
            "_nami_bio_irq_ctl",
            "_nami_pmu_set_active",
            "_nami_display_gpu_ops_get",
            "_nami_gpu_scanout_ops_get",
            "_nami_wlan_net_ctl",
            "_nami_audio_set_sink",
        ):
            self.assertIn(must_act, active, f"{must_act} missing from active")

        # SDK export dump omits [deprecated] by default and includes them when requested
        sdk_default = set(nkl.dump_kpi_export_list(portable=True))
        sdk_compat = set(nkl.dump_kpi_export_list(portable=True, include_deprecated=True))
        self.assertIn("_nami_rt_param_get", sdk_default)
        self.assertNotIn("_sweet_ubwc_disp", sdk_default)
        self.assertIn("_sweet_ubwc_disp", sdk_compat)

    def test_deprecated_section_parsing_synthetic(self):
        with tempfile.TemporaryDirectory(prefix="sys73-exp-") as td:
            exp_file = Path(td) / "kpi-exports.txt"
            dummy_syms = [f"_dummy_sym_{i}" for i in range(110)]
            exp_file.write_text(
                "# Synthetic export table\n"
                + "\n".join(dummy_syms)
                + "\n_nami_active_fn\n"
                + "\n[deprecated]\n"
                + "_sweet_legacy_global\n"
                + "_nami_legacy_hook # trailing comment\n"
                + "\n[active]\n"
                + "_nami_reactivated_fn\n",
                encoding="utf-8",
            )
            act, dep = nkl.parse_core_exports_file(exp_file)
            self.assertIn("_nami_active_fn", act)
            self.assertIn("_nami_reactivated_fn", act)
            self.assertEqual(dep, {"_sweet_legacy_global", "_nami_legacy_hook"})

            allow_compat = nkl.load_kpi_allowlist(exports_dir=exp_file, strict=False)
            allow_strict = nkl.load_kpi_allowlist(exports_dir=exp_file, strict=True)
            self.assertTrue(allow_compat("_nami_active_fn"))
            self.assertTrue(allow_compat("_sweet_legacy_global"))
            self.assertTrue(allow_compat("_nami_legacy_hook"))
            self.assertTrue(allow_strict("_nami_active_fn"))
            self.assertTrue(allow_strict("_nami_reactivated_fn"))
            self.assertFalse(allow_strict("_sweet_legacy_global"))
            self.assertFalse(allow_strict("_nami_legacy_hook"))

    def test_strict_rejects_and_default_accepts_deprecated_kext(self):
        with tempfile.TemporaryDirectory(prefix="sys73-link-") as td:
            td_p = Path(td)
            kern = _build_synthetic_kernel(
                td_p / "kernel",
                ["_sweet_ubwc_disp", "_nami_qsee_fs_register", "_nami_rt_param_get"],
            )
            dep_kext = _build_synthetic_kext(
                td_p / "LegacyV2.kext",
                "LegacyV2",
                "2.0.0",
                ["_sweet_ubwc_disp", "_nami_qsee_fs_register"],
            )
            clean_kext = _build_synthetic_kext(
                td_p / "CleanV2.kext",
                "CleanV2",
                "2.0.0",
                ["_nami_rt_param_get"],
            )

            # 1. Default mode accepts legacy KPI v2 kext (binary compat preserved!)
            blob, info = nkl.prelink_kexts(kern, [dep_kext], base_va=0xFFFFFE0008000000, strict=False)
            self.assertEqual(info["count"], 1)
            self.assertGreater(len(blob), 0)

            # 2. --strict mode refuses legacy KPI v2 kext importing [deprecated] symbols
            with self.assertRaises(nkl.KextLinkError) as cm:
                nkl.prelink_kexts(kern, [dep_kext], base_va=0xFFFFFE0008000000, strict=True)
            msg = str(cm.exception)
            self.assertIn("[deprecated]", msg)
            self.assertIn("_sweet_ubwc_disp", msg)
            self.assertIn("_nami_qsee_fs_register", msg)

            # 3. Clean kext passes BOTH default and --strict
            _, info_clean = nkl.prelink_kexts(kern, [clean_kext], base_va=0xFFFFFE0008000000, strict=True)
            self.assertEqual(info_clean["count"], 1)

            # 4. CLI check without --strict passes; with --strict fails
            r_ok = subprocess.run(
                [sys.executable, str(TOOLS_DIR / "nami-kext-link.py"), "check", "--kernel", str(kern), str(dep_kext)],
                capture_output=True, text=True,
            )
            self.assertEqual(r_ok.returncode, 0, r_ok.stderr)
            r_strict = subprocess.run(
                [sys.executable, str(TOOLS_DIR / "nami-kext-link.py"), "check", "--strict", "--kernel", str(kern), str(dep_kext)],
                capture_output=True, text=True,
            )
            self.assertNotEqual(r_strict.returncode, 0)
            self.assertIn("[deprecated]", r_strict.stderr)

    def test_core_runtime_accessors_c_unit(self):
        cc = shutil.which("clang") or shutil.which("gcc")
        if not cc:
            self.skipTest("no host C compiler")

        c_src = r"""
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "nami_runtime.h"
#include "nami_gpu.h"
#include "nami_display.h"

static bool dummy_fence_done(uint32_t f) { return f == 42u; }
static bool dummy_scanout_ready(void) { return true; }
static bool dummy_direct_scanout(void) { return true; }

int main(void) {
    nami_runtime_reset_for_test();
    nami_gpu_reset_for_test();
    nami_display_reset_for_test();

    /* Default runtime params */
    assert(nami_rt_param_get(NAMI_RT_PM_IDLE_FLAGS) == 0xffu);
    assert(nami_rt_param_get(NAMI_RT_BL_NITS) == 1u);
    assert(nami_rt_param_get(NAMI_RT_BL_FIX) == 59u);
    assert(nami_rt_param_get(NAMI_RT_UBWC_DISP) == 0u);
    assert(nami_rt_param_get(NAMI_RT_DISPLAY_OFF) == 0u);
    assert(nami_rt_param_get(NAMI_RT_WAKE_OPT) == 0x7bu);
    assert(nami_rt_param_get(NAMI_RT_VSYNC_IDLE_MS) == 100u);
    assert(nami_rt_param_get(NAMI_RT_DEFER_PBIND) == 1u);
    assert(nami_rt_param_get(NAMI_RT_UI_APP_PULL_US) == 2000u);

    /* Read/write roundtrip for all 26 32-bit params */
    for (uint32_t k = NAMI_RT_DISPLAY_OFF; k <= NAMI_RT_EDGE_P_PIN; k++) {
        assert(nami_rt_param_set(k, 0x1000u + k) == 0);
        assert(nami_rt_param_get(k) == 0x1000u + k);
    }
    /* Invalid keys */
    assert(nami_rt_param_get(0u) == 0u);
    assert(nami_rt_param_get(999u) == 0u);
    assert(nami_rt_param_set(0u, 1u) == EINVAL);
    assert(nami_rt_param_set(999u, 1u) == EINVAL);

    /* Atomic counter add */
    assert(nami_rt_param_set(NAMI_RT_VSYNC_IDLE_PAUSES, 10u) == 0);
    assert(nami_rt_param_add(NAMI_RT_VSYNC_IDLE_PAUSES, 3) == 13u);
    assert(nami_rt_param_get(NAMI_RT_VSYNC_IDLE_PAUSES) == 13u);

    /* 64-bit param roundtrip */
    assert(nami_rt_param64_set(NAMI_RT64_PACE_TICK_ABS, 0x123456789abcdef0ULL) == 0);
    assert(nami_rt_param64_get(NAMI_RT64_PACE_TICK_ABS) == 0x123456789abcdef0ULL);
    assert(nami_rt_param64_set(99u, 1ULL) == EINVAL);
    assert(nami_rt_param64_get(99u) == 0ULL);

    /* Feature flags */
    assert(nami_rt_flag_get(NAMI_RT_FLAG_VENUS_ON, 0) == 1);
    assert(nami_rt_flag_get(NAMI_RT_FLAG_VENUS_HWRC, 0) == 1);
    assert(nami_rt_flag_get(NAMI_RT_FLAG_VENUS_RPMH_SOFT, 0) == 1);
    assert(nami_rt_flag_get(NAMI_RT_FLAG_VENUS_HEVC, 0) == 1);
    assert(nami_rt_flag_get(NAMI_RT_FLAG_UI90_BIT, 16) == 1);
    assert(nami_rt_flag_get(NAMI_RT_FLAG_UI90_BIT, 32) == 0);
    assert(nami_rt_flag_get(999u, 0) == 0);

    /* Touch state NULL safety and zeroed default */
    nami_rt_touch_state_get(NULL);
    struct nami_rt_touch_state ts;
    memset(&ts, 0xaa, sizeof(ts));
    nami_rt_touch_state_get(&ts);
    assert(ts.touch_abs[0] == 0 && ts.touch_abs[1] == 0 && ts.swipe_abs == 0 && ts.touch_down == 0);

    /* Core ops_get functions replace raw _ops_ptr data globals */
    assert(nami_gpu_surface_ops_get() == NULL);
    assert(nami_gpu_scanout_ops_get() == NULL);
    assert(nami_gpu_accel_ops_get() == NULL);
    assert(nami_display_gpu_ops_get() == NULL);
    assert(!nami_gpu_is_coherent_dma());

    static const struct nami_gpu_surface_ops s_ops = {
        NAMI_OPS_INIT(NAMI_GPU_SURFACE_OPS_ABI_VERSION, struct nami_gpu_surface_ops),
        .fence_done = dummy_fence_done,
    };
    static const struct nami_gpu_scanout_ops sc_ops = {
        NAMI_OPS_INIT(NAMI_GPU_SCANOUT_OPS_ABI_VERSION, struct nami_gpu_scanout_ops),
        .ready = dummy_scanout_ready,
    };
    static const struct nami_display_gpu_ops dg_ops = {
        NAMI_OPS_INIT(NAMI_DISPLAY_GPU_OPS_ABI_VERSION, struct nami_display_gpu_ops),
        .direct_scanout = dummy_direct_scanout,
    };
    assert(nami_gpu_surface_register(&s_ops) == 0);
    assert(nami_gpu_scanout_register(&sc_ops) == 0);
    assert(nami_display_gpu_register(&dg_ops) == 0);
    assert(nami_gpu_surface_ops_get() != NULL);
    assert(nami_gpu_fence_done(42u));
    assert(!nami_gpu_fence_done(7u));
    assert(nami_gpu_scanout() != NULL && nami_gpu_scanout()->ready());
    assert(nami_display_gpu() != NULL && nami_display_gpu()->direct_scanout());

    struct nami_gpu_caps caps;
    memset(&caps, 0, sizeof(caps));
    NAMI_ABI_SET(&caps, NAMI_GPU_CAPS_ABI_VERSION);
    caps.valid = 1;
    caps.hw_feature_flags = NAMI_GPU_CAP_COHERENT_DMA;
    assert(nami_gpu_caps_register(&caps) == 0);
    assert(nami_gpu_is_coherent_dma());

    printf("SYS-73 C runtime accessors PASS\n");
    return 0;
}
"""
        with tempfile.TemporaryDirectory(prefix="sys73-c-") as td:
            td_p = Path(td)
            main_c = td_p / "test_rt.c"
            exe = td_p / "test_rt"
            main_c.write_text(c_src, encoding="utf-8")
            cmd = [
                cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                f"-I{CORE_DIR}",
                str(main_c),
                str(CORE_DIR / "nami_runtime.c"),
                str(CORE_DIR / "nami_gpu.c"),
                str(CORE_DIR / "nami_display.c"),
                "-o", str(exe),
            ]
            r = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, f"compile failed:\n{r.stderr}")
            run_r = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run_r.returncode, 0, f"run failed:\n{run_r.stderr}")
            self.assertIn("SYS-73 C runtime accessors PASS", run_r.stdout)

    def test_redfin_built_kexts_zero_deprecated(self):
        kern, kdir = _find_matching_kernel_and_kexts()
        td: tempfile.TemporaryDirectory[str] | None = None
        if kdir is None:
            xnu_build = _slot_dir_for_kernel(kern)
            try:
                mk.find_toolchain()
            except FileNotFoundError:
                self.skipTest("no matching redfin kext pack and XNU cross-toolchain not installed")
            if kern is None or not (xnu_build / "build" / "xnu.obj" / "EXPORT_HDRS").is_dir():
                self.skipTest("no matching redfin kext pack and local NAMI_NO_DRIVERS=1 kernel not built")
            td = tempfile.TemporaryDirectory(prefix="sys73-kexts-")
            self.addCleanup(td.cleanup)
            kdir = Path(td.name)
            bdk.build_device_kexts(
                "redfin",
                kdir,
                kernel_path=kern,
                xnu_build_dir=xnu_build,
                repo_root=REPO_ROOT,
                verify_sync=True,
            )

        kpaths = nkl.collect_kext_paths(kext_dirs=[str(kdir)])
        self.assertGreaterEqual(len(kpaths), 25)
        _, dep_syms = nkl.parse_core_exports_file(CORE_EXPORTS)
        bad: list[str] = []
        for kp in kpaths:
            meta = nkl.read_kext_meta(kp)
            hits = sorted(s for s in meta["undef_symbols"] if s in dep_syms)
            if hits:
                bad.append(f"{meta['name']}: {', '.join(hits)}")
        self.assertEqual(bad, [], f"Redfin kexts still importing [deprecated] symbols:\n" + "\n".join(bad))

        if kern is not None:
            _, info = nkl.prelink_kexts(kern, kpaths, base_va=0xFFFFFE0008000000, strict=True)
            self.assertEqual(info["count"], len(kpaths))

            # Binary-compat check: verify an older pre-SYS-73 portable/v2 kext (if present)
            # still links cleanly in default mode against the new kernel (and fails under --strict)
            old_dir = Path.home() / "redfin27-build" / "kexts-sys76"
            old_fpc = old_dir / "NamiFPC.kext"
            if old_fpc.is_file():
                _, compat_info = nkl.prelink_kexts(kern, [old_fpc], base_va=0xFFFFFE0008000000, strict=False)
                self.assertEqual(compat_info["count"], 1)
                with self.assertRaises(nkl.KextLinkError) as cm:
                    nkl.prelink_kexts(kern, [old_fpc], base_va=0xFFFFFE0008000000, strict=True)
                self.assertIn("[deprecated]", str(cm.exception))


if __name__ == "__main__":
    unittest.main()
