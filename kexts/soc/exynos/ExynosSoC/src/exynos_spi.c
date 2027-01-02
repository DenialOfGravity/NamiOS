/*
 * exynos_spi.c — Portable Samsung Exynos / Google Tensor (GS201) USI/S3C64xx
 * full-duplex SPI bus broker registering core/nami_bus.h (`nami_spi_ops`) (SYS-78).
 *
 * Adapted from hackios-cheetah-27.2 (`lynxld/touch_up.c` [MIT] & `drivers/board/lynx_touch.c`
 * [APSL-2.0]). Brings up PERIC1 USI0 SPI clocks/protocol/mux when opening `touch_spi`
 * (`0x10D10000` on GS201, discovered via FDT/board) so peripheral SPI drivers such as
 * `NamiTouchSynapticsTCM` work strictly through `core/nami_bus.h` with zero dependency
 * on `ExynosSoC` and without requiring bootloader pre-init.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <kern/locks.h>
#include <libkern/libkern.h>
#include <pexpert/arm64/nami_board.h>
#include <sys/errno.h>
#include <sys/systm.h>

#include "nami_abi.h"
#include "nami_bus.h"
#include "nami_fdt.h"
#include "nami_kpi.h"
#include "nami_startup.h"

#define EXYNOS_SPI_MAX_BUS      4u
#define EXYNOS_SPI_MAP_SIZE     0x1000u
#define EXYNOS_SPI_MAX_XFER     4096u

/* Samsung S3C64xx / Exynos5433 SPI register offsets. */
#define SPI_CH_CFG              0x00u
#define SPI_MODE_CFG            0x08u
#define SPI_CS_REG              0x0cu
#define SPI_INT_EN              0x10u
#define SPI_STATUS              0x14u
#define SPI_TX_DATA             0x18u
#define SPI_RX_DATA             0x1cu
#define SPI_PACKET_CNT          0x20u
#define SPI_PENDING_CLR         0x24u
#define SPI_SWAP_CFG            0x28u
#define SPI_FB_CLK              0x2cu
#define SPI_USI_CON             0xc4u

#define CH_CFG_TX_ON            (1u << 0)
#define CH_CFG_RX_ON            (1u << 1)
#define CH_CFG_CPHA             (1u << 2)
#define CH_CFG_CPOL             (1u << 3)
#define CH_CFG_SW_RST           (1u << 5)

struct exynos_spi_bus {
	bool               used;
	uint64_t           pa;
	vm_offset_t        va;
	uint32_t           mode_flags;
	uint32_t           hz;
	bool               has_gpio_cs;
	nami_gpio_ctrl_t  *cs_ctrl;
	uint32_t           cs_pin;
	lck_mtx_t         *lock;
};

static struct exynos_spi_bus espi_buses[EXYNOS_SPI_MAX_BUS];
static lck_grp_t *espi_lck_grp;

static inline uint32_t
espi_r32(vm_offset_t addr)
{
	return *(volatile uint32_t *)addr;
}

static inline void
espi_w32(vm_offset_t addr, uint32_t v)
{
	*(volatile uint32_t *)addr = v;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static inline void
espi_rmw(vm_offset_t addr, uint32_t clr, uint32_t set)
{
	espi_w32(addr, (espi_r32(addr) & ~clr) | set);
}

static uint64_t
espi_fdt_pinctrl_pa_for_child(const char *child_name)
{
	if (!nami_fdt_available() || child_name == NULL) {
		return 0;
	}
	for (nami_fdt_node_t n = nami_fdt_root();
	    n != NAMI_FDT_NODE_INVALID;
	    n = nami_fdt_next_node(n, NULL)) {
		if (!nami_fdt_node_enabled(n)) {
			continue;
		}
		if (!nami_fdt_node_is_compatible(n, "google,gs201-pinctrl") &&
		    !nami_fdt_node_is_compatible(n, "google,gs101-pinctrl") &&
		    !nami_fdt_node_is_compatible(n, "samsung,exynos-pinctrl")) {
			continue;
		}
		for (nami_fdt_node_t ch = nami_fdt_first_child(n);
		    ch != NAMI_FDT_NODE_INVALID;
		    ch = nami_fdt_next_sibling(ch)) {
			const char *nm = nami_fdt_node_name(ch);
			if (nm != NULL && strcmp(nm, child_name) == 0) {
				uint64_t pa = 0;
				if (nami_fdt_get_reg(n, 0u, &pa, NULL) && pa != 0) {
					return pa;
				}
			}
		}
	}
	return 0;
}

static uint64_t
espi_fdt_gpio_parent_pa(nami_fdt_node_t node, const char *prop_name)
{
	uint32_t ph = 0u;
	if (!nami_fdt_get_u32_index(node, prop_name, 0u, &ph) || ph == 0u) {
		return 0;
	}
	nami_fdt_node_t ctrl = nami_fdt_find_phandle(ph);
	if (ctrl == NAMI_FDT_NODE_INVALID) {
		return 0;
	}
	uint64_t pa = 0;
	if (nami_fdt_get_reg(ctrl, 0u, &pa, NULL) && pa != 0) {
		return pa;
	}
	nami_fdt_node_t parent = nami_fdt_parent(ctrl);
	if (parent != NAMI_FDT_NODE_INVALID && nami_fdt_get_reg(parent, 0u, &pa, NULL)) {
		return pa;
	}
	return 0;
}

/*
 * Configure GS201 PERIC1 USI0 SPI clocks, protocol select, AoC bus mux (`gph1-0`),
 * and `gpp20` SPI pins when opening the touch SPI controller.
 * Exact sequence verified on cheetah hardware in hackios-cheetah-27.2/lynxld/touch_up.c.
 * Returns false if this is the GS201 touch USI0 bus and CMU_PERIC1 is unavailable
 * (refusing to touch unclocked USI0 MMIO).
 */
static bool
espi_init_gs201_touch_usi(struct exynos_spi_bus *b)
{
	uint64_t touch_spi_pa = 0;
	nami_fdt_node_t spi_node = NAMI_FDT_NODE_INVALID;
	if (nami_fdt_available()) {
		nami_fdt_node_t tn = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "synaptics,tcm-spi");
		if (tn != NAMI_FDT_NODE_INVALID && nami_fdt_node_enabled(tn)) {
			nami_fdt_node_t parent = nami_fdt_parent(tn);
			if (parent != NAMI_FDT_NODE_INVALID &&
			    nami_fdt_get_reg(parent, 0u, &touch_spi_pa, NULL) && touch_spi_pa != 0) {
				spi_node = parent;
			}
		}
	}
	if (touch_spi_pa == 0) {
		(void)nami_board_prop_u64("touch_spi", &touch_spi_pa);
	}
	if (touch_spi_pa == 0 || touch_spi_pa != b->pa) {
		return true;
	}

	/*
	 * CMU_PERIC1 is not exposed as a standalone node in GS201 Android FDT
	 * (Linux uses cal-if); require board-provided cmu_peric1 before touching
	 * PERIC1 USI0 SPI MMIO so unclocked accesses can never fault.
	 */
	uint64_t cmu_pa = 0;
	(void)nami_board_prop_u64("cmu_peric1", &cmu_pa);
	if (cmu_pa == 0) {
		printf("NAMI EXYNOS SPI: cmu_peric1 missing from board/FDT; skipping unclocked USI0 init at %#llx\n",
		    (unsigned long long)b->pa);
		return false;
	}

	/* Take touch SPI bus ownership from AoC (gph1-0 low output). */
	uint64_t hsi2_pa = espi_fdt_pinctrl_pa_for_child("gph1");
	if (hsi2_pa == 0) {
		(void)nami_board_prop_u64("gpio_hsi2", &hsi2_pa);
	}
	if (hsi2_pa != 0) {
		nami_gpio_ctrl_t *hsi2 = nami_gpio_find_by_pa(hsi2_pa);
		if (hsi2 != NULL) {
			(void)nami_gpio_ctrl_config(hsi2, (0x20u << 4) | 0u,
			    NAMI_GPIO_DIR_OUT | NAMI_GPIO_OUT_LOW, NAMI_GPIO_PULL_NONE, 0u, 0u);
		}
	}

	/* Configure PERIC1 gpp20[0..2] as SPI alt-func 3, gpp20[3] as GPIO CS high. */
	uint64_t peric1_pa = 0;
	if (spi_node != NAMI_FDT_NODE_INVALID) {
		peric1_pa = espi_fdt_gpio_parent_pa(spi_node, "cs-gpios");
	}
	if (peric1_pa == 0) {
		peric1_pa = espi_fdt_pinctrl_pa_for_child("gpp20");
	}
	if (peric1_pa == 0) {
		(void)nami_board_prop_u64("gpio_peric1", &peric1_pa);
	}
	if (peric1_pa != 0) {
		nami_gpio_ctrl_t *peric1 = nami_gpio_find_by_pa(peric1_pa);
		if (peric1 != NULL) {
			(void)nami_gpio_ctrl_config(peric1, (0x00u << 4) | 0u, NAMI_GPIO_DIR_IN, NAMI_GPIO_PULL_NONE, 0u, 3u);
			(void)nami_gpio_ctrl_config(peric1, (0x00u << 4) | 1u, NAMI_GPIO_DIR_IN, NAMI_GPIO_PULL_NONE, 0u, 3u);
			(void)nami_gpio_ctrl_config(peric1, (0x00u << 4) | 2u, NAMI_GPIO_DIR_IN, NAMI_GPIO_PULL_DOWN, 0u, 3u);
			(void)nami_gpio_ctrl_config(peric1, (0x00u << 4) | 3u,
			    NAMI_GPIO_DIR_OUT | NAMI_GPIO_OUT_HIGH, NAMI_GPIO_PULL_NONE, 0u, 0u);
			b->has_gpio_cs = true;
			b->cs_ctrl     = peric1;
			b->cs_pin      = (0x00u << 4) | 3u;
		}
	}

	/* Enable CMU_PERIC1 USI0 clock (24.576 MHz / 2 / 2 = 6.144 MHz <= 10 MHz) and select SPI mode. */
	vm_offset_t cmu = nami_kpi_io_map(cmu_pa, 0x3000u, NAMI_IO_MAP_DEVICE | NAMI_IO_MAP_PERMANENT);
	if (cmu == 0) {
		printf("NAMI EXYNOS SPI: failed to map cmu_peric1 %#llx\n", (unsigned long long)cmu_pa);
		return false;
	}
	espi_rmw(cmu + 0x0620u, 1u << 4, 0u);
	espi_rmw(cmu + 0x1808u, 0xfu, 1u);
	espi_rmw(cmu + 0x2030u, 0u, 3u << 20);
	espi_rmw(cmu + 0x2034u, 0u, 3u << 20);
	espi_rmw(cmu + 0x2084u, 0u, 3u << 20);
	nami_kpi_delay_us(100u);

	uint64_t sysreg_pa = 0;
	uint32_t usi_off = 0u;
	if (spi_node != NAMI_FDT_NODE_INVALID) {
		uint32_t usi_ph = 0u;
		if (nami_fdt_get_u32(spi_node, "samsung,usi-phandle", &usi_ph) && usi_ph != 0u) {
			nami_fdt_node_t un = nami_fdt_find_phandle(usi_ph);
			if (un != NAMI_FDT_NODE_INVALID) {
				(void)nami_fdt_get_reg(un, 0u, &sysreg_pa, NULL);
			}
		}
		(void)nami_fdt_get_u32(spi_node, "samsung,usi-offset", &usi_off);
		if (usi_off + 4u > 0x1000u) {
			usi_off = 0u;
		}
	}
	if (sysreg_pa == 0) {
		(void)nami_board_prop_u64("sysreg_peric1", &sysreg_pa);
	}
	if (sysreg_pa != 0) {
		vm_offset_t sr = nami_kpi_io_map(sysreg_pa, 0x1000u, NAMI_IO_MAP_DEVICE | NAMI_IO_MAP_PERMANENT);
		if (sr != 0) {
			espi_rmw(sr + usi_off, 0x7u, 0x2u);
		}
	}

	/* Reset USI0 SPI controller to clean mode 0 state. */
	uint32_t ch_cfg = 0u;
	if (b->mode_flags & NAMI_SPI_CPHA) {
		ch_cfg |= CH_CFG_CPHA;
	}
	if (b->mode_flags & NAMI_SPI_CPOL) {
		ch_cfg |= CH_CFG_CPOL;
	}
	espi_w32(b->va + SPI_USI_CON, 0u);
	espi_w32(b->va + SPI_CS_REG, 1u);
	espi_w32(b->va + SPI_INT_EN, 0u);
	espi_w32(b->va + SPI_MODE_CFG, 0u);
	espi_w32(b->va + SPI_PACKET_CNT, 0u);
	espi_w32(b->va + SPI_PENDING_CLR, 0x1eu);
	espi_w32(b->va + SPI_PENDING_CLR, 0u);
	espi_w32(b->va + SPI_SWAP_CFG, 0u);
	espi_w32(b->va + SPI_FB_CLK, 0u);
	espi_w32(b->va + SPI_CH_CFG, ch_cfg);
	return true;
}

static void *
espi_open_by_fdt_pa(uint64_t ctrl_pa, __unused uint32_t cs, uint32_t hz, uint32_t mode_flags)
{
	if (ctrl_pa == 0) {
		return NULL;
	}
	for (uint32_t i = 0; i < EXYNOS_SPI_MAX_BUS; i++) {
		if (espi_buses[i].used && espi_buses[i].pa == ctrl_pa) {
			return &espi_buses[i];
		}
	}
	struct exynos_spi_bus *slot = NULL;
	for (uint32_t i = 0; i < EXYNOS_SPI_MAX_BUS; i++) {
		if (!espi_buses[i].used) {
			slot = &espi_buses[i];
			break;
		}
	}
	if (slot == NULL) {
		return NULL;
	}

	vm_offset_t va = nami_kpi_io_map(ctrl_pa, EXYNOS_SPI_MAP_SIZE,
	    NAMI_IO_MAP_DEVICE | NAMI_IO_MAP_PERMANENT);
	if (va == 0) {
		return NULL;
	}
	memset(slot, 0, sizeof(*slot));
	slot->used       = true;
	slot->pa         = ctrl_pa;
	slot->va         = va;
	slot->hz         = hz;
	slot->mode_flags = mode_flags;
	if (espi_lck_grp != NULL) {
		slot->lock = lck_mtx_alloc_init(espi_lck_grp, LCK_ATTR_NULL);
	}
	if (!espi_init_gs201_touch_usi(slot)) {
		if (slot->lock != NULL && espi_lck_grp != NULL) {
			lck_mtx_free(slot->lock, espi_lck_grp);
		}
		memset(slot, 0, sizeof(*slot));
		return NULL;
	}
	printf("NAMI EXYNOS SPI: opened %#llx (hz=%u mode=%#x gpio_cs=%d)\n",
	    (unsigned long long)ctrl_pa, hz, mode_flags, slot->has_gpio_cs ? 1 : 0);
	return slot;
}

static bool
espi_ready(void *bus)
{
	struct exynos_spi_bus *b = (struct exynos_spi_bus *)bus;
	return b != NULL && b->used && b->va != 0;
}

static size_t
espi_max_xfer_bytes(__unused void *bus)
{
	return EXYNOS_SPI_MAX_XFER;
}

static int
espi_xfer(void *bus, const void *tx, void *rx, size_t len, __unused uint32_t flags)
{
	struct exynos_spi_bus *b = (struct exynos_spi_bus *)bus;
	if (!espi_ready(b) || len == 0 || len > EXYNOS_SPI_MAX_XFER) {
		return EINVAL;
	}

	const uint8_t *txb = (const uint8_t *)tx;
	uint8_t *rxb = (uint8_t *)rx;

	if (b->lock != NULL) {
		lck_mtx_lock(b->lock);
	}

	if (b->has_gpio_cs && b->cs_ctrl != NULL) {
		(void)nami_gpio_ctrl_write(b->cs_ctrl, b->cs_pin, 0);
		nami_kpi_delay_us(2u);
	}

	espi_rmw(b->va + SPI_CH_CFG, CH_CFG_TX_ON | CH_CFG_RX_ON, 0u);
	espi_rmw(b->va + SPI_CH_CFG, 0u, CH_CFG_SW_RST);
	espi_rmw(b->va + SPI_CH_CFG, CH_CFG_SW_RST, 0u);
	espi_w32(b->va + SPI_PACKET_CNT, (1u << 16) | (uint32_t)len);
	espi_rmw(b->va + SPI_CH_CFG, 0u, CH_CFG_TX_ON | CH_CFG_RX_ON);
	espi_w32(b->va + SPI_CS_REG, 0u);

	size_t sent = 0, got = 0;
	uint32_t spins = 0;
	while (got < len && spins < 200000u) {
		uint32_t st = espi_r32(b->va + SPI_STATUS);
		uint32_t tx_lvl = (st >> 6) & 0x1ffu;
		uint32_t rx_lvl = (st >> 15) & 0x1ffu;

		while (sent < len && tx_lvl < 32u && (sent - got) < 48u) {
			uint8_t out_b = (txb != NULL) ? txb[sent] : 0xffu;
			espi_w32(b->va + SPI_TX_DATA, out_b);
			sent++;
			tx_lvl++;
		}
		while (rx_lvl-- > 0u && got < len) {
			uint8_t in_b = (uint8_t)espi_r32(b->va + SPI_RX_DATA);
			if (rxb != NULL) {
				rxb[got] = in_b;
			}
			got++;
		}
		spins++;
	}

	espi_w32(b->va + SPI_CS_REG, 1u);
	espi_rmw(b->va + SPI_CH_CFG, CH_CFG_TX_ON | CH_CFG_RX_ON, 0u);
	espi_w32(b->va + SPI_PACKET_CNT, 0u);

	if (b->has_gpio_cs && b->cs_ctrl != NULL) {
		nami_kpi_delay_us(2u);
		(void)nami_gpio_ctrl_write(b->cs_ctrl, b->cs_pin, 1);
	}

	if (b->lock != NULL) {
		lck_mtx_unlock(b->lock);
	}
	return (got == len) ? 0 : ETIMEDOUT;
}

static const struct nami_spi_ops exynos_spi_ops = {
	NAMI_OPS_INIT(NAMI_SPI_OPS_ABI_VERSION, struct nami_spi_ops),
	.name           = "exynos-usi-spi",
	.open_by_fdt_pa = espi_open_by_fdt_pa,
	.xfer           = espi_xfer,
	.ready          = espi_ready,
	.max_xfer_bytes = espi_max_xfer_bytes,
};

static void
exynos_spi_init_early(void)
{
	bool present = false;
	if (nami_fdt_available()) {
		if (nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "samsung,exynos-spi") != NAMI_FDT_NODE_INVALID ||
		    nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "samsung,exynos5433-spi") != NAMI_FDT_NODE_INVALID ||
		    nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "samsung,exynos4210-spi") != NAMI_FDT_NODE_INVALID) {
			present = true;
		}
	}
	if (!present) {
		uint64_t pa = 0;
		if (nami_board_prop_u64("touch_spi", &pa) && pa != 0) {
			present = true;
		}
	}
	if (!present) {
		return;
	}
	espi_lck_grp = lck_grp_alloc_init("exynos_spi", LCK_GRP_ATTR_NULL);
	(void)nami_spi_register(&exynos_spi_ops);
	printf("NAMI EXYNOS SPI: registered nami_spi_ops\n");
}

NAMI_STARTUP_ENTRY(NAMI_STARTUP_RANK_PROFILE, "exynos-spi", exynos_spi_init_early);
