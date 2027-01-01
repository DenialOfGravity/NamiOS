/*
 * nami_phy.c — Vendor-neutral PHY broker in core/ (SYS-70).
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
#define NAMI_PHY_LOG(...) printf(__VA_ARGS__)
#else
#include <errno.h>
#include <stdio.h>
#include <string.h>
#ifdef NAMI_PHY_HOST_LOG
#define NAMI_PHY_LOG(...) fprintf(stderr, __VA_ARGS__)
#else
#define NAMI_PHY_LOG(...) ((void)0)
#endif
#endif

#include "nami_phy.h"

#define NAMI_PHY_MAX_CTRLS   32u
#define NAMI_PHY_MAX_HANDLES 32u

#ifdef KERNEL
static LCK_GRP_DECLARE(nami_phy_lck_grp, "nami_phy");
static LCK_MTX_DECLARE(nami_phy_mtx, &nami_phy_lck_grp);
#define PHY_LOCK()   lck_mtx_lock(&nami_phy_mtx)
#define PHY_UNLOCK() lck_mtx_unlock(&nami_phy_mtx)
#else
#define PHY_LOCK()   ((void)0)
#define PHY_UNLOCK() ((void)0)
#endif

struct nami_phy_ctrl {
	const struct nami_phy_ops *ops;
	void                      *ctx;
	uint64_t                   ctrl_pa;
	uint32_t                   fdt_phandle;
};

struct nami_phy {
	const struct nami_phy_ops *ops;
	void                      *ctrl_ctx;
	void                      *priv;
	uint32_t                   used;
};

static struct nami_phy_ctrl g_phy_ctrls[NAMI_PHY_MAX_CTRLS];
static uint32_t             g_phy_ctrl_n;
static struct nami_phy      g_phy_handles[NAMI_PHY_MAX_HANDLES];
static bool                 g_phy_warned_none;

static int
phy_register_adopted(const struct nami_phy_ops *ops, void *ctx,
    uint64_t ctrl_pa, uint32_t fdt_phandle)
{
	if (ops->get == NULL || ops->power_on == NULL) {
		return EINVAL;
	}

	PHY_LOCK();
	for (uint32_t i = 0; i < g_phy_ctrl_n; i++) {
		if (g_phy_ctrls[i].ops == ops &&
		    g_phy_ctrls[i].ctx == ctx &&
		    g_phy_ctrls[i].ctrl_pa == ctrl_pa &&
		    g_phy_ctrls[i].fdt_phandle == fdt_phandle) {
			PHY_UNLOCK();
			return 0;
		}
	}
	if (g_phy_ctrl_n >= NAMI_PHY_MAX_CTRLS) {
		PHY_UNLOCK();
		return ENOSPC;
	}
	uint32_t idx = g_phy_ctrl_n;
	g_phy_ctrls[idx].ops = ops;
	g_phy_ctrls[idx].ctx = ctx;
	g_phy_ctrls[idx].ctrl_pa = ctrl_pa;
	g_phy_ctrls[idx].fdt_phandle = fdt_phandle;
	__atomic_store_n(&g_phy_ctrl_n, idx + 1u, __ATOMIC_RELEASE);
	PHY_UNLOCK();

	NAMI_PHY_LOG("NAMI PHY: registered controller '%s' (pa=%#llx phandle=%#x)\n",
	    ops->name ? ops->name : "?", (unsigned long long)ctrl_pa, (unsigned)fdt_phandle);
	return 0;
}

int
nami_phy_register_controller(const struct nami_phy_ops *ops, void *ctx,
    uint64_t ctrl_pa, uint32_t fdt_phandle)
{
	ops = NAMI_ABI_ADOPT("nami_phy_ops", ops, NAMI_PHY_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	return phy_register_adopted(ops, ctx, ctrl_pa, fdt_phandle);
}

int
nami_phy_register_provider(const struct nami_phy_ops *ops, void *ctx, uint32_t fdt_phandle)
{
	ops = NAMI_ABI_ADOPT("nami_phy_ops", ops, NAMI_PHY_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	return phy_register_adopted(ops, ctx, 0ULL, fdt_phandle);
}

int
nami_phy_register(const struct nami_phy_ops *ops)
{
	ops = NAMI_ABI_ADOPT("nami_phy_ops", ops, NAMI_PHY_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	return phy_register_adopted(ops, NULL, 0ULL, 0u);
}

static nami_phy_t *
phy_alloc_handle(const struct nami_phy_ops *ops, void *ctrl_ctx, void *priv)
{
	PHY_LOCK();
	for (uint32_t i = 0; i < NAMI_PHY_MAX_HANDLES; i++) {
		if (g_phy_handles[i].used == 0u) {
			g_phy_handles[i].ops = ops;
			g_phy_handles[i].ctrl_ctx = ctrl_ctx;
			g_phy_handles[i].priv = priv;
			g_phy_handles[i].used = 1u;
			nami_phy_t *h = &g_phy_handles[i];
			PHY_UNLOCK();
			return h;
		}
	}
	PHY_UNLOCK();
	if (ops->put != NULL) {
		ops->put(ctrl_ctx, priv);
	}
	return NULL;
}

static nami_phy_t *
phy_get_common(uint64_t ctrl_pa, bool match_phandle, uint32_t phandle, uint32_t phy_id, const char *phy_name)
{
	struct nami_phy_ctrl snap[NAMI_PHY_MAX_CTRLS];
	uint32_t n = 0;

	PHY_LOCK();
	n = g_phy_ctrl_n;
	for (uint32_t i = 0; i < n; i++) {
		snap[i] = g_phy_ctrls[i];
	}
	if (n == 0 && !g_phy_warned_none) {
		g_phy_warned_none = true;
		NAMI_PHY_LOG("NAMI PHY: no PHY controller registered\n");
	}
	PHY_UNLOCK();

	for (uint32_t i = 0; i < n; i++) {
		if (ctrl_pa != 0 && snap[i].ctrl_pa != ctrl_pa) {
			continue;
		}
		if (match_phandle && snap[i].fdt_phandle != phandle) {
			continue;
		}
		void *priv = snap[i].ops->get(snap[i].ctx, phy_id, phy_name);
		if (priv != NULL) {
			return phy_alloc_handle(snap[i].ops, snap[i].ctx, priv);
		}
	}
	return NULL;
}

nami_phy_t *
nami_phy_get(uint32_t ctrl_phandle, uint32_t phy_id)
{
	return phy_get_common(0ULL, true, ctrl_phandle, phy_id, NULL);
}

nami_phy_t *
nami_phy_get_by_pa(uint64_t ctrl_pa, uint32_t phy_id)
{
	if (ctrl_pa == 0) {
		return NULL;
	}
	return phy_get_common(ctrl_pa, false, 0u, phy_id, NULL);
}

nami_phy_t *
nami_phy_get_by_name(const char *phy_name)
{
	if (phy_name == NULL || phy_name[0] == '\0') {
		return NULL;
	}
	return phy_get_common(0ULL, false, 0u, 0u, phy_name);
}

void
nami_phy_put(nami_phy_t *phy)
{
	if (phy == NULL) {
		return;
	}
	const struct nami_phy_ops *ops = NULL;
	void *ctrl_ctx = NULL;
	void *priv = NULL;

	PHY_LOCK();
	if (phy->used != 0u) {
		ops = phy->ops;
		ctrl_ctx = phy->ctrl_ctx;
		priv = phy->priv;
		phy->ops = NULL;
		phy->ctrl_ctx = NULL;
		phy->priv = NULL;
		phy->used = 0u;
	}
	PHY_UNLOCK();

	if (ops != NULL && ops->put != NULL) {
		ops->put(ctrl_ctx, priv);
	}
}

int
nami_phy_init(nami_phy_t *phy)
{
	if (phy == NULL || phy->ops == NULL) {
		return ENODEV;
	}
	if (phy->ops->init == NULL) {
		return 0;
	}
	return phy->ops->init(phy->ctrl_ctx, phy->priv);
}

int
nami_phy_exit(nami_phy_t *phy)
{
	if (phy == NULL || phy->ops == NULL) {
		return ENODEV;
	}
	if (phy->ops->exit == NULL) {
		return 0;
	}
	return phy->ops->exit(phy->ctrl_ctx, phy->priv);
}

int
nami_phy_power_on(nami_phy_t *phy)
{
	if (phy == NULL || phy->ops == NULL || phy->ops->power_on == NULL) {
		return ENODEV;
	}
	return phy->ops->power_on(phy->ctrl_ctx, phy->priv);
}

int
nami_phy_power_off(nami_phy_t *phy)
{
	if (phy == NULL || phy->ops == NULL) {
		return ENODEV;
	}
	if (phy->ops->power_off == NULL) {
		return ENOTSUP;
	}
	return phy->ops->power_off(phy->ctrl_ctx, phy->priv);
}

int
nami_phy_set_mode(nami_phy_t *phy, uint32_t mode, uint32_t submode)
{
	if (phy == NULL || phy->ops == NULL) {
		return ENODEV;
	}
	if (phy->ops->set_mode == NULL) {
		return ENOTSUP;
	}
	return phy->ops->set_mode(phy->ctrl_ctx, phy->priv, mode, submode);
}

int
nami_phy_calibrate(nami_phy_t *phy)
{
	if (phy == NULL || phy->ops == NULL) {
		return ENODEV;
	}
	if (phy->ops->calibrate == NULL) {
		return ENOTSUP;
	}
	return phy->ops->calibrate(phy->ctrl_ctx, phy->priv);
}

int
nami_phy_reset(nami_phy_t *phy)
{
	if (phy == NULL || phy->ops == NULL) {
		return ENODEV;
	}
	if (phy->ops->reset == NULL) {
		return ENOTSUP;
	}
	return phy->ops->reset(phy->ctrl_ctx, phy->priv);
}

#ifndef KERNEL
void
nami_phy_reset_for_test(void)
{
	memset(g_phy_ctrls, 0, sizeof(g_phy_ctrls));
	g_phy_ctrl_n = 0;
	memset(g_phy_handles, 0, sizeof(g_phy_handles));
	g_phy_warned_none = false;
}
#endif

#endif /* !KERNEL || ARM64_BOARD_CONFIG_NAMI */
