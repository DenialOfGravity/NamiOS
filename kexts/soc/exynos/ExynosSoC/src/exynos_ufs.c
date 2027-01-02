/*
 * exynos_ufs.c — Portable Samsung Exynos / Google Tensor (GS201) UFSHCI block
 * storage driver registering core/nami_blkdev.h (`nami_blkdev_ops`) (SYS-78).
 *
 * Reuses the active UFSHCI host left running by ABL (JEDEC JESD223), allocates
 * 16 KiB physically contiguous UTRL/UCD descriptors plus a 256 KiB scatter-gather
 * DMA bounce buffer via `nami_kpi_dma_alloc_kbuf()` + `nami_kpi_dma_get_segment()`
 * (zero private VM headers required), and enforces a defense-in-depth hardware
 * write-guard latched by `on_ready()`.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <kern/clock.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <pexpert/arm64/nami_board.h>
#include <sys/errno.h>
#include <sys/systm.h>

#include "nami_abi.h"
#include "nami_blkdev.h"
#include "nami_fdt.h"
#include "nami_kpi.h"
#include "nami_startup.h"

#define REG_CAP         0x00u
#define REG_VER         0x08u
#define REG_IS          0x20u
#define REG_IE          0x24u
#define REG_HCS         0x30u
#define REG_HCE         0x34u
#define REG_UTRLBA      0x50u
#define REG_UTRLBAU     0x54u
#define REG_UTRLDBR     0x58u
#define REG_UTRLCLR     0x5cu
#define REG_UTRLRSR     0x60u

#define HCS_DP          (1u << 0)
#define HCS_UTRLRDY     (1u << 1)

#define UFS_BLOCK       4096u
#define BOUNCE_SIZE     (256u << 10)    /* 256 KiB bounce (<= 16 x 16 KiB pages) */
#define PRDT_MAX        32u
#define DESC_PAGE_SIZE  16384u
#define DMA_UTRL_OFF    0x0000u         /* 1 KiB aligned (32 * 32 B = 1 KiB) */
#define DMA_UCD_OFF     0x1000u         /* 128 B aligned */
#define CMD_TIMEOUT_US  5000000u

struct exynos_utrd {
	uint32_t dw0, dw1, dw2, dw3;
	uint32_t ucdba, ucdbau;
	uint32_t resp;
	uint32_t prdt;
};

struct exynos_prdt_ent {
	uint32_t addr_lo, addr_hi, rsvd, dbc;
};

struct exynos_ucd {
	uint8_t                cmd[512];
	uint8_t                resp[512];
	struct exynos_prdt_ent prdt[PRDT_MAX];
};

static struct {
	vm_offset_t     regs;
	uint64_t        regs_pa;
	nami_dma_pin_t  desc_pin;
	void           *desc_kva;
	uint64_t        desc_pa;
	nami_dma_pin_t  bounce_pin;
	void           *bounce_kva;
	lck_grp_t      *lck_grp;
	lck_mtx_t      *lock;
	uint8_t         lun;
	uint8_t         tag;
	bool            hw_ready;
	uint64_t        guard_first;
	uint64_t        guard_nblocks;
	bool            guard_writable;
} eufs;

static inline uint32_t
eufs_rd(uint32_t off)
{
	return *(volatile uint32_t *)(eufs.regs + off);
}

static inline void
eufs_wr(uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(eufs.regs + off) = v;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static int
eufs_scsi_locked(uint8_t lun, const uint8_t *cdb, size_t cdb_len,
    uint32_t xfer_len, int dir, bool polled)
{
	struct exynos_utrd *utrl = (struct exynos_utrd *)((uint8_t *)eufs.desc_kva + DMA_UTRL_OFF);
	struct exynos_ucd  *ucd  = (struct exynos_ucd *)((uint8_t *)eufs.desc_kva + DMA_UCD_OFF);

	if (xfer_len > BOUNCE_SIZE) {
		return EINVAL;
	}

	memset(&utrl[0], 0, sizeof(utrl[0]));
	memset(ucd, 0, sizeof(*ucd));

	ucd->cmd[0] = 0x01u; /* COMMAND UPIU */
	ucd->cmd[1] = (dir == 1) ? 0x20u : ((dir == 2) ? 0x40u : 0u);
	ucd->cmd[2] = lun;
	ucd->cmd[3] = ++eufs.tag;
	ucd->cmd[12] = (uint8_t)(xfer_len >> 24);
	ucd->cmd[13] = (uint8_t)(xfer_len >> 16);
	ucd->cmd[14] = (uint8_t)(xfer_len >> 8);
	ucd->cmd[15] = (uint8_t)xfer_len;
	memcpy(&ucd->cmd[16], cdb, cdb_len);

	uint32_t prdt_n = 0;
	if (xfer_len > 0) {
		uint64_t off = 0;
		while (off < xfer_len) {
			if (prdt_n >= PRDT_MAX) {
				return EMSGSIZE;
			}
			uint64_t seg_pa = 0, seg_len = 0;
			if (!nami_kpi_dma_get_segment(eufs.bounce_pin, off, &seg_pa, &seg_len) ||
			    seg_len == 0) {
				return EIO;
			}
			uint64_t take = xfer_len - off;
			if (take > seg_len) {
				take = seg_len;
			}
			if (take > (256u << 10)) {
				take = (256u << 10);
			}
			ucd->prdt[prdt_n].addr_lo = (uint32_t)seg_pa;
			ucd->prdt[prdt_n].addr_hi = (uint32_t)(seg_pa >> 32);
			ucd->prdt[prdt_n].rsvd    = 0u;
			ucd->prdt[prdt_n].dbc     = (uint32_t)(take - 1u);
			prdt_n++;
			off += take;
		}
		nami_kpi_dcache_op((uint64_t)(uintptr_t)eufs.bounce_kva, xfer_len,
		    dir == 1 ? NAMI_DCACHE_CLEAN : NAMI_DCACHE_FLUSH);
	}

	uint64_t ucd_pa = eufs.desc_pa + DMA_UCD_OFF;
	utrl[0].dw0    = (1u << 28) | ((uint32_t)dir << 25) | (1u << 24);
	utrl[0].dw2    = 0x0fu;
	utrl[0].ucdba  = (uint32_t)ucd_pa;
	utrl[0].ucdbau = (uint32_t)(ucd_pa >> 32);
	utrl[0].resp   = ((512u / 4u) << 16) | (512u / 4u);
	if (prdt_n > 0) {
		utrl[0].prdt = ((1024u / 4u) << 16) | prdt_n;
	}

	nami_kpi_dcache_op((uint64_t)(uintptr_t)eufs.desc_kva, DESC_PAGE_SIZE, NAMI_DCACHE_FLUSH);
	eufs_wr(REG_UTRLDBR, 1u);

	uint32_t elapsed_us = 0;
	while (eufs_rd(REG_UTRLDBR) & 1u) {
		if (elapsed_us >= CMD_TIMEOUT_US) {
			eufs_wr(REG_UTRLCLR, ~1u);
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

	if ((utrl[0].dw2 & 0xffu) != 0u) {
		return EIO;
	}
	if (ucd->resp[0] != 0x21u || ucd->resp[6] != 0u || ucd->resp[7] != 0u) {
		return EIO;
	}
	return 0;
}

static int
eufs_probe(__unused void *ctx, struct nami_blkdev_info *info_out)
{
	if (eufs.hw_ready) {
		goto fill_info;
	}

	uint64_t pa = 0;
	if (nami_fdt_available()) {
		nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "samsung,exynos-ufs");
		if (n == NAMI_FDT_NODE_INVALID) {
			n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "google,gs101-ufs");
		}
		if (n != NAMI_FDT_NODE_INVALID && nami_fdt_node_enabled(n)) {
			(void)nami_fdt_get_reg(n, 0, &pa, NULL);
		}
	}
	if (pa == 0) {
		(void)nami_board_prop_u64("ufs", &pa);
	}
	if (pa == 0) {
		return ENODEV;
	}

	eufs.regs_pa = pa;
	eufs.regs = nami_kpi_io_map(pa, 0x1000u, NAMI_IO_MAP_DEVICE | NAMI_IO_MAP_PERMANENT);
	if (eufs.regs == 0) {
		return ENOMEM;
	}

	uint32_t hce = eufs_rd(REG_HCE);
	uint32_t hcs = eufs_rd(REG_HCS);
	if (!(hce & 1u) || !(hcs & HCS_DP) || !(hcs & HCS_UTRLRDY)) {
		printf("NAMI EXYNOS UFS: host %#llx not active (hce=%#x hcs=%#x)\n",
		    (unsigned long long)pa, hce, hcs);
		return ENXIO;
	}
	if (eufs_rd(REG_UTRLDBR) != 0u) {
		printf("NAMI EXYNOS UFS: requests still pending in UTRLDBR\n");
		return EBUSY;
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

	eufs.lck_grp = lck_grp_alloc_init("exynos_ufs", LCK_GRP_ATTR_NULL);
	if (eufs.lck_grp != NULL) {
		eufs.lock = lck_mtx_alloc_init(eufs.lck_grp, LCK_ATTR_NULL);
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
	printf("NAMI EXYNOS UFS: ready at %#llx (ver=%#x cap=%#x)\n",
	    (unsigned long long)pa, eufs_rd(REG_VER), eufs_rd(REG_CAP));

fill_info:
	if (info_out != NULL) {
		memset(info_out, 0, sizeof(*info_out));
		info_out->block_size     = UFS_BLOCK;
		info_out->max_xfer_bytes = BOUNCE_SIZE;
		info_out->flags          = NAMI_BLKDEV_F_POLL_CRASH;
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
		lck_mtx_lock(eufs.lock);
	}
	int rc = eufs_scsi_locked(eufs.lun, cdb, sizeof(cdb), count * UFS_BLOCK, 2, false);
	if (rc == 0) {
		memcpy(buf, eufs.bounce_kva, (size_t)count * UFS_BLOCK);
	}
	if (eufs.lock != NULL) {
		lck_mtx_unlock(eufs.lock);
	}
	return rc;
}

static int
eufs_write_common(uint64_t lba, uint32_t count, const void *buf, bool polled)
{
	if (!eufs.hw_ready || !eufs.guard_writable || count == 0 ||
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
		lck_mtx_lock(eufs.lock);
	}
	memcpy(eufs.bounce_kva, buf, (size_t)count * UFS_BLOCK);
	int rc = eufs_scsi_locked(eufs.lun, cdb, sizeof(cdb), count * UFS_BLOCK, 1, polled);
	if (!polled && eufs.lock != NULL) {
		lck_mtx_unlock(eufs.lock);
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
	static const uint8_t sync_cdb[10] = { 0x35u, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
	if (!polled && eufs.lock != NULL) {
		lck_mtx_lock(eufs.lock);
	}
	int rc = eufs_scsi_locked(eufs.lun, sync_cdb, sizeof(sync_cdb), 0u, 0, polled);
	if (!polled && eufs.lock != NULL) {
		lck_mtx_unlock(eufs.lock);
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
	eufs.guard_writable = writable;
	printf("NAMI EXYNOS UFS: write guard latched [%llu..%llu) rw=%d\n",
	    (unsigned long long)first_block, (unsigned long long)(first_block + nblocks),
	    writable ? 1 : 0);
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
	bool present = false;
	if (nami_fdt_available()) {
		if (nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "samsung,exynos-ufs") != NAMI_FDT_NODE_INVALID ||
		    nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "google,gs101-ufs") != NAMI_FDT_NODE_INVALID) {
			present = true;
		}
	}
	if (!present) {
		uint64_t pa = 0;
		const char *soc = nami_board_soc();
		if (soc != NULL && strncmp(soc, "gs201", 5) == 0 && nami_board_prop_u64("ufs", &pa) && pa != 0) {
			present = true;
		}
	}
	if (!present) {
		return;
	}
	(void)nami_blkdev_register(&exynos_ufs_blkdev_ops, NULL, NULL);
}

NAMI_STARTUP_ENTRY(NAMI_STARTUP_RANK_PROFILE, "exynos-ufs", exynos_ufs_register_early);
