/*
 * mali_g710_dvfs.c — Portable ACPM GPU DVFS (G3D + G3DL2) demand/boost
 * governor, thermal cap enforcement, dynamic sysctls, and optional opt-in
 * SLC (System Level Cache) partition setup for ARM Mali-G710 CSF on Google
 * Tensor G2 (GS201 / Pixel 7 Pro `cheetah`) (SYS-78 / GPU-58 Perf).
 *
 * Uses `core/nami_mbox.h` (`exynos-acpm-mbox` provider registered by ExynosSoC
 * at `NAMI_PHASE_PROFILE`, SYS-85) with ZERO peer kext imports (`depends = []`),
 * ZERO hardcoded board physical addresses, ZERO `FROM_MACROS`, and ZERO direct
 * PMIC voltage writes (ACPM firmware manages PLL + rail voltage atomically).
 *
 * Hardware sequences & OPP table cross-checked against:
 *   - Pixel 7 Pro (`cheetah`) live Android 17 DTB (`/mali@28000000`,
 *     `/exynos-dm@17000000`, `/acpm_ipc`, `/slc-acpm`)
 *   - `teemofoxters_hackios-cheetah-27.2/drivers/board/lynx_mali.c` (APSL-2.0)
 *   - `PixOS-Project_pixelios-kernel/shim/gpuclk.c` (MIT)
 *   - `ArThirtyFour_hakios-devices-lynx/lynxld/acpm/acpm.c` (MIT)
 */
#include <pexpert/arm64/nami_board.h>

#include "mali_g710_internal.h"

static uint64_t
mali_dvfs_now_ms(void)
{
	uint64_t ns = 0ULL;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_MSEC;
}

static void
mali_dvfs_wake_worker(void)
{
	if (!g_mali.dvfs.worker_up) {
		return;
	}
	__atomic_store_n(&g_mali.dvfs.wake_pending, 1u, __ATOMIC_RELEASE);
	thread_wakeup((event_t)&g_mali.dvfs.chan);
}

static nami_mbox_chan_t *
mali_dvfs_open_channel(uint32_t ch_id)
{
	uint64_t mbox_pa = g_mali.fdt.acpm_mbox_pa;
	if (mbox_pa == 0u) {
		(void)nami_board_prop_u64("acpm_mbox", &mbox_pa);
	}
	nami_mbox_chan_t *ch = NULL;
	if (mbox_pa != 0u) {
		ch = nami_mbox_open_by_pa(mbox_pa, 0u, ch_id, NULL, NULL);
	}
	if (ch == NULL) {
		char name[24];
		snprintf(name, sizeof(name), "acpm:%u", ch_id);
		ch = nami_mbox_open_by_name(name, NULL, NULL);
	}
	return ch;
}

/*
 * Apply OPP index `target_idx` via coupled G3DL2/G3D ACPM DVFS writes while
 * holding `g_mali.dvfs.lock`. Never touches ACPM when `read_only` is set.
 */
static bool
mali_dvfs_apply_idx_locked(uint32_t target_idx)
{
	if (g_mali.dvfs.mbox_chan == NULL || g_mali.dvfs.gov.read_only ||
	    target_idx >= g_mali.dvfs.opp_count) {
		return false;
	}

	uint32_t cur_g3d   = __atomic_load_n(&g_mali.dvfs.cur_g3d_khz, __ATOMIC_RELAXED);
	uint32_t cur_g3dl2 = __atomic_load_n(&g_mali.dvfs.cur_g3dl2_khz, __ATOMIC_RELAXED);
	uint32_t tgt_g3d   = g_mali.dvfs.opps[target_idx].g3d_khz;
	uint32_t tgt_g3dl2 = g_mali.dvfs.opps[target_idx].g3dl2_khz;

	if (cur_g3d == tgt_g3d && cur_g3dl2 == tgt_g3dl2) {
		g_mali.dvfs.gov.cur_idx = target_idx;
		return true;
	}

	uint32_t res_g3d = cur_g3d;
	uint32_t res_g3dl2 = cur_g3dl2;
	uint32_t ts_ms = (uint32_t)mali_dvfs_now_ms();
	bool ok = mali_g710_mbox_set_pair(g_mali.dvfs.mbox_chan,
	    g_mali.fdt.dvfs_g3d_dom_id, g_mali.fdt.dvfs_g3dl2_dom_id,
	    cur_g3d, cur_g3dl2, tgt_g3d, tgt_g3dl2,
	    ts_ms, MALI_G710_ACPM_TIMEOUT_MS,
	    &res_g3d, &res_g3dl2);

	if (res_g3d != 0u) {
		__atomic_store_n(&g_mali.dvfs.cur_g3d_khz, res_g3d, __ATOMIC_RELEASE);
	}
	if (res_g3dl2 != 0u) {
		__atomic_store_n(&g_mali.dvfs.cur_g3dl2_khz, res_g3dl2, __ATOMIC_RELEASE);
	}

	if (ok) {
		g_mali.dvfs.gov.cur_idx = target_idx;
		__atomic_fetch_add(&g_mali.dvfs.transitions, 1u, __ATOMIC_RELAXED);
	} else {
		__atomic_fetch_add(&g_mali.dvfs.errors, 1u, __ATOMIC_RELAXED);
	}
	return ok;
}

/* ==========================================================================
 * Hot-Path Lock-Free Hooks (Never Block submit_v2() or IRQ Handlers)
 * ========================================================================== */

void
mali_dvfs_note_submit(void)
{
	if (!g_mali.dvfs.worker_up) {
		return;
	}
	uint32_t cur_khz  = __atomic_load_n(&g_mali.dvfs.cur_g3d_khz, __ATOMIC_RELAXED);
	uint32_t need_khz = __atomic_load_n(&g_mali.dvfs.eff_boost_khz, __ATOMIC_RELAXED);
	if (cur_khz < need_khz ||
	    __atomic_load_n(&g_mali.dvfs.idle_asleep, __ATOMIC_ACQUIRE) != 0u) {
		mali_dvfs_wake_worker();
	}
}

void
mali_dvfs_boost(__unused int why)
{
	if (!g_mali.dvfs.inited || g_mali.dvfs.gov.read_only) {
		return;
	}
	uint64_t until = mali_dvfs_now_ms() + MALI_G710_DVFS_BOOST_HOLD_MS;
	uint64_t prev = __atomic_load_n(&g_mali.dvfs.boost_until_ms, __ATOMIC_RELAXED);
	if (until > prev) {
		__atomic_store_n(&g_mali.dvfs.boost_until_ms, until, __ATOMIC_RELEASE);
	}
	mali_dvfs_wake_worker();
}

void
mali_dvfs_thermal_cap_changed(__unused uint32_t max_lvl)
{
	mali_dvfs_wake_worker();
}

uint32_t
mali_dvfs_cur_g3d_khz(void)
{
	return __atomic_load_n(&g_mali.dvfs.cur_g3d_khz, __ATOMIC_ACQUIRE);
}

uint32_t
mali_dvfs_cur_g3dl2_khz(void)
{
	return __atomic_load_n(&g_mali.dvfs.cur_g3dl2_khz, __ATOMIC_ACQUIRE);
}

/* ==========================================================================
 * Asynchronous DVFS Governor Background Thread
 * ========================================================================== */

static void
mali_dvfs_worker(__unused void *arg, __unused wait_result_t wr)
{
	for (;;) {
		uint64_t now_ms = mali_dvfs_now_ms();
		uint64_t subs_now = __atomic_load_n(&g_mali.submits_total, __ATOMIC_ACQUIRE);
		uint64_t subs_delta = (subs_now >= g_mali.dvfs.last_submits)
		    ? (subs_now - g_mali.dvfs.last_submits) : 0ULL;
		g_mali.dvfs.last_submits = subs_now;

		uint32_t last_f = __atomic_load_n(&g_mali.last_submitted_fence, __ATOMIC_ACQUIRE);
		uint32_t done_f = __atomic_load_n(&g_mali.completed_fence, __ATOMIC_ACQUIRE);
		bool in_flight = (last_f != 0u && !mali_g710_fence_seq_done(done_f, last_f));

		uint32_t tcap = __atomic_load_n(&g_mali.thermal_level_cap, __ATOMIC_ACQUIRE);
		int temp_dc = nami_thermal_torch_dc();

		uint32_t want_idx = 0u;
		bool idle_settled = true;

		nami_kpi_mtx_lock(g_mali.dvfs.lock);
		uint64_t b_until = __atomic_load_n(&g_mali.dvfs.boost_until_ms, __ATOMIC_ACQUIRE);
		if (b_until > g_mali.dvfs.gov.boost_until_ms) {
			g_mali.dvfs.gov.boost_until_ms = b_until;
		}
		bool should_apply = mali_g710_dvfs_gov_step(
		    g_mali.dvfs.opps, g_mali.dvfs.opp_count,
		    &g_mali.dvfs.gov, now_ms, subs_delta, in_flight,
		    tcap, temp_dc, &want_idx, &idle_settled);
		{
			uint32_t therm_max = mali_g710_dvfs_thermal_max_idx(
			    g_mali.dvfs.opp_count, tcap, temp_dc);
			uint32_t eff_idx = (g_mali.dvfs.gov.boost_idx < therm_max)
			    ? g_mali.dvfs.gov.boost_idx : therm_max;
			if (eff_idx < g_mali.dvfs.opp_count) {
				__atomic_store_n(&g_mali.dvfs.eff_boost_khz,
				    g_mali.dvfs.opps[eff_idx].g3d_khz, __ATOMIC_RELEASE);
			}
		}
		if (should_apply) {
			(void)mali_dvfs_apply_idx_locked(want_idx);
			if (want_idx != 0u) {
				idle_settled = false;
			}
		}
		nami_kpi_mtx_unlock(g_mali.dvfs.lock);

		/*
		 * Race-free sleep: when settled at min OPP (or pinned), sleep on the
		 * waitq with zero polling until submit/boost/thermal/sysctl wakes us;
		 * otherwise poll every 50 ms until idle step-down completes.
		 */
		if (idle_settled) {
			__atomic_store_n(&g_mali.dvfs.idle_asleep, 1u, __ATOMIC_RELEASE);
			(void)assert_wait((event_t)&g_mali.dvfs.chan, THREAD_UNINT);
		} else {
			uint64_t dl = 0ULL;
			clock_interval_to_deadline(MALI_G710_DVFS_POLL_MS, NSEC_PER_MSEC, &dl);
			(void)assert_wait_deadline((event_t)&g_mali.dvfs.chan, THREAD_UNINT, dl);
		}
		if (__atomic_exchange_n(&g_mali.dvfs.wake_pending, 0u, __ATOMIC_ACQ_REL) != 0u) {
			__atomic_store_n(&g_mali.dvfs.idle_asleep, 0u, __ATOMIC_RELEASE);
			(void)nami_kpi_clear_wait(current_thread(), THREAD_AWAKENED);
			continue;
		}
		(void)thread_block(THREAD_CONTINUE_NULL);
		__atomic_store_n(&g_mali.dvfs.idle_asleep, 0u, __ATOMIC_RELEASE);
	}
}

/* ==========================================================================
 * Opt-in ACPM SLC (System Level Cache) GPU Partition (`malislc=1`, Default OFF)
 * ========================================================================== */

static void
mali_slc_try_enable(void)
{
	uint32_t slc_on = 0u;
	(void)PE_parse_boot_argn("malislc", &slc_on, sizeof(slc_on));
	if (slc_on == 0u || !g_mali.fdt.has_slc) {
		return;
	}

	nami_mbox_chan_t *ch = mali_dvfs_open_channel(g_mali.fdt.slc_acpm_channel);
	if (ch == NULL) {
		printf("NAMI MALI-G710: SLC ACPM channel %u unavailable, leaving SLC off\n",
		    g_mali.fdt.slc_acpm_channel);
		return;
	}

	uint32_t req[4] = { 0u, 0u, MALI_G710_SLC_PT_VERSION, 0u };
	uint32_t rep[4] = { 0u, 0u, 0u, 0u };
	size_t rlen = 0u;
	if (nami_mbox_xfer(ch, req, sizeof(req), rep, sizeof(rep), &rlen,
	    MALI_G710_ACPM_TIMEOUT_MS) != 0 || rlen < sizeof(rep) ||
	    (rep[1] >> 16u) != MALI_G710_SLC_PT_VERSION_MAJOR) {
		printf("NAMI MALI-G710: SLC FVP_PT version mismatch (0x%x), leaving SLC off\n", rep[1]);
		nami_mbox_close(ch);
		return;
	}

	/* Allocate partition at zero size first, then mutate to DT size mask (slc_acpm.c). */
	req[0] = 0u;
	req[1] = (g_mali.fdt.slc_priority & 0xFFu) |
	    ((g_mali.fdt.slc_vptid & 0xFFu) << 8u) |
	    ((g_mali.fdt.slc_pbha & 0xFFu) << 16u);
	req[2] = MALI_G710_SLC_PT_ENABLE;
	req[3] = 1u;
	if (nami_mbox_xfer(ch, req, sizeof(req), rep, sizeof(rep), &rlen,
	    MALI_G710_ACPM_TIMEOUT_MS) != 0 || rlen < sizeof(rep) || (int32_t)rep[1] < 0) {
		printf("NAMI MALI-G710: SLC PT_ENABLE refused (0x%x), leaving SLC off\n", rep[1]);
		nami_mbox_close(ch);
		return;
	}
	int ptid = (int)((int32_t)rep[1] >> 22);

	req[0] = 0u;
	req[1] = (((uint32_t)ptid & 0xFFu) << 8u) | ((g_mali.fdt.slc_vptid & 0xFFu) << 16u);
	req[2] = MALI_G710_SLC_PT_MUTATE;
	req[3] = g_mali.fdt.slc_size_bits;
	if (nami_mbox_xfer(ch, req, sizeof(req), rep, sizeof(rep), &rlen,
	    MALI_G710_ACPM_TIMEOUT_MS) != 0 || rlen < sizeof(rep) || (int32_t)rep[1] < 0) {
		printf("NAMI MALI-G710: SLC PT_MUTATE refused (0x%x), leaving SLC off\n", rep[1]);
		nami_mbox_close(ch);
		return;
	}

	uint64_t pte_bits = ((uint64_t)g_mali.fdt.slc_pbha & MALI_G710_PTE_PBHA_MASK) <<
	    MALI_G710_PTE_PBHA_SHIFT;
	__atomic_store_n(&g_mali.slc_pbha_pte, pte_bits, __ATOMIC_RELEASE);
	g_mali.dvfs.slc_pbha = g_mali.fdt.slc_pbha;
	g_mali.dvfs.slc_ptid = ptid;
	nami_mbox_close(ch);

	printf("NAMI MALI-G710: SLC enabled (ch=%u vptid=0x%x ptid=%d pbha=%u mask=0x%x)\n",
	    g_mali.fdt.slc_acpm_channel, g_mali.fdt.slc_vptid, ptid,
	    g_mali.fdt.slc_pbha, g_mali.fdt.slc_size_bits);
}

/* ==========================================================================
 * Dynamic Portable Sysctls (`nami.gpu.mali_freq_khz`, `nami.gpu.mali_dvfs`)
 * ========================================================================== */

static int
sysctl_mali_freq_khz(__unused struct sysctl_oid *oidp, __unused void *arg1,
    __unused int arg2, struct sysctl_req *req)
{
	uint32_t cur = __atomic_load_n(&g_mali.dvfs.cur_g3d_khz, __ATOMIC_ACQUIRE);
	uint32_t val = cur;
	int changed = 0;
	int err = nami_kpi_sysctl_io_number(req, (long long)val, sizeof(val), &val, &changed);
	if (err != 0 || !changed) {
		return err;
	}

	if (g_mali.dvfs.mbox_chan == NULL || g_mali.dvfs.opp_count == 0u) {
		return ENODEV;
	}
	if (g_mali.dvfs.gov.read_only) {
		return EPERM;
	}

	nami_kpi_mtx_lock(g_mali.dvfs.lock);
	if (val == 0u) {
		/* 0 unpins manual override and returns to automatic demand/boost DVFS. */
		g_mali.dvfs.gov.pinned_khz = 0u;
		nami_kpi_mtx_unlock(g_mali.dvfs.lock);
		mali_dvfs_wake_worker();
		return 0;
	}

	uint32_t tcap = __atomic_load_n(&g_mali.thermal_level_cap, __ATOMIC_ACQUIRE);
	int temp_dc = nami_thermal_torch_dc();
	uint32_t therm_max = mali_g710_dvfs_thermal_max_idx(g_mali.dvfs.opp_count, tcap, temp_dc);
	uint32_t target_idx = mali_g710_dvfs_find_opp(g_mali.dvfs.opps, g_mali.dvfs.opp_count,
	    val, therm_max);
	g_mali.dvfs.gov.pinned_khz = g_mali.dvfs.opps[target_idx].g3d_khz;
	bool ok = mali_dvfs_apply_idx_locked(target_idx);
	nami_kpi_mtx_unlock(g_mali.dvfs.lock);
	return ok ? 0 : EIO;
}

static int
sysctl_mali_dvfs_info(__unused struct sysctl_oid *oidp, __unused void *arg1,
    __unused int arg2, struct sysctl_req *req)
{
	char buf[384];
	const char *state = "disabled";
	if (g_mali.dvfs.opp_count == 0u) {
		state = "no_opps";
	} else if (g_mali.dvfs.mbox_chan == NULL) {
		state = "no_mbox";
	} else if (g_mali.dvfs.gov.read_only) {
		state = "readonly";
	} else if (g_mali.dvfs.gov.pinned_khz != 0u) {
		state = "pinned";
	} else if (g_mali.dvfs.worker_up) {
		state = "active";
	}

	uint32_t min_khz = (g_mali.dvfs.opp_count > 0u) ? g_mali.dvfs.opps[0].g3d_khz : 0u;
	uint32_t max_khz = (g_mali.dvfs.opp_count > 0u)
	    ? g_mali.dvfs.opps[g_mali.dvfs.opp_count - 1u].g3d_khz : 0u;
	uint32_t amax_khz = (g_mali.dvfs.gov.auto_max_idx < g_mali.dvfs.opp_count)
	    ? g_mali.dvfs.opps[g_mali.dvfs.gov.auto_max_idx].g3d_khz : 0u;
	uint32_t cur_g3d   = __atomic_load_n(&g_mali.dvfs.cur_g3d_khz, __ATOMIC_ACQUIRE);
	uint32_t cur_g3dl2 = __atomic_load_n(&g_mali.dvfs.cur_g3dl2_khz, __ATOMIC_ACQUIRE);
	uint32_t trans     = __atomic_load_n(&g_mali.dvfs.transitions, __ATOMIC_RELAXED);
	uint32_t errs      = __atomic_load_n(&g_mali.dvfs.errors, __ATOMIC_RELAXED);
	uint32_t tcap      = __atomic_load_n(&g_mali.thermal_level_cap, __ATOMIC_RELAXED);

	int len = snprintf(buf, sizeof(buf),
	    "state=%s cur=%u/%ukhz boot=%u/%ukhz min=%u max=%u auto_max=%u pin=%u "
	    "opps=%u ch=%u dom=%u/%u tcap=%u trans=%u err=%u slc_pbha=%u",
	    state, cur_g3d, cur_g3dl2,
	    g_mali.dvfs.boot_g3d_khz, g_mali.dvfs.boot_g3dl2_khz,
	    min_khz, max_khz, amax_khz, g_mali.dvfs.gov.pinned_khz,
	    g_mali.dvfs.opp_count, g_mali.fdt.acpm_dvfs_channel,
	    g_mali.fdt.dvfs_g3d_dom_id, g_mali.fdt.dvfs_g3dl2_dom_id,
	    tcap, trans, errs, g_mali.dvfs.slc_pbha);
	if (len < 0) {
		buf[0] = '\0';
	}
	return nami_kpi_sysctl_io_string(req, buf, sizeof(buf), 0, NULL);
}

/* ==========================================================================
 * DVFS Subsystem Initialization (Called Once from mali_g710_startup())
 * ========================================================================== */

void
mali_dvfs_init(void)
{
	uint32_t dvfs_enable = 1u;
	uint32_t auto_max_khz = MALI_G710_DVFS_DEFAULT_AUTO_MAX_KHZ;
	(void)PE_parse_boot_argn("malidvfs", &dvfs_enable, sizeof(dvfs_enable));
	(void)PE_parse_boot_argn("malidvfs_max_khz", &auto_max_khz, sizeof(auto_max_khz));
	bool read_only = (dvfs_enable == 0u);

	g_mali.dvfs.lock = nami_kpi_mtx_alloc("mali_g710_dvfs");
	if (g_mali.dvfs.lock == NULL) {
		printf("NAMI MALI-G710: DVFS lock alloc failed, clock scaling inactive\n");
		return;
	}

	/* Load OPP table from FDT `gpu_dvfs_table_v2/v1`, or verified GS201 fallback. */
	if (g_mali.fdt.dvfs_opp_count > 0u) {
		uint32_t n = g_mali.fdt.dvfs_opp_count;
		if (n > MALI_G710_DVFS_MAX_OPPS) {
			n = MALI_G710_DVFS_MAX_OPPS;
		}
		for (uint32_t i = 0u; i < n; i++) {
			g_mali.dvfs.opps[i].g3d_khz   = g_mali.fdt.dvfs_opps[i].g3d_khz;
			g_mali.dvfs.opps[i].g3dl2_khz = g_mali.fdt.dvfs_opps[i].g3dl2_khz;
		}
		g_mali.dvfs.opp_count = n;
	} else if (g_mali.fdt.has_acpm && g_mali.fdt.pd_required) {
		g_mali.dvfs.opp_count = mali_g710_dvfs_load_gs201_defaults(
		    g_mali.dvfs.opps, MALI_G710_DVFS_MAX_OPPS,
		    g_mali.fdt.dvfs_min_freq_khz, g_mali.fdt.dvfs_max_freq_khz);
	}

	g_mali.dvfs.inited = true;

	/* Open ACPM DVFS channel via core/nami_mbox (`exynos-acpm-mbox`, zero peer imports). */
	uint32_t dvfs_ch = g_mali.fdt.acpm_dvfs_channel
	    ? g_mali.fdt.acpm_dvfs_channel : MALI_G710_ACPM_DVFS_DEFAULT_CH;
	g_mali.dvfs.mbox_chan = mali_dvfs_open_channel(dvfs_ch);

	if (g_mali.dvfs.mbox_chan == NULL) {
		printf("NAMI MALI-G710: DVFS ACPM mailbox unavailable (ch=%u), clock scaling inactive\n",
		    dvfs_ch);
		goto register_sysctls;
	}

	if (g_mali.dvfs.opp_count == 0u) {
		printf("NAMI MALI-G710: DVFS no valid OPP table, clock scaling inactive\n");
		goto register_sysctls;
	}

	/* Query initial boot clocks (read-only FREQ_GET on G3D & G3DL2). */
	uint32_t ts_ms = (uint32_t)mali_dvfs_now_ms();
	uint32_t boot_g3d = 0u, boot_g3dl2 = 0u;
	(void)mali_g710_mbox_get_rate(g_mali.dvfs.mbox_chan, g_mali.fdt.dvfs_g3d_dom_id,
	    ts_ms, MALI_G710_ACPM_TIMEOUT_MS, &boot_g3d);
	(void)mali_g710_mbox_get_rate(g_mali.dvfs.mbox_chan, g_mali.fdt.dvfs_g3dl2_dom_id,
	    ts_ms, MALI_G710_ACPM_TIMEOUT_MS, &boot_g3dl2);

	g_mali.dvfs.boot_g3d_khz   = boot_g3d;
	g_mali.dvfs.boot_g3dl2_khz = boot_g3dl2;
	__atomic_store_n(&g_mali.dvfs.cur_g3d_khz,
	    boot_g3d ? boot_g3d : g_mali.dvfs.opps[0].g3d_khz, __ATOMIC_RELEASE);
	__atomic_store_n(&g_mali.dvfs.cur_g3dl2_khz,
	    boot_g3dl2 ? boot_g3dl2 : g_mali.dvfs.opps[0].g3dl2_khz, __ATOMIC_RELEASE);

	mali_g710_dvfs_gov_init(&g_mali.dvfs.gov, g_mali.dvfs.opps, g_mali.dvfs.opp_count,
	    boot_g3d, auto_max_khz, read_only, mali_dvfs_now_ms());
	if (g_mali.dvfs.gov.boost_idx < g_mali.dvfs.opp_count) {
		__atomic_store_n(&g_mali.dvfs.eff_boost_khz,
		    g_mali.dvfs.opps[g_mali.dvfs.gov.boost_idx].g3d_khz, __ATOMIC_RELEASE);
	}

	if (!read_only) {
		thread_t th = THREAD_NULL;
		if (kernel_thread_start(mali_dvfs_worker, NULL, &th) == KERN_SUCCESS &&
		    th != THREAD_NULL) {
			g_mali.dvfs.worker_up = true;
			thread_deallocate(th);
		}
	}

	printf("NAMI MALI-G710: DVFS ready (ch=%u dom=%u/%u boot=%u/%ukHz opps=%u [%u..%ukHz] auto_max=%ukHz mode=%s)\n",
	    dvfs_ch, g_mali.fdt.dvfs_g3d_dom_id, g_mali.fdt.dvfs_g3dl2_dom_id,
	    boot_g3d, boot_g3dl2, g_mali.dvfs.opp_count,
	    g_mali.dvfs.opps[0].g3d_khz,
	    g_mali.dvfs.opps[g_mali.dvfs.opp_count - 1u].g3d_khz,
	    g_mali.dvfs.opps[g_mali.dvfs.gov.auto_max_idx].g3d_khz,
	    read_only ? "readonly(malidvfs=0)" : (g_mali.dvfs.worker_up ? "auto" : "pinned_only"));

	/* Optional opt-in SLC GPU partition (`malislc=1`, off by default). */
	mali_slc_try_enable();

register_sysctls:
	g_mali.dvfs.freq_oid = nami_kpi_sysctl_add_proc("gpu", "mali_freq_khz", NAMI_SYSCTL_RW, "IU",
	    NULL, 0, sysctl_mali_freq_khz,
	    "Mali-G710 G3D clock frequency in kHz (write 0 for auto DVFS, or kHz to pin within OPP bounds)");
	g_mali.dvfs.dvfs_oid = nami_kpi_sysctl_add_proc("gpu", "mali_dvfs", NAMI_SYSCTL_RD, "A",
	    NULL, 0, sysctl_mali_dvfs_info,
	    "Mali-G710 ACPM DVFS state, current/boot/min/max kHz, transitions, errors & SLC status");
}
