/*
 * NamiOS CPU PMU hot-path registry (SYS-12 step 5).
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <sys/errno.h>
#include <libkern/libkern.h>
#include "nami_pmu.h"

volatile int nami_pmu_active;
const struct nami_pmu_ops *_Atomic nami_pmu_ops_ptr;

void
nami_pmu_set_active(int v)
{
	__atomic_store_n(&nami_pmu_active, v, __ATOMIC_RELEASE);
}

int
nami_pmu_is_active(void)
{
	return __atomic_load_n(&nami_pmu_active, __ATOMIC_ACQUIRE);
}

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
