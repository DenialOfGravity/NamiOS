/*
 * NamiOS GPU surface coherency & pool hot-path interface (SYS-12 step 6).
 *
 * Used by general iokit/SweetSurface{,Coh}.cpp; registered once at boot by
 * qcom/sweet_gpu.c. Single acquire pointer read, no locks or lookups.
 */
#ifndef _NAMI_GPU_H_
#define _NAMI_GPU_H_

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <sys/errno.h>

#ifdef __cplusplus
extern "C" {
#endif

struct nami_gpu_surface_ops {
	bool     (*fence_done)(uint32_t fence);
	int      (*wait_fence_ns)(uint32_t fence, uint64_t timeout_ns);
	unsigned (*submit_ring)(void);
	int      (*pool_alloc)(uint64_t bytes, uint64_t *pa);
	void     (*prewake)(int why);
};

extern const struct nami_gpu_surface_ops *nami_gpu_surf_ops_ptr;

void nami_gpu_surface_register(const struct nami_gpu_surface_ops *ops);

static inline bool
nami_gpu_fence_done(uint32_t fence)
{
	const struct nami_gpu_surface_ops *ops = __atomic_load_n(&nami_gpu_surf_ops_ptr, __ATOMIC_ACQUIRE);
	return (ops != NULL && ops->fence_done != NULL) ? ops->fence_done(fence) : true;
}

static inline int
nami_gpu_wait_fence_ns(uint32_t fence, uint64_t timeout_ns)
{
	const struct nami_gpu_surface_ops *ops = __atomic_load_n(&nami_gpu_surf_ops_ptr, __ATOMIC_ACQUIRE);
	return (ops != NULL && ops->wait_fence_ns != NULL) ? ops->wait_fence_ns(fence, timeout_ns) : 0;
}

static inline unsigned
nami_gpu_submit_ring(void)
{
	const struct nami_gpu_surface_ops *ops = __atomic_load_n(&nami_gpu_surf_ops_ptr, __ATOMIC_ACQUIRE);
	return (ops != NULL && ops->submit_ring != NULL) ? ops->submit_ring() : 0;
}

static inline int
nami_gpu_pool_alloc(uint64_t bytes, uint64_t *pa)
{
	const struct nami_gpu_surface_ops *ops = __atomic_load_n(&nami_gpu_surf_ops_ptr, __ATOMIC_ACQUIRE);
	if (ops == NULL || ops->pool_alloc == NULL) {
		if (pa != NULL) {
			*pa = 0;
		}
		return ENODEV;
	}
	return ops->pool_alloc(bytes, pa);
}

static inline void
nami_gpu_prewake(int why)
{
	const struct nami_gpu_surface_ops *ops = __atomic_load_n(&nami_gpu_surf_ops_ptr, __ATOMIC_ACQUIRE);
	if (ops != NULL && ops->prewake != NULL) {
		ops->prewake(why);
	}
}

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_GPU_H_ */
