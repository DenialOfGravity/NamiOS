/*
 * exynos_pcie_dwc.c — Standalone portable Samsung Exynos / Google Tensor G2
 * (GS201) Synopsys DesignWare PCIe Gen3 Root Complex kext (SYS-78 Phase 2).
 *
 * Discovers Exynos/GS201 PCIe RC nodes in live FDT (`samsung,exynos-pcie-rc`,
 * `google,gs201-pcie`, `google,gs101-pcie`, `samsung,exynos5433-pcie`), maps
 * ELBI/DBI/CONFIG (plus optional ATU/PHY/SYSREG/PCS/IA) via portable KPI ABI v2,
 * configures outbound MEM & CFG0/CFG1 iATU viewports, and registers
 * `struct nami_pcie_rc_ops` with `core/nami_pcie.h`.
 *
 * Zero peer kext dependencies (`depends = []`): PERST# GPIO toggling goes
 * through vendor-neutral `core/nami_bus.h` (`nami_gpio_find_by_phandle`).
 * On boards without an Exynos PCIe RC FDT node (e.g. Pixel 5 / Qualcomm or
 * QEMU), logs one clean line, declines `nami_pcie_rc_ops`, and allocates nothing.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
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

#include "exynos_pcie_hw.h"

static const char *const g_exynos_pcie_compats[] = {
	"samsung,exynos-pcie-rc",
	"google,gs201-pcie",
	"google,gs101-pcie",
	"samsung,exynos5433-pcie",
};

struct exynos_pcie_ctrl {
	bool                  used;
	bool                  powered;
	struct exynos_pcie_hw hw;
	vm_offset_t           dbi_va;
	vm_offset_t           elbi_va;
	vm_offset_t           cfg_va;
	vm_offset_t           atu_va;
	nami_kpi_spin_t       lock;
};

static struct exynos_pcie_ctrl g_exynos_pcie_ctrls[EXYNOS_PCIE_MAX_CONTROLLERS];
static uint32_t                g_exynos_pcie_count;

static vm_offset_t
exynos_pcie_space_va(const struct exynos_pcie_ctrl *ctrl, uint32_t space, uint32_t off)
{
	switch (space) {
	case EXYNOS_PCIE_SPACE_DBI:
		return (ctrl->dbi_va != 0 && (uint64_t)off < ctrl->hw.info.dbi_size)
		    ? (ctrl->dbi_va + off) : 0;
	case EXYNOS_PCIE_SPACE_ELBI:
		return (ctrl->elbi_va != 0 && (uint64_t)off < ctrl->hw.info.elbi_size)
		    ? (ctrl->elbi_va + off) : 0;
	case EXYNOS_PCIE_SPACE_CFG:
		return (ctrl->cfg_va != 0 && (uint64_t)off < ctrl->hw.info.cfg_size)
		    ? (ctrl->cfg_va + off) : 0;
	case EXYNOS_PCIE_SPACE_ATU:
		return (ctrl->atu_va != 0 && (uint64_t)off < ctrl->hw.info.atu_size)
		    ? (ctrl->atu_va + off) : 0;
	default:
		return 0;
	}
}

static uint32_t
exynos_pcie_mmio_rd32(void *io_ctx, uint32_t space, uint32_t off)
{
	vm_offset_t va = exynos_pcie_space_va((const struct exynos_pcie_ctrl *)io_ctx, space, off);
	if (va == 0) {
		return 0xFFFFFFFFu;
	}
	return *(volatile uint32_t *)va;
}

static void
exynos_pcie_mmio_wr32(void *io_ctx, uint32_t space, uint32_t off, uint32_t val)
{
	vm_offset_t va = exynos_pcie_space_va((const struct exynos_pcie_ctrl *)io_ctx, space, off);
	if (va != 0) {
		*(volatile uint32_t *)va = val;
		__asm__ volatile ("dsb sy" ::: "memory");
	}
}

static uint16_t
exynos_pcie_mmio_rd16(void *io_ctx, uint32_t space, uint32_t off)
{
	vm_offset_t va = exynos_pcie_space_va((const struct exynos_pcie_ctrl *)io_ctx, space, off);
	if (va == 0) {
		return 0xFFFFu;
	}
	return *(volatile uint16_t *)va;
}

static void
exynos_pcie_mmio_wr16(void *io_ctx, uint32_t space, uint32_t off, uint16_t val)
{
	vm_offset_t va = exynos_pcie_space_va((const struct exynos_pcie_ctrl *)io_ctx, space, off);
	if (va != 0) {
		*(volatile uint16_t *)va = val;
		__asm__ volatile ("dsb sy" ::: "memory");
	}
}

static uint8_t
exynos_pcie_mmio_rd8(void *io_ctx, uint32_t space, uint32_t off)
{
	vm_offset_t va = exynos_pcie_space_va((const struct exynos_pcie_ctrl *)io_ctx, space, off);
	if (va == 0) {
		return 0xFFu;
	}
	return *(volatile uint8_t *)va;
}

static void
exynos_pcie_mmio_wr8(void *io_ctx, uint32_t space, uint32_t off, uint8_t val)
{
	vm_offset_t va = exynos_pcie_space_va((const struct exynos_pcie_ctrl *)io_ctx, space, off);
	if (va != 0) {
		*(volatile uint8_t *)va = val;
		__asm__ volatile ("dsb sy" ::: "memory");
	}
}

static void
exynos_pcie_mmio_delay_us(void *io_ctx, uint32_t us)
{
	(void)io_ctx;
	nami_kpi_delay_us(us);
}

static const struct exynos_pcie_io_ops g_exynos_pcie_mmio_ops = {
	.rd32     = exynos_pcie_mmio_rd32,
	.wr32     = exynos_pcie_mmio_wr32,
	.rd16     = exynos_pcie_mmio_rd16,
	.wr16     = exynos_pcie_mmio_wr16,
	.rd8      = exynos_pcie_mmio_rd8,
	.wr8      = exynos_pcie_mmio_wr8,
	.delay_us = exynos_pcie_mmio_delay_us,
};

/* ==========================================================================
 * struct nami_pcie_rc_ops implementation
 * ========================================================================== */

static int
exynos_pcie_rc_cfg_read(void *ctx, uint8_t bus, uint8_t devfn, uint16_t reg,
    uint8_t width, uint32_t *val_out)
{
	struct exynos_pcie_ctrl *ctrl = (struct exynos_pcie_ctrl *)ctx;
	if (ctrl == NULL || !ctrl->used) {
		return EINVAL;
	}
	if (!ctrl->powered) {
		return ENODEV;
	}
	if (ctrl->lock != NULL) {
		nami_kpi_spin_lock(ctrl->lock);
	}
	int rc = exynos_pcie_cfg_read_hw(&ctrl->hw, bus, devfn, reg, width, val_out);
	if (ctrl->lock != NULL) {
		nami_kpi_spin_unlock(ctrl->lock);
	}
	return rc;
}

static int
exynos_pcie_rc_cfg_write(void *ctx, uint8_t bus, uint8_t devfn, uint16_t reg,
    uint8_t width, uint32_t val)
{
	struct exynos_pcie_ctrl *ctrl = (struct exynos_pcie_ctrl *)ctx;
	if (ctrl == NULL || !ctrl->used) {
		return EINVAL;
	}
	if (!ctrl->powered) {
		return ENODEV;
	}
	if (ctrl->lock != NULL) {
		nami_kpi_spin_lock(ctrl->lock);
	}
	int rc = exynos_pcie_cfg_write_hw(&ctrl->hw, bus, devfn, reg, width, val);
	if (ctrl->lock != NULL) {
		nami_kpi_spin_unlock(ctrl->lock);
	}
	return rc;
}

static bool
exynos_pcie_rc_link_up(void *ctx)
{
	struct exynos_pcie_ctrl *ctrl = (struct exynos_pcie_ctrl *)ctx;
	if (ctrl == NULL || !ctrl->used || !ctrl->powered) {
		return false;
	}
	return exynos_pcie_link_up_hw(&ctrl->hw);
}

static int
exynos_pcie_rc_reset(void *ctx, uint8_t bus, uint8_t devfn)
{
	(void)bus;
	(void)devfn;
	struct exynos_pcie_ctrl *ctrl = (struct exynos_pcie_ctrl *)ctx;
	if (ctrl == NULL || !ctrl->used) {
		return EINVAL;
	}
	if (!ctrl->powered) {
		return ENODEV;
	}

	/* Assert/deassert PERST# via core/nami_bus.h GPIO broker if present in FDT */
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
	int rc = exynos_pcie_elbi_rearm_ltssm(&ctrl->hw);
	if (rc == 0 && exynos_pcie_link_up_hw(&ctrl->hw)) {
		(void)exynos_pcie_setup_mem_windows(&ctrl->hw);
	}
	if (ctrl->lock != NULL) {
		nami_kpi_spin_unlock(ctrl->lock);
	}
	return rc;
}

/* Standard DT PCI `interrupt-map` -> GIC SPI INTID, with fallback to node `interrupts[0]` */
static int
exynos_pcie_rc_map_irq(void *ctx, uint8_t bus, uint8_t devfn, uint8_t pin, uint32_t *intid_out)
{
	struct exynos_pcie_ctrl *ctrl = (struct exynos_pcie_ctrl *)ctx;
	if (ctrl == NULL || !ctrl->used || intid_out == NULL || pin == 0u || pin > 4u) {
		return EINVAL;
	}
	uint32_t imap_len = 0u, mask_len = 0u;
	const uint8_t *imap = (const uint8_t *)nami_fdt_get_prop(
	    ctrl->hw.info.node, "interrupt-map", &imap_len);
	const uint8_t *imask = (const uint8_t *)nami_fdt_get_prop(
	    ctrl->hw.info.node, "interrupt-map-mask", &mask_len);

	if (imap != NULL && imask != NULL && mask_len >= 16u && imap_len >= 32u) {
		uint32_t key[4];
		key[0] = (((uint32_t)bus << 16) | ((uint32_t)devfn << 8)) & exynos_pcie_be32(imask + 0u);
		key[1] = 0u;
		key[2] = 0u;
		key[3] = (uint32_t)pin & exynos_pcie_be32(imask + 12u);

		uint32_t off = 0u;
		while (off + 20u <= imap_len) {
			uint32_t c0 = exynos_pcie_be32(imap + off + 0u);
			uint32_t c1 = exynos_pcie_be32(imap + off + 4u);
			uint32_t c2 = exynos_pcie_be32(imap + off + 8u);
			uint32_t c3 = exynos_pcie_be32(imap + off + 12u);
			uint32_t ic_ph = exynos_pcie_be32(imap + off + 16u);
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
					uint32_t irq_type = exynos_pcie_be32(imap + irq_off + 0u);
					uint32_t irq_num  = exynos_pcie_be32(imap + irq_off + 4u);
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
	}

	if (ctrl->hw.info.has_irq) {
		*intid_out = ctrl->hw.info.irq_intid;
		return 0;
	}
	return ENOENT;
}

static const struct nami_pcie_rc_ops g_exynos_pcie_rc_ops = {
	NAMI_OPS_INIT(NAMI_PCIE_RC_OPS_ABI_VERSION, struct nami_pcie_rc_ops),
	.name            = "exynos-pcie-dwc",
	.cfg_read        = exynos_pcie_rc_cfg_read,
	.cfg_write       = exynos_pcie_rc_cfg_write,
	.link_up         = exynos_pcie_rc_link_up,
	.set_power_state = NULL,
	.reset           = exynos_pcie_rc_reset,
	.map_irq         = exynos_pcie_rc_map_irq,
	.alloc_msi       = NULL, /* uses core ITS when msi-map is present */
	.free_msi        = NULL,
	.dma_map         = NULL,
	.dma_unmap       = NULL,
};

/* ==========================================================================
 * FDT discovery & startup registration
 * ========================================================================== */

static bool
exynos_pcie_node_already_bound(nami_fdt_node_t node)
{
	for (uint32_t i = 0u; i < g_exynos_pcie_count; i++) {
		if (g_exynos_pcie_ctrls[i].used && g_exynos_pcie_ctrls[i].hw.info.node == node) {
			return true;
		}
	}
	return false;
}

static void
exynos_pcie_unmap_ctrl(struct exynos_pcie_ctrl *ctrl)
{
	if (ctrl->atu_va != 0) {
		nami_kpi_io_unmap(ctrl->atu_va, (vm_size_t)ctrl->hw.info.atu_size);
		ctrl->atu_va = 0;
	}
	if (ctrl->cfg_va != 0) {
		nami_kpi_io_unmap(ctrl->cfg_va, (vm_size_t)ctrl->hw.info.cfg_size);
		ctrl->cfg_va = 0;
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
exynos_pcie_init_one(nami_fdt_node_t node, const char *compat)
{
	if (g_exynos_pcie_count >= EXYNOS_PCIE_MAX_CONTROLLERS ||
	    exynos_pcie_node_already_bound(node)) {
		return false;
	}

	struct exynos_pcie_fdt_info info;
	if (!exynos_pcie_parse_fdt_node(node, compat, (uint16_t)g_exynos_pcie_count, &info)) {
		printf("NAMI EXYNOS-PCIE: skipping '%s' (missing elbi/dbi/config reg)\n", compat);
		return false;
	}

	struct exynos_pcie_ctrl *ctrl = &g_exynos_pcie_ctrls[g_exynos_pcie_count];
	memset(ctrl, 0, sizeof(*ctrl));
	ctrl->hw.info = info;
	ctrl->hw.io = &g_exynos_pcie_mmio_ops;
	ctrl->hw.io_ctx = ctrl;

	ctrl->elbi_va = nami_kpi_io_map(info.elbi_pa, (vm_size_t)info.elbi_size, NAMI_IO_MAP_DEVICE);
	ctrl->dbi_va  = nami_kpi_io_map(info.dbi_pa,  (vm_size_t)info.dbi_size,  NAMI_IO_MAP_DEVICE);
	ctrl->cfg_va  = nami_kpi_io_map(info.cfg_pa,  (vm_size_t)info.cfg_size,  NAMI_IO_MAP_DEVICE);
	if (ctrl->elbi_va == 0 || ctrl->dbi_va == 0 || ctrl->cfg_va == 0) {
		printf("NAMI EXYNOS-PCIE: '%s' ch=%u MMIO map failed\n", compat, info.ch_num);
		exynos_pcie_unmap_ctrl(ctrl);
		return false;
	}
	if (info.atu_pa != 0ULL && info.atu_size > 0ULL) {
		ctrl->atu_va = nami_kpi_io_map(info.atu_pa, (vm_size_t)info.atu_size, NAMI_IO_MAP_DEVICE);
		ctrl->hw.has_separate_atu = (ctrl->atu_va != 0);
	}

	ctrl->lock = nami_kpi_spin_alloc("exynos_pcie_dwc");
	ctrl->used = true;

	/*
	 * Do not read ELBI/DBI during early pre-root boot: ABL leaves HSI1/HSI2
	 * PCIe power domains and PHY clocks gated off at handoff, so touching
	 * ELBI before the endpoint driver powers the RC stalls the AXI bus.
	 */
	bool link = false;
	uint32_t ltssm = 0u;

	int rc = nami_pcie_register_controller(&g_exynos_pcie_rc_ops, ctrl, &ctrl->hw.info.rc_cfg, NULL);
	if (rc != 0) {
		printf("NAMI EXYNOS-PCIE: '%s' ch=%u register failed (err=%d)\n",
		    compat, info.ch_num, rc);
		ctrl->used = false;
		exynos_pcie_unmap_ctrl(ctrl);
		return false;
	}

	g_exynos_pcie_count++;
	printf("NAMI EXYNOS-PCIE: registered '%s' ch=%u (%s) domain=%u gen%u x%u atu=%s link=%s (%s)\n",
	    compat, info.ch_num, exynos_pcie_ep_role_name(info.ep_device_type),
	    info.rc_cfg.domain, info.max_link_speed ? info.max_link_speed : 3u,
	    info.num_lanes ? info.num_lanes : 1u,
	    info.atu_unroll ? "unroll-v2" : "legacy",
	    link ? "up" : "down", exynos_pcie_ltssm_state_name(ltssm));
	return true;
}

static void
exynos_pcie_startup(void)
{
	if (nami_kpi_abi_version() != NAMI_KPI_ABI_VERSION) {
		printf("NAMI EXYNOS-PCIE: KPI ABI mismatch; skipping\n");
		nami_iface_decline("nami_pcie_rc_ops", "kpi-abi-mismatch");
		return;
	}
	if (!nami_fdt_available()) {
		printf("NAMI EXYNOS-PCIE: no FDT available; skipping\n");
		nami_iface_decline("nami_pcie_rc_ops", "no-fdt");
		return;
	}

	uint32_t found = 0u;
	size_t ncompats = sizeof(g_exynos_pcie_compats) / sizeof(g_exynos_pcie_compats[0]);
	for (size_t c = 0u; c < ncompats; c++) {
		const char *compat = g_exynos_pcie_compats[c];
		for (nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, compat);
		    n != NAMI_FDT_NODE_INVALID && g_exynos_pcie_count < EXYNOS_PCIE_MAX_CONTROLLERS;
		    n = nami_fdt_find_compatible(n, compat)) {
			if (!nami_fdt_node_enabled(n)) {
				continue;
			}
			if (exynos_pcie_init_one(n, compat)) {
				found++;
			}
		}
	}

	if (found == 0u) {
		printf("NAMI EXYNOS-PCIE: no Exynos PCIe RC node in FDT; skipping\n");
		nami_iface_decline("nami_pcie_rc_ops", "no-fdt-node");
	}
}
NAMI_STARTUP_ENTRY(NAMI_PHASE_BUS, "exynos-pcie-dwc", exynos_pcie_startup);
