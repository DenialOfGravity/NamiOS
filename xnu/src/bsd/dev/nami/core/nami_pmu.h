/*
 * NamiOS CPU PMU hot-path interface (SYS-12 step 5).
 *
 * Hot paths (osfmk/arm64/pcb.c on every context switch, sweet_power.c on idle)
 * test the plain volatile nami_pmu_active flag first; only when profiling is
 * enabled do they do a single acquire pointer read with no lock or lookup.
 */
#ifndef _NAMI_PMU_H_
#define _NAMI_PMU_H_

#include <stddef.h>
#include <os/atomic_private.h>

struct nami_pmu_ops {
	void (*on_switch)(int old_pid);
	void (*on_idle)(void);
	void (*on_resume)(void);
};

extern volatile int nami_pmu_active;
extern const struct nami_pmu_ops *_Atomic nami_pmu_ops_ptr;

void nami_pmu_register(const struct nami_pmu_ops *ops);

static inline void
nami_pmu_set_active(int v)
{
	nami_pmu_active = v;
}

static inline void
nami_pmu_switch(int old_pid)
{
	const struct nami_pmu_ops *ops = os_atomic_load(&nami_pmu_ops_ptr, acquire);
	if (ops != NULL && ops->on_switch != NULL) {
		ops->on_switch(old_pid);
	}
}

static inline void
nami_pmu_idle(void)
{
	const struct nami_pmu_ops *ops = os_atomic_load(&nami_pmu_ops_ptr, acquire);
	if (ops != NULL && ops->on_idle != NULL) {
		ops->on_idle();
	}
}

static inline void
nami_pmu_resume(void)
{
	const struct nami_pmu_ops *ops = os_atomic_load(&nami_pmu_ops_ptr, acquire);
	if (ops != NULL && ops->on_resume != NULL) {
		ops->on_resume();
	}
}

#endif /* _NAMI_PMU_H_ */
