/*
 * NamiOS cpufreq hot-path interface (SYS-12 step 5).
 *
 * osfmk/platform/nami/sweet_clpc.c reads the current frequency and kicks the
 * governor via a single acquire pointer read with no lock or lookup.
 */
#ifndef _NAMI_CPUFREQ_H_
#define _NAMI_CPUFREQ_H_

#include <stddef.h>
#include <stdint.h>
#include <os/atomic_private.h>

struct nami_cpufreq_ops {
	uint32_t (*cur_khz)(unsigned dom);
	void     (*kick)(void);
	unsigned (*ndom)(void);
	int      (*cpu_dom)(unsigned cpu);
};

extern const struct nami_cpufreq_ops *_Atomic nami_cpufreq_ops_ptr;

void nami_cpufreq_register(const struct nami_cpufreq_ops *ops);

static inline uint32_t
nami_cpufreq_cur_khz(unsigned dom)
{
	const struct nami_cpufreq_ops *ops = os_atomic_load(&nami_cpufreq_ops_ptr, acquire);
	if (ops == NULL || ops->cur_khz == NULL) {
		return 0;
	}
	return ops->cur_khz(dom);
}

static inline void
nami_cpufreq_kick(void)
{
	const struct nami_cpufreq_ops *ops = os_atomic_load(&nami_cpufreq_ops_ptr, acquire);
	if (ops != NULL && ops->kick != NULL) {
		ops->kick();
	}
}

static inline unsigned
nami_cpufreq_ndom(void)
{
	const struct nami_cpufreq_ops *ops = os_atomic_load(&nami_cpufreq_ops_ptr, acquire);
	if (ops == NULL || ops->ndom == NULL) {
		return 0;
	}
	return ops->ndom();
}

static inline int
nami_cpufreq_cpu_dom(unsigned cpu)
{
	const struct nami_cpufreq_ops *ops = os_atomic_load(&nami_cpufreq_ops_ptr, acquire);
	if (ops == NULL || ops->cpu_dom == NULL) {
		return -1;
	}
	return ops->cpu_dom(cpu);
}

#endif /* _NAMI_CPUFREQ_H_ */
