/*
 * NamiCpuFreqEpss — Qualcomm EPSS CPU + L3 frequency scaling + balanced governor kext.
 * Discovers EPSS base address from live FDT ("qcom,cpufreq-epss"), with SM8250 fallback.
 */
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include "nami_kpi.h"
#include "nami_fdt.h"
#include "nami_startup.h"
#include "nami_kext.h"

extern int printf(const char *fmt, ...);
extern uint64_t mach_absolute_time(void);
extern uint64_t sweet_cpu_idle_abs(int cpu);

#define EPSS_FALLBACK_PA 0x18590000ull
#define EPSS_SIZE        0x4000u
#define EPSS_LUT_OFF     0x100u
#define EPSS_PERF_OFF    0x320u
#define EPSS_MAX_ROWS    40u
#define XO_KHZ           19200u

struct epss_dom {
	const char *name;
	uint32_t off;
	int first_cpu, ncpus;
	uint32_t idle_floor;
	uint32_t n;
	uint32_t khz[EPSS_MAX_ROWS];
	uint32_t cur;
};

static vm_offset_t epss_va;
static int epss_sleep_chan;
static struct epss_dom doms[4] = {
	{ "l3",     0x0000u, -1, 0, 4u, 0, {0}, 0 }, /* ~650 MHz idle, 1612 MHz max */
	{ "silver", 0x1000u,  0, 4, 5u, 0, {0}, 0 }, /* ~900 MHz idle, 1804 MHz max */
	{ "gold",   0x2000u,  4, 3, 4u, 0, {0}, 0 }, /* ~1171 MHz idle, 2419 MHz max */
	{ "prime",  0x3000u,  7, 1, 0u, 0, {0}, 0 }, /* 844 MHz idle (cool), 2841 MHz max */
};

static inline uint32_t rd32(uint32_t off) {
	uint32_t v = *(volatile uint32_t *)(epss_va + off);
	__asm__ volatile ("dsb ld" ::: "memory");
	return v;
}
static inline void wr32(uint32_t off, uint32_t v) {
	*(volatile uint32_t *)(epss_va + off) = v;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static void
sleep_ms(uint32_t ms)
{
	uint64_t dl = 0;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &dl);
	(void)assert_wait_deadline(&epss_sleep_chan, THREAD_UNINT, dl);
	(void)thread_block(THREAD_CONTINUE_NULL);
}

static void
epss_set(struct epss_dom *d, uint32_t idx)
{
	if (d->n == 0) return;
	if (idx >= d->n) idx = d->n - 1;
	if (idx < d->idle_floor && d->idle_floor < d->n) idx = d->idle_floor;
	if (idx == d->cur) return;
	wr32(d->off + EPSS_PERF_OFF, idx);
	d->cur = idx;
}

static void
epss_gov_thread(void *arg, wait_result_t wr)
{
	(void)arg; (void)wr;
	uint64_t prev_t = mach_absolute_time();
	uint64_t prev_idle[8];
	for (int c = 0; c < 8; c++) prev_idle[c] = sweet_cpu_idle_abs(c);

	/* 30s boot boost, then balanced responsive scaling */
	sleep_ms(30000);
	prev_t = mach_absolute_time();
	for (int c = 0; c < 8; c++) prev_idle[c] = sweet_cpu_idle_abs(c);

	for (;;) {
		sleep_ms(40);
		uint64_t now = mach_absolute_time();
		uint64_t dt = now - prev_t;
		prev_t = now;
		if (dt == 0) continue;

		uint32_t sys_max_busy = 0;
		for (int i = 1; i < 4; i++) {
			struct epss_dom *d = &doms[i];
			if (d->n < 2) continue;
			uint32_t max_busy = 0;
			for (int c = d->first_cpu; c < d->first_cpu + d->ncpus; c++) {
				uint64_t id = sweet_cpu_idle_abs(c);
				uint64_t di = (id >= prev_idle[c]) ? (id - prev_idle[c]) : 0;
				prev_idle[c] = id;
				uint32_t busy = (di >= dt) ? 0u : (uint32_t)(((dt - di) * 100u) / dt);
				if (busy > max_busy) max_busy = busy;
			}
			if (max_busy > sys_max_busy) sys_max_busy = max_busy;

			uint32_t fl = (d->idle_floor < d->n) ? d->idle_floor : 0u;
			uint32_t span = (d->n - 1u) - fl;
			uint32_t target;
			if (max_busy >= 50) {
				target = d->n - 1u;
			} else if (max_busy < 10) {
				target = fl;
			} else {
				target = fl + ((max_busy - 10u) * span) / 40u;
			}

			/* Instant ramp-up, gentle 1-step decay per 40ms tick */
			if (target < d->cur && (d->cur - target) > 1u) {
				target = d->cur - 1u;
			}
			epss_set(d, target);
		}

		if (doms[0].n >= 2) {
			uint32_t fl = (doms[0].idle_floor < doms[0].n) ? doms[0].idle_floor : 0u;
			uint32_t span = (doms[0].n - 1u) - fl;
			uint32_t l3_target = (sys_max_busy >= 45) ? (doms[0].n - 1u) :
			                     (sys_max_busy < 10)  ? fl :
			                     (fl + ((sys_max_busy - 10u) * span) / 35u);
			if (l3_target < doms[0].cur && (doms[0].cur - l3_target) > 1u) {
				l3_target = doms[0].cur - 1u;
			}
			epss_set(&doms[0], l3_target);
		}
	}
}

static uint64_t
epss_find_base_pa(void)
{
	if (nami_fdt_available()) {
		nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,cpufreq-epss");
		if (n != NAMI_FDT_NODE_INVALID) {
			uint64_t addr = 0, sz = 0;
			if (nami_fdt_get_reg(n, 0, &addr, &sz) && addr != 0) {
				return addr & ~0x3fffull;
			}
		}
	}
	return EPSS_FALLBACK_PA;
}

static void
nami_cpufreq_epss_init(void)
{
	uint64_t base_pa = epss_find_base_pa();
	epss_va = nami_kpi_io_map(base_pa, EPSS_SIZE, NAMI_IO_MAP_DEVICE);
	if (!epss_va) {
		printf("NAMI EPSS: failed to map 0x%llx\n", base_pa);
		return;
	}

	for (int i = 0; i < 4; i++) {
		struct epss_dom *d = &doms[i];
		uint32_t prev = 0;
		for (uint32_t r = 0; r < EPSS_MAX_ROWS; r++) {
			uint32_t v = rd32(d->off + EPSS_LUT_OFF + r * 4u);
			uint32_t mult = v & 0xffu;
			if (mult == 0 || (r > 0 && mult == prev)) break;
			d->khz[r] = mult * XO_KHZ;
			prev = mult;
			d->n = r + 1;
		}
		d->cur = rd32(d->off + EPSS_PERF_OFF) & 0x3fu;
		if (d->n > 0) {
			uint32_t boot_idx = d->n - 1;
			wr32(d->off + EPSS_PERF_OFF, boot_idx);
			d->cur = boot_idx;
			printf("NAMI EPSS: %s %u rows (%u..%u MHz), idle=%u MHz, boot=%u MHz\n",
			    d->name, d->n, d->khz[0] / 1000u, d->khz[d->n - 1] / 1000u,
			    d->khz[d->idle_floor < d->n ? d->idle_floor : 0] / 1000u,
			    d->khz[boot_idx] / 1000u);
		}
	}

	thread_t th = THREAD_NULL;
	(void)kernel_thread_start(epss_gov_thread, NULL, &th);
	if (th != THREAD_NULL) thread_deallocate(th);
}

NAMI_STARTUP_ENTRY(28, "cpufreq_epss", nami_cpufreq_epss_init);
NAMI_KEXT_META("NamiCpuFreqEpss", "2.0.0");
