/*
 * exynos_tmu.c — Standalone portable pure-C Samsung Exynos / Google Tensor G2
 * (GS201) TMU thermal management & ACPM TMU telemetry kext (SYS-78 Phase 4).
 *
 * Out-of-tree (`in_tree = false`), `class = "portable"`, KPI ABI v2, zero
 * peer kext dependencies (`depends = []`), zero `FROM_MACROS`, zero private
 * Apple exports.
 *
 * Registers `struct nami_thermal_ops` (`core/nami_thermal.h`) when an Exynos
 * or GS201 TMU node is present in live FDT, and cleanly logs one line +
 * declines via `nami_iface_decline("nami_thermal_ops", "no-exynos-tmu")` on
 * non-Exynos boards (Pixel 5 / Qualcomm, QEMU virt).
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/arm64/nami_board.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

#include "nami_abi.h"
#include "nami_cpufreq.h"
#include "nami_fdt.h"
#include "nami_gpu.h"
#include "nami_iface.h"
#include "nami_kpi.h"
#include "nami_startup.h"
#include "nami_thermal.h"

#include "exynos_tmu_hw.h"

struct exynos_tmu_state {
	bool                       probed;
	bool                       running;
	struct exynos_tmu_fdt_info fdt;

	vm_offset_t                bank_va[EXYNOS_TMU_MAX_BANKS];
	vm_offset_t                acpm_mbox_va;
	vm_offset_t                acpm_sram_va;
	struct exynos_tmu_acpm_ctx acpm_ctx;

	nami_kpi_mtx_t             lock;
	nami_kpi_spin_t            irq_lock;

	/* Policy state */
	unsigned                   period_ms;
	unsigned                   tcap_mask;
	int                        level;
	bool                       cpu_capped;
	uint32_t                   gpu_capped;
	uint32_t                   last_cpu_caps[3];

	/* Latest per-zone temperatures in deci-degC (NAMI_THERMAL_TEMP_NONE = invalid). */
	int                        zone_dc[EXYNOS_TMU_MAX_ZONES];
	int                        t_big;
	int                        t_mid;
	int                        t_little;
	int                        t_gpu;
	int                        t_isp;
	int                        t_tpu;
	int                        t_aur;
	int                        t_max;

	/* Telemetry counters */
	uint32_t                   samples_acpm;
	uint32_t                   samples_mmio;
	uint32_t                   irq_count;
	uint32_t                   last_intstat;
	bool                       logged_first_acpm;
};

static struct exynos_tmu_state g_tmu;

/* ==========================================================================
 * MMIO / ACPM I/O callbacks for exynos_tmu_hw.h
 * ========================================================================== */

static vm_offset_t
exynos_tmu_space_va(const struct exynos_tmu_state *st, uint32_t space,
    uint32_t bank_idx, uint32_t off)
{
	switch (space) {
	case EXYNOS_TMU_SPACE_BANK:
		if (bank_idx < st->fdt.bank_count && st->bank_va[bank_idx] != 0u &&
		    off + 4u <= st->fdt.banks[bank_idx].size) {
			return st->bank_va[bank_idx] + off;
		}
		return 0u;
	case EXYNOS_TMU_SPACE_MBOX:
		if (st->acpm_mbox_va != 0u && off + 4u <= 0x1000u) {
			return st->acpm_mbox_va + off;
		}
		return 0u;
	case EXYNOS_TMU_SPACE_SRAM:
		if (st->acpm_sram_va != 0u && off + 4u <= st->acpm_ctx.sram_size) {
			return st->acpm_sram_va + off;
		}
		return 0u;
	default:
		return 0u;
	}
}

static uint32_t
exynos_tmu_io_rd32(void *ctx, uint32_t space, uint32_t bank_idx, uint32_t off)
{
	vm_offset_t va = exynos_tmu_space_va((const struct exynos_tmu_state *)ctx,
	    space, bank_idx, off);
	if (va == 0u) {
		return 0u;
	}
	uint32_t v = *(volatile uint32_t *)va;
	__asm__ volatile ("dmb oshld" ::: "memory");
	return v;
}

static void
exynos_tmu_io_wr32(void *ctx, uint32_t space, uint32_t bank_idx, uint32_t off, uint32_t val)
{
	vm_offset_t va = exynos_tmu_space_va((const struct exynos_tmu_state *)ctx,
	    space, bank_idx, off);
	if (va != 0u) {
		*(volatile uint32_t *)va = val;
		__asm__ volatile ("dsb sy" ::: "memory");
	}
}

static void
exynos_tmu_io_delay_us(void *ctx, uint32_t us)
{
	(void)ctx;
	nami_kpi_delay_us(us);
}

static const struct exynos_tmu_io_ops g_tmu_io_ops = {
	.rd32     = exynos_tmu_io_rd32,
	.wr32     = exynos_tmu_io_wr32,
	.delay_us = exynos_tmu_io_delay_us,
};

/* ==========================================================================
 * Interrupt Handler (TMU_TOP / TMU_SUB)
 * ========================================================================== */

static void
exynos_tmu_irq_handler(void *arg)
{
	uintptr_t bidx = (uintptr_t)arg;
	if (bidx >= g_tmu.fdt.bank_count || g_tmu.bank_va[bidx] == 0u) {
		return;
	}
	uint8_t rise = 0u, fall = 0u;
	uint32_t stat = exynos_tmu_hw_ack_irq(&g_tmu_io_ops, &g_tmu, (uint32_t)bidx,
	    g_tmu.fdt.banks[bidx].ver, &rise, &fall);
	if (g_tmu.irq_lock != NULL) {
		nami_kpi_spin_lock(g_tmu.irq_lock);
		g_tmu.irq_count++;
		if (stat != 0u) {
			g_tmu.last_intstat = stat;
		}
		nami_kpi_spin_unlock(g_tmu.irq_lock);
	}
}

/* ==========================================================================
 * Sampling & Thermal Cooling Policy
 * ========================================================================== */

static int
exynos_tmu_max2(int a, int b)
{
	return a > b ? a : b;
}

static int
exynos_tmu_sample_zone_locked(uint32_t zidx)
{
	const struct exynos_tmu_zone_info *zi = &g_tmu.fdt.zones[zidx];
	int32_t temp_mc = EXYNOS_TMU_TEMP_INVALID_MC;

	/* Prefer ACPM TMU IPC telemetry on GS201 when mailbox + SRAM are mapped. */
	if (g_tmu.acpm_mbox_va != 0u && g_tmu.acpm_sram_va != 0u) {
		uint32_t cmd[4];
		exynos_acpm_tmu_encode_req(EXYNOS_ACPM_TMU_IPC_READ_TEMP,
		    (uint8_t)zi->tzid, 0u, 0u, 0u, 0u, cmd);
		if (exynos_tmu_acpm_xfer(&g_tmu_io_ops, &g_tmu, &g_tmu.acpm_ctx, cmd)) {
			struct exynos_acpm_tmu_resp resp;
			bool ok = exynos_acpm_tmu_decode_resp(cmd, &resp) && resp.valid;
			if (!g_tmu.logged_first_acpm) {
				g_tmu.logged_first_acpm = true;
				printf("NAMI EXYNOS TMU: first acpm resp tz=%u raw=[%#x %#x %#x %#x] ok=%d mc=%d\n",
				    zi->tzid, cmd[0], cmd[1], cmd[2], cmd[3], ok ? 1 : 0, resp.temp_mc);
			}
			if (ok) {
				g_tmu.samples_acpm++;
				return exynos_tmu_mc_to_dc(resp.temp_mc);
			}
		}
	}

	/* Fallback to direct MMIO CURRENT_TEMP + TRIMINFO calibration. */
	if (zi->bank_idx < g_tmu.fdt.bank_count && g_tmu.bank_va[zi->bank_idx] != 0u) {
		if (exynos_tmu_hw_read_probe_mc(&g_tmu_io_ops, &g_tmu, zi->bank_idx,
		    &g_tmu.fdt.banks[zi->bank_idx], zi->probe_idx, &temp_mc)) {
			g_tmu.samples_mmio++;
			return exynos_tmu_mc_to_dc(temp_mc);
		}
	}

	return NAMI_THERMAL_TEMP_NONE;
}

static void
exynos_tmu_sample_all_locked(void)
{
	int big = NAMI_THERMAL_TEMP_NONE;
	int mid = NAMI_THERMAL_TEMP_NONE;
	int little = NAMI_THERMAL_TEMP_NONE;
	int gpu = NAMI_THERMAL_TEMP_NONE;
	int isp = NAMI_THERMAL_TEMP_NONE;
	int tpu = NAMI_THERMAL_TEMP_NONE;
	int aur = NAMI_THERMAL_TEMP_NONE;
	int tmax = NAMI_THERMAL_TEMP_NONE;

	for (uint32_t z = 0u; z < g_tmu.fdt.zone_count; z++) {
		int dc = exynos_tmu_sample_zone_locked(z);
		g_tmu.zone_dc[z] = dc;
		tmax = exynos_tmu_max2(tmax, dc);

		switch (g_tmu.fdt.zones[z].kind) {
		case EXYNOS_TMU_ZONE_BIG:
			big = exynos_tmu_max2(big, dc);
			break;
		case EXYNOS_TMU_ZONE_MID:
			mid = exynos_tmu_max2(mid, dc);
			break;
		case EXYNOS_TMU_ZONE_LITTLE:
			little = exynos_tmu_max2(little, dc);
			break;
		case EXYNOS_TMU_ZONE_G3D:
			gpu = exynos_tmu_max2(gpu, dc);
			break;
		case EXYNOS_TMU_ZONE_ISP:
			isp = exynos_tmu_max2(isp, dc);
			break;
		case EXYNOS_TMU_ZONE_TPU:
			tpu = exynos_tmu_max2(tpu, dc);
			break;
		case EXYNOS_TMU_ZONE_AUR:
			aur = exynos_tmu_max2(aur, dc);
			break;
		default:
			break;
		}
	}

	__atomic_store_n(&g_tmu.t_big, big, __ATOMIC_RELAXED);
	__atomic_store_n(&g_tmu.t_mid, mid, __ATOMIC_RELAXED);
	__atomic_store_n(&g_tmu.t_little, little, __ATOMIC_RELAXED);
	__atomic_store_n(&g_tmu.t_gpu, gpu, __ATOMIC_RELAXED);
	__atomic_store_n(&g_tmu.t_isp, isp, __ATOMIC_RELAXED);
	__atomic_store_n(&g_tmu.t_tpu, tpu, __ATOMIC_RELAXED);
	__atomic_store_n(&g_tmu.t_aur, aur, __ATOMIC_RELAXED);
	__atomic_store_n(&g_tmu.t_max, tmax, __ATOMIC_RELAXED);
}

static void
exynos_tmu_apply_policy_locked(void)
{
	int hot = exynos_tmu_max2(exynos_tmu_max2(g_tmu.t_big, g_tmu.t_mid),
	    exynos_tmu_max2(g_tmu.t_little, g_tmu.t_isp));
	if (g_tmu.tcap_mask & EXYNOS_TMU_TCAP_GPU_HOT) {
		hot = exynos_tmu_max2(hot, g_tmu.t_gpu);
	}

	int prev = g_tmu.level;
	int next = exynos_tmu_policy_step(prev, hot);
	g_tmu.level = next;

	uint32_t cpu_caps[3] = { 0u, 0u, 0u };
	uint32_t gpu_cap = 0u;
	exynos_tmu_policy_caps(next, cpu_caps, &gpu_cap);

	if (g_tmu.tcap_mask & EXYNOS_TMU_TCAP_CPU) {
		bool want_cap = (cpu_caps[0] != 0u || cpu_caps[1] != 0u || cpu_caps[2] != 0u);
		if (want_cap || g_tmu.cpu_capped) {
			unsigned nd = nami_cpufreq_ndom();
			for (unsigned d = 0u; d < 3u && d < nd; d++) {
				if (cpu_caps[d] != g_tmu.last_cpu_caps[d]) {
					(void)nami_cpufreq_bcl_cap(d, cpu_caps[d]);
					g_tmu.last_cpu_caps[d] = cpu_caps[d];
				}
			}
			g_tmu.cpu_capped = want_cap;
		}
	} else if (g_tmu.cpu_capped) {
		unsigned nd = nami_cpufreq_ndom();
		for (unsigned d = 0u; d < 3u && d < nd; d++) {
			(void)nami_cpufreq_bcl_cap(d, 0u);
			g_tmu.last_cpu_caps[d] = 0u;
		}
		g_tmu.cpu_capped = false;
	}

	if (g_tmu.tcap_mask & EXYNOS_TMU_TCAP_GPU) {
		if (gpu_cap != g_tmu.gpu_capped) {
			if (nami_gpu_level_cap(gpu_cap) == 0) {
				g_tmu.gpu_capped = gpu_cap;
			}
		}
	} else if (g_tmu.gpu_capped != 0u) {
		(void)nami_gpu_level_cap(0u);
		g_tmu.gpu_capped = 0u;
	}

	if (next != prev) {
		printf("NAMI EXYNOS TMU: level %d -> %d (hot=%d.%d C, cpu_caps=%u/%u/%u kHz, gpu_cap=%u)\n",
		    prev, next, hot / 10, (hot < 0 ? -hot : hot) % 10,
		    cpu_caps[0], cpu_caps[1], cpu_caps[2], gpu_cap);
	}
}

static void
exynos_tmu_poll_thread(__unused void *arg, __unused wait_result_t wr)
{
	uint32_t tick = 0u;
	for (;;) {
		if (g_tmu.lock != NULL) {
			nami_kpi_mtx_lock(g_tmu.lock);
		}
		exynos_tmu_sample_all_locked();
		exynos_tmu_apply_policy_locked();
		if ((tick % 30u) == 0u && g_tmu.t_max != NAMI_THERMAL_TEMP_NONE) {
			printf("NAMI EXYNOS TMU: big=%d mid=%d lit=%d gpu=%d isp=%d tpu=%d aur=%d max=%d dC lvl=%d\n",
			    g_tmu.t_big, g_tmu.t_mid, g_tmu.t_little, g_tmu.t_gpu,
			    g_tmu.t_isp, g_tmu.t_tpu, g_tmu.t_aur, g_tmu.t_max, g_tmu.level);
		}
		if (g_tmu.lock != NULL) {
			nami_kpi_mtx_unlock(g_tmu.lock);
		}
		tick++;
		nami_kpi_sleep_leeway_ms(g_tmu.period_ms ? g_tmu.period_ms : 1000u, 200u);
	}
}

/* ==========================================================================
 * struct nami_thermal_ops + Dynamic Sysctls
 * ========================================================================== */

static int
exynos_tmu_torch_dc(void)
{
	int isp = __atomic_load_n(&g_tmu.t_isp, __ATOMIC_RELAXED);
	if (isp != NAMI_THERMAL_TEMP_NONE) {
		return isp;
	}
	return __atomic_load_n(&g_tmu.t_max, __ATOMIC_RELAXED);
}

static const struct nami_thermal_ops g_exynos_tmu_ops = {
	NAMI_OPS_INIT(NAMI_THERMAL_OPS_ABI_VERSION, struct nami_thermal_ops),
	.torch_dc = exynos_tmu_torch_dc,
};

static int
sysctl_exynos_tmu_tcap(__unused struct sysctl_oid *oidp, __unused void *arg1,
    __unused int arg2, struct sysctl_req *req)
{
	int val = (int)g_tmu.tcap_mask;
	int changed = 0;
	int err = nami_kpi_sysctl_io_number(req, val, sizeof(val), &val, &changed);
	if (err != 0 || !changed) {
		return err;
	}
	if (val < 0 || val > (int)EXYNOS_TMU_TCAP_ALL) {
		return EINVAL;
	}
	if (g_tmu.lock != NULL) {
		nami_kpi_mtx_lock(g_tmu.lock);
	}
	g_tmu.tcap_mask = (unsigned)val & EXYNOS_TMU_TCAP_ALL;
	exynos_tmu_apply_policy_locked();
	if (g_tmu.lock != NULL) {
		nami_kpi_mtx_unlock(g_tmu.lock);
	}
	return 0;
}

static int
sysctl_exynos_tmu_stats(__unused struct sysctl_oid *oidp, __unused void *arg1,
    __unused int arg2, struct sysctl_req *req)
{
	char buf[256];
	int len = snprintf(buf, sizeof(buf),
	    "banks=%u zones=%u acpm=%u(ch=%u) lvl=%d tcap=%u max=%d big=%d mid=%d lit=%d gpu=%d isp=%d tpu=%d aur=%d acpm_rd=%u mmio_rd=%u irqs=%u",
	    g_tmu.fdt.bank_count, g_tmu.fdt.zone_count,
	    (g_tmu.acpm_mbox_va != 0u && g_tmu.acpm_sram_va != 0u) ? 1u : 0u,
	    g_tmu.fdt.acpm_channel, g_tmu.level, g_tmu.tcap_mask,
	    g_tmu.t_max, g_tmu.t_big, g_tmu.t_mid, g_tmu.t_little,
	    g_tmu.t_gpu, g_tmu.t_isp, g_tmu.t_tpu, g_tmu.t_aur,
	    g_tmu.samples_acpm, g_tmu.samples_mmio, g_tmu.irq_count);
	if (len < 0) {
		buf[0] = '\0';
	}
	return nami_kpi_sysctl_io_string(req, buf, sizeof(buf), 0, NULL);
}

static void
exynos_tmu_register_sysctls(void)
{
	(void)nami_kpi_sysctl_add_int("power", "temp_big", NAMI_SYSCTL_RD, &g_tmu.t_big,
	    "Exynos TMU BIG cluster, deci-degC");
	(void)nami_kpi_sysctl_add_int("power", "temp_mid", NAMI_SYSCTL_RD, &g_tmu.t_mid,
	    "Exynos TMU MID cluster, deci-degC");
	(void)nami_kpi_sysctl_add_int("power", "temp_little", NAMI_SYSCTL_RD, &g_tmu.t_little,
	    "Exynos TMU LITTLE cluster, deci-degC");
	(void)nami_kpi_sysctl_add_int("power", "temp_gpu", NAMI_SYSCTL_RD, &g_tmu.t_gpu,
	    "Exynos TMU G3D GPU, deci-degC");
	(void)nami_kpi_sysctl_add_int("power", "temp_isp", NAMI_SYSCTL_RD, &g_tmu.t_isp,
	    "Exynos TMU ISP/camera, deci-degC");
	(void)nami_kpi_sysctl_add_int("power", "temp_tpu", NAMI_SYSCTL_RD, &g_tmu.t_tpu,
	    "Exynos TMU TPU, deci-degC");
	(void)nami_kpi_sysctl_add_int("power", "temp_aur", NAMI_SYSCTL_RD, &g_tmu.t_aur,
	    "Exynos TMU AUR, deci-degC");
	(void)nami_kpi_sysctl_add_int("power", "temp_max", NAMI_SYSCTL_RD, &g_tmu.t_max,
	    "Exynos TMU hottest zone, deci-degC");
	(void)nami_kpi_sysctl_add_proc("power", "tcap", NAMI_SYSCTL_RW, "I",
	    NULL, 0, sysctl_exynos_tmu_tcap,
	    "Exynos TMU thermal cap mask (bit 0=CPU, bit 1=GPU, bit 2=GPU in hot)");
	(void)nami_kpi_sysctl_add_proc("power", "thermal_stats", NAMI_SYSCTL_RD, "A",
	    NULL, 0, sysctl_exynos_tmu_stats,
	    "Exynos TMU bank/zone telemetry and active thermal policy state");
}

/* ==========================================================================
 * Phased Startup Entries (NAMI_PHASE_BUS + NAMI_PHASE_PLATFORM)
 * ========================================================================== */

static void
exynos_tmu_probe_early(void)
{
	for (uint32_t z = 0u; z < EXYNOS_TMU_MAX_ZONES; z++) {
		g_tmu.zone_dc[z] = NAMI_THERMAL_TEMP_NONE;
	}
	g_tmu.t_big = NAMI_THERMAL_TEMP_NONE;
	g_tmu.t_mid = NAMI_THERMAL_TEMP_NONE;
	g_tmu.t_little = NAMI_THERMAL_TEMP_NONE;
	g_tmu.t_gpu = NAMI_THERMAL_TEMP_NONE;
	g_tmu.t_isp = NAMI_THERMAL_TEMP_NONE;
	g_tmu.t_tpu = NAMI_THERMAL_TEMP_NONE;
	g_tmu.t_aur = NAMI_THERMAL_TEMP_NONE;
	g_tmu.t_max = NAMI_THERMAL_TEMP_NONE;
	g_tmu.period_ms = 1000u;
	g_tmu.tcap_mask = EXYNOS_TMU_TCAP_ALL;

	if (!exynos_tmu_discover_fdt(&g_tmu.fdt)) {
		printf("NAMI EXYNOS TMU: absent in FDT, declining\n");
		nami_iface_decline("nami_thermal_ops", "no-exynos-tmu");
		return;
	}

	g_tmu.probed = true;
	(void)nami_thermal_register(&g_exynos_tmu_ops);
	printf("NAMI EXYNOS TMU: discovered %u bank(s), %u zone(s), acpm=%u(ch=%u)\n",
	    g_tmu.fdt.bank_count, g_tmu.fdt.zone_count,
	    g_tmu.fdt.has_acpm ? 1u : 0u, g_tmu.fdt.acpm_channel);
}

static void
exynos_tmu_start(void)
{
	if (!g_tmu.probed) {
		return;
	}

	uint32_t on = 1u;
	(void)PE_parse_boot_argn("namitherm", &on, sizeof(on));
	(void)PE_parse_boot_argn("namitcap", &g_tmu.tcap_mask, sizeof(g_tmu.tcap_mask));
	g_tmu.tcap_mask &= EXYNOS_TMU_TCAP_ALL;
	if (!on) {
		printf("NAMI EXYNOS TMU: disabled by boot-arg (namitherm=0)\n");
		return;
	}

	g_tmu.lock = nami_kpi_mtx_alloc("exynos_tmu");
	g_tmu.irq_lock = nami_kpi_spin_alloc("exynos_tmu_irq");

	unsigned mapped_banks = 0u;
	for (uint32_t b = 0u; b < g_tmu.fdt.bank_count; b++) {
		g_tmu.bank_va[b] = nami_kpi_io_map(g_tmu.fdt.banks[b].pa,
		    g_tmu.fdt.banks[b].size, NAMI_IO_MAP_DEVICE | NAMI_IO_MAP_PERMANENT);
		if (g_tmu.bank_va[b] != 0u) {
			mapped_banks++;
			exynos_tmu_hw_load_bank_cal(&g_tmu_io_ops, &g_tmu, b, &g_tmu.fdt.banks[b]);
			if (g_tmu.fdt.banks[b].irq_intid >= 32u) {
				(void)nami_kpi_irq_attach(g_tmu.fdt.banks[b].irq_intid,
				    NAMI_IRQ_LEVEL_HIGH, exynos_tmu_irq_handler, (void *)(uintptr_t)b);
			}
		}
	}

	/* Map ACPM mailbox + SRAM if discovered (or board-fallback properties exist). */
	uint64_t mbox_pa = g_tmu.fdt.acpm_mbox_pa;
	uint64_t sram_pa = g_tmu.fdt.acpm_sram_pa;
	if (mbox_pa == 0u) {
		(void)nami_board_prop_u64("acpm_mbox", &mbox_pa);
	}
	if (sram_pa == 0u) {
		(void)nami_board_prop_u64("acpm_sram", &sram_pa);
	}
	if (mbox_pa != 0u && sram_pa != 0u) {
		uint32_t sram_sz = g_tmu.fdt.acpm_sram_size
		    ? g_tmu.fdt.acpm_sram_size : EXYNOS_ACPM_SRAM_DEFAULT_SIZE;
		g_tmu.acpm_mbox_va = nami_kpi_io_map(mbox_pa, 0x1000u,
		    NAMI_IO_MAP_DEVICE | NAMI_IO_MAP_PERMANENT);
		g_tmu.acpm_sram_va = nami_kpi_io_map(sram_pa, sram_sz,
		    NAMI_IO_MAP_DEVICE | NAMI_IO_MAP_PERMANENT);
		if (g_tmu.acpm_mbox_va != 0u && g_tmu.acpm_sram_va != 0u) {
			g_tmu.acpm_ctx.sram_size    = sram_sz;
			g_tmu.acpm_ctx.initdata_off = g_tmu.fdt.acpm_initdata_off
			    ? g_tmu.fdt.acpm_initdata_off : EXYNOS_ACPM_INITDATA_DEFAULT_OFF;
			g_tmu.acpm_ctx.channel      = g_tmu.fdt.acpm_channel
			    ? g_tmu.fdt.acpm_channel : EXYNOS_GS201_ACPM_TMU_CH;
			g_tmu.acpm_ctx.seq          = 1u;
			g_tmu.acpm_ctx.max_poll_us  = 20000u;
			/* Send ACPM_TMU_INIT once (matching upstream exynos-acpm-tmu.c). */
			uint32_t init_cmd[4];
			exynos_acpm_tmu_encode_req(EXYNOS_ACPM_TMU_IPC_INIT, 0u, 0u, 0u, 0u, 0u, init_cmd);
			bool init_ok = exynos_tmu_acpm_xfer(&g_tmu_io_ops, &g_tmu, &g_tmu.acpm_ctx, init_cmd);
			printf("NAMI EXYNOS TMU: acpm init ch=%u ok=%d resp=[%#x %#x]\n",
			    g_tmu.acpm_ctx.channel, init_ok ? 1 : 0, init_cmd[0], init_cmd[1]);
		} else {
			g_tmu.acpm_mbox_va = 0u;
			g_tmu.acpm_sram_va = 0u;
		}
	}

	if (mapped_banks == 0u && g_tmu.acpm_mbox_va == 0u) {
		printf("NAMI EXYNOS TMU: MMIO/ACPM map failed, skipping\n");
		return;
	}

	exynos_tmu_register_sysctls();

	g_tmu.running = true;
	thread_t thr = THREAD_NULL;
	if (kernel_thread_start(exynos_tmu_poll_thread, NULL, &thr) == KERN_SUCCESS &&
	    thr != THREAD_NULL) {
		thread_deallocate(thr);
	}
	printf("NAMI EXYNOS TMU: active (%u/%u banks mapped, acpm=%u, tcap=%u)\n",
	    mapped_banks, g_tmu.fdt.bank_count,
	    (g_tmu.acpm_mbox_va != 0u) ? 1u : 0u, g_tmu.tcap_mask);
}

NAMI_STARTUP_ENTRY(NAMI_PHASE_BUS, "exynos-tmu-ops", exynos_tmu_probe_early);
NAMI_STARTUP_ENTRY(NAMI_PHASE_PLATFORM, "exynos-tmu", exynos_tmu_start);
