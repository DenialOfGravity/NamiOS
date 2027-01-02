#!/usr/bin/env python3
"""Host unit & kext integration tests for SYS-78 Phase 2:
  1. ExynosSysMMU@2.0.0: FDT parsing (GS201 DPU/MFC/PCIe/CSIS/ASOC), 36-bit PA
     2-level FLPD/SLPD + LPAE descriptor math, alignment & bounds validation,
     fault decoding, mock MMIO enable/disable/TLB-flush/fault-poll, and
     end-to-end core/nami_iommu.c registration/lookup under ASan+UBSan.
  2. ExynosPCIeDWC@2.0.0: FDT parsing (GS201 Modem 5300 RC0 & BCM4389 Wi-Fi RC1),
     iATU v2 unrolled & legacy viewport math, LTSSM state decoding & link-up
     polling, BDF/ECAM routing, mock MMIO config read/write & ELBI LTSSM re-arm,
     and end-to-end core/nami_pcie.c RC registration + endpoint matching under
     ASan+UBSan.
  3. C++20 header cleanliness for exynos_sysmmu_hw.h & exynos_pcie_hw.h.
  4. Portable KPI ABI v2 manifests, cheetah 9-kext device build, xnu_init == 0 B,
     zero peer-import mismatches, and strict prelink against base XNU.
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

SYSMMU_DIR = REPO_ROOT / "kexts" / "soc" / "exynos" / "ExynosSysMMU"
PCIE_DIR = REPO_ROOT / "kexts" / "soc" / "exynos" / "ExynosPCIeDWC"

_XNU_NODRIVERS_DIR = Path(
    os.environ.get("NAMI_XNU_BUILD_DIR")
    or (Path.home() / "redfin27-build" / "work" / "xnu-nodrivers")
)


def _find_nodrivers_kernel() -> Path | None:
    kdir = _XNU_NODRIVERS_DIR / "dst" / "System" / "Library" / "Kernels"
    for name in ("kernel.release.nami", "kernel.development.nami"):
        p = kdir / name
        if p.is_file():
            return p
    return None


def _load_mod(name: str, path: Path):
    if name in sys.modules:
        return sys.modules[name]
    spec = importlib.util.spec_from_file_location(name, str(path))
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


mk_kext = _load_mod("mk_nami_kext_sys78p2", TOOLS_DIR / "mk-nami-kext.py")
nkl = _load_mod("nami_kext_link_sys78p2", TOOLS_DIR / "nami-kext-link.py")
bdk = _load_mod("build_device_kexts_sys78p2", TOOLS_DIR / "build-device-kexts.py")


# ---------------------------------------------------------------------------
# Minimal big-endian FDT builder (faithful to GS201 cheetah_mp_merged.dts)
# ---------------------------------------------------------------------------

FDT_MAGIC = 0xD00DFEED
FDT_BEGIN_NODE = 1
FDT_END_NODE = 2
FDT_PROP = 3
FDT_END = 9


def _align4(buf: bytearray) -> None:
    while len(buf) & 3:
        buf.append(0)


def _build_gs201_test_fdt() -> bytes:
    """Build a GS201-faithful FDT with SysMMU v8, PCIe SysMMU, GPIO, and PCIe0/1."""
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

    # GS201 root uses #address-cells = 2, #size-cells = 1 (verified on cheetah_mp_merged.dts)
    begin_node("")
    prop("#address-cells", u32s(2))
    prop("#size-cells", u32s(1))
    prop("compatible", strlist("google,GS201 CHEETAH", "google,GS201"))

    # GICv3 phandle = 0x01
    begin_node("interrupt-controller@10400000")
    prop("compatible", strlist("arm,gic-v3"))
    prop("phandle", u32s(0x01))
    prop("#interrupt-cells", u32s(3))
    prop("#address-cells", u32s(0))
    prop("interrupt-controller", b"")
    end_node()

    # Mock pinctrl GPIO banks for PCIe0/1 PERST# (phandles 0x164, 0x167)
    for name, ph in (("gph0@11840000", 0x164), ("gph2@14440000", 0x167)):
        begin_node(name)
        prop("compatible", strlist("samsung,exynos-pinctrl"))
        prop("phandle", u32s(ph))
        prop("#gpio-cells", u32s(2))
        end_node()

    # SysMMU v8 nodes (GS201 DPU, MFC0, CSIS0, ASOC, TPU)
    sysmmu_nodes = [
        ("sysmmu@1C100000", "samsung,sysmmu-v8", 0x1C100000, 0x10000, 0x118, 0x0F, "DPU L0/L1", 0x4B, None),
        ("sysmmu@1C870000", "samsung,sysmmu-v8", 0x1C870000, 0x10000, 0x1FB, 0x0F, "MFC0", 0x16E, None),
        ("sysmmu@1A510000", "samsung,sysmmu-v8", 0x1A510000, 0x10000, 0xDC, 0x0F, "CSIS0", 0x103, None),
        ("sysmmu@1A090000", "samsung,sysmmu-v8", 0x1A090000, 0x10000, 0x76, 0x0F, "ASOC", 0x5C, None),
        ("sysmmu@1CC40000", "samsung,sysmmu-v8", 0x1CC40000, 0x10000, 0x2E5, 0x0F, "TPU", 0xC0, None),
        ("sysmmu@11860000", "samsung,pcie-sysmmu", 0x11860000, 0x10000, 0x196, 0x0F, "PCIe_CH0", 0x2B5, 0),
        ("sysmmu@145C0000", "samsung,pcie-sysmmu", 0x145C0000, 0x10000, 0x1BE, 0x0F, "PCIe_CH1", 0x2B7, 1),
    ]
    for node_name, compat, pa, sz, spi, qos, port, ph, vid in sysmmu_nodes:
        begin_node(node_name)
        prop("compatible", strlist(compat))
        prop("status", strlist("okay"))
        prop("reg", u32s(0, pa, sz))
        prop("interrupts", u32s(0, spi, 4))
        prop("qos", u32s(qos))
        prop("port-name", strlist(port))
        prop("phandle", u32s(ph))
        prop("#iommu-cells", u32s(0))
        if vid is not None:
            prop("pcie-vid-num", u32s(vid))
        end_node()

    # PCIe0 Root Complex: Exynos Modem 5300 (Gen3 x2, coherent)
    begin_node("pcie@11920000")
    prop("compatible", strlist("samsung,exynos-pcie-rc"))
    prop("status", strlist("okay"))
    prop("phandle", u32s(0x2B4))
    prop("#address-cells", u32s(3))
    prop("#size-cells", u32s(2))
    prop("reg-names", strlist("elbi", "phy", "sysreg", "dbi", "pcs", "config", "ia"))
    prop(
        "reg",
        u32s(
            0, 0x11920000, 0x2000,    # elbi
            0, 0x11950000, 0x2000,    # phy
            0, 0x11820000, 0x2000,    # sysreg
            0, 0x11C00000, 0x301000,  # dbi (unrolled iATU v2 at +0x300000)
            0, 0x11940000, 0x1000,    # pcs
            0, 0x40FFE000, 0x2000,    # config
            0, 0x11900000, 0x1000,    # ia
        ),
    )
    prop("interrupts", u32s(0, 0x184, 4))
    prop("ranges", u32s(0x82000000, 0, 0x14E00000, 0, 0x40000000, 0, 0xFF0000))
    prop("gpios", u32s(0x164, 0, 1))
    prop("ch-num", u32s(0))
    prop("ep-device-type", u32s(4))
    prop("max-link-speed", u32s(3))
    prop("num-lanes", u32s(2))
    prop("ip-ver", u32s(0x984500))
    prop("pmu-offset", u32s(0x3EC0))
    prop("use-cache-coherency", strlist("true"))
    end_node()

    # PCIe1 Root Complex: Broadcom BCM4389 Wi-Fi 6E (Gen2 x1, non-coherent)
    begin_node("pcie@14520000")
    prop("compatible", strlist("samsung,exynos-pcie-rc"))
    prop("status", strlist("okay"))
    prop("phandle", u32s(0x2B6))
    prop("#address-cells", u32s(3))
    prop("#size-cells", u32s(2))
    prop("reg-names", strlist("elbi", "phy", "sysreg", "dbi", "pcs", "config", "ia"))
    prop(
        "reg",
        u32s(
            0, 0x14520000, 0x2000,    # elbi
            0, 0x14550000, 0x2000,    # phy
            0, 0x14420000, 0x2000,    # sysreg
            0, 0x14800000, 0x301000,  # dbi
            0, 0x14540000, 0x1000,    # pcs
            0, 0x60FFE000, 0x2000,    # config
            0, 0x14500000, 0x1000,    # ia
        ),
    )
    prop("interrupts", u32s(0, 0x1AC, 4))
    prop("interrupt-map-mask", u32s(0, 0, 0, 0))
    prop("interrupt-map", u32s(0, 0, 0, 0, 0x01, 0, 0x1AC, 4))
    prop("ranges", u32s(0x82000000, 0, 0x60000000, 0, 0x60000000, 0, 0xFF0000))
    prop("gpios", u32s(0x167, 0, 1))
    prop("ch-num", u32s(1))
    prop("ep-device-type", u32s(1))
    prop("max-link-speed", u32s(2))
    prop("num-lanes", u32s(1))
    prop("ip-ver", u32s(0x984500))
    prop("pmu-offset", u32s(0x3EC4))
    prop("use-cache-coherency", strlist("false"))
    end_node()

    end_node()
    struct_buf.extend(struct.pack(">I", FDT_END))

    hdr_size = 40
    mem_rsv = b"\x00" * 16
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
        17,
        16,
        0,
        len(strings),
        len(struct_buf),
    )
    return header + mem_rsv + bytes(struct_buf) + bytes(strings)


SYSMMU_TEST_C = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nami_abi.h"
#include "nami_fdt.h"
#include "nami_iommu.h"
#include "exynos_sysmmu_hw.h"

extern const uint8_t g_gs201_fdt[];
extern const size_t  g_gs201_fdt_len;

struct mock_sysmmu {
	uint32_t regs[0x9000 / 4];
	uint32_t flushes_all;
	uint32_t flushes_entry;
	uint32_t flushes_range;
	uint32_t last_flush_start;
	uint32_t last_flush_end;
	uint32_t int_clears;
	uint32_t delays;
};

static uint32_t mock_rd32(void *ctx, uint32_t off) {
	struct mock_sysmmu *m = (struct mock_sysmmu *)ctx;
	assert((off & 3u) == 0u && off < sizeof(m->regs));
	return m->regs[off / 4u];
}

static void mock_wr32(void *ctx, uint32_t off, uint32_t val) {
	struct mock_sysmmu *m = (struct mock_sysmmu *)ctx;
	assert((off & 3u) == 0u && off < sizeof(m->regs));
	if (off == EXYNOS_SYSMMU_FLUSHTLB && val == EXYNOS_SYSMMU_FLUSH_ALL_CMD) {
		m->flushes_all++;
	} else if (off == EXYNOS_SYSMMU_FLUSH_ENTRY) {
		m->flushes_entry++;
		m->last_flush_start = val;
	} else if (off == EXYNOS_SYSMMU_FLUSH_RANGE_START) {
		m->last_flush_start = val;
	} else if (off == EXYNOS_SYSMMU_FLUSH_RANGE_END) {
		m->last_flush_end = val;
	} else if (off == EXYNOS_SYSMMU_FLUSH_RANGE && val == EXYNOS_SYSMMU_FLUSH_ALL_CMD) {
		m->flushes_range++;
	} else if (off == EXYNOS_SYSMMU_INT_CLEAR) {
		m->int_clears++;
		m->regs[EXYNOS_SYSMMU_INT_STATUS / 4u] &= ~val;
	}
	m->regs[off / 4u] = val;
}

static void mock_delay_us(void *ctx, uint32_t us) {
	(void)us;
	((struct mock_sysmmu *)ctx)->delays++;
}

static const struct exynos_sysmmu_io_ops g_mock_io = {
	.rd32     = mock_rd32,
	.wr32     = mock_wr32,
	.delay_us = mock_delay_us,
};

struct mock_dom_ctx {
	struct exynos_sysmmu_hw hw;
	bool                    active;
	uint64_t                flpd_pa;
	uint32_t                faults;
	uint32_t                last_fsr;
	uint32_t                last_sid;
	uint64_t                last_far;
};

static int mock_iommu_enable(void *ctx) {
	struct mock_dom_ctx *d = (struct mock_dom_ctx *)ctx;
	int rc = exynos_sysmmu_hw_enable(&d->hw, d->flpd_pa);
	if (rc == 0) d->active = true;
	return rc;
}

static int mock_iommu_disable(void *ctx) {
	struct mock_dom_ctx *d = (struct mock_dom_ctx *)ctx;
	int rc = exynos_sysmmu_hw_disable(&d->hw);
	if (rc == 0) d->active = false;
	return rc;
}

static bool mock_iommu_active(void *ctx) {
	return ((struct mock_dom_ctx *)ctx)->active;
}

static int mock_iommu_get_status(void *ctx, struct nami_iommu_status *out) {
	struct mock_dom_ctx *d = (struct mock_dom_ctx *)ctx;
	struct exynos_sysmmu_fault flt;
	if (exynos_sysmmu_hw_poll_fault(&d->hw, &flt)) {
		d->faults++;
		d->last_fsr = flt.int_status;
		d->last_sid = flt.axid;
		d->last_far = flt.fault_va;
	}
	out->active = d->active;
	out->context_id = d->hw.info.vid;
	out->faults = d->faults;
	out->last_fsr = d->last_fsr;
	out->last_sid = d->last_sid;
	out->last_far = d->last_far;
	return 0;
}

int main(void) {
	/* 1. 36-bit PA 2-level short-descriptor encoding & alignment checks */
	uint64_t hi_dram_pa = 0x880012000ULL; /* inside cheetah 10 GiB high DRAM */
	uint32_t sp_rw = exynos_sysmmu_make_lv2_spage(hi_dram_pa, NAMI_IOMMU_PROT_RW | NAMI_IOMMU_PROT_COHERENT);
	assert(sp_rw != 0u);
	assert((sp_rw & EXYNOS_PTE_TYPE_MASK) == EXYNOS_LV2_SPAGE);
	assert((sp_rw & EXYNOS_PTE_ATTR_SHAREABLE) != 0u);
	assert((sp_rw & EXYNOS_PTE_ATTR_CACHEABLE) != 0u);
	assert((sp_rw & EXYNOS_PTE_ATTR_WRITE) != 0u);
	assert((sp_rw & EXYNOS_PTE_ATTR_RO) == 0u);
	assert(exynos_sysmmu_lv2_spage_pa(sp_rw) == hi_dram_pa);

	uint32_t sp_ro = exynos_sysmmu_make_lv2_spage(0xFFFFFF000ULL, NAMI_IOMMU_PROT_READ);
	assert(sp_ro != 0u);
	assert((sp_ro & EXYNOS_PTE_ATTR_RO) != 0u);
	assert((sp_ro & EXYNOS_PTE_ATTR_WRITE) == 0u);
	assert(exynos_sysmmu_lv2_spage_pa(sp_ro) == 0xFFFFFF000ULL);

	/* Unaligned & >36-bit PA must be rejected */
	assert(exynos_sysmmu_make_lv2_spage(0x880012100ULL, NAMI_IOMMU_PROT_RW) == 0u);
	assert(exynos_sysmmu_make_lv2_spage(1ULL << 36, NAMI_IOMMU_PROT_RW) == 0u);
	assert(exynos_sysmmu_lv2_spage_pa(0u) == 0ULL);

	/* L1 FLPD page-table pointer (1 KiB alignment, 36-bit PA) */
	uint64_t slpd_pa = 0x900004400ULL;
	uint32_t lv1_pt = exynos_sysmmu_make_lv1_page(slpd_pa);
	assert(lv1_pt != 0u && (lv1_pt & EXYNOS_PTE_TYPE_MASK) == EXYNOS_LV1_PAGE);
	assert(exynos_sysmmu_lv1_page_pa(lv1_pt) == slpd_pa);
	assert(exynos_sysmmu_make_lv1_page(slpd_pa + 0x200ULL) == 0u);
	assert(exynos_sysmmu_make_lv1_page(1ULL << 36) == 0u);

	/* L1 1 MiB section & L2 64 KiB large page */
	uint64_t sect_pa = 0x890100000ULL;
	uint32_t lv1_sec = exynos_sysmmu_make_lv1_section(sect_pa, NAMI_IOMMU_PROT_RW);
	assert(lv1_sec != 0u && exynos_sysmmu_lv1_section_pa(lv1_sec) == sect_pa);
	assert(exynos_sysmmu_make_lv1_section(sect_pa + 0x1000ULL, NAMI_IOMMU_PROT_RW) == 0u);

	uint64_t lp_pa = 0xA0EC00000ULL;
	uint32_t lv2_lp = exynos_sysmmu_make_lv2_lpage(lp_pa, NAMI_IOMMU_PROT_RW);
	assert(lv2_lp != 0u && exynos_sysmmu_lv2_lpage_pa(lv2_lp) == lp_pa);
	assert(exynos_sysmmu_make_lv2_lpage(lp_pa + 0x1000ULL, NAMI_IOMMU_PROT_RW) == 0u);

	/* PT_BASE_PPN 16 KiB alignment & PPN calculation */
	uint32_t ppn = 0u;
	assert(exynos_sysmmu_pt_base_ppn(0x880004000ULL, &ppn) && ppn == 0x880004u);
	assert(!exynos_sysmmu_pt_base_ppn(0x880001000ULL, &ppn));
	assert(!exynos_sysmmu_pt_base_ppn(1ULL << 36, &ppn));

	/* ARM64 LPAE leaf round-trip */
	uint64_t lpae = exynos_sysmmu_make_lpae_page(0x880012000ULL, NAMI_IOMMU_PROT_READ);
	assert(lpae != 0ULL && exynos_sysmmu_lpae_page_pa(lpae) == 0x880012000ULL);
	assert((lpae & EXYNOS_LPAE_ATTR_AP_RO) != 0ULL);
	assert(exynos_sysmmu_make_lpae_page(0x880012004ULL, NAMI_IOMMU_PROT_RW) == 0ULL);

	/* IOVA indexing, validation & display-surface slot geometry */
	assert(exynos_sysmmu_lv1_index(0x40203000ULL) == 0x402u);
	assert(exynos_sysmmu_lv2_index(0x40203000ULL) == 0x03u);
	assert(exynos_sysmmu_iova_valid(0x10000000ULL, 0x20000ULL));
	assert(!exynos_sysmmu_iova_valid(0x00001000ULL, 0x1000ULL)); /* below IOVA_MIN */
	assert(!exynos_sysmmu_iova_valid(0x10000100ULL, 0x1000ULL)); /* unaligned */
	assert(!exynos_sysmmu_iova_valid(0xEFFF0000ULL, 0x20000ULL)); /* past IOVA_MAX */
	assert(exynos_sysmmu_slot_iova(0u) == 0x40000000ULL);
	assert(exynos_sysmmu_slot_iova(1u) == 0x42000000ULL);
	assert(exynos_sysmmu_slot_iova(EXYNOS_SYSMMU_SLOTS) == 0ULL);

	/* 2. FDT discovery & domain-kind classification on GS201 FDT */
	nami_fdt_reset();
	assert(nami_fdt_init_blob(g_gs201_fdt, g_gs201_fdt_len));

	struct exynos_sysmmu_fdt_info dpu_info, mfc_info, pcie0_info, csis_info, asoc_info, tpu_info;
	nami_fdt_node_t n = nami_fdt_find_path("/sysmmu@1C100000");
	assert(n != NAMI_FDT_NODE_INVALID && exynos_sysmmu_parse_fdt_node(n, "samsung,sysmmu-v8", &dpu_info));
	assert(dpu_info.reg_pa == 0x1C100000ULL && dpu_info.reg_size == 0x10000ULL);
	assert(dpu_info.has_irq && dpu_info.irq_intid == 32u + 0x118u);
	assert(dpu_info.phandle == 0x4Bu && dpu_info.has_qos && dpu_info.qos == 15u);
	assert(dpu_info.domain_kind == NAMI_IOMMU_DOMAIN_DISPLAY);

	n = nami_fdt_find_path("/sysmmu@1C870000");
	assert(exynos_sysmmu_parse_fdt_node(n, "samsung,sysmmu-v8", &mfc_info));
	assert(mfc_info.domain_kind == NAMI_IOMMU_DOMAIN_VIDEO && mfc_info.irq_intid == 32u + 0x1FBu);

	n = nami_fdt_find_path("/sysmmu@1A510000");
	assert(exynos_sysmmu_parse_fdt_node(n, "samsung,sysmmu-v8", &csis_info));
	assert(csis_info.domain_kind == NAMI_IOMMU_DOMAIN_CAMERA);

	n = nami_fdt_find_path("/sysmmu@1A090000");
	assert(exynos_sysmmu_parse_fdt_node(n, "samsung,sysmmu-v8", &asoc_info));
	assert(asoc_info.domain_kind == NAMI_IOMMU_DOMAIN_AUDIO);

	n = nami_fdt_find_path("/sysmmu@1CC40000");
	assert(exynos_sysmmu_parse_fdt_node(n, "samsung,sysmmu-v8", &tpu_info));
	assert(tpu_info.domain_kind == NAMI_IOMMU_DOMAIN_GENERIC);

	n = nami_fdt_find_path("/sysmmu@11860000");
	assert(exynos_sysmmu_parse_fdt_node(n, "samsung,pcie-sysmmu", &pcie0_info));
	assert(pcie0_info.domain_kind == NAMI_IOMMU_DOMAIN_PCIE && pcie0_info.is_pcie && pcie0_info.vid == 0u);
	assert(pcie0_info.irq_intid == 32u + 0x196u);

	/* 3. Mock MMIO register state machine + fault decoding */
	struct mock_sysmmu mock;
	memset(&mock, 0, sizeof(mock));
	mock.regs[EXYNOS_SYSMMU_STATUS / 4u] = EXYNOS_SYSMMU_STATUS_IDLE;
	mock.regs[EXYNOS_SYSMMU_VERSION / 4u] = (8u << 28) | (1u << 21) | (2u << 12);

	struct mock_dom_ctx dctx;
	memset(&dctx, 0, sizeof(dctx));
	dctx.hw.info = dpu_info;
	dctx.hw.io = &g_mock_io;
	dctx.hw.io_ctx = &mock;
	dctx.flpd_pa = 0x880004000ULL;

	uint32_t ver = exynos_sysmmu_hw_probe_version(&dctx.hw);
	assert(EXYNOS_SYSMMU_VER_MAJOR(ver) == 8u && EXYNOS_SYSMMU_VER_MINOR(ver) == 1u &&
	       EXYNOS_SYSMMU_VER_REV(ver) == 2u);
	assert(!exynos_sysmmu_hw_is_enabled(&dctx.hw));

	/* 4. End-to-end core/nami_iommu.c registration, enable, TLB flush, fault, disable */
	nami_iommu_reset_for_test();
	static const struct nami_iommu_ops ops = {
		NAMI_OPS_INIT(NAMI_IOMMU_OPS_ABI_VERSION, struct nami_iommu_ops),
		.name       = "exynos-sysmmu-v8",
		.enable     = mock_iommu_enable,
		.disable    = mock_iommu_disable,
		.active     = mock_iommu_active,
		.get_status = mock_iommu_get_status,
	};
	assert(nami_iommu_register_domain(&ops, &dctx, dpu_info.domain_kind,
	    "exynos-DPU L0/L1", dpu_info.reg_pa, dpu_info.phandle) == 0);

	nami_iommu_domain_t *dom = nami_iommu_find(NAMI_IOMMU_DOMAIN_DISPLAY);
	assert(dom != NULL);
	assert(nami_iommu_find_by_pa(0x1C100000ULL) == dom);
	assert(nami_iommu_find_by_phandle(0x4Bu) == dom);
	assert(strcmp(nami_iommu_domain_name(dom), "exynos-DPU L0/L1") == 0);
	assert(!nami_iommu_active(dom));

	assert(nami_iommu_enable(dom) == 0);
	assert(nami_iommu_active(dom));
	assert(exynos_sysmmu_hw_is_enabled(&dctx.hw));
	assert(mock.regs[EXYNOS_SYSMMU_PT_BASE_PPN / 4u] == 0x880004u);
	assert((mock.regs[EXYNOS_SYSMMU_CFG / 4u] & EXYNOS_SYSMMU_CFG_QOS_OVERRIDE) != 0u);
	assert((mock.regs[EXYNOS_SYSMMU_CFG / 4u] & EXYNOS_SYSMMU_CFG_FLPDCACHE) != 0u);
	assert(mock.flushes_all == 1u);

	/* Single-page and range TLB invalidation */
	exynos_sysmmu_hw_tlb_flush_range(&dctx.hw, 0x40001000ULL, 0x1000ULL);
	assert(mock.flushes_entry == 1u && mock.last_flush_start == 0x40001000u);
	exynos_sysmmu_hw_tlb_flush_range(&dctx.hw, 0x40000000ULL, 0x10000ULL);
	assert(mock.flushes_range == 1u && mock.last_flush_start == 0x40000000u &&
	       mock.last_flush_end == 0x4000F000u);

	/* Inject an AW write page fault and verify telemetry decoding + INT_CLEAR */
	mock.regs[EXYNOS_SYSMMU_INT_STATUS / 4u] = EXYNOS_SYSMMU_INT_AW_PAGE_FAULT;
	mock.regs[EXYNOS_SYSMMU_FAULT_AW_VA / 4u] = 0x40123000u;
	mock.regs[EXYNOS_SYSMMU_FAULT_AW_INFO / 4u] =
	    EXYNOS_SYSMMU_FINFO_RW_WRITE | (EXYNOS_SYSMMU_FAULT_AW_ACCESS << EXYNOS_SYSMMU_FINFO_TYPE_SHIFT) | 0x0042u;

	struct nami_iommu_status st;
	assert(nami_iommu_get_status(dom, &st) == 0);
	assert(st.active && st.faults == 1u && st.last_far == 0x40123000ULL && st.last_sid == 0x42u);
	assert(st.last_fsr == EXYNOS_SYSMMU_INT_AW_PAGE_FAULT);
	assert(mock.int_clears >= 2u);
	assert(mock.regs[EXYNOS_SYSMMU_INT_STATUS / 4u] == 0u);
	assert(strcmp(exynos_sysmmu_fault_type_name(EXYNOS_SYSMMU_FAULT_AW_ACCESS), "AW_ACCESS") == 0);

	/* Disable transitions cleanly back to bypass */
	assert(nami_iommu_disable(dom) == 0);
	assert(!nami_iommu_active(dom) && !exynos_sysmmu_hw_is_enabled(&dctx.hw));

	printf("SYS-78 EXYNOS SYSMMU C11 PASS\n");
	return 0;
}
"""


PCIE_TEST_C = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nami_abi.h"
#include "nami_fdt.h"
#include "nami_pcie.h"
#include "exynos_pcie_hw.h"

extern const uint8_t g_gs201_fdt[];
extern const size_t  g_gs201_fdt_len;

struct mock_exynos_pcie {
	uint8_t  elbi[0x200];
	uint8_t  dbi[0x1000];
	uint8_t  cfg_ep[0x1000];
	uint32_t atu_unr[4][16];
	uint32_t atu_leg_vp;
	uint32_t atu_leg[4][8];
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
	struct mock_exynos_pcie *m = (struct mock_exynos_pcie *)ctx;
	if (space == EXYNOS_PCIE_SPACE_DBI) {
		if (off >= EXYNOS_DWC_ATU_DEFAULT_OFFSET) {
			uint32_t rel = off - EXYNOS_DWC_ATU_DEFAULT_OFFSET;
			uint32_t idx = rel / EXYNOS_DWC_ATU_UNR_STRIDE;
			uint32_t reg = (rel % EXYNOS_DWC_ATU_UNR_STRIDE) / 4u;
			assert(idx < 4u && reg < 16u);
			return m->atu_unr[idx][reg];
		}
		if (off == EXYNOS_DWC_IATU_VIEWPORT) return m->atu_leg_vp;
		if (off >= EXYNOS_DWC_IATU_CR1 && off <= EXYNOS_DWC_IATU_UPPER_TARGET) {
			uint32_t idx = m->atu_leg_vp & 3u;
			return m->atu_leg[idx][(off - EXYNOS_DWC_IATU_CR1) / 4u];
		}
		assert(off + 4u <= sizeof(m->dbi));
		return rd32_buf(m->dbi, off);
	}
	if (space == EXYNOS_PCIE_SPACE_ELBI) {
		assert(off + 4u <= sizeof(m->elbi));
		return rd32_buf(m->elbi, off);
	}
	if (space == EXYNOS_PCIE_SPACE_CFG) {
		assert(off + 4u <= sizeof(m->cfg_ep));
		return rd32_buf(m->cfg_ep, off);
	}
	return 0xFFFFFFFFu;
}

static void mock_wr32(void *ctx, uint32_t space, uint32_t off, uint32_t val) {
	struct mock_exynos_pcie *m = (struct mock_exynos_pcie *)ctx;
	if (space == EXYNOS_PCIE_SPACE_DBI) {
		if (off >= EXYNOS_DWC_ATU_DEFAULT_OFFSET) {
			uint32_t rel = off - EXYNOS_DWC_ATU_DEFAULT_OFFSET;
			uint32_t idx = rel / EXYNOS_DWC_ATU_UNR_STRIDE;
			uint32_t reg = (rel % EXYNOS_DWC_ATU_UNR_STRIDE) / 4u;
			assert(idx < 4u && reg < 16u);
			m->atu_unr[idx][reg] = val;
			return;
		}
		if (off == EXYNOS_DWC_IATU_VIEWPORT) {
			m->atu_leg_vp = val;
			return;
		}
		if (off >= EXYNOS_DWC_IATU_CR1 && off <= EXYNOS_DWC_IATU_UPPER_TARGET) {
			uint32_t idx = m->atu_leg_vp & 3u;
			m->atu_leg[idx][(off - EXYNOS_DWC_IATU_CR1) / 4u] = val;
			return;
		}
		assert(off + 4u <= sizeof(m->dbi));
		wr32_buf(m->dbi, off, val);
		return;
	}
	if (space == EXYNOS_PCIE_SPACE_ELBI) {
		assert(off + 4u <= sizeof(m->elbi));
		wr32_buf(m->elbi, off, val);
		return;
	}
	if (space == EXYNOS_PCIE_SPACE_CFG) {
		assert(off + 4u <= sizeof(m->cfg_ep));
		wr32_buf(m->cfg_ep, off, val);
		return;
	}
}

static void mock_delay_us(void *ctx, uint32_t us) {
	(void)us;
	((struct mock_exynos_pcie *)ctx)->delay_calls++;
}

static const struct exynos_pcie_io_ops g_mock_io = {
	.rd32     = mock_rd32,
	.wr32     = mock_wr32,
	.rd16     = NULL,
	.wr16     = NULL,
	.rd8      = NULL,
	.wr8      = NULL,
	.delay_us = mock_delay_us,
};

static int rc_cfg_read(void *ctx, uint8_t bus, uint8_t devfn, uint16_t reg, uint8_t width, uint32_t *val) {
	return exynos_pcie_cfg_read_hw((struct exynos_pcie_hw *)ctx, bus, devfn, reg, width, val);
}

static int rc_cfg_write(void *ctx, uint8_t bus, uint8_t devfn, uint16_t reg, uint8_t width, uint32_t val) {
	return exynos_pcie_cfg_write_hw((struct exynos_pcie_hw *)ctx, bus, devfn, reg, width, val);
}

static bool rc_link_up(void *ctx) {
	return exynos_pcie_link_up_hw((struct exynos_pcie_hw *)ctx);
}

static uint32_t g_probed_wlan;
static uint32_t g_probed_modem;

static int test_ep_probe(nami_pcie_dev_t *dev, const struct nami_pcie_id *id) {
	(void)dev;
	if (id->driver_data == 1u) g_probed_wlan++;
	if (id->driver_data == 2u) g_probed_modem++;
	return 0;
}

int main(void) {
	/* 1. FDT parsing for both GS201 PCIe Root Complexes */
	nami_fdt_reset();
	assert(nami_fdt_init_blob(g_gs201_fdt, g_gs201_fdt_len));

	struct exynos_pcie_fdt_info rc0_info, rc1_info;
	nami_fdt_node_t n0 = nami_fdt_find_path("/pcie@11920000");
	nami_fdt_node_t n1 = nami_fdt_find_path("/pcie@14520000");
	assert(n0 != NAMI_FDT_NODE_INVALID && n1 != NAMI_FDT_NODE_INVALID);

	assert(exynos_pcie_parse_fdt_node(n0, "samsung,exynos-pcie-rc", 0u, &rc0_info));
	assert(rc0_info.elbi_pa == 0x11920000ULL && rc0_info.dbi_pa == 0x11C00000ULL &&
	       rc0_info.dbi_size == 0x301000ULL && rc0_info.cfg_pa == 0x40FFE000ULL &&
	       rc0_info.cfg_size == 0x2000ULL);
	assert(rc0_info.atu_unroll == true);
	assert(rc0_info.ch_num == 0u && rc0_info.rc_cfg.domain == 0u);
	assert(rc0_info.ep_device_type == EXYNOS_PCIE_EP_MODEM);
	assert(strcmp(exynos_pcie_ep_role_name(rc0_info.ep_device_type), "modem") == 0);
	assert(rc0_info.max_link_speed == 3u && rc0_info.num_lanes == 2u);
	assert(rc0_info.rc_cfg.dma_coherent == true);
	assert(rc0_info.rc_cfg.mmio32_bus_base == 0x14E00000ULL &&
	       rc0_info.rc_cfg.mmio32_cpu_base == 0x40000000ULL &&
	       rc0_info.rc_cfg.mmio32_size == 0xFF0000ULL);
	assert(rc0_info.has_perst_gpio && rc0_info.perst_ctrl_phandle == 0x164u);
	assert(rc0_info.has_irq && rc0_info.irq_intid == 32u + 0x184u);

	assert(exynos_pcie_parse_fdt_node(n1, "samsung,exynos-pcie-rc", 1u, &rc1_info));
	assert(rc1_info.elbi_pa == 0x14520000ULL && rc1_info.dbi_pa == 0x14800000ULL &&
	       rc1_info.cfg_pa == 0x60FFE000ULL);
	assert(rc1_info.ch_num == 1u && rc1_info.rc_cfg.domain == 1u);
	assert(rc1_info.ep_device_type == EXYNOS_PCIE_EP_WLAN);
	assert(strcmp(exynos_pcie_ep_role_name(rc1_info.ep_device_type), "wlan") == 0);
	assert(rc1_info.max_link_speed == 2u && rc1_info.num_lanes == 1u);
	assert(rc1_info.rc_cfg.dma_coherent == false);
	assert(rc1_info.rc_cfg.mmio32_bus_base == 0x60000000ULL &&
	       rc1_info.rc_cfg.mmio32_cpu_base == 0x60000000ULL &&
	       rc1_info.rc_cfg.mmio32_size == 0xFF0000ULL);
	assert(rc1_info.has_perst_gpio && rc1_info.perst_ctrl_phandle == 0x167u);
	assert(rc1_info.has_irq && rc1_info.irq_intid == 32u + 0x1ACu);

	/* 2. Pure iATU viewport math & LTSSM state names */
	struct exynos_pcie_atu_desc d;
	assert(exynos_pcie_compute_atu_desc(1u, EXYNOS_DWC_ATU_TYPE_CFG0, 0x60FFE000ULL,
	    EXYNOS_DWC_ATU_BDF_TARGET(1u, 0u), 0x2000ULL, true, &d) == 0);
	assert(d.unr_region_off == 0x200u);
	assert(d.lower_base == 0x60FFE000u && d.lower_limit == 0x60FFFFFFu);
	assert(d.lower_target == (1u << 24));
	assert(d.ctrl1 == EXYNOS_DWC_ATU_TYPE_CFG0 && d.ctrl2 == EXYNOS_DWC_ATU_CTRL2_ENABLE);

	/* >4 GiB boundary sets INCREASE_SIZE */
	assert(exynos_pcie_compute_atu_desc(2u, EXYNOS_DWC_ATU_TYPE_MEM, 0x0FFFFFF00ULL,
	    0x0FFFFFF00ULL, 0x20000000ULL, true, &d) == 0);
	assert(d.increase_region_size && (d.ctrl1 & EXYNOS_DWC_ATU_CTRL1_INCREASE_SIZE) != 0u);
	assert(d.upper_base == 0u && d.upper_limit == 1u);
	assert(exynos_pcie_compute_atu_desc(0u, EXYNOS_DWC_ATU_TYPE_MEM, 0x1000ULL, 0x1000ULL, 0ULL, true, &d) == EINVAL);

	assert(strcmp(exynos_pcie_ltssm_state_name(EXYNOS_LTSSM_DETECT_QUIET), "DETECT_QUIET") == 0);
	assert(strcmp(exynos_pcie_ltssm_state_name(EXYNOS_LTSSM_L0), "L0") == 0);
	assert(strcmp(exynos_pcie_ltssm_state_name(EXYNOS_LTSSM_L1_IDLE), "L1_IDLE") == 0);
	assert(strcmp(exynos_pcie_ltssm_state_name(EXYNOS_LTSSM_HOT_RESET), "HOT_RESET") == 0);

	/* 3. Mock MMIO link gating, MEM window setup, DBI/CFG0/CFG1 routing & legacy ATU */
	struct mock_exynos_pcie m0, m1;
	memset(&m0, 0, sizeof(m0));
	memset(&m1, 0, sizeof(m1));
	struct exynos_pcie_hw hw0, hw1;
	memset(&hw0, 0, sizeof(hw0));
	memset(&hw1, 0, sizeof(hw1));
	hw0.info = rc0_info; hw0.io = &g_mock_io; hw0.io_ctx = &m0;
	hw1.info = rc1_info; hw1.io = &g_mock_io; hw1.io_ctx = &m1;

	/* Link down when ELBI LTSSM_ENABLE is 0 */
	assert(!exynos_pcie_link_up_hw(&hw1));
	wr32_buf(m1.elbi, EXYNOS_ELBI_APP_LTSSM_ENABLE, EXYNOS_ELBI_LTSSM_ENABLE);
	wr32_buf(m1.dbi, EXYNOS_DWC_PORT_DEBUG1,
	    EXYNOS_DWC_PORT_DEBUG1_SMLH_LINK_UP | EXYNOS_DWC_PORT_DEBUG1_IN_TRAINING);
	assert(!exynos_pcie_link_up_hw(&hw1));
	wr32_buf(m1.dbi, EXYNOS_DWC_PORT_DEBUG1, EXYNOS_DWC_PORT_DEBUG1_SMLH_LINK_UP);
	wr32_buf(m1.dbi, EXYNOS_DWC_PORT_DEBUG0, EXYNOS_LTSSM_L0);
	wr32_buf(m1.elbi, EXYNOS_ELBI_RDLH_LINKUP, EXYNOS_ELBI_XMLH_LINKUP | EXYNOS_LTSSM_L0);
	assert(exynos_pcie_link_up_hw(&hw1));
	assert(exynos_pcie_ltssm_state_hw(&hw1) == EXYNOS_LTSSM_L0);

	/* Program MEM32 window for RC1 */
	assert(exynos_pcie_setup_mem_windows(&hw1) == 0);
	assert(m1.atu_unr[EXYNOS_DWC_ATU_REGION_MEM32][EXYNOS_DWC_ATU_UNR_LOWER_BASE / 4u] == 0x60000000u);
	assert(m1.atu_unr[EXYNOS_DWC_ATU_REGION_MEM32][EXYNOS_DWC_ATU_UNR_LOWER_LIMIT / 4u] == 0x60FEFFFFu);

	/* Root Port DBI read/write (bus 0, dev 0) + non-zero slot all-ones */
	wr32_buf(m1.dbi, NAMI_PCI_VENDOR_ID, (0xE501u << 16) | 0x144Du);
	m1.dbi[NAMI_PCI_HEADER_TYPE] = 0x01u; /* Type-1 PCI-to-PCI bridge */
	uint32_t v = 0u;
	assert(exynos_pcie_cfg_read_hw(&hw1, 0u, 0u, NAMI_PCI_VENDOR_ID, 4u, &v) == 0 && v == 0xE501144Du);
	assert(exynos_pcie_cfg_write_hw(&hw1, 0u, 0u, NAMI_PCI_COMMAND, 2u, 0x0006u) == 0);
	assert(exynos_pcie_cfg_read_hw(&hw1, 0u, 0u, NAMI_PCI_COMMAND, 2u, &v) == 0 && v == 0x0006u);
	assert(exynos_pcie_cfg_read_hw(&hw1, 0u, NAMI_PCI_DEVFN(1u, 0u), 0u, 4u, &v) == 0 && v == 0xFFFFFFFFu);

	/* Secondary bus (bus 1, dev 0): CFG0 iATU -> mock Broadcom BCM4389 (14e4:4441) */
	wr32_buf(m1.cfg_ep, NAMI_PCI_VENDOR_ID, (0x4441u << 16) | 0x14E4u);
	wr32_buf(m1.cfg_ep, NAMI_PCI_REVISION_ID, 0x02800001u);
	assert(exynos_pcie_cfg_read_hw(&hw1, 1u, 0u, NAMI_PCI_VENDOR_ID, 4u, &v) == 0 && v == 0x444114E4u);
	assert(m1.atu_unr[EXYNOS_DWC_ATU_REGION_CFG][EXYNOS_DWC_ATU_UNR_REGION_CTRL1 / 4u] == EXYNOS_DWC_ATU_TYPE_CFG0);
	assert(m1.atu_unr[EXYNOS_DWC_ATU_REGION_CFG][EXYNOS_DWC_ATU_UNR_LOWER_TARGET / 4u] == (1u << 24));
	assert(exynos_pcie_cfg_read_hw(&hw1, 1u, NAMI_PCI_DEVFN(2u, 0u), 0u, 4u, &v) == 0 && v == 0xFFFFFFFFu);

	/* Subordinate bus (bus 2, dev 3, func 1): CFG1 iATU */
	uint8_t b2_df = NAMI_PCI_DEVFN(3u, 1u);
	assert(exynos_pcie_cfg_read_hw(&hw1, 2u, b2_df, NAMI_PCI_VENDOR_ID, 4u, &v) == 0);
	assert(m1.atu_unr[EXYNOS_DWC_ATU_REGION_CFG][EXYNOS_DWC_ATU_UNR_REGION_CTRL1 / 4u] == EXYNOS_DWC_ATU_TYPE_CFG1);
	assert(m1.atu_unr[EXYNOS_DWC_ATU_REGION_CFG][EXYNOS_DWC_ATU_UNR_LOWER_TARGET / 4u] ==
	       (uint32_t)EXYNOS_DWC_ATU_BDF_TARGET(2u, b2_df));

	/* Legacy viewport mode */
	hw1.info.atu_unroll = false;
	hw1.cfg_atu_valid = false;
	assert(exynos_pcie_cfg_read_hw(&hw1, 1u, 0u, NAMI_PCI_VENDOR_ID, 4u, &v) == 0 && v == 0x444114E4u);
	assert(m1.atu_leg_vp == (EXYNOS_DWC_IATU_REGION_OUTBOUND | EXYNOS_DWC_ATU_REGION_CFG));
	assert(m1.atu_leg[EXYNOS_DWC_ATU_REGION_CFG][0] == EXYNOS_DWC_ATU_TYPE_CFG0);
	hw1.info.atu_unroll = true;
	hw1.cfg_atu_valid = false;

	/* ELBI LTSSM re-arm + link poll */
	assert(exynos_pcie_elbi_rearm_ltssm(&hw1) == 0);
	assert((rd32_buf(m1.elbi, EXYNOS_ELBI_APP_LTSSM_ENABLE) & EXYNOS_ELBI_LTSSM_ENABLE) != 0u);
	assert(m1.delay_calls >= 1u);
	assert(!hw1.cfg_atu_valid);

	/* 4. End-to-end core/nami_pcie.c controller registration + RC0/RC1 discovery */
	wr32_buf(m0.elbi, EXYNOS_ELBI_APP_LTSSM_ENABLE, EXYNOS_ELBI_LTSSM_ENABLE);
	wr32_buf(m0.dbi, EXYNOS_DWC_PORT_DEBUG1, EXYNOS_DWC_PORT_DEBUG1_SMLH_LINK_UP);
	wr32_buf(m0.dbi, EXYNOS_DWC_PORT_DEBUG0, EXYNOS_LTSSM_L0);
	wr32_buf(m0.dbi, NAMI_PCI_VENDOR_ID, (0xE500u << 16) | 0x144Du);
	wr32_buf(m0.dbi, NAMI_PCI_REVISION_ID, 0x06040001u); /* PCI bridge */
	m0.dbi[NAMI_PCI_HEADER_TYPE] = 0x01u;
	wr32_buf(m0.cfg_ep, NAMI_PCI_VENDOR_ID, (0xA5A5u << 16) | 0x144Du);
	wr32_buf(m0.cfg_ep, NAMI_PCI_REVISION_ID, 0x0D400001u);
	assert(exynos_pcie_cfg_read_hw(&hw0, 1u, 0u, NAMI_PCI_VENDOR_ID, 4u, &v) == 0 && v == 0xA5A5144Du);

	hw0.info.rc_cfg.bus_end = 1u;
	hw1.info.rc_cfg.bus_end = 1u;

	nami_pcie_reset_for_test();
	static const struct nami_pcie_rc_ops rc_ops = {
		NAMI_OPS_INIT(NAMI_PCIE_RC_OPS_ABI_VERSION, struct nami_pcie_rc_ops),
		.name      = "exynos-pcie-dwc",
		.cfg_read  = rc_cfg_read,
		.cfg_write = rc_cfg_write,
		.link_up   = rc_link_up,
	};
	assert(nami_pcie_register_controller(&rc_ops, &hw0, &hw0.info.rc_cfg, NULL) == 0);
	assert(nami_pcie_register_controller(&rc_ops, &hw1, &hw1.info.rc_cfg, NULL) == 0);
	assert(nami_pcie_rc_count() == 2u);
	assert(nami_pcie_rc_find_by_domain(0u) != NULL);
	assert(nami_pcie_rc_find_by_domain(1u) != NULL);
	assert(nami_pcie_find_bdf(0u, 0u, 0u) != NULL);
	assert(nami_pcie_find_bdf(1u, 0u, 0u) != NULL);
	assert(nami_pcie_dev_is_dma_coherent(nami_pcie_find_bdf(0u, 0u, 0u)) == true);
	assert(nami_pcie_dev_is_dma_coherent(nami_pcie_find_bdf(1u, 0u, 0u)) == false);

	static const struct nami_pcie_id rc_ids[] = {
		{ 0x144Du, 0xE501u, NAMI_PCIE_ANY_ID, NAMI_PCIE_ANY_ID, 0u, 0u, 1u }, /* GS201 RC1 (WLAN) */
		{ 0x144Du, 0xE500u, NAMI_PCIE_ANY_ID, NAMI_PCIE_ANY_ID, 0u, 0u, 2u }, /* GS201 RC0 (Modem) */
		{ 0u, 0u, 0u, 0u, 0u, 0u, 0u },
	};
	static const struct nami_pcie_driver rc_drv = {
		NAMI_OPS_INIT(NAMI_PCIE_DRIVER_ABI_VERSION, struct nami_pcie_driver),
		.name     = "test-gs201-rcs",
		.id_table = rc_ids,
		.probe    = test_ep_probe,
	};
	assert(nami_pcie_register_driver(&rc_drv) == 0);
	assert(g_probed_wlan == 1u && g_probed_modem == 1u);

	printf("SYS-78 EXYNOS PCIE DWC C11 PASS\n");
	return 0;
}
"""


CPP20_HEADERS_TEST = r"""
#include <cstdint>
#include "exynos_sysmmu_hw.h"
#include "exynos_pcie_hw.h"

int main() {
	uint32_t sp = exynos_sysmmu_make_lv2_spage(0x880001000ULL, NAMI_IOMMU_PROT_RW);
	if (exynos_sysmmu_lv2_spage_pa(sp) != 0x880001000ULL) {
		return 1;
	}
	struct exynos_pcie_atu_desc desc{};
	if (exynos_pcie_compute_atu_desc(1u, EXYNOS_DWC_ATU_TYPE_CFG0, 0x60FFE000ULL,
	        EXYNOS_DWC_ATU_BDF_TARGET(1u, 0u), 0x2000ULL, true, &desc) != 0) {
		return 2;
	}
	return 0;
}
"""


class TestSys78ExynosIommuPcie(unittest.TestCase):
    def _compile_and_run_c(self, name: str, test_c: str, extra_srcs: list[Path], inc_dirs: list[Path]) -> str:
        cc = shutil.which("clang") or shutil.which("cc") or shutil.which("gcc")
        if not cc:
            self.skipTest("no host C compiler")
        blob = _build_gs201_test_fdt()
        arr_c = (
            "#include <stddef.h>\n#include <stdint.h>\n"
            f"const uint8_t g_gs201_fdt[] = {{ {', '.join(str(b) for b in blob)} }};\n"
            f"const size_t g_gs201_fdt_len = {len(blob)}u;\n"
        )
        with tempfile.TemporaryDirectory(prefix=f"sys78-{name}-") as td:
            fdt_c = Path(td) / "gs201_fdt.c"
            src = Path(td) / f"test_{name}.c"
            exe = Path(td) / f"test_{name}"
            fdt_c.write_text(arr_c, encoding="utf-8")
            src.write_text(test_c, encoding="utf-8")
            san_flags = ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
            cmd = [
                cc, "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                *san_flags,
                *(f"-I{d}" for d in inc_dirs),
                *(str(s) for s in extra_srcs),
                str(fdt_c), str(src), "-o", str(exe),
            ]
            r = subprocess.run(cmd, capture_output=True, text=True)
            if r.returncode != 0 and "fsanitize" in r.stderr:
                # Fallback without ASan/UBSan only if host lacks sanitizer runtime
                cmd = [c for c in cmd if c not in san_flags]
                r = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, f"compile failed:\n{r.stderr}")
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, 0, f"run failed:\n{run.stdout}\n{run.stderr}")
            return run.stdout

    def test_c11_asan_exynos_sysmmu_ptes_faults_and_broker(self):
        out = self._compile_and_run_c(
            "sysmmu",
            SYSMMU_TEST_C,
            [CORE_DIR / "nami_fdt.c", CORE_DIR / "nami_iommu.c"],
            [CORE_DIR, SYSMMU_DIR / "src"],
        )
        self.assertIn("SYS-78 EXYNOS SYSMMU C11 PASS", out)

    def test_c11_asan_exynos_pcie_dwc_fdt_iatu_and_broker(self):
        out = self._compile_and_run_c(
            "pcie",
            PCIE_TEST_C,
            [CORE_DIR / "nami_fdt.c", CORE_DIR / "nami_pcie.c"],
            [CORE_DIR, PCIE_DIR / "src"],
        )
        self.assertIn("SYS-78 EXYNOS PCIE DWC C11 PASS", out)

    def test_cpp20_headers_compile_cleanly(self):
        cxx = shutil.which("clang++") or shutil.which("c++") or shutil.which("g++")
        if not cxx:
            self.skipTest("no host C++ compiler")
        with tempfile.TemporaryDirectory(prefix="sys78-cpp20-") as td:
            src = Path(td) / "test_cpp20.cpp"
            exe = Path(td) / "test_cpp20"
            src.write_text(CPP20_HEADERS_TEST, encoding="utf-8")
            cmd = [
                cxx, "-std=gnu++20", "-Wall", "-Wextra", "-Werror",
                f"-I{CORE_DIR}", f"-I{SYSMMU_DIR / 'src'}", f"-I{PCIE_DIR / 'src'}",
                str(src), "-o", str(exe),
            ]
            r = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, f"C++20 compile failed:\n{r.stderr}")
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, 0, f"C++20 run failed:\n{run.stdout}\n{run.stderr}")

    def test_manifests_cheetah_selection_and_redfin_isolation(self):
        reg = bdk.load_kext_registry(REPO_ROOT)
        for name, expected_prov in (
            ("ExynosSysMMU", ["nami_iommu_ops"]),
            ("ExynosPCIeDWC", ["nami_pcie_rc_ops"]),
        ):
            self.assertIn(name, reg)
            kd = reg[name]
            self.assertEqual(kd["class"], "portable")
            self.assertEqual(kd["kpi_abi_version"], 2)
            self.assertEqual(kd["version"], "2.0.0")
            self.assertEqual(kd["category"], "soc/exynos")
            self.assertFalse(kd["in_tree"])
            self.assertEqual(kd["depends"], [])
            self.assertEqual(kd["provides"], expected_prov)

        _, cheetah_kexts = bdk.resolve_device_kexts("cheetah", repo_root=REPO_ROOT, registry=reg)
        cheetah_names = [k["name"] for k in cheetah_kexts]
        self.assertEqual(len(cheetah_names), 14)
        self.assertIn("ExynosSysMMU", cheetah_names)
        self.assertIn("ExynosPCIeDWC", cheetah_names)

        # Redfin stays 100% unaffected (zero Exynos kexts)
        _, redfin_kexts = bdk.resolve_device_kexts("redfin", repo_root=REPO_ROOT, registry=reg)
        redfin_names = {k["name"] for k in redfin_kexts}
        self.assertNotIn("ExynosSysMMU", redfin_names)
        self.assertNotIn("ExynosPCIeDWC", redfin_names)

    def test_cheetah_pack_build_portable_zero_xnu_init_and_strict_prelink(self):
        try:
            mk_kext.find_toolchain()
        except FileNotFoundError:
            self.skipTest("XNU cross-toolchain not installed")
        if not mk_kext.default_xnu_sdk().is_dir():
            self.skipTest("xnu-sdk not built")
        kernel = _find_nodrivers_kernel()
        if kernel is None:
            self.skipTest("driverless base kernel not built")

        port_allow = nkl.load_kpi_allowlist(portable=True)
        forbid_macros = nkl.FROM_MACROS - nkl.PORTABLE_RUNTIME_HELPERS

        with tempfile.TemporaryDirectory(prefix="sys78-cheetah-build-") as td:
            out_dir = Path(td)
            summary = bdk.build_device_kexts(
                device="cheetah",
                out_dir=out_dir,
                kernel_path=kernel,
                repo_root=REPO_ROOT,
                jobs=1,
            )
            self.assertEqual(len(summary["kexts"]), 14)
            self.assertIsNotNone(summary["prelink_check"])
            self.assertEqual(summary["prelink_check"]["count"], 14)

            for name in ("ExynosSysMMU", "ExynosPCIeDWC"):
                kp = out_dir / f"{name}.kext"
                self.assertTrue(kp.is_file(), f"missing {kp}")
                meta = nkl.read_kext_meta(kp)
                self.assertEqual(meta["class"], "portable")
                self.assertIsNone(meta["kernel_uuid"])
                self.assertEqual(meta["kpi_abi_version"], 2)

                secs, syms = nkl.parse_macho_object(kp.read_bytes())
                xnu_init = sum(
                    s.size for s in secs if s.sectname in ("__init_entry_set", "__mod_init_func")
                )
                self.assertEqual(xnu_init, 0, f"{name} xnu_init must be 0 B, got {xnu_init}")

                undef = {s.name for s in syms if s.n_sect == 0 and (s.n_type & 0x0E) == 0}
                self.assertEqual(undef & forbid_macros, set(), f"{name} forbidden macros")
                disallowed = sorted(s for s in undef if not port_allow(s))
                self.assertEqual(disallowed, [], f"{name} non-portable imports: {disallowed}")

            # Verify zero peer imports and xnu_init == 0 B in prelink report
            by_name = {k["name"]: k for k in summary["prelink_check"]["kexts"]}
            for name in ("ExynosSysMMU", "ExynosPCIeDWC"):
                self.assertEqual(by_name[name]["peer_imports"], 0)
                self.assertEqual(by_name[name]["sections"]["xnu_init"], 0)
                self.assertEqual(by_name[name]["sections"]["startup"], 32)


if __name__ == "__main__":
    unittest.main()
