/*
 * exynos_acpm_mbox.c — Unified Samsung Exynos / Google Tensor (GS101/GS201)
 * ACPM mailbox & shared-SRAM provider for `core/nami_mbox.h` (SYS-85).
 *
 * Sole owner of the ACPM mailbox MMIO (`acpm_mbox`) and shared-SRAM
 * (`acpm_sram`) mappings. Discovers hardware from live FDT
 * (`google,gs-acpm-ipc`, `google,acpm-ipc`, `samsung,exynos-acpm-ipc`) or
 * `/chosen/nami-board`, validates SRAM initdata and per-channel queue
 * descriptors, serializes each channel with its own mutex (`nami_kpi_mtx_t`),
 * and registers `struct nami_mbox_ops` at `NAMI_PHASE_PROFILE` so PMIC,
 * CPUFreq, TMU, and future ACPM consumers talk strictly through `core/nami_mbox`
 * with zero peer kext links (`SYS-62`).
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <libkern/libkern.h>
#include <pexpert/arm64/nami_board.h>
#include <sys/errno.h>
#include <sys/systm.h>

#include "nami_abi.h"
#include "nami_fdt.h"
#include "nami_iface.h"
#include "nami_kpi.h"
#include "nami_mbox.h"
#include "nami_startup.h"

#include "exynos_acpm_hw.h"

struct exynos_acpm_mbox_state {
	struct exynos_acpm_dev dev;
	uint64_t               mbox_pa;
	uint64_t               sram_pa;
	uint32_t               fdt_phandle;
	vm_offset_t            mbox_va;
	vm_offset_t            sram_va;
	nami_kpi_mtx_t         prov_mtx;
	nami_kpi_mtx_t         ch_mtx[EXYNOS_ACPM_MAX_CHANNELS];
};

static struct exynos_acpm_mbox_state g_acpm_mbox;

static vm_offset_t
exynos_acpm_space_va(const struct exynos_acpm_mbox_state *st, uint32_t space, uint32_t off)
{
	if (space == EXYNOS_ACPM_SPACE_MBOX) {
		if (st->mbox_va != 0u && off + 4u <= EXYNOS_ACPM_MBOX_SIZE) {
			return st->mbox_va + off;
		}
	} else if (space == EXYNOS_ACPM_SPACE_SRAM) {
		if (st->sram_va != 0u && off + 4u <= st->dev.sram_size) {
			return st->sram_va + off;
		}
	}
	return 0u;
}

static uint32_t
exynos_acpm_io_rd32(void *io_ctx, uint32_t space, uint32_t off)
{
	const struct exynos_acpm_mbox_state *st = (const struct exynos_acpm_mbox_state *)io_ctx;
	vm_offset_t va = exynos_acpm_space_va(st, space, off);
	if (va == 0u) {
		return 0u;
	}
	uint32_t v = *(volatile uint32_t *)va;
	__asm__ volatile ("dmb oshld" ::: "memory");
	return v;
}

static void
exynos_acpm_io_wr32(void *io_ctx, uint32_t space, uint32_t off, uint32_t val)
{
	const struct exynos_acpm_mbox_state *st = (const struct exynos_acpm_mbox_state *)io_ctx;
	vm_offset_t va = exynos_acpm_space_va(st, space, off);
	if (va != 0u) {
		*(volatile uint32_t *)va = val;
		__asm__ volatile ("dsb sy" ::: "memory");
	}
}

static void
exynos_acpm_io_delay_us(void *io_ctx, uint32_t us)
{
	(void)io_ctx;
	nami_kpi_delay_us(us);
}

static void
exynos_acpm_prov_lock(void *io_ctx)
{
	struct exynos_acpm_mbox_state *st = (struct exynos_acpm_mbox_state *)io_ctx;
	if (st->prov_mtx != NULL) {
		nami_kpi_mtx_lock(st->prov_mtx);
	}
}

static void
exynos_acpm_prov_unlock(void *io_ctx)
{
	struct exynos_acpm_mbox_state *st = (struct exynos_acpm_mbox_state *)io_ctx;
	if (st->prov_mtx != NULL) {
		nami_kpi_mtx_unlock(st->prov_mtx);
	}
}

static void
exynos_acpm_ch_lock(void *io_ctx, uint32_t ch)
{
	struct exynos_acpm_mbox_state *st = (struct exynos_acpm_mbox_state *)io_ctx;
	if (ch < EXYNOS_ACPM_MAX_CHANNELS) {
		nami_kpi_mtx_t m = __atomic_load_n(&st->ch_mtx[ch], __ATOMIC_ACQUIRE);
		if (m != NULL) {
			nami_kpi_mtx_lock(m);
		}
	}
}

static void
exynos_acpm_ch_unlock(void *io_ctx, uint32_t ch)
{
	struct exynos_acpm_mbox_state *st = (struct exynos_acpm_mbox_state *)io_ctx;
	if (ch < EXYNOS_ACPM_MAX_CHANNELS) {
		nami_kpi_mtx_t m = __atomic_load_n(&st->ch_mtx[ch], __ATOMIC_ACQUIRE);
		if (m != NULL) {
			nami_kpi_mtx_unlock(m);
		}
	}
}

static const struct exynos_acpm_hw_ops g_acpm_hw_ops = {
	.rd32        = exynos_acpm_io_rd32,
	.wr32        = exynos_acpm_io_wr32,
	.delay_us    = exynos_acpm_io_delay_us,
	.prov_lock   = exynos_acpm_prov_lock,
	.prov_unlock = exynos_acpm_prov_unlock,
	.ch_lock     = exynos_acpm_ch_lock,
	.ch_unlock   = exynos_acpm_ch_unlock,
};

static void *
exynos_acpm_mbox_open_wrap(void *ctx, uint32_t client_id, uint32_t signal_id,
    const char *chan_name, nami_mbox_rx_fn_t rx_cb, void *rx_arg)
{
	struct exynos_acpm_mbox_state *st = (struct exynos_acpm_mbox_state *)ctx;
	void *priv = exynos_acpm_mbox_open_cb(&st->dev, client_id, signal_id,
	    chan_name, rx_cb, rx_arg);
	if (priv == NULL) {
		return NULL;
	}
	struct exynos_acpm_handle *h = (struct exynos_acpm_handle *)priv;
	if (h->ch < EXYNOS_ACPM_MAX_CHANNELS &&
	    __atomic_load_n(&st->ch_mtx[h->ch], __ATOMIC_ACQUIRE) == NULL) {
		exynos_acpm_prov_lock(st);
		if (st->ch_mtx[h->ch] == NULL) {
			nami_kpi_mtx_t m = nami_kpi_mtx_alloc("exynos_acpm_ch");
			__atomic_store_n(&st->ch_mtx[h->ch], m, __ATOMIC_RELEASE);
		}
		exynos_acpm_prov_unlock(st);
	}
	return priv;
}

static void
exynos_acpm_mbox_close_wrap(void *ctx, void *chan_priv)
{
	struct exynos_acpm_mbox_state *st = (struct exynos_acpm_mbox_state *)ctx;
	exynos_acpm_mbox_close_cb(&st->dev, chan_priv);
}

static int
exynos_acpm_mbox_send_wrap(void *ctx, void *chan_priv,
    const void *msg, size_t len, uint32_t timeout_ms)
{
	struct exynos_acpm_mbox_state *st = (struct exynos_acpm_mbox_state *)ctx;
	return exynos_acpm_mbox_send_cb(&st->dev, chan_priv, msg, len, timeout_ms);
}

static bool
exynos_acpm_mbox_ready_wrap(void *ctx, void *chan_priv)
{
	struct exynos_acpm_mbox_state *st = (struct exynos_acpm_mbox_state *)ctx;
	return exynos_acpm_mbox_ready_cb(&st->dev, chan_priv);
}

static int
exynos_acpm_mbox_xfer_wrap(void *ctx, void *chan_priv,
    const void *tx_msg, size_t tx_len,
    void *rx_buf, size_t rx_cap, size_t *rx_len_out, uint32_t timeout_ms)
{
	struct exynos_acpm_mbox_state *st = (struct exynos_acpm_mbox_state *)ctx;
	return exynos_acpm_mbox_xfer_cb(&st->dev, chan_priv, tx_msg, tx_len,
	    rx_buf, rx_cap, rx_len_out, timeout_ms);
}

static const struct nami_mbox_ops g_exynos_acpm_mbox_ops = {
	NAMI_OPS_INIT(NAMI_MBOX_OPS_ABI_VERSION, struct nami_mbox_ops),
	.name  = "exynos-acpm-mbox",
	.open  = exynos_acpm_mbox_open_wrap,
	.close = exynos_acpm_mbox_close_wrap,
	.send  = exynos_acpm_mbox_send_wrap,
	.ready = exynos_acpm_mbox_ready_wrap,
	.xfer  = exynos_acpm_mbox_xfer_wrap,
};

static void
exynos_acpm_mbox_init_early(void)
{
	uint64_t mbox_pa = 0u, sram_pa = 0u, sram_sz = 0u;
	uint32_t init_off = EXYNOS_ACPM_INITDATA_DEFAULT_OFF;
	uint32_t phandle = 0u;

	if (nami_fdt_available()) {
		nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "google,gs-acpm-ipc");
		if (n == NAMI_FDT_NODE_INVALID) {
			n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "google,acpm-ipc");
		}
		if (n == NAMI_FDT_NODE_INVALID) {
			n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "samsung,exynos-acpm-ipc");
		}
		if (n != NAMI_FDT_NODE_INVALID && nami_fdt_node_enabled(n)) {
			(void)nami_fdt_get_reg(n, 0u, &mbox_pa, NULL);
			(void)nami_fdt_get_reg(n, 1u, &sram_pa, &sram_sz);
			(void)nami_fdt_get_u32(n, "initdata-base", &init_off);
			(void)nami_fdt_get_u32(n, "phandle", &phandle);
		}
	}
	if (mbox_pa == 0u) {
		(void)nami_board_prop_u64("acpm_mbox", &mbox_pa);
	}
	if (sram_pa == 0u) {
		(void)nami_board_prop_u64("acpm_sram", &sram_pa);
	}
	if (mbox_pa == 0u || sram_pa == 0u) {
		printf("NAMI EXYNOS ACPM MBOX: absent in FDT/board, declining\n");
		nami_iface_decline("nami_mbox_ops", "no-exynos-acpm");
		return;
	}
	if ((init_off & 3u) != 0u || init_off > (1u << 20)) {
		init_off = EXYNOS_ACPM_INITDATA_DEFAULT_OFF;
	}
	if (sram_sz < (uint64_t)init_off + 0x100u || sram_sz > (1u << 20)) {
		sram_sz = EXYNOS_ACPM_SRAM_DEFAULT_SIZE;
	}

	g_acpm_mbox.prov_mtx = nami_kpi_mtx_alloc("exynos_acpm_prov");
	g_acpm_mbox.mbox_va = nami_kpi_io_map(mbox_pa, EXYNOS_ACPM_MBOX_SIZE,
	    NAMI_IO_MAP_DEVICE | NAMI_IO_MAP_PERMANENT);
	g_acpm_mbox.sram_va = nami_kpi_io_map(sram_pa, (vm_size_t)sram_sz,
	    NAMI_IO_MAP_DEVICE | NAMI_IO_MAP_PERMANENT);
	if (g_acpm_mbox.mbox_va == 0u || g_acpm_mbox.sram_va == 0u) {
		printf("NAMI EXYNOS ACPM MBOX: map failed (mbox=%#llx sram=%#llx)\n",
		    (unsigned long long)mbox_pa, (unsigned long long)sram_pa);
		g_acpm_mbox.mbox_va = 0u;
		g_acpm_mbox.sram_va = 0u;
		nami_iface_decline("nami_mbox_ops", "map-failed");
		return;
	}

	g_acpm_mbox.mbox_pa     = mbox_pa;
	g_acpm_mbox.sram_pa     = sram_pa;
	g_acpm_mbox.fdt_phandle = phandle;
	exynos_acpm_dev_init(&g_acpm_mbox.dev, &g_acpm_hw_ops, &g_acpm_mbox,
	    (uint32_t)sram_sz, init_off);

	int err = nami_mbox_register_controller(&g_exynos_acpm_mbox_ops, &g_acpm_mbox,
	    mbox_pa, phandle);
	if (err != 0) {
		printf("NAMI EXYNOS ACPM MBOX: register failed (%d)\n", err);
		g_acpm_mbox.dev.ready = false;
		return;
	}
	printf("NAMI EXYNOS ACPM MBOX: ready (mbox=%#llx sram=%#llx+%#x init=%#x phandle=%#x)\n",
	    (unsigned long long)mbox_pa, (unsigned long long)sram_pa,
	    (unsigned)sram_sz, init_off, phandle);
}

NAMI_STARTUP_ENTRY(NAMI_PHASE_PROFILE, "exynos-acpm-mbox", exynos_acpm_mbox_init_early);
