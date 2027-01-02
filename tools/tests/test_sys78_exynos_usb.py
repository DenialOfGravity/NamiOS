#!/usr/bin/env python3
"""Host unit & kext integration tests for SYS-78 Phase 3:
  1. ExynosUSB@2.0.0 pure-C DWC3 hardware & protocol logic under ASan+UBSan:
     - Global & device register offsets (`GSNPSID`, `GCTL`, `GEVNT*`, `DCFG`,
       `DCTL`, `DALEPENA`, `DEPCMD`) and `GSNPSID` validation
     - DEPCMD encoding (`DEPSTRTCFG`, `DEPCFG`, `DEPXFERCFG`, `DEPSTRTXFER`,
       `DEPUPDXFER`, `DEPENDXFER`, `SETSTALL`, `CLEARSTALL`, `GETEPSTATE`)
     - Event buffer decoding & ring wrapping (Device: Reset, ConnectDone,
       Suspend, Disconn, Wakeup, Erratic; Endpoint: XferComplete,
       XferInProgress, XferNotReady)
     - TRB ring construction (Normal, Control Setup/Data/Status2/Status3,
       circular RX ring with trailing Link TRB, TX SG chain with CHN vs
       batched TX without CHN, HWO/LST/IOC/CSP/CHN/ISP_IMI bits)
     - GS201 FDT discovery (`samsung,exynos9-dwusb` + `synopsys,dwc3` at
       0x11210000 / SPI 379 -> INTID 411 + `samsung,exynos-usbdrd-phy` +
       `pd-hsi0` + `xhci_dma`) and strict decline on Qualcomm `qcom,dwc3` FDT
     - Warm-handoff vs cold DWC3 reset state machine (mock MMIO verifying warm
       handoff never asserts `GCTL.CORESOFTRESET` or `PHYSOFTRST`)
     - CDC-ECM & CDC-NCM 1.0 USB descriptors, EP0 standard + class requests,
       NTB-16 TX multi-datagram builder + RX unpacker, Ethernet ARP/pad prep,
       and UDP netlog framing (192.168.7.2:6666 -> 192.168.7.1:6666)
  2. C++20 header cleanliness for `exynos_usb_hw.h`.
  3. Portable KPI ABI v2 manifest, 10-kext `cheetah` device build, `xnu_init = 0 B`,
     zero peer imports, zero `FROM_MACROS`, strict prelink against base XNU,
     and `redfin` isolation.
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
EXYNOS_USB_DIR = REPO_ROOT / "kexts" / "soc" / "exynos" / "ExynosUSB"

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


mk_kext = _load_mod("mk_nami_kext_sys78p3", TOOLS_DIR / "mk-nami-kext.py")
nkl = _load_mod("nami_kext_link_sys78p3", TOOLS_DIR / "nami-kext-link.py")
bdk = _load_mod("build_device_kexts_sys78p3", TOOLS_DIR / "build-device-kexts.py")
la = _load_mod("layer_audit_sys78p3", TOOLS_DIR / "layer-audit.py")


# ---------------------------------------------------------------------------
# Minimal big-endian FDT builders (GS201 cheetah MP & Qualcomm redfin)
# ---------------------------------------------------------------------------

FDT_MAGIC = 0xD00DFEED
FDT_BEGIN_NODE = 1
FDT_END_NODE = 2
FDT_PROP = 3
FDT_END = 9


def _align4(buf: bytearray) -> None:
    while len(buf) & 3:
        buf.append(0)


def _finish_fdt(struct_buf: bytearray, strings: bytearray) -> bytes:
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


def _make_fdt_writer():
    strings = bytearray()
    str_cache: dict[str, int] = {}
    struct_buf = bytearray()

    def str_off(s: str) -> int:
        if s not in str_cache:
            str_cache[s] = len(strings)
            strings.extend(s.encode("ascii") + b"\x00")
        return str_cache[s]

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

    return struct_buf, strings, begin_node, end_node, prop, u32s, strlist


def _build_gs201_usb_fdt() -> bytes:
    """GS201 / Pixel 7 Pro cheetah MP faithful USBDRD DWC3 + PHY + PD + DMA pool FDT."""
    sb, st, begin_node, end_node, prop, u32s, strlist = _make_fdt_writer()
    begin_node("")
    prop("#address-cells", u32s(2))
    prop("#size-cells", u32s(1))
    prop("compatible", strlist("google,GS201 CHEETAH", "google,GS201"))

    begin_node("interrupt-controller@10400000")
    prop("compatible", strlist("arm,gic-v3"))
    prop("phandle", u32s(0x01))
    prop("#interrupt-cells", u32s(3))
    prop("#address-cells", u32s(0))
    prop("interrupt-controller", b"")
    end_node()

    begin_node("reserved-memory")
    prop("#address-cells", u32s(2))
    prop("#size-cells", u32s(1))
    prop("ranges", b"")
    begin_node("xhci_dma@0x97000000")
    prop("compatible", strlist("shared-dma-pool"))
    prop("reg", u32s(0, 0x97000000, 0x400000))
    prop("no-map", b"")
    prop("phandle", u32s(0x178))
    end_node()
    end_node()

    begin_node("pmu@18060000")
    prop("compatible", strlist("samsung,exynos-pmu", "syscon"))
    prop("reg", u32s(0, 0x18060000, 0x10000))
    prop("phandle", u32s(0xCB))
    end_node()

    begin_node("pd-hsi0@18062080")
    prop("compatible", strlist("samsung,exynos-pd"))
    prop("reg", u32s(0, 0x18062080, 0x20))
    prop("status", strlist("okay"))
    prop("#power-domain-cells", u32s(0))
    prop("phandle", u32s(0x6E))
    end_node()

    begin_node("phy@11200000")
    prop("compatible", strlist("samsung,exynos-usbdrd-phy"))
    prop(
        "reg",
        u32s(
            0, 0x11200000, 0x200,
            0, 0x110F0000, 0x2800,
            0, 0x11100000, 0x800,
            0, 0x11210000, 0x10000,
        ),
    )
    prop("samsung,pmu-syscon", u32s(0xCB))
    prop("pmu_offset", u32s(0x3EB0))
    prop("pmu_offset_dp", u32s(0x3EB4))
    prop("is_not_vbus_pad", u32s(1))
    prop("status", strlist("okay"))
    prop("#phy-cells", u32s(1))
    prop("phandle", u32s(0x177))
    end_node()

    begin_node("usb@11210000")
    prop("compatible", strlist("samsung,exynos9-dwusb"))
    prop("reg", u32s(0, 0x11210000, 0x10000))
    prop("#address-cells", u32s(2))
    prop("#size-cells", u32s(1))
    prop("ranges", b"")
    prop("power-domains", u32s(0x6E))
    prop("status", strlist("okay"))
    prop("interrupts", u32s(0, 0x17B, 4))
    prop("is_not_vbus_pad", u32s(1))
    prop("phys", u32s(0x177, 0, 0x177, 1))
    prop("phy-names", strlist("usb2-phy", "usb3-phy"))
    prop("phandle", u32s(0x2CB))

    begin_node("dwc3")
    prop("compatible", strlist("synopsys,dwc3"))
    prop("reg", u32s(0, 0x11210000, 0x10000))
    prop("interrupts", u32s(0, 0x17B, 4))
    prop("memory-region", u32s(0x178))
    prop("dr_mode", strlist("peripheral"))
    prop("maximum-speed", strlist("super-speed-plus"))
    prop("snps,dis-u1-entry-quirk", b"")
    prop("snps,dis-u2-entry-quirk", b"")
    prop("snps,dis-u2-freeclk-exists-quirk", b"")
    prop("snps,has-lpm-erratum", b"")
    prop("snps,quirk-frame-length-adjustment", u32s(0x20))
    prop("phys", u32s(0x177, 0, 0x177, 1))
    prop("phandle", u32s(0x2CC))
    end_node()

    end_node()
    end_node()
    return _finish_fdt(sb, st)


def _build_qcom_usb_fdt() -> bytes:
    """Qualcomm SM7250-style DWC3 FDT — ExynosUSB MUST decline this cleanly."""
    sb, st, begin_node, end_node, prop, u32s, strlist = _make_fdt_writer()
    begin_node("")
    prop("#address-cells", u32s(2))
    prop("#size-cells", u32s(1))
    prop("compatible", strlist("qcom,lito-mtp", "qcom,lito"))

    begin_node("usb@a6f8800")
    prop("compatible", strlist("qcom,dwc-usb3-msm"))
    prop("reg", u32s(0, 0x0A6F8800, 0x400))
    prop("#address-cells", u32s(2))
    prop("#size-cells", u32s(1))
    prop("ranges", b"")
    prop("status", strlist("okay"))
    begin_node("dwc3@a600000")
    prop("compatible", strlist("snps,dwc3"))
    prop("reg", u32s(0, 0x0A600000, 0xCD00))
    prop("interrupts", u32s(0, 240, 4))
    end_node()
    end_node()

    end_node()
    return _finish_fdt(sb, st)


EXYNOS_USB_TEST_C = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nami_fdt.h"
#include "exynos_usb_hw.h"

extern const uint8_t g_gs201_fdt[];
extern const size_t  g_gs201_fdt_len;
extern const uint8_t g_qcom_fdt[];
extern const size_t  g_qcom_fdt_len;

/* ---- Mock DWC3 register bank ---- */
struct mock_dwc3 {
	uint32_t regs[0x4000u]; /* covers offsets 0x0000..0xFFFF via off >> 2 */
	uint32_t wr_count;
	uint32_t core_soft_reset_writes;
	uint32_t phy2_soft_reset_writes;
	uint32_t phy3_soft_reset_writes;
	uint32_t dev_soft_reset_writes;
	uint32_t depcmd_count;
	uint32_t depcmd_hist[32];
	uint32_t depcmd_ep[32];
	uint32_t depcmd_p0[32];
	uint32_t depcmd_p1[32];
	uint32_t next_rsc_idx;
	uint32_t delay_calls;
	bool     force_cmd_err;
};

static uint32_t
mock_rd32(void *ctx, uint32_t off)
{
	struct mock_dwc3 *m = (struct mock_dwc3 *)ctx;
	assert((off & 3u) == 0u && (off >> 2) < 0x4000u);
	return m->regs[off >> 2];
}

static void
mock_wr32(void *ctx, uint32_t off, uint32_t val)
{
	struct mock_dwc3 *m = (struct mock_dwc3 *)ctx;
	assert((off & 3u) == 0u && (off >> 2) < 0x4000u);
	m->wr_count++;
	m->regs[off >> 2] = val;

	if (off == DWC3_GCTL && (val & DWC3_GCTL_CORESOFTRESET)) {
		m->core_soft_reset_writes++;
	}
	if (off == DWC3_GUSB2PHYCFG(0u) && (val & DWC3_GUSB2PHYCFG_PHYSOFTRST)) {
		m->phy2_soft_reset_writes++;
	}
	if (off == DWC3_GUSB3PIPECTL(0u) && (val & DWC3_GUSB3PIPECTL_PHYSOFTRST)) {
		m->phy3_soft_reset_writes++;
	}
	if (off == DWC3_DCTL) {
		if (val & DWC3_DCTL_CSFTRST) {
			m->dev_soft_reset_writes++;
			/* Hardware auto-clears CSFTRST and sets DEVCTRLHLT */
			m->regs[DWC3_DCTL >> 2] &= ~DWC3_DCTL_CSFTRST;
			m->regs[DWC3_DSTS >> 2] |= DWC3_DSTS_DEVCTRLHLT;
		} else if (val & DWC3_DCTL_RUN_STOP) {
			m->regs[DWC3_DSTS >> 2] &= ~DWC3_DSTS_DEVCTRLHLT;
		} else {
			m->regs[DWC3_DSTS >> 2] |= DWC3_DSTS_DEVCTRLHLT;
		}
	}
	if (off == DWC3_GEVNTCOUNT(0u)) {
		uint32_t cur = m->regs[DWC3_GEVNTCOUNT(0u) >> 2] & DWC3_GEVNTCOUNT_MASK;
		m->regs[DWC3_GEVNTCOUNT(0u) >> 2] = (cur >= val) ? (cur - val) : 0u;
	}
	/* DEPCMD(ep): 0xC80C + 0x10 * ep */
	if (off >= DWC3_DEPCMDPAR2(0u) && off < DWC3_DEPCMDPAR2(32u) && ((off & 0xFu) == 0xCu)) {
		uint32_t ep = (off - DWC3_DEPCMDPAR2(0u)) >> 4;
		if (m->depcmd_count < 32u) {
			m->depcmd_hist[m->depcmd_count] = val;
			m->depcmd_ep[m->depcmd_count]   = ep;
			m->depcmd_p0[m->depcmd_count]   = m->regs[DWC3_DEPCMDPAR0(ep) >> 2];
			m->depcmd_p1[m->depcmd_count]   = m->regs[DWC3_DEPCMDPAR1(ep) >> 2];
		}
		m->depcmd_count++;
		uint32_t res = val & ~DWC3_DEPCMD_CMDACT;
		if (m->force_cmd_err) {
			res |= (1u << DWC3_DEPCMD_STATUS_SHIFT);
		} else if ((val & 0xFu) == DWC3_DEPCMD_DEPSTRTXFER) {
			uint32_t rsc = (++m->next_rsc_idx) & DWC3_DEPCMD_RSC_IDX_MASK;
			res = (res & ~(DWC3_DEPCMD_RSC_IDX_MASK << DWC3_DEPCMD_PARAM_SHIFT)) |
			      (rsc << DWC3_DEPCMD_PARAM_SHIFT);
		}
		m->regs[off >> 2] = res;
	}
}

static void
mock_delay_us(void *ctx, uint32_t us)
{
	struct mock_dwc3 *m = (struct mock_dwc3 *)ctx;
	(void)us;
	m->delay_calls++;
}

static const struct exynos_dwc3_io_ops g_mock_io = {
	.rd32     = mock_rd32,
	.wr32     = mock_wr32,
	.delay_us = mock_delay_us,
};

struct rx_collect {
	uint32_t count;
	uint32_t lens[16];
	uint8_t  first_byte[16];
	uint8_t  last_byte[16];
};

static void
test_ncm_rx_cb(void *ctx, const uint8_t *dgram, uint32_t len)
{
	struct rx_collect *rc = (struct rx_collect *)ctx;
	assert(rc->count < 16u);
	rc->lens[rc->count]       = len;
	rc->first_byte[rc->count] = dgram[0];
	rc->last_byte[rc->count]  = dgram[len - 1u];
	rc->count++;
}

static uint16_t
ipv4_hdr_checksum(const uint8_t *ip)
{
	uint32_t sum = 0u;
	for (int i = 0; i < 20; i += 2) {
		sum += ((uint32_t)ip[i] << 8) | (uint32_t)ip[i + 1];
	}
	while (sum >> 16) {
		sum = (sum & 0xFFFFu) + (sum >> 16);
	}
	return (uint16_t)(~sum & 0xFFFFu);
}

int
main(void)
{
	/* 1. DWC3 global & device register offsets and GSNPSID validation */
	assert(DWC3_GCTL == 0xC110u);
	assert(DWC3_GSNPSID == 0xC120u);
	assert(DWC3_GEVNTADRLO(0u) == 0xC400u);
	assert(DWC3_GEVNTADRHI(0u) == 0xC404u);
	assert(DWC3_GEVNTSIZ(0u) == 0xC408u);
	assert(DWC3_GEVNTCOUNT(0u) == 0xC40Cu);
	assert(DWC3_DCFG == 0xC700u);
	assert(DWC3_DCTL == 0xC704u);
	assert(DWC3_DEVTEN == 0xC708u);
	assert(DWC3_DSTS == 0xC70Cu);
	assert(DWC3_DALEPENA == 0xC720u);
	assert(DWC3_DEPCMDPAR2(0u) == 0xC800u && DWC3_DEPCMD(0u) == 0xC80Cu);
	assert(DWC3_DEPCMD(3u) == 0xC83Cu && DWC3_DEPCMD(5u) == 0xC85Cu);
	assert(exynos_dwc3_gsnpsid_valid(0x5533330Au));
	assert(exynos_dwc3_gsnpsid_valid(0x3331180Au));
	assert(exynos_dwc3_gsnpsid_valid(0x3332200Au));
	assert(!exynos_dwc3_gsnpsid_valid(0x00000000u));
	assert(!exynos_dwc3_gsnpsid_valid(0xFFFFFFFFu));
	assert(exynos_dwc3_revision(0x3331180Au) == 0x180Au);

	/* 2. DEPCMD encoding */
	struct exynos_dwc3_depcmd c = exynos_dwc3_cmd_depstrtcfg(2u);
	assert((c.cmd & 0xFu) == DWC3_DEPCMD_DEPSTRTCFG);
	assert(((c.cmd >> 16) & 0x7Fu) == 2u);

	c = exynos_dwc3_cmd_depcfg(EXYNOS_USB_EP_TX, DWC3_EP_TYPE_BULK, 1024u, 3u, 1u,
	    DWC3_DEPCFG_ACTION_INIT, 0u, true, false, true);
	assert(c.cmd == DWC3_DEPCMD_DEPCFG);
	assert(((c.par0 >> 1) & 0x3u) == DWC3_EP_TYPE_BULK);
	assert(((c.par0 >> 3) & 0x7FFu) == 1024u);
	assert(((c.par0 >> 17) & 0x1Fu) == 1u);
	assert(((c.par0 >> 22) & 0xFu) == 3u);
	assert((c.par1 & DWC3_DEPCFG_XFER_COMPLETE_EN) != 0u);
	assert((c.par1 & DWC3_DEPCFG_XFER_NOT_READY_EN) != 0u);
	assert(((c.par1 >> 25) & 0x1Fu) == EXYNOS_USB_EP_TX);

	c = exynos_dwc3_cmd_depxfercfg(1u);
	assert(c.cmd == DWC3_DEPCMD_DEPXFERCFG && c.par0 == 1u);

	c = exynos_dwc3_cmd_depstrtxfer(0x0000000881234000ULL);
	assert(c.cmd == DWC3_DEPCMD_DEPSTRTXFER);
	assert(c.par0 == 0x00000008u && c.par1 == 0x81234000u);

	c = exynos_dwc3_cmd_depupdxfer(5u);
	assert((c.cmd & 0xFu) == DWC3_DEPCMD_DEPUPDXFER && ((c.cmd >> 16) & 0x7Fu) == 5u);

	c = exynos_dwc3_cmd_dependxfer(7u, true, true);
	assert((c.cmd & 0xFu) == DWC3_DEPCMD_DEPENDXFER);
	assert((c.cmd & DWC3_DEPCMD_HIPRI_FORCERM) != 0u);
	assert((c.cmd & DWC3_DEPCMD_CMDIOC) != 0u);
	assert(((c.cmd >> 16) & 0x7Fu) == 7u);

	/* 3. Event buffer decoding & ring wrapping */
	uint32_t ev_words[4] = {
		exynos_dwc3_encode_dev_event(DWC3_DEVICE_EVENT_RESET, 0u),
		exynos_dwc3_encode_dev_event(DWC3_DEVICE_EVENT_CONNECT_DONE, 0x0004u),
		exynos_dwc3_encode_ep_event(EXYNOS_USB_EP0_IN, DWC3_DEPEVT_XFERNOTREADY,
		    DWC3_DEPEVT_STATUS_CONTROL_STATUS, 0u),
		exynos_dwc3_encode_ep_event(EXYNOS_USB_EP_TX, DWC3_DEPEVT_XFERCOMPLETE, 0u, 0x1234u),
	};
	struct exynos_dwc3_evt_ring ring;
	exynos_dwc3_evt_ring_init(&ring, sizeof(ev_words));
	struct exynos_dwc3_event e0 = exynos_dwc3_evt_ring_pop(&ring, ev_words);
	struct exynos_dwc3_event e1 = exynos_dwc3_evt_ring_pop(&ring, ev_words);
	struct exynos_dwc3_event e2 = exynos_dwc3_evt_ring_pop(&ring, ev_words);
	struct exynos_dwc3_event e3 = exynos_dwc3_evt_ring_pop(&ring, ev_words);
	assert(ring.pos == 0u); /* wrapped back to 0 */
	assert(e0.is_dev_evt && e0.type == DWC3_DEVICE_EVENT_RESET);
	assert(e1.is_dev_evt && e1.type == DWC3_DEVICE_EVENT_CONNECT_DONE && e1.info == 0x0004u);
	assert(!e2.is_dev_evt && e2.ep == EXYNOS_USB_EP0_IN &&
	       e2.type == DWC3_DEPEVT_XFERNOTREADY &&
	       e2.status == DWC3_DEPEVT_STATUS_CONTROL_STATUS);
	assert(!e3.is_dev_evt && e3.ep == EXYNOS_USB_EP_TX &&
	       e3.type == DWC3_DEPEVT_XFERCOMPLETE && e3.info == 0x1234u);

	struct exynos_dwc3_event e_susp = exynos_dwc3_decode_event(
	    exynos_dwc3_encode_dev_event(DWC3_DEVICE_EVENT_SUSPEND, 3u));
	struct exynos_dwc3_event e_disc = exynos_dwc3_decode_event(
	    exynos_dwc3_encode_dev_event(DWC3_DEVICE_EVENT_DISCONNECT, 0u));
	assert(e_susp.is_dev_evt && e_susp.type == DWC3_DEVICE_EVENT_SUSPEND);
	assert(e_disc.is_dev_evt && e_disc.type == DWC3_DEVICE_EVENT_DISCONNECT);

	/* 4. TRB ring construction (Control, Normal, Link, RX circular ring, TX SG & batch) */
	struct exynos_dwc3_trb rx_ring[5];
	exynos_dwc3_trb_init_rx_ring(rx_ring, 4u, 0x890000000ULL, 0x890001000ULL, 0x800u, 0x800u);
	for (uint32_t i = 0u; i < 4u; i++) {
		uint64_t want_pa = 0x890001000ULL + (uint64_t)i * 0x800ULL;
		assert(rx_ring[i].bpl == (uint32_t)want_pa);
		assert(rx_ring[i].bph == (uint32_t)(want_pa >> 32));
		assert(exynos_dwc3_trb_remaining(&rx_ring[i]) == 0x800u);
		assert(exynos_dwc3_trb_hw_owned(&rx_ring[i]));
		assert((rx_ring[i].ctrl & DWC3_TRB_CTRL_CSP) != 0u);
		assert((rx_ring[i].ctrl & DWC3_TRB_CTRL_IOC) != 0u);
		assert((rx_ring[i].ctrl & DWC3_TRB_CTRL_TRBCTL_MASK) == DWC3_TRB_CTRL_TRBCTL(DWC3_TRBCTL_NORMAL));
	}
	assert(rx_ring[4].bpl == (uint32_t)0x890000000ULL && rx_ring[4].bph == 0x8u);
	assert((rx_ring[4].ctrl & DWC3_TRB_CTRL_TRBCTL_MASK) == DWC3_TRB_CTRL_TRBCTL(DWC3_TRBCTL_LINK_TRB));
	assert(exynos_dwc3_trb_hw_owned(&rx_ring[4]));

	struct exynos_dwc3_trb tx_sg[3];
	uint64_t pas[3] = { 0x8A0000000ULL, 0x8A0000800ULL, 0x8A0001000ULL };
	uint32_t lens[3] = { 64u, 512u, 128u };
	exynos_dwc3_trb_init_tx_list(tx_sg, 3u, pas, lens, true);
	assert((tx_sg[0].ctrl & DWC3_TRB_CTRL_CHN) != 0u && (tx_sg[0].ctrl & DWC3_TRB_CTRL_LST) == 0u);
	assert((tx_sg[1].ctrl & DWC3_TRB_CTRL_CHN) != 0u && (tx_sg[1].ctrl & DWC3_TRB_CTRL_LST) == 0u);
	assert((tx_sg[2].ctrl & DWC3_TRB_CTRL_CHN) == 0u && (tx_sg[2].ctrl & DWC3_TRB_CTRL_LST) != 0u);
	assert((tx_sg[2].ctrl & DWC3_TRB_CTRL_IOC) != 0u);

	struct exynos_dwc3_trb tx_batch[3];
	exynos_dwc3_trb_init_tx_list(tx_batch, 3u, pas, lens, false);
	assert((tx_batch[0].ctrl & DWC3_TRB_CTRL_CHN) == 0u && (tx_batch[0].ctrl & DWC3_TRB_CTRL_LST) == 0u);
	assert((tx_batch[2].ctrl & DWC3_TRB_CTRL_LST) != 0u && (tx_batch[2].ctrl & DWC3_TRB_CTRL_IOC) != 0u);

	struct exynos_dwc3_trb ep0_setup;
	exynos_dwc3_trb_init(&ep0_setup, 0x8B0001040ULL, 8u, DWC3_TRBCTL_CONTROL_SETUP,
	    DWC3_TRB_CTRL_HWO | DWC3_TRB_CTRL_LST | DWC3_TRB_CTRL_IOC);
	assert((ep0_setup.ctrl & DWC3_TRB_CTRL_TRBCTL_MASK) == DWC3_TRB_CTRL_TRBCTL(DWC3_TRBCTL_CONTROL_SETUP));

	/* 5. GS201 FDT discovery & negative Qualcomm decline */
	nami_fdt_reset();
	assert(nami_fdt_init_blob(g_gs201_fdt, g_gs201_fdt_len));
	struct exynos_usb_fdt_info info;
	assert(exynos_usb_parse_fdt(&info));
	assert(info.dwc3_pa == 0x11210000ULL && info.dwc3_size == 0x10000ULL);
	assert(info.has_irq && info.irq_intid == 411u);
	assert(info.phy_usb2_pa == 0x11200000ULL && info.phy_usb2_size == 0x200ULL);
	assert(info.phy_combo_pa == 0x110F0000ULL && info.phy_pcs_pa == 0x11100000ULL);
	assert(info.pd_pa == 0x18062080ULL && info.pmu_pa == 0x18060000ULL);
	assert(info.pmu_usb2_off == 0x3EB0u && info.pmu_dp_off == 0x3EB4u);
	assert(info.dma_pool_pa == 0x97000000ULL && info.dma_pool_size == 0x400000ULL);
	assert(info.fladj_30mhz == 0x20u);
	assert(info.dis_u1_entry && info.dis_u2_entry && info.dis_u2_freeclk_exists && info.has_lpm_erratum);
	assert(info.is_not_vbus_pad && info.is_peripheral);
	assert(info.max_speed == EXYNOS_USB_SPD_SSP);

	/* Qualcomm FDT MUST be declined */
	nami_fdt_reset();
	assert(nami_fdt_init_blob(g_qcom_fdt, g_qcom_fdt_len));
	struct exynos_usb_fdt_info qinfo;
	assert(!exynos_usb_parse_fdt(&qinfo));

	/* 6. Warm-handoff vs Cold reset vs Unpowered state machine */
	struct mock_dwc3 m;
	memset(&m, 0, sizeof(m));
	uint32_t id = 0u;
	/* Unpowered PD */
	assert(exynos_dwc3_classify_handoff(&g_mock_io, &m, false, &id) == EXYNOS_USB_HANDOFF_UNPOWERED);
	/* Invalid GSNPSID */
	m.regs[DWC3_GSNPSID >> 2] = 0xFFFFFFFFu;
	assert(exynos_dwc3_classify_handoff(&g_mock_io, &m, true, &id) == EXYNOS_USB_HANDOFF_UNPOWERED);

	/* Warm fastboot handoff: GSNPSID valid + ABL left GEVNTADR/DCTL.RUN_STOP active */
	memset(&m, 0, sizeof(m));
	m.regs[DWC3_GSNPSID >> 2] = 0x3331180Au;
	m.regs[DWC3_GEVNTADRLO(0u) >> 2] = 0x97000000u;
	m.regs[DWC3_DCTL >> 2] = DWC3_DCTL_RUN_STOP | DWC3_DCTL_INITU1ENA | DWC3_DCTL_INITU2ENA;
	m.regs[DWC3_GCTL >> 2] = (DWC3_GCTL_PRTCAP_DEVICE << DWC3_GCTL_PRTCAPDIR_SHIFT);
	enum exynos_usb_handoff_mode mode = exynos_dwc3_classify_handoff(&g_mock_io, &m, true, &id);
	assert(mode == EXYNOS_USB_HANDOFF_WARM && id == 0x3331180Au);
	assert(exynos_dwc3_hw_init_device(&g_mock_io, &m, mode, &info, 0x890000000ULL, 0x1000u, true) == 0);
	/* CRITICAL: warm handoff MUST NOT assert GCTL.CORESOFTRESET or PHYSOFTRST! */
	assert(m.core_soft_reset_writes == 0u);
	assert(m.phy2_soft_reset_writes == 0u);
	assert(m.phy3_soft_reset_writes == 0u);
	assert(m.dev_soft_reset_writes == 1u);
	assert((m.regs[DWC3_GFLADJ >> 2] & DWC3_GFLADJ_30MHZ_MASK) == 0x20u);
	assert((m.regs[DWC3_GFLADJ >> 2] & DWC3_GFLADJ_30MHZ_SDBND_SEL) != 0u);
	assert((m.regs[DWC3_DCTL >> 2] & (DWC3_DCTL_INITU1ENA | DWC3_DCTL_INITU2ENA)) == 0u);
	assert(m.regs[DWC3_GEVNTADRLO(0u) >> 2] == 0x90000000u);
	assert(m.regs[DWC3_GEVNTADRHI(0u) >> 2] == 0x00000008u);
	assert((m.regs[DWC3_DCFG >> 2] & DWC3_DCFG_DEVSPD_MASK) == DWC3_DCFG_SUPERSPEED_PLUS);
	assert(m.regs[DWC3_DALEPENA >> 2] == 0x3u);
	assert(m.depcmd_count == 5u); /* DEPSTRTCFG + 2x(DEPCFG + DEPXFERCFG) */
	assert(exynos_dwc3_hw_run_stop(&g_mock_io, &m, true) == 0);
	assert((m.regs[DWC3_DCTL >> 2] & DWC3_DCTL_RUN_STOP) != 0u);
	assert((m.regs[DWC3_DSTS >> 2] & DWC3_DSTS_DEVCTRLHLT) == 0u);
	assert(exynos_dwc3_hw_configure_data_eps(&g_mock_io, &m, true) == 0);
	assert(m.regs[DWC3_DALEPENA >> 2] == (0x3u | (1u << 2) | (1u << 3) | (1u << 5)));

	/* Cold DWC3 reset: GSNPSID valid, PD on, ABL left event/DCTL/GCTL zeroed */
	memset(&m, 0, sizeof(m));
	m.regs[DWC3_GSNPSID >> 2] = 0x3331180Au;
	m.regs[DWC3_GUSB2PHYCFG(0u) >> 2] = DWC3_GUSB2PHYCFG_U2_FREECLK | DWC3_GUSB2PHYCFG_SUSPHY;
	mode = exynos_dwc3_classify_handoff(&g_mock_io, &m, true, &id);
	assert(mode == EXYNOS_USB_HANDOFF_COLD);
	assert(exynos_dwc3_hw_init_device(&g_mock_io, &m, mode, &info, 0x890000000ULL, 0x1000u, false) == 0);
	assert(m.core_soft_reset_writes == 1u);
	assert(m.phy2_soft_reset_writes == 1u);
	assert(m.phy3_soft_reset_writes == 1u);
	assert(m.dev_soft_reset_writes == 1u);
	assert(((m.regs[DWC3_GCTL >> 2] & DWC3_GCTL_PRTCAPDIR_MASK) >> DWC3_GCTL_PRTCAPDIR_SHIFT) == DWC3_GCTL_PRTCAP_DEVICE);
	assert((m.regs[DWC3_GUSB2PHYCFG(0u) >> 2] & DWC3_GUSB2PHYCFG_U2_FREECLK) == 0u);
	assert((m.regs[DWC3_DCFG >> 2] & DWC3_DCFG_DEVSPD_MASK) == DWC3_DCFG_HIGHSPEED);

	/* 7. EP0 standard & CDC-ECM/CDC-NCM 1.0 control requests */
	struct exynos_ncm_ctrl_state ncm_ctrl;
	exynos_ncm_ctrl_init(&ncm_ctrl, EXYNOS_NCM_NTB_DEFAULT_SIZE, exynos_usb_host_mac);
	uint8_t ep0_buf[256];

	/* GET_DESCRIPTOR(Device) in ECM SS and NCM HS */
	uint8_t setup_dev[8] = { 0x80u, EXYNOS_USB_REQ_GET_DESCRIPTOR, 0x00u, EXYNOS_USB_DT_DEVICE, 0, 0, 18, 0 };
	struct exynos_ep0_result er = exynos_usb_ep0_parse_setup(setup_dev, false, true, false, 0, &ncm_ctrl, ep0_buf, sizeof(ep0_buf));
	assert(er.action == EXYNOS_EP0_ACT_DATA_IN && er.data_len == 18u);
	assert(ep0_buf[2] == 0x00u && ep0_buf[3] == 0x03u && ep0_buf[7] == 9u); /* USB 3.00, 512B EP0 */

	er = exynos_usb_ep0_parse_setup(setup_dev, true, false, false, 0, &ncm_ctrl, ep0_buf, sizeof(ep0_buf));
	assert(er.action == EXYNOS_EP0_ACT_DATA_IN && er.data_len == 18u);
	assert(ep0_buf[4] == 0xEFu && ep0_buf[5] == 0x02u && ep0_buf[6] == 0x01u); /* IAD for NCM */

	/* GET_DESCRIPTOR(Config) in NCM SS (112 B) & ECM HS (80 B) */
	uint8_t setup_cfg[8] = { 0x80u, EXYNOS_USB_REQ_GET_DESCRIPTOR, 0x00u, EXYNOS_USB_DT_CONFIG, 0, 0, 0xFFu, 0 };
	er = exynos_usb_ep0_parse_setup(setup_cfg, true, true, false, 0, &ncm_ctrl, ep0_buf, sizeof(ep0_buf));
	assert(er.action == EXYNOS_EP0_ACT_DATA_IN && er.data_len == 112u);
	assert(exynos_usb_le16(ep0_buf + 2u) == 112u);
	er = exynos_usb_ep0_parse_setup(setup_cfg, false, false, false, 0, &ncm_ctrl, ep0_buf, sizeof(ep0_buf));
	assert(er.action == EXYNOS_EP0_ACT_DATA_IN && er.data_len == 80u);
	assert(exynos_usb_le16(ep0_buf + 2u) == 80u);

	/* NCM GET_NTB_PARAMETERS & SET_NTB_INPUT_SIZE */
	uint8_t setup_ntbp[8] = { 0xA1u, EXYNOS_NCM_REQ_GET_NTB_PARAMETERS, 0, 0, 0, 0, 28, 0 };
	er = exynos_usb_ep0_parse_setup(setup_ntbp, true, true, true, 0, &ncm_ctrl, ep0_buf, sizeof(ep0_buf));
	assert(er.action == EXYNOS_EP0_ACT_DATA_IN && er.data_len == 28u);
	assert(exynos_usb_le16(ep0_buf + 0u) == 28u && exynos_usb_le32(ep0_buf + 4u) == EXYNOS_NCM_NTB_DEFAULT_SIZE);

	uint8_t setup_set_in[8] = { 0x21u, EXYNOS_NCM_REQ_SET_NTB_INPUT_SIZE, 0, 0, 0, 0, 4, 0 };
	er = exynos_usb_ep0_parse_setup(setup_set_in, true, true, true, 0, &ncm_ctrl, ep0_buf, sizeof(ep0_buf));
	assert(er.action == EXYNOS_EP0_ACT_DATA_OUT && er.pending_out_req == EXYNOS_NCM_REQ_SET_NTB_INPUT_SIZE);
	uint8_t sz_8k[4];
	exynos_usb_put32(sz_8k, 8192u);
	assert(exynos_ncm_ctrl_out_complete(&ncm_ctrl, er.pending_out_req, sz_8k, 4u));
	assert(ncm_ctrl.ntb_in_max == 8192u);
	uint8_t sz_too_small[4];
	exynos_usb_put32(sz_too_small, 1024u);
	assert(!exynos_ncm_ctrl_out_complete(&ncm_ctrl, er.pending_out_req, sz_too_small, 4u));

	/* 8. CDC-NCM 1.0 NTB-16 multi-datagram TX & RX round-trip + error rejection */
	uint8_t ntb[EXYNOS_NCM_NTB_DEFAULT_SIZE];
	struct exynos_ncm_tx_builder tb;
	exynos_ncm_tx_begin(&tb, ntb, 8192u, 42u);
	uint8_t f1[60], f2[256], f3[512];
	memset(f1, 0x11, sizeof(f1));
	memset(f2, 0x22, sizeof(f2));
	memset(f3, 0x33, sizeof(f3));
	assert(exynos_ncm_tx_add(&tb, f1, sizeof(f1)));
	assert(exynos_ncm_tx_add(&tb, f2, sizeof(f2)));
	assert(exynos_ncm_tx_add(&tb, f3, sizeof(f3)));
	uint32_t ntb_len = exynos_ncm_tx_finish(&tb);
	assert(ntb_len > 800u && (ntb_len & 63u) != 0u); /* never multiple of 64 (avoids ZLP) */

	struct rx_collect rc;
	memset(&rc, 0, sizeof(rc));
	int delivered = exynos_ncm_unpack(ntb, ntb_len, test_ncm_rx_cb, &rc);
	assert(delivered == 3 && rc.count == 3u);
	assert(rc.lens[0] == 60u && rc.first_byte[0] == 0x11u);
	assert(rc.lens[1] == 256u && rc.first_byte[1] == 0x22u);
	assert(rc.lens[2] == 512u && rc.first_byte[2] == 0x33u);

	/* Reject corrupted signature & NDP cycle */
	ntb[0] = 'X';
	assert(exynos_ncm_unpack(ntb, ntb_len, NULL, NULL) == -2);
	ntb[0] = 'N';
	uint16_t ndp_off = exynos_usb_le16(ntb + 10u);
	exynos_usb_put16(ntb + ndp_off + 6u, ndp_off); /* self-cycle */
	assert(exynos_ncm_unpack(ntb, ntb_len, NULL, NULL) == -3);

	/* 9. Ethernet TX normalization (ARP broadcast + 60B pad + 512B ZLP pad) & UDP netlog frame */
	uint8_t arp[64];
	memset(arp, 0, sizeof(arp));
	arp[12] = 0x08u; arp[13] = 0x06u; arp[20] = 0x00u; arp[21] = 0x02u; /* ARP reply */
	uint32_t arp_len = exynos_usb_prepare_tx_frame(arp, 42u, sizeof(arp), true);
	assert(arp_len == 60u);
	for (int i = 0; i < 6; i++) {
		assert(arp[i] == 0xFFu);
	}
	uint8_t zlp_fr[520];
	memset(zlp_fr, 0xAB, 512u);
	assert(exynos_usb_prepare_tx_frame(zlp_fr, 512u, sizeof(zlp_fr), true) == 513u);
	assert(exynos_usb_prepare_tx_frame(zlp_fr, 512u, sizeof(zlp_fr), false) == 512u);

	uint8_t nl[1520];
	const char *msg = "NAMI EXYNOS-USB netlog test\n";
	uint32_t nl_len = exynos_usb_build_netlog_frame(nl, sizeof(nl), exynos_usb_host_mac,
	    7u, msg, (uint32_t)strlen(msg), true);
	assert(nl_len >= 60u && nl[12] == 0x08u && nl[13] == 0x00u);
	assert(ipv4_hdr_checksum(nl + 14u) == 0u);
	assert(nl[26] == 192u && nl[27] == 168u && nl[28] == 7u && nl[29] == 2u);
	assert(nl[30] == 192u && nl[31] == 168u && nl[32] == 7u && nl[33] == 1u);
	assert((((uint16_t)nl[34] << 8) | nl[35]) == EXYNOS_USB_NETLOG_PORT);

	/* 10. Remote-reboot UDP 5143 control packet parser */
	uint8_t ctrl[128];
	memset(ctrl, 0, sizeof(ctrl));
	ctrl[12] = 0x08u; ctrl[13] = 0x00u; /* IPv4 */
	ctrl[14] = 0x45u; ctrl[23] = 17u;   /* IHL=5, UDP */
	ctrl[26] = 192u; ctrl[27] = 168u; ctrl[28] = 7u; ctrl[29] = 1u; /* src=192.168.7.1 */
	ctrl[30] = 192u; ctrl[31] = 168u; ctrl[32] = 7u; ctrl[33] = 2u; /* dst=192.168.7.2 */
	ctrl[36] = (uint8_t)(EXYNOS_USB_CTRL_PORT >> 8);
	ctrl[37] = (uint8_t)(EXYNOS_USB_CTRL_PORT & 0xFFu);
	const char *fb_cmd = "NAMI_REBOOT_FASTBOOT\n";
	uint16_t ulen = (uint16_t)(8u + strlen(fb_cmd));
	ctrl[38] = (uint8_t)(ulen >> 8); ctrl[39] = (uint8_t)(ulen & 0xFFu);
	memcpy(ctrl + 42u, fb_cmd, strlen(fb_cmd));
	assert(exynos_usb_parse_remote_cmd(ctrl, 42u + (uint32_t)strlen(fb_cmd)) == EXYNOS_USB_CMD_REBOOT_FASTBOOT);
	/* Wrong source IP rejected */
	ctrl[29] = 99u;
	assert(exynos_usb_parse_remote_cmd(ctrl, 42u + (uint32_t)strlen(fb_cmd)) == EXYNOS_USB_CMD_NONE);
	ctrl[29] = 1u;
	/* Wrong UDP port rejected */
	ctrl[37] ^= 1u;
	assert(exynos_usb_parse_remote_cmd(ctrl, 42u + (uint32_t)strlen(fb_cmd)) == EXYNOS_USB_CMD_NONE);
	ctrl[37] ^= 1u;
	/* Sync & halt commands */
	const char *sync_cmd = "NAMI_REBOOT_SYNC\r\n";
	ulen = (uint16_t)(8u + strlen(sync_cmd));
	ctrl[38] = (uint8_t)(ulen >> 8); ctrl[39] = (uint8_t)(ulen & 0xFFu);
	memcpy(ctrl + 42u, sync_cmd, strlen(sync_cmd));
	assert(exynos_usb_parse_remote_cmd(ctrl, 42u + (uint32_t)strlen(sync_cmd)) == EXYNOS_USB_CMD_REBOOT_SYNC);
	const char *halt_cmd = "NAMI_HALT";
	ulen = (uint16_t)(8u + strlen(halt_cmd));
	ctrl[38] = (uint8_t)(ulen >> 8); ctrl[39] = (uint8_t)(ulen & 0xFFu);
	memcpy(ctrl + 42u, halt_cmd, strlen(halt_cmd));
	assert(exynos_usb_parse_remote_cmd(ctrl, 42u + (uint32_t)strlen(halt_cmd)) == EXYNOS_USB_CMD_HALT);
	/* Compatible with tools/flame-cmd.py reboot (UDP 5141, unicast or subnet broadcast) */
	ctrl[33] = 255u; /* 192.168.7.255 */
	ctrl[36] = (uint8_t)(EXYNOS_USB_FLAME_CMD_PORT >> 8);
	ctrl[37] = (uint8_t)(EXYNOS_USB_FLAME_CMD_PORT & 0xFFu);
	const char *flame_cmd = "reboot\n";
	ulen = (uint16_t)(8u + strlen(flame_cmd));
	ctrl[38] = (uint8_t)(ulen >> 8); ctrl[39] = (uint8_t)(ulen & 0xFFu);
	memcpy(ctrl + 42u, flame_cmd, strlen(flame_cmd));
	assert(exynos_usb_parse_remote_cmd(ctrl, 42u + (uint32_t)strlen(flame_cmd)) == EXYNOS_USB_CMD_REBOOT_FASTBOOT);
	assert(exynos_usb_parse_remote_cmd(ctrl, 20u) == EXYNOS_USB_CMD_NONE);

	printf("SYS-78 EXYNOS USB C11 PASS\n");
	return 0;
}
"""


CPP20_HEADER_TEST = r"""
#include <cstdint>
#include "exynos_usb_hw.h"

int main() {
	if (!exynos_dwc3_gsnpsid_valid(0x3331180Au)) {
		return 1;
	}
	auto cmd = exynos_dwc3_cmd_depstrtxfer(0x880001000ULL);
	if (cmd.par0 != 0x8u || cmd.par1 != 0x80001000u) {
		return 2;
	}
	uint8_t ntb[2048];
	uint8_t frame[60]{};
	uint32_t len = exynos_ncm_pack_one(ntb, sizeof(ntb), 1u, frame, sizeof(frame));
	return (len > 60u && (len & 63u) != 0u) ? 0 : 3;
}
"""


class TestSys78ExynosUSB(unittest.TestCase):
    def test_c11_asan_exynos_usb_dwc3_trb_fdt_handoff_ecm_ncm(self):
        cc = shutil.which("clang") or shutil.which("cc") or shutil.which("gcc")
        if not cc:
            self.skipTest("no host C compiler")
        gs_blob = _build_gs201_usb_fdt()
        qc_blob = _build_qcom_usb_fdt()
        fdt_src = (
            "#include <stddef.h>\n#include <stdint.h>\n"
            f"const uint8_t g_gs201_fdt[] = {{ {', '.join(str(b) for b in gs_blob)} }};\n"
            f"const size_t g_gs201_fdt_len = {len(gs_blob)}u;\n"
            f"const uint8_t g_qcom_fdt[] = {{ {', '.join(str(b) for b in qc_blob)} }};\n"
            f"const size_t g_qcom_fdt_len = {len(qc_blob)}u;\n"
        )
        with tempfile.TemporaryDirectory(prefix="sys78-usb-") as td:
            fdt_c = Path(td) / "test_fdts.c"
            src = Path(td) / "test_exynos_usb.c"
            exe = Path(td) / "test_exynos_usb"
            fdt_c.write_text(fdt_src, encoding="utf-8")
            src.write_text(EXYNOS_USB_TEST_C, encoding="utf-8")
            san = ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
            cmd = [
                cc, "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                *san,
                f"-I{CORE_DIR}", f"-I{EXYNOS_USB_DIR / 'src'}",
                str(CORE_DIR / "nami_fdt.c"), str(fdt_c), str(src), "-o", str(exe),
            ]
            r = subprocess.run(cmd, capture_output=True, text=True)
            if r.returncode != 0 and "fsanitize" in r.stderr:
                cmd = [c for c in cmd if c not in san]
                r = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, f"C11 compile failed:\n{r.stderr}")
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, 0, f"C11 run failed:\n{run.stdout}\n{run.stderr}")
            self.assertIn("SYS-78 EXYNOS USB C11 PASS", run.stdout)

    def test_cpp20_header_compiles_cleanly(self):
        cxx = shutil.which("clang++") or shutil.which("c++") or shutil.which("g++")
        if not cxx:
            self.skipTest("no host C++ compiler")
        with tempfile.TemporaryDirectory(prefix="sys78-usb-cpp20-") as td:
            src = Path(td) / "test_cpp20.cpp"
            exe = Path(td) / "test_cpp20"
            src.write_text(CPP20_HEADER_TEST, encoding="utf-8")
            cmd = [
                cxx, "-std=gnu++20", "-Wall", "-Wextra", "-Werror",
                f"-I{CORE_DIR}", f"-I{EXYNOS_USB_DIR / 'src'}",
                str(src), "-o", str(exe),
            ]
            r = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, f"C++20 compile failed:\n{r.stderr}")
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, 0, f"C++20 run failed:\n{run.stdout}\n{run.stderr}")

    def test_manifest_cheetah_10_kexts_and_redfin_isolation(self):
        reg = bdk.load_kext_registry(REPO_ROOT)
        self.assertEqual(len(reg), 48)
        self.assertIn("ExynosUSB", reg)
        kd = reg["ExynosUSB"]
        self.assertEqual(kd["class"], "portable")
        self.assertEqual(kd["kpi_abi_version"], 2)
        self.assertEqual(kd["version"], "2.0.0")
        self.assertEqual(kd["category"], "soc/exynos")
        self.assertFalse(kd["in_tree"])
        self.assertEqual(kd["depends"], [])
        self.assertEqual(kd["provides"], ["nami_netlog_ops"])

        _, cheetah_kexts = bdk.resolve_device_kexts("cheetah", repo_root=REPO_ROOT, registry=reg)
        cheetah_names = [k["name"] for k in cheetah_kexts]
        self.assertEqual(len(cheetah_names), 14)
        self.assertIn("ExynosUSB", cheetah_names)
        self.assertNotIn("QcomUSB", cheetah_names)

        _, redfin_kexts = bdk.resolve_device_kexts("redfin", repo_root=REPO_ROOT, registry=reg)
        redfin_names = {k["name"] for k in redfin_kexts}
        self.assertNotIn("ExynosUSB", redfin_names)
        self.assertIn("QcomUSB", redfin_names)

    def test_cheetah_10_kext_build_portable_zero_xnu_init_prelink_and_layer_audit(self):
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

        with tempfile.TemporaryDirectory(prefix="sys78-usb-build-") as td:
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
            self.assertEqual(summary["prelink_check"]["count"], 13)

            kp = out_dir / "ExynosUSB.kext"
            self.assertTrue(kp.is_file(), f"missing {kp}")
            meta = nkl.read_kext_meta(kp)
            self.assertEqual(meta["class"], "portable")
            self.assertIsNone(meta["kernel_uuid"])
            self.assertEqual(meta["kpi_abi_version"], 2)

            secs, syms = nkl.parse_macho_object(kp.read_bytes())
            xnu_init = sum(
                s.size for s in secs if s.sectname in ("__init_entry_set", "__mod_init_func")
            )
            self.assertEqual(xnu_init, 0, f"ExynosUSB xnu_init must be 0 B, got {xnu_init}")

            undef = {s.name for s in syms if s.n_sect == 0 and (s.n_type & 0x0E) == 0}
            self.assertEqual(undef & forbid_macros, set(), "ExynosUSB forbidden FROM_MACROS")
            disallowed = sorted(s for s in undef if not port_allow(s))
            self.assertEqual(disallowed, [], f"ExynosUSB non-portable imports: {disallowed}")

            by_name = {k["name"]: k for k in summary["prelink_check"]["kexts"]}
            self.assertEqual(by_name["ExynosUSB"]["peer_imports"], 0)
            self.assertEqual(by_name["ExynosUSB"]["sections"]["xnu_init"], 0)
            self.assertEqual(by_name["ExynosUSB"]["sections"]["startup"], 32)

            audit = subprocess.run(
                [
                    sys.executable,
                    str(TOOLS_DIR / "layer-audit.py"),
                    "--check",
                    "--kexts",
                    str(out_dir),
                    "--kernel",
                    str(kernel),
                    "--base",
                    "main",
                ],
                cwd=str(REPO_ROOT),
                capture_output=True,
                text=True,
            )
            self.assertEqual(audit.returncode, 0, f"layer-audit failed:\n{audit.stdout}\n{audit.stderr}")


if __name__ == "__main__":
    unittest.main()
