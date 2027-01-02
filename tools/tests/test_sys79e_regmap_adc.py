#!/usr/bin/env python3
"""SYS-79e host unit & integration tests:
  1. C11 + C++20 dual-compile and runtime tests for `core/nami_regmap.{h,c}`
     and `core/nami_adc.{h,c}` (registration, phandle + name + default lookup,
     read/write/flags, update_bits explicit & NULL fallback with lock/unlock,
     bulk_read/bulk_write explicit & NULL fallback for 8/16/32-bit widths,
     allow_range / write_allowed / set_write_allowed, shorter-struct
     NAMI_ABI_ADOPT, and multi-instance isolation across 2 mock PMICs).
  2. Export hygiene: ALL 26 `_nami_pmic_*` symbols are in `[deprecated]` (none
     in active), all new `_nami_regmap_*` and `_nami_adc_*` symbols are active,
     `NAMI_KPI_ABI_VERSION` remains `2u`, and zero in-tree kext sources
     reference `nami_pmic_*`.
  3. Built redfin 25-kext verification (when `NAMI_TEST_KEXTS_DIR` or
     `~/redfin27-build/kexts-sys79e` exists): 0 of 25 redfin kexts import any
     `_nami_pmic_*` symbol and strict prelink against the built kernel passes.
"""
from __future__ import annotations

import hashlib
import importlib.util
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import tomllib
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
TOOLS_DIR = REPO_ROOT / "tools"
CORE_DIR = REPO_ROOT / "xnu" / "src" / "bsd" / "dev" / "nami" / "core"
CORE_EXPORTS = TOOLS_DIR / "nami-core.exports"

ALL_26_PMIC_EXPORTS = (
    "_nami_pmic_bus_lock",
    "_nami_pmic_bus_unlock",
    "_nami_pmic_default",
    "_nami_pmic_dev_bus_lock",
    "_nami_pmic_dev_bus_unlock",
    "_nami_pmic_dev_init",
    "_nami_pmic_dev_read",
    "_nami_pmic_dev_register_range",
    "_nami_pmic_dev_set_ps_hold_shutdown",
    "_nami_pmic_dev_set_reboot_reason",
    "_nami_pmic_dev_write",
    "_nami_pmic_dev_write_enabled",
    "_nami_pmic_dev_write_quiet",
    "_nami_pmic_dev_write_runtime",
    "_nami_pmic_find_by_phandle",
    "_nami_pmic_init",
    "_nami_pmic_read",
    "_nami_pmic_register",
    "_nami_pmic_register_provider",
    "_nami_pmic_register_range",
    "_nami_pmic_set_ps_hold_shutdown",
    "_nami_pmic_set_reboot_reason",
    "_nami_pmic_write",
    "_nami_pmic_write_enabled",
    "_nami_pmic_write_quiet",
    "_nami_pmic_write_runtime",
)


def _load(name: str, path: Path):
    if name in sys.modules:
        return sys.modules[name]
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


nkl = _load("nami_kext_link_sys79e", TOOLS_DIR / "nami-kext-link.py")
bdk = _load("build_device_kexts_sys79e", TOOLS_DIR / "build-device-kexts.py")
mk = _load("mk_nami_kext_sys79e", TOOLS_DIR / "mk-nami-kext.py")
layer_audit = _load("layer_audit_sys79e", TOOLS_DIR / "layer-audit.py")


def _strip_comments(src: str) -> str:
    src = re.sub(r"/\*.*?\*/", " ", src, flags=re.S)
    return re.sub(r"//[^\n]*", "", src)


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
    env = os.environ.get("NAMI_TEST_KERNEL")
    if env:
        p = Path(env).expanduser()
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


def _find_matching_kernel_and_kexts() -> tuple[Path | None, Path | None]:
    """Select a consistent `(kernel, kexts_dir)` pair isolated from concurrent sibling-agent builds."""
    kernels_by_uuid, default_kern = _discover_local_kernels()
    explicit_kernel = bool(os.environ.get("NAMI_TEST_KERNEL"))
    explicit_kuuid = next(iter(kernels_by_uuid), None) if explicit_kernel else None

    _, expected_kexts = bdk.resolve_device_kexts("redfin", repo_root=REPO_ROOT)
    expected_names = {kd["name"] for kd in expected_kexts}

    for env_key, require_manifest in (("NAMI_TEST_KEXTS_DIR", False), ("NAMI_KEXTS_DIR", True)):
        env = os.environ.get(env_key, "").strip()
        if not env:
            continue
        p = Path(env).expanduser()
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


def _find_kexts_dir(kern: Path | None = None) -> Path | None:
    _, kdir = _find_matching_kernel_and_kexts()
    return kdir


def _find_kernel() -> Path | None:
    _, default_kern = _discover_local_kernels()
    return default_kern


class TestSys79eRegmapAdc(unittest.TestCase):
    def test_pmic_exports_soft_deprecated_and_regmap_adc_active(self):
        active, deprecated = nkl.parse_core_exports_file(CORE_EXPORTS)
        self.assertEqual(len(ALL_26_PMIC_EXPORTS), 26)
        self.assertEqual(active & deprecated, set())

        # Every single _nami_pmic_* export must be in [deprecated] and NOT active
        active_pmic = sorted(s for s in active if s.startswith("_nami_pmic_"))
        self.assertEqual(active_pmic, [], f"_nami_pmic_* symbols still active: {active_pmic}")
        for sym in ALL_26_PMIC_EXPORTS:
            self.assertIn(sym, deprecated, f"{sym} missing from [deprecated]")

        # New bus-agnostic regmap + ADC exports must be active
        for sym in (
            "_nami_regmap_register",
            "_nami_regmap_register_named",
            "_nami_regmap_find_by_phandle",
            "_nami_regmap_find_by_name",
            "_nami_regmap_default",
            "_nami_regmap_name",
            "_nami_regmap_read",
            "_nami_regmap_read_flags",
            "_nami_regmap_write",
            "_nami_regmap_write_flags",
            "_nami_regmap_update_bits",
            "_nami_regmap_update_bits_flags",
            "_nami_regmap_bulk_read",
            "_nami_regmap_bulk_write",
            "_nami_regmap_lock",
            "_nami_regmap_unlock",
            "_nami_regmap_allow_range",
            "_nami_regmap_write_allowed",
            "_nami_regmap_set_write_allowed",
            "_nami_adc_register",
            "_nami_adc_find_by_phandle",
            "_nami_adc_find_by_name",
            "_nami_adc_default",
            "_nami_adc_name",
            "_nami_adc_read_mv",
            "_nami_adc_read_temp_mc",
            "_nami_adc_read_raw",
        ):
            self.assertIn(sym, active, f"{sym} missing from active exports")

        # KPI ABI version remains 2u (strictly additive)
        kpi_h = (CORE_DIR / "nami_kpi.h").read_text(encoding="utf-8")
        self.assertRegex(kpi_h, r"#\s*define\s+NAMI_KPI_ABI_VERSION\s+2u\b")

        # core/nami_iface.c tracks nami_regmap_ops and nami_adc_ops
        iface_c = (CORE_DIR / "nami_iface.c").read_text(encoding="utf-8")
        self.assertIn('"nami_regmap_ops"', iface_c)
        self.assertIn('"nami_adc_ops"', iface_c)

    def test_zero_in_tree_kext_sources_use_nami_pmic_and_manifests_updated(self):
        registry = bdk.load_kext_registry(repo_root=REPO_ROOT)
        for name, kd in sorted(registry.items()):
            for rel in kd["_repo_rel_sources"]:
                txt = _strip_comments((REPO_ROOT / rel).read_text(encoding="utf-8"))
                self.assertNotIn(
                    "nami_pmic.h",
                    txt,
                    f"{name} ({rel}) still includes legacy nami_pmic.h",
                )
                self.assertNotRegex(
                    txt,
                    r"\bnami_pmic_[a-z0-9_]*\s*\(",
                    f"{name} ({rel}) still calls deprecated nami_pmic_*()",
                )

        qcom_soc = tomllib.loads((REPO_ROOT / "kexts/soc/qcom/QcomSoC/kext.toml").read_text(encoding="utf-8"))
        self.assertIn("nami_regmap_ops", qcom_soc["kext"]["provides"])
        self.assertNotIn("nami_pmic_ops", qcom_soc["kext"]["provides"])

        pmic_qcom = tomllib.loads(
            (REPO_ROOT / "kexts/periph/pmic/NamiPMICQcom/kext.toml").read_text(encoding="utf-8")
        )
        self.assertIn("nami_adc_ops", pmic_qcom["kext"]["provides"])

    @unittest.skipUnless(
        (shutil.which("clang") or shutil.which("cc")) and (shutil.which("clang++") or shutil.which("c++")),
        "host C11 + C++20 compilers required",
    )
    def test_regmap_and_adc_c11_and_cpp20_unit(self):
        cc = shutil.which("clang") or shutil.which("cc")
        cxx = shutil.which("clang++") or shutil.which("c++")
        assert cc and cxx

        c_driver = r"""
#include <assert.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "nami_regmap.h"
#include "nami_adc.h"

struct mock_pmic {
	uint8_t  regs[256];
	uint32_t last_flags;
	int      lock_count;
	int      unlock_count;
	int      lock_depth;
	bool     wr_allowed;
	uint32_t allow_start;
	uint32_t allow_end;
	uint32_t allow_perms;
};

static int
mock_read(void *ctx, uint32_t reg, uint32_t *val_out, uint32_t flags)
{
	struct mock_pmic *p = (struct mock_pmic *)ctx;
	if (reg >= 256u) {
		return EINVAL;
	}
	p->last_flags = flags;
	*val_out = p->regs[reg];
	return 0;
}

static int
mock_write(void *ctx, uint32_t reg, uint32_t val, uint32_t flags)
{
	struct mock_pmic *p = (struct mock_pmic *)ctx;
	if (reg >= 256u) {
		return EINVAL;
	}
	p->last_flags = flags;
	p->regs[reg] = (uint8_t)val;
	return 0;
}

static int
mock_lock(void *ctx)
{
	struct mock_pmic *p = (struct mock_pmic *)ctx;
	p->lock_count++;
	p->lock_depth++;
	return 0;
}

static void
mock_unlock(void *ctx)
{
	struct mock_pmic *p = (struct mock_pmic *)ctx;
	assert(p->lock_depth > 0);
	p->unlock_count++;
	p->lock_depth--;
}

static int
mock_allow_range(void *ctx, uint32_t start_reg, uint32_t end_reg, uint32_t perms)
{
	struct mock_pmic *p = (struct mock_pmic *)ctx;
	p->allow_start = start_reg;
	p->allow_end = end_reg;
	p->allow_perms = perms;
	return 0;
}

static bool
mock_write_allowed(void *ctx)
{
	struct mock_pmic *p = (struct mock_pmic *)ctx;
	return p->wr_allowed;
}

static int
mock_set_write_allowed(void *ctx, bool allow)
{
	struct mock_pmic *p = (struct mock_pmic *)ctx;
	p->wr_allowed = allow;
	return 0;
}

struct mock_reg32 {
	uint32_t words[16];
};

static int
mock32_read(void *ctx, uint32_t reg, uint32_t *val_out, uint32_t flags)
{
	(void)flags;
	struct mock_reg32 *m = (struct mock_reg32 *)ctx;
	if ((reg & 3u) != 0u || (reg / 4u) >= 16u) {
		return EINVAL;
	}
	*val_out = m->words[reg / 4u];
	return 0;
}

static int
mock32_write(void *ctx, uint32_t reg, uint32_t val, uint32_t flags)
{
	(void)flags;
	struct mock_reg32 *m = (struct mock_reg32 *)ctx;
	if ((reg & 3u) != 0u || (reg / 4u) >= 16u) {
		return EINVAL;
	}
	m->words[reg / 4u] = val;
	return 0;
}

struct mock_adc {
	int32_t base_mv;
	int32_t base_mc;
	int32_t base_raw;
};

static int
mock_adc_mv(void *ctx, uint32_t chan, int32_t *mv_out)
{
	struct mock_adc *a = (struct mock_adc *)ctx;
	*mv_out = a->base_mv + (int32_t)chan * 10;
	return 0;
}

static int
mock_adc_temp(void *ctx, uint32_t chan, int32_t *mc_out)
{
	struct mock_adc *a = (struct mock_adc *)ctx;
	*mc_out = a->base_mc + (int32_t)chan * 100;
	return 0;
}

static int
mock_adc_raw(void *ctx, uint32_t chan, int32_t *raw_out)
{
	struct mock_adc *a = (struct mock_adc *)ctx;
	*raw_out = a->base_raw + (int32_t)chan;
	return 0;
}

int
main(void)
{
	/* === 1. core/nami_regmap === */
	nami_regmap_reset_for_test();
	assert(nami_regmap_default() == NULL);
	assert(nami_regmap_find_by_phandle(0x100u) == NULL);
	assert(nami_regmap_find_by_name("qcom-spmi-sid0") == NULL);
	assert(strcmp(nami_regmap_name(NULL), "none") == 0);

	uint32_t v = 0;
	assert(nami_regmap_read(NULL, 0x10u, &v) == ENODEV);
	assert(nami_regmap_read(NULL, 0x10u, NULL) == EINVAL);
	assert(nami_regmap_write(NULL, 0x10u, 0x55u) == ENODEV);
	assert(nami_regmap_update_bits(NULL, 0x10u, 0xffu, 0x11u) == ENODEV);
	assert(nami_regmap_lock(NULL) == ENODEV);
	assert(nami_regmap_allow_range(NULL, 0, 1, NAMI_REGMAP_PERM_READ) == ENODEV);
	assert(!nami_regmap_write_allowed(NULL));
	assert(nami_regmap_set_write_allowed(NULL, true) == ENODEV);

	/* Bad ABI version / missing read / bad width rejected */
	struct nami_regmap_ops bad_ops = {
		.abi_version = NAMI_REGMAP_OPS_ABI_VERSION + 1u,
		.struct_size = (uint32_t)sizeof(struct nami_regmap_ops),
		.name = "bad",
		.reg_bits = 16u,
		.val_bits = 8u,
		.read = mock_read,
	};
	assert(nami_regmap_register(&bad_ops, NULL, 0u) == EINVAL);
	bad_ops.abi_version = NAMI_REGMAP_OPS_ABI_VERSION;
	bad_ops.val_bits = 24u;
	assert(nami_regmap_register(&bad_ops, NULL, 0u) == EINVAL);
	bad_ops.val_bits = 8u;
	bad_ops.read = NULL;
	assert(nami_regmap_register(&bad_ops, NULL, 0u) == EINVAL);

	/* Register 2 isolated mock PMICs via shared ops + named instances */
	struct mock_pmic pmic0;
	struct mock_pmic pmic1;
	memset(&pmic0, 0, sizeof(pmic0));
	memset(&pmic1, 0, sizeof(pmic1));
	pmic0.wr_allowed = false;
	pmic1.wr_allowed = true;

	static const struct nami_regmap_ops pmic_ops = {
		NAMI_OPS_INIT(NAMI_REGMAP_OPS_ABI_VERSION, struct nami_regmap_ops),
		.name              = "mock-spmi",
		.reg_bits          = 16u,
		.val_bits          = 8u,
		.read              = mock_read,
		.write             = mock_write,
		.bulk_read         = NULL,  /* test fallback */
		.bulk_write        = NULL,  /* test fallback */
		.update_bits       = NULL,  /* test fallback + lock/unlock */
		.lock              = mock_lock,
		.unlock            = mock_unlock,
		.allow_range       = mock_allow_range,
		.write_allowed     = mock_write_allowed,
		.set_write_allowed = mock_set_write_allowed,
	};

	assert(nami_regmap_register_named(&pmic_ops, &pmic0, 0x5001u, "qcom-spmi-sid0") == 0);
	assert(nami_regmap_register_named(&pmic_ops, &pmic1, 0x5002u, "qcom-spmi-sid2") == 0);
	/* Idempotent re-registration succeeds without consuming a new slot */
	assert(nami_regmap_register_named(&pmic_ops, &pmic0, 0x5001u, "qcom-spmi-sid0") == 0);

	nami_regmap_t *rm0 = nami_regmap_find_by_phandle(0x5001u);
	nami_regmap_t *rm1 = nami_regmap_find_by_phandle(0x5002u);
	assert(rm0 != NULL && rm1 != NULL && rm0 != rm1);
	assert(nami_regmap_find_by_name("qcom-spmi-sid0") == rm0);
	assert(nami_regmap_find_by_name("qcom-spmi-sid2") == rm1);
	assert(nami_regmap_default() == rm0);
	assert(nami_regmap_find_by_phandle(0u) == rm0);
	assert(strcmp(nami_regmap_name(rm0), "qcom-spmi-sid0") == 0);
	assert(strcmp(nami_regmap_name(rm1), "qcom-spmi-sid2") == 0);

	/* Multi-instance isolation + flags */
	assert(nami_regmap_write(rm0, 0x20u, 0xa5u) == 0);
	assert(nami_regmap_write_flags(rm1, 0x20u, 0x3cu, NAMI_REGMAP_F_QUIET) == 0);
	assert(pmic1.last_flags == NAMI_REGMAP_F_QUIET);
	assert(nami_regmap_read(rm0, 0x20u, &v) == 0 && v == 0xa5u);
	assert(nami_regmap_read(rm1, 0x20u, &v) == 0 && v == 0x3cu);

	/* update_bits fallback when ops->update_bits == NULL acquires lock & passes RAW_LOCK */
	assert(pmic0.lock_count == 0 && pmic0.unlock_count == 0);
	assert(nami_regmap_update_bits(rm0, 0x20u, 0x0fu, 0x09u) == 0);
	assert(pmic0.lock_count == 1 && pmic0.unlock_count == 1 && pmic0.lock_depth == 0);
	assert((pmic0.last_flags & NAMI_REGMAP_F_RAW_LOCK) != 0u);
	assert(nami_regmap_read(rm0, 0x20u, &v) == 0 && v == 0xa9u);

	/* update_bits_flags with NAMI_REGMAP_F_RAW_LOCK skips lock/unlock */
	assert(nami_regmap_update_bits_flags(rm0, 0x20u, 0xf0u, 0x50u,
	    NAMI_REGMAP_F_RAW_LOCK | NAMI_REGMAP_F_QUIET) == 0);
	assert(pmic0.lock_count == 1 && pmic0.unlock_count == 1);
	assert(nami_regmap_read(rm0, 0x20u, &v) == 0 && v == 0x59u);

	/* Explicit lock/unlock */
	assert(nami_regmap_lock(rm1) == 0);
	assert(pmic1.lock_depth == 1);
	nami_regmap_unlock(rm1);
	assert(pmic1.lock_depth == 0 && pmic1.lock_count == 1 && pmic1.unlock_count == 1);

	/* allow_range / write_allowed / set_write_allowed */
	assert(!nami_regmap_write_allowed(rm0));
	assert(nami_regmap_write_allowed(rm1));
	assert(nami_regmap_set_write_allowed(rm0, true) == 0);
	assert(nami_regmap_write_allowed(rm0));
	assert(nami_regmap_allow_range(rm0, 0x10u, 0x1fu,
	    NAMI_REGMAP_PERM_READ | NAMI_REGMAP_PERM_WRITE) == 0);
	assert(pmic0.allow_start == 0x10u && pmic0.allow_end == 0x1fu);
	assert(pmic0.allow_perms == (NAMI_REGMAP_PERM_READ | NAMI_REGMAP_PERM_WRITE));
	assert(nami_regmap_allow_range(rm0, 0x20u, 0x10u, NAMI_REGMAP_PERM_READ) == EINVAL);

	/* bulk_write + bulk_read 8-bit fallback */
	uint8_t tx8[4] = { 0x11, 0x22, 0x33, 0x44 };
	uint8_t rx8[4] = { 0 };
	assert(nami_regmap_bulk_write(rm0, 0x40u, tx8, sizeof(tx8)) == 0);
	assert(nami_regmap_bulk_read(rm0, 0x40u, rx8, sizeof(rx8)) == 0);
	assert(memcmp(tx8, rx8, sizeof(tx8)) == 0);
	assert(pmic1.regs[0x40] == 0u);

	/* Shorter-struct NAMI_ABI_ADOPT (omitting allow_range/write_allowed/set_write_allowed) + 32-bit bulk */
	struct mock_reg32 m32;
	memset(&m32, 0, sizeof(m32));
	struct nami_regmap_ops short_rm_ops = {
		.abi_version       = NAMI_REGMAP_OPS_ABI_VERSION,
		.struct_size       = (uint32_t)offsetof(struct nami_regmap_ops, allow_range),
		.name              = "short-mmio32",
		.reg_bits          = 32u,
		.val_bits          = 32u,
		.read              = mock32_read,
		.write             = mock32_write,
		.allow_range       = mock_allow_range, /* beyond struct_size -> zeroed by adopt */
		.write_allowed     = mock_write_allowed,
		.set_write_allowed = mock_set_write_allowed,
	};
	assert(nami_regmap_register(&short_rm_ops, &m32, 0x7001u) == 0);
	nami_regmap_t *rm32 = nami_regmap_find_by_phandle(0x7001u);
	assert(rm32 != NULL && nami_regmap_find_by_name("short-mmio32") == rm32);
	/* Trailing optional ops were zeroed -> default no-op / write_allowed==true */
	assert(nami_regmap_allow_range(rm32, 0u, 16u, NAMI_REGMAP_PERM_READ) == 0);
	assert(nami_regmap_write_allowed(rm32));
	assert(nami_regmap_set_write_allowed(rm32, false) == 0);
	uint32_t tx32[2] = { 0xdeadbeefu, 0xcafebabeu };
	uint32_t rx32[2] = { 0, 0 };
	assert(nami_regmap_bulk_write(rm32, 0x04u, tx32, sizeof(tx32)) == 0);
	assert(nami_regmap_bulk_read(rm32, 0x04u, rx32, sizeof(rx32)) == 0);
	assert(rx32[0] == 0xdeadbeefu && rx32[1] == 0xcafebabeu);
	assert(nami_regmap_bulk_read(rm32, 0x04u, rx32, 3u) == EINVAL);

	/* === 2. core/nami_adc === */
	nami_adc_reset_for_test();
	assert(nami_adc_default() == NULL);
	assert(nami_adc_find_by_phandle(0x9001u) == NULL);
	assert(nami_adc_find_by_name("adc0") == NULL);
	assert(strcmp(nami_adc_name(NULL), "none") == 0);

	int32_t out32 = 0;
	assert(nami_adc_read_mv(NULL, 0u, &out32) == ENODEV);
	assert(nami_adc_read_mv(NULL, 0u, NULL) == EINVAL);
	assert(nami_adc_read_temp_mc(NULL, 0u, &out32) == ENODEV);
	assert(nami_adc_read_raw(NULL, 0u, &out32) == ENODEV);

	/* Reject ADC ops with all three callbacks NULL */
	struct nami_adc_ops empty_adc = {
		NAMI_OPS_INIT(NAMI_ADC_OPS_ABI_VERSION, struct nami_adc_ops),
		.name = "empty",
	};
	assert(nami_adc_register(&empty_adc, NULL, 0u) == EINVAL);

	struct mock_adc a0 = { .base_mv = 1800, .base_mc = 25000, .base_raw = 1000 };
	struct mock_adc a1 = { .base_mv = 3900, .base_mc = 31000, .base_raw = 2000 };

	static const struct nami_adc_ops adc0_ops = {
		NAMI_OPS_INIT(NAMI_ADC_OPS_ABI_VERSION, struct nami_adc_ops),
		.name         = "qcom-pmic-adc5",
		.read_mv      = mock_adc_mv,
		.read_temp_mc = mock_adc_temp,
		.read_raw     = mock_adc_raw,
	};
	/* Shorter ADC struct omitting read_raw */
	struct nami_adc_ops adc1_short = {
		.abi_version  = NAMI_ADC_OPS_ABI_VERSION,
		.struct_size  = (uint32_t)offsetof(struct nami_adc_ops, read_raw),
		.name         = "aux-adc",
		.read_mv      = mock_adc_mv,
		.read_temp_mc = NULL,
		.read_raw     = mock_adc_raw, /* outside struct_size -> zeroed by adopt */
	};

	assert(nami_adc_register(&adc0_ops, &a0, 0x9001u) == 0);
	assert(nami_adc_register(&adc1_short, &a1, 0x9002u) == 0);

	nami_adc_t *h0 = nami_adc_find_by_phandle(0x9001u);
	nami_adc_t *h1 = nami_adc_find_by_phandle(0x9002u);
	assert(h0 != NULL && h1 != NULL && h0 != h1);
	assert(nami_adc_default() == h0);
	assert(nami_adc_find_by_phandle(0u) == h0);
	assert(nami_adc_find_by_name("qcom-pmic-adc5") == h0);
	assert(nami_adc_find_by_name("aux-adc") == h1);
	assert(strcmp(nami_adc_name(h0), "qcom-pmic-adc5") == 0);

	assert(nami_adc_read_mv(h0, 5u, &out32) == 0 && out32 == 1850);
	assert(nami_adc_read_temp_mc(h0, 2u, &out32) == 0 && out32 == 25200);
	assert(nami_adc_read_raw(h0, 7u, &out32) == 0 && out32 == 1007);

	assert(nami_adc_read_mv(h1, 3u, &out32) == 0 && out32 == 3930);
	assert(nami_adc_read_temp_mc(h1, 3u, &out32) == ENOTSUP);
	assert(nami_adc_read_raw(h1, 3u, &out32) == ENOTSUP);

	printf("SYS79E_REGMAP_ADC_OK\n");
	return 0;
}
"""

        cpp_check = r"""
#include "nami_regmap.h"
#include "nami_adc.h"

static_assert(NAMI_REGMAP_OPS_ABI_VERSION == 1u, "regmap abi v1");
static_assert(NAMI_ADC_OPS_ABI_VERSION == 1u, "adc abi v1");

extern "C" int cpp_regmap_adc_smoke(void) {
	struct nami_regmap_ops rm = {
		NAMI_OPS_INIT(NAMI_REGMAP_OPS_ABI_VERSION, struct nami_regmap_ops),
		.name = "cpp-rm",
		.reg_bits = 16u,
		.val_bits = 8u,
		.read = nullptr,
		.write = nullptr,
		.bulk_read = nullptr,
		.bulk_write = nullptr,
		.update_bits = nullptr,
		.lock = nullptr,
		.unlock = nullptr,
		.allow_range = nullptr,
		.write_allowed = nullptr,
		.set_write_allowed = nullptr,
	};
	struct nami_adc_ops adc = {
		NAMI_OPS_INIT(NAMI_ADC_OPS_ABI_VERSION, struct nami_adc_ops),
		.name = "cpp-adc",
		.read_mv = nullptr,
		.read_temp_mc = nullptr,
		.read_raw = nullptr,
	};
	return (int)(rm.struct_size + adc.struct_size);
}
"""
        with tempfile.TemporaryDirectory(prefix="sys79e-core-") as td:
            td_p = Path(td)
            c_src = td_p / "test_sys79e.c"
            cpp_src = td_p / "test_sys79e.cpp"
            cpp_obj = td_p / "test_sys79e.o"
            exe = td_p / "test_sys79e"
            c_src.write_text(c_driver, encoding="utf-8")
            cpp_src.write_text(cpp_check, encoding="utf-8")

            r_cxx = subprocess.run(
                [cxx, "-std=c++20", "-Wall", "-Wextra", "-Werror", "-c",
                 str(cpp_src), "-I", str(CORE_DIR), "-o", str(cpp_obj)],
                capture_output=True, text=True,
            )
            self.assertEqual(r_cxx.returncode, 0, f"C++20 compile failed:\n{r_cxx.stderr}")

            r_cc = subprocess.run(
                [cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                 str(c_src), str(CORE_DIR / "nami_regmap.c"), str(CORE_DIR / "nami_adc.c"),
                 "-I", str(CORE_DIR), "-o", str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(r_cc.returncode, 0, f"C11 compile failed:\n{r_cc.stderr}")

            r_run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(r_run.returncode, 0, f"C11 test failed:\n{r_run.stdout}\n{r_run.stderr}")
            self.assertIn("SYS79E_REGMAP_ADC_OK", r_run.stdout)

    def test_built_redfin_kexts_zero_pmic_imports_and_strict_prelink(self):
        kern, kdir = _find_matching_kernel_and_kexts()
        if kdir is None:
            xnu_build = _slot_dir_for_kernel(kern)
            try:
                mk.find_toolchain()
            except FileNotFoundError:
                self.skipTest("no matching redfin kext pack and XNU cross-toolchain not installed")
            if kern is None or not (xnu_build / "build" / "xnu.obj" / "EXPORT_HDRS").is_dir():
                self.skipTest("no matching redfin kext pack and local NAMI_NO_DRIVERS=1 kernel not built")
            td = tempfile.TemporaryDirectory(prefix="sys79e-kexts-")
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

        pmic_importers: list[str] = []
        qcom_soc_undefs: set[str] = set()
        pmic_qcom_undefs: set[str] = set()
        for kp in kpaths:
            meta = nkl.read_kext_meta(kp)
            undefs = set(meta["undef_symbols"])
            hits = sorted(s for s in undefs if s.startswith("_nami_pmic_"))
            if hits:
                pmic_importers.append(f"{meta['name']}: {', '.join(hits)}")
            if meta["name"] == "QcomSoC":
                qcom_soc_undefs = undefs
            elif meta["name"] == "NamiPMICQcom":
                pmic_qcom_undefs = undefs

        self.assertEqual(
            pmic_importers,
            [],
            "Built redfin kexts still importing deprecated _nami_pmic_* symbols:\n" + "\n".join(pmic_importers),
        )
        self.assertIn("_nami_regmap_register_named", qcom_soc_undefs)
        self.assertIn("_nami_regmap_read", pmic_qcom_undefs)
        self.assertIn("_nami_adc_register", pmic_qcom_undefs)

        if kern is not None:
            _, info = nkl.prelink_kexts(kern, kpaths, base_va=0xFFFFFE0008000000, strict=True)
            self.assertEqual(info["count"], len(kpaths))


if __name__ == "__main__":
    unittest.main(verbosity=2)
