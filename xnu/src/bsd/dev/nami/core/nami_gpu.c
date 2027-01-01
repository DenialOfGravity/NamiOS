/*
 * NamiOS GPU surface coherency, pool registry, accelerator backend registry,
 * and vendor-neutral GPU hardware capability publication (SYS-12 step 6,
 * SYS-18, SYS-67).
 *
 * Dual-compiles in XNU (KERNEL) and standalone host unit tests (!KERNEL).
 */
#if !defined(KERNEL) || defined(ARM64_BOARD_CONFIG_NAMI)

#ifdef KERNEL
#include <sys/param.h>
#include <sys/systm.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include "nami_sysctl.h"
#else
#include <errno.h>
#include <stdio.h>
#include <string.h>
#endif
#include "nami_gpu.h"

const struct nami_gpu_surface_ops *nami_gpu_surf_ops_ptr;
const struct nami_gpu_scanout_ops *nami_gpu_scanout_ops_ptr;
const struct nami_gpu_accel_ops *nami_gpu_accel_ops_ptr;
uint32_t nami_gpu_hw_flags;

const struct nami_gpu_surface_ops *
nami_gpu_surface_ops_get(void)
{
	return __atomic_load_n(&nami_gpu_surf_ops_ptr, __ATOMIC_ACQUIRE);
}

const struct nami_gpu_scanout_ops *
nami_gpu_scanout_ops_get(void)
{
	return __atomic_load_n(&nami_gpu_scanout_ops_ptr, __ATOMIC_ACQUIRE);
}

const struct nami_gpu_accel_ops *
nami_gpu_accel_ops_get(void)
{
	return __atomic_load_n(&nami_gpu_accel_ops_ptr, __ATOMIC_ACQUIRE);
}

bool
nami_gpu_is_coherent_dma(void)
{
	return (__atomic_load_n(&nami_gpu_hw_flags, __ATOMIC_ACQUIRE) & NAMI_GPU_CAP_COHERENT_DMA) != 0u;
}
static const struct nami_gpu_pm_ops *nami_gpu_pm_ops_ptr;
static const struct nami_gpu_surface_mem_ops *nami_gpu_surf_mem_ops_ptr;

#ifndef KERNEL
typedef int lck_mtx_t;
static inline void lck_mtx_lock(lck_mtx_t *l) { (void)l; }
static inline void lck_mtx_unlock(lck_mtx_t *l) { (void)l; }

static size_t
nami_gpu_strlcat(char *dst, const char *src, size_t size)
{
	size_t dlen = strlen(dst);
	size_t slen = strlen(src);
	if (dlen >= size) {
		return dlen + slen;
	}
	size_t rem = size - dlen - 1u;
	size_t copy = slen > rem ? rem : slen;
	memcpy(dst + dlen, src, copy);
	dst[dlen + copy] = '\0';
	return dlen + slen;
}
#define strlcat nami_gpu_strlcat
#endif

int
nami_gpu_accel_register(const struct nami_gpu_accel_ops *ops)
{
	ops = NAMI_ABI_ADOPT("nami_gpu_accel_ops", ops, NAMI_GPU_ACCEL_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	__atomic_store_n(&nami_gpu_accel_ops_ptr, ops, __ATOMIC_RELEASE);
	return 0;
}

int
nami_gpu_scanout_register(const struct nami_gpu_scanout_ops *ops)
{
	ops = NAMI_ABI_ADOPT("nami_gpu_scanout_ops", ops, NAMI_GPU_SCANOUT_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	__atomic_store_n(&nami_gpu_scanout_ops_ptr, ops, __ATOMIC_RELEASE);
	return 0;
}

#define NAMI_GPU_POOL_WAITERS 4
struct nami_gpu_pool_waiter {
	void (*fn)(void *);
	void *ctx;
};
static struct nami_gpu_pool_waiter nami_gpu_pool_waiters[NAMI_GPU_POOL_WAITERS];
/* orders a waiter's arrival against the provider's: whichever comes second calls */
#ifdef KERNEL
static LCK_GRP_DECLARE(nami_gpu_pool_lck_grp, "nami_gpu_pool");
static LCK_MTX_DECLARE(nami_gpu_pool_lck, &nami_gpu_pool_lck_grp);
#else
static lck_mtx_t nami_gpu_pool_lck;
#endif

int
nami_gpu_surface_register(const struct nami_gpu_surface_ops *ops)
{
	ops = NAMI_ABI_ADOPT("nami_gpu_surface_ops", ops, NAMI_GPU_SURFACE_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	struct nami_gpu_pool_waiter run[NAMI_GPU_POOL_WAITERS] = {};
	lck_mtx_lock(&nami_gpu_pool_lck);
	__atomic_store_n(&nami_gpu_surf_ops_ptr, ops, __ATOMIC_RELEASE);
	if (ops->pool_alloc != NULL) {
		for (unsigned i = 0; i < NAMI_GPU_POOL_WAITERS; i++) {
			run[i] = nami_gpu_pool_waiters[i];
			nami_gpu_pool_waiters[i].fn = NULL;
		}
	}
	lck_mtx_unlock(&nami_gpu_pool_lck);
	for (unsigned i = 0; i < NAMI_GPU_POOL_WAITERS; i++) {
		if (run[i].fn != NULL) {
			run[i].fn(run[i].ctx);
		}
	}
	return 0;
}

int
nami_gpu_pool_on_ready(void (*fn)(void *), void *ctx)
{
	int rc = ENOSPC;
	lck_mtx_lock(&nami_gpu_pool_lck);
	const struct nami_gpu_surface_ops *ops = __atomic_load_n(&nami_gpu_surf_ops_ptr, __ATOMIC_ACQUIRE);
	if (ops != NULL && ops->pool_alloc != NULL) {
		lck_mtx_unlock(&nami_gpu_pool_lck);
		fn(ctx);
		return 0;
	}
	for (unsigned i = 0; i < NAMI_GPU_POOL_WAITERS; i++) {
		struct nami_gpu_pool_waiter *w = &nami_gpu_pool_waiters[i];
		if (w->fn == NULL || (w->fn == fn && w->ctx == ctx)) {
			w->fn = fn;
			w->ctx = ctx;
			rc = 0;
			break;
		}
	}
	lck_mtx_unlock(&nami_gpu_pool_lck);
	return rc;
}

int
nami_gpu_surface_mem_register(const struct nami_gpu_surface_mem_ops *ops)
{
	ops = NAMI_ABI_ADOPT("nami_gpu_surface_mem_ops", ops, NAMI_GPU_SURFACE_MEM_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	__atomic_store_n(&nami_gpu_surf_mem_ops_ptr, ops, __ATOMIC_RELEASE);
	return 0;
}

uint32_t
nami_gpu_surface_evict(uint32_t surf_id, uint64_t surf_pa, uint64_t token)
{
	const struct nami_gpu_surface_mem_ops *ops = __atomic_load_n(&nami_gpu_surf_mem_ops_ptr, __ATOMIC_ACQUIRE);
	return (ops != NULL && ops->evict != NULL) ? ops->evict(surf_id, surf_pa, token) : 0;
}

uint32_t
nami_gpu_surface_reback(uint32_t surf_id, nami_gpu_iomd_t *mem, uint64_t surf_pa, uint64_t token)
{
	const struct nami_gpu_surface_mem_ops *ops = __atomic_load_n(&nami_gpu_surf_mem_ops_ptr, __ATOMIC_ACQUIRE);
	return (ops != NULL && ops->reback != NULL) ? ops->reback(surf_id, mem, surf_pa, token) : 0;
}

int
nami_gpu_pm_register(const struct nami_gpu_pm_ops *ops)
{
	ops = NAMI_ABI_ADOPT("nami_gpu_pm_ops", ops, NAMI_GPU_PM_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	__atomic_store_n(&nami_gpu_pm_ops_ptr, ops, __ATOMIC_RELEASE);
	return 0;
}

void
nami_gpu_bus_pm_tick(void)
{
	const struct nami_gpu_pm_ops *ops = __atomic_load_n(&nami_gpu_pm_ops_ptr, __ATOMIC_ACQUIRE);
	if (ops != NULL && ops->bus_pm_tick != NULL) {
		ops->bus_pm_tick();
	}
}

void
nami_gpu_dcvs_boost(int why)
{
	const struct nami_gpu_pm_ops *ops = __atomic_load_n(&nami_gpu_pm_ops_ptr, __ATOMIC_ACQUIRE);
	if (ops != NULL && ops->dcvs_boost != NULL) {
		ops->dcvs_boost(why);
	}
}

int
nami_gpu_level_cap(unsigned max_lvl)
{
	const struct nami_gpu_pm_ops *ops = __atomic_load_n(&nami_gpu_pm_ops_ptr, __ATOMIC_ACQUIRE);
	return (ops != NULL && ops->level_cap != NULL) ? ops->level_cap(max_lvl) : ENODEV;
}

void
nami_gpu_pool_free(uint64_t pa, uint64_t bytes)
{
	const struct nami_gpu_pm_ops *ops = __atomic_load_n(&nami_gpu_pm_ops_ptr, __ATOMIC_ACQUIRE);
	if (ops != NULL && ops->pool_free != NULL) {
		ops->pool_free(pa, bytes);
	}
}

#ifdef KERNEL
LCK_GRP_DECLARE(nami_gpu_caps_lck_grp, "nami_gpu_caps");
LCK_MTX_DECLARE(nami_gpu_caps_lck, &nami_gpu_caps_lck_grp);
#else
static lck_mtx_t nami_gpu_caps_lck;
#endif

static struct nami_gpu_caps nami_gpu_caps_cur;
static nami_gpu_caps_observer_t nami_gpu_caps_obs;

int
nami_gpu_caps_register(const struct nami_gpu_caps *caps)
{
	caps = NAMI_ABI_ADOPT("nami_gpu_caps", caps, NAMI_GPU_CAPS_ABI_VERSION);
	if (caps == NULL) {
		return EINVAL;
	}
	struct nami_gpu_caps snap = *caps;
	snap.gpu_name[NAMI_GPU_NAME_MAX - 1] = '\0';
	snap.valid = 1;

	lck_mtx_lock(&nami_gpu_caps_lck);
	nami_gpu_caps_cur = snap;
	__atomic_store_n(&nami_gpu_hw_flags, snap.hw_feature_flags, __ATOMIC_RELEASE);
	nami_gpu_caps_observer_t obs = nami_gpu_caps_obs;
	lck_mtx_unlock(&nami_gpu_caps_lck);

	if (obs != NULL) {
		obs(&snap);
	}
	return 0;
}

bool
nami_gpu_caps_get(struct nami_gpu_caps *out)
{
	lck_mtx_lock(&nami_gpu_caps_lck);
	bool valid = (nami_gpu_caps_cur.valid != 0);
	if (valid && out != NULL) {
		*out = nami_gpu_caps_cur;
	}
	lck_mtx_unlock(&nami_gpu_caps_lck);
	return valid;
}

void
nami_gpu_caps_set_observer(nami_gpu_caps_observer_t fn)
{
	struct nami_gpu_caps snap;
	bool valid = false;

	lck_mtx_lock(&nami_gpu_caps_lck);
	nami_gpu_caps_obs = fn;
	if (fn != NULL && nami_gpu_caps_cur.valid != 0) {
		snap = nami_gpu_caps_cur;
		valid = true;
	}
	lck_mtx_unlock(&nami_gpu_caps_lck);

	if (valid) {
		fn(&snap);
	}
}

void
nami_gpu_caps_format(const struct nami_gpu_caps *caps, char *buf, size_t len)
{
	if (buf == NULL || len == 0) {
		return;
	}
	if (caps == NULL || caps->valid == 0) {
		snprintf(buf, len, "none");
		return;
	}
	char fl[96];
	fl[0] = '\0';
	static const struct {
		uint32_t bit;
		const char *name;
	} flag_names[] = {
		{ NAMI_GPU_CAP_UBWC,          "ubwc" },
		{ NAMI_GPU_CAP_XR10,          "xr10" },
		{ NAMI_GPU_CAP_ASTC,          "astc" },
		{ NAMI_GPU_CAP_NONUNIFORM_TG, "nonuniform_tg" },
		{ NAMI_GPU_CAP_3D,            "3d" },
		{ NAMI_GPU_CAP_AFBC,          "afbc" },
		{ NAMI_GPU_CAP_AFRC,          "afrc" },
		{ NAMI_GPU_CAP_DCC,           "dcc" },
		{ NAMI_GPU_CAP_COHERENT_DMA,  "coherent_dma" },
	};
	for (size_t i = 0; i < sizeof(flag_names) / sizeof(flag_names[0]); i++) {
		if ((caps->hw_feature_flags & flag_names[i].bit) != 0) {
			if (fl[0] != '\0') {
				strlcat(fl, ",", sizeof(fl));
			}
			strlcat(fl, flag_names[i].name, sizeof(fl));
		}
	}
	snprintf(buf, len,
	    "name=%s chip_id=0x%08x tg=%u shmem=%u align=%u msaa=0x%x buf=%lluMB gmem=%uKB vp=%u flags=0x%x(%s)",
	    caps->gpu_name[0] ? caps->gpu_name : "unknown",
	    caps->chip_id,
	    caps->max_threads_per_threadgroup,
	    caps->max_threadgroup_memory,
	    caps->min_linear_texture_alignment,
	    caps->sample_count_mask,
	    (unsigned long long)(caps->max_buffer_length >> 20),
	    caps->gmem_bytes >> 10,
	    caps->max_viewport_count,
	    caps->hw_feature_flags,
	    fl[0] ? fl : "none");
}

#ifdef KERNEL
static int
sysctl_nami_gpu_caps SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	struct nami_gpu_caps caps;
	char buf[256];
	if (nami_gpu_caps_get(&caps)) {
		nami_gpu_caps_format(&caps, buf, sizeof(buf));
	} else {
		nami_gpu_caps_format(NULL, buf, sizeof(buf));
	}
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}
SYSCTL_PROC(_nami_gpu, OID_AUTO, caps, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_nami_gpu_caps, "A", "SYS-18: vendor-neutral GPU hardware capabilities");
#else
void
nami_gpu_reset_for_test(void)
{
	nami_gpu_surf_ops_ptr = NULL;
	nami_gpu_scanout_ops_ptr = NULL;
	nami_gpu_accel_ops_ptr = NULL;
	nami_gpu_pm_ops_ptr = NULL;
	nami_gpu_surf_mem_ops_ptr = NULL;
	nami_gpu_hw_flags = 0;
	memset(&nami_gpu_caps_cur, 0, sizeof(nami_gpu_caps_cur));
	nami_gpu_caps_obs = NULL;
	memset(nami_gpu_pool_waiters, 0, sizeof(nami_gpu_pool_waiters));
}
#endif

#endif /* !KERNEL || ARM64_BOARD_CONFIG_NAMI */
