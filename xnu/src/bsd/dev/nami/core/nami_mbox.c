/*
 * nami_mbox.c — Vendor-neutral hardware mailbox / doorbell broker in core/ (SYS-70).
 *
 * Dual-compiles in XNU (KERNEL) and standalone host unit tests (!KERNEL).
 */
#if !defined(KERNEL) || defined(ARM64_BOARD_CONFIG_NAMI)

#ifdef KERNEL
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#define NAMI_MBOX_LOG(...) printf(__VA_ARGS__)
#else
#include <errno.h>
#include <stdio.h>
#include <string.h>
#ifdef NAMI_MBOX_HOST_LOG
#define NAMI_MBOX_LOG(...) fprintf(stderr, __VA_ARGS__)
#else
#define NAMI_MBOX_LOG(...) ((void)0)
#endif
#endif

#include "nami_mbox.h"

#define NAMI_MBOX_MAX_CTRLS 32u
#define NAMI_MBOX_MAX_CHANS 32u

#ifdef KERNEL
static LCK_GRP_DECLARE(nami_mbox_lck_grp, "nami_mbox");
static LCK_MTX_DECLARE(nami_mbox_mtx, &nami_mbox_lck_grp);
#define MBOX_LOCK()   lck_mtx_lock(&nami_mbox_mtx)
#define MBOX_UNLOCK() lck_mtx_unlock(&nami_mbox_mtx)
#else
#define MBOX_LOCK()   ((void)0)
#define MBOX_UNLOCK() ((void)0)
#endif

struct nami_mbox_ctrl {
	const struct nami_mbox_ops *ops;
	void                       *ctx;
	uint64_t                    ctrl_pa;
	uint32_t                    fdt_phandle;
};

struct nami_mbox_chan {
	const struct nami_mbox_ops *ops;
	void                       *ctrl_ctx;
	void                       *priv;
	uint32_t                    used;
};

static struct nami_mbox_ctrl g_mbox_ctrls[NAMI_MBOX_MAX_CTRLS];
static uint32_t              g_mbox_ctrl_n;
static struct nami_mbox_chan g_mbox_chans[NAMI_MBOX_MAX_CHANS];
static bool                  g_mbox_warned_none;

static int
mbox_register_adopted(const struct nami_mbox_ops *ops, void *ctx,
    uint64_t ctrl_pa, uint32_t fdt_phandle)
{
	if (ops->open == NULL || (ops->send == NULL && ops->xfer == NULL)) {
		return EINVAL;
	}

	MBOX_LOCK();
	for (uint32_t i = 0; i < g_mbox_ctrl_n; i++) {
		if (g_mbox_ctrls[i].ops == ops &&
		    g_mbox_ctrls[i].ctx == ctx &&
		    g_mbox_ctrls[i].ctrl_pa == ctrl_pa &&
		    g_mbox_ctrls[i].fdt_phandle == fdt_phandle) {
			MBOX_UNLOCK();
			return 0;
		}
	}
	if (g_mbox_ctrl_n >= NAMI_MBOX_MAX_CTRLS) {
		MBOX_UNLOCK();
		return ENOSPC;
	}
	uint32_t idx = g_mbox_ctrl_n;
	g_mbox_ctrls[idx].ops = ops;
	g_mbox_ctrls[idx].ctx = ctx;
	g_mbox_ctrls[idx].ctrl_pa = ctrl_pa;
	g_mbox_ctrls[idx].fdt_phandle = fdt_phandle;
	__atomic_store_n(&g_mbox_ctrl_n, idx + 1u, __ATOMIC_RELEASE);
	MBOX_UNLOCK();

	NAMI_MBOX_LOG("NAMI MBOX: registered controller '%s' (pa=%#llx phandle=%#x)\n",
	    ops->name ? ops->name : "?", (unsigned long long)ctrl_pa, (unsigned)fdt_phandle);
	return 0;
}

int
nami_mbox_register_controller(const struct nami_mbox_ops *ops, void *ctx,
    uint64_t ctrl_pa, uint32_t fdt_phandle)
{
	ops = NAMI_ABI_ADOPT("nami_mbox_ops", ops, NAMI_MBOX_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	return mbox_register_adopted(ops, ctx, ctrl_pa, fdt_phandle);
}

int
nami_mbox_register_provider(const struct nami_mbox_ops *ops, void *ctx, uint32_t fdt_phandle)
{
	ops = NAMI_ABI_ADOPT("nami_mbox_ops", ops, NAMI_MBOX_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	return mbox_register_adopted(ops, ctx, 0ULL, fdt_phandle);
}

int
nami_mbox_register(const struct nami_mbox_ops *ops)
{
	ops = NAMI_ABI_ADOPT("nami_mbox_ops", ops, NAMI_MBOX_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	return mbox_register_adopted(ops, NULL, 0ULL, 0u);
}

static nami_mbox_chan_t *
mbox_alloc_chan(const struct nami_mbox_ops *ops, void *ctrl_ctx, void *priv)
{
	MBOX_LOCK();
	for (uint32_t i = 0; i < NAMI_MBOX_MAX_CHANS; i++) {
		if (g_mbox_chans[i].used == 0u) {
			g_mbox_chans[i].ops = ops;
			g_mbox_chans[i].ctrl_ctx = ctrl_ctx;
			g_mbox_chans[i].priv = priv;
			g_mbox_chans[i].used = 1u;
			nami_mbox_chan_t *h = &g_mbox_chans[i];
			MBOX_UNLOCK();
			return h;
		}
	}
	MBOX_UNLOCK();
	if (ops->close != NULL) {
		ops->close(ctrl_ctx, priv);
	}
	return NULL;
}

static nami_mbox_chan_t *
mbox_open_common(uint64_t ctrl_pa, bool match_phandle, uint32_t phandle, uint32_t client_id, uint32_t signal_id,
    const char *chan_name, nami_mbox_rx_fn_t rx_cb, void *rx_arg)
{
	struct nami_mbox_ctrl snap[NAMI_MBOX_MAX_CTRLS];
	uint32_t n = 0;

	MBOX_LOCK();
	n = g_mbox_ctrl_n;
	for (uint32_t i = 0; i < n; i++) {
		snap[i] = g_mbox_ctrls[i];
	}
	if (n == 0 && !g_mbox_warned_none) {
		g_mbox_warned_none = true;
		NAMI_MBOX_LOG("NAMI MBOX: no mailbox controller registered\n");
	}
	MBOX_UNLOCK();

	for (uint32_t i = 0; i < n; i++) {
		if (ctrl_pa != 0 && snap[i].ctrl_pa != ctrl_pa) {
			continue;
		}
		if (match_phandle && snap[i].fdt_phandle != phandle) {
			continue;
		}
		void *priv = snap[i].ops->open(snap[i].ctx, client_id, signal_id, chan_name, rx_cb, rx_arg);
		if (priv != NULL) {
			return mbox_alloc_chan(snap[i].ops, snap[i].ctx, priv);
		}
	}
	return NULL;
}

nami_mbox_chan_t *
nami_mbox_open(uint32_t ctrl_phandle, uint32_t client_id, uint32_t signal_id,
    nami_mbox_rx_fn_t rx_cb, void *rx_arg)
{
	return mbox_open_common(0ULL, true, ctrl_phandle, client_id, signal_id, NULL, rx_cb, rx_arg);
}

nami_mbox_chan_t *
nami_mbox_open_by_pa(uint64_t ctrl_pa, uint32_t client_id, uint32_t signal_id,
    nami_mbox_rx_fn_t rx_cb, void *rx_arg)
{
	if (ctrl_pa == 0) {
		return NULL;
	}
	return mbox_open_common(ctrl_pa, false, 0u, client_id, signal_id, NULL, rx_cb, rx_arg);
}

nami_mbox_chan_t *
nami_mbox_open_by_name(const char *chan_name, nami_mbox_rx_fn_t rx_cb, void *rx_arg)
{
	if (chan_name == NULL || chan_name[0] == '\0') {
		return NULL;
	}
	return mbox_open_common(0ULL, false, 0u, 0u, 0u, chan_name, rx_cb, rx_arg);
}

void
nami_mbox_close(nami_mbox_chan_t *chan)
{
	if (chan == NULL) {
		return;
	}
	const struct nami_mbox_ops *ops = NULL;
	void *ctrl_ctx = NULL;
	void *priv = NULL;

	MBOX_LOCK();
	if (chan->used != 0u) {
		ops = chan->ops;
		ctrl_ctx = chan->ctrl_ctx;
		priv = chan->priv;
		chan->ops = NULL;
		chan->ctrl_ctx = NULL;
		chan->priv = NULL;
		chan->used = 0u;
	}
	MBOX_UNLOCK();

	if (ops != NULL && ops->close != NULL) {
		ops->close(ctrl_ctx, priv);
	}
}

int
nami_mbox_send(nami_mbox_chan_t *chan, const void *msg, size_t len, uint32_t timeout_ms)
{
	if (chan == NULL || chan->ops == NULL) {
		return ENODEV;
	}
	if (chan->ops->send == NULL) {
		return ENOTSUP;
	}
	if (len > 0 && msg == NULL) {
		return EINVAL;
	}
	return chan->ops->send(chan->ctrl_ctx, chan->priv, msg, len, timeout_ms);
}

int
nami_mbox_xfer(nami_mbox_chan_t *chan, const void *tx_msg, size_t tx_len,
    void *rx_buf, size_t rx_cap, size_t *rx_len_out, uint32_t timeout_ms)
{
	if (rx_len_out != NULL) {
		*rx_len_out = 0u;
	}
	if (chan == NULL || chan->ops == NULL) {
		return ENODEV;
	}
	if (chan->ops->xfer == NULL) {
		return ENOTSUP;
	}
	if ((tx_len > 0 && tx_msg == NULL) || (rx_cap > 0 && rx_buf == NULL)) {
		return EINVAL;
	}
	return chan->ops->xfer(chan->ctrl_ctx, chan->priv, tx_msg, tx_len,
	    rx_buf, rx_cap, rx_len_out, timeout_ms);
}

int
nami_mbox_ring(nami_mbox_chan_t *chan)
{
	return nami_mbox_send(chan, NULL, 0u, 0u);
}

bool
nami_mbox_ready(nami_mbox_chan_t *chan)
{
	if (chan == NULL || chan->ops == NULL) {
		return false;
	}
	return chan->ops->ready != NULL ? chan->ops->ready(chan->ctrl_ctx, chan->priv) : true;
}

#ifndef KERNEL
void
nami_mbox_reset_for_test(void)
{
	memset(g_mbox_ctrls, 0, sizeof(g_mbox_ctrls));
	g_mbox_ctrl_n = 0;
	memset(g_mbox_chans, 0, sizeof(g_mbox_chans));
	g_mbox_warned_none = false;
}
#endif

#endif /* !KERNEL || ARM64_BOARD_CONFIG_NAMI */
