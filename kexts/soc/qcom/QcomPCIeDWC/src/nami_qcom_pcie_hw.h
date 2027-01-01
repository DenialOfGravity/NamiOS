/*
 * nami_qcom_pcie_hw.h — Qualcomm Synopsys DesignWare PCIe Gen3 Root Complex
 * register definitions, FDT parser, iATU v2/legacy math, and dual-compiled
 * config-space/link helpers (SYS-77 Stage 1).
 *
 * Grounded in upstream Linux (torvalds/linux v6.14):
 *   - drivers/pci/controller/dwc/pcie-qcom.c (PARF/ELBI offsets, LTSSM, compat list)
 *   - drivers/pci/controller/dwc/pcie-designware.h (DBI Port Logic DEBUG1, iATU v2
 *     unrolled at DBI + 0x300000 & legacy viewport at DBI + 0x900)
 *   - drivers/pci/controller/dwc/pcie-designware-host.c (CFG0/CFG1/MEM outbound ATU)
 *
 * Pure C11/C++20 header with zero XNU-private dependencies; dual-compiled in
 * QcomPCIeDWC.kext (KERNEL) and standalone host unit tests (!KERNEL).
 */
#ifndef _NAMI_QCOM_PCIE_HW_H_
#define _NAMI_QCOM_PCIE_HW_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef KERNEL
#include <sys/errno.h>
#include "nami_fdt.h"
#include "nami_pcie.h"
#else
#include <errno.h>
#include "nami_fdt.h"
#include "nami_pcie.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * Qualcomm PARF & ELBI wrapper register offsets (Linux pcie-qcom.c)
 * ========================================================================== */

#define QCOM_PARF_SYS_CTRL                    0x0000u
#define QCOM_PARF_SYS_CTRL_MSTR_AXI_CLK_EN    (1u << 1)
#define QCOM_PARF_SYS_CTRL_SLV_DBI_WAKE_DIS   (1u << 11)

#define QCOM_PARF_PM_CTRL                     0x0020u
#define QCOM_PARF_PM_CTRL_REQ_EXIT_L1         (1u << 1)

#define QCOM_PARF_PCS_DEEMPH                  0x0034u
#define QCOM_PARF_PCS_SWING                   0x0038u
#define QCOM_PARF_PHY_CTRL                    0x0040u
#define QCOM_PARF_PHY_REFCLK                  0x004Cu
#define QCOM_PARF_CONFIG_BITS                 0x0050u
#define QCOM_PARF_DBI_BASE_ADDR               0x0168u
#define QCOM_PARF_MHI_CLOCK_RESET_CTRL        0x0174u
#define QCOM_PARF_AXI_MSTR_WR_ADDR_HALT       0x0178u
#define QCOM_PARF_AXI_MSTR_WR_ADDR_HALT_V2    0x01A8u

/* Link Training and Status State Machine control/status in PARF */
#define QCOM_PARF_LTSSM                       0x01B0u
#define QCOM_PARF_LTSSM_EN                    (1u << 8)
#define QCOM_PARF_LTSSM_STATE_MASK            0x003Fu
#define QCOM_PARF_LTSSM_STATE_L0              0x0011u

#define QCOM_PARF_SID_OFFSET                  0x0234u
#define QCOM_PARF_BDF_TRANSLATE_CFG           0x024Cu
#define QCOM_PARF_SLV_ADDR_SPACE_SIZE         0x0358u
#define QCOM_PARF_DEVICE_TYPE                 0x1000u
#define QCOM_PARF_DEVICE_TYPE_RC              0x0004u

/* ELBI wrapper registers */
#define QCOM_ELBI_SYS_CTRL                    0x0000u
#define QCOM_ELBI_SYS_CTRL_LT_ENABLE          (1u << 0)
#define QCOM_ELBI_SYS_STTS                    0x0008u
#define QCOM_ELBI_SYS_STTS_XMLH_LINK_UP       (1u << 10)

/* ==========================================================================
 * Synopsys DesignWare DBI / Port Logic / iATU registers (pcie-designware.h)
 * ========================================================================== */

#define DWC_PORT_LINK_CONTROL                 0x0710u
#define DWC_PORT_DEBUG0                       0x0728u
#define DWC_PORT_DEBUG0_LTSSM_MASK            0x003Fu
#define DWC_PORT_DEBUG1                       0x072Cu
#define DWC_PORT_DEBUG1_SMLH_LINK_UP          (1u << 4)
#define DWC_PORT_DEBUG1_LINK_IN_TRAINING      (1u << 29)
#define DWC_PORT_DEBUG1_LINK_UP_MASK          (DWC_PORT_DEBUG1_SMLH_LINK_UP | DWC_PORT_DEBUG1_LINK_IN_TRAINING)

#define DWC_MISC_CONTROL_1                    0x08BCu
#define DWC_DBI_RO_WR_EN                      (1u << 0)

/* Legacy iATU viewport registers (DWC core < 4.80, DBI + 0x900) */
#define DWC_IATU_VIEWPORT                     0x0900u
#define DWC_IATU_REGION_OUTBOUND              0x00000000u
#define DWC_IATU_REGION_INBOUND               (1u << 31)
#define DWC_IATU_CR1                          0x0904u
#define DWC_IATU_CR2                          0x0908u
#define DWC_IATU_LOWER_BASE                   0x090Cu
#define DWC_IATU_UPPER_BASE                   0x0910u
#define DWC_IATU_LIMIT                        0x0914u
#define DWC_IATU_LOWER_TARGET                 0x0918u
#define DWC_IATU_UPPER_TARGET                 0x091Cu

/* Unrolled iATU v2 registers (DWC core >= 4.80, default DBI + 0x300000) */
#define DWC_ATU_DEFAULT_OFFSET                0x00300000u
#define DWC_ATU_UNR_STRIDE                    0x0200u
#define DWC_ATU_UNR_INBOUND_OFFSET            0x0100u
#define DWC_ATU_UNR_REGION_CTRL1              0x0000u
#define DWC_ATU_UNR_REGION_CTRL2              0x0004u
#define DWC_ATU_UNR_LOWER_BASE                0x0008u
#define DWC_ATU_UNR_UPPER_BASE                0x000Cu
#define DWC_ATU_UNR_LOWER_LIMIT               0x0010u
#define DWC_ATU_UNR_LOWER_TARGET              0x0014u
#define DWC_ATU_UNR_UPPER_TARGET              0x0018u
#define DWC_ATU_UNR_UPPER_LIMIT               0x0020u

/* iATU TLP types & control bits */
#define DWC_ATU_TYPE_MEM                      0x0u
#define DWC_ATU_TYPE_IO                       0x2u
#define DWC_ATU_TYPE_CFG0                     0x4u
#define DWC_ATU_TYPE_CFG1                     0x5u

#define DWC_ATU_CTRL1_TYPE_MASK               0x1Fu
#define DWC_ATU_CTRL1_INCREASE_REGION_SIZE    (1u << 13)
#define DWC_ATU_CTRL2_ENABLE                  (1u << 31)
#define DWC_ATU_CTRL2_CFG_SHIFT_MODE          (1u << 28)

/* Outbound iATU region allocation:
 *   0: MEM32 outbound window
 *   1: CFG0/CFG1 dynamic config-space window
 *   2: MEM64 outbound window (optional)
 */
#define DWC_ATU_REGION_MEM32                  0u
#define DWC_ATU_REGION_CFG                    1u
#define DWC_ATU_REGION_MEM64                  2u

/* Standard PCIe DWC outbound CFG target address encoding */
#define DWC_ATU_BDF_TARGET(bus, devfn) \
	((((uint64_t)(bus) & 0xFFULL) << 24) | \
	 (((uint64_t)NAMI_PCI_SLOT(devfn) & 0x1FULL) << 19) | \
	 (((uint64_t)NAMI_PCI_FUNC(devfn) & 0x07ULL) << 16))

/* Standard Type-1 bridge bus registers in Root Port DBI */
#define DWC_PCI_PRIMARY_BUS                   0x0018u
#define DWC_PCI_SECONDARY_BUS                 0x0019u
#define DWC_PCI_SUBORDINATE_BUS               0x001Au

#define QCOM_PCIE_MAX_CONTROLLERS             4u
#define QCOM_PCIE_ATU_ENABLE_RETRIES          20u

/* ==========================================================================
 * Parsed FDT controller descriptor & MMIO abstraction (for host & kernel)
 * ========================================================================== */

enum qcom_pcie_reg_space {
	QCOM_PCIE_SPACE_DBI  = 0u,
	QCOM_PCIE_SPACE_ELBI = 1u,
	QCOM_PCIE_SPACE_PARF = 2u,
	QCOM_PCIE_SPACE_CFG  = 3u,
	QCOM_PCIE_SPACE_ATU  = 4u,
};

struct qcom_pcie_fdt_info {
	nami_fdt_node_t            node;
	const char                *compat;
	uint64_t                   dbi_pa;
	uint64_t                   dbi_size;
	uint64_t                   elbi_pa;
	uint64_t                   elbi_size;
	uint64_t                   parf_pa;
	uint64_t                   parf_size;
	uint64_t                   cfg_pa;
	uint64_t                   cfg_size;
	uint64_t                   atu_pa;
	uint64_t                   atu_size;
	bool                       atu_unroll;
	bool                       has_perst_gpio;
	uint32_t                   perst_ctrl_phandle;
	uint32_t                   perst_pin;
	uint32_t                   perst_flags;
	struct nami_pcie_rc_config rc_cfg;
};

struct qcom_pcie_atu_desc {
	uint32_t index;
	uint32_t type;
	uint32_t ctrl1;
	uint32_t ctrl2;
	uint32_t lower_base;
	uint32_t upper_base;
	uint32_t lower_limit;
	uint32_t upper_limit;
	uint32_t lower_target;
	uint32_t upper_target;
	uint32_t unr_region_off;
	bool     unroll;
	bool     increase_region_size;
};

struct qcom_pcie_io_ops {
	uint32_t (*rd32)(void *io_ctx, uint32_t space, uint32_t off);
	void     (*wr32)(void *io_ctx, uint32_t space, uint32_t off, uint32_t val);
	uint16_t (*rd16)(void *io_ctx, uint32_t space, uint32_t off);
	void     (*wr16)(void *io_ctx, uint32_t space, uint32_t off, uint16_t val);
	uint8_t  (*rd8)(void *io_ctx, uint32_t space, uint32_t off);
	void     (*wr8)(void *io_ctx, uint32_t space, uint32_t off, uint8_t val);
	void     (*delay_us)(void *io_ctx, uint32_t us);
};

struct qcom_pcie_hw {
	struct qcom_pcie_fdt_info      info;
	const struct qcom_pcie_io_ops *io;
	void                          *io_ctx;
	bool                           has_separate_atu;
	bool                           cfg_atu_valid;
	uint8_t                        last_cfg_bus;
	uint8_t                        last_cfg_devfn;
	uint32_t                       last_cfg_type;
};

static inline uint32_t
qcom_pcie_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

/*
 * Parse standard IEEE 1275 / Linux DT PCI `ranges` property into MMIO32,
 * MMIO64, and IO translation windows in `cfg`.
 */
static inline void
qcom_pcie_parse_ranges(nami_fdt_node_t node, struct nami_pcie_rc_config *cfg)
{
	if (cfg == NULL) {
		return;
	}
	uint32_t rlen = 0;
	const uint8_t *rprop = (const uint8_t *)nami_fdt_get_prop(node, "ranges", &rlen);
	if (rprop == NULL || rlen < 28u) {
		return;
	}
	uint32_t p_acells = 2u;
	nami_fdt_node_t parent = nami_fdt_parent(node);
	if (parent != NAMI_FDT_NODE_INVALID) {
		(void)nami_fdt_get_u32(parent, "#address-cells", &p_acells);
	}
	uint32_t c_acells = 3u, c_scells = 2u;
	(void)nami_fdt_get_u32(node, "#address-cells", &c_acells);
	(void)nami_fdt_get_u32(node, "#size-cells", &c_scells);
	if (c_acells != 3u || (p_acells != 1u && p_acells != 2u) ||
	    (c_scells != 1u && c_scells != 2u)) {
		return;
	}
	uint32_t stride = (c_acells + p_acells + c_scells) * 4u;
	for (uint32_t off = 0u; off + stride <= rlen; off += stride) {
		uint32_t child_hi = qcom_pcie_be32(rprop + off + 0u);
		uint64_t bus_addr = ((uint64_t)qcom_pcie_be32(rprop + off + 4u) << 32) |
		                    (uint64_t)qcom_pcie_be32(rprop + off + 8u);
		uint32_t p_off = off + 12u;
		uint64_t cpu_addr = (p_acells == 2u)
		    ? (((uint64_t)qcom_pcie_be32(rprop + p_off) << 32) |
		       (uint64_t)qcom_pcie_be32(rprop + p_off + 4u))
		    : (uint64_t)qcom_pcie_be32(rprop + p_off);
		uint32_t s_off = p_off + p_acells * 4u;
		uint64_t size = (c_scells == 2u)
		    ? (((uint64_t)qcom_pcie_be32(rprop + s_off) << 32) |
		       (uint64_t)qcom_pcie_be32(rprop + s_off + 4u))
		    : (uint64_t)qcom_pcie_be32(rprop + s_off);

		uint32_t ss = (child_hi >> 24) & 3u;
		if (ss == 1u && cfg->io_size == 0u) {
			cfg->io_bus_base = bus_addr;
			cfg->io_cpu_base = cpu_addr;
			cfg->io_size = size;
		} else if (ss == 2u && cfg->mmio32_size == 0u) {
			cfg->mmio32_bus_base = bus_addr;
			cfg->mmio32_cpu_base = cpu_addr;
			cfg->mmio32_size = size;
		} else if (ss == 3u && cfg->mmio64_size == 0u) {
			cfg->mmio64_bus_base = bus_addr;
			cfg->mmio64_cpu_base = cpu_addr;
			cfg->mmio64_size = size;
		}
	}
}

/*
 * Parse a Qualcomm DWC PCIe RC FDT node (`reg-names`, `ranges`, `msi-map`,
 * `bus-range`, `dma-coherent`, `perst-gpios`).
 * Requires at minimum `dbi` and `config` register spaces.
 */
static inline bool
qcom_pcie_parse_fdt_node(nami_fdt_node_t node, const char *matched_compat,
    uint16_t default_domain, struct qcom_pcie_fdt_info *out)
{
	if (node == NAMI_FDT_NODE_INVALID || out == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	out->node = node;
	out->compat = matched_compat;

	if (!nami_fdt_get_reg_by_name(node, "dbi", &out->dbi_pa, &out->dbi_size) ||
	    out->dbi_pa == 0u || out->dbi_size < 0x1000u) {
		return false;
	}
	if (!nami_fdt_get_reg_by_name(node, "config", &out->cfg_pa, &out->cfg_size) ||
	    out->cfg_pa == 0u || out->cfg_size < 0x1000u) {
		return false;
	}
	(void)nami_fdt_get_reg_by_name(node, "elbi", &out->elbi_pa, &out->elbi_size);
	(void)nami_fdt_get_reg_by_name(node, "parf", &out->parf_pa, &out->parf_size);
	(void)nami_fdt_get_reg_by_name(node, "atu", &out->atu_pa, &out->atu_size);

	/*
	 * iATU v2 unroll is present whenever DT exposes a dedicated `atu` region,
	 * or `dbi` spans past DWC_ATU_DEFAULT_OFFSET (0x300000), or the node uses
	 * SM8250/SM8350/SM8450/1.9.0/2.7.0 DWC 4.90+/5.x IP.
	 */
	out->atu_unroll = (out->atu_size >= DWC_ATU_UNR_STRIDE) ||
	                  (out->dbi_size >= DWC_ATU_DEFAULT_OFFSET + 0x1000u);

	struct nami_pcie_rc_config *cfg = &out->rc_cfg;
	uint32_t dom = default_domain;
	(void)nami_fdt_get_u32(node, "linux,pci-domain", &dom);
	cfg->domain = (uint16_t)dom;

	uint32_t b0 = 0u, b1 = 0xFFu;
	if (nami_fdt_get_u32_index(node, "bus-range", 0u, &b0) &&
	    nami_fdt_get_u32_index(node, "bus-range", 1u, &b1) &&
	    b0 <= b1 && b1 <= 255u) {
		cfg->bus_start = (uint8_t)b0;
		cfg->bus_end = (uint8_t)b1;
	} else {
		cfg->bus_start = 0u;
		cfg->bus_end = 0xFFu;
	}

	cfg->dma_coherent = (nami_fdt_get_prop(node, "dma-coherent", NULL) != NULL);
	if (!nami_fdt_get_u32(node, "phandle", &cfg->fdt_phandle)) {
		(void)nami_fdt_get_u32(node, "linux,phandle", &cfg->fdt_phandle);
	}

	/* Parse msi-map = <rid-base its-phandle msi-base length> */
	uint32_t mlen = 0u;
	const uint8_t *mprop = (const uint8_t *)nami_fdt_get_prop(node, "msi-map", &mlen);
	if (mprop != NULL && mlen >= 16u) {
		cfg->msi_rid_base = qcom_pcie_be32(mprop + 0u);
		cfg->its_phandle  = qcom_pcie_be32(mprop + 4u);
		cfg->msi_id_base  = qcom_pcie_be32(mprop + 8u);
		cfg->msi_id_len   = qcom_pcie_be32(mprop + 12u);
	}
	(void)nami_fdt_get_u32(node, "msi-map-mask", &cfg->msi_rid_mask);

	qcom_pcie_parse_ranges(node, cfg);

	/* Optional PERST# GPIO */
	nami_fdt_node_t gctrl = NAMI_FDT_NODE_INVALID;
	uint32_t gpin = 0u, gflags = 0u;
	if (nami_fdt_get_gpio(node, "perst-gpios", 0u, &gctrl, &gpin, &gflags) ||
	    nami_fdt_get_gpio(node, "perst-gpio", 0u, &gctrl, &gpin, &gflags)) {
		uint32_t gph = 0u;
		if (!nami_fdt_get_u32(gctrl, "phandle", &gph)) {
			(void)nami_fdt_get_u32(gctrl, "linux,phandle", &gph);
		}
		out->has_perst_gpio = true;
		out->perst_ctrl_phandle = gph;
		out->perst_pin = gpin;
		out->perst_flags = gflags;
	}
	return true;
}

/*
 * Compute DWC outbound iATU programming values for both iATU v2 (unrolled)
 * and legacy viewport modes. Pure function with zero side effects.
 */
static inline int
qcom_pcie_compute_atu_desc(uint32_t index, uint32_t type, uint64_t cpu_addr,
    uint64_t pci_addr, uint64_t size, bool unroll, struct qcom_pcie_atu_desc *out)
{
	if (out == NULL || size == 0u) {
		return EINVAL;
	}
	uint64_t limit = cpu_addr + size - 1ULL;
	if (limit < cpu_addr) {
		return EINVAL;
	}
	memset(out, 0, sizeof(*out));
	out->index = index;
	out->type = type & DWC_ATU_CTRL1_TYPE_MASK;
	out->unroll = unroll;
	out->unr_region_off = index * DWC_ATU_UNR_STRIDE;

	out->lower_base = (uint32_t)(cpu_addr & 0xFFFFFFFFULL);
	out->upper_base = (uint32_t)(cpu_addr >> 32);
	out->lower_limit = (uint32_t)(limit & 0xFFFFFFFFULL);
	out->upper_limit = (uint32_t)(limit >> 32);
	out->lower_target = (uint32_t)(pci_addr & 0xFFFFFFFFULL);
	out->upper_target = (uint32_t)(pci_addr >> 32);

	out->increase_region_size = (out->upper_limit != out->upper_base);
	out->ctrl1 = out->type |
	    (out->increase_region_size ? DWC_ATU_CTRL1_INCREASE_REGION_SIZE : 0u);
	out->ctrl2 = DWC_ATU_CTRL2_ENABLE;
	return 0;
}

static inline uint32_t
qcom_pcie_atu_rd32(const struct qcom_pcie_hw *hw, uint32_t reg_off)
{
	if (hw->has_separate_atu) {
		return hw->io->rd32(hw->io_ctx, QCOM_PCIE_SPACE_ATU, reg_off);
	}
	return hw->io->rd32(hw->io_ctx, QCOM_PCIE_SPACE_DBI, DWC_ATU_DEFAULT_OFFSET + reg_off);
}

static inline void
qcom_pcie_atu_wr32(const struct qcom_pcie_hw *hw, uint32_t reg_off, uint32_t val)
{
	if (hw->has_separate_atu) {
		hw->io->wr32(hw->io_ctx, QCOM_PCIE_SPACE_ATU, reg_off, val);
	} else {
		hw->io->wr32(hw->io_ctx, QCOM_PCIE_SPACE_DBI, DWC_ATU_DEFAULT_OFFSET + reg_off, val);
	}
}

/*
 * Program an outbound iATU viewport (unrolled v2 or legacy viewport) and poll
 * for DWC_ATU_CTRL2_ENABLE readback confirmation.
 */
static inline int
qcom_pcie_program_outbound_atu(struct qcom_pcie_hw *hw, uint32_t index, uint32_t type,
    uint64_t cpu_addr, uint64_t pci_addr, uint64_t size)
{
	if (hw == NULL || hw->io == NULL || hw->io->rd32 == NULL || hw->io->wr32 == NULL) {
		return EINVAL;
	}
	struct qcom_pcie_atu_desc desc;
	int rc = qcom_pcie_compute_atu_desc(index, type, cpu_addr, pci_addr, size,
	    hw->info.atu_unroll, &desc);
	if (rc != 0) {
		return rc;
	}

	if (desc.unroll) {
		uint32_t base = desc.unr_region_off;
		qcom_pcie_atu_wr32(hw, base + DWC_ATU_UNR_LOWER_BASE, desc.lower_base);
		qcom_pcie_atu_wr32(hw, base + DWC_ATU_UNR_UPPER_BASE, desc.upper_base);
		qcom_pcie_atu_wr32(hw, base + DWC_ATU_UNR_LOWER_LIMIT, desc.lower_limit);
		qcom_pcie_atu_wr32(hw, base + DWC_ATU_UNR_UPPER_LIMIT, desc.upper_limit);
		qcom_pcie_atu_wr32(hw, base + DWC_ATU_UNR_LOWER_TARGET, desc.lower_target);
		qcom_pcie_atu_wr32(hw, base + DWC_ATU_UNR_UPPER_TARGET, desc.upper_target);
		qcom_pcie_atu_wr32(hw, base + DWC_ATU_UNR_REGION_CTRL1, desc.ctrl1);
		qcom_pcie_atu_wr32(hw, base + DWC_ATU_UNR_REGION_CTRL2, desc.ctrl2);

		for (uint32_t i = 0; i < QCOM_PCIE_ATU_ENABLE_RETRIES; i++) {
			if ((qcom_pcie_atu_rd32(hw, base + DWC_ATU_UNR_REGION_CTRL2) &
			     DWC_ATU_CTRL2_ENABLE) != 0u) {
				return 0;
			}
			if (hw->io->delay_us != NULL) {
				hw->io->delay_us(hw->io_ctx, 10u);
			}
		}
		return ETIMEDOUT;
	}

	/* Legacy viewport mode (DBI + 0x900) */
	hw->io->wr32(hw->io_ctx, QCOM_PCIE_SPACE_DBI, DWC_IATU_VIEWPORT,
	    DWC_IATU_REGION_OUTBOUND | desc.index);
	hw->io->wr32(hw->io_ctx, QCOM_PCIE_SPACE_DBI, DWC_IATU_LOWER_BASE, desc.lower_base);
	hw->io->wr32(hw->io_ctx, QCOM_PCIE_SPACE_DBI, DWC_IATU_UPPER_BASE, desc.upper_base);
	hw->io->wr32(hw->io_ctx, QCOM_PCIE_SPACE_DBI, DWC_IATU_LIMIT, desc.lower_limit);
	hw->io->wr32(hw->io_ctx, QCOM_PCIE_SPACE_DBI, DWC_IATU_LOWER_TARGET, desc.lower_target);
	hw->io->wr32(hw->io_ctx, QCOM_PCIE_SPACE_DBI, DWC_IATU_UPPER_TARGET, desc.upper_target);
	hw->io->wr32(hw->io_ctx, QCOM_PCIE_SPACE_DBI, DWC_IATU_CR1, desc.ctrl1);
	hw->io->wr32(hw->io_ctx, QCOM_PCIE_SPACE_DBI, DWC_IATU_CR2, desc.ctrl2);

	for (uint32_t i = 0; i < QCOM_PCIE_ATU_ENABLE_RETRIES; i++) {
		if ((hw->io->rd32(hw->io_ctx, QCOM_PCIE_SPACE_DBI, DWC_IATU_CR2) &
		     DWC_ATU_CTRL2_ENABLE) != 0u) {
			return 0;
		}
		if (hw->io->delay_us != NULL) {
			hw->io->delay_us(hw->io_ctx, 10u);
		}
	}
	return ETIMEDOUT;
}

/*
 * Program outbound MEM32 (region 0) and optional MEM64 (region 2) translation
 * windows parsed from DT `ranges`.
 */
static inline int
qcom_pcie_setup_mem_windows(struct qcom_pcie_hw *hw)
{
	if (hw == NULL) {
		return EINVAL;
	}
	const struct nami_pcie_rc_config *c = &hw->info.rc_cfg;
	if (c->mmio32_size > 0u) {
		int rc = qcom_pcie_program_outbound_atu(hw, DWC_ATU_REGION_MEM32,
		    DWC_ATU_TYPE_MEM, c->mmio32_cpu_base, c->mmio32_bus_base, c->mmio32_size);
		if (rc != 0) {
			return rc;
		}
	}
	if (c->mmio64_size > 0u) {
		int rc = qcom_pcie_program_outbound_atu(hw, DWC_ATU_REGION_MEM64,
		    DWC_ATU_TYPE_MEM, c->mmio64_cpu_base, c->mmio64_bus_base, c->mmio64_size);
		if (rc != 0) {
			return rc;
		}
	}
	return 0;
}

/*
 * Check physical + data-link layer readiness:
 *   1. If PARF is mapped, require PCIE20_PARF_LTSSM.LTSSM_EN (bit 8).
 *   2. Require DWC PORT_LOGIC_DEBUG_R1 (0x72C): SMLH_LINK_UP (bit 4) set and
 *      LINK_IN_TRAINING (bit 29) clear.
 */
static inline bool
qcom_pcie_link_up_hw(const struct qcom_pcie_hw *hw)
{
	if (hw == NULL || hw->io == NULL || hw->io->rd32 == NULL) {
		return false;
	}
	if (hw->info.parf_size >= QCOM_PARF_LTSSM + 4u) {
		uint32_t ltssm = hw->io->rd32(hw->io_ctx, QCOM_PCIE_SPACE_PARF, QCOM_PARF_LTSSM);
		if ((ltssm & QCOM_PARF_LTSSM_EN) == 0u) {
			return false;
		}
	}
	uint32_t dbg1 = hw->io->rd32(hw->io_ctx, QCOM_PCIE_SPACE_DBI, DWC_PORT_DEBUG1);
	return ((dbg1 & DWC_PORT_DEBUG1_LINK_UP_MASK) == DWC_PORT_DEBUG1_SMLH_LINK_UP);
}

static inline uint32_t
qcom_pcie_all_ones(uint8_t width)
{
	if (width == 1u) return 0xFFu;
	if (width == 2u) return 0xFFFFu;
	return 0xFFFFFFFFu;
}

static inline int
qcom_pcie_read_space(const struct qcom_pcie_hw *hw, uint32_t space, uint16_t reg,
    uint8_t width, uint32_t *val_out)
{
	switch (width) {
	case 1u:
		if (hw->io->rd8 != NULL) {
			*val_out = hw->io->rd8(hw->io_ctx, space, reg);
		} else {
			uint32_t w = hw->io->rd32(hw->io_ctx, space, reg & ~3u);
			*val_out = (w >> ((reg & 3u) * 8u)) & 0xFFu;
		}
		return 0;
	case 2u:
		if ((reg & 1u) != 0u) return EINVAL;
		if (hw->io->rd16 != NULL) {
			*val_out = hw->io->rd16(hw->io_ctx, space, reg);
		} else {
			uint32_t w = hw->io->rd32(hw->io_ctx, space, reg & ~3u);
			*val_out = (w >> ((reg & 2u) * 8u)) & 0xFFFFu;
		}
		return 0;
	case 4u:
		if ((reg & 3u) != 0u) return EINVAL;
		*val_out = hw->io->rd32(hw->io_ctx, space, reg);
		return 0;
	default:
		return EINVAL;
	}
}

static inline int
qcom_pcie_write_space(const struct qcom_pcie_hw *hw, uint32_t space, uint16_t reg,
    uint8_t width, uint32_t val)
{
	switch (width) {
	case 1u:
		if (hw->io->wr8 != NULL) {
			hw->io->wr8(hw->io_ctx, space, reg, (uint8_t)val);
		} else {
			uint32_t off = reg & ~3u;
			uint32_t shift = (reg & 3u) * 8u;
			uint32_t cur = hw->io->rd32(hw->io_ctx, space, off);
			cur = (cur & ~(0xFFu << shift)) | ((val & 0xFFu) << shift);
			hw->io->wr32(hw->io_ctx, space, off, cur);
		}
		return 0;
	case 2u:
		if ((reg & 1u) != 0u) return EINVAL;
		if (hw->io->wr16 != NULL) {
			hw->io->wr16(hw->io_ctx, space, reg, (uint16_t)val);
		} else {
			uint32_t off = reg & ~3u;
			uint32_t shift = (reg & 2u) * 8u;
			uint32_t cur = hw->io->rd32(hw->io_ctx, space, off);
			cur = (cur & ~(0xFFFFu << shift)) | ((val & 0xFFFFu) << shift);
			hw->io->wr32(hw->io_ctx, space, off, cur);
		}
		return 0;
	case 4u:
		if ((reg & 3u) != 0u) return EINVAL;
		hw->io->wr32(hw->io_ctx, space, reg, val);
		return 0;
	default:
		return EINVAL;
	}
}

/*
 * Determine the target space and (if outbound CFG0/CFG1) program the CFG iATU
 * viewport for (bus, devfn). Returns:
 *   0  -> access space written to *space_out (DBI or CFG)
 *   1  -> non-existent slot (caller returns all-ones on read, 0 on write)
 *  >1  -> error errno
 */
static inline int
qcom_pcie_select_cfg_target(struct qcom_pcie_hw *hw, uint8_t bus, uint8_t devfn,
    uint32_t *space_out)
{
	uint8_t root_bus = hw->info.rc_cfg.bus_start;
	uint8_t slot = NAMI_PCI_SLOT(devfn);

	if (bus < root_bus || bus > hw->info.rc_cfg.bus_end) {
		return 1;
	}
	if (bus == root_bus) {
		if (slot != 0u) {
			return 1; /* Root bus only hosts the Root Port at slot 0 */
		}
		*space_out = QCOM_PCIE_SPACE_DBI;
		return 0;
	}
	if (!qcom_pcie_link_up_hw(hw)) {
		return 1; /* Never touch outbound CFG window when link is down */
	}
	uint32_t atu_type;
	if (bus == (uint8_t)(root_bus + 1u)) {
		if (slot != 0u) {
			return 1; /* Point-to-point PCIe link has only device 0 on secondary bus */
		}
		atu_type = DWC_ATU_TYPE_CFG0;
	} else {
		atu_type = DWC_ATU_TYPE_CFG1;
	}

	if (!hw->cfg_atu_valid || hw->last_cfg_bus != bus ||
	    hw->last_cfg_devfn != devfn || hw->last_cfg_type != atu_type) {
		uint64_t win_sz = hw->info.cfg_size;
		if (win_sz > 0x10000ULL) {
			win_sz = 0x10000ULL;
		}
		int rc = qcom_pcie_program_outbound_atu(hw, DWC_ATU_REGION_CFG, atu_type,
		    hw->info.cfg_pa, DWC_ATU_BDF_TARGET(bus, devfn), win_sz);
		if (rc != 0) {
			return rc;
		}
		hw->cfg_atu_valid = true;
		hw->last_cfg_bus = bus;
		hw->last_cfg_devfn = devfn;
		hw->last_cfg_type = atu_type;
	}
	*space_out = QCOM_PCIE_SPACE_CFG;
	return 0;
}

static inline int
qcom_pcie_cfg_read_hw(struct qcom_pcie_hw *hw, uint8_t bus, uint8_t devfn,
    uint16_t reg, uint8_t width, uint32_t *val_out)
{
	if (hw == NULL || hw->io == NULL || val_out == NULL || reg >= 4096u) {
		return EINVAL;
	}
	uint32_t space = 0u;
	int sel = qcom_pcie_select_cfg_target(hw, bus, devfn, &space);
	if (sel == 1) {
		*val_out = qcom_pcie_all_ones(width);
		return 0;
	}
	if (sel != 0) {
		return sel;
	}
	return qcom_pcie_read_space(hw, space, reg, width, val_out);
}

static inline int
qcom_pcie_cfg_write_hw(struct qcom_pcie_hw *hw, uint8_t bus, uint8_t devfn,
    uint16_t reg, uint8_t width, uint32_t val)
{
	if (hw == NULL || hw->io == NULL || reg >= 4096u) {
		return EINVAL;
	}
	uint32_t space = 0u;
	int sel = qcom_pcie_select_cfg_target(hw, bus, devfn, &space);
	if (sel == 1) {
		return 0;
	}
	if (sel != 0) {
		return sel;
	}
	return qcom_pcie_write_space(hw, space, reg, width, val);
}

/*
 * PARF LTSSM reset/re-arm sequence (safe when PARF is mapped; callers toggle
 * PERST# GPIO around this helper when `has_perst_gpio` is true).
 */
static inline int
qcom_pcie_parf_rearm_ltssm(struct qcom_pcie_hw *hw)
{
	if (hw == NULL || hw->io == NULL || hw->io->rd32 == NULL || hw->io->wr32 == NULL) {
		return EINVAL;
	}
	hw->cfg_atu_valid = false;
	if (hw->info.parf_size < QCOM_PARF_LTSSM + 4u) {
		return ENOTSUP;
	}
	uint32_t ltssm = hw->io->rd32(hw->io_ctx, QCOM_PCIE_SPACE_PARF, QCOM_PARF_LTSSM);
	hw->io->wr32(hw->io_ctx, QCOM_PCIE_SPACE_PARF, QCOM_PARF_LTSSM,
	    ltssm & ~QCOM_PARF_LTSSM_EN);
	if (hw->io->delay_us != NULL) {
		hw->io->delay_us(hw->io_ctx, 1000u);
	}
	if (hw->info.parf_size >= QCOM_PARF_DEVICE_TYPE + 4u) {
		hw->io->wr32(hw->io_ctx, QCOM_PCIE_SPACE_PARF, QCOM_PARF_DEVICE_TYPE,
		    QCOM_PARF_DEVICE_TYPE_RC);
	}
	hw->io->wr32(hw->io_ctx, QCOM_PCIE_SPACE_PARF, QCOM_PARF_LTSSM,
	    ltssm | QCOM_PARF_LTSSM_EN);
	return 0;
}

#ifdef __cplusplus
}
#endif

#endif /* !_NAMI_QCOM_PCIE_HW_H_ */
