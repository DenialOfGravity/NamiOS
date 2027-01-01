/*
 * nami_adc.h — Vendor-neutral PMIC / SoC ADC broker in core/ (SYS-79e).
 *
 * Decouples battery, thermal, and charger consumers from vendor-specific
 * ADC controllers (Qualcomm SPMI ADC5/VADC/RRADC, Exynos/Tensor S2MPG ADC,
 * MediaTek AUXADC).
 *
 * Strictly additive in KPI ABI v2. Dual-compiles in XNU (KERNEL, C11 & C++20)
 * and standalone host unit tests (!KERNEL).
 */
#ifndef _NAMI_ADC_H_
#define _NAMI_ADC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "nami_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_ADC_OPS_ABI_VERSION 1u

typedef struct nami_adc nami_adc_t;

/*
 * Vendor-neutral ADC provider operations table.
 * At least one of `read_mv`, `read_temp_mc`, or `read_raw` must be non-NULL.
 */
struct nami_adc_ops {
	NAMI_ABI_HEADER;
	const char *name;
	int (*read_mv)(void *ctx, uint32_t chan, int32_t *mv_out);
	int (*read_temp_mc)(void *ctx, uint32_t chan, int32_t *mc_out);
	int (*read_raw)(void *ctx, uint32_t chan, int32_t *raw_out);
};

int         nami_adc_register(const struct nami_adc_ops *ops, void *ctx, uint32_t fdt_phandle);
nami_adc_t *nami_adc_find_by_phandle(uint32_t fdt_phandle);
nami_adc_t *nami_adc_find_by_name(const char *name);
nami_adc_t *nami_adc_default(void);
const char *nami_adc_name(const nami_adc_t *adc);
int         nami_adc_read_mv(nami_adc_t *adc, uint32_t chan, int32_t *mv_out);
int         nami_adc_read_temp_mc(nami_adc_t *adc, uint32_t chan, int32_t *mc_out);
int         nami_adc_read_raw(nami_adc_t *adc, uint32_t chan, int32_t *raw_out);

#ifndef KERNEL
void nami_adc_reset_for_test(void);
#endif

#ifdef __cplusplus
}
#endif

#endif /* !_NAMI_ADC_H_ */
