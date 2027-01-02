/*
 * exynos_ufs.c — Portable Samsung Exynos / Google Tensor (GS101/GS201) UFSHCI
 * block storage driver registering core/nami_blkdev.h (`nami_blkdev_ops`)
 * (SYS-78).
 *
 * GS101/GS201 hardware specifics handled here:
 *   - Discovers HCI (`reg[0]`), Exynos VS (`reg[1]`), SYSREG_HSI2, PMU
 *     (`pd-hsi2`, `ufs-phy-iso`), CMU_HSI2, and S2MPU_HSI2 strictly from live
 *     FDT (zero hardcoded physical addresses).
 *   - Pre-MMIO safety gate: checks `pd-hsi2` power status BEFORE reading HCI
 *     MMIO (`reg[0]`), avoiding synchronous APB/AXI bus hangs if ABL gated the
 *     domain off.
 *   - `UFSHCD_QUIRK_PRDT_BYTE_GRAN`: Exynos/GS101/GS201 UFSHCI encodes
 *     `UTRD.resp` (offset/length) and `UTRD.prdt` (offset/length) in BYTES
 *     rather than JEDEC DWORDs/entry counts.
 *   - `UFSHCI_QUIRK_BROKEN_REQ_LIST_CLR`: `REG_UTRLCLR` is active-HIGH
 *     (`1u << slot`) rather than JEDEC active-LOW (`~(1u << slot)`).
 *   - Supports both 16-byte standard JEDEC PRDT entries and 128-byte Exynos
 *     FMP extended PRDT entries (`struct fmp_sg_entry`, zero-crypto bypass)
 *     via `namiufs_prdt_sz=16|128` or automatic read-only probe detection.
 *   - Checks `CAP_64AS` and falls back to `< 4 GiB` DMA (`NAMI_CONTIG_32BIT`)
 *     when required, plus inspects `S2MPU_HSI2` permissions for the DMA PA.
 *   - Staged, 100% READ-ONLY diagnostic probe gated by `namiufsprobe=1|2|3`
 *     (and `namiufsprobe_delay=<ms>`, default 4000 ms so `ExynosUSB` netlog is
 *     streaming before any UFS register is touched):
 *       1 = PMU (`pd-hsi2`, `ufs-phy-iso`), CMU_HSI2 gates/QCHs/muxes,
 *           SYSREG_HSI2 (`ufs-iocc`), S2MPU_HSI2, and UFS GPIO/VCC state ONLY
 *           (NEVER touches HCI `0x14700000`).
 *       2 = Level 1 + read-only HCI + Exynos VS register dump (ZERO writes,
 *           ZERO DMA, ZERO SCSI commands).
 *       3 = Level 1 + 2 + strictly read-only SCSI `TUR` (`0x00`), `INQUIRY`
 *           (`0x12`), `READ CAPACITY(10)` (`0x25`), and LUN 0 GPT header &
 *           partition table dump (`READ(10)` `0x28`). Zero write opcodes.
 *   - Enforces a defense-in-depth hardware LBA write-guard latched by
 *     `on_ready()`, and forces strict read-only whenever `namiufsprobe != 0`
 *     or `blkdev_rw=0`.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/arm64/nami_board.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/systm.h>

#include "nami_abi.h"
#include "nami_blkdev.h"
#include "nami_exynos_soc.h"
#include "nami_fdt.h"
#include "nami_kpi.h"
#include "nami_startup.h"

/* Standard UFSHCI registers (JEDEC JESD223) */
#define REG_CAP                 0x00u
#define REG_VER                 0x08u
#define REG_HCDDID              0x10u
#define REG_HCPMID              0x14u
#define REG_IS                  0x20u
#define REG_IE                  0x24u
#define REG_HCS                 0x30u
#define REG_HCE                 0x34u
#define REG_UECPA               0x38u
#define REG_UTRLBA              0x50u
#define REG_UTRLBAU             0x54u
#define REG_UTRLDBR             0x58u
#define REG_UTRLCLR             0x5cu
#define REG_UTRLRSR             0x60u
#define REG_UTMRLRSR            0x80u
#define REG_UICCMD              0x90u
#define REG_UICCMDARG1          0x94u
#define REG_UICCMDARG2          0x98u
#define REG_UICCMDARG3          0x9cu

#define CAP_64AS                (1u << 24)
#define CAP_CRYPTO              (1u << 28)
#define HCE_EN                  (1u << 0)
#define HCE_CGE                 (1u << 1)
#define HCS_DP                  (1u << 0)
#define HCS_UTRLRDY             (1u << 1)
#define HCS_UTMRLRDY            (1u << 2)
#define HCS_UCRDY               (1u << 3)
#define IS_UHXS                 (1u << 6)
#define IS_UCCS                 (1u << 10)
#define UIC_CMD_DME_HIBER_EXIT  0x18u

/* Exynos UFSHCI Vendor-Specific (VS) registers (`reg[1]`, 0x14701100 on GS201) */
#define VS_TXPRDT_ENTRY_SIZE    0x00u
#define VS_RXPRDT_ENTRY_SIZE    0x04u
#define VS_UTRL_NEXUS_TYPE      0x40u
#define VS_UTMRL_NEXUS_TYPE     0x44u
#define VS_DATA_REORDER         0x60u
#define VS_AXIDMA_BURST_LEN     0x6cu
#define VS_GPIO_OUT             0x70u
#define VS_CLKSTOP_CTRL         0xb0u
#define VS_MISC                 0xb4u
#define VS_IOP_ACG_DISABLE      0x100u

#define VS_CLKSTOP_MASK         0x1fu   /* UNIPRO_PCLK/MCLK, REFCLK, MPHY_APB, REFCLKOUT */

/* Exynos PMU / PD / S2MPU offsets */
#define PD_STATUS_OFF           0x04u
#define PD_STATUS_ON_MASK       0x0fu
#define PMU_TCXO_CTRL_OFF       0x3c10u

#define S2MPU_CTRL0             0x0000u
#define S2MPU_CTRL1             0x0004u
#define S2MPU_CFG               0x0010u
#define S2MPU_VERSION           0x0060u
#define S2MPU_INFO              0x0064u
#define S2MPU_STATUS            0x0068u
#define S2MPU_FAULT_STATUS      0x2000u
#define S2MPU_L1ENTRY_ATTR(v, g) (0x4004u + ((v) * 0x200u) + ((g) * 8u))

#define UFS_BLOCK               4096u
#define BOUNCE_SIZE             (256u << 10)    /* 256 KiB bounce */
#define PRDT_MAX                64u             /* 64 * 4 KiB = 256 KiB (matches GS201 VS_TX/RXPRDT=0xc) */
#define PRDT_STRIDE_STD         16u
#define PRDT_STRIDE_FMP         128u
#define DESC_PAGE_SIZE          16384u
#define DMA_UTRL_OFF            0x0000u         /* 1 KiB aligned (32 * 32 B) */
#define DMA_UCD_OFF             0x1000u         /* 128 B aligned; 12 KiB available */
#define UCD_RESP_OFF            512u
#define UCD_RESP_LEN            512u
#define UCD_PRDT_OFF            1024u
#define CMD_TIMEOUT_US          5000000u

struct exynos_utrd {
	uint32_t dw0, dw1, dw2, dw3;
	uint32_t ucdba, ucdbau;
	uint32_t resp;
	uint32_t prdt;
};

struct exynos_prdt_ent {
	uint32_t addr_lo, addr_hi, rsvd, dbc;
};

struct exynos_ufs_fdt {
	uint64_t hci_pa;
	uint64_t hci_sz;
	uint64_t vs_pa;
	uint64_t vs_sz;
	uint64_t pmu_pa;
	uint64_t pd_hsi2_pa;
	uint64_t cmu_hsi2_pa;
	uint64_t sysreg_hsi2_pa;
	uint64_t s2mpu_hsi2_pa;
	uint64_t pinctrl_ufs_pa;
	uint64_t pinctrl_vcc_pa;
	uint32_t phy_iso_off;
	uint32_t phy_iso_mask;
	uint32_t phy_iso_val;
	uint32_t iocc_off;
	uint32_t iocc_mask;
	uint32_t iocc_val;
	uint32_t vcc_pin;
	bool     has_phy_iso;
	bool     has_iocc;
	bool     has_vcc_pin;
	bool     is_exynos;     /* enables PRDT_BYTE_GRAN + BROKEN_REQ_LIST_CLR */
};

static struct {
	struct exynos_ufs_fdt fdt;
	vm_offset_t           regs;
	vm_offset_t           vs_regs;
	nami_dma_pin_t        desc_pin;
	vm_offset_t           desc_contig_va;
	void                 *desc_kva;
	uint64_t              desc_pa;
	nami_dma_pin_t        bounce_pin;
	vm_offset_t           bounce_contig_va;
	void                 *bounce_kva;
	uint64_t              bounce_pa;
	nami_kpi_mtx_t        lock;
	uint32_t              prdt_stride;
	uint8_t               lun;
	uint8_t               tag;
	bool                  hw_ready;
	bool                  probe_readonly;
	uint64_t              guard_first;
	uint64_t              guard_nblocks;
	bool                  guard_writable;
} eufs;

static inline uint32_t
mmio_r32(vm_offset_t base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}

static inline void
mmio_w32(vm_offset_t base, uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(base + off) = v;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static inline uint32_t
eufs_rd(uint32_t off)
{
	return mmio_r32(eufs.regs, off);
}

static inline void
eufs_wr(uint32_t off, uint32_t v)
{
	mmio_w32(eufs.regs, off, v);
}

static inline uint32_t
le32_rd(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t
le64_rd(const uint8_t *p)
{
	return (uint64_t)le32_rd(p) | ((uint64_t)le32_rd(p + 4) << 32);
}

static inline uint32_t
be32_rd(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

/* Discover all UFS & HSI2 support blocks strictly from live FDT / board props. */
static bool
eufs_discover_fdt(struct exynos_ufs_fdt *out)
{
	memset(out, 0, sizeof(*out));

	if (nami_fdt_available()) {
		nami_fdt_node_t ufs = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "samsung,exynos-ufs");
		if (ufs == NAMI_FDT_NODE_INVALID) {
			ufs = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "google,gs101-ufs");
		}
		if (ufs != NAMI_FDT_NODE_INVALID && nami_fdt_node_enabled(ufs)) {
			out->is_exynos = true;
			(void)nami_fdt_get_reg(ufs, 0u, &out->hci_pa, &out->hci_sz);
			(void)nami_fdt_get_reg(ufs, 1u, &out->vs_pa, &out->vs_sz);

			uint32_t ph = 0u;
			if (nami_fdt_get_u32(ufs, "samsung,sysreg-phandle", &ph) && ph != 0u) {
				nami_fdt_node_t sr = nami_fdt_find_phandle(ph);
				if (sr != NAMI_FDT_NODE_INVALID) {
					(void)nami_fdt_get_reg(sr, 0u, &out->sysreg_hsi2_pa, NULL);
				}
			}

			/* Optional child nodes: ufs-phy-iso, ufs-iocc */
			for (nami_fdt_node_t ch = nami_fdt_first_child(ufs);
			    ch != NAMI_FDT_NODE_INVALID;
			    ch = nami_fdt_next_sibling(ch)) {
				const char *cn = nami_fdt_node_name(ch);
				if (cn == NULL) {
					continue;
				}
				if (strcmp(cn, "ufs-phy-iso") == 0) {
					if (nami_fdt_get_u32(ch, "offset", &out->phy_iso_off) &&
					    nami_fdt_get_u32(ch, "mask", &out->phy_iso_mask) &&
					    nami_fdt_get_u32(ch, "val", &out->phy_iso_val)) {
						out->has_phy_iso = true;
					}
				} else if (strcmp(cn, "ufs-iocc") == 0) {
					if (nami_fdt_get_u32(ch, "offset", &out->iocc_off) &&
					    nami_fdt_get_u32(ch, "mask", &out->iocc_mask) &&
					    nami_fdt_get_u32(ch, "val", &out->iocc_val)) {
						out->has_iocc = true;
					}
				}
			}

			/* pinctrl-0[0] -> parent pinctrl controller (gph3) */
			if (nami_fdt_get_u32_index(ufs, "pinctrl-0", 0u, &ph) && ph != 0u) {
				nami_fdt_node_t pin = nami_fdt_find_phandle(ph);
				if (pin != NAMI_FDT_NODE_INVALID) {
					nami_fdt_node_t pc = nami_fdt_parent(pin);
					if (pc != NAMI_FDT_NODE_INVALID) {
						(void)nami_fdt_get_reg(pc, 0u, &out->pinctrl_ufs_pa, NULL);
					}
				}
			}

			/* vcc-supply -> fixed regulator gpio -> parent pinctrl (gpp0) */
			if (nami_fdt_get_u32(ufs, "vcc-supply", &ph) && ph != 0u) {
				nami_fdt_node_t vreg = nami_fdt_find_phandle(ph);
				if (vreg != NAMI_FDT_NODE_INVALID) {
					nami_fdt_node_t gbank = NAMI_FDT_NODE_INVALID;
					uint32_t gpin = 0u, gflags = 0u;
					if (nami_fdt_get_gpio(vreg, "gpio", 0u, &gbank, &gpin, &gflags) &&
					    gbank != NAMI_FDT_NODE_INVALID) {
						nami_fdt_node_t pc = nami_fdt_parent(gbank);
						if (pc != NAMI_FDT_NODE_INVALID &&
						    nami_fdt_get_reg(pc, 0u, &out->pinctrl_vcc_pa, NULL)) {
							out->vcc_pin = gpin;
							out->has_vcc_pin = true;
						}
					}
				}
			}
		}

		nami_fdt_node_t pmu = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "samsung,gs101-pmu");
		if (pmu != NAMI_FDT_NODE_INVALID) {
			(void)nami_fdt_get_reg(pmu, 0u, &out->pmu_pa, NULL);
		}

		nami_fdt_node_t pd = nami_fdt_find_by_name_prefix(NAMI_FDT_NODE_INVALID, "pd-hsi2");
		if (pd != NAMI_FDT_NODE_INVALID) {
			(void)nami_fdt_get_reg(pd, 0u, &out->pd_hsi2_pa, NULL);
			uint32_t cmu_id = 0u;
			if (nami_fdt_get_u32(pd, "cmu_id", &cmu_id) && cmu_id != 0u) {
				out->cmu_hsi2_pa = (uint64_t)cmu_id;
			}
		}

		nami_fdt_node_t s2 = nami_fdt_find_by_name_prefix(NAMI_FDT_NODE_INVALID, "s2mpu_hsi2");
		if (s2 != NAMI_FDT_NODE_INVALID) {
			(void)nami_fdt_get_reg(s2, 0u, &out->s2mpu_hsi2_pa, NULL);
		}
	}

	if (out->hci_pa == 0ULL) {
		(void)nami_board_prop_u64("ufs", &out->hci_pa);
		const char *soc = nami_board_soc();
		if (soc != NULL && strncmp(soc, "gs201", 5) == 0) {
			out->is_exynos = true;
		}
	}
	if (out->vs_pa == 0ULL) {
		(void)nami_board_prop_u64("ufs_vs", &out->vs_pa);
	}
	if (out->pmu_pa == 0ULL) {
		(void)nami_board_prop_u64("pmu", &out->pmu_pa);
	}
	return out->hci_pa != 0ULL;
}

/*
 * Check `pd-hsi2` power domain status BEFORE touching any HSI2 / UFS MMIO.
 * Returns true if pd-hsi2 is verified ON (or absent in FDT), false if OFF.
 */
static bool
eufs_pd_hsi2_is_on(const struct exynos_ufs_fdt *fdt, uint32_t *cfg_out, uint32_t *sts_out)
{
	if (cfg_out != NULL) {
		*cfg_out = 0u;
	}
	if (sts_out != NULL) {
		*sts_out = 0u;
	}
	if (fdt->pd_hsi2_pa == 0ULL) {
		return true;
	}
	vm_offset_t pd_va = nami_kpi_io_map(fdt->pd_hsi2_pa, 0x100u, NAMI_IO_MAP_DEVICE);
	if (pd_va == 0) {
		return false;
	}
	uint32_t cfg = mmio_r32(pd_va, 0x00u);
	uint32_t sts = mmio_r32(pd_va, PD_STATUS_OFF);
	nami_kpi_io_unmap(pd_va, 0x100u);

	if (cfg_out != NULL) {
		*cfg_out = cfg;
	}
	if (sts_out != NULL) {
		*sts_out = sts;
	}
	/*
	 * Legacy Exynos PMU sets bits [3:0] (0xF) when on; GS101/GS201 PMU v2
	 * sets LOCAL_PWR_CFG bit 0 (0x1). Both read 0 when powered off.
	 */
	return (sts & PD_STATUS_ON_MASK) != 0u;
}

static void
eufs_utrl_clear(uint32_t slot)
{
	uint32_t mask = 1u << slot;
	/*
	 * UFSHCI_QUIRK_BROKEN_REQ_LIST_CLR on Exynos/GS101/GS201:
	 * UTRLCLR is active-HIGH (1 clears the slot), inverted from JEDEC (~mask).
	 */
	eufs_wr(REG_UTRLCLR, eufs.fdt.is_exynos ? mask : ~mask);
}

static int
eufs_dme_get(uint32_t attr, uint32_t *val_out)
{
	if (!(eufs_rd(REG_HCS) & HCS_UCRDY)) {
		return EBUSY;
	}
	eufs_wr(REG_IS, IS_UCCS);
	eufs_wr(REG_UICCMDARG1, (attr << 16));
	eufs_wr(REG_UICCMDARG2, 0u);
	eufs_wr(REG_UICCMDARG3, 0u);
	eufs_wr(REG_UICCMD, 0x01u); /* DME_GET */
	for (uint32_t i = 0; i < 50000u; i++) {
		if (eufs_rd(REG_IS) & IS_UCCS) {
			uint32_t err = eufs_rd(REG_UICCMDARG2) & 0xffu;
			uint32_t val = eufs_rd(REG_UICCMDARG3);
			eufs_wr(REG_IS, IS_UCCS);
			if (val_out != NULL) {
				*val_out = val;
			}
			return err == 0u ? 0 : EIO;
		}
		nami_kpi_delay_us(10u);
	}
	return ETIMEDOUT;
}

static int
eufs_dme_hiber_exit(void)
{
	if (!(eufs_rd(REG_HCS) & HCS_UCRDY)) {
		return EBUSY;
	}
	eufs_wr(REG_IS, IS_UCCS | IS_UHXS);
	eufs_wr(REG_UICCMDARG1, 0u);
	eufs_wr(REG_UICCMDARG2, 0u);
	eufs_wr(REG_UICCMDARG3, 0u);
	eufs_wr(REG_UICCMD, UIC_CMD_DME_HIBER_EXIT);

	for (uint32_t i = 0; i < 50000u; i++) {
		uint32_t is = eufs_rd(REG_IS);
		if (is & IS_UCCS) {
			uint32_t err = eufs_rd(REG_UICCMDARG2) & 0xffu;
			eufs_wr(REG_IS, IS_UCCS | IS_UHXS);
			return err == 0u ? 0 : EIO;
		}
		nami_kpi_delay_us(10u);
	}
	return ETIMEDOUT;
}

static int
eufs_alloc_dma_buffers(bool need_32bit)
{
	if (eufs.desc_kva != NULL && eufs.bounce_kva != NULL) {
		return 0;
	}

	uint64_t fixed_pa = 0ULL;
	if (PE_parse_boot_argn("namiufs_dma_pa", &fixed_pa, sizeof(fixed_pa)) && fixed_pa != 0ULL) {
		vm_offset_t dva = nami_kpi_io_map(fixed_pa, DESC_PAGE_SIZE,
		    NAMI_IO_MAP_WCOMB | NAMI_IO_MAP_PERMANENT);
		vm_offset_t bva = nami_kpi_io_map(fixed_pa + 0x10000ULL, BOUNCE_SIZE,
		    NAMI_IO_MAP_WCOMB | NAMI_IO_MAP_PERMANENT);
		if (dva == 0 || bva == 0) {
			return ENOMEM;
		}
		memset((void *)dva, 0, DESC_PAGE_SIZE);
		memset((void *)bva, 0, BOUNCE_SIZE);
		eufs.desc_kva   = (void *)dva;
		eufs.desc_pa    = fixed_pa;
		eufs.bounce_kva = (void *)bva;
		eufs.bounce_pa  = fixed_pa + 0x10000ULL;
		return 0;
	}

	if (need_32bit) {
		vm_offset_t dva = 0, bva = 0;
		kern_return_t kr = nami_kpi_alloc_contig(&dva, DESC_PAGE_SIZE, 0x3fffu,
		    0xffffffffULL, NAMI_CONTIG_DATA | NAMI_CONTIG_ZERO | NAMI_CONTIG_32BIT);
		if (kr != KERN_SUCCESS || dva == 0) {
			return ENOMEM;
		}
		kr = nami_kpi_alloc_contig(&bva, BOUNCE_SIZE, 0x3fffu,
		    0xffffffffULL, NAMI_CONTIG_DATA | NAMI_CONTIG_ZERO | NAMI_CONTIG_32BIT);
		if (kr != KERN_SUCCESS || bva == 0) {
			nami_kpi_kmem_free(dva, DESC_PAGE_SIZE);
			return ENOMEM;
		}
		eufs.desc_contig_va   = dva;
		eufs.desc_kva         = (void *)dva;
		eufs.desc_pa          = nami_kpi_kvtophys(dva);
		eufs.bounce_contig_va = bva;
		eufs.bounce_kva       = (void *)bva;
		eufs.bounce_pa        = nami_kpi_kvtophys(bva);
		return (eufs.desc_pa != 0ULL && eufs.bounce_pa != 0ULL) ? 0 : EIO;
	}

	int derr = 0;
	eufs.desc_pin = nami_kpi_dma_alloc_kbuf(DESC_PAGE_SIZE, &eufs.desc_kva, &derr);
	if (eufs.desc_pin == NULL) {
		return derr ? derr : ENOMEM;
	}
	uint64_t dseg_len = 0;
	if (!nami_kpi_dma_get_segment(eufs.desc_pin, 0, &eufs.desc_pa, &dseg_len) ||
	    dseg_len < DESC_PAGE_SIZE) {
		return EIO;
	}

	eufs.bounce_pin = nami_kpi_dma_alloc_kbuf(BOUNCE_SIZE, &eufs.bounce_kva, &derr);
	if (eufs.bounce_pin == NULL) {
		return derr ? derr : ENOMEM;
	}
	(void)nami_kpi_dma_get_segment(eufs.bounce_pin, 0, &eufs.bounce_pa, NULL);
	return 0;
}

static int
eufs_scsi_locked_ex(uint8_t lun, const uint8_t *cdb, size_t cdb_len,
    uint32_t xfer_len, int dir, bool polled, uint32_t *ocs_out,
    uint8_t *resp_hdr_out)
{
	struct exynos_utrd *utrl = (struct exynos_utrd *)((uint8_t *)eufs.desc_kva + DMA_UTRL_OFF);
	uint8_t *ucd_base = (uint8_t *)eufs.desc_kva + DMA_UCD_OFF;
	uint8_t *ucd_cmd  = ucd_base;
	uint8_t *ucd_resp = ucd_base + UCD_RESP_OFF;
	uint8_t *ucd_prdt = ucd_base + UCD_PRDT_OFF;
	uint32_t stride   = eufs.prdt_stride ? eufs.prdt_stride : PRDT_STRIDE_STD;

	if (ocs_out != NULL) {
		*ocs_out = 0xffu;
	}
	if (xfer_len > BOUNCE_SIZE || (stride != PRDT_STRIDE_STD && stride != PRDT_STRIDE_FMP)) {
		return EINVAL;
	}

	memset(&utrl[0], 0, sizeof(utrl[0]));
	memset(ucd_base, 0, UCD_PRDT_OFF + PRDT_MAX * stride);

	ucd_cmd[0] = 0x01u; /* COMMAND UPIU */
	ucd_cmd[1] = (dir == 1) ? 0x20u : ((dir == 2) ? 0x40u : 0u);
	ucd_cmd[2] = lun;
	ucd_cmd[3] = ++eufs.tag;
	ucd_cmd[12] = (uint8_t)(xfer_len >> 24);
	ucd_cmd[13] = (uint8_t)(xfer_len >> 16);
	ucd_cmd[14] = (uint8_t)(xfer_len >> 8);
	ucd_cmd[15] = (uint8_t)xfer_len;
	memcpy(&ucd_cmd[16], cdb, cdb_len);

	uint32_t prdt_n = 0;
	if (xfer_len > 0) {
		uint64_t off = 0;
		while (off < xfer_len) {
			if (prdt_n >= PRDT_MAX) {
				return EMSGSIZE;
			}
			uint64_t seg_pa = 0, seg_len = 0;
			if (eufs.bounce_pin != NULL) {
				if (!nami_kpi_dma_get_segment(eufs.bounce_pin, off, &seg_pa, &seg_len) ||
				    seg_len == 0) {
					return EIO;
				}
			} else {
				seg_pa  = eufs.bounce_pa + off;
				seg_len = BOUNCE_SIZE - off;
			}
			uint64_t take = xfer_len - off;
			if (take > seg_len) {
				take = seg_len;
			}
			if (take > UFS_BLOCK) {
				/* GS201 ABL sets VS_TXPRDT/RXPRDT_ENTRY_SIZE=0xc (1<<12 = 4 KiB per PRDT entry). */
				take = UFS_BLOCK;
			}
			struct exynos_prdt_ent *pe =
			    (struct exynos_prdt_ent *)(ucd_prdt + (size_t)prdt_n * stride);
			pe->addr_lo = (uint32_t)seg_pa;
			pe->addr_hi = (uint32_t)(seg_pa >> 32);
			pe->rsvd    = 0u;
			/* High bits [31:28] = 0 -> Exynos FMP plaintext/bypass mode. */
			pe->dbc     = (uint32_t)(take - 1u);
			prdt_n++;
			off += take;
		}
		nami_kpi_dcache_op((uint64_t)(uintptr_t)eufs.bounce_kva, xfer_len,
		    dir == 1 ? NAMI_DCACHE_CLEAN : NAMI_DCACHE_FLUSH);
	}

	uint64_t ucd_pa = eufs.desc_pa + DMA_UCD_OFF;
	/* CT=1 (UFS storage), DD=dir, I=1; CE=0 & CCI=0 (no inline crypto). */
	utrl[0].dw0    = (1u << 28) | ((uint32_t)(dir & 3) << 25) | (1u << 24);
	utrl[0].dw1    = 0u;
	utrl[0].dw2    = 0x0fu;
	utrl[0].dw3    = 0u;
	utrl[0].ucdba  = (uint32_t)ucd_pa;
	utrl[0].ucdbau = (uint32_t)(ucd_pa >> 32);

	/*
	 * Live GS201 ABL UTRD[1] (resp=0x00080010, prdt=0x00180fff for 4095x4K transfer)
	 * confirms GS201 UFSHCI uses standard JEDEC DWORD offsets and PRDT entry counts
	 * with 16-byte PRDT entries.
	 */
	utrl[0].resp = ((UCD_RESP_OFF / 4u) << 16) | (UCD_RESP_LEN / 4u);
	if (prdt_n > 0) {
		utrl[0].prdt = ((UCD_PRDT_OFF / 4u) << 16) | prdt_n;
	}

	nami_kpi_dcache_op((uint64_t)(uintptr_t)eufs.desc_kva, DESC_PAGE_SIZE, NAMI_DCACHE_FLUSH);
	eufs_wr(REG_UTRLDBR, 1u);

	uint32_t timeout_us = eufs.probe_readonly ? 1000000u : CMD_TIMEOUT_US;
	uint32_t elapsed_us = 0;
	while (eufs_rd(REG_UTRLDBR) & 1u) {
		if (elapsed_us >= timeout_us) {
			if (eufs.probe_readonly) {
				nami_kpi_dcache_op((uint64_t)(uintptr_t)eufs.desc_kva, DESC_PAGE_SIZE,
				    NAMI_DCACHE_INVALIDATE);
				printf("NAMI UFSPROBE[L3]: TIMEOUT is=%#x hcs=%#x dbr=%#x rsr=%#x dw2=%#x uecpa=%#x uecdl=%#x\n",
				    eufs_rd(REG_IS), eufs_rd(REG_HCS), eufs_rd(REG_UTRLDBR),
				    eufs_rd(REG_UTRLRSR), utrl[0].dw2, eufs_rd(REG_UECPA), eufs_rd(0x3cu));
			}
			eufs_utrl_clear(0u);
			return ETIMEDOUT;
		}
		if (polled || elapsed_us < 200u) {
			nami_kpi_delay_us(10u);
			elapsed_us += 10u;
		} else {
			nami_kpi_sleep_ms(1u);
			elapsed_us += 1000u;
		}
	}

	eufs_wr(REG_IS, eufs_rd(REG_IS));
	nami_kpi_dcache_op((uint64_t)(uintptr_t)eufs.desc_kva, DESC_PAGE_SIZE, NAMI_DCACHE_INVALIDATE);
	if (dir == 2 && xfer_len > 0) {
		nami_kpi_dcache_op((uint64_t)(uintptr_t)eufs.bounce_kva, xfer_len, NAMI_DCACHE_INVALIDATE);
	}

	uint32_t ocs = utrl[0].dw2 & 0xffu;
	if (ocs_out != NULL) {
		*ocs_out = ocs;
	}
	if (resp_hdr_out != NULL) {
		memcpy(resp_hdr_out, ucd_resp, 16u);
	}
	if (ocs != 0u) {
		return EIO;
	}
	if (ucd_resp[0] != 0x21u || ucd_resp[6] != 0u || ucd_resp[7] != 0u) {
		return EIO;
	}
	return 0;
}

static int
eufs_scsi_locked(uint8_t lun, const uint8_t *cdb, size_t cdb_len,
    uint32_t xfer_len, int dir, bool polled)
{
	return eufs_scsi_locked_ex(lun, cdb, cdb_len, xfer_len, dir, polled, NULL, NULL);
}

/* ==========================================================================
 * Staged 100% READ-ONLY GS201 UFS diagnostic probe (`namiufsprobe=1|2|3`)
 * ========================================================================== */

static void
eufs_diag_level1_pre_mmio(const struct exynos_ufs_fdt *fdt, bool *pd_on_out)
{
	uint32_t pd_cfg = 0u, pd_sts = 0u;
	bool pd_on = eufs_pd_hsi2_is_on(fdt, &pd_cfg, &pd_sts);
	if (pd_on_out != NULL) {
		*pd_on_out = pd_on;
	}

	printf("NAMI UFSPROBE[L1]: fdt hci=%#llx vs=%#llx pmu=%#llx pd_hsi2=%#llx cmu=%#llx sysreg=%#llx s2mpu=%#llx\n",
	    (unsigned long long)fdt->hci_pa, (unsigned long long)fdt->vs_pa,
	    (unsigned long long)fdt->pmu_pa, (unsigned long long)fdt->pd_hsi2_pa,
	    (unsigned long long)fdt->cmu_hsi2_pa, (unsigned long long)fdt->sysreg_hsi2_pa,
	    (unsigned long long)fdt->s2mpu_hsi2_pa);

	printf("NAMI UFSPROBE[L1]: pd-hsi2 cfg=%#x sts=%#x (%s)\n",
	    pd_cfg, pd_sts, pd_on ? "ON" : "OFF");

	if (fdt->pmu_pa != 0ULL) {
		vm_offset_t pmu_va = nami_kpi_io_map(fdt->pmu_pa, 0x4000u, NAMI_IO_MAP_DEVICE);
		if (pmu_va != 0) {
			uint32_t tcxo = mmio_r32(pmu_va, PMU_TCXO_CTRL_OFF);
			uint32_t iso_direct = fdt->has_phy_iso ? mmio_r32(pmu_va, fdt->phy_iso_off) : 0u;
			uint64_t iso_smc = fdt->has_phy_iso ?
			    exynos_pmu_sec_read(fdt->pmu_pa + fdt->phy_iso_off) : 0ULL;
			printf("NAMI UFSPROBE[L1]: PMU tcxo(+%#x)=%#x ufs-phy-iso(+%#x) direct=%#x smc=%#llx (want mask=%#x val=%#x)\n",
			    PMU_TCXO_CTRL_OFF, tcxo, fdt->phy_iso_off, iso_direct,
			    (unsigned long long)iso_smc, fdt->phy_iso_mask, fdt->phy_iso_val);
			nami_kpi_io_unmap(pmu_va, 0x4000u);
		}
	}

	if (!pd_on) {
		printf("NAMI UFSPROBE[L1]: pd-hsi2 is OFF — refusing CMU/SYSREG/S2MPU/HCI reads to avoid bus hang\n");
		return;
	}

	if (fdt->cmu_hsi2_pa != 0ULL) {
		vm_offset_t cmu_va = nami_kpi_io_map(fdt->cmu_hsi2_pa, 0x4000u, NAMI_IO_MAP_DEVICE);
		if (cmu_va != 0) {
			uint32_t opt = mmio_r32(cmu_va, 0x0800u);
			printf("NAMI UFSPROBE[L1]: CMU_HSI2 opt(+0x800)=%#x (auto_cg=%u)\n",
			    opt, (opt >> 28) & 1u);
			printf("NAMI UFSPROBE[L1]: CMU_HSI2 mux 0x600..0x63c:");
			for (uint32_t off = 0x600u; off <= 0x63cu; off += 4u) {
				uint32_t v = mmio_r32(cmu_va, off);
				if (v != 0u) {
					printf(" +%#x=%#x", off, v);
				}
			}
			printf("\n");

			/* Report gates where CG_EN(bit 21) is 0 or status busy, plus non-default QCHs */
			printf("NAMI UFSPROBE[L1]: CMU_HSI2 gated/off GAT (0x2000..0x2100):");
			uint32_t gated_n = 0u;
			for (uint32_t off = 0x2000u; off <= 0x2100u; off += 4u) {
				uint32_t v = mmio_r32(cmu_va, off);
				if (v != 0u && ((v & (1u << 21)) == 0u || (v & (1u << 28)) != 0u)) {
					if (gated_n < 16u) {
						printf(" +%#x=%#x", off, v);
					}
					gated_n++;
				}
			}
			printf(" (total=%u)\n", gated_n);

			printf("NAMI UFSPROBE[L1]: CMU_HSI2 QCH (0x3000..0x30c0) stopped/auto:");
			uint32_t qch_n = 0u;
			for (uint32_t off = 0x3000u; off <= 0x30c0u; off += 4u) {
				uint32_t v = mmio_r32(cmu_va, off);
				if (v != 0u && (v & 0x3u) != 0x2u) {
					if (qch_n < 16u) {
						printf(" +%#x=%#x", off, v);
					}
					qch_n++;
				}
			}
			printf(" (total=%u)\n", qch_n);
			nami_kpi_io_unmap(cmu_va, 0x4000u);
		}
	}

	if (fdt->sysreg_hsi2_pa != 0ULL && fdt->has_iocc) {
		vm_offset_t sr_va = nami_kpi_io_map(fdt->sysreg_hsi2_pa, 0x1000u, NAMI_IO_MAP_DEVICE);
		if (sr_va != 0) {
			uint32_t iocc = mmio_r32(sr_va, fdt->iocc_off);
			printf("NAMI UFSPROBE[L1]: SYSREG_HSI2 ufs-iocc(+%#x)=%#x (want mask=%#x val=%#x)\n",
			    fdt->iocc_off, iocc, fdt->iocc_mask, fdt->iocc_val);
			nami_kpi_io_unmap(sr_va, 0x1000u);
		}
	}

	if (fdt->s2mpu_hsi2_pa != 0ULL) {
		vm_offset_t s2_va = nami_kpi_io_map(fdt->s2mpu_hsi2_pa, 0x10000u, NAMI_IO_MAP_DEVICE);
		if (s2_va != 0) {
			uint32_t ver   = mmio_r32(s2_va, S2MPU_VERSION);
			uint32_t ctrl0 = mmio_r32(s2_va, S2MPU_CTRL0);
			uint32_t ctrl1 = mmio_r32(s2_va, S2MPU_CTRL1);
			uint32_t cfg   = mmio_r32(s2_va, S2MPU_CFG);
			uint32_t sts   = mmio_r32(s2_va, S2MPU_STATUS);
			uint32_t flt   = mmio_r32(s2_va, S2MPU_FAULT_STATUS);
			printf("NAMI UFSPROBE[L1]: S2MPU_HSI2 ver=%#x ctrl0=%#x(en=%u) ctrl1=%#x cfg=%#x sts=%#x fault=%#x\n",
			    ver, ctrl0, ctrl0 & 1u, ctrl1, cfg, sts, flt);
			/* Sample L1 MPT entries for low DRAM (GB 2,3) and high DRAM (GB 34,36,40) on VID 0..2 */
			static const uint32_t sample_gbs[] = { 2u, 3u, 34u, 35u, 36u, 40u };
			for (uint32_t vid = 0u; vid < 3u; vid++) {
				printf("NAMI UFSPROBE[L1]: S2MPU_HSI2 vid%u L1:", vid);
				for (size_t i = 0; i < sizeof(sample_gbs) / sizeof(sample_gbs[0]); i++) {
					uint32_t gb = sample_gbs[i];
					printf(" gb%u=%#x", gb, mmio_r32(s2_va, S2MPU_L1ENTRY_ATTR(vid, gb)));
				}
				printf("\n");
			}
			nami_kpi_io_unmap(s2_va, 0x10000u);
		}
	}

	if (fdt->pinctrl_ufs_pa != 0ULL) {
		vm_offset_t g_va = nami_kpi_io_map(fdt->pinctrl_ufs_pa, 0x1000u, NAMI_IO_MAP_DEVICE);
		if (g_va != 0) {
			printf("NAMI UFSPROBE[L1]: gph3(%#llx) con=%#x dat=%#x pud=%#x\n",
			    (unsigned long long)fdt->pinctrl_ufs_pa,
			    mmio_r32(g_va, 0x00u), mmio_r32(g_va, 0x04u), mmio_r32(g_va, 0x08u));
			nami_kpi_io_unmap(g_va, 0x1000u);
		}
	}
	if (fdt->pinctrl_vcc_pa != 0ULL && fdt->has_vcc_pin) {
		vm_offset_t g_va = nami_kpi_io_map(fdt->pinctrl_vcc_pa, 0x1000u, NAMI_IO_MAP_DEVICE);
		if (g_va != 0) {
			uint32_t con = mmio_r32(g_va, 0x00u);
			uint32_t dat = mmio_r32(g_va, 0x04u);
			printf("NAMI UFSPROBE[L1]: ufs-vcc gpp0-%u(%#llx) con=%#x dat=%#x (vcc_en=%u)\n",
			    fdt->vcc_pin, (unsigned long long)fdt->pinctrl_vcc_pa,
			    con, dat, (dat >> fdt->vcc_pin) & 1u);
			nami_kpi_io_unmap(g_va, 0x1000u);
		}
	}
}

static bool
eufs_diag_level2_hci_vs(void)
{
	printf("NAMI UFSPROBE[L2]: about to read UFSHCI %#llx (flushing netlog 150 ms)...\n",
	    (unsigned long long)eufs.fdt.hci_pa);
	nami_kpi_sleep_ms(150u);

	if (eufs.regs == 0) {
		eufs.regs = nami_kpi_io_map(eufs.fdt.hci_pa, 0x1000u,
		    NAMI_IO_MAP_DEVICE | NAMI_IO_MAP_PERMANENT);
	}
	if (eufs.regs == 0) {
		printf("NAMI UFSPROBE[L2]: failed to map HCI\n");
		return false;
	}

	uint32_t cap     = eufs_rd(REG_CAP);
	uint32_t ver     = eufs_rd(REG_VER);
	uint32_t hcs     = eufs_rd(REG_HCS);
	uint32_t hce     = eufs_rd(REG_HCE);
	uint32_t is_reg  = eufs_rd(REG_IS);
	uint32_t ie_reg  = eufs_rd(REG_IE);
	uint32_t utrlba  = eufs_rd(REG_UTRLBA);
	uint32_t utrlbau = eufs_rd(REG_UTRLBAU);
	uint32_t dbr     = eufs_rd(REG_UTRLDBR);
	uint32_t rsr     = eufs_rd(REG_UTRLRSR);
	uint32_t uecpa   = eufs_rd(REG_UECPA);

	printf("NAMI UFSPROBE[L2]: HCI ver=%#x cap=%#x(64as=%u crypto=%u nutrs=%u) hce=%#x(en=%u cge=%u)\n",
	    ver, cap, (cap & CAP_64AS) ? 1u : 0u, (cap & CAP_CRYPTO) ? 1u : 0u, (cap & 0x1fu) + 1u,
	    hce, (hce & HCE_EN) ? 1u : 0u, (hce & HCE_CGE) ? 1u : 0u);
	printf("NAMI UFSPROBE[L2]: HCI hcs=%#x(dp=%u utrlrdy=%u ucrdy=%u) is=%#x ie=%#x rsr=%#x dbr=%#x utrlba=%#x:%#x uecpa=%#x\n",
	    hcs, (hcs & HCS_DP) ? 1u : 0u, (hcs & HCS_UTRLRDY) ? 1u : 0u, (hcs & HCS_UCRDY) ? 1u : 0u,
	    is_reg, ie_reg, rsr, dbr, utrlbau, utrlba, uecpa);

	if (eufs.fdt.vs_pa != 0ULL) {
		if (eufs.vs_regs == 0) {
			eufs.vs_regs = nami_kpi_io_map(eufs.fdt.vs_pa, 0x1000u,
			    NAMI_IO_MAP_DEVICE | NAMI_IO_MAP_PERMANENT);
		}
		if (eufs.vs_regs != 0) {
			printf("NAMI UFSPROBE[L2]: VS(%#llx) txprdt=%#x rxprdt=%#x utrl_nexus=%#x utmrl_nexus=%#x\n",
			    (unsigned long long)eufs.fdt.vs_pa,
			    mmio_r32(eufs.vs_regs, VS_TXPRDT_ENTRY_SIZE),
			    mmio_r32(eufs.vs_regs, VS_RXPRDT_ENTRY_SIZE),
			    mmio_r32(eufs.vs_regs, VS_UTRL_NEXUS_TYPE),
			    mmio_r32(eufs.vs_regs, VS_UTMRL_NEXUS_TYPE));
			printf("NAMI UFSPROBE[L2]: VS reorder=%#x burst=%#x gpio_out=%#x clkstop=%#x misc=%#x acg_dis=%#x\n",
			    mmio_r32(eufs.vs_regs, VS_DATA_REORDER),
			    mmio_r32(eufs.vs_regs, VS_AXIDMA_BURST_LEN),
			    mmio_r32(eufs.vs_regs, VS_GPIO_OUT),
			    mmio_r32(eufs.vs_regs, VS_CLKSTOP_CTRL),
			    mmio_r32(eufs.vs_regs, VS_MISC),
			    mmio_r32(eufs.vs_regs, VS_IOP_ACG_DISABLE));
		}
	}

	return (hce & HCE_EN) && (hcs & HCS_DP) && (hcs & HCS_UTRLRDY) && (dbr == 0u);
}

static uint32_t
eufs_crc32_ieee(const uint8_t *buf, size_t len)
{
	uint32_t crc = 0xffffffffu;
	for (size_t i = 0; i < len; i++) {
		crc ^= (uint32_t)buf[i];
		for (unsigned b = 0; b < 8u; b++) {
			crc = (crc & 1u) ? ((crc >> 1) ^ 0xedb88320u) : (crc >> 1);
		}
	}
	return ~crc;
}

static bool
eufs_all_zero(const uint8_t *buf, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		if (buf[i] != 0u) {
			return false;
		}
	}
	return true;
}

static void
eufs_dump_hex_block(const char *tag, uint32_t idx, const uint8_t *buf, size_t len)
{
	static const char hex[] = "0123456789abcdef";
	char line[65];
	for (size_t off = 0; off < len; off += 32u) {
		size_t n = len - off;
		if (n > 32u) {
			n = 32u;
		}
		for (size_t j = 0; j < n; j++) {
			line[j * 2u]      = hex[buf[off + j] >> 4];
			line[j * 2u + 1u] = hex[buf[off + j] & 0xfu];
		}
		line[n * 2u] = '\0';
		printf("GPTDUMP %s %u %zu %s\n", tag, idx, off, line);
	}
}

static void
eufs_diag_level3_gpt_ro(bool dump_raw)
{
	uint32_t cap = eufs_rd(REG_CAP);
	bool force_32bit = ((cap & CAP_64AS) == 0u);
	uint32_t arg_32 = 0u;
	if (PE_parse_boot_argn("namiufs_dma32", &arg_32, sizeof(arg_32)) && arg_32 != 0u) {
		force_32bit = true;
	}

	int rc = eufs_alloc_dma_buffers(force_32bit);
	if (rc != 0) {
		printf("NAMI UFSPROBE[L3]: DMA alloc failed (err=%d 32bit=%u)\n", rc, force_32bit ? 1u : 0u);
		return;
	}
	printf("NAMI UFSPROBE[L3]: DMA desc_pa=%#llx bounce_pa=%#llx (32bit=%u)\n",
	    (unsigned long long)eufs.desc_pa, (unsigned long long)eufs.bounce_pa,
	    force_32bit ? 1u : 0u);

	/* Unstop VS internal clocks & probe UniPro power mode / exit Hibern8. */
	if (eufs.vs_regs != 0) {
		uint32_t clkstop = mmio_r32(eufs.vs_regs, VS_CLKSTOP_CTRL);
		if (clkstop & VS_CLKSTOP_MASK) {
			printf("NAMI UFSPROBE[L3]: clearing VS_CLKSTOP_CTRL %#x -> %#x\n",
			    clkstop, clkstop & ~VS_CLKSTOP_MASK);
			mmio_w32(eufs.vs_regs, VS_CLKSTOP_CTRL, clkstop & ~VS_CLKSTOP_MASK);
		}
	}
	uint32_t pwrmode = 0, lanes = 0, linkst = 0;
	int grc1 = eufs_dme_get(0x1571u, &pwrmode); /* PA_PWRMODE */
	int grc2 = eufs_dme_get(0x1560u, &lanes);   /* PA_ACTIVETXDATALANES */
	int grc3 = eufs_dme_get(0xD041u, &linkst);  /* DME_POWERMODEIND / link state */
	printf("NAMI UFSPROBE[L3]: DME_GET pwrmode=%#x(rc=%d) lanes=%#x(rc=%d) d041=%#x(rc=%d)\n",
	    pwrmode, grc1, lanes, grc2, linkst, grc3);
	int hrc = eufs_dme_hiber_exit();
	printf("NAMI UFSPROBE[L3]: DME_HIBERNATE_EXIT rc=%d hcs=%#x is=%#x\n",
	    hrc, eufs_rd(REG_HCS), eufs_rd(REG_IS));

	/* Save ABL's UTRL ring registers so we leave host state clean if probe aborts. */
	uint32_t saved_lo    = eufs_rd(REG_UTRLBA);
	uint32_t saved_hi    = eufs_rd(REG_UTRLBAU);
	uint32_t saved_rsr   = eufs_rd(REG_UTRLRSR);
	uint32_t saved_nexus = (eufs.vs_regs != 0) ? mmio_r32(eufs.vs_regs, VS_UTRL_NEXUS_TYPE) : 0u;

	/* Read-only peek at ABL's own UTRD[0..1] and UCD[1] (cmd + resp + prdt[0..1]). */
	uint64_t abl_utrl_pa = ((uint64_t)saved_hi << 32) | (uint64_t)saved_lo;
	if (abl_utrl_pa != 0ULL) {
		vm_offset_t abl_va = nami_kpi_io_map(abl_utrl_pa, 0x1000u, NAMI_IO_MAP_CACHED);
		if (abl_va != 0) {
			const volatile uint32_t *w = (const volatile uint32_t *)abl_va;
			printf("NAMI UFSPROBE[L3]: ABL UTRD[0]@%#llx: dw0=%#x dw1=%#x dw2=%#x dw3=%#x ucd=%#x:%#x resp=%#x prdt=%#x\n",
			    (unsigned long long)abl_utrl_pa, w[0], w[1], w[2], w[3], w[5], w[4], w[6], w[7]);
			printf("NAMI UFSPROBE[L3]: ABL UTRD[1]@%#llx: dw0=%#x dw1=%#x dw2=%#x dw3=%#x ucd=%#x:%#x resp=%#x prdt=%#x\n",
			    (unsigned long long)(abl_utrl_pa + 32u), w[8], w[9], w[10], w[11], w[13], w[12], w[14], w[15]);
			uint64_t ucd1_pa = ((uint64_t)w[13] << 32) | (uint64_t)w[12];
			nami_kpi_io_unmap(abl_va, 0x1000u);
			if (ucd1_pa != 0ULL) {
				vm_offset_t uva = nami_kpi_io_map(ucd1_pa, 0x400u, NAMI_IO_MAP_CACHED);
				if (uva != 0) {
					const volatile uint32_t *u = (const volatile uint32_t *)uva;
					printf("NAMI UFSPROBE[L3]: ABL UCD1@%#llx cmd=%08x %08x %08x %08x | +0x60(prdt0)=%08x %08x %08x %08x | +0x70=%08x %08x %08x %08x\n",
					    (unsigned long long)ucd1_pa, u[0], u[1], u[2], u[3],
					    u[24], u[25], u[26], u[27], u[28], u[29], u[30], u[31]);
					nami_kpi_io_unmap(uva, 0x400u);
				}
			}
		}
	}

	/* Ensure slot 0 is I_T_L_Q nexus (Linux ufs-exynos sets UTRL_NEXUS_TYPE = 0xffffffff). */
	if (eufs.vs_regs != 0 && saved_nexus != 0xffffffffu) {
		mmio_w32(eufs.vs_regs, VS_UTRL_NEXUS_TYPE, 0xffffffffu);
	}

	eufs_wr(REG_IE, 0u);
	eufs_wr(REG_IS, eufs_rd(REG_IS));
	eufs_wr(REG_UTRLRSR, 0u);
	eufs_wr(REG_UTRLBA, (uint32_t)eufs.desc_pa);
	eufs_wr(REG_UTRLBAU, (uint32_t)(eufs.desc_pa >> 32));
	eufs_wr(REG_UTRLRSR, 1u);

	if (eufs_rd(REG_UTRLBA) != (uint32_t)eufs.desc_pa ||
	    eufs_rd(REG_UTRLBAU) != (uint32_t)(eufs.desc_pa >> 32) ||
	    !(eufs_rd(REG_UTRLRSR) & 1u)) {
		printf("NAMI UFSPROBE[L3]: host rejected UTRLBA=%#llx (readback %#x:%#x rsr=%#x)\n",
		    (unsigned long long)eufs.desc_pa, eufs_rd(REG_UTRLBAU), eufs_rd(REG_UTRLBA),
		    eufs_rd(REG_UTRLRSR));
		goto restore;
	}

	/* 1. Strictly read-only TEST UNIT READY (0x00), with SSU(0xd0) power-mode wakeup if needed */
	static const uint8_t tur[6] = { 0x00u };
	static const uint8_t ssu[6] = { 0x1bu, 0u, 0u, 0u, 0x10u, 0u };
	uint32_t ocs = 0xffu;
	uint8_t rhdr[16] = { 0 };
	rc = EIO;
	for (int i = 0; i < 3; i++) {
		rc = eufs_scsi_locked_ex(0u, tur, sizeof(tur), 0u, 0, false, &ocs, rhdr);
		if (rc == 0) {
			break;
		}
	}
	if (rc != 0) {
		const uint8_t *ur = (const uint8_t *)eufs.desc_kva + DMA_UCD_OFF + UCD_RESP_OFF;
		printf("NAMI UFSPROBE[L3]: TUR(LUN0) pre-SSU rc=%d ocs=%#x resp=[%02x %02x %02x %02x %02x %02x %02x %02x] sense=[%02x %02x %02x %02x %02x %02x]\n",
		    rc, ocs, rhdr[0], rhdr[1], rhdr[2], rhdr[3], rhdr[4], rhdr[5], rhdr[6], rhdr[7],
		    ur[34], ur[36], ur[44], ur[45], ur[46], ur[47]);
		for (int i = 0; i < 3; i++) {
			int src = eufs_scsi_locked_ex(0xd0u, ssu, sizeof(ssu), 0u, 0, false, &ocs, rhdr);
			printf("NAMI UFSPROBE[L3]: SSU(0xd0) try=%d rc=%d ocs=%#x resp6=%#x resp7=%#x\n",
			    i, src, ocs, rhdr[6], rhdr[7]);
			if (src == 0) {
				break;
			}
		}
		for (int i = 0; i < 5; i++) {
			rc = eufs_scsi_locked_ex(0u, tur, sizeof(tur), 0u, 0, false, &ocs, rhdr);
			if (rc == 0) {
				break;
			}
		}
	}
	printf("NAMI UFSPROBE[L3]: TUR(LUN0) rc=%d ocs=%#x resp=[%02x %02x %02x %02x %02x %02x %02x %02x]\n",
	    rc, ocs, rhdr[0], rhdr[1], rhdr[2], rhdr[3], rhdr[4], rhdr[5], rhdr[6], rhdr[7]);
	if (rc != 0) {
		goto restore;
	}

	/* 2. Strictly read-only INQUIRY (0x12) — auto-detect 16 B vs 128 B FMP PRDT stride */
	static const uint8_t inq[6] = { 0x12u, 0u, 0u, 0u, 36u, 0u };
	static const uint32_t strides[2] = { PRDT_STRIDE_STD, PRDT_STRIDE_FMP };
	uint32_t forced_stride = 0u;
	(void)PE_parse_boot_argn("namiufs_prdt_sz", &forced_stride, sizeof(forced_stride));

	bool inq_ok = false;
	for (int si = 0; si < 2; si++) {
		uint32_t s = (forced_stride == PRDT_STRIDE_STD || forced_stride == PRDT_STRIDE_FMP)
		    ? forced_stride : strides[si];
		eufs.prdt_stride = s;
		memset(eufs.bounce_kva, 0, 64u);
		rc = eufs_scsi_locked_ex(0u, inq, sizeof(inq), 36u, 2, false, &ocs, rhdr);
		const uint8_t *b = (const uint8_t *)eufs.bounce_kva;
		if (rc == 0 && (b[8] >= 0x20u && b[8] <= 0x7eu)) {
			char vid[9], pid[17], rev[5];
			memcpy(vid, b + 8, 8); vid[8] = '\0';
			memcpy(pid, b + 16, 16); pid[16] = '\0';
			memcpy(rev, b + 32, 4); rev[4] = '\0';
			printf("NAMI UFSPROBE[L3]: INQUIRY OK (prdt_stride=%u B): vendor=\"%s\" model=\"%s\" rev=\"%s\"\n",
			    s, vid, pid, rev);
			inq_ok = true;
			break;
		}
		printf("NAMI UFSPROBE[L3]: INQUIRY (prdt_stride=%u B) rc=%d ocs=%#x b[0..3]=%02x %02x %02x %02x\n",
		    s, rc, ocs, b[0], b[1], b[2], b[3]);
		if (forced_stride != 0u) {
			break;
		}
	}
	if (!inq_ok) {
		goto restore;
	}

	/* 3. Strictly read-only READ CAPACITY(10) (0x25) */
	static const uint8_t rcap[10] = { 0x25u };
	rc = eufs_scsi_locked_ex(0u, rcap, sizeof(rcap), 8u, 2, false, &ocs, rhdr);
	if (rc == 0) {
		const uint8_t *b = (const uint8_t *)eufs.bounce_kva;
		uint64_t last_lba = (uint64_t)be32_rd(b);
		uint32_t blk_sz   = be32_rd(b + 4);
		uint64_t total_mb = ((last_lba + 1ULL) * (uint64_t)blk_sz) >> 20;
		printf("NAMI UFSPROBE[L3]: LUN0 capacity: blocks=%llu blk_sz=%u (%llu MiB)\n",
		    (unsigned long long)(last_lba + 1ULL), blk_sz, (unsigned long long)total_mb);
	} else {
		printf("NAMI UFSPROBE[L3]: READ CAPACITY(10) failed rc=%d ocs=%#x\n", rc, ocs);
	}

	/* 4. Strictly read-only READ(10) (0x28) of Primary GPT Header (LBA 1) + entries */
	uint8_t rd10[10] = { 0x28u, 0u, 0u, 0u, 0u, 1u, 0u, 0u, 1u, 0u };
	rc = eufs_scsi_locked_ex(0u, rd10, sizeof(rd10), UFS_BLOCK, 2, false, &ocs, rhdr);
	if (rc != 0) {
		printf("NAMI UFSPROBE[L3]: READ(10) LBA 1 failed rc=%d ocs=%#x\n", rc, ocs);
		goto restore;
	}

	const uint8_t *hdr = (const uint8_t *)eufs.bounce_kva;
	if (memcmp(hdr, "EFI PART", 8) != 0) {
		printf("NAMI UFSPROBE[L3]: LBA 1 missing EFI PART sig (%02x %02x %02x %02x)\n",
		    hdr[0], hdr[1], hdr[2], hdr[3]);
		goto restore;
	}
	uint64_t my_lba    = le64_rd(hdr + 24);
	uint64_t alt_lba   = le64_rd(hdr + 32);
	uint64_t first_use = le64_rd(hdr + 40);
	uint64_t last_use  = le64_rd(hdr + 48);
	uint64_t ent_lba   = le64_rd(hdr + 72);
	uint32_t nent      = le32_rd(hdr + 80);
	uint32_t esz       = le32_rd(hdr + 84);
	printf("NAMI UFSPROBE[L3]: GPT valid! my=%llu alt=%llu usable=[%llu..%llu] ent_lba=%llu nent=%u esz=%u\n",
	    (unsigned long long)my_lba, (unsigned long long)alt_lba,
	    (unsigned long long)first_use, (unsigned long long)last_use,
	    (unsigned long long)ent_lba, nent, esz);

	if (esz == 128u && nent > 0u && nent <= 256u) {
		uint32_t ent_blks = ((nent * esz) + UFS_BLOCK - 1u) / UFS_BLOCK;
		if (ent_blks > (BOUNCE_SIZE / UFS_BLOCK)) {
			ent_blks = BOUNCE_SIZE / UFS_BLOCK;
		}
		uint8_t rde[10] = {
			0x28u, 0u,
			(uint8_t)(ent_lba >> 24), (uint8_t)(ent_lba >> 16),
			(uint8_t)(ent_lba >> 8), (uint8_t)ent_lba,
			0u, (uint8_t)(ent_blks >> 8), (uint8_t)ent_blks, 0u,
		};
		rc = eufs_scsi_locked_ex(0u, rde, sizeof(rde), ent_blks * UFS_BLOCK, 2, false, &ocs, rhdr);
		if (rc == 0) {
			const uint8_t *ents = (const uint8_t *)eufs.bounce_kva;
			uint32_t max_e = (ent_blks * UFS_BLOCK) / esz;
			if (max_e > nent) {
				max_e = nent;
			}
			for (uint32_t i = 0; i < max_e; i++) {
				const uint8_t *e = ents + (size_t)i * esz;
				uint8_t type_or = 0u;
				for (unsigned b = 0; b < 16u; b++) {
					type_or |= e[b];
				}
				if (type_or == 0u) {
					continue;
				}
				char pname[37];
				unsigned c;
				for (c = 0; c < 36u; c++) {
					uint16_t ch = (uint16_t)(e[56u + 2u * c] | ((uint16_t)e[57u + 2u * c] << 8));
					if (ch == 0u) {
						break;
					}
					pname[c] = (ch <= 0x7fu) ? (char)ch : '?';
				}
				pname[c] = '\0';
				uint64_t flba  = le64_rd(e + 32u);
				uint64_t llba  = le64_rd(e + 40u);
				uint64_t attrs = le64_rd(e + 48u);
				uint64_t mib   = (llba >= flba) ? (((llba - flba + 1ULL) * UFS_BLOCK) >> 20) : 0ULL;
				printf("NAMI UFSPROBE[L3]: GPT[%02u] %-22s lba=[0x%llx..0x%llx] (%llu MiB) attr=%#llx\n",
				    i, pname, (unsigned long long)flba, (unsigned long long)llba,
				    (unsigned long long)mib, (unsigned long long)attrs);
			}
			if (dump_raw) {
				uint32_t pri_ent_crc = eufs_crc32_ieee(ents, (size_t)nent * esz);
				bool pri_tail_zero = eufs_all_zero(ents + (size_t)nent * esz,
				    (size_t)ent_blks * UFS_BLOCK - (size_t)nent * esz);
				printf("GPTDUMP_BEGIN nent=%u esz=%u ent_blks=%u alt_lba=%llu\n",
				    nent, esz, ent_blks, (unsigned long long)alt_lba);
				for (uint32_t i = 0; i < max_e; i++) {
					eufs_dump_hex_block("ENT", i, ents + (size_t)i * esz, esz);
					if ((i & 3u) == 3u) {
						nami_kpi_sleep_ms(15u);
					}
				}
				/* Re-read LBA 0 (MBR), LBA 1 (Primary HDR), and Backup GPT */
				uint8_t rd0[10] = { 0x28u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 1u, 0u };
				int rc0 = eufs_scsi_locked_ex(0u, rd0, sizeof(rd0), UFS_BLOCK, 2, false, &ocs, rhdr);
				if (rc0 == 0) {
					const uint8_t *mbr = (const uint8_t *)eufs.bounce_kva;
					printf("GPTDUMP MBR_META boot_zero=%u tail_zero=%u crc=0x%08x\n",
					    eufs_all_zero(mbr, 446u) ? 1u : 0u,
					    eufs_all_zero(mbr + 512u, UFS_BLOCK - 512u) ? 1u : 0u,
					    eufs_crc32_ieee(mbr, UFS_BLOCK));
					eufs_dump_hex_block("MBR", 0u, mbr + 446u, 66u);
				}
				int rc1 = eufs_scsi_locked_ex(0u, rd10, sizeof(rd10), UFS_BLOCK, 2, false, &ocs, rhdr);
				if (rc1 == 0) {
					const uint8_t *ph = (const uint8_t *)eufs.bounce_kva;
					printf("GPTDUMP PRI_HDR_META pad_zero=%u crc=0x%08x\n",
					    eufs_all_zero(ph + 92u, UFS_BLOCK - 92u) ? 1u : 0u,
					    eufs_crc32_ieee(ph, UFS_BLOCK));
					eufs_dump_hex_block("PRI_HDR", 0u, ph, 96u);
				}
				uint8_t rdb[10] = {
					0x28u, 0u,
					(uint8_t)(alt_lba >> 24), (uint8_t)(alt_lba >> 16),
					(uint8_t)(alt_lba >> 8), (uint8_t)alt_lba,
					0u, 0u, 1u, 0u,
				};
				uint64_t bak_ent_lba = 0ULL;
				int rcb = eufs_scsi_locked_ex(0u, rdb, sizeof(rdb), UFS_BLOCK, 2, false, &ocs, rhdr);
				if (rcb == 0) {
					const uint8_t *bh = (const uint8_t *)eufs.bounce_kva;
					bak_ent_lba = le64_rd(bh + 72u);
					printf("GPTDUMP BAK_HDR_META pad_zero=%u crc=0x%08x bak_ent_lba=%llu\n",
					    eufs_all_zero(bh + 92u, UFS_BLOCK - 92u) ? 1u : 0u,
					    eufs_crc32_ieee(bh, UFS_BLOCK),
					    (unsigned long long)bak_ent_lba);
					eufs_dump_hex_block("BAK_HDR", 0u, bh, 96u);
				}
				uint32_t bak_ent_crc = 0u;
				bool bak_tail_zero = false;
				if (bak_ent_lba != 0ULL) {
					uint8_t rdbe[10] = {
						0x28u, 0u,
						(uint8_t)(bak_ent_lba >> 24), (uint8_t)(bak_ent_lba >> 16),
						(uint8_t)(bak_ent_lba >> 8), (uint8_t)bak_ent_lba,
						0u, (uint8_t)(ent_blks >> 8), (uint8_t)ent_blks, 0u,
					};
					if (eufs_scsi_locked_ex(0u, rdbe, sizeof(rdbe), ent_blks * UFS_BLOCK, 2, false, &ocs, rhdr) == 0) {
						const uint8_t *be = (const uint8_t *)eufs.bounce_kva;
						bak_ent_crc = eufs_crc32_ieee(be, (size_t)nent * esz);
						bak_tail_zero = eufs_all_zero(be + (size_t)nent * esz,
						    (size_t)ent_blks * UFS_BLOCK - (size_t)nent * esz);
					}
				}
				printf("GPTDUMP_END pri_ent_crc=0x%08x pri_tail_zero=%u bak_ent_crc=0x%08x bak_tail_zero=%u\n",
				    pri_ent_crc, pri_tail_zero ? 1u : 0u,
				    bak_ent_crc, bak_tail_zero ? 1u : 0u);
				nami_kpi_sleep_ms(3000u);
			}
		} else {
			printf("NAMI UFSPROBE[L3]: READ(10) GPT entries failed rc=%d ocs=%#x\n", rc, ocs);
		}
	}

restore:
	if (eufs.vs_regs != 0 && saved_nexus != 0xffffffffu) {
		mmio_w32(eufs.vs_regs, VS_UTRL_NEXUS_TYPE, saved_nexus);
	}
	eufs_wr(REG_UTRLRSR, 0u);
	eufs_wr(REG_UTRLBA, saved_lo);
	eufs_wr(REG_UTRLBAU, saved_hi);
	eufs_wr(REG_UTRLRSR, saved_rsr);
	printf("NAMI UFSPROBE[L3]: done (100%% read-only, restored ABL UTRLBA=%#x:%#x rsr=%#x)\n",
	    saved_hi, saved_lo, saved_rsr);
}

static void
eufs_diag_thread(void *arg, __unused wait_result_t wr)
{
	uint32_t level = (uint32_t)(uintptr_t)arg;
	uint32_t delay_ms = 4000u;
	(void)PE_parse_boot_argn("namiufsprobe_delay", &delay_ms, sizeof(delay_ms));
	if (delay_ms > 30000u) {
		delay_ms = 30000u;
	}
	if (delay_ms > 0u) {
		nami_kpi_sleep_ms(delay_ms);
	}

	printf("NAMI UFSPROBE: starting strictly READ-ONLY diagnostic probe (level=%u)\n", level);
	bool pd_on = false;
	eufs_diag_level1_pre_mmio(&eufs.fdt, &pd_on);
	if (level < 2u || !pd_on) {
		printf("NAMI UFSPROBE: finished at level 1 (pd_on=%u)\n", pd_on ? 1u : 0u);
		goto maybe_reboot;
	}

	bool hci_ok = eufs_diag_level2_hci_vs();
	if (level < 3u || !hci_ok) {
		printf("NAMI UFSPROBE: finished at level 2 (hci_ready=%u)\n", hci_ok ? 1u : 0u);
		goto maybe_reboot;
	}

	eufs_diag_level3_gpt_ro(level >= 4u);

maybe_reboot:
	{
		uint32_t reb = 0u;
		(void)PE_parse_boot_argn("namiufsprobe_reboot", &reb, sizeof(reb));
		if (reb != 0u) {
			printf("NAMI UFSPROBE: auto-rebooting in 2s (mode=%u)\n", reb);
			nami_kpi_sleep_ms(2000u);
			if (eufs.fdt.pmu_pa != 0ULL) {
				exynos_pmu_sec_write(eufs.fdt.pmu_pa + 0x0810ULL,
				    (reb >= 2u) ? 0xfcULL : 0ULL);
			}
			struct nami_smccc_res res = { 0 };
			nami_kpi_smccc_call(0x84000009ULL, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
			    NAMI_SMCCC_CONDUIT_SMC, &res);
		}
	}
}

/* ==========================================================================
 * struct nami_blkdev_ops implementation
 * ========================================================================== */

static int
eufs_probe(__unused void *ctx, struct nami_blkdev_info *info_out)
{
	if (eufs.hw_ready) {
		goto fill_info;
	}

	if (eufs.fdt.hci_pa == 0ULL && !eufs_discover_fdt(&eufs.fdt)) {
		return ENODEV;
	}

	uint32_t pd_cfg = 0u, pd_sts = 0u;
	if (!eufs_pd_hsi2_is_on(&eufs.fdt, &pd_cfg, &pd_sts)) {
		printf("NAMI EXYNOS UFS: pd-hsi2 is OFF (cfg=%#x sts=%#x), refusing HCI access\n",
		    pd_cfg, pd_sts);
		return ENXIO;
	}

	eufs.regs = nami_kpi_io_map(eufs.fdt.hci_pa, 0x1000u,
	    NAMI_IO_MAP_DEVICE | NAMI_IO_MAP_PERMANENT);
	if (eufs.regs == 0) {
		return ENOMEM;
	}
	if (eufs.fdt.vs_pa != 0ULL && eufs.vs_regs == 0) {
		eufs.vs_regs = nami_kpi_io_map(eufs.fdt.vs_pa, 0x1000u,
		    NAMI_IO_MAP_DEVICE | NAMI_IO_MAP_PERMANENT);
	}

	uint32_t cap = eufs_rd(REG_CAP);
	uint32_t hce = eufs_rd(REG_HCE);
	uint32_t hcs = eufs_rd(REG_HCS);
	if (!(hce & HCE_EN) || !(hcs & HCS_DP) || !(hcs & HCS_UTRLRDY)) {
		printf("NAMI EXYNOS UFS: host %#llx not active (hce=%#x hcs=%#x)\n",
		    (unsigned long long)eufs.fdt.hci_pa, hce, hcs);
		return ENXIO;
	}
	uint32_t dbr = eufs_rd(REG_UTRLDBR);
	if (dbr != 0u) {
		printf("NAMI EXYNOS UFS: clearing stale UTRLDBR=%#x from prior stage\n", dbr);
		eufs_wr(REG_UTRLCLR, eufs.fdt.is_exynos ? dbr : ~dbr);
		for (uint32_t w = 0; w < 50u && eufs_rd(REG_UTRLDBR) != 0u; w++) {
			nami_kpi_sleep_ms(1u);
		}
		if (eufs_rd(REG_UTRLDBR) != 0u) {
			eufs_wr(REG_UTRLRSR, 0u);
			nami_kpi_sleep_ms(2u);
		}
		if (eufs_rd(REG_UTRLDBR) != 0u) {
			printf("NAMI EXYNOS UFS: requests still pending in UTRLDBR (%#x)\n",
			    eufs_rd(REG_UTRLDBR));
			return EBUSY;
		}
	}

	if (eufs.vs_regs != 0) {
		uint32_t clkstop = mmio_r32(eufs.vs_regs, VS_CLKSTOP_CTRL);
		if (clkstop & VS_CLKSTOP_MASK) {
			mmio_w32(eufs.vs_regs, VS_CLKSTOP_CTRL, clkstop & ~VS_CLKSTOP_MASK);
		}
		/* ABL leaves slot 0 as I_T (0xfffffffe); set all slots to I_T_L_Q for SCSI. */
		if (mmio_r32(eufs.vs_regs, VS_UTRL_NEXUS_TYPE) != 0xffffffffu) {
			mmio_w32(eufs.vs_regs, VS_UTRL_NEXUS_TYPE, 0xffffffffu);
		}
	}
	/* ABL leaves UniPro in Hibern8 even when VS_CLKSTOP_CTRL == 0; wake link first. */
	(void)eufs_dme_hiber_exit();

	bool need_32bit = ((cap & CAP_64AS) == 0u);
	uint32_t arg_32 = 0u;
	if (PE_parse_boot_argn("namiufs_dma32", &arg_32, sizeof(arg_32)) && arg_32 != 0u) {
		need_32bit = true;
	}
	int derr = eufs_alloc_dma_buffers(need_32bit);
	if (derr != 0) {
		return derr;
	}

	uint32_t forced_stride = PRDT_STRIDE_STD;
	(void)PE_parse_boot_argn("namiufs_prdt_sz", &forced_stride, sizeof(forced_stride));
	eufs.prdt_stride = (forced_stride == PRDT_STRIDE_FMP) ? PRDT_STRIDE_FMP : PRDT_STRIDE_STD;

	if (eufs.lock == NULL) {
		eufs.lock = nami_kpi_mtx_alloc("exynos_ufs");
	}

	eufs_wr(REG_IE, 0u);
	eufs_wr(REG_UTRLRSR, 0u);
	eufs_wr(REG_UTRLBA, (uint32_t)eufs.desc_pa);
	eufs_wr(REG_UTRLBAU, (uint32_t)(eufs.desc_pa >> 32));
	eufs_wr(REG_UTRLRSR, 1u);

	if (eufs_rd(REG_UTRLBA) != (uint32_t)eufs.desc_pa ||
	    eufs_rd(REG_UTRLBAU) != (uint32_t)(eufs.desc_pa >> 32) ||
	    !(eufs_rd(REG_UTRLRSR) & 1u)) {
		printf("NAMI EXYNOS UFS: UTRLBA not accepted by host\n");
		return EIO;
	}

	static const uint8_t tur[6] = { 0 };
	static const uint8_t ssu[6] = { 0x1bu, 0, 0, 0, 0x10u, 0 };
	int rc = EIO;
	for (int i = 0; i < 3; i++) {
		rc = eufs_scsi_locked(0u, tur, sizeof(tur), 0u, 0, true);
		if (rc == 0) {
			break;
		}
	}
	if (rc != 0) {
		for (int i = 0; i < 3; i++) {
			if (eufs_scsi_locked(0xd0u, ssu, sizeof(ssu), 0u, 0, true) == 0) {
				break;
			}
		}
		for (int i = 0; i < 5; i++) {
			rc = eufs_scsi_locked(0u, tur, sizeof(tur), 0u, 0, true);
			if (rc == 0) {
				break;
			}
		}
	}
	if (rc != 0) {
		printf("NAMI EXYNOS UFS: TEST UNIT READY failed (%d)\n", rc);
		return rc;
	}

	eufs.hw_ready = true;
	printf("NAMI EXYNOS UFS: ready at %#llx (ver=%#x cap=%#x byte_gran=%u prdt=%u B ro=%u)\n",
	    (unsigned long long)eufs.fdt.hci_pa, eufs_rd(REG_VER), cap,
	    eufs.fdt.is_exynos ? 1u : 0u, eufs.prdt_stride, eufs.probe_readonly ? 1u : 0u);

fill_info:
	if (info_out != NULL) {
		memset(info_out, 0, sizeof(*info_out));
		info_out->block_size     = UFS_BLOCK;
		info_out->max_xfer_bytes = BOUNCE_SIZE;
		info_out->flags          = NAMI_BLKDEV_F_POLL_CRASH |
		    (eufs.probe_readonly ? NAMI_BLKDEV_F_READONLY : 0u);
		info_out->lun            = eufs.lun;
	}
	return 0;
}

static int
eufs_read_blocks(__unused void *ctx, uint64_t lba, uint32_t count, void *buf)
{
	if (!eufs.hw_ready || count == 0 || (uint64_t)count * UFS_BLOCK > BOUNCE_SIZE) {
		return EINVAL;
	}
	uint8_t cdb[10] = {
		0x28u, 0u,
		(uint8_t)(lba >> 24), (uint8_t)(lba >> 16), (uint8_t)(lba >> 8), (uint8_t)lba,
		0u, (uint8_t)(count >> 8), (uint8_t)count, 0u,
	};
	if (eufs.lock != NULL) {
		nami_kpi_mtx_lock(eufs.lock);
	}
	int rc = eufs_scsi_locked(eufs.lun, cdb, sizeof(cdb), count * UFS_BLOCK, 2, false);
	if (rc == 0) {
		memcpy(buf, eufs.bounce_kva, (size_t)count * UFS_BLOCK);
	}
	if (eufs.lock != NULL) {
		nami_kpi_mtx_unlock(eufs.lock);
	}
	return rc;
}

static int
eufs_write_common(uint64_t lba, uint32_t count, const void *buf, bool polled)
{
	if (!eufs.hw_ready || eufs.probe_readonly || !eufs.guard_writable || count == 0 ||
	    (uint64_t)count * UFS_BLOCK > BOUNCE_SIZE) {
		return EROFS;
	}
	/* Defense-in-depth hardware partition bounds check. */
	if (lba < eufs.guard_first || (uint64_t)count > eufs.guard_nblocks ||
	    (lba - eufs.guard_first) > (eufs.guard_nblocks - count)) {
		printf("NAMI EXYNOS UFS: write guard refused lba=%llu+%u (allowed %llu+%llu)\n",
		    (unsigned long long)lba, count,
		    (unsigned long long)eufs.guard_first, (unsigned long long)eufs.guard_nblocks);
		return EPERM;
	}
	uint8_t cdb[10] = {
		0x2au, 0u,
		(uint8_t)(lba >> 24), (uint8_t)(lba >> 16), (uint8_t)(lba >> 8), (uint8_t)lba,
		0u, (uint8_t)(count >> 8), (uint8_t)count, 0u,
	};
	if (!polled && eufs.lock != NULL) {
		nami_kpi_mtx_lock(eufs.lock);
	}
	memcpy(eufs.bounce_kva, buf, (size_t)count * UFS_BLOCK);
	int rc = eufs_scsi_locked(eufs.lun, cdb, sizeof(cdb), count * UFS_BLOCK, 1, polled);
	if (!polled && eufs.lock != NULL) {
		nami_kpi_mtx_unlock(eufs.lock);
	}
	return rc;
}

static int
eufs_write_blocks(__unused void *ctx, uint64_t lba, uint32_t count, const void *buf)
{
	return eufs_write_common(lba, count, buf, false);
}

static int
eufs_write_blocks_polled(__unused void *ctx, uint64_t lba, uint32_t count, const void *buf)
{
	return eufs_write_common(lba, count, buf, true);
}

static int
eufs_flush_common(bool polled)
{
	if (!eufs.hw_ready) {
		return ENXIO;
	}
	if (eufs.probe_readonly || !eufs.guard_writable) {
		return 0;
	}
	static const uint8_t sync_cdb[10] = { 0x35u, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
	if (!polled && eufs.lock != NULL) {
		nami_kpi_mtx_lock(eufs.lock);
	}
	int rc = eufs_scsi_locked(eufs.lun, sync_cdb, sizeof(sync_cdb), 0u, 0, polled);
	if (!polled && eufs.lock != NULL) {
		nami_kpi_mtx_unlock(eufs.lock);
	}
	return rc;
}

static int
eufs_flush(__unused void *ctx)
{
	return eufs_flush_common(false);
}

static int
eufs_flush_polled(__unused void *ctx)
{
	return eufs_flush_common(true);
}

static void
eufs_on_ready(__unused void *ctx, uint64_t first_block, uint64_t nblocks, bool writable)
{
	eufs.guard_first    = first_block;
	eufs.guard_nblocks  = nblocks;
	eufs.guard_writable = writable && !eufs.probe_readonly;
	printf("NAMI EXYNOS UFS: write guard latched [%llu..%llu) rw=%d\n",
	    (unsigned long long)first_block, (unsigned long long)(first_block + nblocks),
	    eufs.guard_writable ? 1 : 0);
}

static const struct nami_blkdev_ops exynos_ufs_blkdev_ops = {
	NAMI_OPS_INIT(NAMI_BLKDEV_OPS_ABI_VERSION, struct nami_blkdev_ops),
	.name                = "exynos-ufs",
	.probe               = eufs_probe,
	.read_blocks         = eufs_read_blocks,
	.write_blocks        = eufs_write_blocks,
	.flush               = eufs_flush,
	.write_blocks_polled = eufs_write_blocks_polled,
	.flush_polled        = eufs_flush_polled,
	.on_ready            = eufs_on_ready,
};

static void
exynos_ufs_register_early(void)
{
	if (!eufs_discover_fdt(&eufs.fdt)) {
		return;
	}

	uint32_t probe_lvl = 0u;
	(void)PE_parse_boot_argn("namiufsprobe", &probe_lvl, sizeof(probe_lvl));
	if (probe_lvl != 0u) {
		/* Diagnostic mode is strictly READ-ONLY: never register a writable blkdev. */
		eufs.probe_readonly = true;
		thread_t thr = THREAD_NULL;
		if (kernel_thread_start(eufs_diag_thread, (void *)(uintptr_t)probe_lvl, &thr) == KERN_SUCCESS &&
		    thr != THREAD_NULL) {
			thread_deallocate(thr);
		}
		printf("NAMI EXYNOS UFS: armed deferred read-only diagnostic probe (namiufsprobe=%u)\n",
		    probe_lvl);
		return;
	}

	(void)nami_blkdev_register(&exynos_ufs_blkdev_ops, NULL, NULL);
}

NAMI_STARTUP_ENTRY(NAMI_STARTUP_RANK_PROFILE, "exynos-ufs", exynos_ufs_register_early);
