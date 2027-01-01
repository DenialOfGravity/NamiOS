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
#include "nami_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_CPUFREQ_OPS_ABI_VERSION 1u

struct nami_cpufreq_ops {
	NAMI_ABI_HEADER;
	uint32_t (*cur_khz)(unsigned dom);
	void     (*kick)(void);
	unsigned (*ndom)(void);
	int      (*cpu_dom)(unsigned cpu);
	void     (*boost)(int why);
	/* Appended in SYS-69 (ABI v1 backwards-compatible: older providers zero-filled). */
	int      (*bcl_cap)(unsigned dom, uint32_t max_khz);
};

extern const struct nami_cpufreq_ops *nami_cpufreq_ops_ptr;

int nami_cpufreq_register(const struct nami_cpufreq_ops *ops);

static inline uint32_t
nami_cpufreq_cur_khz(unsigned dom)
{
	const struct nami_cpufreq_ops *ops = __atomic_load_n(&nami_cpufreq_ops_ptr, __ATOMIC_ACQUIRE);
	if (ops == NULL || ops->cur_khz == NULL) {
		return 0;
	}
	return ops->cur_khz(dom);
}

static inline void
nami_cpufreq_kick(void)
{
	const struct nami_cpufreq_ops *ops = __atomic_load_n(&nami_cpufreq_ops_ptr, __ATOMIC_ACQUIRE);
	if (ops != NULL && ops->kick != NULL) {
		ops->kick();
	}
}

static inline unsigned
nami_cpufreq_ndom(void)
{
	const struct nami_cpufreq_ops *ops = __atomic_load_n(&nami_cpufreq_ops_ptr, __ATOMIC_ACQUIRE);
	if (ops == NULL || ops->ndom == NULL) {
		return 0;
	}
	return ops->ndom();
}

static inline int
nami_cpufreq_cpu_dom(unsigned cpu)
{
	const struct nami_cpufreq_ops *ops = __atomic_load_n(&nami_cpufreq_ops_ptr, __ATOMIC_ACQUIRE);
	if (ops == NULL || ops->cpu_dom == NULL) {
		return -1;
	}
	return ops->cpu_dom(cpu);
}

static inline void
nami_cpufreq_boost(int why)
{
	const struct nami_cpufreq_ops *ops = __atomic_load_n(&nami_cpufreq_ops_ptr, __ATOMIC_ACQUIRE);
	if (ops != NULL && ops->boost != NULL) {
		ops->boost(why);
	}
}

static inline int
nami_cpufreq_bcl_cap(unsigned dom, uint32_t max_khz)
{
	const struct nami_cpufreq_ops *ops = __atomic_load_n(&nami_cpufreq_ops_ptr, __ATOMIC_ACQUIRE);
	if (ops == NULL || ops->bcl_cap == NULL) {
		return -1;
	}
	return ops->bcl_cap(dom, max_khz);
}

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_CPUFREQ_H_ */
