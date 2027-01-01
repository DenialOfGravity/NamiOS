/*
 * NamiOS vendor-neutral hardware 2D scaler (M2Scaler) registry (SYS-79b).
 *
 * Dual-compiles in XNU (KERNEL) and standalone host unit tests (!KERNEL).
 * Contains zero hardware- or vendor-specific scaler references.
 */
#if !defined(KERNEL) || defined(ARM64_BOARD_CONFIG_NAMI)

#ifdef KERNEL
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#else
#include <errno.h>
#include <stdio.h>
#include <string.h>
#endif

#include "nami_m2scaler.h"

struct nami_m2scaler_binding {
	const struct nami_m2scaler_ops *ops;
	void                           *ctx;
};

#ifdef KERNEL
LCK_GRP_DECLARE(nami_m2scaler_lck_grp, "nami_m2scaler");
LCK_MTX_DECLARE(nami_m2scaler_lck, &nami_m2scaler_lck_grp);
#endif

static struct nami_m2scaler_binding g_m2_slots[2];
static uint32_t g_m2_slot_gen;
static const struct nami_m2scaler_binding *g_m2_active;

static inline const struct nami_m2scaler_binding *
nami_m2scaler_load_active(void)
{
	return __atomic_load_n(&g_m2_active, __ATOMIC_ACQUIRE);
}

int
nami_m2scaler_register_ops(const struct nami_m2scaler_ops *ops, void *ctx)
{
	ops = NAMI_ABI_ADOPT("nami_m2scaler_ops", ops, NAMI_M2SCALER_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	if (ops->name == NULL || ops->name[0] == '\0' ||
	    ops->query_caps == NULL || ops->blit == NULL) {
		return EINVAL;
	}

#ifdef KERNEL
	lck_mtx_lock(&nami_m2scaler_lck);
#endif
	uint32_t idx = (g_m2_slot_gen++) & 1u;
	g_m2_slots[idx].ops = ops;
	g_m2_slots[idx].ctx = ctx;
	__atomic_store_n(&g_m2_active, &g_m2_slots[idx], __ATOMIC_RELEASE);
#ifdef KERNEL
	lck_mtx_unlock(&nami_m2scaler_lck);
#endif
	return 0;
}

void
nami_m2scaler_unregister_ops(void)
{
#ifdef KERNEL
	lck_mtx_lock(&nami_m2scaler_lck);
#endif
	__atomic_store_n(&g_m2_active, (const struct nami_m2scaler_binding *)NULL,
	    __ATOMIC_RELEASE);
#ifdef KERNEL
	lck_mtx_unlock(&nami_m2scaler_lck);
#endif
}

bool
nami_m2scaler_is_registered(void)
{
	return nami_m2scaler_load_active() != NULL;
}

const char *
nami_m2scaler_driver_name(void)
{
	const struct nami_m2scaler_binding *b = nami_m2scaler_load_active();
	if (b == NULL || b->ops == NULL || b->ops->name == NULL || b->ops->name[0] == '\0') {
		return "none";
	}
	return b->ops->name;
}

int
nami_m2scaler_query_caps(struct nami_m2scaler_caps *caps_out)
{
	if (caps_out == NULL) {
		return EINVAL;
	}
	memset(caps_out, 0, sizeof(*caps_out));
	const struct nami_m2scaler_binding *b = nami_m2scaler_load_active();
	if (b == NULL || b->ops == NULL || b->ops->query_caps == NULL) {
		return ENODEV;
	}
	int err = b->ops->query_caps(b->ctx, caps_out);
	if (err != 0) {
		memset(caps_out, 0, sizeof(*caps_out));
		return err;
	}
	if (caps_out->driver_name[0] == '\0' && b->ops->name != NULL) {
		snprintf(caps_out->driver_name, sizeof(caps_out->driver_name), "%s", b->ops->name);
	}
	caps_out->driver_name[NAMI_M2SCALER_NAME_MAX - 1u] = '\0';
	caps_out->hw_desc[NAMI_M2SCALER_DESC_MAX - 1u] = '\0';
	caps_out->valid = 1u;
	return 0;
}

int
nami_m2scaler_blit(const struct nami_m2scaler_blit_req *req, struct nami_m2scaler_result *res_out)
{
	if (res_out != NULL) {
		memset(res_out, 0, sizeof(*res_out));
	}
	if (req == NULL) {
		return EINVAL;
	}
	const struct nami_m2scaler_binding *b = nami_m2scaler_load_active();
	if (b == NULL || b->ops == NULL || b->ops->blit == NULL) {
		return ENODEV;
	}
	return b->ops->blit(b->ctx, req, res_out);
}

uint32_t
nami_m2scaler_get_faults(void)
{
	const struct nami_m2scaler_binding *b = nami_m2scaler_load_active();
	if (b == NULL || b->ops == NULL || b->ops->get_faults == NULL) {
		return 0u;
	}
	return b->ops->get_faults(b->ctx);
}

#endif /* !KERNEL || ARM64_BOARD_CONFIG_NAMI */
