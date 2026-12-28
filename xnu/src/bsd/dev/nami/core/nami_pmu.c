/*
 * NamiOS CPU PMU hot-path registry (SYS-12 step 5).
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <sys/errno.h>
#include <libkern/libkern.h>
#include "nami_pmu.h"

volatile int nami_pmu_active;
const struct nami_pmu_ops *_Atomic nami_pmu_ops_ptr;

int
nami_pmu_register(const struct nami_pmu_ops *ops)
{
	ops = NAMI_ABI_ADOPT("nami_pmu_ops", ops, NAMI_PMU_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	os_atomic_store(&nami_pmu_ops_ptr, ops, release);
	return 0;
}

#endif /* ARM64_BOARD_CONFIG_NAMI */
