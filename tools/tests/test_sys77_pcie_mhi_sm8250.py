#!/usr/bin/env python3
"""Host unit & SDK integration tests for SYS-77 Stage 1:
  1. QcomSM8250Profile (gpu.a6xx Adreno 650, pmic.qcom PM8150/B/L, display.mdss DPU 6.0)
  2. QcomPCIeDWC (FDT parsing, iATU v2 unrolled & legacy CFG0/CFG1/MEM math, mock MMIO RC ops)
  3. QcomMHI (MHI v1.0 wire structs, ring wraparound/doorbells, state/EE decoding, BHIe vec,
     QCA6390/WCN6855/QCN9074 PCI ID matching)
  4. C++20 header cleanliness for nami_qcom_pcie_hw.h & nami_qcom_mhi_proto.h
  5. Standalone portable kext builds (in-repo + exported nami-kext-sdk) & strict prelink check
     against the driverless base kernel.
"""
from __future__ import annotations

import importlib.util
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
TOOLS_DIR = REPO_ROOT / "tools"
CORE_DIR = REPO_ROOT / "xnu" / "src" / "bsd" / "dev" / "nami" / "core"
QCOM_DIR = REPO_ROOT / "xnu" / "src" / "bsd" / "dev" / "nami" / "qcom"

SM8250_DIR = REPO_ROOT / "kexts" / "data" / "qcom" / "QcomSM8250Profile"
PCIE_DIR = REPO_ROOT / "kexts" / "soc" / "qcom" / "QcomPCIeDWC"
MHI_DIR = REPO_ROOT / "kexts" / "soc" / "qcom" / "QcomMHI"

_XNU_NODRIVERS_DIR = Path(
    os.environ.get("NAMI_XNU_BUILD_DIR")
    or (Path.home() / "redfin27-build" / "work" / "xnu-nodrivers")
)
DEFAULT_NODRIVERS_KERNEL = (
    _XNU_NODRIVERS_DIR
    / "dst"
    / "System"
    / "Library"
    / "Kernels"
    / "kernel.development.nami"
)


def _load_mod(name: str, path: Path):
    if name in sys.modules:
        return sys.modules[name]
    spec = importlib.util.spec_from_file_location(name, str(path))
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


mk_kext = _load_mod("mk_nami_kext_sys77", TOOLS_DIR / "mk-nami-kext.py")
nkl = _load_mod("nami_kext_link_sys77", TOOLS_DIR / "nami-kext-link.py")


# ---------------------------------------------------------------------------
# Minimal big-endian FDT builder for deterministic QcomPCIeDWC FDT tests
# ---------------------------------------------------------------------------

FDT_MAGIC = 0xD00DFEED
FDT_BEGIN_NODE = 1
FDT_END_NODE = 2
FDT_PROP = 3
FDT_END = 9


def _align4(buf: bytearray) -> None:
    while len(buf) & 3:
        buf.append(0)


def _build_sm8250_pcie_fdt() -> bytes:
    """Build a valid FDT with TLMM GPIO controller + qcom,pcie-sm8250 RC node."""
    strings = bytearray()
    str_cache: dict[str, int] = {}

    def str_off(s: str) -> int:
        if s not in str_cache:
            str_cache[s] = len(strings)
            strings.extend(s.encode("ascii") + b"\x00")
        return str_cache[s]

    struct_buf = bytearray()

    def begin_node(name: str) -> None:
        struct_buf.extend(struct.pack(">I", FDT_BEGIN_NODE))
        struct_buf.extend(name.encode("ascii") + b"\x00")
        _align4(struct_buf)

    def end_node() -> None:
        struct_buf.extend(struct.pack(">I", FDT_END_NODE))

    def prop(name: str, data: bytes) -> None:
        struct_buf.extend(struct.pack(">III", FDT_PROP, len(data), str_off(name)))
        struct_buf.extend(data)
        _align4(struct_buf)

    def u32s(*vals: int) -> bytes:
        return struct.pack(f">{len(vals)}I", *vals)

    def strlist(*items: str) -> bytes:
        return b"".join(s.encode("ascii") + b"\x00" for s in items)

    begin_node("")
    prop("#address-cells", u32s(2))
    prop("#size-cells", u32s(2))
    prop("compatible", strlist("qcom,sm8250-mtp", "qcom,sm8250", "qcom,kona"))

    # Mock TLMM GPIO controller (phandle = 0x10)
    begin_node("pinctrl@f100000")
    prop("compatible", strlist("qcom,sm8250-pinctrl"))
    prop("phandle", u32s(0x10))
    prop("#gpio-cells", u32s(2))
    end_node()

    # Qualcomm SM8250 PCIe0 Root Complex (phandle = 0x20)
    begin_node("pci@1c00000")
    prop("compatible", strlist("qcom,pcie-sm8250", "qcom,pcie-1.9.0"))
    prop("status", strlist("okay"))
    prop("phandle", u32s(0x20))
    prop("#address-cells", u32s(3))
    prop("#size-cells", u32s(2))
    prop("linux,pci-domain", u32s(0))
    prop("bus-range", u32s(0, 255))
    prop("dma-coherent", b"")
    prop("reg-names", strlist("parf", "dbi", "elbi", "config"))
    # Each reg entry: <addr_hi addr_lo size_hi size_lo>
    prop(
        "reg",
        u32s(
            0x0, 0x01C00000, 0x0, 0x00002000,  # parf
            0x0, 0x60000000, 0x0, 0x00400000,  # dbi (includes iATU v2 @ +0x300000)
            0x0, 0x60000F20, 0x0, 0x00000100,  # elbi
            0x0, 0x60100000, 0x0, 0x00100000,  # config
        ),
    )
    # ranges: <pci_hi pci_mid pci_lo cpu_hi cpu_lo size_hi size_lo>
    prop(
        "ranges",
        u32s(
            0x01000000, 0x0, 0x00000000, 0x0, 0x60200000, 0x0, 0x00100000,  # IO
            0x02000000, 0x0, 0x60300000, 0x0, 0x60300000, 0x0, 0x03D00000,  # MEM32
            0x03000000, 0x4, 0x00000000, 0x4, 0x00000000, 0x0, 0x10000000,  # MEM64
        ),
    )
    # msi-map = <rid-base its-phandle msi-base length>
    prop("msi-map", u32s(0x0000, 0x99, 0x1000, 0x0100))
    prop("msi-map-mask", u32s(0x00FF))
    # perst-gpios = <&tlmm 35 GPIO_ACTIVE_LOW(1)>
    prop("perst-gpios", u32s(0x10, 35, 1))
    end_node()

    end_node()
    struct_buf.extend(struct.pack(">I", FDT_END))

    hdr_size = 40
    mem_rsv = b"\x00" * 16  # terminator entry
    off_mem_rsvmap = hdr_size
    off_dt_struct = off_mem_rsvmap + len(mem_rsv)
    off_dt_strings = off_dt_struct + len(struct_buf)
    totalsize = off_dt_strings + len(strings)

    header = struct.pack(
        ">10I",
        FDT_MAGIC,
        totalsize,
        off_dt_struct,
        off_dt_strings,
        off_mem_rsvmap,
        17,  # version
        16,  # last_comp_version
        0,   # boot_cpuid_phys
        len(strings),
        len(struct_buf),
    )
    return header + mem_rsv + bytes(struct_buf) + bytes(strings)


SM8250_PROFILE_TEST_C = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nami_abi.h"
#include "nami_profile.h"
#include "nami_a6xx_profile.h"
#include "nami_qcom_pmic_profile.h"
#include "nami_mdss_profile.h"

extern void nami_qcom_sm8250_profile_init(void);

int main(void) {
	nami_profile_reset_for_test();
	nami_qcom_sm8250_profile_init();

	/* 1. gpu.a6xx Adreno 650 lookup by chipid wildcard and exact model name */
	struct nami_profile_info ginfo;
	const struct nami_a6xx_profile *gpu = (const struct nami_a6xx_profile *)
	    nami_profile_find_ex(NAMI_A6XX_PROFILE_DOMAIN, "0x06050000",
	        NAMI_A6XX_PROFILE_ABI_VERSION, sizeof(*gpu), &ginfo);
	assert(gpu != NULL);
	assert(strcmp(ginfo.owner, "QcomSM8250Profile") == 0);
	assert(strcmp(gpu->name, "Adreno 650") == 0);
	assert(gpu->silicon_verified == false);
	assert(gpu->gmu_vma_a650 == true);
	assert(gpu->hfi_version == 2u);
	assert(gpu->gmem_size == 1152u * 1024u);
	assert(gpu->highest_bank_bit == 16u);
	assert(gpu->ubwc_version == 3u);
	assert(gpu->ubwc_swizzle == 6u);
	assert(gpu->macrotile_mode == 1u);
	assert(strcmp(gpu->sqe_fw, "a650_sqe.fw") == 0);
	assert(strcmp(gpu->gmu_fw, "a650_gmu.bin") == 0);
	assert(gpu->gcc.cfg_ahb == 0x71004u);
	assert(gpu->gcc.memnoc_gfx == 0x7100cu);
	assert(gpu->gcc.snoc_dvm_gfx == 0x71018u);
	assert(gpu->gcc.ddrss_gpu_axi == 0x71154u);
	assert(gpu->gpucc.hlos1_vote_smmu == 0x5000u);
	assert(gpu->hwcg_count == 49u);
	assert(gpu->protect_count == 39u);
	assert(gpu->protect_slots == 48u);

	const struct nami_a6xx_profile *gpu2 = (const struct nami_a6xx_profile *)
	    nami_profile_find(NAMI_A6XX_PROFILE_DOMAIN, "Adreno 650",
	        NAMI_A6XX_PROFILE_ABI_VERSION, sizeof(*gpu2));
	assert(gpu2 == gpu);
	const struct nami_a6xx_profile *gpu3 = (const struct nami_a6xx_profile *)
	    nami_profile_find(NAMI_A6XX_PROFILE_DOMAIN, "0x06050002",
	        NAMI_A6XX_PROFILE_ABI_VERSION, sizeof(*gpu3));
	assert(gpu3 == gpu);

	/* 2. pmic.qcom SM8250 PM8150 + PM8150B + PM8150L */
	struct nami_profile_info pinfo;
	const struct nami_qcom_pmic_profile *pmic =
	    nami_qcom_pmic_profile_lookup(NULL, "sm8250", &pinfo);
	assert(pmic != NULL);
	assert(strcmp(pinfo.owner, "QcomSM8250Profile") == 0);
	assert(strcmp(pmic->soc, "sm8250") == 0);
	assert(pmic->silicon_verified == false);
	assert(pmic->pon_sid == 0u && pmic->charger_sid == 2u &&
	       pmic->temp_alarm_sid == 4u && pmic->flash_sid == 5u);
	assert(pmic->arb_gen == 5u && pmic->pon_gen == 3u);

	/* 3. display.mdss SM8250 DPU 6.0 */
	static const char fdt_compat[] = "qcom,sm8250-mtp\0qcom,sm8250\0qcom,kona\0";
	struct nami_profile_info minfo;
	const struct nami_mdss_profile *mdss = nami_mdss_profile_lookup(
	    NULL, "sm8250", fdt_compat, (uint32_t)(sizeof(fdt_compat) - 1u), &minfo);
	assert(mdss != NULL);
	assert(strcmp(minfo.owner, "QcomSM8250Profile") == 0);
	assert(mdss->dpu_major == 6u && mdss->dpu_minor == 0u);
	assert(mdss->ubwc_dec_version == 4u && mdss->ubwc_enc_version == 3u);
	assert(mdss->ubwc_hbb == 16u && mdss->ubwc_macrotile == 1u);
	assert(mdss->mdss_ubwc_static == 0x143eu);
	assert(mdss->num_ctls == 6u && mdss->num_vigs == 4u && mdss->num_dmas == 4u);
	assert(mdss->has_dest_scaler == true);
	assert(mdss->scaler_kind == NAMI_MDSS_SCALER_QSEED3LITE);
	assert(mdss->silicon_verified == false);

	/* Cross-SoC board mismatch must cleanly return NULL */
	assert(nami_mdss_profile_lookup(NULL, "sm7250", fdt_compat,
	    (uint32_t)(sizeof(fdt_compat) - 1u), NULL) == NULL);

	/* Lookup via qcom,kona compat alone */
	static const char kona_compat[] = "qcom,kona\0";
	const struct nami_mdss_profile *mdss_kona = nami_mdss_profile_lookup(
	    NULL, NULL, kona_compat, (uint32_t)(sizeof(kona_compat) - 1u), NULL);
	assert(mdss_kona == mdss);

	printf("SYS-77 SM8250 PROFILE C11 PASS\n");
	return 0;
}
"""


PCIE_DWC_TEST_C = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nami_fdt.h"
#include "nami_pcie.h"
#include "nami_qcom_pcie_hw.h"

extern const uint8_t g_test_fdt[];
extern const size_t  g_test_fdt_len;

/* Mock MMIO bank for DBI, PARF, CFG, and unrolled iATU regions */
struct mock_dwc {
	uint8_t  dbi[0x1000];
	uint8_t  parf[0x2000];
	uint8_t  cfg_ep[0x1000];
	uint32_t atu_unr[4][16];   /* 4 outbound regions, 16 dwords each */
	uint32_t atu_leg_vp;
	uint32_t atu_leg[4][8];    /* viewport-indexed legacy ATU */
	uint32_t atu_writes;
	uint32_t delay_calls;
};

static uint32_t rd32_buf(const uint8_t *b, uint32_t off) {
	return (uint32_t)b[off] | ((uint32_t)b[off + 1] << 8) |
	       ((uint32_t)b[off + 2] << 16) | ((uint32_t)b[off + 3] << 24);
}

static void wr32_buf(uint8_t *b, uint32_t off, uint32_t v) {
	b[off]     = (uint8_t)(v & 0xFFu);
	b[off + 1] = (uint8_t)((v >> 8) & 0xFFu);
	b[off + 2] = (uint8_t)((v >> 16) & 0xFFu);
	b[off + 3] = (uint8_t)(v >> 24);
}

static uint32_t mock_rd32(void *ctx, uint32_t space, uint32_t off) {
	struct mock_dwc *m = (struct mock_dwc *)ctx;
	if (space == QCOM_PCIE_SPACE_DBI) {
		if (off >= DWC_ATU_DEFAULT_OFFSET) {
			uint32_t rel = off - DWC_ATU_DEFAULT_OFFSET;
			uint32_t idx = rel / DWC_ATU_UNR_STRIDE;
			uint32_t reg = (rel % DWC_ATU_UNR_STRIDE) / 4u;
			assert(idx < 4u && reg < 16u);
			return m->atu_unr[idx][reg];
		}
		if (off == DWC_IATU_VIEWPORT) return m->atu_leg_vp;
		if (off >= DWC_IATU_CR1 && off <= DWC_IATU_UPPER_TARGET) {
			uint32_t idx = m->atu_leg_vp & 3u;
			return m->atu_leg[idx][(off - DWC_IATU_CR1) / 4u];
		}
		assert(off + 4u <= sizeof(m->dbi));
		return rd32_buf(m->dbi, off);
	}
	if (space == QCOM_PCIE_SPACE_PARF) {
		assert(off + 4u <= sizeof(m->parf));
		return rd32_buf(m->parf, off);
	}
	if (space == QCOM_PCIE_SPACE_CFG) {
		assert(off + 4u <= sizeof(m->cfg_ep));
		return rd32_buf(m->cfg_ep, off);
	}
	return 0xFFFFFFFFu;
}

static void mock_wr32(void *ctx, uint32_t space, uint32_t off, uint32_t val) {
	struct mock_dwc *m = (struct mock_dwc *)ctx;
	if (space == QCOM_PCIE_SPACE_DBI) {
		if (off >= DWC_ATU_DEFAULT_OFFSET) {
			uint32_t rel = off - DWC_ATU_DEFAULT_OFFSET;
			uint32_t idx = rel / DWC_ATU_UNR_STRIDE;
			uint32_t reg = (rel % DWC_ATU_UNR_STRIDE) / 4u;
			assert(idx < 4u && reg < 16u);
			m->atu_unr[idx][reg] = val;
			m->atu_writes++;
			return;
		}
		if (off == DWC_IATU_VIEWPORT) {
			m->atu_leg_vp = val;
			return;
		}
		if (off >= DWC_IATU_CR1 && off <= DWC_IATU_UPPER_TARGET) {
			uint32_t idx = m->atu_leg_vp & 3u;
			m->atu_leg[idx][(off - DWC_IATU_CR1) / 4u] = val;
			m->atu_writes++;
			return;
		}
		assert(off + 4u <= sizeof(m->dbi));
		wr32_buf(m->dbi, off, val);
		return;
	}
	if (space == QCOM_PCIE_SPACE_PARF) {
		assert(off + 4u <= sizeof(m->parf));
		wr32_buf(m->parf, off, val);
		return;
	}
	if (space == QCOM_PCIE_SPACE_CFG) {
		assert(off + 4u <= sizeof(m->cfg_ep));
		wr32_buf(m->cfg_ep, off, val);
		return;
	}
}

static void mock_delay_us(void *ctx, uint32_t us) {
	(void)us;
	((struct mock_dwc *)ctx)->delay_calls++;
}

static const struct qcom_pcie_io_ops g_mock_io = {
	.rd32     = mock_rd32,
	.wr32     = mock_wr32,
	.rd16     = NULL,
	.wr16     = NULL,
	.rd8      = NULL,
	.wr8      = NULL,
	.delay_us = mock_delay_us,
};

int main(void) {
	/* 1. FDT parsing for qcom,pcie-sm8250 */
	nami_fdt_reset();
	assert(nami_fdt_init_blob(g_test_fdt, g_test_fdt_len));
	nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,pcie-sm8250");
	assert(n != NAMI_FDT_NODE_INVALID);

	struct qcom_pcie_fdt_info info;
	assert(qcom_pcie_parse_fdt_node(n, "qcom,pcie-sm8250", 0u, &info));
	assert(info.parf_pa == 0x01C00000ULL && info.parf_size == 0x2000ULL);
	assert(info.dbi_pa  == 0x60000000ULL && info.dbi_size  == 0x400000ULL);
	assert(info.elbi_pa == 0x60000F20ULL && info.elbi_size == 0x100ULL);
	assert(info.cfg_pa  == 0x60100000ULL && info.cfg_size  == 0x100000ULL);
	assert(info.atu_unroll == true);
	assert(info.rc_cfg.domain == 0u && info.rc_cfg.bus_start == 0u && info.rc_cfg.bus_end == 255u);
	assert(info.rc_cfg.dma_coherent == true);
	assert(info.rc_cfg.its_phandle == 0x99u && info.rc_cfg.msi_id_base == 0x1000u &&
	       info.rc_cfg.msi_id_len == 0x100u && info.rc_cfg.msi_rid_mask == 0xFFu);
	assert(info.rc_cfg.io_cpu_base == 0x60200000ULL && info.rc_cfg.io_size == 0x100000ULL);
	assert(info.rc_cfg.mmio32_cpu_base == 0x60300000ULL && info.rc_cfg.mmio32_size == 0x3D00000ULL);
	assert(info.rc_cfg.mmio64_cpu_base == 0x400000000ULL && info.rc_cfg.mmio64_size == 0x10000000ULL);
	assert(info.has_perst_gpio && info.perst_ctrl_phandle == 0x10u &&
	       info.perst_pin == 35u && info.perst_flags == 1u);

	/* 2. Pure iATU descriptor math (CFG0, CFG1, MEM64 >4GiB boundary, unroll vs legacy) */
	struct qcom_pcie_atu_desc d;
	assert(qcom_pcie_compute_atu_desc(1u, DWC_ATU_TYPE_CFG0, 0x60100000ULL,
	    DWC_ATU_BDF_TARGET(1u, 0u), 0x10000ULL, true, &d) == 0);
	assert(d.unr_region_off == 0x200u);
	assert(d.lower_base == 0x60100000u && d.upper_base == 0u);
	assert(d.lower_limit == 0x6010FFFFu && d.upper_limit == 0u);
	assert(d.lower_target == (1u << 24));
	assert(d.ctrl1 == DWC_ATU_TYPE_CFG0 && d.ctrl2 == DWC_ATU_CTRL2_ENABLE);
	assert(!d.increase_region_size);

	assert(qcom_pcie_compute_atu_desc(2u, DWC_ATU_TYPE_MEM, 0x0FFFFFF00ULL,
	    0x0FFFFFF00ULL, 0x20000000ULL, true, &d) == 0);
	assert(d.increase_region_size == true);
	assert((d.ctrl1 & DWC_ATU_CTRL1_INCREASE_REGION_SIZE) != 0u);
	assert(d.upper_base == 0u && d.upper_limit == 1u);

	/* 3. Mock MMIO link_up, MEM window setup, DBI root port, CFG0, CFG1 (unrolled v2) */
	struct mock_dwc mock;
	memset(&mock, 0, sizeof(mock));
	struct qcom_pcie_hw hw;
	memset(&hw, 0, sizeof(hw));
	hw.info = info;
	hw.io = &g_mock_io;
	hw.io_ctx = &mock;

	/* Link down when PARF LTSSM_EN is 0 */
	assert(!qcom_pcie_link_up_hw(&hw));
	wr32_buf(mock.parf, QCOM_PARF_LTSSM, QCOM_PARF_LTSSM_EN | QCOM_PARF_LTSSM_STATE_L0);
	/* Still down if DEBUG1 has training bit set */
	wr32_buf(mock.dbi, DWC_PORT_DEBUG1, DWC_PORT_DEBUG1_SMLH_LINK_UP | DWC_PORT_DEBUG1_LINK_IN_TRAINING);
	assert(!qcom_pcie_link_up_hw(&hw));
	/* Up once SMLH_LINK_UP=1 and LINK_IN_TRAINING=0 */
	wr32_buf(mock.dbi, DWC_PORT_DEBUG1, DWC_PORT_DEBUG1_SMLH_LINK_UP);
	assert(qcom_pcie_link_up_hw(&hw));

	/* Setup outbound MEM32 (region 0) and MEM64 (region 2) */
	assert(qcom_pcie_setup_mem_windows(&hw) == 0);
	assert(mock.atu_unr[DWC_ATU_REGION_MEM32][DWC_ATU_UNR_REGION_CTRL1 / 4u] == DWC_ATU_TYPE_MEM);
	assert(mock.atu_unr[DWC_ATU_REGION_MEM32][DWC_ATU_UNR_LOWER_BASE / 4u] == 0x60300000u);
	assert(mock.atu_unr[DWC_ATU_REGION_MEM64][DWC_ATU_UNR_UPPER_BASE / 4u] == 0x4u);
	assert(mock.atu_unr[DWC_ATU_REGION_MEM64][DWC_ATU_UNR_UPPER_TARGET / 4u] == 0x4u);

	/* Root Port (bus 0, dev 0) direct DBI access */
	wr32_buf(mock.dbi, NAMI_PCI_VENDOR_ID, (0x010Au << 16) | 0x17CBu);
	uint32_t v = 0;
	assert(qcom_pcie_cfg_read_hw(&hw, 0u, 0u, NAMI_PCI_VENDOR_ID, 4u, &v) == 0);
	assert(v == 0x010A17CBu);
	assert(qcom_pcie_cfg_write_hw(&hw, 0u, 0u, NAMI_PCI_COMMAND, 2u, 0x0007u) == 0);
	assert(qcom_pcie_cfg_read_hw(&hw, 0u, 0u, NAMI_PCI_COMMAND, 2u, &v) == 0 && v == 0x0007u);

	/* Root Bus non-zero slot returns clean all-ones */
	assert(qcom_pcie_cfg_read_hw(&hw, 0u, NAMI_PCI_DEVFN(1u, 0u), 0u, 4u, &v) == 0);
	assert(v == 0xFFFFFFFFu);

	/* Secondary bus (bus 1, dev 0): programs CFG0 ATU and reads mock QCA6390 */
	wr32_buf(mock.cfg_ep, NAMI_PCI_VENDOR_ID, (0x1101u << 16) | 0x17CBu);
	assert(qcom_pcie_cfg_read_hw(&hw, 1u, 0u, NAMI_PCI_VENDOR_ID, 4u, &v) == 0);
	assert(v == 0x110117CBu);
	assert(mock.atu_unr[DWC_ATU_REGION_CFG][DWC_ATU_UNR_REGION_CTRL1 / 4u] == DWC_ATU_TYPE_CFG0);
	assert(mock.atu_unr[DWC_ATU_REGION_CFG][DWC_ATU_UNR_LOWER_TARGET / 4u] == (1u << 24));
	/* Secondary bus dev 1 returns clean 0xFFFFFFFF */
	assert(qcom_pcie_cfg_read_hw(&hw, 1u, NAMI_PCI_DEVFN(1u, 0u), 0u, 4u, &v) == 0 && v == 0xFFFFFFFFu);

	/* Subordinate bus (bus 2, dev 3, func 1): programs CFG1 ATU */
	uint8_t b2_df = NAMI_PCI_DEVFN(3u, 1u);
	assert(qcom_pcie_cfg_read_hw(&hw, 2u, b2_df, NAMI_PCI_VENDOR_ID, 4u, &v) == 0);
	assert(mock.atu_unr[DWC_ATU_REGION_CFG][DWC_ATU_UNR_REGION_CTRL1 / 4u] == DWC_ATU_TYPE_CFG1);
	assert(mock.atu_unr[DWC_ATU_REGION_CFG][DWC_ATU_UNR_LOWER_TARGET / 4u] ==
	       (uint32_t)DWC_ATU_BDF_TARGET(2u, b2_df));

	/* Legacy iATU viewport mode (unroll = false) */
	hw.info.atu_unroll = false;
	hw.cfg_atu_valid = false;
	assert(qcom_pcie_cfg_read_hw(&hw, 1u, 0u, NAMI_PCI_VENDOR_ID, 4u, &v) == 0 && v == 0x110117CBu);
	assert(mock.atu_leg_vp == (DWC_IATU_REGION_OUTBOUND | DWC_ATU_REGION_CFG));
	assert(mock.atu_leg[DWC_ATU_REGION_CFG][0] == DWC_ATU_TYPE_CFG0);
	assert(mock.atu_leg[DWC_ATU_REGION_CFG][1] == DWC_ATU_CTRL2_ENABLE);

	/* PARF LTSSM reset re-arm sequence */
	assert(qcom_pcie_parf_rearm_ltssm(&hw) == 0);
	assert((rd32_buf(mock.parf, QCOM_PARF_LTSSM) & QCOM_PARF_LTSSM_EN) != 0u);
	assert(rd32_buf(mock.parf, QCOM_PARF_DEVICE_TYPE) == QCOM_PARF_DEVICE_TYPE_RC);
	assert(mock.delay_calls >= 1u);
	assert(!hw.cfg_atu_valid);

	printf("SYS-77 PCIE DWC C11 PASS\n");
	return 0;
}
"""


MHI_PROTO_TEST_C = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nami_abi.h"
#include "nami_pcie.h"
#include "nami_qcom_mhi_proto.h"

static uint32_t g_mock_mhi_probed;
static uint16_t g_mock_mhi_did;

static int mock_rc_cfg_read(void *ctx, uint8_t bus, uint8_t devfn, uint16_t reg,
    uint8_t width, uint32_t *val_out)
{
	(void)ctx;
	if (bus != 0u || devfn != 0u) {
		*val_out = 0xFFFFFFFFu;
		return 0;
	}
	uint32_t v = 0u;
	if (reg == NAMI_PCI_VENDOR_ID) {
		v = ((uint32_t)QCOM_MHI_PCI_DEV_QCA6390 << 16) | QCOM_MHI_PCI_VENDOR_ID;
	} else if (reg == NAMI_PCI_REVISION_ID) {
		v = 0x02800001u; /* Network controller */
	} else if (reg == NAMI_PCI_HEADER_TYPE) {
		v = 0u;
	}
	*val_out = (width == 1u) ? (v & 0xFFu) : (width == 2u ? (v & 0xFFFFu) : v);
	return 0;
}

static int mock_rc_cfg_write(void *ctx, uint8_t bus, uint8_t devfn, uint16_t reg,
    uint8_t width, uint32_t val)
{
	(void)ctx; (void)bus; (void)devfn; (void)reg; (void)width; (void)val;
	return 0;
}

static int test_mhi_probe(nami_pcie_dev_t *dev, const struct nami_pcie_id *id) {
	(void)id;
	g_mock_mhi_probed++;
	g_mock_mhi_did = nami_pcie_dev_device_id(dev);
	return 0;
}

int main(void) {
	/* 1. Wire struct sizes verified both at compile time & runtime */
	assert(sizeof(struct mhi_chan_ctxt) == 64u);
	assert(sizeof(struct mhi_event_ctxt) == 64u);
	assert(sizeof(struct mhi_cmd_ctxt) == 64u);
	assert(sizeof(struct mhi_ring_element) == 16u);
	assert(sizeof(struct mhi_bhi_vec_entry) == 16u);
	assert(sizeof(struct mhi_control_seg) == 8256u);

	/* 2. MHICFG / MHISTATUS / EE decoding */
	struct mhi_cfg_decoded cfg = mhi_decode_cfg(0x20080402u);
	assert(cfg.nch == 0x20u && cfg.nhwch == 0x08u && cfg.ner == 0x04u && cfg.nhwer == 0x02u);

	uint32_t st_ready = MHI_STATUS_READY_MASK | (MHI_STATE_M0 << MHI_STATUS_MHISTATE_SHIFT);
	assert(mhi_decode_status_ready(st_ready) == true);
	assert(mhi_decode_status_syserr(st_ready) == false);
	assert(mhi_decode_status_state(st_ready) == MHI_STATE_M0);
	assert(strcmp(mhi_state_name(MHI_STATE_M0), "M0") == 0);
	assert(strcmp(mhi_state_name(MHI_STATE_SYS_ERR), "SYS_ERR") == 0);
	assert(mhi_encode_ctrl_state(MHI_STATE_M0) == 0x0200u);

	assert(strcmp(mhi_ee_name(MHI_EE_PBL), "PBL") == 0);
	assert(strcmp(mhi_ee_name(MHI_EE_SBL), "SBL") == 0);
	assert(strcmp(mhi_ee_name(MHI_EE_AMSS), "AMSS") == 0);
	assert(strcmp(mhi_ee_name(MHI_EE_RDDM), "RDDM") == 0);

	/* 3. Ring wraparound & doorbell pointer math */
	struct mhi_ring_element ring[4];
	memset(ring, 0, sizeof(ring));
	struct mhi_ring_cursor cur;
	uint64_t base = 0x80001000ULL;
	assert(mhi_ring_cursor_init(&cur, base, 4u) == 0);
	assert(mhi_ring_used_count(&cur) == 0u && mhi_ring_free_count(&cur) == 3u);

	uint64_t wp = 0u;
	assert(mhi_ring_enqueue_tre(&cur, ring, 0x90000000ULL, 256u, MHI_TRE_DATA_IEOT, &wp) == 0);
	assert(wp == base + 16u);
	assert(mhi_ring_enqueue_tre(&cur, ring, 0x90000100ULL, 512u, MHI_TRE_DATA_IEOT, &wp) == 0);
	assert(wp == base + 32u);
	assert(mhi_ring_enqueue_tre(&cur, ring, 0x90000200ULL, 128u, MHI_TRE_DATA_IEOT, &wp) == 0);
	assert(wp == base + 48u);
	assert(mhi_ring_free_count(&cur) == 0u);
	assert(mhi_ring_enqueue_tre(&cur, ring, 0x90000300ULL, 64u, MHI_TRE_DATA_IEOT, &wp) == ENOSPC);

	/* Advance RP by 2, then enqueue across wraparound boundary back to base */
	cur.rp = mhi_ring_next_ptr(&cur, cur.rp);
	cur.rp = mhi_ring_next_ptr(&cur, cur.rp);
	assert(mhi_ring_used_count(&cur) == 1u && mhi_ring_free_count(&cur) == 2u);
	assert(mhi_ring_enqueue_cmd(&cur, ring, MHI_PKT_TYPE_START_CHAN_CMD, 20u, &wp) == 0);
	assert(wp == base); /* wrapped cleanly! */
	assert(ring[3].dword[1] == ((20u << MHI_TRE_CHID_SHIFT) | (MHI_PKT_TYPE_START_CHAN_CMD << MHI_TRE_TYPE_SHIFT)));
	assert(mhi_chan_db_offset(0x100u, 20u) == 0x1A0u);
	assert(mhi_event_db_offset(0x200u, 1u) == 0x208u);

	/* 4. Control segment init & BHIe scatter-gather staging */
	struct mhi_control_seg seg;
	const struct qcom_mhi_chip_cfg *qca = qcom_mhi_find_chip_cfg(0x17CBu, 0x1101u);
	const struct qcom_mhi_chip_cfg *wcn = qcom_mhi_find_chip_cfg(0x17CBu, 0x1103u);
	const struct qcom_mhi_chip_cfg *qcn = qcom_mhi_find_chip_cfg(0x17CBu, 0x1104u);
	assert(qca != NULL && strcmp(qca->name, "QCA6390") == 0);
	assert(wcn != NULL && strcmp(wcn->name, "WCN6855") == 0);
	assert(qcn != NULL && strcmp(qcn->name, "QCN9074") == 0);
	assert(qcom_mhi_find_chip_cfg(0x17CBu, 0x9999u) == NULL);
	assert(qcom_mhi_find_chip_cfg(0x1234u, 0x1101u) == NULL);

	uint64_t seg_iova = 0xA0000000ULL;
	assert(mhi_control_seg_init(&seg, seg_iova, qca, 4u) == 0);
	assert(seg.cmd_ctxt[0].rbase == seg_iova + offsetof(struct mhi_control_seg, cmd_ring));
	assert(seg.event_ctxt[0].ertype == MHI_ER_TYPE_VALID && seg.event_ctxt[0].msivec == 1u);
	assert(seg.event_ctxt[1].ertype == MHI_ER_TYPE_VALID && seg.event_ctxt[1].msivec == 2u);
	assert(seg.chan_ctxt[20].chtype == MHI_CH_TYPE_OUTBOUND && seg.chan_ctxt[20].erindex == 1u);
	assert(seg.chan_ctxt[21].chtype == MHI_CH_TYPE_INBOUND && seg.chan_ctxt[21].erindex == 1u);

	uint32_t nsegs = mhi_bhi_build_vec_table(seg.bhi_vec, MHI_BHI_MAX_SEGS,
	    0xB0000000ULL, 150000u, 65536u);
	assert(nsegs == 3u);
	assert(seg.bhi_vec[0].dma_addr == 0xB0000000ULL && seg.bhi_vec[0].size == 65536u);
	assert(seg.bhi_vec[1].dma_addr == 0xB0010000ULL && seg.bhi_vec[1].size == 65536u);
	assert(seg.bhi_vec[2].dma_addr == 0xB0020000ULL && seg.bhi_vec[2].size == 18928u);
	assert(mhi_bhi_build_vec_table(seg.bhi_vec, 2u, 0xB0000000ULL, 150000u, 65536u) == 0u);

	/* 5. End-to-end PCIe broker matching against QCA6390 ID table */
	nami_pcie_reset_for_test();
	static const struct nami_pcie_rc_ops rc_ops = {
		NAMI_OPS_INIT(NAMI_PCIE_RC_OPS_ABI_VERSION, struct nami_pcie_rc_ops),
		.name = "mock-rc",
		.cfg_read = mock_rc_cfg_read,
		.cfg_write = mock_rc_cfg_write,
	};
	struct nami_pcie_rc_config rc_cfg;
	memset(&rc_cfg, 0, sizeof(rc_cfg));
	rc_cfg.domain = 0u;
	rc_cfg.bus_start = 0u;
	rc_cfg.bus_end = 0u;
	assert(nami_pcie_register_controller(&rc_ops, NULL, &rc_cfg, NULL) == 0);

	static const struct nami_pcie_id ids[] = {
		{ QCOM_MHI_PCI_VENDOR_ID, QCOM_MHI_PCI_DEV_QCA6390, NAMI_PCIE_ANY_ID, NAMI_PCIE_ANY_ID, 0u, 0u, 0u },
		{ QCOM_MHI_PCI_VENDOR_ID, QCOM_MHI_PCI_DEV_WCN6855, NAMI_PCIE_ANY_ID, NAMI_PCIE_ANY_ID, 0u, 0u, 1u },
		{ QCOM_MHI_PCI_VENDOR_ID, QCOM_MHI_PCI_DEV_QCN9074, NAMI_PCIE_ANY_ID, NAMI_PCIE_ANY_ID, 0u, 0u, 2u },
		{ 0u, 0u, 0u, 0u, 0u, 0u, 0u },
	};
	static const struct nami_pcie_driver drv = {
		NAMI_OPS_INIT(NAMI_PCIE_DRIVER_ABI_VERSION, struct nami_pcie_driver),
		.name = "test-mhi",
		.id_table = ids,
		.probe = test_mhi_probe,
	};
	assert(nami_pcie_register_driver(&drv) == 0);
	assert(g_mock_mhi_probed == 1u && g_mock_mhi_did == QCOM_MHI_PCI_DEV_QCA6390);

	printf("SYS-77 MHI PROTO C11 PASS\n");
	return 0;
}
"""


CPP20_HEADERS_TEST = r"""
#include <cstdint>
#include "nami_qcom_pcie_hw.h"
#include "nami_qcom_mhi_proto.h"

int main() {
	struct qcom_pcie_atu_desc desc{};
	if (qcom_pcie_compute_atu_desc(1u, DWC_ATU_TYPE_CFG0, 0x60100000ULL,
	        DWC_ATU_BDF_TARGET(1u, 0u), 0x10000ULL, true, &desc) != 0) {
		return 1;
	}
	const auto *chip = qcom_mhi_find_chip_cfg(QCOM_MHI_PCI_VENDOR_ID, QCOM_MHI_PCI_DEV_WCN6855);
	return (chip != nullptr && sizeof(mhi_chan_ctxt) == 64u) ? 0 : 2;
}
"""


class TestSys77Stage1(unittest.TestCase):
    def test_c11_sm8250_profile_registration_and_lookup(self):
        cc = shutil.which("clang") or shutil.which("cc") or shutil.which("gcc")
        if not cc:
            self.skipTest("no host C compiler")
        with tempfile.TemporaryDirectory(prefix="sys77-sm8250-") as td:
            src = Path(td) / "test_sm8250.c"
            exe = Path(td) / "test_sm8250"
            src.write_text(SM8250_PROFILE_TEST_C, encoding="utf-8")
            cmd = [
                cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                f"-I{CORE_DIR}", f"-I{QCOM_DIR}",
                str(CORE_DIR / "nami_profile.c"),
                str(SM8250_DIR / "src" / "nami_qcom_sm8250_profile.c"),
                str(src), "-o", str(exe),
            ]
            r = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, f"compile failed:\n{r.stderr}")
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, f"run failed:\n{run.stdout}\n{run.stderr}")
            self.assertIn("SYS-77 SM8250 PROFILE C11 PASS", run.stdout)

    def test_c11_qcom_pcie_dwc_fdt_iatu_and_mock_mmio(self):
        cc = shutil.which("clang") or shutil.which("cc") or shutil.which("gcc")
        if not cc:
            self.skipTest("no host C compiler")
        blob = _build_sm8250_pcie_fdt()
        arr_c = (
            "#include <stddef.h>\n#include <stdint.h>\n"
            f"const uint8_t g_test_fdt[] = {{ {', '.join(str(b) for b in blob)} }};\n"
            f"const size_t g_test_fdt_len = {len(blob)}u;\n"
        )
        with tempfile.TemporaryDirectory(prefix="sys77-pcie-") as td:
            fdt_c = Path(td) / "fdt_blob.c"
            src = Path(td) / "test_pcie_dwc.c"
            exe = Path(td) / "test_pcie_dwc"
            fdt_c.write_text(arr_c, encoding="utf-8")
            src.write_text(PCIE_DWC_TEST_C, encoding="utf-8")
            cmd = [
                cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                f"-I{CORE_DIR}", f"-I{PCIE_DIR / 'src'}",
                str(CORE_DIR / "nami_fdt.c"),
                str(fdt_c), str(src), "-o", str(exe),
            ]
            r = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, f"compile failed:\n{r.stderr}")
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, f"run failed:\n{run.stdout}\n{run.stderr}")
            self.assertIn("SYS-77 PCIE DWC C11 PASS", run.stdout)

    def test_c11_qcom_mhi_wire_structs_rings_and_matching(self):
        cc = shutil.which("clang") or shutil.which("cc") or shutil.which("gcc")
        if not cc:
            self.skipTest("no host C compiler")
        with tempfile.TemporaryDirectory(prefix="sys77-mhi-") as td:
            src = Path(td) / "test_mhi.c"
            exe = Path(td) / "test_mhi"
            src.write_text(MHI_PROTO_TEST_C, encoding="utf-8")
            cmd = [
                cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                f"-I{CORE_DIR}", f"-I{MHI_DIR / 'src'}",
                str(CORE_DIR / "nami_pcie.c"),
                str(src), "-o", str(exe),
            ]
            r = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, f"compile failed:\n{r.stderr}")
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, f"run failed:\n{run.stdout}\n{run.stderr}")
            self.assertIn("SYS-77 MHI PROTO C11 PASS", run.stdout)

    def test_cpp20_pcie_and_mhi_headers_compile(self):
        cxx = shutil.which("clang++") or shutil.which("c++") or shutil.which("g++")
        if not cxx:
            self.skipTest("no host C++ compiler")
        with tempfile.TemporaryDirectory(prefix="sys77-cpp20-") as td:
            src = Path(td) / "test_cpp20.cpp"
            exe = Path(td) / "test_cpp20"
            src.write_text(CPP20_HEADERS_TEST, encoding="utf-8")
            cmd = [
                cxx, "-std=gnu++20", "-Wall", "-Wextra", "-Werror",
                f"-I{CORE_DIR}", f"-I{PCIE_DIR / 'src'}", f"-I{MHI_DIR / 'src'}",
                str(src), "-o", str(exe),
            ]
            r = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, f"C++20 compile failed:\n{r.stderr}")
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, f"C++20 run failed:\n{run.stdout}\n{run.stderr}")

    def test_portable_kexts_build_with_exported_sdk_and_strict_prelink(self):
        """Build all 3 new kexts against exported nami-kext-sdk & strict-prelink onto base kernel."""
        try:
            mk_kext.find_toolchain()
        except FileNotFoundError:
            self.skipTest("XNU cross-toolchain not installed")
        if not mk_kext.default_xnu_sdk().is_dir():
            self.skipTest("xnu-sdk not built")

        with tempfile.TemporaryDirectory(prefix="sys77-sdk-build-") as td:
            tmp = Path(td)
            sdk_dir = tmp / "nami-kext-sdk"
            manifest = mk_kext.export_nami_kext_sdk(sdk_dir, repo_root=REPO_ROOT)
            self.assertEqual(manifest["kpi_abi_version"], 2)

            built: list[Path] = []
            for kdir in (SM8250_DIR, PCIE_DIR, MHI_DIR):
                toml_path = kdir / "kext.toml"
                tinfo = mk_kext.load_kext_toml(toml_path, sdk_dir=sdk_dir, repo_root=REPO_ROOT)
                self.assertEqual(tinfo["class"], "portable")
                self.assertEqual(tinfo["kpi_abi_version"], 2)
                self.assertEqual(tinfo["version"], "2.0.0")
                self.assertFalse(tinfo["in_tree"])

                out_kext = tmp / f"{tinfo['name']}.kext"
                info = mk_kext.compile_kext(
                    tinfo["sources"],
                    out_kext,
                    sdk_dir=sdk_dir,
                    bundle_meta=(tinfo["name"], tinfo["version"]),
                    kext_class="portable",
                    in_tree=False,
                    check_meta=True,
                    check_kpi=True,
                )
                meta = info["meta"]
                self.assertEqual(meta["name"], tinfo["name"])
                self.assertEqual(meta["version"], "2.0.0")
                self.assertEqual(meta["kpi_abi_version"], 2)
                self.assertEqual(meta["class"], "portable")
                self.assertIsNone(meta["kernel_uuid"])

                # Zero QcomSoC / peer imports and zero private FROM_MACROS
                undefs = set(meta["undef_symbols"])
                for bad_pfx in ("_nami_geni_", "_nami_tlmm_", "_nami_spmi_", "_sweet_", "_lck_mtx_startup_init", "_sysctl_register_oid_early"):
                    bad = [s for s in undefs if s.startswith(bad_pfx)]
                    self.assertEqual(bad, [], f"{tinfo['name']} has forbidden import(s): {bad}")
                built.append(out_kext)

            if DEFAULT_NODRIVERS_KERNEL.is_file():
                cmd = [
                    sys.executable,
                    str(TOOLS_DIR / "nami-kext-link.py"),
                    "check",
                    "--strict",
                    "--kernel",
                    str(DEFAULT_NODRIVERS_KERNEL),
                    *(str(p) for p in built),
                ]
                res = subprocess.run(cmd, capture_output=True, text=True)
                self.assertEqual(res.returncode, 0, f"strict prelink check failed:\n{res.stdout}\n{res.stderr}")
                for name in ("QcomSM8250Profile@2.0.0", "QcomPCIeDWC@2.0.0", "QcomMHI@2.0.0"):
                    self.assertIn(name, res.stdout)


if __name__ == "__main__":
    unittest.main()
