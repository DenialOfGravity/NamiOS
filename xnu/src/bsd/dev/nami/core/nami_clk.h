/*
 * nami_clk.h — Vendor-neutral clock controller broker in core/ (SYS-70).
 *
 * Decouples peripheral and IP-block drivers from vendor clock controllers
 * (Qualcomm GCC/CAMCC/DISPCC/GPUCC, Samsung Exynos CMU, MediaTek CCF).
 * Clock controllers register versioned `struct nami_clk_ops` tables keyed by
 * FDT phandle and/or MMIO base PA; consumers acquire opaque `nami_clk_t *`
 * handles and never import SoC-private clock symbols.
 *
 * Pure C99/C11/C++20 header with zero XNU-private dependencies.
 */
#ifndef _NAMI_CLK_H_
#define _NAMI_CLK_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "nami_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_CLK_OPS_ABI_VERSION 1u

typedef struct nami_clk nami_clk_t;

struct nami_clk_ops {
	NAMI_ABI_HEADER;
	const char *name;
	void     *(*get)(void *ctx, uint32_t clk_id, const char *clk_name);
	void      (*put)(void *ctx, void *clk_priv);                        /* optional */
	int       (*enable)(void *ctx, void *clk_priv);
	int       (*disable)(void *ctx, void *clk_priv);                    /* optional */
	bool      (*is_enabled)(void *ctx, void *clk_priv);                 /* optional */
	int       (*set_rate)(void *ctx, void *clk_priv, uint64_t hz);      /* optional */
	uint64_t  (*get_rate)(void *ctx, void *clk_priv);                   /* optional */
	int       (*reset)(void *ctx, void *clk_priv, bool assert_reset);   /* optional */
};

int         nami_clk_register(const struct nami_clk_ops *ops);
int         nami_clk_register_provider(const struct nami_clk_ops *ops, void *ctx,
                uint32_t fdt_phandle);
int         nami_clk_register_controller(const struct nami_clk_ops *ops, void *ctx,
                uint64_t ctrl_pa, uint32_t fdt_phandle);
nami_clk_t *nami_clk_get(uint32_t ctrl_phandle, uint32_t clk_id);
nami_clk_t *nami_clk_get_by_pa(uint64_t ctrl_pa, uint32_t clk_id);
nami_clk_t *nami_clk_get_by_name(const char *clk_name);
void        nami_clk_put(nami_clk_t *clk);
int         nami_clk_enable(nami_clk_t *clk);
int         nami_clk_disable(nami_clk_t *clk);
bool        nami_clk_is_enabled(nami_clk_t *clk);
int         nami_clk_set_rate(nami_clk_t *clk, uint64_t hz);
uint64_t    nami_clk_get_rate(nami_clk_t *clk);
int         nami_clk_reset(nami_clk_t *clk, bool assert_reset);

#ifndef KERNEL
void nami_clk_reset_for_test(void);
#endif

#ifdef __cplusplus
}
#endif

#endif /* !_NAMI_CLK_H_ */
