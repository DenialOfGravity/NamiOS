/*
 * NamiOS thermal sensor interface (SYS-69).
 *
 * Decouples peripheral drivers (e.g. periph/nami_torch.c fallback thermal cutoff)
 * from vendor SoC thermal drivers (e.g. qcom/nami_thermal.c) through a versioned
 * ops table in core/.
 */
#ifndef _NAMI_THERMAL_H_
#define _NAMI_THERMAL_H_

#include <stdint.h>
#include "nami_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_THERMAL_OPS_ABI_VERSION 1u
#define NAMI_THERMAL_TEMP_NONE       (-9999) /* No valid temperature reading (deci-degC) */

struct nami_thermal_ops {
	NAMI_ABI_HEADER;
	/* Return camera/SoC fallback cutoff temperature in deci-degC, or NAMI_THERMAL_TEMP_NONE. */
	int (*torch_dc)(void);
};

int nami_thermal_register(const struct nami_thermal_ops *ops);
int nami_thermal_torch_dc(void);

#ifdef __cplusplus
}
#endif

#endif /* !_NAMI_THERMAL_H_ */
