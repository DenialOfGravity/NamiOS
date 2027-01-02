/*
 * nami_cs40l26.c — Standalone portable pure-C Cirrus Logic CS40L26A/B smart
 * LRA haptic IC driver kext (SYS-78 Phase 5).
 *
 * Out-of-tree (`in_tree = false`), `class = "portable"`, KPI ABI v2, zero
 * peer kext dependencies (`depends = []`), zero `FROM_MACROS`, zero private
 * Apple exports.
 *
 * Communicates strictly through vendor-neutral core/ interfaces:
 *   - `core/nami_fdt.h`    (`cirrus,cs40l26a` / `cirrus,cs40l26b` / `cirrus,cs40l26`)
 *   - `core/nami_bus.h`    (`nami_i2c_*`, `nami_gpio_*`, `nami_vreg_*`)
 *   - `core/nami_haptic.h` (`struct nami_haptic_ops`, `NAMI_OPS_INIT`)
 *   - `core/nami_iface.h`  (`nami_iface_decline("nami_haptic_ops", "no-fdt-node")`)
 *   - `core/nami_kpi.h`    (portable mutex, thread, sleep/delay, dynamic sysctl)
 *
 * Cleanly declines with one log line when no CS40L26 node exists in live FDT
 * (e.g., Pixel 5 / Qualcomm or QEMU virt).
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

#include "nami_abi.h"
#include "nami_bus.h"
#include "nami_fdt.h"
#include "nami_haptic.h"
#include "nami_iface.h"
#include "nami_kpi.h"
#include "nami_startup.h"

#include "nami_cs40l26_hw.h"

extern kern_return_t thread_terminate(thread_t);
extern void thread_deallocate(thread_t);

struct cs40l26_state {
	bool                    probed;
	bool                    ready;
	bool                    dead;
	bool                    hibernating;
	struct cs40l26_fdt_info fdt;

	nami_i2c_bus_t         *bus;
	nami_kpi_mtx_t          lock;

	uint32_t                devid;
	uint32_t                revid;
	uint32_t                bus_khz;

	/* Pending newest-wins request: (ms & 0xffff) | ((strength & 0xff) << 16) */
	uint32_t                pending_req;
	int                     req_chan;

	/* Telemetry counters */
	uint32_t                reqs_total;
	uint32_t                drives_ok;
	uint32_t                stops_ok;
	uint32_t                wake_count;
	uint32_t                fault_count;
	uint32_t                last_fault_mask;
	uint32_t                io_errors;
};

static struct cs40l26_state g_cs40;

/* ==========================================================================
 * Vendor-Neutral Bus Transport Callbacks (core/nami_bus.h)
 * ========================================================================== */

static int
cs40l26_bus_i2c_xfer(void *ctx, const uint8_t *tx, unsigned tx_len,
    uint8_t *rx, unsigned rx_len)
{
	struct cs40l26_state *st = (struct cs40l26_state *)ctx;
	if (st == NULL || st->bus == NULL) {
		return -ENODEV;
	}
	int err = nami_i2c_write_read(st->bus, st->fdt.i2c_addr, tx, tx_len, rx, rx_len);
	if (err != 0) {
		return (err > 0) ? -err : err;
	}
	return 0;
}

static void
cs40l26_bus_delay_us(void *ctx, uint32_t us)
{
	(void)ctx;
	if (us >= 1000u) {
		nami_kpi_sleep_ms(us / 1000u);
		us %= 1000u;
	}
	if (us > 0u) {
		nami_kpi_delay_us(us);
	}
}

static const struct cs40l26_io_ops g_cs40_io = {
	.i2c_xfer = cs40l26_bus_i2c_xfer,
	.delay_us = cs40l26_bus_delay_us,
};

/* ==========================================================================
 * Reset GPIO & Power Rail Bring-Up (core/nami_bus.h)
 * ========================================================================== */

static nami_gpio_ctrl_t *
cs40l26_resolve_gpio_ctrl(uint32_t phandle, uint64_t ctrl_pa)
{
	nami_gpio_ctrl_t *ctrl = NULL;
	if (phandle != 0u) {
		ctrl = nami_gpio_find_by_phandle(phandle);
	}
	if (ctrl == NULL && ctrl_pa != 0u) {
		ctrl = nami_gpio_find_by_pa(ctrl_pa);
	}
	if (ctrl == NULL) {
		ctrl = nami_gpio_default();
	}
	return ctrl;
}

static void
cs40l26_power_and_reset(void)
{
	if (g_cs40.fdt.has_vdd_supply && g_cs40.fdt.vdd_supply[0] != '\0') {
		(void)nami_vreg_enable(g_cs40.fdt.vdd_supply, g_cs40.fdt.vdd_min_mv);
	}
	if (!g_cs40.fdt.has_rst_gpio) {
		return;
	}
	nami_gpio_ctrl_t *gctrl = cs40l26_resolve_gpio_ctrl(
	    g_cs40.fdt.rst_phandle, g_cs40.fdt.rst_ctrl_pa);
	if (gctrl == NULL || !nami_gpio_ctrl_pin_ready(gctrl, g_cs40.fdt.rst_pin)) {
		return;
	}
	/* Pulse reset asserted then deasserted so Halo DSP ROM enters clean boot */
	uint32_t assert_lvl = g_cs40.fdt.rst_active_low ? NAMI_GPIO_OUT_LOW : NAMI_GPIO_OUT_HIGH;
	uint32_t deassert_lvl = g_cs40.fdt.rst_active_low ? NAMI_GPIO_OUT_HIGH : NAMI_GPIO_OUT_LOW;
	(void)nami_gpio_ctrl_config(gctrl, g_cs40.fdt.rst_pin,
	    NAMI_GPIO_DIR_OUT | assert_lvl, NAMI_GPIO_PULL_NONE, 2u, 0u);
	nami_kpi_sleep_ms(2u);
	(void)nami_gpio_ctrl_config(gctrl, g_cs40.fdt.rst_pin,
	    NAMI_GPIO_DIR_OUT | deassert_lvl, NAMI_GPIO_PULL_NONE, 2u, 0u);
	nami_kpi_sleep_ms(5u);
}

/* ==========================================================================
 * Hardware Probe, Init & Safe Fault Recovery
 * ========================================================================== */

static bool
cs40l26_open_and_init_locked(void)
{
	nami_i2c_bus_t *bus = NULL;
	if (g_cs40.fdt.bus_phandle != 0u) {
		bus = nami_i2c_open_by_phandle(g_cs40.fdt.bus_phandle,
		    g_cs40.fdt.bus_khz, NAMI_I2C_OPEN_LATCH_FAIL);
	}
	if (bus == NULL && g_cs40.fdt.bus_pa != 0u) {
		bus = nami_i2c_open_by_fdt_pa(g_cs40.fdt.bus_pa,
		    g_cs40.fdt.bus_khz, NAMI_I2C_OPEN_LATCH_FAIL);
	}
	if (bus == NULL) {
		printf("NAMI HAPTIC CS40L26: I2C bus @%#llx unavailable, skipping\n",
		    (unsigned long long)g_cs40.fdt.bus_pa);
		return false;
	}
	g_cs40.bus = bus;
	g_cs40.bus_khz = nami_i2c_get_khz(bus);

	uint32_t devid = 0u, revid = 0u;
	int err = cs40l26_hw_probe_id(&g_cs40_io, &g_cs40, &devid, &revid);
	if (err != 0) {
		printf("NAMI HAPTIC CS40L26: probe @%#x failed (err=%d devid=%#x)\n",
		    g_cs40.fdt.i2c_addr, err, devid);
		nami_i2c_close(g_cs40.bus);
		g_cs40.bus = NULL;
		return false;
	}
	g_cs40.devid = devid;
	g_cs40.revid = revid;

	(void)cs40l26_hw_wait_boot_done(&g_cs40_io, &g_cs40, 20u);

	struct cs40l26_irq_snapshot irq_snap;
	if (cs40l26_hw_clear_irqs(&g_cs40_io, &g_cs40, &irq_snap) == 0 &&
	    irq_snap.fault_mask != 0u) {
		g_cs40.fault_count++;
		g_cs40.last_fault_mask = irq_snap.fault_mask;
		(void)cs40l26_hw_release_error(&g_cs40_io, &g_cs40);
	}

	err = cs40l26_hw_configure(&g_cs40_io, &g_cs40, &g_cs40.fdt);
	if (err != 0) {
		printf("NAMI HAPTIC CS40L26: configure failed (err=%d)\n", err);
		nami_i2c_close(g_cs40.bus);
		g_cs40.bus = NULL;
		return false;
	}

	(void)cs40l26_hw_allow_hibernate(&g_cs40_io, &g_cs40);
	g_cs40.hibernating = true;
	g_cs40.ready = true;
	printf("NAMI HAPTIC CS40L26: %s rev=%#x ready @%#llx addr=%#x (%u kHz, f0=%u Hz, boost=%u mV)\n",
	    cs40l26_devid_name(g_cs40.devid), g_cs40.revid,
	    (unsigned long long)g_cs40.fdt.bus_pa, g_cs40.fdt.i2c_addr,
	    g_cs40.bus_khz, cs40l26_f0_q14_to_hz(g_cs40.fdt.f0_q14),
	    g_cs40.fdt.boost_mv);
	return true;
}

static void
cs40l26_check_faults_locked(void)
{
	struct cs40l26_irq_snapshot snap;
	if (cs40l26_hw_clear_irqs(&g_cs40_io, &g_cs40, &snap) == 0 &&
	    snap.fault_mask != 0u) {
		g_cs40.fault_count++;
		g_cs40.last_fault_mask = snap.fault_mask;
		(void)cs40l26_hw_stop(&g_cs40_io, &g_cs40);
		(void)cs40l26_hw_release_error(&g_cs40_io, &g_cs40);
	}
}

/* ==========================================================================
 * Worker Thread (newest-wins playback + thermal duty cap + auto-hibernate)
 * ========================================================================== */

static void
cs40l26_worker_thread(__unused void *arg, __unused wait_result_t wr)
{
	cs40l26_power_and_reset();

	nami_kpi_mtx_lock(g_cs40.lock);
	bool ok = cs40l26_open_and_init_locked();
	nami_kpi_mtx_unlock(g_cs40.lock);
	if (!ok) {
		goto out;
	}

	uint32_t mode = 1u;
	(void)PE_parse_boot_argn("namihaptic", &mode, sizeof(mode));
	if (mode >= 2u) {
		/* Optional boot-arg buzz probe (namihaptic=2) */
		struct cs40l26_waveform_plan boot_plan;
		if (cs40l26_select_waveform(80u, 127u, false, &boot_plan)) {
			nami_kpi_mtx_lock(g_cs40.lock);
			if (cs40l26_hw_play_waveform(&g_cs40_io, &g_cs40, &boot_plan, true) == 0) {
				g_cs40.hibernating = false;
				g_cs40.wake_count++;
				g_cs40.drives_ok++;
			}
			nami_kpi_mtx_unlock(g_cs40.lock);
			nami_kpi_sleep_ms(80u);
			nami_kpi_mtx_lock(g_cs40.lock);
			(void)cs40l26_hw_stop(&g_cs40_io, &g_cs40);
			(void)cs40l26_hw_allow_hibernate(&g_cs40_io, &g_cs40);
			g_cs40.hibernating = true;
			g_cs40.stops_ok++;
			nami_kpi_mtx_unlock(g_cs40.lock);
		}
	}

	bool active = false;
	uint64_t until = 0u, on_since = 0u, rest_until = 0u;
	uint64_t max_on = 0u;
	nanoseconds_to_absolutetime((uint64_t)CS40L26_MAX_ON_MS * NSEC_PER_MSEC, &max_on);

	while (g_cs40.ready && !g_cs40.dead) {
		uint64_t now = mach_absolute_time();
		uint64_t deadline = 0u;
		if (active) {
			deadline = until;
		} else {
			clock_interval_to_deadline(60000u, NSEC_PER_MSEC, &deadline);
		}

		(void)assert_wait_deadline(&g_cs40.req_chan, THREAD_UNINT, deadline);
		if (__atomic_load_n(&g_cs40.pending_req, __ATOMIC_ACQUIRE) != 0u ||
		    (active && now >= until)) {
			(void)nami_kpi_clear_wait(current_thread(), THREAD_AWAKENED);
		} else {
			thread_block(THREAD_CONTINUE_NULL);
		}

		now = mach_absolute_time();
		uint32_t req = __atomic_exchange_n(&g_cs40.pending_req, 0u, __ATOMIC_ACQ_REL);
		if (req != 0u && now >= rest_until) {
			unsigned ms = req & 0xFFFFu;
			unsigned strength = (req >> 16) & 0xFFu;
			struct cs40l26_waveform_plan plan;
			if (cs40l26_select_waveform(ms, strength, false, &plan)) {
				uint64_t t = 0u;
				clock_interval_to_deadline(plan.timeout_ms, NSEC_PER_MSEC, &t);

				nami_kpi_mtx_lock(g_cs40.lock);
				bool need_wake = g_cs40.hibernating;
				int err = cs40l26_hw_play_waveform(&g_cs40_io, &g_cs40, &plan, need_wake);
				if (err == 0) {
					if (need_wake) {
						g_cs40.hibernating = false;
						g_cs40.wake_count++;
					}
					g_cs40.drives_ok++;
					if (!active) {
						active = true;
						on_since = now;
						until = t;
					} else if (t > until) {
						until = t;
					}
				} else {
					g_cs40.io_errors++;
					cs40l26_check_faults_locked();
					if (g_cs40.io_errors >= 8u) {
						g_cs40.dead = true;
					}
				}
				nami_kpi_mtx_unlock(g_cs40.lock);
			}
		}

		if (active && (now >= until || g_cs40.dead || (now - on_since) >= max_on)) {
			nami_kpi_mtx_lock(g_cs40.lock);
			if (cs40l26_hw_stop(&g_cs40_io, &g_cs40) == 0) {
				g_cs40.stops_ok++;
			}
			cs40l26_check_faults_locked();
			(void)cs40l26_hw_allow_hibernate(&g_cs40_io, &g_cs40);
			g_cs40.hibernating = true;
			nami_kpi_mtx_unlock(g_cs40.lock);

			if ((now - on_since) >= max_on) {
				rest_until = now + max_on;
			}
			active = false;
		}
	}

out:
	(void)thread_terminate(current_thread());
	thread_block(THREAD_CONTINUE_NULL);
}

/* ==========================================================================
 * struct nami_haptic_ops (core/nami_haptic.h)
 * ========================================================================== */

static int
cs40l26_haptic_drive(unsigned ms, unsigned strength)
{
	if (!g_cs40.ready || g_cs40.dead) {
		return ENXIO;
	}
	if (ms == 0u) {
		ms = 1u;
	} else if (ms > CS40L26_MAX_DURATION_MS) {
		ms = CS40L26_MAX_DURATION_MS;
	}
	strength = cs40l26_clamp_strength(strength);

	__atomic_store_n(&g_cs40.pending_req,
	    (uint32_t)(ms & 0xFFFFu) | ((uint32_t)(strength & 0xFFu) << 16),
	    __ATOMIC_RELEASE);
	__atomic_fetch_add(&g_cs40.reqs_total, 1u, __ATOMIC_RELAXED);
	(void)thread_wakeup_prim((event_t)&g_cs40.req_chan, FALSE, THREAD_AWAKENED);
	return 0;
}

static int
cs40l26_haptic_request(unsigned ms, unsigned strength)
{
	if (!g_cs40.ready || g_cs40.dead) {
		return ENXIO;
	}
	if (ms == 0u || ms > CS40L26_MAX_DURATION_MS) {
		ms = CS40L26_DEFAULT_REQ_MS;
	}
	if (strength == 0u || strength > CS40L26_STRENGTH_MAX) {
		strength = CS40L26_STRENGTH_MAX;
	}
	return cs40l26_haptic_drive(ms, strength);
}

static const struct nami_haptic_ops g_cs40l26_haptic_ops = {
	NAMI_OPS_INIT(NAMI_HAPTIC_OPS_ABI_VERSION, struct nami_haptic_ops),
	.drive   = cs40l26_haptic_drive,
	.request = cs40l26_haptic_request,
};

/* ==========================================================================
 * Dynamic Portable Sysctls (nami.audio.haptic & nami.audio.haptic_stats)
 * ========================================================================== */

static int
sysctl_cs40l26_haptic(__unused struct sysctl_oid *oidp, __unused void *arg1,
    __unused int arg2, struct sysctl_req *req)
{
	int value = (int)__atomic_load_n(&g_cs40.reqs_total, __ATOMIC_RELAXED);
	int changed = 0;
	int err = nami_kpi_sysctl_io_number(req, value, sizeof(value), &value, &changed);
	if (err != 0 || !changed) {
		return err;
	}
	return cs40l26_haptic_request((unsigned)value & 0xFFFFu, ((unsigned)value >> 16) & 0xFFu);
}

static int
sysctl_cs40l26_stats(__unused struct sysctl_oid *oidp, __unused void *arg1,
    __unused int arg2, struct sysctl_req *req)
{
	char buf[256];
	int len = snprintf(buf, sizeof(buf),
	    "chip=%s devid=%#x rev=%#x ready=%u dead=%u bus=%#llx addr=%#x khz=%u f0=%u redc=%#x boost=%u reqs=%u ok=%u stops=%u wakes=%u faults=%u(last=%#x) errs=%u",
	    cs40l26_devid_name(g_cs40.devid), g_cs40.devid, g_cs40.revid,
	    g_cs40.ready ? 1u : 0u, g_cs40.dead ? 1u : 0u,
	    (unsigned long long)g_cs40.fdt.bus_pa, g_cs40.fdt.i2c_addr,
	    g_cs40.bus_khz, cs40l26_f0_q14_to_hz(g_cs40.fdt.f0_q14),
	    g_cs40.fdt.redc_raw, g_cs40.fdt.boost_mv,
	    g_cs40.reqs_total, g_cs40.drives_ok, g_cs40.stops_ok,
	    g_cs40.wake_count, g_cs40.fault_count, g_cs40.last_fault_mask,
	    g_cs40.io_errors);
	if (len < 0) {
		buf[0] = '\0';
	}
	return nami_kpi_sysctl_io_string(req, buf, sizeof(buf), 0, NULL);
}

/* ==========================================================================
 * Phased Startup Entries (NAMI_PHASE_BUS + NAMI_PHASE_GRAPHICS)
 * ========================================================================== */

static void
cs40l26_probe_early(void)
{
	if (!cs40l26_discover_fdt(&g_cs40.fdt)) {
		printf("NAMI HAPTIC CS40L26: absent in FDT, declining\n");
		nami_iface_decline("nami_haptic_ops", "no-fdt-node");
		return;
	}
	g_cs40.probed = true;
	(void)nami_haptic_register(&g_cs40l26_haptic_ops);
	printf("NAMI HAPTIC CS40L26: FDT bound bus=%#llx addr=%#x khz=%u f0=%u Hz redc=%#x boost=%u mV\n",
	    (unsigned long long)g_cs40.fdt.bus_pa, g_cs40.fdt.i2c_addr,
	    g_cs40.fdt.bus_khz, cs40l26_f0_q14_to_hz(g_cs40.fdt.f0_q14),
	    g_cs40.fdt.redc_raw, g_cs40.fdt.boost_mv);
}

static void
cs40l26_start(void)
{
	if (!g_cs40.probed) {
		return;
	}
	uint32_t mode = 1u;
	(void)PE_parse_boot_argn("namihaptic", &mode, sizeof(mode));
	if (mode == 0u) {
		printf("NAMI HAPTIC CS40L26: disabled by boot-arg (namihaptic=0)\n");
		return;
	}

	g_cs40.lock = nami_kpi_mtx_alloc("nami_cs40l26");
	if (g_cs40.lock == NULL) {
		printf("NAMI HAPTIC CS40L26: mutex alloc failed\n");
		return;
	}

	(void)nami_kpi_sysctl_add_proc("audio", "haptic",
	    NAMI_SYSCTL_RW | NAMI_SYSCTL_ANYBODY, "I", NULL, 0,
	    sysctl_cs40l26_haptic,
	    "CS40L26 haptics: write ms | strength << 16");
	(void)nami_kpi_sysctl_add_proc("audio", "haptic_stats",
	    NAMI_SYSCTL_RD, "A", NULL, 0,
	    sysctl_cs40l26_stats,
	    "CS40L26 haptic driver hardware and telemetry status");

	thread_t thr = THREAD_NULL;
	if (nami_kpi_kernel_thread_start_priority(cs40l26_worker_thread, NULL, 92, &thr) == KERN_SUCCESS &&
	    thr != THREAD_NULL) {
		thread_deallocate(thr);
	}
}

NAMI_STARTUP_ENTRY(NAMI_PHASE_BUS, "cs40l26-ops", cs40l26_probe_early);
NAMI_STARTUP_ENTRY(NAMI_PHASE_GRAPHICS, "cs40l26-haptic", cs40l26_start);
