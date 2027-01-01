/*
 * nami_pd.h — Vendor-neutral power-domain broker in core/ (SYS-70).
 *
 * Covers SoC power domains and voltage-corner performance levels (Qualcomm
 * GDSC / RPMh ARC, Samsung Exynos/Tensor PMU / ACPM, MediaTek SCPSYS).
 *
 * Pure C99/C11/C++20 header with zero XNU-private dependencies.
 */
#ifndef _NAMI_PD_H_
#define _NAMI_PD_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "nami_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_PD_OPS_ABI_VERSION 1u

typedef struct nami_pd nami_pd_t;

struct nami_pd_ops {
	NAMI_ABI_HEADER;
	const char *name;
	void     *(*get)(void *ctx, uint32_t pd_id, const char *pd_name);
	void      (*put)(void *ctx, void *pd_priv);                         /* optional */
	int       (*power_on)(void *ctx, void *pd_priv);
	int       (*power_off)(void *ctx, void *pd_priv);                   /* optional */
	bool      (*is_on)(void *ctx, void *pd_priv);                       /* optional */
	int       (*set_perf_level)(void *ctx, void *pd_priv, uint32_t lvl);/* optional */
	uint32_t  (*get_perf_level)(void *ctx, void *pd_priv);              /* optional */
};

int        nami_pd_register(const struct nami_pd_ops *ops);
int        nami_pd_register_provider(const struct nami_pd_ops *ops, void *ctx,
               uint32_t fdt_phandle);
int        nami_pd_register_controller(const struct nami_pd_ops *ops, void *ctx,
               uint64_t ctrl_pa, uint32_t fdt_phandle);
nami_pd_t *nami_pd_get(uint32_t ctrl_phandle, uint32_t pd_id);
nami_pd_t *nami_pd_get_by_pa(uint64_t ctrl_pa, uint32_t pd_id);
nami_pd_t *nami_pd_get_by_name(const char *pd_name);
void       nami_pd_put(nami_pd_t *pd);
int        nami_pd_power_on(nami_pd_t *pd);
int        nami_pd_power_off(nami_pd_t *pd);
bool       nami_pd_is_on(nami_pd_t *pd);
int        nami_pd_set_perf_level(nami_pd_t *pd, uint32_t level);
uint32_t   nami_pd_get_perf_level(nami_pd_t *pd);

#ifndef KERNEL
void nami_pd_reset_for_test(void);
#endif

#ifdef __cplusplus
}
#endif

#endif /* !_NAMI_PD_H_ */
