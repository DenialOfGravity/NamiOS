/*
 * NamiOS GPU surface coherency & pool registry (SYS-12 step 6).
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include "nami_gpu.h"

const struct nami_gpu_surface_ops *nami_gpu_surf_ops_ptr;

void
nami_gpu_surface_register(const struct nami_gpu_surface_ops *ops)
{
	__atomic_store_n(&nami_gpu_surf_ops_ptr, ops, __ATOMIC_RELEASE);
}

#endif /* ARM64_BOARD_CONFIG_NAMI */
