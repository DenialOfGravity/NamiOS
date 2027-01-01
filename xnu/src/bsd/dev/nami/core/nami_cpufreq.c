/*
 * NamiOS cpufreq hot-path registry and generic sleep-on-AC policy switch
 * (SYS-12 step 5).
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <libkern/libkern.h>
#include <kern/clock.h>
#include "nami_sysctl.h"
#include "nami_cpufreq.h"

const struct nami_cpufreq_ops *nami_cpufreq_ops_ptr;

const struct nami_cpufreq_ops *
nami_cpufreq_ops_get(void)
{
	return __atomic_load_n(&nami_cpufreq_ops_ptr, __ATOMIC_ACQUIRE);
}

int
nami_cpufreq_register(const struct nami_cpufreq_ops *ops)
{
	ops = NAMI_ABI_ADOPT("nami_cpufreq_ops", ops, NAMI_CPUFREQ_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	__atomic_store_n(&nami_cpufreq_ops_ptr, ops, __ATOMIC_RELEASE);
	return 0;
}

/* PWR-20: IOPMrootDomain.cpp and sweet_power.c read these; a change re-evaluates sleep policy at once. */
volatile int sweet_sleep_on_ac;
volatile uint64_t sweet_sleep_on_ac_end;        /* ml_get_hwclock() at which a timed one ends; 0 = none */
extern uint64_t ml_get_hwclock(void);
extern void sweet_pm_ac_eval(void);

static int
sysctl_sweet_sleep_on_ac SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int val = sweet_sleep_on_ac, changed = 0;
	int err = sysctl_io_number(req, val, sizeof(val), &val, &changed);
	if (err || !changed) {
		return err;
	}
	if (val < 0 || val > 86400) {
		return EINVAL;
	}
	uint64_t t = 0;
	nanoseconds_to_absolutetime((uint64_t)val * NSEC_PER_SEC, &t);
	sweet_sleep_on_ac_end = val > 1 ? ml_get_hwclock() + t : 0;
	sweet_sleep_on_ac = val;
	sweet_pm_ac_eval();
	return 0;
}
SYSCTL_PROC(_nami_sched, OID_AUTO, sleep_on_ac, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_sleep_on_ac, "I",
    "PWR-20: AP system sleep with a cable supplying power, for tests: 0 (default) = no, N > 1 = for N s (wakes itself), 1 = until reset");

#endif /* ARM64_BOARD_CONFIG_NAMI */
