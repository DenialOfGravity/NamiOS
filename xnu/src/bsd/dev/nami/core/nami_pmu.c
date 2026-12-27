/*
 * NamiOS CPU PMU hot-path registry (SYS-12 step 5).
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include "nami_pmu.h"

volatile int nami_pmu_active;
const struct nami_pmu_ops *_Atomic nami_pmu_ops_ptr;

void
nami_pmu_register(const struct nami_pmu_ops *ops)
{
	os_atomic_store(&nami_pmu_ops_ptr, ops, release);
}

#endif /* ARM64_BOARD_CONFIG_NAMI */
