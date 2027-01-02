#!/usr/bin/env python3
"""Host unit tests for SYS-67:
  1. tools/mkadt.py & installer/catalog.py: [device].metal_bundle / metal_class -> /chosen/nami-board.
  2. core/nami_gpu.{h,c} & nami_a6xx_profile.h: strictly additive KPI v2 tail fields/ops
     (NAMI_ABI_ADOPT shorter-struct compatibility, get_device_info, NAMI_GPU_CAP_COHERENT_DMA,
     and SM7250/SM7150/SM8150 hbb=14/14/15 profiles).
  3. nami_mdss_profile.h: generalized DS0/DS1 eligibility (barbet 1080x2400, flame 1080x2280)
     and probed warm-handoff pipe discovery (1-pipe VIG0, 2-pipe VIG0+VIG1, DMA0).
  4. Generic iokit/Kernel/arm/nami/NamiAccelerator.cpp placement and GPU-55 preservation.
"""
from __future__ import annotations

import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "tools"))
sys.path.insert(0, str(REPO))
import mkadt  # noqa: E402
from installer import catalog  # noqa: E402

CORE_DIR = REPO / "xnu/src/bsd/dev/nami/core"
QCOM_DIR = REPO / "xnu/src/bsd/dev/nami/qcom"
IOKIT_NAMI_DIR = REPO / "xnu/src/iokit/Kernel/arm/nami"


def _cc() -> str:
    cc = shutil.which("clang") or shutil.which("cc") or shutil.which("gcc")
    assert cc is not None, "host C compiler required"
    return cc


class TestSys67MetalBundleAdt(unittest.TestCase):
    def test_all_in_tree_device_packs_emit_metal_plugin_defaults(self) -> None:
        expected_bundle = {
            "barbet": b"NamiMetal\0",
            "bramble": b"NamiMetal\0",
            "cheetah": b"NamiMetalMali\0",
            "flame": b"NamiMetal\0",
            "redfin": b"NamiMetal\0",
            "sunfish": b"NamiMetal\0",
        }
        for codename, want_bundle in expected_bundle.items():
            dev = mkadt.load_device_toml(REPO, codename)
            root = mkadt.build(highmem=True, device=codename)
            mkadt.apply_nami_board(root, repo_dir=REPO, codename=codename)
            chosen = next(c for c in root.children if c.name == "chosen")
            board = next(c for c in chosen.children if c.name == "nami-board")
            self.assertEqual(board.prop("metal-bundle"), want_bundle, codename)
            self.assertEqual(board.prop("metal-class"), b"NamiMetalDevice\0", codename)
            req = mkadt.load_required_board_keys(REPO)
            mkadt.validate_nami_board_node(
                root,
                req,
                fdt_only=bool((dev.get("soc") or {}).get("fdt_first", False)),
                board_only_addrs=(dev.get("soc") or {}).get("board_only_addrs"),
                device_data=dev,
            )

    def test_custom_metal_bundle_and_class_for_non_qcom_device(self) -> None:
        nonq = {
            "device": {
                "codename": "cheetah-mali",
                "model": "Google Pixel 7 Pro",
                "soc": "gs201",
                "gpu": "Mali-G710 MC10",
                "metal_bundle": "NamiMetalMali.bundle",
                "metal_class": "NamiMetalMaliDevice",
                "cpus": 8,
            },
            "boot": {"defaults": {}},
            "soc": {"addrs": {}, "irqs": {}, "streams": {}},
        }
        root = mkadt.build(highmem=True, device_data=nonq)
        mkadt.apply_nami_board(root, device_data=nonq)
        chosen = next(c for c in root.children if c.name == "chosen")
        board = next(c for c in chosen.children if c.name == "nami-board")
        self.assertEqual(board.prop("metal-bundle"), b"NamiMetalMali\0")
        self.assertEqual(board.prop("metal-class"), b"NamiMetalMaliDevice\0")
        # Must pass validate_nami_board_node() as reserved metadata on non-Qualcomm SoCs.
        mkadt.validate_nami_board_node(root, {}, device_data=nonq)

        # Stem without .bundle suffix also works cleanly; absent metal_class falls back to NamiMetalDevice.
        stem_only = {
            "device": {
                "codename": "exynos-test",
                "model": "Test Phone",
                "soc": "exynos2200",
                "metal_bundle": "XclipseMetal",
            },
            "boot": {"defaults": {}},
            "soc": {},
        }
        nb = mkadt.build_nami_board_node(stem_only, 99)
        self.assertEqual(nb.prop("metal-bundle"), b"XclipseMetal\0")
        self.assertEqual(nb.prop("metal-class"), b"NamiMetalDevice\0")

    def test_invalid_metal_bundle_or_class_rejected(self) -> None:
        for bad_bundle in ("../evil.bundle", "Bad Name.bundle", ".bundle"):
            with self.assertRaises(ValueError):
                mkadt.resolve_metal_plugin({"device": {"metal_bundle": bad_bundle}})
        for bad_class in ("123BadClass", "Bad-Class", "Bad.Class"):
            with self.assertRaises(ValueError):
                mkadt.resolve_metal_plugin({"device": {"metal_class": bad_class}})

    def test_catalog_loads_metal_bundle_and_mkadt_resolves_class(self) -> None:
        redfin = catalog.load_device_profile("redfin")
        self.assertEqual(redfin.metal_bundle, "NamiMetal.bundle")
        cheetah = catalog.load_device_profile("cheetah")
        self.assertEqual(cheetah.metal_bundle, "NamiMetalMali.bundle")

        with tempfile.TemporaryDirectory(prefix="sys67-cat-") as td:
            p = Path(td) / "mali"
            p.mkdir()
            src = (REPO / "devices/cheetah/device.toml").read_text(encoding="utf-8")
            patched = src.replace(
                'codename = "cheetah"',
                'codename = "mali"\nmetal_class = "NamiMetalMaliDevice"',
            )
            (p / "device.toml").write_text(patched, encoding="utf-8")
            prof = catalog.load_device_profile("mali", devices_dir=Path(td))
            self.assertEqual(prof.metal_bundle, "NamiMetalMali.bundle")
            import tomllib
            parsed = tomllib.loads(patched)
            self.assertEqual(mkadt.resolve_metal_plugin(parsed), ("NamiMetalMali", "NamiMetalMaliDevice"))


class TestSys67GpuAbiAndDisplayHandoff(unittest.TestCase):
    def test_nami_gpu_abi_v2_and_a6xx_profiles_c(self) -> None:
        harness = r"""
#include <assert.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nami_gpu.h"
#include "nami_display.h"
#include "nami_profile.h"
#include "nami_a6xx_profile.h"

extern void nami_qcom_sm7250_profile_init(void);
extern void nami_qcom_sm7150_profile_init(void);
extern void nami_qcom_sm8150_profile_init(void);

/* Exact pre-SYS-67 120-byte nami_gpu_caps layout (ABI v1, before SYS-67 tail fields). */
struct old_nami_gpu_caps {
    NAMI_ABI_HEADER;
    uint32_t valid;
    uint32_t chip_id;
    char     gpu_name[NAMI_GPU_NAME_MAX];
    uint32_t max_threads_per_threadgroup;
    uint32_t max_threadgroup_memory;
    uint32_t min_linear_texture_alignment;
    uint32_t sample_count_mask;
    uint64_t max_buffer_length;
    uint32_t hw_feature_flags;
    uint32_t gmem_bytes;
    uint32_t max_viewport_count;
};

static bool
fake_get_device_info(struct nami_gpu_device_info *out)
{
    memset(out, 0, sizeof(*out));
    out->chip_id = 0x06040001u;
    out->gmem_bytes = 0x100000u;
    out->gmem_base = 0x100000ull;
    out->uche_trap_base = 0x1fffffffff000ull;
    out->highest_bank_bit = 15u;
    out->ubwc_swizzle = 6u;
    out->macrotile_mode = 0u;
    out->ubwc_version = 3u;
    out->device_flags = 1u;
    out->surface_mod = NAMI_DISP_MOD_QCOM_UBWC;
    out->surface_mod_fourcc = 0x43574255u;
    return true;
}

static uint64_t
fake_timestamp(void)
{
    return 0x12345678ULL;
}

int main(void) {
    /* 1. Verify zero overlap with pre-SYS-67 tail padding: new fields start at offset 120. */
    assert(sizeof(struct old_nami_gpu_caps) == 120u);
    assert(offsetof(struct nami_gpu_caps, gmem_base) == 120u);
    assert(sizeof(struct nami_gpu_caps) == 160u);

    /* 2. Shorter pre-SYS-67 caps struct is accepted via NAMI_ABI_ADOPT with zeroed tail. */
    nami_gpu_reset_for_test();
    struct old_nami_gpu_caps old_caps;
    memset(&old_caps, 0xaa, sizeof(old_caps)); /* poison old tail pad to ensure it is NOT read as gmem_base */
    NAMI_ABI_SET(&old_caps, NAMI_GPU_CAPS_ABI_VERSION);
    old_caps.valid = 1;
    old_caps.chip_id = 0x06020000u;
    strcpy(old_caps.gpu_name, "Adreno 620 Old");
    old_caps.hw_feature_flags = NAMI_GPU_CAP_UBWC;
    old_caps.gmem_bytes = 0x80000u;
    old_caps.max_viewport_count = 16u;
    assert(nami_gpu_caps_register((const struct nami_gpu_caps *)&old_caps) == 0);
    struct nami_gpu_caps got;
    assert(nami_gpu_caps_get(&got));
    assert(got.chip_id == 0x06020000u);
    assert(got.gmem_bytes == 0x80000u);
    assert(got.gmem_base == 0u);
    assert(got.highest_bank_bit == 0u);
    assert(got.surface_mod == 0u);
    assert(!nami_gpu_is_coherent_dma());

    /* 3. Full caps with NAMI_GPU_CAP_COHERENT_DMA & ARM AFBC modifier metadata. */
    struct nami_gpu_caps mali_caps;
    memset(&mali_caps, 0, sizeof(mali_caps));
    NAMI_ABI_SET(&mali_caps, NAMI_GPU_CAPS_ABI_VERSION);
    mali_caps.chip_id = 0x10860000u;
    strcpy(mali_caps.gpu_name, "Mali-G710 MC10");
    mali_caps.hw_feature_flags = NAMI_GPU_CAP_AFBC | NAMI_GPU_CAP_COHERENT_DMA;
    mali_caps.surface_mod = NAMI_DISP_MOD_ARM_AFBC;
    mali_caps.surface_mod_fourcc = 0x43424641u; /* 'AFBC' */
    assert(nami_gpu_caps_register(&mali_caps) == 0);
    assert(nami_gpu_is_coherent_dma());
    assert(nami_gpu_caps_get(&got));
    assert(got.surface_mod == NAMI_DISP_MOD_ARM_AFBC);
    assert(got.surface_mod_fourcc == 0x43424641u);

    /* 4. nami_gpu_accel_ops registration, rejection, and get_device_info. */
    static const struct nami_gpu_accel_ops good_ops = {
        NAMI_OPS_INIT(NAMI_GPU_ACCEL_OPS_ABI_VERSION, struct nami_gpu_accel_ops),
        .timestamp = fake_timestamp,
        .get_device_info = fake_get_device_info,
    };
    assert(nami_gpu_accel_register(&good_ops) == 0);
    const struct nami_gpu_accel_ops *cur = nami_gpu_accel();
    assert(cur != NULL && cur->timestamp() == 0x12345678ULL);
    struct nami_gpu_device_info di;
    assert(cur->get_device_info(&di));
    assert(di.chip_id == 0x06040001u && di.highest_bank_bit == 15u && di.gmem_bytes == 0x100000u);
    assert(di.gmem_base == 0x100000ull && di.ubwc_swizzle == 6u && di.surface_mod_fourcc == 0x43574255u);

    /* Bad ABI version rejected cleanly. */
    struct nami_gpu_accel_ops bad_ops = good_ops;
    bad_ops.abi_version = 99u;
    assert(nami_gpu_accel_register(&bad_ops) == EINVAL);

    /* 5. Verify SM7250 (A620 hbb=14), SM7150 (A618 hbb=14, ubwc=2), SM8150 (A640/flame hbb=15, 1MB GMEM). */
    nami_qcom_sm7250_profile_init();
    nami_qcom_sm7150_profile_init();
    nami_qcom_sm8150_profile_init();

    const struct nami_a6xx_profile *a620 = (const struct nami_a6xx_profile *)nami_profile_find_ex(
        NAMI_A6XX_PROFILE_DOMAIN, "0x06020000", NAMI_A6XX_PROFILE_ABI_VERSION,
        sizeof(struct nami_a6xx_profile), NULL);
    const struct nami_a6xx_profile *a618 = (const struct nami_a6xx_profile *)nami_profile_find_ex(
        NAMI_A6XX_PROFILE_DOMAIN, "0x06010800", NAMI_A6XX_PROFILE_ABI_VERSION,
        sizeof(struct nami_a6xx_profile), NULL);
    const struct nami_a6xx_profile *a640 = (const struct nami_a6xx_profile *)nami_profile_find_ex(
        NAMI_A6XX_PROFILE_DOMAIN, "0x06040001", NAMI_A6XX_PROFILE_ABI_VERSION,
        sizeof(struct nami_a6xx_profile), NULL);
    assert(a620 != NULL && a620->highest_bank_bit == 14u && a620->ubwc_version == 3u && a620->gmem_size == 0x80000u);
    assert(a618 != NULL && a618->highest_bank_bit == 14u && a618->ubwc_version == 2u && a618->gmem_size == 0x80000u);
    assert(a640 != NULL && a640->highest_bank_bit == 15u && a640->ubwc_version == 3u && a640->gmem_size == 0x100000u);

    printf("SYS67_GPU_OK\n");
    return 0;
}
"""
        with tempfile.TemporaryDirectory(prefix="sys67-gpu-") as td:
            p = Path(td)
            (p / "h.c").write_text(harness, encoding="utf-8")
            exe = p / "h"
            subprocess.run(
                [
                    _cc(),
                    "-std=gnu11",
                    "-O2",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    f"-I{CORE_DIR}",
                    f"-I{QCOM_DIR}",
                    str(p / "h.c"),
                    str(CORE_DIR / "nami_gpu.c"),
                    str(CORE_DIR / "nami_profile.c"),
                    str(QCOM_DIR / "nami_qcom_sm7250_profile.c"),
                    str(REPO / "kexts/data/qcom/QcomSM7150Profile/src/nami_qcom_sm7150_profile.c"),
                    str(REPO / "kexts/data/qcom/QcomSM8150Profile/src/nami_qcom_sm8150_profile.c"),
                    "-o",
                    str(exe),
                ],
                check=True,
            )
            r = subprocess.run([str(exe)], check=True, capture_output=True, text=True)
            self.assertIn("SYS67_GPU_OK", r.stdout)

    def test_display_warm_handoff_ds_and_pipe_probe_c(self) -> None:
        harness = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "nami_mdss_profile.h"

int main(void) {
    /* 1. Generalized DS0/DS1 eligibility across Pixel 5 (redfin), Pixel 5a (barbet), Pixel 4 (flame). */
    assert(nami_mdss_ds_eligible(1080u, 2340u, 1125u, 2436u, true));  /* redfin */
    assert(nami_mdss_ds_eligible(1080u, 2400u, 1125u, 2436u, true));  /* barbet */
    assert(nami_mdss_ds_eligible(1080u, 2280u, 1125u, 2436u, true));  /* flame */
    assert(nami_mdss_ds_eligible(1080u, 2400u, 1170u, 2532u, true));  /* barbet 390pt */
    assert(!nami_mdss_ds_eligible(1080u, 2340u, 1080u, 2340u, true)); /* 1:1 native bypass */
    assert(!nami_mdss_ds_eligible(1080u, 2400u, 1080u, 2400u, true)); /* barbet 1:1 native */
    assert(!nami_mdss_ds_eligible(1081u, 2340u, 1125u, 2436u, true)); /* odd panel width */
    assert(!nami_mdss_ds_eligible(1080u, 2340u, 1125u, 2436u, false)); /* no DS hardware */
    assert(!nami_mdss_ds_eligible(1080u, 2340u, 4098u, 2436u, true)); /* lm_half > 2048 */

    /* 2. Probed warm-handoff pipes: Pixel 5 2-pipe VIG0+VIG1. */
    struct nami_mdss_warm_pipes wp;
    uint32_t src_v01[4] = { 0xa0000000u, 0xa0000870u, 0u, 0u };
    uint32_t out_v01[4] = { (2340u << 16) | 540u, (2340u << 16) | 540u, 0u, 0u };
    uint32_t ctl_l0_v0 = 0x01000002u;        /* VIG0 @ stage 0 */
    uint32_t ctl_l1_v1 = 0x01000010u;        /* VIG1 @ stage 0 (bits 5:3 = 2) */
    nami_mdss_probe_warm_pipes(ctl_l0_v0, ctl_l1_v1, src_v01, out_v01, 2u, 3u, &wp);
    assert(wp.count == 2u);
    assert(wp.pipes[0] == NAMI_MDSS_PIPE_VIG0 && wp.pipes[1] == NAMI_MDSS_PIPE_VIG1);
    assert(wp.flush_mask == 0x3u);

    /* 3. Single-pipe VIG0-only ABL handoff (must NOT touch VIG1 or flush VIG1 bit). */
    uint32_t src_v0[4] = { 0x9c000000u, 0u, 0u, 0u };
    uint32_t out_v0[4] = { (2280u << 16) | 1080u, 0u, 0u, 0u };
    nami_mdss_probe_warm_pipes(ctl_l0_v0, 0u, src_v0, out_v0, 4u, 4u, &wp);
    assert(wp.count == 1u);
    assert(wp.pipes[0] == NAMI_MDSS_PIPE_VIG0);
    assert(wp.flush_mask == 0x1u);

    /* 4. Single-pipe DMA0-only ABL handoff. */
    uint32_t src_d0[4] = { 0u, 0u, 0x9c000000u, 0u };
    uint32_t out_d0[4] = { 0u, 0u, (2400u << 16) | 1080u, 0u };
    uint32_t ctl_l0_d0 = 0x01080000u;        /* DMA0 @ stage 0 (bits 20:18 = 2) */
    nami_mdss_probe_warm_pipes(ctl_l0_d0, 0u, src_d0, out_d0, 2u, 3u, &wp);
    assert(wp.count == 1u);
    assert(wp.pipes[0] == NAMI_MDSS_PIPE_DMA0);
    assert(wp.flush_mask == (1u << 11));

    /* 5. Defensive fallback when registers are all zero. */
    uint32_t zeros[4] = { 0u, 0u, 0u, 0u };
    nami_mdss_probe_warm_pipes(0u, 0u, zeros, zeros, 2u, 3u, &wp);
    assert(wp.count == 2u && wp.flush_mask == 0x3u);
    nami_mdss_probe_warm_pipes(0u, 0u, zeros, zeros, 1u, 1u, &wp);
    assert(wp.count == 1u && wp.pipes[0] == NAMI_MDSS_PIPE_VIG0 && wp.flush_mask == 0x1u);

    printf("SYS67_DISP_OK\n");
    return 0;
}
"""
        with tempfile.TemporaryDirectory(prefix="sys67-disp-") as td:
            p = Path(td)
            (p / "h.c").write_text(harness, encoding="utf-8")
            exe = p / "h"
            subprocess.run(
                [_cc(), "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", f"-I{CORE_DIR}", f"-I{QCOM_DIR}", str(p / "h.c"), "-o", str(exe)],
                check=True,
            )
            r = subprocess.run([str(exe)], check=True, capture_output=True, text=True)
            self.assertIn("SYS67_DISP_OK", r.stdout)

    def test_generic_nami_accelerator_placement_and_gpu55_preservation(self) -> None:
        accel = IOKIT_NAMI_DIR / "NamiAccelerator.cpp"
        abi = IOKIT_NAMI_DIR / "NamiGPUABI.h"
        self.assertTrue(accel.is_file())
        self.assertTrue(abi.is_file())
        self.assertFalse((IOKIT_NAMI_DIR / "qcom/NamiAccelerator.cpp").exists())
        self.assertFalse((IOKIT_NAMI_DIR / "qcom/NamiGPUABI.h").exists())

        src = accel.read_text(encoding="utf-8")
        # Preserves GPU-55 multi-CB batch submission & Metal 3/4 features.
        for tok in (
            "NativeAdrenoMethodSubmitBatch",
            "NativeAdrenoParamsSubmitBatch",
            "v2SubmitOne",
            "NativeAdrenoMethodBoPurgeable",
            "NativeAdrenoParamsSharedEvent",
            "NAMI_SURF_COH_HW_COHERENT",
            'nami_board_prop_str("metal-bundle"',
            'nami_board_prop_str("metal-class"',
            "nami_gpu_is_coherent_dma()",
            "nami_gpu_accel()",
        ):
            self.assertIn(tok, src)
        # Zero direct qcom/ calls.
        for forbidden in (
            "sweet_gpu_submit_v2(",
            "sweet_gpu_window_alloc(",
            "sweet_gpu_map_at_prot(",
            "sweet_gpu_pool_alloc_owned_quiet(",
            "sweet_ubwc_disp",
        ):
            self.assertNotIn(forbidden, src)


if __name__ == "__main__":
    unittest.main()
