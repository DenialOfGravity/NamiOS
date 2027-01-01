/*
 * nami_regmap.c — Bus-agnostic register map broker in core/ (SYS-79e).
 *
 * Dual-compiles in XNU (KERNEL) and standalone host unit tests (!KERNEL).
 * Supports up to 32 multi-instance regmap providers keyed by FDT phandle
 * and/or canonical instance name, with optional bulk/update_bits fallbacks.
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

#include "nami_regmap.h"

#define NAMI_REGMAP_MAX_PROVIDERS 32u
#define NAMI_REGMAP_NAME_MAX      48u

#ifdef KERNEL
static LCK_GRP_DECLARE(nami_regmap_lck_grp, "nami_regmap");
static LCK_MTX_DECLARE(nami_regmap_mtx, &nami_regmap_lck_grp);
#define REGMAP_LOCK()   lck_mtx_lock(&nami_regmap_mtx)
#define REGMAP_UNLOCK() lck_mtx_unlock(&nami_regmap_mtx)
#else
#define REGMAP_LOCK()   ((void)0)
#define REGMAP_UNLOCK() ((void)0)
#endif

struct nami_regmap {
	const struct nami_regmap_ops *ops;
	void                         *ctx;
	uint32_t                      fdt_phandle;
	char                          name[NAMI_REGMAP_NAME_MAX];
};

static struct nami_regmap  g_regmaps[NAMI_REGMAP_MAX_PROVIDERS];
static uint32_t            g_regmap_n;
static nami_regmap_t      *g_regmap_default;

static bool
regmap_bits_valid(uint32_t bits)
{
	return bits == 0u || bits == 8u || bits == 16u || bits == 32u;
}

static size_t
regmap_val_bytes(const struct nami_regmap_ops *ops)
{
	if (ops->val_bits == 32u) {
		return 4u;
	}
	if (ops->val_bits == 16u) {
		return 2u;
	}
	return 1u;
}

static int
regmap_register_adopted(const struct nami_regmap_ops *ops, void *ctx,
    uint32_t fdt_phandle, const char *instance_name)
{
	if (ops->read == NULL || !regmap_bits_valid(ops->reg_bits) ||
	    !regmap_bits_valid(ops->val_bits)) {
		return EINVAL;
	}
	const char *eff_name = (instance_name != NULL && instance_name[0] != '\0')
	    ? instance_name
	    : ((ops->name != NULL && ops->name[0] != '\0') ? ops->name : "");

	REGMAP_LOCK();
	uint32_t n = g_regmap_n;
	for (uint32_t i = 0; i < n; i++) {
		if (g_regmaps[i].ops == ops &&
		    g_regmaps[i].ctx == ctx &&
		    g_regmaps[i].fdt_phandle == fdt_phandle &&
		    strcmp(g_regmaps[i].name, eff_name) == 0) {
			REGMAP_UNLOCK();
			return 0;
		}
	}
	if (n >= NAMI_REGMAP_MAX_PROVIDERS) {
		REGMAP_UNLOCK();
		return ENOSPC;
	}
	g_regmaps[n].ops = ops;
	g_regmaps[n].ctx = ctx;
	g_regmaps[n].fdt_phandle = fdt_phandle;
	if (eff_name[0] != '\0') {
		snprintf(g_regmaps[n].name, sizeof(g_regmaps[n].name), "%s", eff_name);
	} else {
		g_regmaps[n].name[0] = '\0';
	}
	__atomic_store_n(&g_regmap_n, n + 1u, __ATOMIC_RELEASE);

	if (__atomic_load_n(&g_regmap_default, __ATOMIC_ACQUIRE) == NULL) {
		__atomic_store_n(&g_regmap_default, &g_regmaps[n], __ATOMIC_RELEASE);
	}
	REGMAP_UNLOCK();
	return 0;
}

int
nami_regmap_register(const struct nami_regmap_ops *ops, void *ctx, uint32_t fdt_phandle)
{
	ops = NAMI_ABI_ADOPT("nami_regmap_ops", ops, NAMI_REGMAP_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	return regmap_register_adopted(ops, ctx, fdt_phandle, ops->name);
}

int
nami_regmap_register_named(const struct nami_regmap_ops *ops, void *ctx,
    uint32_t fdt_phandle, const char *instance_name)
{
	ops = NAMI_ABI_ADOPT("nami_regmap_ops", ops, NAMI_REGMAP_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	return regmap_register_adopted(ops, ctx, fdt_phandle, instance_name);
}

nami_regmap_t *
nami_regmap_default(void)
{
	return __atomic_load_n(&g_regmap_default, __ATOMIC_ACQUIRE);
}

nami_regmap_t *
nami_regmap_find_by_phandle(uint32_t fdt_phandle)
{
	if (fdt_phandle == 0u) {
		return nami_regmap_default();
	}
	uint32_t n = __atomic_load_n(&g_regmap_n, __ATOMIC_ACQUIRE);
	for (uint32_t i = 0; i < n; i++) {
		if (g_regmaps[i].fdt_phandle == fdt_phandle) {
			return &g_regmaps[i];
		}
	}
	return NULL;
}

nami_regmap_t *
nami_regmap_find_by_name(const char *name)
{
	if (name == NULL || name[0] == '\0') {
		return NULL;
	}
	uint32_t n = __atomic_load_n(&g_regmap_n, __ATOMIC_ACQUIRE);
	for (uint32_t i = 0; i < n; i++) {
		if (strcmp(g_regmaps[i].name, name) == 0) {
			return &g_regmaps[i];
		}
	}
	return NULL;
}

const char *
nami_regmap_name(const nami_regmap_t *rm)
{
	if (rm == NULL) {
		return "none";
	}
	if (rm->name[0] != '\0') {
		return rm->name;
	}
	if (rm->ops != NULL && rm->ops->name != NULL && rm->ops->name[0] != '\0') {
		return rm->ops->name;
	}
	return "unknown";
}

int
nami_regmap_read_flags(nami_regmap_t *rm, uint32_t reg, uint32_t *val_out, uint32_t flags)
{
	if (val_out == NULL) {
		return EINVAL;
	}
	if (rm == NULL || rm->ops == NULL || rm->ops->read == NULL) {
		return ENODEV;
	}
	return rm->ops->read(rm->ctx, reg, val_out, flags);
}

int
nami_regmap_read(nami_regmap_t *rm, uint32_t reg, uint32_t *val_out)
{
	return nami_regmap_read_flags(rm, reg, val_out, 0u);
}

int
nami_regmap_write_flags(nami_regmap_t *rm, uint32_t reg, uint32_t val, uint32_t flags)
{
	if (rm == NULL || rm->ops == NULL) {
		return ENODEV;
	}
	if (rm->ops->write == NULL) {
		return ENOTSUP;
	}
	return rm->ops->write(rm->ctx, reg, val, flags);
}

int
nami_regmap_write(nami_regmap_t *rm, uint32_t reg, uint32_t val)
{
	return nami_regmap_write_flags(rm, reg, val, 0u);
}

int
nami_regmap_update_bits_flags(nami_regmap_t *rm, uint32_t reg, uint32_t mask,
    uint32_t val, uint32_t flags)
{
	if (rm == NULL || rm->ops == NULL) {
		return ENODEV;
	}
	if (rm->ops->update_bits != NULL) {
		return rm->ops->update_bits(rm->ctx, reg, mask, val, flags);
	}
	if (rm->ops->read == NULL || rm->ops->write == NULL) {
		return ENOTSUP;
	}
	bool took_lock = false;
	uint32_t inner_flags = flags;
	if ((flags & NAMI_REGMAP_F_RAW_LOCK) == 0u && rm->ops->lock != NULL) {
		int lerr = rm->ops->lock(rm->ctx);
		if (lerr != 0) {
			return lerr;
		}
		took_lock = true;
		inner_flags |= NAMI_REGMAP_F_RAW_LOCK;
	}
	uint32_t cur = 0;
	int err = rm->ops->read(rm->ctx, reg, &cur, inner_flags);
	if (err == 0) {
		uint32_t next = (cur & ~mask) | (val & mask);
		err = rm->ops->write(rm->ctx, reg, next, inner_flags);
	}
	if (took_lock && rm->ops->unlock != NULL) {
		rm->ops->unlock(rm->ctx);
	}
	return err;
}

int
nami_regmap_update_bits(nami_regmap_t *rm, uint32_t reg, uint32_t mask, uint32_t val)
{
	return nami_regmap_update_bits_flags(rm, reg, mask, val, 0u);
}

int
nami_regmap_bulk_read(nami_regmap_t *rm, uint32_t reg, void *buf, size_t len)
{
	if (rm == NULL || rm->ops == NULL) {
		return ENODEV;
	}
	if (len == 0u) {
		return 0;
	}
	if (buf == NULL) {
		return EINVAL;
	}
	if (rm->ops->bulk_read != NULL) {
		return rm->ops->bulk_read(rm->ctx, reg, buf, len, 0u);
	}
	if (rm->ops->read == NULL) {
		return ENOTSUP;
	}
	size_t step = regmap_val_bytes(rm->ops);
	if ((len % step) != 0u) {
		return EINVAL;
	}
	uint8_t *dst = (uint8_t *)buf;
	for (size_t off = 0; off < len; off += step) {
		uint32_t v = 0;
		int err = rm->ops->read(rm->ctx, reg + (uint32_t)off, &v, 0u);
		if (err != 0) {
			return err;
		}
		if (step == 1u) {
			dst[off] = (uint8_t)v;
		} else if (step == 2u) {
			uint16_t v16 = (uint16_t)v;
			memcpy(dst + off, &v16, sizeof(v16));
		} else {
			memcpy(dst + off, &v, sizeof(v));
		}
	}
	return 0;
}

int
nami_regmap_bulk_write(nami_regmap_t *rm, uint32_t reg, const void *buf, size_t len)
{
	if (rm == NULL || rm->ops == NULL) {
		return ENODEV;
	}
	if (len == 0u) {
		return 0;
	}
	if (buf == NULL) {
		return EINVAL;
	}
	if (rm->ops->bulk_write != NULL) {
		return rm->ops->bulk_write(rm->ctx, reg, buf, len, 0u);
	}
	if (rm->ops->write == NULL) {
		return ENOTSUP;
	}
	size_t step = regmap_val_bytes(rm->ops);
	if ((len % step) != 0u) {
		return EINVAL;
	}
	const uint8_t *src = (const uint8_t *)buf;
	for (size_t off = 0; off < len; off += step) {
		uint32_t v = 0;
		if (step == 1u) {
			v = src[off];
		} else if (step == 2u) {
			uint16_t v16 = 0;
			memcpy(&v16, src + off, sizeof(v16));
			v = v16;
		} else {
			memcpy(&v, src + off, sizeof(v));
		}
		int err = rm->ops->write(rm->ctx, reg + (uint32_t)off, v, 0u);
		if (err != 0) {
			return err;
		}
	}
	return 0;
}

int
nami_regmap_lock(nami_regmap_t *rm)
{
	if (rm == NULL || rm->ops == NULL) {
		return ENODEV;
	}
	if (rm->ops->lock == NULL) {
		return 0;
	}
	return rm->ops->lock(rm->ctx);
}

void
nami_regmap_unlock(nami_regmap_t *rm)
{
	if (rm == NULL || rm->ops == NULL || rm->ops->unlock == NULL) {
		return;
	}
	rm->ops->unlock(rm->ctx);
}

int
nami_regmap_allow_range(nami_regmap_t *rm, uint32_t start_reg, uint32_t end_reg, uint32_t perms)
{
	if (rm == NULL || rm->ops == NULL) {
		return ENODEV;
	}
	if (start_reg > end_reg || perms == 0u) {
		return EINVAL;
	}
	if (rm->ops->allow_range == NULL) {
		return 0;
	}
	return rm->ops->allow_range(rm->ctx, start_reg, end_reg, perms);
}

bool
nami_regmap_write_allowed(nami_regmap_t *rm)
{
	if (rm == NULL || rm->ops == NULL) {
		return false;
	}
	if (rm->ops->write_allowed == NULL) {
		return rm->ops->write != NULL;
	}
	return rm->ops->write_allowed(rm->ctx);
}

int
nami_regmap_set_write_allowed(nami_regmap_t *rm, bool allow)
{
	if (rm == NULL || rm->ops == NULL) {
		return ENODEV;
	}
	if (rm->ops->set_write_allowed == NULL) {
		return 0;
	}
	return rm->ops->set_write_allowed(rm->ctx, allow);
}

#ifndef KERNEL
void
nami_regmap_reset_for_test(void)
{
	memset(g_regmaps, 0, sizeof(g_regmaps));
	g_regmap_n = 0;
	g_regmap_default = NULL;
}
#endif

#endif /* !KERNEL || ARM64_BOARD_CONFIG_NAMI */
