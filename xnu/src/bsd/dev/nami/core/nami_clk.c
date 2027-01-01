/*
 * nami_clk.c — Vendor-neutral clock controller broker in core/ (SYS-70).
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
#define NAMI_CLK_LOG(...) printf(__VA_ARGS__)
#else
#include <errno.h>
#include <stdio.h>
#include <string.h>
#ifdef NAMI_CLK_HOST_LOG
#define NAMI_CLK_LOG(...) fprintf(stderr, __VA_ARGS__)
#else
#define NAMI_CLK_LOG(...) ((void)0)
#endif
#endif

#include "nami_clk.h"

#define NAMI_CLK_MAX_CTRLS   32u
#define NAMI_CLK_MAX_HANDLES 64u

#ifdef KERNEL
static LCK_GRP_DECLARE(nami_clk_lck_grp, "nami_clk");
static LCK_MTX_DECLARE(nami_clk_mtx, &nami_clk_lck_grp);
#define CLK_LOCK()   lck_mtx_lock(&nami_clk_mtx)
#define CLK_UNLOCK() lck_mtx_unlock(&nami_clk_mtx)
#else
#define CLK_LOCK()   ((void)0)
#define CLK_UNLOCK() ((void)0)
#endif

struct nami_clk_ctrl {
	const struct nami_clk_ops *ops;
	void                      *ctx;
	uint64_t                   ctrl_pa;
	uint32_t                   fdt_phandle;
};

struct nami_clk {
	const struct nami_clk_ops *ops;
	void                      *ctrl_ctx;
	void                      *priv;
	uint32_t                   used;
};

static struct nami_clk_ctrl g_clk_ctrls[NAMI_CLK_MAX_CTRLS];
static uint32_t             g_clk_ctrl_n;
static struct nami_clk      g_clk_handles[NAMI_CLK_MAX_HANDLES];
static bool                 g_clk_warned_none;

static int
clk_register_adopted(const struct nami_clk_ops *ops, void *ctx,
    uint64_t ctrl_pa, uint32_t fdt_phandle)
{
	if (ops->get == NULL || ops->enable == NULL) {
		return EINVAL;
	}

	CLK_LOCK();
	for (uint32_t i = 0; i < g_clk_ctrl_n; i++) {
		if (g_clk_ctrls[i].ops == ops &&
		    g_clk_ctrls[i].ctx == ctx &&
		    g_clk_ctrls[i].ctrl_pa == ctrl_pa &&
		    g_clk_ctrls[i].fdt_phandle == fdt_phandle) {
			CLK_UNLOCK();
			return 0;
		}
	}
	if (g_clk_ctrl_n >= NAMI_CLK_MAX_CTRLS) {
		CLK_UNLOCK();
		return ENOSPC;
	}
	uint32_t idx = g_clk_ctrl_n;
	g_clk_ctrls[idx].ops = ops;
	g_clk_ctrls[idx].ctx = ctx;
	g_clk_ctrls[idx].ctrl_pa = ctrl_pa;
	g_clk_ctrls[idx].fdt_phandle = fdt_phandle;
	__atomic_store_n(&g_clk_ctrl_n, idx + 1u, __ATOMIC_RELEASE);
	CLK_UNLOCK();

	NAMI_CLK_LOG("NAMI CLK: registered controller '%s' (pa=%#llx phandle=%#x)\n",
	    ops->name ? ops->name : "?", (unsigned long long)ctrl_pa, (unsigned)fdt_phandle);
	return 0;
}

int
nami_clk_register_controller(const struct nami_clk_ops *ops, void *ctx,
    uint64_t ctrl_pa, uint32_t fdt_phandle)
{
	ops = NAMI_ABI_ADOPT("nami_clk_ops", ops, NAMI_CLK_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	return clk_register_adopted(ops, ctx, ctrl_pa, fdt_phandle);
}

int
nami_clk_register_provider(const struct nami_clk_ops *ops, void *ctx, uint32_t fdt_phandle)
{
	ops = NAMI_ABI_ADOPT("nami_clk_ops", ops, NAMI_CLK_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	return clk_register_adopted(ops, ctx, 0ULL, fdt_phandle);
}

int
nami_clk_register(const struct nami_clk_ops *ops)
{
	ops = NAMI_ABI_ADOPT("nami_clk_ops", ops, NAMI_CLK_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	return clk_register_adopted(ops, NULL, 0ULL, 0u);
}

static nami_clk_t *
clk_alloc_handle(const struct nami_clk_ops *ops, void *ctrl_ctx, void *priv)
{
	CLK_LOCK();
	for (uint32_t i = 0; i < NAMI_CLK_MAX_HANDLES; i++) {
		if (g_clk_handles[i].used == 0u) {
			g_clk_handles[i].ops = ops;
			g_clk_handles[i].ctrl_ctx = ctrl_ctx;
			g_clk_handles[i].priv = priv;
			g_clk_handles[i].used = 1u;
			nami_clk_t *h = &g_clk_handles[i];
			CLK_UNLOCK();
			return h;
		}
	}
	CLK_UNLOCK();
	if (ops->put != NULL) {
		ops->put(ctrl_ctx, priv);
	}
	return NULL;
}

static nami_clk_t *
clk_get_common(uint64_t ctrl_pa, bool match_phandle, uint32_t phandle, uint32_t clk_id, const char *clk_name)
{
	struct nami_clk_ctrl snap[NAMI_CLK_MAX_CTRLS];
	uint32_t n = 0;

	CLK_LOCK();
	n = g_clk_ctrl_n;
	for (uint32_t i = 0; i < n; i++) {
		snap[i] = g_clk_ctrls[i];
	}
	if (n == 0 && !g_clk_warned_none) {
		g_clk_warned_none = true;
		NAMI_CLK_LOG("NAMI CLK: no clock controller registered\n");
	}
	CLK_UNLOCK();

	for (uint32_t i = 0; i < n; i++) {
		if (ctrl_pa != 0 && snap[i].ctrl_pa != ctrl_pa) {
			continue;
		}
		if (match_phandle && snap[i].fdt_phandle != phandle) {
			continue;
		}
		void *priv = snap[i].ops->get(snap[i].ctx, clk_id, clk_name);
		if (priv != NULL) {
			return clk_alloc_handle(snap[i].ops, snap[i].ctx, priv);
		}
	}
	return NULL;
}

nami_clk_t *
nami_clk_get(uint32_t ctrl_phandle, uint32_t clk_id)
{
	return clk_get_common(0ULL, true, ctrl_phandle, clk_id, NULL);
}

nami_clk_t *
nami_clk_get_by_pa(uint64_t ctrl_pa, uint32_t clk_id)
{
	if (ctrl_pa == 0) {
		return NULL;
	}
	return clk_get_common(ctrl_pa, false, 0u, clk_id, NULL);
}

nami_clk_t *
nami_clk_get_by_name(const char *clk_name)
{
	if (clk_name == NULL || clk_name[0] == '\0') {
		return NULL;
	}
	return clk_get_common(0ULL, false, 0u, 0u, clk_name);
}

void
nami_clk_put(nami_clk_t *clk)
{
	if (clk == NULL) {
		return;
	}
	const struct nami_clk_ops *ops = NULL;
	void *ctrl_ctx = NULL;
	void *priv = NULL;

	CLK_LOCK();
	if (clk->used != 0u) {
		ops = clk->ops;
		ctrl_ctx = clk->ctrl_ctx;
		priv = clk->priv;
		clk->ops = NULL;
		clk->ctrl_ctx = NULL;
		clk->priv = NULL;
		clk->used = 0u;
	}
	CLK_UNLOCK();

	if (ops != NULL && ops->put != NULL) {
		ops->put(ctrl_ctx, priv);
	}
}

int
nami_clk_enable(nami_clk_t *clk)
{
	if (clk == NULL || clk->ops == NULL || clk->ops->enable == NULL) {
		return ENODEV;
	}
	return clk->ops->enable(clk->ctrl_ctx, clk->priv);
}

int
nami_clk_disable(nami_clk_t *clk)
{
	if (clk == NULL || clk->ops == NULL) {
		return ENODEV;
	}
	if (clk->ops->disable == NULL) {
		return ENOTSUP;
	}
	return clk->ops->disable(clk->ctrl_ctx, clk->priv);
}

bool
nami_clk_is_enabled(nami_clk_t *clk)
{
	if (clk == NULL || clk->ops == NULL || clk->ops->is_enabled == NULL) {
		return false;
	}
	return clk->ops->is_enabled(clk->ctrl_ctx, clk->priv);
}

int
nami_clk_set_rate(nami_clk_t *clk, uint64_t hz)
{
	if (clk == NULL || clk->ops == NULL) {
		return ENODEV;
	}
	if (clk->ops->set_rate == NULL) {
		return ENOTSUP;
	}
	return clk->ops->set_rate(clk->ctrl_ctx, clk->priv, hz);
}

uint64_t
nami_clk_get_rate(nami_clk_t *clk)
{
	if (clk == NULL || clk->ops == NULL || clk->ops->get_rate == NULL) {
		return 0ULL;
	}
	return clk->ops->get_rate(clk->ctrl_ctx, clk->priv);
}

int
nami_clk_reset(nami_clk_t *clk, bool assert_reset)
{
	if (clk == NULL || clk->ops == NULL) {
		return ENODEV;
	}
	if (clk->ops->reset == NULL) {
		return ENOTSUP;
	}
	return clk->ops->reset(clk->ctrl_ctx, clk->priv, assert_reset);
}

#ifndef KERNEL
void
nami_clk_reset_for_test(void)
{
	memset(g_clk_ctrls, 0, sizeof(g_clk_ctrls));
	g_clk_ctrl_n = 0;
	memset(g_clk_handles, 0, sizeof(g_clk_handles));
	g_clk_warned_none = false;
}
#endif

#endif /* !KERNEL || ARM64_BOARD_CONFIG_NAMI */
