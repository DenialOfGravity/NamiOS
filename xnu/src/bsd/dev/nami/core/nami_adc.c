/*
 * nami_adc.c — Vendor-neutral PMIC / SoC ADC broker in core/ (SYS-79e).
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
#else
#include <errno.h>
#include <stdio.h>
#include <string.h>
#endif

#include "nami_adc.h"

#define NAMI_ADC_MAX_PROVIDERS 32u

#ifdef KERNEL
static LCK_GRP_DECLARE(nami_adc_lck_grp, "nami_adc");
static LCK_MTX_DECLARE(nami_adc_mtx, &nami_adc_lck_grp);
#define ADC_LOCK()   lck_mtx_lock(&nami_adc_mtx)
#define ADC_UNLOCK() lck_mtx_unlock(&nami_adc_mtx)
#else
#define ADC_LOCK()   ((void)0)
#define ADC_UNLOCK() ((void)0)
#endif

struct nami_adc {
	const struct nami_adc_ops *ops;
	void                      *ctx;
	uint32_t                   fdt_phandle;
};

static struct nami_adc  g_adcs[NAMI_ADC_MAX_PROVIDERS];
static uint32_t         g_adc_n;
static nami_adc_t      *g_adc_default;

int
nami_adc_register(const struct nami_adc_ops *ops, void *ctx, uint32_t fdt_phandle)
{
	ops = NAMI_ABI_ADOPT("nami_adc_ops", ops, NAMI_ADC_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	if (ops->read_mv == NULL && ops->read_temp_mc == NULL && ops->read_raw == NULL) {
		return EINVAL;
	}

	ADC_LOCK();
	uint32_t n = g_adc_n;
	for (uint32_t i = 0; i < n; i++) {
		if (g_adcs[i].ops == ops &&
		    g_adcs[i].ctx == ctx &&
		    g_adcs[i].fdt_phandle == fdt_phandle) {
			ADC_UNLOCK();
			return 0;
		}
	}
	if (n >= NAMI_ADC_MAX_PROVIDERS) {
		ADC_UNLOCK();
		return ENOSPC;
	}
	g_adcs[n].ops = ops;
	g_adcs[n].ctx = ctx;
	g_adcs[n].fdt_phandle = fdt_phandle;
	__atomic_store_n(&g_adc_n, n + 1u, __ATOMIC_RELEASE);

	if (__atomic_load_n(&g_adc_default, __ATOMIC_ACQUIRE) == NULL) {
		__atomic_store_n(&g_adc_default, &g_adcs[n], __ATOMIC_RELEASE);
	}
	ADC_UNLOCK();
	return 0;
}

nami_adc_t *
nami_adc_default(void)
{
	return __atomic_load_n(&g_adc_default, __ATOMIC_ACQUIRE);
}

nami_adc_t *
nami_adc_find_by_phandle(uint32_t fdt_phandle)
{
	if (fdt_phandle == 0u) {
		return nami_adc_default();
	}
	uint32_t n = __atomic_load_n(&g_adc_n, __ATOMIC_ACQUIRE);
	for (uint32_t i = 0; i < n; i++) {
		if (g_adcs[i].fdt_phandle == fdt_phandle) {
			return &g_adcs[i];
		}
	}
	return NULL;
}

nami_adc_t *
nami_adc_find_by_name(const char *name)
{
	if (name == NULL || name[0] == '\0') {
		return NULL;
	}
	uint32_t n = __atomic_load_n(&g_adc_n, __ATOMIC_ACQUIRE);
	for (uint32_t i = 0; i < n; i++) {
		if (g_adcs[i].ops != NULL && g_adcs[i].ops->name != NULL &&
		    strcmp(g_adcs[i].ops->name, name) == 0) {
			return &g_adcs[i];
		}
	}
	return NULL;
}

const char *
nami_adc_name(const nami_adc_t *adc)
{
	if (adc == NULL || adc->ops == NULL || adc->ops->name == NULL || adc->ops->name[0] == '\0') {
		return "none";
	}
	return adc->ops->name;
}

int
nami_adc_read_mv(nami_adc_t *adc, uint32_t chan, int32_t *mv_out)
{
	if (mv_out == NULL) {
		return EINVAL;
	}
	if (adc == NULL || adc->ops == NULL) {
		return ENODEV;
	}
	if (adc->ops->read_mv == NULL) {
		return ENOTSUP;
	}
	return adc->ops->read_mv(adc->ctx, chan, mv_out);
}

int
nami_adc_read_temp_mc(nami_adc_t *adc, uint32_t chan, int32_t *mc_out)
{
	if (mc_out == NULL) {
		return EINVAL;
	}
	if (adc == NULL || adc->ops == NULL) {
		return ENODEV;
	}
	if (adc->ops->read_temp_mc == NULL) {
		return ENOTSUP;
	}
	return adc->ops->read_temp_mc(adc->ctx, chan, mc_out);
}

int
nami_adc_read_raw(nami_adc_t *adc, uint32_t chan, int32_t *raw_out)
{
	if (raw_out == NULL) {
		return EINVAL;
	}
	if (adc == NULL || adc->ops == NULL) {
		return ENODEV;
	}
	if (adc->ops->read_raw == NULL) {
		return ENOTSUP;
	}
	return adc->ops->read_raw(adc->ctx, chan, raw_out);
}

#ifndef KERNEL
void
nami_adc_reset_for_test(void)
{
	memset(g_adcs, 0, sizeof(g_adcs));
	g_adc_n = 0;
	g_adc_default = NULL;
}
#endif

#endif /* !KERNEL || ARM64_BOARD_CONFIG_NAMI */
