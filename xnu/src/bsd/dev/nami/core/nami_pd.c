/*
 * nami_pd.c — Vendor-neutral power-domain broker in core/ (SYS-70).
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
#define NAMI_PD_LOG(...) printf(__VA_ARGS__)
#else
#include <errno.h>
#include <stdio.h>
#include <string.h>
#ifdef NAMI_PD_HOST_LOG
#define NAMI_PD_LOG(...) fprintf(stderr, __VA_ARGS__)
#else
#define NAMI_PD_LOG(...) ((void)0)
#endif
#endif

#include "nami_pd.h"

#define NAMI_PD_MAX_CTRLS   32u
#define NAMI_PD_MAX_HANDLES 64u

#ifdef KERNEL
static LCK_GRP_DECLARE(nami_pd_lck_grp, "nami_pd");
static LCK_MTX_DECLARE(nami_pd_mtx, &nami_pd_lck_grp);
#define PD_LOCK()   lck_mtx_lock(&nami_pd_mtx)
#define PD_UNLOCK() lck_mtx_unlock(&nami_pd_mtx)
#else
#define PD_LOCK()   ((void)0)
#define PD_UNLOCK() ((void)0)
#endif

struct nami_pd_ctrl {
	const struct nami_pd_ops *ops;
	void                     *ctx;
	uint64_t                  ctrl_pa;
	uint32_t                  fdt_phandle;
};

struct nami_pd {
	const struct nami_pd_ops *ops;
	void                     *ctrl_ctx;
	void                     *priv;
	uint32_t                  used;
};

static struct nami_pd_ctrl g_pd_ctrls[NAMI_PD_MAX_CTRLS];
static uint32_t            g_pd_ctrl_n;
static struct nami_pd      g_pd_handles[NAMI_PD_MAX_HANDLES];
static bool                g_pd_warned_none;

static int
pd_register_adopted(const struct nami_pd_ops *ops, void *ctx,
    uint64_t ctrl_pa, uint32_t fdt_phandle)
{
	if (ops->get == NULL || ops->power_on == NULL) {
		return EINVAL;
	}

	PD_LOCK();
	for (uint32_t i = 0; i < g_pd_ctrl_n; i++) {
		if (g_pd_ctrls[i].ops == ops &&
		    g_pd_ctrls[i].ctx == ctx &&
		    g_pd_ctrls[i].ctrl_pa == ctrl_pa &&
		    g_pd_ctrls[i].fdt_phandle == fdt_phandle) {
			PD_UNLOCK();
			return 0;
		}
	}
	if (g_pd_ctrl_n >= NAMI_PD_MAX_CTRLS) {
		PD_UNLOCK();
		return ENOSPC;
	}
	uint32_t idx = g_pd_ctrl_n;
	g_pd_ctrls[idx].ops = ops;
	g_pd_ctrls[idx].ctx = ctx;
	g_pd_ctrls[idx].ctrl_pa = ctrl_pa;
	g_pd_ctrls[idx].fdt_phandle = fdt_phandle;
	__atomic_store_n(&g_pd_ctrl_n, idx + 1u, __ATOMIC_RELEASE);
	PD_UNLOCK();

	NAMI_PD_LOG("NAMI PD: registered controller '%s' (pa=%#llx phandle=%#x)\n",
	    ops->name ? ops->name : "?", (unsigned long long)ctrl_pa, (unsigned)fdt_phandle);
	return 0;
}

int
nami_pd_register_controller(const struct nami_pd_ops *ops, void *ctx,
    uint64_t ctrl_pa, uint32_t fdt_phandle)
{
	ops = NAMI_ABI_ADOPT("nami_pd_ops", ops, NAMI_PD_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	return pd_register_adopted(ops, ctx, ctrl_pa, fdt_phandle);
}

int
nami_pd_register_provider(const struct nami_pd_ops *ops, void *ctx, uint32_t fdt_phandle)
{
	ops = NAMI_ABI_ADOPT("nami_pd_ops", ops, NAMI_PD_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	return pd_register_adopted(ops, ctx, 0ULL, fdt_phandle);
}

int
nami_pd_register(const struct nami_pd_ops *ops)
{
	ops = NAMI_ABI_ADOPT("nami_pd_ops", ops, NAMI_PD_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	return pd_register_adopted(ops, NULL, 0ULL, 0u);
}

static nami_pd_t *
pd_alloc_handle(const struct nami_pd_ops *ops, void *ctrl_ctx, void *priv)
{
	PD_LOCK();
	for (uint32_t i = 0; i < NAMI_PD_MAX_HANDLES; i++) {
		if (g_pd_handles[i].used == 0u) {
			g_pd_handles[i].ops = ops;
			g_pd_handles[i].ctrl_ctx = ctrl_ctx;
			g_pd_handles[i].priv = priv;
			g_pd_handles[i].used = 1u;
			nami_pd_t *h = &g_pd_handles[i];
			PD_UNLOCK();
			return h;
		}
	}
	PD_UNLOCK();
	if (ops->put != NULL) {
		ops->put(ctrl_ctx, priv);
	}
	return NULL;
}

static nami_pd_t *
pd_get_common(uint64_t ctrl_pa, bool match_phandle, uint32_t phandle, uint32_t pd_id, const char *pd_name)
{
	struct nami_pd_ctrl snap[NAMI_PD_MAX_CTRLS];
	uint32_t n = 0;

	PD_LOCK();
	n = g_pd_ctrl_n;
	for (uint32_t i = 0; i < n; i++) {
		snap[i] = g_pd_ctrls[i];
	}
	if (n == 0 && !g_pd_warned_none) {
		g_pd_warned_none = true;
		NAMI_PD_LOG("NAMI PD: no power-domain controller registered\n");
	}
	PD_UNLOCK();

	for (uint32_t i = 0; i < n; i++) {
		if (ctrl_pa != 0 && snap[i].ctrl_pa != ctrl_pa) {
			continue;
		}
		if (match_phandle && snap[i].fdt_phandle != phandle) {
			continue;
		}
		void *priv = snap[i].ops->get(snap[i].ctx, pd_id, pd_name);
		if (priv != NULL) {
			return pd_alloc_handle(snap[i].ops, snap[i].ctx, priv);
		}
	}
	return NULL;
}

nami_pd_t *
nami_pd_get(uint32_t ctrl_phandle, uint32_t pd_id)
{
	return pd_get_common(0ULL, true, ctrl_phandle, pd_id, NULL);
}

nami_pd_t *
nami_pd_get_by_pa(uint64_t ctrl_pa, uint32_t pd_id)
{
	if (ctrl_pa == 0) {
		return NULL;
	}
	return pd_get_common(ctrl_pa, false, 0u, pd_id, NULL);
}

nami_pd_t *
nami_pd_get_by_name(const char *pd_name)
{
	if (pd_name == NULL || pd_name[0] == '\0') {
		return NULL;
	}
	return pd_get_common(0ULL, false, 0u, 0u, pd_name);
}

void
nami_pd_put(nami_pd_t *pd)
{
	if (pd == NULL) {
		return;
	}
	const struct nami_pd_ops *ops = NULL;
	void *ctrl_ctx = NULL;
	void *priv = NULL;

	PD_LOCK();
	if (pd->used != 0u) {
		ops = pd->ops;
		ctrl_ctx = pd->ctrl_ctx;
		priv = pd->priv;
		pd->ops = NULL;
		pd->ctrl_ctx = NULL;
		pd->priv = NULL;
		pd->used = 0u;
	}
	PD_UNLOCK();

	if (ops != NULL && ops->put != NULL) {
		ops->put(ctrl_ctx, priv);
	}
}

int
nami_pd_power_on(nami_pd_t *pd)
{
	if (pd == NULL || pd->ops == NULL || pd->ops->power_on == NULL) {
		return ENODEV;
	}
	return pd->ops->power_on(pd->ctrl_ctx, pd->priv);
}

int
nami_pd_power_off(nami_pd_t *pd)
{
	if (pd == NULL || pd->ops == NULL) {
		return ENODEV;
	}
	if (pd->ops->power_off == NULL) {
		return ENOTSUP;
	}
	return pd->ops->power_off(pd->ctrl_ctx, pd->priv);
}

bool
nami_pd_is_on(nami_pd_t *pd)
{
	if (pd == NULL || pd->ops == NULL || pd->ops->is_on == NULL) {
		return false;
	}
	return pd->ops->is_on(pd->ctrl_ctx, pd->priv);
}

int
nami_pd_set_perf_level(nami_pd_t *pd, uint32_t level)
{
	if (pd == NULL || pd->ops == NULL) {
		return ENODEV;
	}
	if (pd->ops->set_perf_level == NULL) {
		return ENOTSUP;
	}
	return pd->ops->set_perf_level(pd->ctrl_ctx, pd->priv, level);
}

uint32_t
nami_pd_get_perf_level(nami_pd_t *pd)
{
	if (pd == NULL || pd->ops == NULL || pd->ops->get_perf_level == NULL) {
		return 0u;
	}
	return pd->ops->get_perf_level(pd->ctrl_ctx, pd->priv);
}

#ifndef KERNEL
void
nami_pd_reset_for_test(void)
{
	memset(g_pd_ctrls, 0, sizeof(g_pd_ctrls));
	g_pd_ctrl_n = 0;
	memset(g_pd_handles, 0, sizeof(g_pd_handles));
	g_pd_warned_none = false;
}
#endif

#endif /* !KERNEL || ARM64_BOARD_CONFIG_NAMI */
