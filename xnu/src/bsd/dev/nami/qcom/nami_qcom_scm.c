/*
 * nami_qcom_scm.c — Qualcomm TrustZone SCM call serializer & retry loop
 * (KRN-15, moved out of core/nami_pmem.c into qcom/ on top of generic
 * nami_kpi_smccc_call() in SYS-43).
 *
 * Qualcomm TZ returns QCOM_SCM_INTERRUPTED (1) when a non-secure interrupt
 * arrives mid-call, leaving the TZ thread open until resumed with x0 = 1 and
 * the returned x6 handle (ARM_SMCCC_QUIRK_QCOM_A6). Keeping this vendor quirk
 * in qcom/ ensures Exynos/Tensor/MediaTek SMCCC callers never hang when an
 * SMC legitimately returns 1.
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <machine/machine_routines.h>
#include <stdatomic.h>
#include "nami_kpi.h"
#include "nami_log.h"
#include "nami_pmem.h"
#include "nami_startup.h"
#include "nami_qcom_scm.h"

extern boolean_t preemption_enabled(void);

#define QCOM_SCM_INTERRUPTED    1ull
#define QCOM_TZ_SLOW_US         500000ull
#define QCOM_TZ_WAIT_US         20000ull

static nami_kpi_mtx_t qcom_scm_lock;
static struct {
	uint64_t calls, resumes, waited, max_wait_us, max_call_us;
	_Atomic uint64_t unlocked, abandoned;
	uint64_t max_wait_fn, max_wait_for, max_call_fn;
} qcom_scm_stat;
static _Atomic uint64_t qcom_scm_now; /* Function ID currently holding qcom_scm_lock (0 = none) */

static uint64_t
qcom_scm_us(uint64_t since)
{
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time() - since, &ns);
	return ns / NSEC_PER_USEC;
}

/* PAS image calls: few, long, and worth logging before and after. */
static bool
qcom_scm_loud(uint64_t fn)
{
	return (fn & 0x3f00ff00ull) == 0x02000200ull;
}

void
nami_qcom_scm_call(uint64_t x[8])
{
	uint64_t req[8];
	memcpy(req, x, sizeof(req));
	uint64_t fn = req[0], arg = req[2];
	uint64_t resumes = 0, waited = 0, warned = 0, took, t0;
	bool irqs = ml_get_interrupts_enabled();
	nami_kpi_mtx_t mtx = qcom_scm_lock;
	bool locked = irqs && preemption_enabled() && !nami_kpi_panic_active() && mtx != NULL;
	bool gave_up = false;

	if (locked && !nami_kpi_mtx_trylock(mtx)) {
		uint64_t other = atomic_load_explicit(&qcom_scm_now, memory_order_relaxed);

		t0 = mach_absolute_time();
		nami_kpi_mtx_lock(mtx);
		waited = qcom_scm_us(t0);
		qcom_scm_stat.waited++;
		if (waited > qcom_scm_stat.max_wait_us) {
			qcom_scm_stat.max_wait_us = waited;
			qcom_scm_stat.max_wait_fn = fn;
			qcom_scm_stat.max_wait_for = other;
		}
		if (waited >= QCOM_TZ_WAIT_US) {
			printf("SWEET TZ: %llx waited %llu us for %llx\n", fn, waited, other);
		}
	}
	if (locked) {
		atomic_store_explicit(&qcom_scm_now, fn, memory_order_relaxed);
		if (qcom_scm_loud(fn)) {
			printf("SWEET TZ: > %llx(%llx) cpu %d\n", fn, arg, nami_kpi_cpu_number());
			nami_log_kick();
		}
	}

	uint64_t cur[8];
	memcpy(cur, req, sizeof(cur));
	struct nami_smccc_res res;
	int cpu = nami_kpi_cpu_number();
	t0 = mach_absolute_time();
	for (;;) {
		nami_kpi_smccc_call(cur[0], cur[1], cur[2], cur[3],
		    cur[4], cur[5], cur[6], cur[7], NAMI_SMCCC_CONDUIT_SMC, &res);
		if (res.a0 != QCOM_SCM_INTERRUPTED) {
			break;
		}
		took = qcom_scm_us(t0);
		if (!irqs && took >= 2000000ull) {
			gave_up = true;
			break;
		}
		if (took / 1000000ull > warned) {
			warned = took / 1000000ull;
			printf("SWEET TZ: %llx(%llx) cpu %d STILL INTERRUPTED after %llu s, %llu resumes\n",
			    fn, arg, cpu, warned, resumes);
		}
		uint64_t a6 = res.a6;
		memcpy(cur, req, sizeof(cur));
		cur[0] = QCOM_SCM_INTERRUPTED;
		cur[6] = a6;
		resumes++;
	}
	took = qcom_scm_us(t0);

	if (locked) {
		qcom_scm_stat.calls++;
		qcom_scm_stat.resumes += resumes;
		if (took > qcom_scm_stat.max_call_us) {
			qcom_scm_stat.max_call_us = took;
			qcom_scm_stat.max_call_fn = fn;
		}
		atomic_store_explicit(&qcom_scm_now, 0, memory_order_relaxed);
		nami_kpi_mtx_unlock(mtx);
	} else {
		(void)atomic_fetch_add_explicit(&qcom_scm_stat.unlocked, 1, memory_order_relaxed);
		printf("SWEET TZ: %llx(%llx) cpu %d called without the lock (irqs %d)\n", fn, arg, cpu, irqs);
	}

	x[0] = res.a0;
	x[1] = res.a1;
	x[2] = res.a2;
	x[3] = res.a3;

	if (gave_up) {
		(void)atomic_fetch_add_explicit(&qcom_scm_stat.abandoned, 1, memory_order_relaxed);
		printf("SWEET TZ: %llx(%llx) cpu %d ABANDONED after %llu us, %llu resumes, interrupts off\n",
		    fn, arg, cpu, took, resumes);
	} else if (qcom_scm_loud(fn) || took >= QCOM_TZ_SLOW_US) {
		printf("SWEET TZ: < %llx(%llx) cpu %d: %llx/%llx, %llu us, %llu resumes\n",
		    fn, arg, cpu, res.a0, res.a1, took, resumes);
	}
}

static int
sysctl_qcom_tz(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	char line[320];

	snprintf(line, sizeof(line),
	    "calls %llu resumes %llu waited %llu max_wait_us %llu (%llx for %llx) max_call_us %llu (%llx) "
	    "unlocked %llu abandoned %llu now %llx",
	    qcom_scm_stat.calls, qcom_scm_stat.resumes, qcom_scm_stat.waited,
	    qcom_scm_stat.max_wait_us, qcom_scm_stat.max_wait_fn, qcom_scm_stat.max_wait_for,
	    qcom_scm_stat.max_call_us, qcom_scm_stat.max_call_fn,
	    atomic_load_explicit(&qcom_scm_stat.unlocked, memory_order_relaxed),
	    atomic_load_explicit(&qcom_scm_stat.abandoned, memory_order_relaxed),
	    atomic_load_explicit(&qcom_scm_now, memory_order_relaxed));
	return SYSCTL_OUT(req, line, strlen(line) + 1);
}

static const struct nami_scm_ops qcom_scm_ops = {
	NAMI_OPS_INIT(NAMI_SCM_OPS_ABI_VERSION, struct nami_scm_ops),
	.call = nami_qcom_scm_call,
};

static void
nami_qcom_scm_startup(void)
{
	qcom_scm_lock = nami_kpi_mtx_alloc("nami_qcom_scm");
	(void)nami_scm_register(&qcom_scm_ops);
	(void)nami_kpi_sysctl_add_proc("debug", "tz", NAMI_SYSCTL_RD, "A", NULL, 0, sysctl_qcom_tz,
	    "KRN-15: TrustZone SCM calls: count, resumes, waits for the lock, longest call");
}
NAMI_STARTUP_ENTRY(NAMI_PHASE_BUS, "qcom-scm", nami_qcom_scm_startup);

#endif /* ARM64_BOARD_CONFIG_NAMI */
