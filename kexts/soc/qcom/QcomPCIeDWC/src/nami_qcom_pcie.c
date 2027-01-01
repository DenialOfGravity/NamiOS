/*
 * nami_qcom_pcie.c — Standalone portable Qualcomm Synopsys DesignWare PCIe
 * Gen3 Root Complex kext (SYS-77 Stage 1).
 *
 * Discovers Qualcomm DWC PCIe RC nodes in live FDT (qcom,pcie-sm8250,
 * qcom,pcie-sm8350, qcom,pcie-sm8450, qcom,pcie-1.9.0, qcom,pcie-2.7.0),
 * maps DBI/ELBI/PARF/CONFIG/ATU spaces via portable KPI v2, configures
 * outbound MEM & CFG0/CFG1 iATU viewports, and registers `nami_pcie_rc_ops`
 * with `core/nami_pcie.c`.
 *
 * On boards without a Qualcomm PCIe RC FDT node (e.g. Pixel 5 / SM7250),
 * logs one clean line, declines `nami_pcie_rc_ops`, and allocates nothing.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <libkern/libkern.h>

#include "nami_abi.h"
#include "nami_bus.h"
#include "nami_fdt.h"
#include "nami_iface.h"
#include "nami_kpi.h"
#include "nami_pcie.h"
#include "nami_startup.h"

#include "nami_qcom_pcie_hw.h"

static const char *const g_qcom_pcie_compats[] = {
	"qcom,pcie-sm8250",
	"qcom,pcie-sm8350",
	"qcom,pcie-sm8450",
	"qcom,pcie-1.9.0",
	"qcom,pcie-2.7.0",
};

struct qcom_pcie_ctrl {
	bool               used;
	struct qcom_pcie_hw hw;
	vm_offset_t        dbi_va;
	vm_offset_t        elbi_va;
	vm_offset_t        parf_va;
	vm_offset_t        cfg_va;
	vm_offset_t        atu_va;
	nami_kpi_spin_t    lock;
};

static struct qcom_pcie_ctrl g_qcom_pcie_ctrls[QCOM_PCIE_MAX_CONTROLLERS];
static uint32_t              g_qcom_pcie_count;

static vm_offset_t
qcom_pcie_space_va(const struct qcom_pcie_ctrl *ctrl, uint32_t space, uint32_t off)
{
	switch (space) {
	case QCOM_PCIE_SPACE_DBI:
		return (ctrl->dbi_va != 0 && off < ctrl->hw.info.dbi_size) ? (ctrl->dbi_va + off) : 0;
	case QCOM_PCIE_SPACE_ELBI:
		return (ctrl->elbi_va != 0 && off < ctrl->hw.info.elbi_size) ? (ctrl->elbi_va + off) : 0;
	case QCOM_PCIE_SPACE_PARF:
		return (ctrl->parf_va != 0 && off < ctrl->hw.info.parf_size) ? (ctrl->parf_va + off) : 0;
	case QCOM_PCIE_SPACE_CFG:
		return (ctrl->cfg_va != 0 && off < ctrl->hw.info.cfg_size) ? (ctrl->cfg_va + off) : 0;
	case QCOM_PCIE_SPACE_ATU:
		return (ctrl->atu_va != 0 && off < ctrl->hw.info.atu_size) ? (ctrl->atu_va + off) : 0;
	default:
		return 0;
	}
}

static uint32_t
qcom_pcie_mmio_rd32(void *io_ctx, uint32_t space, uint32_t off)
{
	vm_offset_t va = qcom_pcie_space_va((const struct qcom_pcie_ctrl *)io_ctx, space, off);
	if (va == 0) {
		return 0xFFFFFFFFu;
	}
	return *(volatile uint32_t *)va;
}

static void
qcom_pcie_mmio_wr32(void *io_ctx, uint32_t space, uint32_t off, uint32_t val)
{
	vm_offset_t va = qcom_pcie_space_va((const struct qcom_pcie_ctrl *)io_ctx, space, off);
	if (va != 0) {
		*(volatile uint32_t *)va = val;
	}
}

static uint16_t
qcom_pcie_mmio_rd16(void *io_ctx, uint32_t space, uint32_t off)
{
	vm_offset_t va = qcom_pcie_space_va((const struct qcom_pcie_ctrl *)io_ctx, space, off);
	if (va == 0) {
		return 0xFFFFu;
	}
	return *(volatile uint16_t *)va;
}

static void
qcom_pcie_mmio_wr16(void *io_ctx, uint32_t space, uint32_t off, uint16_t val)
{
	vm_offset_t va = qcom_pcie_space_va((const struct qcom_pcie_ctrl *)io_ctx, space, off);
	if (va != 0) {
		*(volatile uint16_t *)va = val;
	}
}

static uint8_t
qcom_pcie_mmio_rd8(void *io_ctx, uint32_t space, uint32_t off)
{
	vm_offset_t va = qcom_pcie_space_va((const struct qcom_pcie_ctrl *)io_ctx, space, off);
	if (va == 0) {
		return 0xFFu;
	}
	return *(volatile uint8_t *)va;
}

static void
qcom_pcie_mmio_wr8(void *io_ctx, uint32_t space, uint32_t off, uint8_t val)
{
	vm_offset_t va = qcom_pcie_space_va((const struct qcom_pcie_ctrl *)io_ctx, space, off);
	if (va != 0) {
		*(volatile uint8_t *)va = val;
	}
}

static void
qcom_pcie_mmio_delay_us(void *io_ctx, uint32_t us)
{
	(void)io_ctx;
	nami_kpi_delay_us(us);
}

static const struct qcom_pcie_io_ops g_qcom_pcie_mmio_ops = {
	.rd32     = qcom_pcie_mmio_rd32,
	.wr32     = qcom_pcie_mmio_wr32,
	.rd16     = qcom_pcie_mmio_rd16,
	.wr16     = qcom_pcie_mmio_wr16,
	.rd8      = qcom_pcie_mmio_rd8,
	.wr8      = qcom_pcie_mmio_wr8,
	.delay_us = qcom_pcie_mmio_delay_us,
};

static int
qcom_pcie_rc_cfg_read(void *ctx, uint8_t bus, uint8_t devfn, uint16_t reg,
    uint8_t width, uint32_t *val_out)
{
	struct qcom_pcie_ctrl *ctrl = (struct qcom_pcie_ctrl *)ctx;
	if (ctrl == NULL || !ctrl->used) {
		return EINVAL;
	}
	if (ctrl->lock != NULL) {
		nami_kpi_spin_lock(ctrl->lock);
	}
	int rc = qcom_pcie_cfg_read_hw(&ctrl->hw, bus, devfn, reg, width, val_out);
	if (ctrl->lock != NULL) {
		nami_kpi_spin_unlock(ctrl->lock);
	}
	return rc;
}

static int
qcom_pcie_rc_cfg_write(void *ctx, uint8_t bus, uint8_t devfn, uint16_t reg,
    uint8_t width, uint32_t val)
{
	struct qcom_pcie_ctrl *ctrl = (struct qcom_pcie_ctrl *)ctx;
	if (ctrl == NULL || !ctrl->used) {
		return EINVAL;
	}
	if (ctrl->lock != NULL) {
		nami_kpi_spin_lock(ctrl->lock);
	}
	int rc = qcom_pcie_cfg_write_hw(&ctrl->hw, bus, devfn, reg, width, val);
	if (ctrl->lock != NULL) {
		nami_kpi_spin_unlock(ctrl->lock);
	}
	return rc;
}

static bool
qcom_pcie_rc_link_up(void *ctx)
{
	struct qcom_pcie_ctrl *ctrl = (struct qcom_pcie_ctrl *)ctx;
	if (ctrl == NULL || !ctrl->used) {
		return false;
	}
	return qcom_pcie_link_up_hw(&ctrl->hw);
}

static int
qcom_pcie_rc_reset(void *ctx, uint8_t bus, uint8_t devfn)
{
	(void)bus;
	(void)devfn;
	struct qcom_pcie_ctrl *ctrl = (struct qcom_pcie_ctrl *)ctx;
	if (ctrl == NULL || !ctrl->used) {
		return EINVAL;
	}

	/* Assert/deassert PERST# via core GPIO broker if described in FDT */
	if (ctrl->hw.info.has_perst_gpio && ctrl->hw.info.perst_ctrl_phandle != 0u) {
		nami_gpio_ctrl_t *g = nami_gpio_find_by_phandle(ctrl->hw.info.perst_ctrl_phandle);
		if (g != NULL && nami_gpio_ctrl_ready(g)) {
			bool active_low = (ctrl->hw.info.perst_flags & 1u) != 0u;
			int assert_val = active_low ? 0 : 1;
			int deassert_val = active_low ? 1 : 0;
			(void)nami_gpio_ctrl_config(g, ctrl->hw.info.perst_pin,
			    NAMI_GPIO_DIR_OUT | (assert_val ? NAMI_GPIO_OUT_HIGH : NAMI_GPIO_OUT_LOW),
			    NAMI_GPIO_PULL_NONE, 2u, 0u);
			(void)nami_gpio_ctrl_write(g, ctrl->hw.info.perst_pin, assert_val);
			nami_kpi_delay_us(1000u);
			(void)nami_gpio_ctrl_write(g, ctrl->hw.info.perst_pin, deassert_val);
			nami_kpi_delay_us(1000u);
		}
	}

	if (ctrl->lock != NULL) {
		nami_kpi_spin_lock(ctrl->lock);
	}
	int rc = qcom_pcie_parf_rearm_ltssm(&ctrl->hw);
	if (ctrl->lock != NULL) {
		nami_kpi_spin_unlock(ctrl->lock);
	}
	return rc;
}

/* Standard DT PCI interrupt-map -> GIC SPI INTID */
static int
qcom_pcie_rc_map_irq(void *ctx, uint8_t bus, uint8_t devfn, uint8_t pin, uint32_t *intid_out)
{
	struct qcom_pcie_ctrl *ctrl = (struct qcom_pcie_ctrl *)ctx;
	if (ctrl == NULL || !ctrl->used || intid_out == NULL || pin == 0u || pin > 4u) {
		return EINVAL;
	}
	uint32_t imap_len = 0u, mask_len = 0u;
	const uint8_t *imap = (const uint8_t *)nami_fdt_get_prop(
	    ctrl->hw.info.node, "interrupt-map", &imap_len);
	const uint8_t *imask = (const uint8_t *)nami_fdt_get_prop(
	    ctrl->hw.info.node, "interrupt-map-mask", &mask_len);
	if (imap == NULL || imask == NULL || mask_len < 16u || imap_len < 32u) {
		return ENOENT;
	}

	uint32_t key[4];
	key[0] = (((uint32_t)bus << 16) | ((uint32_t)devfn << 8)) & qcom_pcie_be32(imask + 0u);
	key[1] = 0u;
	key[2] = 0u;
	key[3] = (uint32_t)pin & qcom_pcie_be32(imask + 12u);

	uint32_t off = 0u;
	while (off + 20u <= imap_len) {
		uint32_t c0 = qcom_pcie_be32(imap + off + 0u);
		uint32_t c1 = qcom_pcie_be32(imap + off + 4u);
		uint32_t c2 = qcom_pcie_be32(imap + off + 8u);
		uint32_t c3 = qcom_pcie_be32(imap + off + 12u);
		uint32_t ic_ph = qcom_pcie_be32(imap + off + 16u);
		off += 20u;

		nami_fdt_node_t ic = nami_fdt_find_phandle(ic_ph);
		uint32_t p_acells = 0u, p_icells = 3u;
		if (ic != NAMI_FDT_NODE_INVALID) {
			(void)nami_fdt_get_u32(ic, "#address-cells", &p_acells);
			(void)nami_fdt_get_u32(ic, "#interrupt-cells", &p_icells);
		}
		uint32_t skip_bytes = (p_acells + p_icells) * 4u;
		if (off + skip_bytes > imap_len) {
			break;
		}
		if (c0 == key[0] && c1 == key[1] && c2 == key[2] && c3 == key[3]) {
			if (p_icells >= 2u) {
				uint32_t irq_off = off + p_acells * 4u;
				uint32_t irq_type = qcom_pcie_be32(imap + irq_off + 0u);
				uint32_t irq_num  = qcom_pcie_be32(imap + irq_off + 4u);
				if (irq_type == 0u) {
					*intid_out = 32u + irq_num;
					return 0;
				}
				if (irq_type == 1u) {
					*intid_out = 16u + irq_num;
					return 0;
				}
			}
		}
		off += skip_bytes;
	}
	return ENOENT;
}

static const struct nami_pcie_rc_ops g_qcom_pcie_rc_ops = {
	NAMI_OPS_INIT(NAMI_PCIE_RC_OPS_ABI_VERSION, struct nami_pcie_rc_ops),
	.name            = "qcom-pcie-dwc",
	.cfg_read        = qcom_pcie_rc_cfg_read,
	.cfg_write       = qcom_pcie_rc_cfg_write,
	.link_up         = qcom_pcie_rc_link_up,
	.set_power_state = NULL,
	.reset           = qcom_pcie_rc_reset,
	.map_irq         = qcom_pcie_rc_map_irq,
	.alloc_msi       = NULL, /* uses core GICv3 ITS via msi-map */
	.free_msi        = NULL,
	.dma_map         = NULL,
	.dma_unmap       = NULL,
};

static bool
qcom_pcie_node_already_bound(nami_fdt_node_t node)
{
	for (uint32_t i = 0; i < g_qcom_pcie_count; i++) {
		if (g_qcom_pcie_ctrls[i].used && g_qcom_pcie_ctrls[i].hw.info.node == node) {
			return true;
		}
	}
	return false;
}

static void
qcom_pcie_unmap_ctrl(struct qcom_pcie_ctrl *ctrl)
{
	if (ctrl->atu_va != 0) {
		nami_kpi_io_unmap(ctrl->atu_va, (vm_size_t)ctrl->hw.info.atu_size);
		ctrl->atu_va = 0;
	}
	if (ctrl->cfg_va != 0) {
		nami_kpi_io_unmap(ctrl->cfg_va, (vm_size_t)ctrl->hw.info.cfg_size);
		ctrl->cfg_va = 0;
	}
	if (ctrl->parf_va != 0) {
		nami_kpi_io_unmap(ctrl->parf_va, (vm_size_t)ctrl->hw.info.parf_size);
		ctrl->parf_va = 0;
	}
	if (ctrl->elbi_va != 0) {
		nami_kpi_io_unmap(ctrl->elbi_va, (vm_size_t)ctrl->hw.info.elbi_size);
		ctrl->elbi_va = 0;
	}
	if (ctrl->dbi_va != 0) {
		nami_kpi_io_unmap(ctrl->dbi_va, (vm_size_t)ctrl->hw.info.dbi_size);
		ctrl->dbi_va = 0;
	}
	if (ctrl->lock != NULL) {
		nami_kpi_spin_free(ctrl->lock);
		ctrl->lock = NULL;
	}
}

static bool
qcom_pcie_init_one(nami_fdt_node_t node, const char *compat)
{
	if (g_qcom_pcie_count >= QCOM_PCIE_MAX_CONTROLLERS ||
	    qcom_pcie_node_already_bound(node)) {
		return false;
	}

	struct qcom_pcie_fdt_info info;
	if (!qcom_pcie_parse_fdt_node(node, compat, (uint16_t)g_qcom_pcie_count, &info)) {
		printf("NAMI QCOM-PCIE: skipping '%s' (missing dbi/config reg)\n", compat);
		return false;
	}

	struct qcom_pcie_ctrl *ctrl = &g_qcom_pcie_ctrls[g_qcom_pcie_count];
	memset(ctrl, 0, sizeof(*ctrl));
	ctrl->hw.info = info;
	ctrl->hw.io = &g_qcom_pcie_mmio_ops;
	ctrl->hw.io_ctx = ctrl;

	/* Map DBI + CONFIG (required) and PARF/ELBI/ATU (optional) */
	ctrl->dbi_va = nami_kpi_io_map(info.dbi_pa, (vm_size_t)info.dbi_size, NAMI_IO_MAP_DEVICE);
	ctrl->cfg_va = nami_kpi_io_map(info.cfg_pa, (vm_size_t)info.cfg_size, NAMI_IO_MAP_DEVICE);
	if (ctrl->dbi_va == 0 || ctrl->cfg_va == 0) {
		printf("NAMI QCOM-PCIE: '%s' domain=%u MMIO map failed\n",
		    compat, info.rc_cfg.domain);
		qcom_pcie_unmap_ctrl(ctrl);
		return false;
	}
	if (info.parf_pa != 0 && info.parf_size > 0) {
		ctrl->parf_va = nami_kpi_io_map(info.parf_pa, (vm_size_t)info.parf_size, NAMI_IO_MAP_DEVICE);
	}
	if (info.elbi_pa != 0 && info.elbi_size > 0) {
		ctrl->elbi_va = nami_kpi_io_map(info.elbi_pa, (vm_size_t)info.elbi_size, NAMI_IO_MAP_DEVICE);
	}
	if (info.atu_pa != 0 && info.atu_size > 0) {
		ctrl->atu_va = nami_kpi_io_map(info.atu_pa, (vm_size_t)info.atu_size, NAMI_IO_MAP_DEVICE);
		ctrl->hw.has_separate_atu = (ctrl->atu_va != 0);
	}

	ctrl->lock = nami_kpi_spin_alloc("qcom_pcie_dwc");
	ctrl->used = true;

	/* Program outbound MEM windows if link is already up */
	bool link = qcom_pcie_link_up_hw(&ctrl->hw);
	if (link) {
		(void)qcom_pcie_setup_mem_windows(&ctrl->hw);
	}

	int rc = nami_pcie_register_controller(&g_qcom_pcie_rc_ops, ctrl, &ctrl->hw.info.rc_cfg, NULL);
	if (rc != 0) {
		printf("NAMI QCOM-PCIE: '%s' domain=%u register failed (err=%d)\n",
		    compat, info.rc_cfg.domain, rc);
		ctrl->used = false;
		qcom_pcie_unmap_ctrl(ctrl);
		return false;
	}

	g_qcom_pcie_count++;
	printf("NAMI QCOM-PCIE: registered '%s' domain=%u bus=[%u..%u] atu=%s link=%s\n",
	    compat, info.rc_cfg.domain, info.rc_cfg.bus_start, info.rc_cfg.bus_end,
	    info.atu_unroll ? "unroll-v2" : "legacy", link ? "up" : "down");
	return true;
}

static void
nami_qcom_pcie_startup(void)
{
	if (nami_kpi_abi_version() != NAMI_KPI_ABI_VERSION) {
		printf("NAMI QCOM-PCIE: KPI ABI mismatch; skipping\n");
		nami_iface_decline("nami_pcie_rc_ops", "kpi-abi-mismatch");
		return;
	}
	if (!nami_fdt_available()) {
		printf("NAMI QCOM-PCIE: no FDT available; skipping\n");
		nami_iface_decline("nami_pcie_rc_ops", "no-fdt");
		return;
	}

	uint32_t found = 0u;
	size_t ncompats = sizeof(g_qcom_pcie_compats) / sizeof(g_qcom_pcie_compats[0]);
	for (size_t c = 0; c < ncompats; c++) {
		const char *compat = g_qcom_pcie_compats[c];
		for (nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, compat);
		    n != NAMI_FDT_NODE_INVALID && g_qcom_pcie_count < QCOM_PCIE_MAX_CONTROLLERS;
		    n = nami_fdt_find_compatible(n, compat)) {
			if (!nami_fdt_node_enabled(n)) {
				continue;
			}
			if (qcom_pcie_init_one(n, compat)) {
				found++;
			}
		}
	}

	if (found == 0u) {
		printf("NAMI QCOM-PCIE: no Qualcomm PCIe RC node in FDT; skipping\n");
		nami_iface_decline("nami_pcie_rc_ops", "no-fdt-node");
	}
}
NAMI_STARTUP_ENTRY(NAMI_PHASE_BUS, "qcom-pcie-dwc", nami_qcom_pcie_startup);
