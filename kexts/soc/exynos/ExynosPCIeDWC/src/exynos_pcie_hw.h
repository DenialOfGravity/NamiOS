/*
 * exynos_pcie_hw.h — Samsung Exynos / Google Tensor G2 (GS201) Synopsys
 * DesignWare PCIe Gen3 Root Complex register definitions, FDT parser,
 * ELBI/LTSSM state decoding, iATU v2/legacy viewport math, and dual-compiled
 * ECAM config-space helpers (SYS-78 Phase 2).
 *
 * Grounded in:
 *   - Upstream Linux `drivers/pci/controller/dwc/pci-exynos.c` (Exynos ELBI
 *     IRQ/LTSSM/RDLH_LINKUP/DBI-access registers)
 *   - Upstream Linux `drivers/pci/controller/dwc/pcie-designware.h` &
 *     `pcie-designware-host.c` (Port Logic DEBUG0/DEBUG1, unrolled iATU v2 at
 *     DBI + 0x300000, legacy viewport at DBI + 0x900, CFG0/CFG1/MEM outbound)
 *   - Pixel 7 Pro (`cheetah` / GS201 B0) merged FDT (`samsung,exynos-pcie-rc`:
 *     ch0 Exynos Modem 5300 Gen3 x2, ch1 Broadcom BCM4389 Wi-Fi 6E Gen2 x1)
 *
 * Pure C11/C++20 header with zero XNU-private dependencies; dual-compiled in
 * ExynosPCIeDWC.kext (KERNEL) and standalone host ASan/UBSan unit tests (!KERNEL).
 */
#ifndef _EXYNOS_PCIE_HW_H_
#define _EXYNOS_PCIE_HW_H_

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
 * Samsung Exynos PCIe ELBI wrapper registers (Linux pci-exynos.c & GS101/201)
 * ========================================================================== */

#define EXYNOS_ELBI_IRQ_PULSE                 0x0000u
#define EXYNOS_ELBI_IRQ_LEVEL                 0x0004u
#define EXYNOS_ELBI_IRQ_SPECIAL               0x0008u
#define EXYNOS_ELBI_IRQ_EN_PULSE              0x000Cu
#define EXYNOS_ELBI_IRQ_EN_LEVEL              0x0010u
#define EXYNOS_ELBI_IRQ_EN_SPECIAL            0x0014u
#define EXYNOS_ELBI_SW_WAKE                   0x0018u

#define EXYNOS_ELBI_APP_LTSSM_ENABLE          0x0054u
#define EXYNOS_ELBI_LTSSM_DISABLE             0x00000000u
#define EXYNOS_ELBI_LTSSM_ENABLE              (1u << 0)

#define EXYNOS_ELBI_RDLH_LINKUP               0x0074u
#define EXYNOS_ELBI_RDLH_LINKUP_MASK          0x0000003Fu
#define EXYNOS_ELBI_XMLH_LINKUP               (1u << 4)
#define EXYNOS_ELBI_RDLH_LINKUP_BIT           (1u << 5)

#define EXYNOS_ELBI_SLV_AWMISC                0x011Cu
#define EXYNOS_ELBI_SLV_ARMISC                0x0120u
#define EXYNOS_ELBI_SLV_DBI_ENABLE            (1u << 21)

/* Standard DWC LTSSM state codes (PORT_DEBUG0[5:0] & ELBI_RDLH_LINKUP[5:0]) */
#define EXYNOS_LTSSM_DETECT_QUIET             0x00u
#define EXYNOS_LTSSM_DETECT_ACT               0x01u
#define EXYNOS_LTSSM_POLL_ACTIVE              0x02u
#define EXYNOS_LTSSM_POLL_COMPLIANCE          0x03u
#define EXYNOS_LTSSM_POLL_CONFIG              0x04u
#define EXYNOS_LTSSM_PRE_DETECT_QUIET         0x05u
#define EXYNOS_LTSSM_DETECT_WAIT              0x06u
#define EXYNOS_LTSSM_CFG_LINKWD_START         0x07u
#define EXYNOS_LTSSM_CFG_LINKWD_ACEPT         0x08u
#define EXYNOS_LTSSM_CFG_LANENUM_WAIT         0x09u
#define EXYNOS_LTSSM_CFG_LANENUM_ACEPT        0x0Au
#define EXYNOS_LTSSM_CFG_COMPLETE             0x0Bu
#define EXYNOS_LTSSM_CFG_IDLE                 0x0Cu
#define EXYNOS_LTSSM_RCVRY_LOCK               0x0Du
#define EXYNOS_LTSSM_RCVRY_SPEED              0x0Eu
#define EXYNOS_LTSSM_RCVRY_RCVRCFG            0x0Fu
#define EXYNOS_LTSSM_RCVRY_IDLE               0x10u
#define EXYNOS_LTSSM_L0                       0x11u
#define EXYNOS_LTSSM_L0S                      0x12u
#define EXYNOS_LTSSM_L123_SEND_EIDLE          0x13u
#define EXYNOS_LTSSM_L1_IDLE                  0x14u
#define EXYNOS_LTSSM_L2_IDLE                  0x15u
#define EXYNOS_LTSSM_L2_WAKE                  0x16u
#define EXYNOS_LTSSM_DISABLED_ENTRY           0x17u
#define EXYNOS_LTSSM_DISABLED_IDLE            0x18u
#define EXYNOS_LTSSM_DISABLED                 0x19u
#define EXYNOS_LTSSM_HOT_RESET                0x1Fu

/* GS201 FDT `ep-device-type` values (cheetah_mp_merged.dts) */
#define EXYNOS_PCIE_EP_UNKNOWN                0u
#define EXYNOS_PCIE_EP_WLAN                   1u /* Broadcom BCM4389 Wi-Fi 6E (RC1) */
#define EXYNOS_PCIE_EP_MODEM                  4u /* Samsung Exynos Modem 5300 (RC0) */

/* ==========================================================================
 * Synopsys DesignWare DBI / Port Logic / iATU registers
 * ========================================================================== */

#define EXYNOS_DWC_PORT_LINK_CONTROL          0x0710u
#define EXYNOS_DWC_PORT_DEBUG0                0x0728u
#define EXYNOS_DWC_PORT_DEBUG0_LTSSM_MASK     0x0000003Fu
#define EXYNOS_DWC_PORT_DEBUG1                0x072Cu
#define EXYNOS_DWC_PORT_DEBUG1_SMLH_LINK_UP   (1u << 4)
#define EXYNOS_DWC_PORT_DEBUG1_IN_TRAINING    (1u << 29)
#define EXYNOS_DWC_PORT_DEBUG1_LINK_MASK      (EXYNOS_DWC_PORT_DEBUG1_SMLH_LINK_UP | \
                                               EXYNOS_DWC_PORT_DEBUG1_IN_TRAINING)

#define EXYNOS_DWC_MISC_CONTROL_1             0x08BCu
#define EXYNOS_DWC_DBI_RO_WR_EN               (1u << 0)

/* Legacy iATU viewport registers (DWC core < 4.80, DBI + 0x900) */
#define EXYNOS_DWC_IATU_VIEWPORT              0x0900u
#define EXYNOS_DWC_IATU_REGION_OUTBOUND       0x00000000u
#define EXYNOS_DWC_IATU_REGION_INBOUND        (1u << 31)
#define EXYNOS_DWC_IATU_CR1                   0x0904u
#define EXYNOS_DWC_IATU_CR2                   0x0908u
#define EXYNOS_DWC_IATU_LOWER_BASE            0x090Cu
#define EXYNOS_DWC_IATU_UPPER_BASE            0x0910u
#define EXYNOS_DWC_IATU_LIMIT                 0x0914u
#define EXYNOS_DWC_IATU_LOWER_TARGET          0x0918u
#define EXYNOS_DWC_IATU_UPPER_TARGET          0x091Cu

/* Unrolled iATU v2 registers (DWC core >= 4.80, default DBI + 0x300000) */
#define EXYNOS_DWC_ATU_DEFAULT_OFFSET         0x00300000u
#define EXYNOS_DWC_ATU_UNR_STRIDE             0x0200u
#define EXYNOS_DWC_ATU_UNR_REGION_CTRL1       0x0000u
#define EXYNOS_DWC_ATU_UNR_REGION_CTRL2       0x0004u
#define EXYNOS_DWC_ATU_UNR_LOWER_BASE         0x0008u
#define EXYNOS_DWC_ATU_UNR_UPPER_BASE         0x000Cu
#define EXYNOS_DWC_ATU_UNR_LOWER_LIMIT        0x0010u
#define EXYNOS_DWC_ATU_UNR_LOWER_TARGET       0x0014u
#define EXYNOS_DWC_ATU_UNR_UPPER_TARGET       0x0018u
#define EXYNOS_DWC_ATU_UNR_UPPER_LIMIT        0x0020u

/* iATU TLP types & control bits */
#define EXYNOS_DWC_ATU_TYPE_MEM               0x0u
#define EXYNOS_DWC_ATU_TYPE_IO                0x2u
#define EXYNOS_DWC_ATU_TYPE_CFG0              0x4u
#define EXYNOS_DWC_ATU_TYPE_CFG1              0x5u

#define EXYNOS_DWC_ATU_CTRL1_TYPE_MASK        0x1Fu
#define EXYNOS_DWC_ATU_CTRL1_INCREASE_SIZE    (1u << 13)
#define EXYNOS_DWC_ATU_CTRL2_ENABLE           (1u << 31)

/* Outbound iATU region allocation */
#define EXYNOS_DWC_ATU_REGION_MEM32           0u
#define EXYNOS_DWC_ATU_REGION_CFG             1u
#define EXYNOS_DWC_ATU_REGION_MEM64           2u

/* Standard PCIe DWC outbound CFG target address encoding */
#define EXYNOS_DWC_ATU_BDF_TARGET(bus, devfn) \
	((((uint64_t)(bus) & 0xFFULL) << 24) | \
	 (((uint64_t)NAMI_PCI_SLOT(devfn) & 0x1FULL) << 19) | \
	 (((uint64_t)NAMI_PCI_FUNC(devfn) & 0x07ULL) << 16))

#define EXYNOS_PCIE_MAX_CONTROLLERS           4u
#define EXYNOS_PCIE_ATU_ENABLE_RETRIES        20u
#define EXYNOS_PCIE_LINK_POLL_RETRIES         100u

/* ==========================================================================
 * Parsed FDT controller descriptor & MMIO abstraction (host & kernel)
 * ========================================================================== */

enum exynos_pcie_reg_space {
	EXYNOS_PCIE_SPACE_DBI    = 0u,
	EXYNOS_PCIE_SPACE_ELBI   = 1u,
	EXYNOS_PCIE_SPACE_CFG    = 2u,
	EXYNOS_PCIE_SPACE_ATU    = 3u,
	EXYNOS_PCIE_SPACE_PHY    = 4u,
	EXYNOS_PCIE_SPACE_SYSREG = 5u,
	EXYNOS_PCIE_SPACE_PCS    = 6u,
	EXYNOS_PCIE_SPACE_IA     = 7u,
};

struct exynos_pcie_fdt_info {
	nami_fdt_node_t            node;
	const char                *compat;
	uint64_t                   elbi_pa;
	uint64_t                   elbi_size;
	uint64_t                   dbi_pa;
	uint64_t                   dbi_size;
	uint64_t                   cfg_pa;
	uint64_t                   cfg_size;
	uint64_t                   atu_pa;
	uint64_t                   atu_size;
	uint64_t                   phy_pa;
	uint64_t                   phy_size;
	uint64_t                   sysreg_pa;
	uint64_t                   sysreg_size;
	uint64_t                   pcs_pa;
	uint64_t                   pcs_size;
	uint64_t                   ia_pa;
	uint64_t                   ia_size;
	bool                       atu_unroll;
	uint32_t                   ch_num;
	uint32_t                   ep_device_type;
	uint32_t                   max_link_speed;
	uint32_t                   num_lanes;
	uint32_t                   ip_ver;
	uint32_t                   pmu_offset;
	uint32_t                   irq_intid;
	bool                       has_irq;
	bool                       has_perst_gpio;
	uint32_t                   perst_ctrl_phandle;
	uint32_t                   perst_pin;
	uint32_t                   perst_flags;
	struct nami_pcie_rc_config rc_cfg;
};

struct exynos_pcie_atu_desc {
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

struct exynos_pcie_io_ops {
	uint32_t (*rd32)(void *io_ctx, uint32_t space, uint32_t off);
	void     (*wr32)(void *io_ctx, uint32_t space, uint32_t off, uint32_t val);
	uint16_t (*rd16)(void *io_ctx, uint32_t space, uint32_t off);
	void     (*wr16)(void *io_ctx, uint32_t space, uint32_t off, uint16_t val);
	uint8_t  (*rd8)(void *io_ctx, uint32_t space, uint32_t off);
	void     (*wr8)(void *io_ctx, uint32_t space, uint32_t off, uint8_t val);
	void     (*delay_us)(void *io_ctx, uint32_t us);
};

struct exynos_pcie_hw {
	struct exynos_pcie_fdt_info      info;
	const struct exynos_pcie_io_ops *io;
	void                            *io_ctx;
	bool                             has_separate_atu;
	bool                             cfg_atu_valid;
	uint8_t                          last_cfg_bus;
	uint8_t                          last_cfg_devfn;
	uint32_t                         last_cfg_type;
};

static inline uint32_t
exynos_pcie_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static inline const char *
exynos_pcie_ltssm_state_name(uint32_t state)
{
	switch (state & EXYNOS_DWC_PORT_DEBUG0_LTSSM_MASK) {
	case EXYNOS_LTSSM_DETECT_QUIET:     return "DETECT_QUIET";
	case EXYNOS_LTSSM_DETECT_ACT:       return "DETECT_ACT";
	case EXYNOS_LTSSM_POLL_ACTIVE:      return "POLL_ACTIVE";
	case EXYNOS_LTSSM_POLL_COMPLIANCE:  return "POLL_COMPLIANCE";
	case EXYNOS_LTSSM_POLL_CONFIG:      return "POLL_CONFIG";
	case EXYNOS_LTSSM_PRE_DETECT_QUIET: return "PRE_DETECT_QUIET";
	case EXYNOS_LTSSM_DETECT_WAIT:      return "DETECT_WAIT";
	case EXYNOS_LTSSM_CFG_LINKWD_START: return "CFG_LINKWD_START";
	case EXYNOS_LTSSM_CFG_LINKWD_ACEPT: return "CFG_LINKWD_ACEPT";
	case EXYNOS_LTSSM_CFG_LANENUM_WAIT: return "CFG_LANENUM_WAIT";
	case EXYNOS_LTSSM_CFG_LANENUM_ACEPT:return "CFG_LANENUM_ACEPT";
	case EXYNOS_LTSSM_CFG_COMPLETE:     return "CFG_COMPLETE";
	case EXYNOS_LTSSM_CFG_IDLE:         return "CFG_IDLE";
	case EXYNOS_LTSSM_RCVRY_LOCK:       return "RCVRY_LOCK";
	case EXYNOS_LTSSM_RCVRY_SPEED:      return "RCVRY_SPEED";
	case EXYNOS_LTSSM_RCVRY_RCVRCFG:    return "RCVRY_RCVRCFG";
	case EXYNOS_LTSSM_RCVRY_IDLE:       return "RCVRY_IDLE";
	case EXYNOS_LTSSM_L0:               return "L0";
	case EXYNOS_LTSSM_L0S:              return "L0S";
	case EXYNOS_LTSSM_L123_SEND_EIDLE:  return "L123_SEND_EIDLE";
	case EXYNOS_LTSSM_L1_IDLE:          return "L1_IDLE";
	case EXYNOS_LTSSM_L2_IDLE:          return "L2_IDLE";
	case EXYNOS_LTSSM_L2_WAKE:          return "L2_WAKE";
	case EXYNOS_LTSSM_DISABLED_ENTRY:   return "DISABLED_ENTRY";
	case EXYNOS_LTSSM_DISABLED_IDLE:    return "DISABLED_IDLE";
	case EXYNOS_LTSSM_DISABLED:         return "DISABLED";
	case EXYNOS_LTSSM_HOT_RESET:        return "HOT_RESET";
	default:                            return "UNKNOWN";
	}
}

static inline const char *
exynos_pcie_ep_role_name(uint32_t ep_type)
{
	switch (ep_type) {
	case EXYNOS_PCIE_EP_WLAN:  return "wlan";
	case EXYNOS_PCIE_EP_MODEM: return "modem";
	default:                   return "generic";
	}
}

/*
 * Parse standard IEEE 1275 / Linux DT PCI `ranges` property into IO, MEM32,
 * and MEM64 translation windows (handles both non-relocatable 0x82000000
 * GS201 ranges and standard 0x02000000 / 0x03000000 ranges).
 */
static inline void
exynos_pcie_parse_ranges(nami_fdt_node_t node, struct nami_pcie_rc_config *cfg)
{
	if (cfg == NULL) {
		return;
	}
	uint32_t rlen = 0u;
	const uint8_t *rprop = (const uint8_t *)nami_fdt_get_prop(node, "ranges", &rlen);
	if (rprop == NULL || rlen < 20u) {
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
		uint32_t child_hi = exynos_pcie_be32(rprop + off + 0u);
		uint64_t bus_addr = ((uint64_t)exynos_pcie_be32(rprop + off + 4u) << 32) |
		                    (uint64_t)exynos_pcie_be32(rprop + off + 8u);
		uint32_t p_off = off + 12u;
		uint64_t cpu_addr = (p_acells == 2u)
		    ? (((uint64_t)exynos_pcie_be32(rprop + p_off) << 32) |
		       (uint64_t)exynos_pcie_be32(rprop + p_off + 4u))
		    : (uint64_t)exynos_pcie_be32(rprop + p_off);
		uint32_t s_off = p_off + p_acells * 4u;
		uint64_t size = (c_scells == 2u)
		    ? (((uint64_t)exynos_pcie_be32(rprop + s_off) << 32) |
		       (uint64_t)exynos_pcie_be32(rprop + s_off + 4u))
		    : (uint64_t)exynos_pcie_be32(rprop + s_off);

		uint32_t ss = (child_hi >> 24) & 3u;
		if (ss == 1u && cfg->io_size == 0ULL) {
			cfg->io_bus_base = bus_addr;
			cfg->io_cpu_base = cpu_addr;
			cfg->io_size = size;
		} else if (ss == 2u && cfg->mmio32_size == 0ULL) {
			cfg->mmio32_bus_base = bus_addr;
			cfg->mmio32_cpu_base = cpu_addr;
			cfg->mmio32_size = size;
		} else if (ss == 3u && cfg->mmio64_size == 0ULL) {
			cfg->mmio64_bus_base = bus_addr;
			cfg->mmio64_cpu_base = cpu_addr;
			cfg->mmio64_size = size;
		}
	}
}

/*
 * Parse a Samsung Exynos / GS101 / GS201 DWC PCIe RC FDT node.
 * Requires `elbi`, `dbi`, and `config` register regions (`reg-names`).
 */
static inline bool
exynos_pcie_parse_fdt_node(nami_fdt_node_t node, const char *matched_compat,
    uint16_t default_domain, struct exynos_pcie_fdt_info *out)
{
	if (node == NAMI_FDT_NODE_INVALID || out == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	out->node = node;
	out->compat = matched_compat;

	if (!nami_fdt_get_reg_by_name(node, "elbi", &out->elbi_pa, &out->elbi_size) ||
	    out->elbi_pa == 0ULL || out->elbi_size < 0x100u) {
		return false;
	}
	if (!nami_fdt_get_reg_by_name(node, "dbi", &out->dbi_pa, &out->dbi_size) ||
	    out->dbi_pa == 0ULL || out->dbi_size < 0x1000u) {
		return false;
	}
	if (!nami_fdt_get_reg_by_name(node, "config", &out->cfg_pa, &out->cfg_size) ||
	    out->cfg_pa == 0ULL || out->cfg_size < 0x1000u) {
		return false;
	}
	(void)nami_fdt_get_reg_by_name(node, "atu", &out->atu_pa, &out->atu_size);
	(void)nami_fdt_get_reg_by_name(node, "phy", &out->phy_pa, &out->phy_size);
	(void)nami_fdt_get_reg_by_name(node, "sysreg", &out->sysreg_pa, &out->sysreg_size);
	(void)nami_fdt_get_reg_by_name(node, "pcs", &out->pcs_pa, &out->pcs_size);
	(void)nami_fdt_get_reg_by_name(node, "ia", &out->ia_pa, &out->ia_size);

	/*
	 * GS101/GS201 DBI spans 0x301000 (with unrolled iATU v2 at +0x300000);
	 * separate `atu` region is also supported.
	 */
	out->atu_unroll = (out->atu_size >= EXYNOS_DWC_ATU_UNR_STRIDE) ||
	                  (out->dbi_size >= EXYNOS_DWC_ATU_DEFAULT_OFFSET + 0x1000u);

	out->ch_num = default_domain;
	(void)nami_fdt_get_u32(node, "ch-num", &out->ch_num);
	(void)nami_fdt_get_u32(node, "ep-device-type", &out->ep_device_type);
	(void)nami_fdt_get_u32(node, "max-link-speed", &out->max_link_speed);
	(void)nami_fdt_get_u32(node, "num-lanes", &out->num_lanes);
	(void)nami_fdt_get_u32(node, "ip-ver", &out->ip_ver);
	(void)nami_fdt_get_u32(node, "pmu-offset", &out->pmu_offset);
	out->has_irq = nami_fdt_get_irq(node, 0u, &out->irq_intid);

	struct nami_pcie_rc_config *cfg = &out->rc_cfg;
	uint32_t dom = out->ch_num;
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

	/* Honor both standard boolean `dma-coherent` and GS201 `use-cache-coherency = "true"` */
	bool coh = (nami_fdt_get_prop(node, "dma-coherent", NULL) != NULL);
	if (!coh) {
		const char *ucc = nami_fdt_get_string(node, "use-cache-coherency");
		if (ucc != NULL && strcmp(ucc, "true") == 0) {
			coh = true;
		}
	}
	cfg->dma_coherent = coh;

	if (!nami_fdt_get_u32(node, "phandle", &cfg->fdt_phandle)) {
		(void)nami_fdt_get_u32(node, "linux,phandle", &cfg->fdt_phandle);
	}

	/* Optional standard msi-map = <rid-base its-phandle msi-base length> */
	uint32_t mlen = 0u;
	const uint8_t *mprop = (const uint8_t *)nami_fdt_get_prop(node, "msi-map", &mlen);
	if (mprop != NULL && mlen >= 16u) {
		cfg->msi_rid_base = exynos_pcie_be32(mprop + 0u);
		cfg->its_phandle  = exynos_pcie_be32(mprop + 4u);
		cfg->msi_id_base  = exynos_pcie_be32(mprop + 8u);
		cfg->msi_id_len   = exynos_pcie_be32(mprop + 12u);
	}
	(void)nami_fdt_get_u32(node, "msi-map-mask", &cfg->msi_rid_mask);

	exynos_pcie_parse_ranges(node, cfg);

	/* PERST# GPIO: check standard `perst-gpios`/`perst-gpio` and GS201 `gpios` */
	nami_fdt_node_t gctrl = NAMI_FDT_NODE_INVALID;
	uint32_t gpin = 0u, gflags = 0u;
	if (nami_fdt_get_gpio(node, "perst-gpios", 0u, &gctrl, &gpin, &gflags) ||
	    nami_fdt_get_gpio(node, "perst-gpio", 0u, &gctrl, &gpin, &gflags) ||
	    nami_fdt_get_gpio(node, "gpios", 0u, &gctrl, &gpin, &gflags)) {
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

/* ==========================================================================
 * Pure iATU viewport math & outbound programming
 * ========================================================================== */

static inline int
exynos_pcie_compute_atu_desc(uint32_t index, uint32_t type, uint64_t cpu_addr,
    uint64_t pci_addr, uint64_t size, bool unroll, struct exynos_pcie_atu_desc *out)
{
	if (out == NULL || size == 0ULL) {
		return EINVAL;
	}
	uint64_t limit = cpu_addr + size - 1ULL;
	if (limit < cpu_addr) {
		return EINVAL;
	}
	memset(out, 0, sizeof(*out));
	out->index = index;
	out->type = type & EXYNOS_DWC_ATU_CTRL1_TYPE_MASK;
	out->unroll = unroll;
	out->unr_region_off = index * EXYNOS_DWC_ATU_UNR_STRIDE;

	out->lower_base = (uint32_t)(cpu_addr & 0xFFFFFFFFULL);
	out->upper_base = (uint32_t)(cpu_addr >> 32);
	out->lower_limit = (uint32_t)(limit & 0xFFFFFFFFULL);
	out->upper_limit = (uint32_t)(limit >> 32);
	out->lower_target = (uint32_t)(pci_addr & 0xFFFFFFFFULL);
	out->upper_target = (uint32_t)(pci_addr >> 32);

	out->increase_region_size = (out->upper_limit != out->upper_base);
	out->ctrl1 = out->type |
	    (out->increase_region_size ? EXYNOS_DWC_ATU_CTRL1_INCREASE_SIZE : 0u);
	out->ctrl2 = EXYNOS_DWC_ATU_CTRL2_ENABLE;
	return 0;
}

static inline uint32_t
exynos_pcie_atu_rd32(const struct exynos_pcie_hw *hw, uint32_t reg_off)
{
	if (hw->has_separate_atu) {
		return hw->io->rd32(hw->io_ctx, EXYNOS_PCIE_SPACE_ATU, reg_off);
	}
	return hw->io->rd32(hw->io_ctx, EXYNOS_PCIE_SPACE_DBI,
	    EXYNOS_DWC_ATU_DEFAULT_OFFSET + reg_off);
}

static inline void
exynos_pcie_atu_wr32(const struct exynos_pcie_hw *hw, uint32_t reg_off, uint32_t val)
{
	if (hw->has_separate_atu) {
		hw->io->wr32(hw->io_ctx, EXYNOS_PCIE_SPACE_ATU, reg_off, val);
	} else {
		hw->io->wr32(hw->io_ctx, EXYNOS_PCIE_SPACE_DBI,
		    EXYNOS_DWC_ATU_DEFAULT_OFFSET + reg_off, val);
	}
}

static inline int
exynos_pcie_program_outbound_atu(struct exynos_pcie_hw *hw, uint32_t index, uint32_t type,
    uint64_t cpu_addr, uint64_t pci_addr, uint64_t size)
{
	if (hw == NULL || hw->io == NULL || hw->io->rd32 == NULL || hw->io->wr32 == NULL) {
		return EINVAL;
	}
	struct exynos_pcie_atu_desc desc;
	int rc = exynos_pcie_compute_atu_desc(index, type, cpu_addr, pci_addr, size,
	    hw->info.atu_unroll, &desc);
	if (rc != 0) {
		return rc;
	}

	if (desc.unroll) {
		uint32_t base = desc.unr_region_off;
		exynos_pcie_atu_wr32(hw, base + EXYNOS_DWC_ATU_UNR_LOWER_BASE, desc.lower_base);
		exynos_pcie_atu_wr32(hw, base + EXYNOS_DWC_ATU_UNR_UPPER_BASE, desc.upper_base);
		exynos_pcie_atu_wr32(hw, base + EXYNOS_DWC_ATU_UNR_LOWER_LIMIT, desc.lower_limit);
		exynos_pcie_atu_wr32(hw, base + EXYNOS_DWC_ATU_UNR_UPPER_LIMIT, desc.upper_limit);
		exynos_pcie_atu_wr32(hw, base + EXYNOS_DWC_ATU_UNR_LOWER_TARGET, desc.lower_target);
		exynos_pcie_atu_wr32(hw, base + EXYNOS_DWC_ATU_UNR_UPPER_TARGET, desc.upper_target);
		exynos_pcie_atu_wr32(hw, base + EXYNOS_DWC_ATU_UNR_REGION_CTRL1, desc.ctrl1);
		exynos_pcie_atu_wr32(hw, base + EXYNOS_DWC_ATU_UNR_REGION_CTRL2, desc.ctrl2);

		for (uint32_t i = 0u; i < EXYNOS_PCIE_ATU_ENABLE_RETRIES; i++) {
			if ((exynos_pcie_atu_rd32(hw, base + EXYNOS_DWC_ATU_UNR_REGION_CTRL2) &
			     EXYNOS_DWC_ATU_CTRL2_ENABLE) != 0u) {
				return 0;
			}
			if (hw->io->delay_us != NULL) {
				hw->io->delay_us(hw->io_ctx, 10u);
			}
		}
		return ETIMEDOUT;
	}

	/* Legacy viewport mode (DBI + 0x900) */
	hw->io->wr32(hw->io_ctx, EXYNOS_PCIE_SPACE_DBI, EXYNOS_DWC_IATU_VIEWPORT,
	    EXYNOS_DWC_IATU_REGION_OUTBOUND | desc.index);
	hw->io->wr32(hw->io_ctx, EXYNOS_PCIE_SPACE_DBI, EXYNOS_DWC_IATU_LOWER_BASE, desc.lower_base);
	hw->io->wr32(hw->io_ctx, EXYNOS_PCIE_SPACE_DBI, EXYNOS_DWC_IATU_UPPER_BASE, desc.upper_base);
	hw->io->wr32(hw->io_ctx, EXYNOS_PCIE_SPACE_DBI, EXYNOS_DWC_IATU_LIMIT, desc.lower_limit);
	hw->io->wr32(hw->io_ctx, EXYNOS_PCIE_SPACE_DBI, EXYNOS_DWC_IATU_LOWER_TARGET, desc.lower_target);
	hw->io->wr32(hw->io_ctx, EXYNOS_PCIE_SPACE_DBI, EXYNOS_DWC_IATU_UPPER_TARGET, desc.upper_target);
	hw->io->wr32(hw->io_ctx, EXYNOS_PCIE_SPACE_DBI, EXYNOS_DWC_IATU_CR1, desc.ctrl1);
	hw->io->wr32(hw->io_ctx, EXYNOS_PCIE_SPACE_DBI, EXYNOS_DWC_IATU_CR2, desc.ctrl2);

	for (uint32_t i = 0u; i < EXYNOS_PCIE_ATU_ENABLE_RETRIES; i++) {
		if ((hw->io->rd32(hw->io_ctx, EXYNOS_PCIE_SPACE_DBI, EXYNOS_DWC_IATU_CR2) &
		     EXYNOS_DWC_ATU_CTRL2_ENABLE) != 0u) {
			return 0;
		}
		if (hw->io->delay_us != NULL) {
			hw->io->delay_us(hw->io_ctx, 10u);
		}
	}
	return ETIMEDOUT;
}

static inline int
exynos_pcie_setup_mem_windows(struct exynos_pcie_hw *hw)
{
	if (hw == NULL) {
		return EINVAL;
	}
	const struct nami_pcie_rc_config *c = &hw->info.rc_cfg;
	if (c->mmio32_size > 0ULL) {
		int rc = exynos_pcie_program_outbound_atu(hw, EXYNOS_DWC_ATU_REGION_MEM32,
		    EXYNOS_DWC_ATU_TYPE_MEM, c->mmio32_cpu_base, c->mmio32_bus_base, c->mmio32_size);
		if (rc != 0) {
			return rc;
		}
	}
	if (c->mmio64_size > 0ULL) {
		int rc = exynos_pcie_program_outbound_atu(hw, EXYNOS_DWC_ATU_REGION_MEM64,
		    EXYNOS_DWC_ATU_TYPE_MEM, c->mmio64_cpu_base, c->mmio64_bus_base, c->mmio64_size);
		if (rc != 0) {
			return rc;
		}
	}
	return 0;
}

/* ==========================================================================
 * ELBI / DWC LTSSM state & link-up polling
 * ========================================================================== */

static inline uint32_t
exynos_pcie_ltssm_state_hw(const struct exynos_pcie_hw *hw)
{
	if (hw == NULL || hw->io == NULL || hw->io->rd32 == NULL) {
		return 0u;
	}
	return hw->io->rd32(hw->io_ctx, EXYNOS_PCIE_SPACE_DBI, EXYNOS_DWC_PORT_DEBUG0) &
	       EXYNOS_DWC_PORT_DEBUG0_LTSSM_MASK;
}

/*
 * Check physical + data-link readiness:
 *   1. Require ELBI APP_LTSSM_ENABLE bit 0 set (safe gate against unpowered RC).
 *   2. Require either DWC PORT_DEBUG1 (SMLH_LINK_UP=1, LINK_IN_TRAINING=0) AND
 *      ELBI RDLH_LINKUP XMLH_LINKUP (bit 4) when ELBI reports link state.
 */
static inline bool
exynos_pcie_link_up_hw(const struct exynos_pcie_hw *hw)
{
	if (hw == NULL || hw->io == NULL || hw->io->rd32 == NULL) {
		return false;
	}
	if (hw->info.elbi_size >= EXYNOS_ELBI_APP_LTSSM_ENABLE + 4u) {
		uint32_t en = hw->io->rd32(hw->io_ctx, EXYNOS_PCIE_SPACE_ELBI,
		    EXYNOS_ELBI_APP_LTSSM_ENABLE);
		if ((en & EXYNOS_ELBI_LTSSM_ENABLE) == 0u) {
			return false;
		}
	}
	uint32_t dbg1 = hw->io->rd32(hw->io_ctx, EXYNOS_PCIE_SPACE_DBI, EXYNOS_DWC_PORT_DEBUG1);
	if ((dbg1 & EXYNOS_DWC_PORT_DEBUG1_LINK_MASK) != EXYNOS_DWC_PORT_DEBUG1_SMLH_LINK_UP) {
		return false;
	}
	if (hw->info.elbi_size >= EXYNOS_ELBI_RDLH_LINKUP + 4u) {
		uint32_t rdlh = hw->io->rd32(hw->io_ctx, EXYNOS_PCIE_SPACE_ELBI,
		    EXYNOS_ELBI_RDLH_LINKUP);
		if (rdlh != 0u && (rdlh & EXYNOS_ELBI_XMLH_LINKUP) == 0u) {
			return false;
		}
	}
	return true;
}

static inline bool
exynos_pcie_wait_link_up_hw(const struct exynos_pcie_hw *hw, uint32_t max_polls, uint32_t poll_us)
{
	if (max_polls == 0u) {
		max_polls = 1u;
	}
	for (uint32_t i = 0u; i < max_polls; i++) {
		if (exynos_pcie_link_up_hw(hw)) {
			return true;
		}
		if (hw != NULL && hw->io != NULL && hw->io->delay_us != NULL && poll_us > 0u) {
			hw->io->delay_us(hw->io_ctx, poll_us);
		}
	}
	return false;
}

/* ==========================================================================
 * BDF routing & ECAM / DBI / CFG0 / CFG1 config-space access
 * ========================================================================== */

static inline uint32_t
exynos_pcie_all_ones(uint8_t width)
{
	if (width == 1u) return 0xFFu;
	if (width == 2u) return 0xFFFFu;
	return 0xFFFFFFFFu;
}

static inline int
exynos_pcie_read_space(const struct exynos_pcie_hw *hw, uint32_t space, uint16_t reg,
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
exynos_pcie_write_space(const struct exynos_pcie_hw *hw, uint32_t space, uint16_t reg,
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
 * Route (bus, devfn) to either Root Port DBI or outbound CFG0/CFG1 iATU window.
 * Returns:
 *   0  -> access space written to *space_out
 *   1  -> non-existent slot / link down (caller returns all-ones on read, 0 on write)
 *  >1  -> errno
 */
static inline int
exynos_pcie_select_cfg_target(struct exynos_pcie_hw *hw, uint8_t bus, uint8_t devfn,
    uint32_t *space_out)
{
	uint8_t root_bus = hw->info.rc_cfg.bus_start;
	uint8_t slot = NAMI_PCI_SLOT(devfn);

	if (bus < root_bus || bus > hw->info.rc_cfg.bus_end) {
		return 1;
	}
	if (bus == root_bus) {
		if (slot != 0u) {
			return 1;
		}
		*space_out = EXYNOS_PCIE_SPACE_DBI;
		return 0;
	}
	if (!exynos_pcie_link_up_hw(hw)) {
		return 1;
	}

	uint32_t atu_type;
	if (bus == (uint8_t)(root_bus + 1u)) {
		if (slot != 0u) {
			return 1; /* Point-to-point link hosts only device 0 on bus 1 */
		}
		atu_type = EXYNOS_DWC_ATU_TYPE_CFG0;
	} else {
		atu_type = EXYNOS_DWC_ATU_TYPE_CFG1;
	}

	if (!hw->cfg_atu_valid || hw->last_cfg_bus != bus ||
	    hw->last_cfg_devfn != devfn || hw->last_cfg_type != atu_type) {
		uint64_t win_sz = hw->info.cfg_size;
		if (win_sz > 0x10000ULL) {
			win_sz = 0x10000ULL;
		}
		int rc = exynos_pcie_program_outbound_atu(hw, EXYNOS_DWC_ATU_REGION_CFG, atu_type,
		    hw->info.cfg_pa, EXYNOS_DWC_ATU_BDF_TARGET(bus, devfn), win_sz);
		if (rc != 0) {
			return rc;
		}
		hw->cfg_atu_valid = true;
		hw->last_cfg_bus = bus;
		hw->last_cfg_devfn = devfn;
		hw->last_cfg_type = atu_type;
	}
	*space_out = EXYNOS_PCIE_SPACE_CFG;
	return 0;
}

static inline int
exynos_pcie_cfg_read_hw(struct exynos_pcie_hw *hw, uint8_t bus, uint8_t devfn,
    uint16_t reg, uint8_t width, uint32_t *val_out)
{
	if (hw == NULL || hw->io == NULL || val_out == NULL || reg >= 4096u) {
		return EINVAL;
	}
	uint32_t space = 0u;
	int sel = exynos_pcie_select_cfg_target(hw, bus, devfn, &space);
	if (sel == 1) {
		*val_out = exynos_pcie_all_ones(width);
		return 0;
	}
	if (sel != 0) {
		return sel;
	}
	return exynos_pcie_read_space(hw, space, reg, width, val_out);
}

static inline int
exynos_pcie_cfg_write_hw(struct exynos_pcie_hw *hw, uint8_t bus, uint8_t devfn,
    uint16_t reg, uint8_t width, uint32_t val)
{
	if (hw == NULL || hw->io == NULL || reg >= 4096u) {
		return EINVAL;
	}
	uint32_t space = 0u;
	int sel = exynos_pcie_select_cfg_target(hw, bus, devfn, &space);
	if (sel == 1) {
		return 0;
	}
	if (sel != 0) {
		return sel;
	}
	return exynos_pcie_write_space(hw, space, reg, width, val);
}

/*
 * Disable and re-enable ELBI APP_LTSSM_ENABLE to retrain the PCIe link.
 * Callers toggle PERST# GPIO around this helper when `has_perst_gpio` is set.
 */
static inline int
exynos_pcie_elbi_rearm_ltssm(struct exynos_pcie_hw *hw)
{
	if (hw == NULL || hw->io == NULL || hw->io->rd32 == NULL || hw->io->wr32 == NULL) {
		return EINVAL;
	}
	hw->cfg_atu_valid = false;
	if (hw->info.elbi_size < EXYNOS_ELBI_APP_LTSSM_ENABLE + 4u) {
		return ENOTSUP;
	}
	hw->io->wr32(hw->io_ctx, EXYNOS_PCIE_SPACE_ELBI, EXYNOS_ELBI_APP_LTSSM_ENABLE,
	    EXYNOS_ELBI_LTSSM_DISABLE);
	if (hw->io->delay_us != NULL) {
		hw->io->delay_us(hw->io_ctx, 1000u);
	}
	hw->io->wr32(hw->io_ctx, EXYNOS_PCIE_SPACE_ELBI, EXYNOS_ELBI_APP_LTSSM_ENABLE,
	    EXYNOS_ELBI_LTSSM_ENABLE);
	(void)exynos_pcie_wait_link_up_hw(hw, EXYNOS_PCIE_LINK_POLL_RETRIES, 100u);
	return 0;
}

#ifdef __cplusplus
}
#endif

#endif /* !_EXYNOS_PCIE_HW_H_ */
