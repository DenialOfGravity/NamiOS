/*
 * nami_iommu.c — Vendor-neutral IOMMU / DMA-domain broker in core/ (SYS-70).
 *
 * Dual-compiles in XNU (KERNEL) and standalone host unit tests (!KERNEL).
 * Gracefully handles absent IOMMU domains (logs once, returns NULL/ENODEV,
 * never panics) and keeps fast-path domain lookup and surface acquire/release
 * completely lock-free in core/.
 */
#if !defined(KERNEL) || defined(ARM64_BOARD_CONFIG_NAMI)

#ifdef KERNEL
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#define NAMI_IOMMU_LOG(...) printf(__VA_ARGS__)
#else
#include <errno.h>
#include <stdio.h>
#include <string.h>
#ifdef NAMI_IOMMU_HOST_LOG
#define NAMI_IOMMU_LOG(...) fprintf(stderr, __VA_ARGS__)
#else
#define NAMI_IOMMU_LOG(...) ((void)0)
#endif
#endif

#include "nami_iommu.h"

#define NAMI_IOMMU_MAX_DOMAINS 32u
#define NAMI_IOMMU_NAME_MAX    32u

#ifdef KERNEL
static LCK_GRP_DECLARE(nami_iommu_lck_grp, "nami_iommu");
static LCK_MTX_DECLARE(nami_iommu_mtx, &nami_iommu_lck_grp);
#define IOMMU_LOCK()   lck_mtx_lock(&nami_iommu_mtx)
#define IOMMU_UNLOCK() lck_mtx_unlock(&nami_iommu_mtx)
#else
#define IOMMU_LOCK()   ((void)0)
#define IOMMU_UNLOCK() ((void)0)
#endif

struct nami_iommu_domain {
	const struct nami_iommu_ops *ops;
	void                        *ctx;
	uint32_t                     kind;
	uint32_t                     fdt_phandle;
	uint64_t                     ctrl_pa;
	char                         name[NAMI_IOMMU_NAME_MAX];
};

static struct nami_iommu_domain g_iommu_domains[NAMI_IOMMU_MAX_DOMAINS];
static uint32_t                 g_iommu_domain_n;
static nami_iommu_domain_t     *g_iommu_by_kind[NAMI_IOMMU_DOMAIN_MAX];
static bool                     g_iommu_warned_none;

static void
iommu_warn_none_once(const char *op)
{
	(void)op;
	if (!__atomic_exchange_n(&g_iommu_warned_none, true, __ATOMIC_ACQ_REL)) {
		NAMI_IOMMU_LOG("NAMI IOMMU: no domain registered (%s)\n", op ? op : "?");
	}
}

static void
iommu_copy_name(char *dst, size_t cap, const char *src)
{
	if (cap == 0) {
		return;
	}
	if (src == NULL) {
		dst[0] = '\0';
		return;
	}
	size_t n = 0;
	while (src[n] != '\0' && n + 1u < cap) {
		dst[n] = src[n];
		n++;
	}
	dst[n] = '\0';
}

static int
iommu_register_domain_adopted(const struct nami_iommu_ops *ops, void *ctx,
    uint32_t kind, const char *name, uint64_t ctrl_pa, uint32_t fdt_phandle)
{
	if (kind >= NAMI_IOMMU_DOMAIN_MAX) {
		return EINVAL;
	}
	/* Must provide at least one functional mapping or lifecycle operation. */
	if (ops->enable == NULL && ops->attach == NULL &&
	    ops->alloc_map == NULL && ops->map_surface == NULL &&
	    ops->map_phys == NULL && ops->map_pin == NULL &&
	    ops->acquire_surface == NULL) {
		return EINVAL;
	}

	const char *dname = (name != NULL && name[0] != '\0') ? name : (ops->name ? ops->name : "iommu");

	IOMMU_LOCK();
	uint32_t n = g_iommu_domain_n;
	for (uint32_t i = 0; i < n; i++) {
		if (g_iommu_domains[i].ops == ops &&
		    g_iommu_domains[i].ctx == ctx &&
		    g_iommu_domains[i].kind == kind &&
		    g_iommu_domains[i].ctrl_pa == ctrl_pa &&
		    g_iommu_domains[i].fdt_phandle == fdt_phandle &&
		    strcmp(g_iommu_domains[i].name, dname) == 0) {
			IOMMU_UNLOCK();
			return 0;
		}
	}
	if (n >= NAMI_IOMMU_MAX_DOMAINS) {
		IOMMU_UNLOCK();
		return ENOSPC;
	}
	g_iommu_domains[n].ops = ops;
	g_iommu_domains[n].ctx = ctx;
	g_iommu_domains[n].kind = kind;
	g_iommu_domains[n].ctrl_pa = ctrl_pa;
	g_iommu_domains[n].fdt_phandle = fdt_phandle;
	iommu_copy_name(g_iommu_domains[n].name, sizeof(g_iommu_domains[n].name), dname);
	__atomic_store_n(&g_iommu_domain_n, n + 1u, __ATOMIC_RELEASE);

	if (__atomic_load_n(&g_iommu_by_kind[kind], __ATOMIC_ACQUIRE) == NULL) {
		__atomic_store_n(&g_iommu_by_kind[kind], &g_iommu_domains[n], __ATOMIC_RELEASE);
	}
	IOMMU_UNLOCK();

	NAMI_IOMMU_LOG("NAMI IOMMU: registered domain '%s' (provider='%s' kind=%u pa=%#llx phandle=%#x)\n",
	    dname, ops->name ? ops->name : "?", (unsigned)kind,
	    (unsigned long long)ctrl_pa, (unsigned)fdt_phandle);
	return 0;
}

int
nami_iommu_register_domain(const struct nami_iommu_ops *ops, void *ctx,
    uint32_t kind, const char *name, uint64_t ctrl_pa, uint32_t fdt_phandle)
{
	ops = NAMI_ABI_ADOPT("nami_iommu_ops", ops, NAMI_IOMMU_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	return iommu_register_domain_adopted(ops, ctx, kind, name, ctrl_pa, fdt_phandle);
}

int
nami_iommu_register_provider(const struct nami_iommu_ops *ops, void *ctx, uint32_t fdt_phandle)
{
	ops = NAMI_ABI_ADOPT("nami_iommu_ops", ops, NAMI_IOMMU_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	return iommu_register_domain_adopted(ops, ctx, NAMI_IOMMU_DOMAIN_GENERIC, ops->name, 0ULL, fdt_phandle);
}

int
nami_iommu_register(const struct nami_iommu_ops *ops)
{
	ops = NAMI_ABI_ADOPT("nami_iommu_ops", ops, NAMI_IOMMU_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	return iommu_register_domain_adopted(ops, NULL, NAMI_IOMMU_DOMAIN_GENERIC, ops->name, 0ULL, 0u);
}

nami_iommu_domain_t *
nami_iommu_find(uint32_t kind)
{
	if (kind >= NAMI_IOMMU_DOMAIN_MAX) {
		return NULL;
	}
	return __atomic_load_n(&g_iommu_by_kind[kind], __ATOMIC_ACQUIRE);
}

nami_iommu_domain_t *
nami_iommu_find_by_name(const char *name)
{
	if (name == NULL || name[0] == '\0') {
		return NULL;
	}
	uint32_t n = __atomic_load_n(&g_iommu_domain_n, __ATOMIC_ACQUIRE);
	for (uint32_t i = 0; i < n; i++) {
		if (strcmp(g_iommu_domains[i].name, name) == 0) {
			return &g_iommu_domains[i];
		}
	}
	return NULL;
}

nami_iommu_domain_t *
nami_iommu_find_by_pa(uint64_t ctrl_pa)
{
	if (ctrl_pa == 0) {
		return NULL;
	}
	uint32_t n = __atomic_load_n(&g_iommu_domain_n, __ATOMIC_ACQUIRE);
	for (uint32_t i = 0; i < n; i++) {
		if (g_iommu_domains[i].ctrl_pa == ctrl_pa) {
			return &g_iommu_domains[i];
		}
	}
	return NULL;
}

nami_iommu_domain_t *
nami_iommu_find_by_phandle(uint32_t fdt_phandle)
{
	uint32_t n = __atomic_load_n(&g_iommu_domain_n, __ATOMIC_ACQUIRE);
	for (uint32_t i = 0; i < n; i++) {
		if (g_iommu_domains[i].fdt_phandle == fdt_phandle) {
			return &g_iommu_domains[i];
		}
	}
	return NULL;
}

const char *
nami_iommu_domain_name(nami_iommu_domain_t *dom)
{
	if (dom == NULL) {
		return NULL;
	}
	return dom->name;
}

/* ---- Domain lifecycle ---- */

int
nami_iommu_enable(nami_iommu_domain_t *dom)
{
	if (dom == NULL || dom->ops == NULL) {
		iommu_warn_none_once("enable");
		return ENODEV;
	}
	if (dom->ops->enable == NULL) {
		return ENOTSUP;
	}
	return dom->ops->enable(dom->ctx);
}

int
nami_iommu_disable(nami_iommu_domain_t *dom)
{
	if (dom == NULL || dom->ops == NULL) {
		return ENODEV;
	}
	if (dom->ops->disable == NULL) {
		return ENOTSUP;
	}
	return dom->ops->disable(dom->ctx);
}

bool
nami_iommu_active(nami_iommu_domain_t *dom)
{
	if (dom == NULL || dom->ops == NULL || dom->ops->active == NULL) {
		return false;
	}
	return dom->ops->active(dom->ctx);
}

int
nami_iommu_attach(nami_iommu_domain_t *dom, const struct nami_iommu_attach_cfg *cfg)
{
	if (dom == NULL || dom->ops == NULL) {
		iommu_warn_none_once("attach");
		return ENODEV;
	}
	if (dom->ops->attach == NULL) {
		return ENOTSUP;
	}
	if (cfg == NULL) {
		return EINVAL;
	}
	return dom->ops->attach(dom->ctx, cfg);
}

void
nami_iommu_detach(nami_iommu_domain_t *dom)
{
	if (dom == NULL || dom->ops == NULL || dom->ops->detach == NULL) {
		return;
	}
	dom->ops->detach(dom->ctx);
}

void
nami_iommu_reset(nami_iommu_domain_t *dom, const char *reason)
{
	if (dom == NULL || dom->ops == NULL || dom->ops->reset == NULL) {
		return;
	}
	dom->ops->reset(dom->ctx, reason);
}

/* ---- Dynamic IOVA mapping ---- */

int
nami_iommu_alloc_map(nami_iommu_domain_t *dom, uint64_t size, uint64_t fixed_iova,
    uint32_t prot, void **kva_out, uint64_t *iova_out, uint64_t *mapped_len_out)
{
	if (dom == NULL || dom->ops == NULL) {
		iommu_warn_none_once("alloc_map");
		return ENODEV;
	}
	if (dom->ops->alloc_map == NULL) {
		return ENOTSUP;
	}
	if (size == 0 || iova_out == NULL) {
		return EINVAL;
	}
	return dom->ops->alloc_map(dom->ctx, size, fixed_iova, prot, kva_out, iova_out, mapped_len_out);
}

int
nami_iommu_map_surface(nami_iommu_domain_t *dom, uint32_t surf_id, uint64_t fixed_iova,
    uint32_t prot, uint64_t *iova_out, uint64_t *mapped_len_out,
    struct nami_iommu_surface_info *info_out)
{
	if (dom == NULL || dom->ops == NULL) {
		iommu_warn_none_once("map_surface");
		return ENODEV;
	}
	if (dom->ops->map_surface == NULL) {
		return ENOTSUP;
	}
	if (surf_id == 0 || iova_out == NULL) {
		return EINVAL;
	}
	return dom->ops->map_surface(dom->ctx, surf_id, fixed_iova, prot, iova_out, mapped_len_out, info_out);
}

int
nami_iommu_map_phys(nami_iommu_domain_t *dom, uint64_t pa, uint64_t len,
    uint64_t fixed_iova, uint32_t prot, uint64_t *iova_out)
{
	if (dom == NULL || dom->ops == NULL) {
		iommu_warn_none_once("map_phys");
		return ENODEV;
	}
	if (dom->ops->map_phys == NULL) {
		return ENOTSUP;
	}
	if (len == 0 || iova_out == NULL) {
		return EINVAL;
	}
	return dom->ops->map_phys(dom->ctx, pa, len, fixed_iova, prot, iova_out);
}

int
nami_iommu_map_pin(nami_iommu_domain_t *dom, void *dma_pin, uint64_t len,
    uint64_t fixed_iova, uint32_t prot, uint64_t *iova_out)
{
	if (dom == NULL || dom->ops == NULL) {
		iommu_warn_none_once("map_pin");
		return ENODEV;
	}
	if (dom->ops->map_pin == NULL) {
		return ENOTSUP;
	}
	if (dma_pin == NULL || len == 0 || iova_out == NULL) {
		return EINVAL;
	}
	return dom->ops->map_pin(dom->ctx, dma_pin, len, fixed_iova, prot, iova_out);
}

int
nami_iommu_unmap(nami_iommu_domain_t *dom, uint64_t iova)
{
	if (dom == NULL || dom->ops == NULL) {
		return ENODEV;
	}
	if (dom->ops->unmap == NULL) {
		return ENOTSUP;
	}
	return dom->ops->unmap(dom->ctx, iova);
}

int
nami_iommu_sync(nami_iommu_domain_t *dom, uint64_t iova, uint64_t off,
    uint64_t len, uint32_t sync_op)
{
	if (dom == NULL || dom->ops == NULL) {
		return ENODEV;
	}
	if (dom->ops->sync == NULL) {
		return ENOTSUP;
	}
	if (sync_op != NAMI_IOMMU_SYNC_TO_DEVICE && sync_op != NAMI_IOMMU_SYNC_FROM_DEVICE) {
		return EINVAL;
	}
	return dom->ops->sync(dom->ctx, iova, off, len, sync_op);
}

/* ---- Cached-slot surface mapping (lock-free core fast path) ---- */

int
nami_iommu_acquire_surface(nami_iommu_domain_t *dom, uint32_t surf_id, uint64_t mem_key,
    uint32_t prot, uint64_t *iova_out, int *slot_out)
{
	if (dom == NULL || dom->ops == NULL) {
		iommu_warn_none_once("acquire_surface");
		return ENODEV;
	}
	if (dom->ops->acquire_surface == NULL) {
		return ENOTSUP;
	}
	if (iova_out == NULL || slot_out == NULL) {
		return EINVAL;
	}
	return dom->ops->acquire_surface(dom->ctx, surf_id, mem_key, prot, iova_out, slot_out);
}

void
nami_iommu_release_slot(nami_iommu_domain_t *dom, int slot)
{
	if (dom == NULL || dom->ops == NULL || dom->ops->release_slot == NULL) {
		return;
	}
	dom->ops->release_slot(dom->ctx, slot);
}

void
nami_iommu_reap(nami_iommu_domain_t *dom, bool all_idle)
{
	if (dom == NULL || dom->ops == NULL || dom->ops->reap == NULL) {
		return;
	}
	dom->ops->reap(dom->ctx, all_idle);
}

/* ---- Diagnostics & fault telemetry ---- */

int
nami_iommu_get_status(nami_iommu_domain_t *dom, struct nami_iommu_status *out)
{
	if (out == NULL) {
		return EINVAL;
	}
	memset(out, 0, sizeof(*out));
	if (dom == NULL || dom->ops == NULL) {
		return ENODEV;
	}
	if (dom->ops->get_status == NULL) {
		out->active = nami_iommu_active(dom);
		return ENOTSUP;
	}
	return dom->ops->get_status(dom->ctx, out);
}

uint32_t
nami_iommu_faults(nami_iommu_domain_t *dom)
{
	struct nami_iommu_status st;
	if (nami_iommu_get_status(dom, &st) != 0) {
		return 0u;
	}
	return st.faults;
}

void
nami_iommu_log_status(nami_iommu_domain_t *dom)
{
	if (dom == NULL || dom->ops == NULL || dom->ops->log_status == NULL) {
		return;
	}
	dom->ops->log_status(dom->ctx);
}

#ifndef KERNEL
void
nami_iommu_reset_for_test(void)
{
	memset(g_iommu_domains, 0, sizeof(g_iommu_domains));
	g_iommu_domain_n = 0;
	memset(g_iommu_by_kind, 0, sizeof(g_iommu_by_kind));
	g_iommu_warned_none = false;
}
#endif

#endif /* !KERNEL || ARM64_BOARD_CONFIG_NAMI */
