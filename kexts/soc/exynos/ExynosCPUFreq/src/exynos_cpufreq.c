/*
 * exynos_cpufreq.c — Standalone portable pure-C Samsung Exynos / Google Tensor G2
 * (GS201) ACPM DVFS CPU frequency scaling kext (SYS-78 Phase 4).
 *
 * Out-of-tree (`in_tree = false`), `class = "portable"`, KPI ABI v2, zero
 * peer kext dependencies (`depends = []`), zero `FROM_MACROS`, zero private
 * Apple exports.
 *
 * Discovers GS201/Exynos tri-cluster CPU DVFS domains (`samsung,exynos-acme` /
 * `samsung,exynos-dvfs-manager`) in live FDT, registers `struct nami_cpufreq_ops`
 * (`core/nami_cpufreq.h`), drives frequency requests over ACPM IPC channel 0/1
 * (`FREQ_REQ` / `FREQ_GET`) with optional SRAM FVMAP OPP discovery, and cleanly
 * logs one line + declines via `nami_iface_decline("nami_cpufreq_ops",
 * "no-exynos-cpufreq")` on non-Exynos boards (Pixel 5 / Qualcomm, QEMU virt).
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include <pexpert/arm64/nami_board.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

#include "nami_abi.h"
#include "nami_cpufreq.h"
#include "nami_fdt.h"
#include "nami_iface.h"
#include "nami_kpi.h"
#include "nami_runtime.h"
#include "nami_startup.h"

#include "exynos_cpufreq_hw.h"

struct exynos_cf_dom_rt {
	struct exynos_cpufreq_gov_state gov;
	uint32_t                        cur_khz;     /* atomic read on hot path */
	uint32_t                        bcl_cap_khz; /* 0 = uncapped (thermal/BCL) */
	uint32_t                        changes;
};

struct exynos_cf_state {
	bool                           probed;
	bool                           running;
	struct exynos_cpufreq_fdt_info fdt;
	struct exynos_cf_dom_rt        rt[EXYNOS_CPUFREQ_MAX_DOMAINS];

	vm_offset_t                    acpm_mbox_va;
	vm_offset_t                    acpm_sram_va;
	struct exynos_cpufreq_acpm_ctx acpm_ctx;

	nami_kpi_mtx_t                 lock;
	int                            gov_chan;
	volatile int                   gov_on;
	unsigned                       gov_ms;
	uint32_t                       boost_khz;
	unsigned                       boost_ms;
	volatile uint64_t              boost_until_abs;

	uint64_t                       prev_idle_abs[EXYNOS_CPUFREQ_MAX_CPUS];
	uint64_t                       prev_tick_abs;

	uint32_t                       acpm_req_ok;
	uint32_t                       acpm_req_err;
};

static struct exynos_cf_state g_cf;

/* ==========================================================================
 * MMIO / ACPM I/O callbacks for exynos_cpufreq_hw.h
 * ========================================================================== */

static vm_offset_t
exynos_cf_space_va(const struct exynos_cf_state *st, uint32_t space, uint32_t off)
{
	if (space == EXYNOS_CF_SPACE_MBOX) {
		if (st->acpm_mbox_va != 0u && off + 4u <= 0x1000u) {
			return st->acpm_mbox_va + off;
		}
	} else if (space == EXYNOS_CF_SPACE_SRAM) {
		if (st->acpm_sram_va != 0u && off + 4u <= st->acpm_ctx.sram_size) {
			return st->acpm_sram_va + off;
		}
	}
	return 0u;
}

static uint32_t
exynos_cf_io_rd32(void *ctx, uint32_t space, uint32_t off)
{
	vm_offset_t va = exynos_cf_space_va((const struct exynos_cf_state *)ctx, space, off);
	if (va == 0u) {
		return 0u;
	}
	uint32_t v = *(volatile uint32_t *)va;
	__asm__ volatile ("dmb oshld" ::: "memory");
	return v;
}

static void
exynos_cf_io_wr32(void *ctx, uint32_t space, uint32_t off, uint32_t val)
{
	vm_offset_t va = exynos_cf_space_va((const struct exynos_cf_state *)ctx, space, off);
	if (va != 0u) {
		*(volatile uint32_t *)va = val;
		__asm__ volatile ("dsb sy" ::: "memory");
	}
}

static void
exynos_cf_io_delay_us(void *ctx, uint32_t us)
{
	(void)ctx;
	nami_kpi_delay_us(us);
}

static const struct exynos_cpufreq_io_ops g_cf_io_ops = {
	.rd32     = exynos_cf_io_rd32,
	.wr32     = exynos_cf_io_wr32,
	.delay_us = exynos_cf_io_delay_us,
};

/* ==========================================================================
 * Domain Frequency Commit
 * ========================================================================== */

static bool
exynos_cf_apply_khz_locked(uint32_t dom, uint32_t target_khz)
{
	if (dom >= g_cf.fdt.dom_count || target_khz == 0u) {
		return false;
	}
	const struct exynos_cpufreq_dom_info *di = &g_cf.fdt.doms[dom];
	struct exynos_cf_dom_rt *rt = &g_cf.rt[dom];

	uint32_t idx = 0u;
	uint32_t clamped = exynos_cpufreq_clamp_khz(di, target_khz, 0u, 0u,
	    rt->bcl_cap_khz, &idx);
	if (clamped == 0u) {
		return false;
	}

	uint32_t cur = __atomic_load_n(&rt->cur_khz, __ATOMIC_RELAXED);
	if (clamped == cur) {
		rt->gov.cur_idx = idx;
		return true;
	}

	uint32_t granted = clamped;
	if (g_cf.acpm_mbox_va != 0u && g_cf.acpm_sram_va != 0u) {
		if (exynos_cpufreq_hw_set_rate(&g_cf_io_ops, &g_cf, &g_cf.acpm_ctx,
		    di->acpm_dom_id, clamped, &granted)) {
			g_cf.acpm_req_ok++;
		} else {
			g_cf.acpm_req_err++;
			return false;
		}
	}

	rt->gov.cur_idx = idx;
	rt->changes++;
	__atomic_store_n(&rt->cur_khz, granted, __ATOMIC_RELEASE);
	return true;
}

/* ==========================================================================
 * struct nami_cpufreq_ops implementation (lock-free hot path)
 * ========================================================================== */

static uint32_t
exynos_cf_op_cur_khz(unsigned dom)
{
	if (dom >= g_cf.fdt.dom_count) {
		return 0u;
	}
	return __atomic_load_n(&g_cf.rt[dom].cur_khz, __ATOMIC_ACQUIRE);
}

static void
exynos_cf_op_kick(void)
{
	if (g_cf.running) {
		thread_wakeup(&g_cf.gov_chan);
	}
}

static unsigned
exynos_cf_op_ndom(void)
{
	return g_cf.fdt.dom_count;
}

static int
exynos_cf_op_cpu_dom(unsigned cpu)
{
	if (cpu >= EXYNOS_CPUFREQ_MAX_CPUS) {
		return -1;
	}
	return (int)g_cf.fdt.cpu_to_dom[cpu];
}

static void
exynos_cf_op_boost(__unused int why)
{
	if (!g_cf.probed || g_cf.boost_khz == 0u || g_cf.boost_ms == 0u) {
		return;
	}
	uint64_t dur_abs = 0u;
	nanoseconds_to_absolutetime((uint64_t)g_cf.boost_ms * 1000000ULL, &dur_abs);
	uint64_t until = mach_absolute_time() + dur_abs;
	__atomic_store_n(&g_cf.boost_until_abs, until, __ATOMIC_RELEASE);
	exynos_cf_op_kick();
}

static int
exynos_cf_op_bcl_cap(unsigned dom, uint32_t max_khz)
{
	if (dom >= g_cf.fdt.dom_count) {
		return EINVAL;
	}
	if (g_cf.lock != NULL) {
		nami_kpi_mtx_lock(g_cf.lock);
	}
	g_cf.rt[dom].bcl_cap_khz = max_khz;
	uint32_t cur = __atomic_load_n(&g_cf.rt[dom].cur_khz, __ATOMIC_RELAXED);
	if (max_khz != 0u && cur > max_khz) {
		(void)exynos_cf_apply_khz_locked(dom, max_khz);
	}
	if (g_cf.lock != NULL) {
		nami_kpi_mtx_unlock(g_cf.lock);
	}
	return 0;
}

static const struct nami_cpufreq_ops g_exynos_cpufreq_ops = {
	NAMI_OPS_INIT(NAMI_CPUFREQ_OPS_ABI_VERSION, struct nami_cpufreq_ops),
	.cur_khz = exynos_cf_op_cur_khz,
	.kick    = exynos_cf_op_kick,
	.ndom    = exynos_cf_op_ndom,
	.cpu_dom = exynos_cf_op_cpu_dom,
	.boost   = exynos_cf_op_boost,
	.bcl_cap = exynos_cf_op_bcl_cap,
};

/* ==========================================================================
 * DVFS Governor Thread
 * ========================================================================== */

static uint32_t
exynos_cf_sample_dom_util(uint32_t dom, uint64_t dt_abs)
{
	if (dt_abs == 0u || dom >= g_cf.fdt.dom_count) {
		return 0u;
	}
	uint32_t mask = g_cf.fdt.doms[dom].cpu_mask;
	uint32_t max_util = 0u;

	for (uint32_t c = 0u; c < EXYNOS_CPUFREQ_MAX_CPUS; c++) {
		if ((mask & (1u << c)) == 0u) {
			continue;
		}
		int64_t idle_now = nami_sched_ui_ctl(NAMI_SCHED_UI_CPU_IDLE_ABS, (int)c, NULL);
		if (idle_now < 0) {
			continue;
		}
		uint64_t u_idle = (uint64_t)idle_now;
		uint64_t prev = g_cf.prev_idle_abs[c];
		g_cf.prev_idle_abs[c] = u_idle;
		if (prev == 0u || u_idle < prev) {
			continue;
		}
		uint64_t d_idle = u_idle - prev;
		uint32_t util = (d_idle >= dt_abs) ? 0u
		    : (uint32_t)(((dt_abs - d_idle) * 100ULL) / dt_abs);
		if (util > max_util) {
			max_util = util;
		}
	}
	return max_util;
}

static void
exynos_cf_gov_thread(__unused void *arg, __unused wait_result_t wr)
{
	g_cf.prev_tick_abs = mach_absolute_time();
	for (uint32_t c = 0u; c < g_cf.fdt.ncpu && c < EXYNOS_CPUFREQ_MAX_CPUS; c++) {
		int64_t idle = nami_sched_ui_ctl(NAMI_SCHED_UI_CPU_IDLE_ABS, (int)c, NULL);
		g_cf.prev_idle_abs[c] = (idle > 0) ? (uint64_t)idle : 0u;
	}

	for (;;) {
		uint64_t now = mach_absolute_time();
		uint64_t dt_abs = (now > g_cf.prev_tick_abs) ? (now - g_cf.prev_tick_abs) : 0u;
		g_cf.prev_tick_abs = now;

		bool boosted = (now < __atomic_load_n(&g_cf.boost_until_abs, __ATOMIC_ACQUIRE));
		bool clpc_on = (nami_clpc_ctl(NAMI_CLPC_OP_FREQ_ACTIVE, 0, 0) > 0);

		if (__atomic_load_n(&g_cf.gov_on, __ATOMIC_RELAXED) != 0) {
			if (g_cf.lock != NULL) {
				nami_kpi_mtx_lock(g_cf.lock);
			}
			for (uint32_t d = 0u; d < g_cf.fdt.dom_count; d++) {
				uint32_t util = exynos_cf_sample_dom_util(d, dt_abs);
				uint32_t clpc_khz = clpc_on ? nami_clpc_need_khz(d, now) : 0u;
				uint32_t floor_khz = (boosted && d > 0u) ? g_cf.boost_khz : 0u;
				uint32_t next_khz = exynos_cpufreq_gov_step(
				    &g_cf.fdt.doms[d], &g_cf.rt[d].gov,
				    util, clpc_khz, floor_khz, 0u, g_cf.rt[d].bcl_cap_khz);
				(void)exynos_cf_apply_khz_locked(d, next_khz);
			}
			if (g_cf.lock != NULL) {
				nami_kpi_mtx_unlock(g_cf.lock);
			}
		}

		uint32_t period = g_cf.gov_ms ? g_cf.gov_ms : 30u;
		uint64_t sleep_abs = 0u;
		nanoseconds_to_absolutetime((uint64_t)period * 1000000ULL, &sleep_abs);
		if (g_cf.lock != NULL) {
			nami_kpi_mtx_lock(g_cf.lock);
			(void)nami_kpi_mtx_sleep_deadline(g_cf.lock, &g_cf.gov_chan,
			    THREAD_UNINT, mach_absolute_time() + sleep_abs);
			nami_kpi_mtx_unlock(g_cf.lock);
		} else {
			nami_kpi_sleep_ms(period);
		}
	}
}

/* ==========================================================================
 * Dynamic Portable Sysctls (`nami.sched.*`)
 * ========================================================================== */

static int
sysctl_exynos_cf_gov(__unused struct sysctl_oid *oidp, __unused void *arg1,
    __unused int arg2, struct sysctl_req *req)
{
	int val = __atomic_load_n(&g_cf.gov_on, __ATOMIC_RELAXED);
	int changed = 0;
	int err = nami_kpi_sysctl_io_number(req, val, sizeof(val), &val, &changed);
	if (err != 0 || !changed) {
		return err;
	}
	if (val < 0 || val > 1) {
		return EINVAL;
	}
	__atomic_store_n(&g_cf.gov_on, val, __ATOMIC_RELEASE);
	exynos_cf_op_kick();
	return 0;
}

static int
sysctl_exynos_cf_stats(__unused struct sysctl_oid *oidp, __unused void *arg1,
    __unused int arg2, struct sysctl_req *req)
{
	char buf[256];
	int pos = snprintf(buf, sizeof(buf), "doms=%u gov=%d acpm=%u(ch=%u ok=%u err=%u)",
	    g_cf.fdt.dom_count, __atomic_load_n(&g_cf.gov_on, __ATOMIC_RELAXED),
	    (g_cf.acpm_mbox_va != 0u && g_cf.acpm_sram_va != 0u) ? 1u : 0u,
	    g_cf.fdt.acpm_channel, g_cf.acpm_req_ok, g_cf.acpm_req_err);
	if (pos < 0) {
		pos = 0;
	}
	for (uint32_t d = 0u; d < g_cf.fdt.dom_count && (size_t)pos + 1u < sizeof(buf); d++) {
		int n = snprintf(buf + pos, sizeof(buf) - (size_t)pos,
		    " %s=%u/%u(cap=%u,n=%u)",
		    g_cf.fdt.doms[d].name,
		    exynos_cf_op_cur_khz(d),
		    g_cf.fdt.doms[d].max_khz,
		    g_cf.rt[d].bcl_cap_khz,
		    g_cf.fdt.doms[d].opp_count);
		if (n > 0) {
			pos += n;
		}
	}
	return nami_kpi_sysctl_io_string(req, buf, sizeof(buf), 0, NULL);
}

static void
exynos_cf_register_sysctls(void)
{
	(void)nami_kpi_sysctl_add_proc("sched", "exynos_cpufreq_gov", NAMI_SYSCTL_RW, "I",
	    NULL, 0, sysctl_exynos_cf_gov,
	    "Exynos ACPM DVFS governor enable (0=off, 1=on)");
	(void)nami_kpi_sysctl_add_uint("sched", "exynos_cpufreq_boost_khz", NAMI_SYSCTL_RW,
	    &g_cf.boost_khz, "Exynos ACPM DVFS touch/UI boost floor in kHz");
	(void)nami_kpi_sysctl_add_proc("sched", "exynos_cpufreq_stats", NAMI_SYSCTL_RD, "A",
	    NULL, 0, sysctl_exynos_cf_stats,
	    "Exynos ACPM DVFS domains, active frequencies, caps, and IPC counters");
}

/* ==========================================================================
 * Phased Startup Entries (NAMI_PHASE_BUS + NAMI_PHASE_PLATFORM)
 * ========================================================================== */

static void
exynos_cf_probe_early(void)
{
	g_cf.gov_ms    = 30u;
	g_cf.boost_khz = 1663000u;
	g_cf.boost_ms  = 200u;

	if (!exynos_cpufreq_discover_fdt(&g_cf.fdt)) {
		printf("NAMI EXYNOS CPUFREQ: absent in FDT, declining\n");
		nami_iface_decline("nami_cpufreq_ops", "no-exynos-cpufreq");
		return;
	}

	/* Seed initial cached cur_khz with each domain's resume or midpoint OPP. */
	for (uint32_t d = 0u; d < g_cf.fdt.dom_count; d++) {
		const struct exynos_cpufreq_dom_info *di = &g_cf.fdt.doms[d];
		uint32_t init_khz = di->resume_khz ? di->resume_khz
		    : (di->opp_count > 0u ? di->opps[di->opp_count / 2u].khz : di->min_khz);
		uint32_t idx = 0u;
		init_khz = exynos_cpufreq_clamp_khz(di, init_khz, 0u, 0u, 0u, &idx);
		g_cf.rt[d].gov.cur_idx = idx;
		__atomic_store_n(&g_cf.rt[d].cur_khz, init_khz, __ATOMIC_RELEASE);
	}

	g_cf.probed = true;
	(void)nami_cpufreq_register(&g_exynos_cpufreq_ops);
	printf("NAMI EXYNOS CPUFREQ: discovered %u domain(s), %u CPU(s), acpm=%u(ch=%u)\n",
	    g_cf.fdt.dom_count, g_cf.fdt.ncpu,
	    g_cf.fdt.has_acpm ? 1u : 0u, g_cf.fdt.acpm_channel);
}

static void
exynos_cf_start(void)
{
	if (!g_cf.probed) {
		return;
	}

	uint32_t mode = 2u; /* 0=off, 1=pin max, 2=DVFS governor */
	(void)PE_parse_boot_argn("namicpufreq", &mode, sizeof(mode));
	(void)PE_parse_boot_argn("flamecpufreq", &mode, sizeof(mode));
	if (mode == 0u) {
		printf("NAMI EXYNOS CPUFREQ: disabled by boot-arg (namicpufreq=0)\n");
		return;
	}

	g_cf.lock = nami_kpi_mtx_alloc("exynos_cpufreq");

	uint64_t mbox_pa = g_cf.fdt.acpm_mbox_pa;
	uint64_t sram_pa = g_cf.fdt.acpm_sram_pa;
	if (mbox_pa == 0u) {
		(void)nami_board_prop_u64("acpm_mbox", &mbox_pa);
	}
	if (sram_pa == 0u) {
		(void)nami_board_prop_u64("acpm_sram", &sram_pa);
	}
	if (mbox_pa != 0u && sram_pa != 0u) {
		uint32_t sram_sz = g_cf.fdt.acpm_sram_size
		    ? g_cf.fdt.acpm_sram_size : EXYNOS_CF_ACPM_SRAM_DEFAULT_SIZE;
		g_cf.acpm_mbox_va = nami_kpi_io_map(mbox_pa, 0x1000u,
		    NAMI_IO_MAP_DEVICE | NAMI_IO_MAP_PERMANENT);
		g_cf.acpm_sram_va = nami_kpi_io_map(sram_pa, sram_sz,
		    NAMI_IO_MAP_DEVICE | NAMI_IO_MAP_PERMANENT);
		if (g_cf.acpm_mbox_va != 0u && g_cf.acpm_sram_va != 0u) {
			g_cf.acpm_ctx.sram_size    = sram_sz;
			g_cf.acpm_ctx.initdata_off = g_cf.fdt.acpm_initdata_off
			    ? g_cf.fdt.acpm_initdata_off : EXYNOS_CF_ACPM_INIT_DEFAULT_OFF;
			g_cf.acpm_ctx.fvmap_off    = g_cf.fdt.acpm_fvmap_off
			    ? g_cf.fdt.acpm_fvmap_off : EXYNOS_GS201_FVMAP_DEFAULT_OFF;
			g_cf.acpm_ctx.channel      = g_cf.fdt.acpm_channel;
			g_cf.acpm_ctx.seq          = 1u;
			g_cf.acpm_ctx.max_poll_us  = 20000u;

			/* Refresh OPP tables from live ACPM SRAM FVMAP when valid, and query live rates. */
			for (uint32_t d = 0u; d < g_cf.fdt.dom_count; d++) {
				struct exynos_cpufreq_dom_info *di = &g_cf.fdt.doms[d];
				struct exynos_cpufreq_opp fv_opps[EXYNOS_CPUFREQ_MAX_OPPS];
				uint32_t nfv = exynos_cpufreq_parse_fvmap(&g_cf_io_ops, &g_cf,
				    sram_sz, g_cf.acpm_ctx.fvmap_off, di->acpm_dom_id,
				    di->min_khz, di->max_khz, fv_opps, EXYNOS_CPUFREQ_MAX_OPPS);
				if (nfv >= 2u) {
					memcpy(di->opps, fv_opps, nfv * sizeof(fv_opps[0]));
					di->opp_count = nfv;
				}
				uint32_t live_khz = 0u;
				if (exynos_cpufreq_hw_get_rate(&g_cf_io_ops, &g_cf,
				    &g_cf.acpm_ctx, di->acpm_dom_id, &live_khz)) {
					uint32_t idx = 0u;
					uint32_t snapped = exynos_cpufreq_clamp_khz(di, live_khz,
					    0u, 0u, 0u, &idx);
					g_cf.rt[d].gov.cur_idx = idx;
					__atomic_store_n(&g_cf.rt[d].cur_khz,
					    snapped ? snapped : live_khz, __ATOMIC_RELEASE);
				}
			}
		} else {
			g_cf.acpm_mbox_va = 0u;
			g_cf.acpm_sram_va = 0u;
		}
	}

	exynos_cf_register_sysctls();

	if (mode == 1u) {
		if (g_cf.lock != NULL) {
			nami_kpi_mtx_lock(g_cf.lock);
		}
		for (uint32_t d = 0u; d < g_cf.fdt.dom_count; d++) {
			uint32_t top = g_cf.fdt.doms[d].max_khz;
			(void)exynos_cf_apply_khz_locked(d, top);
		}
		if (g_cf.lock != NULL) {
			nami_kpi_mtx_unlock(g_cf.lock);
		}
		__atomic_store_n(&g_cf.gov_on, 0, __ATOMIC_RELEASE);
	} else {
		__atomic_store_n(&g_cf.gov_on, 1, __ATOMIC_RELEASE);
	}

	g_cf.running = true;
	thread_t thr = THREAD_NULL;
	if (kernel_thread_start(exynos_cf_gov_thread, NULL, &thr) == KERN_SUCCESS &&
	    thr != THREAD_NULL) {
		thread_deallocate(thr);
	}
	printf("NAMI EXYNOS CPUFREQ: active (mode=%u, acpm=%u, doms=%u)\n",
	    mode, (g_cf.acpm_mbox_va != 0u) ? 1u : 0u, g_cf.fdt.dom_count);
}

NAMI_STARTUP_ENTRY(NAMI_PHASE_BUS, "exynos-cpufreq-ops", exynos_cf_probe_early);
NAMI_STARTUP_ENTRY(NAMI_PHASE_PLATFORM, "exynos-cpufreq", exynos_cf_start);
