/*
 * nami_bus.c — Vendor-neutral southbound bus brokers in core/ (SYS-45, SYS-70, SYS-74).
 *
 * Dual-compiles in XNU (KERNEL) and standalone host unit tests (!KERNEL).
 * Gracefully handles absent bus controllers (logs once, returns NULL/ENODEV,
 * never panics) and keeps GPIO read/write/irq_set_mask lock-free & IRQ-safe.
 *
 * Supports both legacy singleton registration (`nami_<subsys>_register(ops)` as
 * default `ctx = NULL, fdt_phandle = 0` adapters) and multi-instance phandle-routed
 * providers (`nami_<subsys>_register_provider(ops, ctx, fdt_phandle)`).
 */
#if !defined(KERNEL) || defined(ARM64_BOARD_CONFIG_NAMI)

#ifdef KERNEL
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#define NAMI_BUS_LOG(...) printf(__VA_ARGS__)
#else
#include <errno.h>
#include <stdio.h>
#include <string.h>
#ifdef NAMI_BUS_HOST_LOG
#define NAMI_BUS_LOG(...) fprintf(stderr, __VA_ARGS__)
#else
#define NAMI_BUS_LOG(...) ((void)0)
#endif
#endif

#include "nami_bus.h"

#define NAMI_BUS_MAX_PROVIDERS    32u
#define NAMI_BUS_MAX_I2C_HANDLES  32u
#define NAMI_BUS_MAX_SPI_HANDLES  32u
#define NAMI_BUS_MAX_UART_HANDLES 32u
#define NAMI_BUS_MAX_I2C_FILTERS  32u
#define NAMI_BUS_MAX_GPIO_CTRLS   32u

#ifdef KERNEL
static LCK_GRP_DECLARE(nami_bus_lck_grp, "nami_bus");
static LCK_MTX_DECLARE(nami_bus_mtx, &nami_bus_lck_grp);
#define BUS_LOCK()   lck_mtx_lock(&nami_bus_mtx)
#define BUS_UNLOCK() lck_mtx_unlock(&nami_bus_mtx)
#else
#define BUS_LOCK()   ((void)0)
#define BUS_UNLOCK() ((void)0)
#endif

/* ==========================================================================
 * I2C broker
 * ========================================================================== */

struct nami_i2c_provider {
	const struct nami_i2c_ops          *legacy_ops;
	const struct nami_i2c_provider_ops *ops;
	void                               *ctx;
	uint32_t                            fdt_phandle;
};

struct nami_i2c_bus {
	const struct nami_i2c_ops          *legacy_ops;
	const struct nami_i2c_provider_ops *ops;
	void                               *ctx;
	void                               *priv;
	uint64_t                            ctrl_pa;
	uint32_t                            fdt_phandle;
	uint32_t                            refcnt;
};

struct nami_i2c_filter_slot {
	uint64_t             ctrl_pa;
	uint32_t             fdt_phandle;
	uint16_t             addr;
	bool                 used;
	nami_i2c_tx_filter_t fn;
};

static struct nami_i2c_provider    g_i2c_providers[NAMI_BUS_MAX_PROVIDERS];
static uint32_t                    g_i2c_provider_n;
static struct nami_i2c_bus         g_i2c_handles[NAMI_BUS_MAX_I2C_HANDLES];
static struct nami_i2c_filter_slot g_i2c_filters[NAMI_BUS_MAX_I2C_FILTERS];
static bool                        g_i2c_warned_none;

int
nami_i2c_register(const struct nami_i2c_ops *ops)
{
	ops = NAMI_ABI_ADOPT("nami_i2c_ops", ops, NAMI_I2C_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	if (ops->open_by_fdt_pa == NULL || ops->xfer == NULL) {
		return EINVAL;
	}

	BUS_LOCK();
	for (uint32_t i = 0; i < g_i2c_provider_n; i++) {
		if (g_i2c_providers[i].legacy_ops == ops &&
		    g_i2c_providers[i].ops == NULL &&
		    g_i2c_providers[i].fdt_phandle == 0u) {
			BUS_UNLOCK();
			return 0;
		}
	}
	if (g_i2c_provider_n >= NAMI_BUS_MAX_PROVIDERS) {
		BUS_UNLOCK();
		return ENOSPC;
	}
	uint32_t idx = g_i2c_provider_n++;
	g_i2c_providers[idx].legacy_ops = ops;
	g_i2c_providers[idx].ops = NULL;
	g_i2c_providers[idx].ctx = NULL;
	g_i2c_providers[idx].fdt_phandle = 0u;

	/* Forward any pre-registered hard TX allow-lists to the newly registered provider. */
	if (ops->require_tx_filter != NULL) {
		for (uint32_t i = 0; i < NAMI_BUS_MAX_I2C_FILTERS; i++) {
			if (g_i2c_filters[i].used && g_i2c_filters[i].ctrl_pa != 0 &&
			    g_i2c_filters[i].fn != NULL) {
				(void)ops->require_tx_filter(g_i2c_filters[i].ctrl_pa,
				    g_i2c_filters[i].addr, g_i2c_filters[i].fn);
			}
		}
	}
	BUS_UNLOCK();
	NAMI_BUS_LOG("NAMI BUS: registered I2C provider '%s'\n", ops->name ? ops->name : "?");
	return 0;
}

int
nami_i2c_register_provider(const struct nami_i2c_provider_ops *ops, void *ctx,
    uint32_t fdt_phandle)
{
	ops = NAMI_ABI_ADOPT("nami_i2c_provider_ops", ops, NAMI_I2C_PROVIDER_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	if (ops->open == NULL || ops->xfer == NULL) {
		return EINVAL;
	}

	BUS_LOCK();
	for (uint32_t i = 0; i < g_i2c_provider_n; i++) {
		if (g_i2c_providers[i].ops == ops &&
		    g_i2c_providers[i].ctx == ctx &&
		    g_i2c_providers[i].fdt_phandle == fdt_phandle) {
			BUS_UNLOCK();
			return 0;
		}
	}
	if (g_i2c_provider_n >= NAMI_BUS_MAX_PROVIDERS) {
		BUS_UNLOCK();
		return ENOSPC;
	}
	uint32_t idx = g_i2c_provider_n++;
	g_i2c_providers[idx].legacy_ops = NULL;
	g_i2c_providers[idx].ops = ops;
	g_i2c_providers[idx].ctx = ctx;
	g_i2c_providers[idx].fdt_phandle = fdt_phandle;

	if (ops->require_tx_filter != NULL) {
		for (uint32_t i = 0; i < NAMI_BUS_MAX_I2C_FILTERS; i++) {
			if (g_i2c_filters[i].used && g_i2c_filters[i].ctrl_pa != 0 &&
			    g_i2c_filters[i].fn != NULL) {
				(void)ops->require_tx_filter(ctx, g_i2c_filters[i].ctrl_pa,
				    g_i2c_filters[i].addr, g_i2c_filters[i].fn);
			}
		}
	}
	BUS_UNLOCK();
	NAMI_BUS_LOG("NAMI BUS: registered I2C provider '%s' (phandle=%#x)\n",
	    ops->name ? ops->name : "?", (unsigned)fdt_phandle);
	return 0;
}

static bool
i2c_tx_filter_check(uint64_t ctrl_pa, uint32_t fdt_phandle, uint16_t addr,
    const uint8_t *tx, unsigned len)
{
	nami_i2c_tx_filter_t fn = NULL;
	bool found = false;

	BUS_LOCK();
	for (uint32_t i = 0; i < NAMI_BUS_MAX_I2C_FILTERS; i++) {
		if (!g_i2c_filters[i].used || g_i2c_filters[i].addr != addr) {
			continue;
		}
		if ((ctrl_pa != 0 && g_i2c_filters[i].ctrl_pa == ctrl_pa) ||
		    (fdt_phandle != 0 && g_i2c_filters[i].fdt_phandle == fdt_phandle)) {
			fn = g_i2c_filters[i].fn;
			found = true;
			break;
		}
	}
	BUS_UNLOCK();

	if (!found) {
		return true;
	}
	if (fn == NULL) {
		return false;
	}
	return fn(tx, len);
}

static int
i2c_set_filter_common(uint64_t ctrl_pa, uint32_t fdt_phandle, uint16_t addr,
    nami_i2c_tx_filter_t fn)
{
	if (ctrl_pa == 0 && fdt_phandle == 0) {
		return EINVAL;
	}

	BUS_LOCK();
	int slot = -1;
	for (uint32_t i = 0; i < NAMI_BUS_MAX_I2C_FILTERS; i++) {
		if (g_i2c_filters[i].used &&
		    g_i2c_filters[i].ctrl_pa == ctrl_pa &&
		    g_i2c_filters[i].fdt_phandle == fdt_phandle &&
		    g_i2c_filters[i].addr == addr) {
			slot = (int)i;
			break;
		}
		if (!g_i2c_filters[i].used && slot < 0) {
			slot = (int)i;
		}
	}
	if (slot < 0) {
		BUS_UNLOCK();
		return ENOSPC;
	}
	if (fn == NULL) {
		g_i2c_filters[slot].used = false;
		g_i2c_filters[slot].ctrl_pa = 0;
		g_i2c_filters[slot].fdt_phandle = 0;
		g_i2c_filters[slot].fn = NULL;
	} else {
		g_i2c_filters[slot].used = true;
		g_i2c_filters[slot].ctrl_pa = ctrl_pa;
		g_i2c_filters[slot].fdt_phandle = fdt_phandle;
		g_i2c_filters[slot].addr = addr;
		g_i2c_filters[slot].fn = fn;
	}
	if (ctrl_pa != 0) {
		for (uint32_t i = 0; i < g_i2c_provider_n; i++) {
			if (g_i2c_providers[i].legacy_ops != NULL &&
			    g_i2c_providers[i].legacy_ops->require_tx_filter != NULL) {
				(void)g_i2c_providers[i].legacy_ops->require_tx_filter(ctrl_pa, addr, fn);
			} else if (g_i2c_providers[i].ops != NULL &&
			    g_i2c_providers[i].ops->require_tx_filter != NULL) {
				(void)g_i2c_providers[i].ops->require_tx_filter(
				    g_i2c_providers[i].ctx, ctrl_pa, addr, fn);
			}
		}
	}
	BUS_UNLOCK();
	return 0;
}

int
nami_i2c_require_tx_filter(uint64_t ctrl_pa, uint16_t addr, nami_i2c_tx_filter_t fn)
{
	if (ctrl_pa == 0) {
		return EINVAL;
	}
	return i2c_set_filter_common(ctrl_pa, 0u, addr, fn);
}

int
nami_i2c_set_tx_filter(nami_i2c_bus_t *bus, uint16_t addr, nami_i2c_tx_filter_t fn)
{
	if (bus == NULL || (bus->ctrl_pa == 0 && bus->fdt_phandle == 0)) {
		return EINVAL;
	}
	return i2c_set_filter_common(bus->ctrl_pa, bus->fdt_phandle, addr, fn);
}

static nami_i2c_bus_t *
i2c_open_common(uint64_t ctrl_pa, bool match_phandle, uint32_t fdt_phandle,
    uint32_t khz, uint32_t flags)
{
	struct nami_i2c_provider provs[NAMI_BUS_MAX_PROVIDERS];
	uint32_t nprov = 0;

	BUS_LOCK();
	/* Reuse an existing open handle for the same ctrl_pa or non-zero phandle. */
	for (uint32_t i = 0; i < NAMI_BUS_MAX_I2C_HANDLES; i++) {
		if (g_i2c_handles[i].refcnt == 0) {
			continue;
		}
		bool same = (!match_phandle && ctrl_pa != 0 && g_i2c_handles[i].ctrl_pa == ctrl_pa) ||
		    (match_phandle && fdt_phandle != 0 && g_i2c_handles[i].fdt_phandle == fdt_phandle);
		if (same) {
			g_i2c_handles[i].refcnt++;
			nami_i2c_bus_t *h = &g_i2c_handles[i];
			BUS_UNLOCK();
			return h;
		}
	}
	nprov = g_i2c_provider_n;
	for (uint32_t i = 0; i < nprov; i++) {
		provs[i] = g_i2c_providers[i];
	}
	if (nprov == 0 && !g_i2c_warned_none) {
		g_i2c_warned_none = true;
		NAMI_BUS_LOG("NAMI BUS: no I2C controller registered (open pa=%#llx phandle=%#x)\n",
		    (unsigned long long)ctrl_pa, (unsigned)fdt_phandle);
	}
	BUS_UNLOCK();

	for (uint32_t i = 0; i < nprov; i++) {
		if (match_phandle && provs[i].fdt_phandle != fdt_phandle) {
			continue;
		}
		void *priv = NULL;
		if (provs[i].ops != NULL) {
			priv = provs[i].ops->open(provs[i].ctx, ctrl_pa, khz, flags);
		} else if (provs[i].legacy_ops != NULL) {
			priv = provs[i].legacy_ops->open_by_fdt_pa(ctrl_pa, khz, flags);
		}
		if (priv == NULL) {
			continue;
		}
		BUS_LOCK();
		/* Check again in case another thread opened the same bus concurrently. */
		for (uint32_t j = 0; j < NAMI_BUS_MAX_I2C_HANDLES; j++) {
			if (g_i2c_handles[j].refcnt == 0) {
				continue;
			}
			bool same = (!match_phandle && ctrl_pa != 0 && g_i2c_handles[j].ctrl_pa == ctrl_pa) ||
			    (match_phandle && fdt_phandle != 0 && g_i2c_handles[j].fdt_phandle == fdt_phandle);
			if (same &&
			    g_i2c_handles[j].ops == provs[i].ops &&
			    g_i2c_handles[j].legacy_ops == provs[i].legacy_ops &&
			    g_i2c_handles[j].ctx == provs[i].ctx) {
				g_i2c_handles[j].refcnt++;
				nami_i2c_bus_t *h = &g_i2c_handles[j];
				BUS_UNLOCK();
				return h;
			}
		}
		for (uint32_t j = 0; j < NAMI_BUS_MAX_I2C_HANDLES; j++) {
			if (g_i2c_handles[j].refcnt == 0) {
				g_i2c_handles[j].legacy_ops = provs[i].legacy_ops;
				g_i2c_handles[j].ops = provs[i].ops;
				g_i2c_handles[j].ctx = provs[i].ctx;
				g_i2c_handles[j].priv = priv;
				g_i2c_handles[j].ctrl_pa = ctrl_pa;
				g_i2c_handles[j].fdt_phandle = match_phandle ? fdt_phandle : provs[i].fdt_phandle;
				g_i2c_handles[j].refcnt = 1u;
				nami_i2c_bus_t *h = &g_i2c_handles[j];
				BUS_UNLOCK();
				return h;
			}
		}
		BUS_UNLOCK();
		if (provs[i].ops != NULL && provs[i].ops->close != NULL) {
			provs[i].ops->close(provs[i].ctx, priv);
		} else if (provs[i].legacy_ops != NULL && provs[i].legacy_ops->close != NULL) {
			provs[i].legacy_ops->close(priv);
		}
		return NULL;
	}
	return NULL;
}

nami_i2c_bus_t *
nami_i2c_open_by_fdt_pa(uint64_t ctrl_pa, uint32_t khz, uint32_t flags)
{
	if (ctrl_pa == 0) {
		return NULL;
	}
	return i2c_open_common(ctrl_pa, false, 0u, khz, flags);
}

nami_i2c_bus_t *
nami_i2c_open_by_phandle(uint32_t fdt_phandle, uint32_t khz, uint32_t flags)
{
	return i2c_open_common(0ULL, true, fdt_phandle, khz, flags);
}

void
nami_i2c_close(nami_i2c_bus_t *bus)
{
	if (bus == NULL) {
		return;
	}
	const struct nami_i2c_ops *lops = NULL;
	const struct nami_i2c_provider_ops *ops = NULL;
	void *ctx = NULL;
	void *priv = NULL;

	BUS_LOCK();
	if (bus->refcnt > 0) {
		bus->refcnt--;
		if (bus->refcnt == 0) {
			lops = bus->legacy_ops;
			ops = bus->ops;
			ctx = bus->ctx;
			priv = bus->priv;
			bus->legacy_ops = NULL;
			bus->ops = NULL;
			bus->ctx = NULL;
			bus->priv = NULL;
			bus->ctrl_pa = 0;
			bus->fdt_phandle = 0;
		}
	}
	BUS_UNLOCK();

	if (ops != NULL && ops->close != NULL) {
		ops->close(ctx, priv);
	} else if (lops != NULL && lops->close != NULL) {
		lops->close(priv);
	}
}

int
nami_i2c_xfer(nami_i2c_bus_t *bus, uint16_t addr,
    const struct nami_i2c_msg *msgs, unsigned nmsgs)
{
	if (bus == NULL || (bus->ops == NULL && bus->legacy_ops == NULL)) {
		return ENODEV;
	}
	if (msgs == NULL || nmsgs == 0) {
		return EINVAL;
	}
	for (unsigned i = 0; i < nmsgs; i++) {
		if (msgs[i].len == 0 || msgs[i].buf == NULL) {
			return EINVAL;
		}
		if (!(msgs[i].flags & NAMI_I2C_M_RD)) {
			if (!i2c_tx_filter_check(bus->ctrl_pa, bus->fdt_phandle, addr,
			    msgs[i].buf, msgs[i].len)) {
				return EPERM;
			}
		}
	}
	if (bus->ops != NULL) {
		return bus->ops->xfer != NULL
		    ? bus->ops->xfer(bus->ctx, bus->priv, addr, msgs, nmsgs)
		    : ENODEV;
	}
	return bus->legacy_ops->xfer != NULL
	    ? bus->legacy_ops->xfer(bus->priv, addr, msgs, nmsgs)
	    : ENODEV;
}

int
nami_i2c_write_read(nami_i2c_bus_t *bus, uint16_t addr,
    const uint8_t *tx, unsigned tx_len, uint8_t *rx, unsigned rx_len)
{
	struct nami_i2c_msg msgs[2];
	unsigned nmsgs = 0;

	if ((tx_len == 0 && rx_len == 0) || tx_len > UINT16_MAX || rx_len > UINT16_MAX) {
		return EINVAL;
	}
	if (tx_len > 0) {
		if (tx == NULL) {
			return EINVAL;
		}
		msgs[nmsgs].flags = 0u;
		msgs[nmsgs].len = (uint16_t)tx_len;
		msgs[nmsgs].buf = (uint8_t *)(uintptr_t)tx;
		nmsgs++;
	}
	if (rx_len > 0) {
		if (rx == NULL) {
			return EINVAL;
		}
		msgs[nmsgs].flags = NAMI_I2C_M_RD;
		msgs[nmsgs].len = (uint16_t)rx_len;
		msgs[nmsgs].buf = rx;
		nmsgs++;
	}
	return nami_i2c_xfer(bus, addr, msgs, nmsgs);
}

bool
nami_i2c_ready(nami_i2c_bus_t *bus)
{
	if (bus == NULL || (bus->ops == NULL && bus->legacy_ops == NULL)) {
		return false;
	}
	if (bus->ops != NULL) {
		return bus->ops->ready != NULL ? bus->ops->ready(bus->ctx, bus->priv) : true;
	}
	return bus->legacy_ops->ready != NULL ? bus->legacy_ops->ready(bus->priv) : true;
}

int
nami_i2c_set_khz(nami_i2c_bus_t *bus, uint32_t khz)
{
	if (bus == NULL || (bus->ops == NULL && bus->legacy_ops == NULL)) {
		return ENODEV;
	}
	if (bus->ops != NULL) {
		if (bus->ops->set_khz == NULL) {
			return ENOTSUP;
		}
		return bus->ops->set_khz(bus->ctx, bus->priv, khz);
	}
	if (bus->legacy_ops->set_khz == NULL) {
		return ENOTSUP;
	}
	return bus->legacy_ops->set_khz(bus->priv, khz);
}

uint32_t
nami_i2c_get_khz(nami_i2c_bus_t *bus)
{
	if (bus == NULL || (bus->ops == NULL && bus->legacy_ops == NULL)) {
		return 0u;
	}
	if (bus->ops != NULL) {
		return bus->ops->get_khz != NULL ? bus->ops->get_khz(bus->ctx, bus->priv) : 0u;
	}
	return bus->legacy_ops->get_khz != NULL ? bus->legacy_ops->get_khz(bus->priv) : 0u;
}

uint32_t
nami_i2c_last_status(nami_i2c_bus_t *bus)
{
	if (bus == NULL || (bus->ops == NULL && bus->legacy_ops == NULL)) {
		return 0u;
	}
	if (bus->ops != NULL) {
		return bus->ops->last_status != NULL ? bus->ops->last_status(bus->ctx, bus->priv) : 0u;
	}
	return bus->legacy_ops->last_status != NULL ? bus->legacy_ops->last_status(bus->priv) : 0u;
}

/* ==========================================================================
 * SPI broker (half-duplex TX/RX + full-duplex TX+RX)
 * ========================================================================== */

struct nami_spi_provider {
	const struct nami_spi_ops          *legacy_ops;
	const struct nami_spi_provider_ops *ops;
	void                               *ctx;
	uint32_t                            fdt_phandle;
};

struct nami_spi_bus {
	const struct nami_spi_ops          *legacy_ops;
	const struct nami_spi_provider_ops *ops;
	void                               *ctx;
	void                               *priv;
	uint64_t                            ctrl_pa;
	uint32_t                            fdt_phandle;
	uint32_t                            cs;
	uint32_t                            refcnt;
};

static struct nami_spi_provider g_spi_providers[NAMI_BUS_MAX_PROVIDERS];
static uint32_t                 g_spi_provider_n;
static struct nami_spi_bus      g_spi_handles[NAMI_BUS_MAX_SPI_HANDLES];
static bool                     g_spi_warned_none;

int
nami_spi_register(const struct nami_spi_ops *ops)
{
	ops = NAMI_ABI_ADOPT("nami_spi_ops", ops, NAMI_SPI_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	if (ops->open_by_fdt_pa == NULL || ops->xfer == NULL) {
		return EINVAL;
	}

	BUS_LOCK();
	for (uint32_t i = 0; i < g_spi_provider_n; i++) {
		if (g_spi_providers[i].legacy_ops == ops &&
		    g_spi_providers[i].ops == NULL &&
		    g_spi_providers[i].fdt_phandle == 0u) {
			BUS_UNLOCK();
			return 0;
		}
	}
	if (g_spi_provider_n >= NAMI_BUS_MAX_PROVIDERS) {
		BUS_UNLOCK();
		return ENOSPC;
	}
	uint32_t idx = g_spi_provider_n++;
	g_spi_providers[idx].legacy_ops = ops;
	g_spi_providers[idx].ops = NULL;
	g_spi_providers[idx].ctx = NULL;
	g_spi_providers[idx].fdt_phandle = 0u;
	BUS_UNLOCK();
	NAMI_BUS_LOG("NAMI BUS: registered SPI provider '%s'\n", ops->name ? ops->name : "?");
	return 0;
}

int
nami_spi_register_provider(const struct nami_spi_provider_ops *ops, void *ctx,
    uint32_t fdt_phandle)
{
	ops = NAMI_ABI_ADOPT("nami_spi_provider_ops", ops, NAMI_SPI_PROVIDER_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	if (ops->open == NULL || ops->xfer == NULL) {
		return EINVAL;
	}

	BUS_LOCK();
	for (uint32_t i = 0; i < g_spi_provider_n; i++) {
		if (g_spi_providers[i].ops == ops &&
		    g_spi_providers[i].ctx == ctx &&
		    g_spi_providers[i].fdt_phandle == fdt_phandle) {
			BUS_UNLOCK();
			return 0;
		}
	}
	if (g_spi_provider_n >= NAMI_BUS_MAX_PROVIDERS) {
		BUS_UNLOCK();
		return ENOSPC;
	}
	uint32_t idx = g_spi_provider_n++;
	g_spi_providers[idx].legacy_ops = NULL;
	g_spi_providers[idx].ops = ops;
	g_spi_providers[idx].ctx = ctx;
	g_spi_providers[idx].fdt_phandle = fdt_phandle;
	BUS_UNLOCK();
	NAMI_BUS_LOG("NAMI BUS: registered SPI provider '%s' (phandle=%#x)\n",
	    ops->name ? ops->name : "?", (unsigned)fdt_phandle);
	return 0;
}

static nami_spi_bus_t *
spi_open_common(uint64_t ctrl_pa, bool match_phandle, uint32_t fdt_phandle,
    uint32_t cs, uint32_t hz, uint32_t mode_flags)
{
	struct nami_spi_provider provs[NAMI_BUS_MAX_PROVIDERS];
	uint32_t nprov = 0;

	BUS_LOCK();
	nprov = g_spi_provider_n;
	for (uint32_t i = 0; i < nprov; i++) {
		provs[i] = g_spi_providers[i];
	}
	if (nprov == 0 && !g_spi_warned_none) {
		g_spi_warned_none = true;
		NAMI_BUS_LOG("NAMI BUS: no SPI controller registered (open pa=%#llx phandle=%#x cs=%u)\n",
		    (unsigned long long)ctrl_pa, (unsigned)fdt_phandle, cs);
	}
	BUS_UNLOCK();

	for (uint32_t i = 0; i < nprov; i++) {
		if (match_phandle && provs[i].fdt_phandle != fdt_phandle) {
			continue;
		}
		void *priv = NULL;
		if (provs[i].ops != NULL) {
			priv = provs[i].ops->open(provs[i].ctx, ctrl_pa, cs, hz, mode_flags);
		} else if (provs[i].legacy_ops != NULL) {
			priv = provs[i].legacy_ops->open_by_fdt_pa(ctrl_pa, cs, hz, mode_flags);
		}
		if (priv == NULL) {
			continue;
		}
		BUS_LOCK();
		for (uint32_t j = 0; j < NAMI_BUS_MAX_SPI_HANDLES; j++) {
			if (g_spi_handles[j].refcnt == 0) {
				g_spi_handles[j].legacy_ops = provs[i].legacy_ops;
				g_spi_handles[j].ops = provs[i].ops;
				g_spi_handles[j].ctx = provs[i].ctx;
				g_spi_handles[j].priv = priv;
				g_spi_handles[j].ctrl_pa = ctrl_pa;
				g_spi_handles[j].fdt_phandle = match_phandle ? fdt_phandle : provs[i].fdt_phandle;
				g_spi_handles[j].cs = cs;
				g_spi_handles[j].refcnt = 1u;
				nami_spi_bus_t *h = &g_spi_handles[j];
				BUS_UNLOCK();
				return h;
			}
		}
		BUS_UNLOCK();
		if (provs[i].ops != NULL && provs[i].ops->close != NULL) {
			provs[i].ops->close(provs[i].ctx, priv);
		} else if (provs[i].legacy_ops != NULL && provs[i].legacy_ops->close != NULL) {
			provs[i].legacy_ops->close(priv);
		}
		return NULL;
	}
	return NULL;
}

nami_spi_bus_t *
nami_spi_open_by_fdt_pa(uint64_t ctrl_pa, uint32_t cs, uint32_t hz, uint32_t mode_flags)
{
	if (ctrl_pa == 0) {
		return NULL;
	}
	return spi_open_common(ctrl_pa, false, 0u, cs, hz, mode_flags);
}

nami_spi_bus_t *
nami_spi_open_by_phandle(uint32_t fdt_phandle, uint32_t cs, uint32_t hz, uint32_t mode_flags)
{
	return spi_open_common(0ULL, true, fdt_phandle, cs, hz, mode_flags);
}

void
nami_spi_close(nami_spi_bus_t *bus)
{
	if (bus == NULL) {
		return;
	}
	const struct nami_spi_ops *lops = NULL;
	const struct nami_spi_provider_ops *ops = NULL;
	void *ctx = NULL;
	void *priv = NULL;

	BUS_LOCK();
	if (bus->refcnt > 0) {
		bus->refcnt--;
		if (bus->refcnt == 0) {
			lops = bus->legacy_ops;
			ops = bus->ops;
			ctx = bus->ctx;
			priv = bus->priv;
			bus->legacy_ops = NULL;
			bus->ops = NULL;
			bus->ctx = NULL;
			bus->priv = NULL;
			bus->ctrl_pa = 0;
			bus->fdt_phandle = 0;
			bus->cs = 0;
		}
	}
	BUS_UNLOCK();

	if (ops != NULL && ops->close != NULL) {
		ops->close(ctx, priv);
	} else if (lops != NULL && lops->close != NULL) {
		lops->close(priv);
	}
}

int
nami_spi_xfer(nami_spi_bus_t *bus, const void *tx, void *rx, size_t len, uint32_t flags)
{
	if (bus == NULL || (bus->ops == NULL && bus->legacy_ops == NULL)) {
		return ENODEV;
	}
	if ((tx == NULL && rx == NULL) || len == 0) {
		return EINVAL;
	}
	if (bus->ops != NULL) {
		return bus->ops->xfer != NULL
		    ? bus->ops->xfer(bus->ctx, bus->priv, tx, rx, len, flags)
		    : ENODEV;
	}
	return bus->legacy_ops->xfer != NULL
	    ? bus->legacy_ops->xfer(bus->priv, tx, rx, len, flags)
	    : ENODEV;
}

bool
nami_spi_ready(nami_spi_bus_t *bus)
{
	if (bus == NULL || (bus->ops == NULL && bus->legacy_ops == NULL)) {
		return false;
	}
	if (bus->ops != NULL) {
		return bus->ops->ready != NULL ? bus->ops->ready(bus->ctx, bus->priv) : true;
	}
	return bus->legacy_ops->ready != NULL ? bus->legacy_ops->ready(bus->priv) : true;
}

size_t
nami_spi_max_xfer_bytes(nami_spi_bus_t *bus)
{
	if (bus == NULL || (bus->ops == NULL && bus->legacy_ops == NULL)) {
		return 0u;
	}
	if (bus->ops != NULL) {
		return bus->ops->max_xfer_bytes != NULL
		    ? bus->ops->max_xfer_bytes(bus->ctx, bus->priv)
		    : 0u;
	}
	return bus->legacy_ops->max_xfer_bytes != NULL
	    ? bus->legacy_ops->max_xfer_bytes(bus->priv)
	    : 0u;
}

/* ==========================================================================
 * GPIO broker (single- and multi-controller aware; lock-free fast paths)
 * ========================================================================== */

struct nami_gpio_ctrl {
	const struct nami_gpio_ops *ops;
	void                       *ctx;
	uint64_t                    ctrl_pa;
	uint32_t                    fdt_phandle;
};

static struct nami_gpio_ctrl g_gpio_ctrls[NAMI_BUS_MAX_GPIO_CTRLS];
static uint32_t              g_gpio_ctrl_n;
static nami_gpio_ctrl_t     *g_gpio_default_ctrl;
static bool                  g_gpio_warned_none;

static void
gpio_warn_none_once(void)
{
	if (!__atomic_exchange_n(&g_gpio_warned_none, true, __ATOMIC_ACQ_REL)) {
		NAMI_BUS_LOG("NAMI BUS: no GPIO controller registered\n");
	}
}

static int
gpio_register_adopted(const struct nami_gpio_ops *ops, void *ctx,
    uint64_t ctrl_pa, uint32_t fdt_phandle)
{
	if (ops->ready == NULL || ops->config == NULL || ops->read == NULL || ops->write == NULL) {
		return EINVAL;
	}

	BUS_LOCK();
	uint32_t n = g_gpio_ctrl_n;
	for (uint32_t i = 0; i < n; i++) {
		if (g_gpio_ctrls[i].ops == ops &&
		    g_gpio_ctrls[i].ctx == ctx &&
		    g_gpio_ctrls[i].ctrl_pa == ctrl_pa &&
		    g_gpio_ctrls[i].fdt_phandle == fdt_phandle) {
			BUS_UNLOCK();
			return 0;
		}
	}
	if (n >= NAMI_BUS_MAX_GPIO_CTRLS) {
		BUS_UNLOCK();
		return ENOSPC;
	}
	g_gpio_ctrls[n].ops = ops;
	g_gpio_ctrls[n].ctx = ctx;
	g_gpio_ctrls[n].ctrl_pa = ctrl_pa;
	g_gpio_ctrls[n].fdt_phandle = fdt_phandle;
	__atomic_store_n(&g_gpio_ctrl_n, n + 1u, __ATOMIC_RELEASE);

	if ((ctrl_pa == 0 && fdt_phandle == 0) ||
	    __atomic_load_n(&g_gpio_default_ctrl, __ATOMIC_ACQUIRE) == NULL) {
		__atomic_store_n(&g_gpio_default_ctrl, &g_gpio_ctrls[n], __ATOMIC_RELEASE);
	}
	BUS_UNLOCK();
	NAMI_BUS_LOG("NAMI BUS: registered GPIO controller '%s' (pa=%#llx phandle=%#x)\n",
	    ops->name ? ops->name : "?", (unsigned long long)ctrl_pa, fdt_phandle);
	return 0;
}

int
nami_gpio_register_controller(const struct nami_gpio_ops *ops, void *ctx,
    uint64_t ctrl_pa, uint32_t fdt_phandle)
{
	ops = NAMI_ABI_ADOPT("nami_gpio_ops", ops, NAMI_GPIO_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	return gpio_register_adopted(ops, ctx, ctrl_pa, fdt_phandle);
}

int
nami_gpio_register_provider(const struct nami_gpio_ops *ops, void *ctx, uint32_t fdt_phandle)
{
	ops = NAMI_ABI_ADOPT("nami_gpio_ops", ops, NAMI_GPIO_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	return gpio_register_adopted(ops, ctx, 0ULL, fdt_phandle);
}

int
nami_gpio_register(const struct nami_gpio_ops *ops)
{
	ops = NAMI_ABI_ADOPT("nami_gpio_ops", ops, NAMI_GPIO_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	return gpio_register_adopted(ops, NULL, 0ULL, 0u);
}

nami_gpio_ctrl_t *
nami_gpio_default(void)
{
	return __atomic_load_n(&g_gpio_default_ctrl, __ATOMIC_ACQUIRE);
}

nami_gpio_ctrl_t *
nami_gpio_find_by_pa(uint64_t ctrl_pa)
{
	if (ctrl_pa == 0) {
		return nami_gpio_default();
	}
	uint32_t n = __atomic_load_n(&g_gpio_ctrl_n, __ATOMIC_ACQUIRE);
	for (uint32_t i = 0; i < n; i++) {
		if (g_gpio_ctrls[i].ctrl_pa == ctrl_pa) {
			return &g_gpio_ctrls[i];
		}
	}
	return NULL;
}

nami_gpio_ctrl_t *
nami_gpio_find_by_phandle(uint32_t fdt_phandle)
{
	if (fdt_phandle == 0) {
		return nami_gpio_default();
	}
	uint32_t n = __atomic_load_n(&g_gpio_ctrl_n, __ATOMIC_ACQUIRE);
	for (uint32_t i = 0; i < n; i++) {
		if (g_gpio_ctrls[i].fdt_phandle == fdt_phandle) {
			return &g_gpio_ctrls[i];
		}
	}
	return NULL;
}

bool
nami_gpio_ctrl_ready(nami_gpio_ctrl_t *ctrl)
{
	if (ctrl == NULL || ctrl->ops == NULL || ctrl->ops->ready == NULL) {
		return false;
	}
	return ctrl->ops->ready(ctrl->ctx);
}

bool
nami_gpio_ctrl_pin_ready(nami_gpio_ctrl_t *ctrl, uint32_t pin)
{
	if (ctrl == NULL || ctrl->ops == NULL) {
		gpio_warn_none_once();
		return false;
	}
	if (ctrl->ops->pin_ready != NULL) {
		return ctrl->ops->pin_ready(ctrl->ctx, pin);
	}
	return ctrl->ops->ready(ctrl->ctx);
}

int
nami_gpio_ctrl_config(nami_gpio_ctrl_t *ctrl, uint32_t pin, uint32_t dir_flags,
    uint32_t pull, uint32_t drive_ma, uint32_t func)
{
	if (ctrl == NULL || ctrl->ops == NULL || ctrl->ops->config == NULL) {
		gpio_warn_none_once();
		return ENODEV;
	}
	return ctrl->ops->config(ctrl->ctx, pin, dir_flags, pull, drive_ma, func);
}

int
nami_gpio_ctrl_read(nami_gpio_ctrl_t *ctrl, uint32_t pin)
{
	if (ctrl == NULL || ctrl->ops == NULL || ctrl->ops->read == NULL) {
		gpio_warn_none_once();
		return -ENODEV;
	}
	return ctrl->ops->read(ctrl->ctx, pin);
}

int
nami_gpio_ctrl_write(nami_gpio_ctrl_t *ctrl, uint32_t pin, int val)
{
	if (ctrl == NULL || ctrl->ops == NULL || ctrl->ops->write == NULL) {
		gpio_warn_none_once();
		return ENODEV;
	}
	return ctrl->ops->write(ctrl->ctx, pin, val);
}

int
nami_gpio_ctrl_irq_attach(nami_gpio_ctrl_t *ctrl, uint32_t pin, uint32_t trigger_flags,
    nami_gpio_irq_fn_t fn, void *arg)
{
	if (ctrl == NULL || ctrl->ops == NULL) {
		gpio_warn_none_once();
		return ENODEV;
	}
	if (ctrl->ops->irq_attach == NULL) {
		return ENOTSUP;
	}
	if (fn == NULL) {
		return EINVAL;
	}
	return ctrl->ops->irq_attach(ctrl->ctx, pin, trigger_flags, fn, arg);
}

int
nami_gpio_ctrl_irq_detach(nami_gpio_ctrl_t *ctrl, uint32_t pin)
{
	if (ctrl == NULL || ctrl->ops == NULL) {
		return ENODEV;
	}
	if (ctrl->ops->irq_detach == NULL) {
		return ENOTSUP;
	}
	return ctrl->ops->irq_detach(ctrl->ctx, pin);
}

int
nami_gpio_ctrl_irq_set_mask(nami_gpio_ctrl_t *ctrl, uint32_t pin, bool masked)
{
	if (ctrl == NULL || ctrl->ops == NULL) {
		return ENODEV;
	}
	if (ctrl->ops->irq_set_mask == NULL) {
		return ENOTSUP;
	}
	return ctrl->ops->irq_set_mask(ctrl->ctx, pin, masked);
}

int
nami_gpio_ctrl_get_info(nami_gpio_ctrl_t *ctrl, uint32_t pin, struct nami_gpio_info *out)
{
	if (out == NULL) {
		return EINVAL;
	}
	memset(out, 0, sizeof(*out));
	if (ctrl == NULL || ctrl->ops == NULL) {
		return ENODEV;
	}
	if (ctrl->ops->get_info != NULL) {
		return ctrl->ops->get_info(ctrl->ctx, pin, out);
	}
	int v = ctrl->ops->read(ctrl->ctx, pin);
	if (v < 0) {
		return -v;
	}
	out->in_val = (uint8_t)(v != 0);
	return 0;
}

bool
nami_gpio_ready(void)
{
	return nami_gpio_ctrl_ready(nami_gpio_default());
}

bool
nami_gpio_pin_ready(uint32_t pin)
{
	return nami_gpio_ctrl_pin_ready(nami_gpio_default(), pin);
}

int
nami_gpio_config(uint32_t pin, uint32_t dir_flags, uint32_t pull,
    uint32_t drive_ma, uint32_t func)
{
	return nami_gpio_ctrl_config(nami_gpio_default(), pin, dir_flags, pull, drive_ma, func);
}

int
nami_gpio_read(uint32_t pin)
{
	return nami_gpio_ctrl_read(nami_gpio_default(), pin);
}

int
nami_gpio_write(uint32_t pin, int val)
{
	return nami_gpio_ctrl_write(nami_gpio_default(), pin, val);
}

int
nami_gpio_irq_attach(uint32_t pin, uint32_t trigger_flags, nami_gpio_irq_fn_t fn, void *arg)
{
	return nami_gpio_ctrl_irq_attach(nami_gpio_default(), pin, trigger_flags, fn, arg);
}

int
nami_gpio_irq_detach(uint32_t pin)
{
	return nami_gpio_ctrl_irq_detach(nami_gpio_default(), pin);
}

int
nami_gpio_irq_set_mask(uint32_t pin, bool masked)
{
	return nami_gpio_ctrl_irq_set_mask(nami_gpio_default(), pin, masked);
}

int
nami_gpio_get_info(uint32_t pin, struct nami_gpio_info *out)
{
	return nami_gpio_ctrl_get_info(nami_gpio_default(), pin, out);
}

/* ==========================================================================
 * UART broker (nami_uart_ops + nami_uart_provider_ops) — SYS-70, SYS-74
 * ========================================================================== */

struct nami_uart_provider {
	const struct nami_uart_ops          *legacy_ops;
	const struct nami_uart_provider_ops *ops;
	void                                *ctx;
	uint32_t                             fdt_phandle;
};

struct nami_uart_port {
	const struct nami_uart_ops          *legacy_ops;
	const struct nami_uart_provider_ops *ops;
	void                                *ctx;
	void                                *priv;
	uint64_t                             ctrl_pa;
	uint32_t                             fdt_phandle;
	uint32_t                             used;
};

static struct nami_uart_provider g_uart_providers[NAMI_BUS_MAX_PROVIDERS];
static uint32_t                  g_uart_provider_n;
static struct nami_uart_port     g_uart_handles[NAMI_BUS_MAX_UART_HANDLES];
static bool                      g_uart_warned_none;

int
nami_uart_register(const struct nami_uart_ops *ops)
{
	ops = NAMI_ABI_ADOPT("nami_uart_ops", ops, NAMI_UART_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	if (ops->open_by_fdt_pa == NULL || ops->read == NULL || ops->write == NULL) {
		return EINVAL;
	}

	BUS_LOCK();
	for (uint32_t i = 0; i < g_uart_provider_n; i++) {
		if (g_uart_providers[i].legacy_ops == ops &&
		    g_uart_providers[i].ops == NULL &&
		    g_uart_providers[i].fdt_phandle == 0u) {
			BUS_UNLOCK();
			return 0;
		}
	}
	if (g_uart_provider_n >= NAMI_BUS_MAX_PROVIDERS) {
		BUS_UNLOCK();
		return ENOSPC;
	}
	uint32_t idx = g_uart_provider_n++;
	g_uart_providers[idx].legacy_ops = ops;
	g_uart_providers[idx].ops = NULL;
	g_uart_providers[idx].ctx = NULL;
	g_uart_providers[idx].fdt_phandle = 0u;
	BUS_UNLOCK();
	NAMI_BUS_LOG("NAMI BUS: registered UART provider '%s'\n", ops->name ? ops->name : "?");
	return 0;
}

int
nami_uart_register_provider(const struct nami_uart_provider_ops *ops, void *ctx,
    uint32_t fdt_phandle)
{
	ops = NAMI_ABI_ADOPT("nami_uart_provider_ops", ops, NAMI_UART_PROVIDER_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	if (ops->open == NULL || ops->read == NULL || ops->write == NULL) {
		return EINVAL;
	}

	BUS_LOCK();
	for (uint32_t i = 0; i < g_uart_provider_n; i++) {
		if (g_uart_providers[i].ops == ops &&
		    g_uart_providers[i].ctx == ctx &&
		    g_uart_providers[i].fdt_phandle == fdt_phandle) {
			BUS_UNLOCK();
			return 0;
		}
	}
	if (g_uart_provider_n >= NAMI_BUS_MAX_PROVIDERS) {
		BUS_UNLOCK();
		return ENOSPC;
	}
	uint32_t idx = g_uart_provider_n++;
	g_uart_providers[idx].legacy_ops = NULL;
	g_uart_providers[idx].ops = ops;
	g_uart_providers[idx].ctx = ctx;
	g_uart_providers[idx].fdt_phandle = fdt_phandle;
	BUS_UNLOCK();
	NAMI_BUS_LOG("NAMI BUS: registered UART provider '%s' (phandle=%#x)\n",
	    ops->name ? ops->name : "?", (unsigned)fdt_phandle);
	return 0;
}

static nami_uart_port_t *
uart_open_common(uint64_t ctrl_pa, bool match_phandle, uint32_t fdt_phandle,
    uint32_t baud, uint32_t flags)
{
	struct nami_uart_provider provs[NAMI_BUS_MAX_PROVIDERS];
	uint32_t nprov = 0;

	BUS_LOCK();
	nprov = g_uart_provider_n;
	for (uint32_t i = 0; i < nprov; i++) {
		provs[i] = g_uart_providers[i];
	}
	if (nprov == 0 && !g_uart_warned_none) {
		g_uart_warned_none = true;
		NAMI_BUS_LOG("NAMI BUS: no UART controller registered (open pa=%#llx phandle=%#x)\n",
		    (unsigned long long)ctrl_pa, (unsigned)fdt_phandle);
	}
	BUS_UNLOCK();

	for (uint32_t i = 0; i < nprov; i++) {
		if (match_phandle && provs[i].fdt_phandle != fdt_phandle) {
			continue;
		}
		void *priv = NULL;
		if (provs[i].ops != NULL) {
			priv = provs[i].ops->open(provs[i].ctx, ctrl_pa, baud, flags);
		} else if (provs[i].legacy_ops != NULL) {
			priv = provs[i].legacy_ops->open_by_fdt_pa(ctrl_pa, baud, flags);
		}
		if (priv == NULL) {
			continue;
		}
		BUS_LOCK();
		for (uint32_t j = 0; j < NAMI_BUS_MAX_UART_HANDLES; j++) {
			if (g_uart_handles[j].used == 0u) {
				g_uart_handles[j].legacy_ops = provs[i].legacy_ops;
				g_uart_handles[j].ops = provs[i].ops;
				g_uart_handles[j].ctx = provs[i].ctx;
				g_uart_handles[j].priv = priv;
				g_uart_handles[j].ctrl_pa = ctrl_pa;
				g_uart_handles[j].fdt_phandle = match_phandle ? fdt_phandle : provs[i].fdt_phandle;
				g_uart_handles[j].used = 1u;
				nami_uart_port_t *h = &g_uart_handles[j];
				BUS_UNLOCK();
				return h;
			}
		}
		BUS_UNLOCK();
		if (provs[i].ops != NULL && provs[i].ops->close != NULL) {
			provs[i].ops->close(provs[i].ctx, priv);
		} else if (provs[i].legacy_ops != NULL && provs[i].legacy_ops->close != NULL) {
			provs[i].legacy_ops->close(priv);
		}
		return NULL;
	}
	return NULL;
}

nami_uart_port_t *
nami_uart_open_by_fdt_pa(uint64_t ctrl_pa, uint32_t baud, uint32_t flags)
{
	if (ctrl_pa == 0) {
		return NULL;
	}
	return uart_open_common(ctrl_pa, false, 0u, baud, flags);
}

nami_uart_port_t *
nami_uart_open_by_phandle(uint32_t fdt_phandle, uint32_t baud, uint32_t flags)
{
	return uart_open_common(0ULL, true, fdt_phandle, baud, flags);
}

void
nami_uart_shutdown(nami_uart_port_t *port)
{
	if (port == NULL || (port->ops == NULL && port->legacy_ops == NULL)) {
		return;
	}
	if (port->ops != NULL) {
		if (port->ops->shutdown != NULL) {
			port->ops->shutdown(port->ctx, port->priv);
		}
		return;
	}
	if (port->legacy_ops->shutdown != NULL) {
		port->legacy_ops->shutdown(port->priv);
	}
}

void
nami_uart_close(nami_uart_port_t *port)
{
	if (port == NULL) {
		return;
	}
	const struct nami_uart_ops *lops = NULL;
	const struct nami_uart_provider_ops *ops = NULL;
	void *ctx = NULL;
	void *priv = NULL;

	BUS_LOCK();
	if (port->used != 0u) {
		lops = port->legacy_ops;
		ops = port->ops;
		ctx = port->ctx;
		priv = port->priv;
		port->legacy_ops = NULL;
		port->ops = NULL;
		port->ctx = NULL;
		port->priv = NULL;
		port->ctrl_pa = 0;
		port->fdt_phandle = 0;
		port->used = 0u;
	}
	BUS_UNLOCK();

	if (ops != NULL) {
		if (ops->close != NULL) {
			ops->close(ctx, priv);
		} else if (ops->shutdown != NULL) {
			ops->shutdown(ctx, priv);
		}
	} else if (lops != NULL) {
		if (lops->close != NULL) {
			lops->close(priv);
		} else if (lops->shutdown != NULL) {
			lops->shutdown(priv);
		}
	}
}

int
nami_uart_read(nami_uart_port_t *port, uint8_t *buf, size_t cap,
    size_t *out_n, uint32_t timeout_ms, uint32_t flags)
{
	if (port == NULL || (port->ops == NULL && port->legacy_ops == NULL)) {
		return ENODEV;
	}
	if (buf == NULL || cap == 0 || out_n == NULL) {
		return EINVAL;
	}
	if (port->ops != NULL) {
		return port->ops->read != NULL
		    ? port->ops->read(port->ctx, port->priv, buf, cap, out_n, timeout_ms, flags)
		    : ENODEV;
	}
	return port->legacy_ops->read != NULL
	    ? port->legacy_ops->read(port->priv, buf, cap, out_n, timeout_ms, flags)
	    : ENODEV;
}

int
nami_uart_write(nami_uart_port_t *port, const uint8_t *buf, size_t len)
{
	if (port == NULL || (port->ops == NULL && port->legacy_ops == NULL)) {
		return ENODEV;
	}
	if (buf == NULL || len == 0) {
		return EINVAL;
	}
	if (port->ops != NULL) {
		return port->ops->write != NULL
		    ? port->ops->write(port->ctx, port->priv, buf, len)
		    : ENODEV;
	}
	return port->legacy_ops->write != NULL
	    ? port->legacy_ops->write(port->priv, buf, len)
	    : ENODEV;
}

int
nami_uart_set_baud(nami_uart_port_t *port, uint32_t baud)
{
	if (port == NULL || (port->ops == NULL && port->legacy_ops == NULL)) {
		return ENODEV;
	}
	if (baud == 0) {
		return EINVAL;
	}
	if (port->ops != NULL) {
		if (port->ops->set_baud == NULL) {
			return ENOTSUP;
		}
		return port->ops->set_baud(port->ctx, port->priv, baud);
	}
	if (port->legacy_ops->set_baud == NULL) {
		return ENOTSUP;
	}
	return port->legacy_ops->set_baud(port->priv, baud);
}

uint32_t
nami_uart_get_baud(nami_uart_port_t *port)
{
	if (port == NULL || (port->ops == NULL && port->legacy_ops == NULL)) {
		return 0u;
	}
	if (port->ops != NULL) {
		return port->ops->get_baud != NULL ? port->ops->get_baud(port->ctx, port->priv) : 0u;
	}
	return port->legacy_ops->get_baud != NULL ? port->legacy_ops->get_baud(port->priv) : 0u;
}

int
nami_uart_set_flow(nami_uart_port_t *port, uint32_t flow_flags)
{
	if (port == NULL || (port->ops == NULL && port->legacy_ops == NULL)) {
		return ENODEV;
	}
	if (port->ops != NULL) {
		if (port->ops->set_flow == NULL) {
			return ENOTSUP;
		}
		return port->ops->set_flow(port->ctx, port->priv, flow_flags);
	}
	if (port->legacy_ops->set_flow == NULL) {
		return ENOTSUP;
	}
	return port->legacy_ops->set_flow(port->priv, flow_flags);
}

int
nami_uart_drain(nami_uart_port_t *port, uint32_t timeout_ms)
{
	if (port == NULL || (port->ops == NULL && port->legacy_ops == NULL)) {
		return ENODEV;
	}
	if (port->ops != NULL) {
		if (port->ops->drain == NULL) {
			return ENOTSUP;
		}
		return port->ops->drain(port->ctx, port->priv, timeout_ms);
	}
	if (port->legacy_ops->drain == NULL) {
		return ENOTSUP;
	}
	return port->legacy_ops->drain(port->priv, timeout_ms);
}

int
nami_uart_flush(nami_uart_port_t *port, uint32_t flush_flags)
{
	if (port == NULL || (port->ops == NULL && port->legacy_ops == NULL)) {
		return ENODEV;
	}
	if (port->ops != NULL) {
		if (port->ops->flush == NULL) {
			return ENOTSUP;
		}
		return port->ops->flush(port->ctx, port->priv, flush_flags);
	}
	if (port->legacy_ops->flush == NULL) {
		return ENOTSUP;
	}
	return port->legacy_ops->flush(port->priv, flush_flags);
}

int
nami_uart_set_param(nami_uart_port_t *port, uint32_t key, uint32_t val)
{
	if (port == NULL || (port->ops == NULL && port->legacy_ops == NULL)) {
		return ENODEV;
	}
	if (port->ops != NULL) {
		if (port->ops->set_param == NULL) {
			return ENOTSUP;
		}
		return port->ops->set_param(port->ctx, port->priv, key, val);
	}
	if (port->legacy_ops->set_param == NULL) {
		return ENOTSUP;
	}
	return port->legacy_ops->set_param(port->priv, key, val);
}

int
nami_uart_get_param(nami_uart_port_t *port, uint32_t key, uint32_t *val_out)
{
	if (port == NULL || (port->ops == NULL && port->legacy_ops == NULL)) {
		return ENODEV;
	}
	if (val_out == NULL) {
		return EINVAL;
	}
	if (port->ops != NULL) {
		if (port->ops->get_param == NULL) {
			return ENOTSUP;
		}
		return port->ops->get_param(port->ctx, port->priv, key, val_out);
	}
	if (port->legacy_ops->get_param == NULL) {
		return ENOTSUP;
	}
	return port->legacy_ops->get_param(port->priv, key, val_out);
}

bool
nami_uart_ready(nami_uart_port_t *port)
{
	if (port == NULL || (port->ops == NULL && port->legacy_ops == NULL)) {
		return false;
	}
	if (port->ops != NULL) {
		return port->ops->ready != NULL ? port->ops->ready(port->ctx, port->priv) : true;
	}
	return port->legacy_ops->ready != NULL ? port->legacy_ops->ready(port->priv) : true;
}

/* ==========================================================================
 * Named voltage-regulator broker (nami_vreg_ops + nami_vreg_provider_ops)
 * ========================================================================== */

struct nami_vreg_provider {
	const struct nami_vreg_ops          *legacy_ops;
	const struct nami_vreg_provider_ops *ops;
	void                                *ctx;
	uint32_t                             fdt_phandle;
};

static struct nami_vreg_provider g_vreg_providers[NAMI_BUS_MAX_PROVIDERS];
static uint32_t                  g_vreg_provider_n;
static struct nami_vreg_provider *g_vreg_default_prov;
static int                       g_vreg_legacy_slot = -1;
static bool                      g_vreg_warned_none;

int
nami_vreg_register(const struct nami_vreg_ops *ops)
{
	ops = NAMI_ABI_ADOPT("nami_vreg_ops", ops, NAMI_VREG_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	if (ops->enable == NULL) {
		return EINVAL;
	}

	BUS_LOCK();
	int slot = g_vreg_legacy_slot;
	if (slot < 0) {
		if (g_vreg_provider_n >= NAMI_BUS_MAX_PROVIDERS) {
			BUS_UNLOCK();
			return ENOSPC;
		}
		slot = (int)g_vreg_provider_n;
		g_vreg_providers[slot].ops = NULL;
		g_vreg_providers[slot].ctx = NULL;
		g_vreg_providers[slot].fdt_phandle = 0u;
		__atomic_store_n(&g_vreg_providers[slot].legacy_ops, ops, __ATOMIC_RELEASE);
		g_vreg_legacy_slot = slot;
		__atomic_store_n(&g_vreg_provider_n, (uint32_t)slot + 1u, __ATOMIC_RELEASE);
	} else {
		__atomic_store_n(&g_vreg_providers[slot].legacy_ops, ops, __ATOMIC_RELEASE);
	}
	__atomic_store_n(&g_vreg_default_prov, &g_vreg_providers[slot], __ATOMIC_RELEASE);
	BUS_UNLOCK();
	NAMI_BUS_LOG("NAMI BUS: registered vreg provider '%s'\n", ops->name ? ops->name : "?");
	return 0;
}

int
nami_vreg_register_provider(const struct nami_vreg_provider_ops *ops, void *ctx,
    uint32_t fdt_phandle)
{
	ops = NAMI_ABI_ADOPT("nami_vreg_provider_ops", ops, NAMI_VREG_PROVIDER_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	if (ops->enable == NULL) {
		return EINVAL;
	}

	BUS_LOCK();
	uint32_t n = g_vreg_provider_n;
	for (uint32_t i = 0; i < n; i++) {
		if (g_vreg_providers[i].ops == ops &&
		    g_vreg_providers[i].ctx == ctx &&
		    g_vreg_providers[i].fdt_phandle == fdt_phandle) {
			BUS_UNLOCK();
			return 0;
		}
	}
	if (n >= NAMI_BUS_MAX_PROVIDERS) {
		BUS_UNLOCK();
		return ENOSPC;
	}
	g_vreg_providers[n].legacy_ops = NULL;
	g_vreg_providers[n].ops = ops;
	g_vreg_providers[n].ctx = ctx;
	g_vreg_providers[n].fdt_phandle = fdt_phandle;
	__atomic_store_n(&g_vreg_provider_n, n + 1u, __ATOMIC_RELEASE);

	if (fdt_phandle == 0u ||
	    __atomic_load_n(&g_vreg_default_prov, __ATOMIC_ACQUIRE) == NULL) {
		__atomic_store_n(&g_vreg_default_prov, &g_vreg_providers[n], __ATOMIC_RELEASE);
	}
	BUS_UNLOCK();
	NAMI_BUS_LOG("NAMI BUS: registered vreg provider '%s' (phandle=%#x)\n",
	    ops->name ? ops->name : "?", (unsigned)fdt_phandle);
	return 0;
}

static struct nami_vreg_provider *
vreg_find_provider(uint32_t fdt_phandle)
{
	if (fdt_phandle == 0u) {
		return __atomic_load_n(&g_vreg_default_prov, __ATOMIC_ACQUIRE);
	}
	uint32_t n = __atomic_load_n(&g_vreg_provider_n, __ATOMIC_ACQUIRE);
	for (uint32_t i = 0; i < n; i++) {
		if (g_vreg_providers[i].fdt_phandle == fdt_phandle) {
			return &g_vreg_providers[i];
		}
	}
	return NULL;
}

int
nami_vreg_enable_by_phandle(uint32_t fdt_phandle, const char *resource_name, uint32_t mv)
{
	if (resource_name == NULL || resource_name[0] == '\0') {
		return EINVAL;
	}
	struct nami_vreg_provider *prov = vreg_find_provider(fdt_phandle);
	if (prov == NULL) {
		if (fdt_phandle == 0u &&
		    !__atomic_exchange_n(&g_vreg_warned_none, true, __ATOMIC_ACQ_REL)) {
			NAMI_BUS_LOG("NAMI BUS: no vreg provider registered (enable '%s' %umV)\n",
			    resource_name, mv);
		}
		return ENODEV;
	}
	if (prov->ops != NULL) {
		return prov->ops->enable != NULL ? prov->ops->enable(prov->ctx, resource_name, mv) : ENODEV;
	}
	const struct nami_vreg_ops *lops = __atomic_load_n(&prov->legacy_ops, __ATOMIC_ACQUIRE);
	return (lops != NULL && lops->enable != NULL) ? lops->enable(resource_name, mv) : ENODEV;
}

int
nami_vreg_disable_by_phandle(uint32_t fdt_phandle, const char *resource_name)
{
	if (resource_name == NULL || resource_name[0] == '\0') {
		return EINVAL;
	}
	struct nami_vreg_provider *prov = vreg_find_provider(fdt_phandle);
	if (prov == NULL) {
		return ENODEV;
	}
	if (prov->ops != NULL) {
		if (prov->ops->disable == NULL) {
			return ENOTSUP;
		}
		return prov->ops->disable(prov->ctx, resource_name);
	}
	const struct nami_vreg_ops *lops = __atomic_load_n(&prov->legacy_ops, __ATOMIC_ACQUIRE);
	if (lops == NULL) {
		return ENODEV;
	}
	if (lops->disable == NULL) {
		return ENOTSUP;
	}
	return lops->disable(resource_name);
}

int
nami_vreg_enable(const char *resource_name, uint32_t mv)
{
	return nami_vreg_enable_by_phandle(0u, resource_name, mv);
}

int
nami_vreg_disable(const char *resource_name)
{
	return nami_vreg_disable_by_phandle(0u, resource_name);
}

#ifndef KERNEL
void
nami_bus_reset_for_test(void)
{
	memset(g_i2c_providers, 0, sizeof(g_i2c_providers));
	g_i2c_provider_n = 0;
	memset(g_i2c_handles, 0, sizeof(g_i2c_handles));
	memset(g_i2c_filters, 0, sizeof(g_i2c_filters));
	g_i2c_warned_none = false;

	memset(g_spi_providers, 0, sizeof(g_spi_providers));
	g_spi_provider_n = 0;
	memset(g_spi_handles, 0, sizeof(g_spi_handles));
	g_spi_warned_none = false;

	memset(g_gpio_ctrls, 0, sizeof(g_gpio_ctrls));
	g_gpio_ctrl_n = 0;
	g_gpio_default_ctrl = NULL;
	g_gpio_warned_none = false;

	memset(g_vreg_providers, 0, sizeof(g_vreg_providers));
	g_vreg_provider_n = 0;
	g_vreg_default_prov = NULL;
	g_vreg_legacy_slot = -1;
	g_vreg_warned_none = false;

	memset(g_uart_providers, 0, sizeof(g_uart_providers));
	g_uart_provider_n = 0;
	memset(g_uart_handles, 0, sizeof(g_uart_handles));
	g_uart_warned_none = false;
}
#endif

#endif /* !KERNEL || ARM64_BOARD_CONFIG_NAMI */
