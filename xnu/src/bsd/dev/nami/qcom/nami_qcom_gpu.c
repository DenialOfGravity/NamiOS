/*
 * The Adreno 640 in the kernel: the environment for the shared core
 * (sweet_a6xx.c, also built into the userland tool phone/gpu), bring-up in
 * a kernel thread, and the display's per-frame GPU blit
 * (iokit/Kernel/arm/SweetFramebuffer.cpp).
 *
 * Boot-arg sweetgpu=1 enables it. Firmware comes in the device tree as
 * /chosen properties "gpufw,<file>" (tools/mkpayload.py --gpufw DIR): the
 * GMU image, the SQE microcode and the zap shader (mdt + b02).
 *
 * Present: iOS's swapped IOSurface (1125x2436 BGRA, 4608-byte rows) is
 * mapped into the GPU once per surface (4 cached slots at 4 GB + n * 16 MB)
 * and blitted, scaled to fit and bilinear, into the panel memory, whose rows
 * the display engine then reads with a 4352-byte stride (the 2D engine's
 * destination pitch is in 64-byte units; ABL's 4320 is not one).
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include <sys/sysctl.h>
#include "nami_a6xx.h"
#include "nami_qcom_chip.h"
#include "nami_gpu_internal.h"
#include "nami_fdt.h"
#include "nami_stall.h"    /* 1311 */
#include "nami_display_mask.h"
#include "nami_trace.h"  /* 0994 */
/* 1317: the GPU's LLCC slices (bsd/dev/sweet_llcc.c) */
extern int sweet_gpu_llcc;
void sweet_llcc_gpu_program(uint64_t cb);
int sweet_llcc_info(char *buf, size_t len);

int sweet_gpu_pool_alloc_owned_quiet(uint64_t bytes, uint64_t *pa, int owner, int *zeroed, bool quiet);
void sweet_gpu_pool_free(uint64_t pa, uint64_t bytes);
#include "nami_runtime.h"
extern int sweet_gpu_pool_log;
extern kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *);
extern void thread_deallocate(thread_t);
extern kern_return_t thread_terminate(thread_t);
extern int vprintf(const char *fmt, va_list ap);
#include "nami_qcom_soc.h"
#include "nami_surface.h"

void sweet_gpu_init(void);
#include <pexpert/arm64/nami_board.h>
#include "nami_kpi.h"
#define GPU_TRAIL_SIZE	0x10000u
bool sweet_gpu_ready(void);

/* Panel mapping for touch (SweetHID.cpp): zero extents = CPU crop, otherwise the GPU's fitted rectangle. */
#include "nami_display.h"
#include "nami_gpu.h"
#include "nami_cpufreq.h"

struct a6_gpu sweet_gpu_dev;
#define gpu sweet_gpu_dev
static vm_offset_t pool_kva;
static bool pool_is_wc, pt_is_wc, preempt_is_wc;
/* More GPU page tables than the pool's arena (~250 tables = 500 MB mapped): 2048 more (4 GB) */
#define PT_EXTRA_SIZE   0x800000ULL
static vm_offset_t pt_kva;
static uint64_t pt_pa;
static vm_offset_t preempt_kva;		/* GPU-13/GPU-54: WC kernel VA for gpu.preempt_pa (20 MB for 4 rings) */
static volatile int preempt_spin;

unsigned long a6_preempt_lock(void);
void a6_preempt_unlock(unsigned long flags);

unsigned long
a6_preempt_lock(void)
{
	boolean_t ie = ml_set_interrupts_enabled(FALSE);
	while (__atomic_test_and_set(&preempt_spin, __ATOMIC_ACQUIRE)) {
		__asm__ volatile ("yield" ::: "memory");
	}
	return (unsigned long)ie;
}

void
a6_preempt_unlock(unsigned long flags)
{
	__atomic_clear(&preempt_spin, __ATOMIC_RELEASE);
	ml_set_interrupts_enabled((boolean_t)flags);
}
volatile bool sweet_gpu_is_ready;
#define gpu_ready sweet_gpu_is_ready
static volatile bool gpu_slumbering;
/* GPU-48 B2: lock-free reader gate preventing uncached GREG(0x0980/0x0981) reads during a6_slumber()/a6_recover().
 * Bit 31 (GPU_TS_BLOCKED) blocks new readers; bits 0..30 count active in-flight a6_timestamp() readers.
 * Starts blocked until gpu_ready becomes true; transitions are serialized under sweet_gpu_lock. */
#define GPU_TS_BLOCKED  0x80000000u
static volatile uint32_t gpu_ts_gate = GPU_TS_BLOCKED;

static void
gpu_ts_block_locked(void)
{
	__atomic_fetch_or(&gpu_ts_gate, GPU_TS_BLOCKED, __ATOMIC_ACQ_REL);
	while ((__atomic_load_n(&gpu_ts_gate, __ATOMIC_ACQUIRE) & ~GPU_TS_BLOCKED) != 0) {
		nami_kpi_delay_us(1);
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}

static void
gpu_ts_unblock_locked(void)
{
	__asm__ volatile ("dsb sy" ::: "memory");
	__atomic_fetch_and(&gpu_ts_gate, ~GPU_TS_BLOCKED, __ATOMIC_RELEASE);
}

static int gpu_slumber_cfg = 1;        /* KMV-08: kern.sweet_gpu_slumber default 1 */
static uint32_t gpu_slumber_cnt, gpu_wake_cnt, gpu_slumber_err, gpu_last_wake_ms;
/*
 * GPU-07: GMU pre-wake. A6xx slumber exit (a6_wake: GMU boot + GX/CX GDSC up) takes ~285-290 ms on SM7250. It used
 * to start only once the display was on (the bus PM tick woke the DCVS thread) or synchronously inside the first
 * submit after it (gpu_note_submit_locked, under sweet_gpu_lock), so backboardd's first frame after a power-key
 * wake waited ~290 ms and the GPU was up only ~360 ms after "display on" (r27-68: key 802.081, display on 802.217,
 * wake done 802.579). sweet_gpu_prewake() (SweetHID: power/volume key down or a touch down while the display is
 * off) only flags the DCVS thread, which wakes the GMU in parallel with the panel's power-up. A wake while the
 * display stays off also restarts the 1 s idle count, so the GMU no longer slumbers again ~100 ms after a
 * background client's wake (801.846 wake -> 801.957 slumber) only to pay another 290 ms on the next submit.
 * kern.sweet_gpu_prewake 0 turns the pre-wake off.
 */
static volatile bool gpu_prewake_req;
static volatile uint64_t gpu_prewake_hold_until;  /* no slumber before this (1 s after a key/touch down) */
static int gpu_prewake_cfg = 1;
static uint32_t gpu_prewake_cnt;
static int dcvs_chan;
static uint32_t back_fence;
static int tlbva_cpre;
static int gpu_irq_chan;                /* 0999: fence waiters asleep until the GPU interrupt */
nami_kpi_mtx_t sweet_gpu_lock;

/* GPU-54 G1.4: cross-process NamiSharedEvent fence-completion signal queue.
 * Never nested inside sweet_gpu_lock; woken lock-free from gpu_irq() & gpu_recover_locked(). */
extern void nami_shared_event_signal(void *ev, uint64_t value);
extern void nami_shared_event_release(void *ev);

#define NAMI_GPU_EVENT_SIG_MAX  256u
struct gpu_event_sig {
	void     *ev;          /* retained NamiSharedEvent * */
	uint64_t  value;
	uint32_t  fence;       /* ring-tagged GPU fence */
	uint64_t  queued_abs;
	bool      active;
};
static nami_kpi_mtx_t gpu_event_lock;
static struct gpu_event_sig gpu_event_sigs[NAMI_GPU_EVENT_SIG_MAX];
static volatile uint32_t gpu_event_active_count;
static int gpu_event_chan;
static bool gpu_event_thread_up;
static volatile uint64_t gpu_event_st_queued, gpu_event_st_signaled, gpu_event_st_immediate;
static volatile uint64_t gpu_event_st_fallback_sync, gpu_event_st_stale;

/* ---- environment for sweet_a6xx.c ---- */

#define GPU_WIN		0x200000ULL
#define GPU_MAPS	24

static struct {
	vm_offset_t va;
	uint64_t win;
} gpu_map[GPU_MAPS];

/* Device windows (2 MB, kept for good: only a handful of register blocks). */
static volatile uint32_t *
gpu_io(uint64_t pa)
{
	uint64_t win = pa & ~(GPU_WIN - 1);
	for (unsigned i = 0; i < GPU_MAPS; i++) {
		if (gpu_map[i].va && gpu_map[i].win == win) {
			return (volatile uint32_t *)(gpu_map[i].va + (pa - win));
		}
		if (!gpu_map[i].va) {
			gpu_map[i].va = nami_kpi_io_map(win, GPU_WIN, NAMI_IO_MAP_DEVICE);
			gpu_map[i].win = win;
			return gpu_map[i].va ? (volatile uint32_t *)(gpu_map[i].va + (pa - win)) : NULL;
		}
	}
	panic("sweet_gpu: out of device windows at 0x%llx", pa);
}

bool
sweet_gpu_in_pool(uint64_t pa, size_t len)
{
	return (pool_kva && pa >= gpu.pool_pa && pa + len <= gpu.pool_pa + A6_POOL_SIZE) ||
	       (pt_kva && pa >= pt_pa && pa + len <= pt_pa + PT_EXTRA_SIZE) ||
	       (preempt_kva && gpu.preempt_pa && gpu.preempt_size &&
	        pa >= gpu.preempt_pa && pa + len <= gpu.preempt_pa + gpu.preempt_size);
}

/* kernel VA of pool, page-table, or preemption-record memory (in_pool) */
static vm_offset_t
pool_addr(uint64_t pa)
{
	if (pool_kva && pa >= gpu.pool_pa && pa < gpu.pool_pa + A6_POOL_SIZE) {
		return pool_kva + (pa - gpu.pool_pa);
	}
	if (preempt_kva && gpu.preempt_pa && gpu.preempt_size &&
	    pa >= gpu.preempt_pa && pa < gpu.preempt_pa + gpu.preempt_size) {
		return preempt_kva + (pa - gpu.preempt_pa);
	}
	return pt_kva + (pa - pt_pa);
}

uint64_t
a6_pt_extra(uint32_t n)
{
	return pt_kva && (n + 1) * 0x1000ULL <= PT_EXTRA_SIZE ? pt_pa + n * 0x1000ULL : 0;
}

uint32_t
a6_rd(uint64_t pa)
{
	uint32_t v;
	if (sweet_gpu_in_pool(pa, 4)) {
		(void)a6_read(pa, &v, 4);
		return v;
	}
	volatile uint32_t *r = gpu_io(pa);
	nami_mmio_enter("gpu_rd", pa);        /* 1311: GPU/GMU/MDP registers */
	v = *r;
	__asm__ volatile ("dmb oshld" ::: "memory");
	nami_mmio_exit();
	return v;
}

void
a6_wr(uint64_t pa, uint32_t v)
{
	if (sweet_gpu_in_pool(pa, 4)) {
		(void)a6_write(pa, &v, 4);
		return;
	}
	volatile uint32_t *r = gpu_io(pa);
	nami_mmio_enter("gpu_wr", pa);        /* 1311 */
	__asm__ volatile ("dmb oshst" ::: "memory");
	*r = v;
	__asm__ volatile ("dsb osh" ::: "memory");
	nami_mmio_exit();
}

/*
 * Pool: through its kernel mapping, cleaned to the point of coherency (by VA:
 * physical cache operations panic for RAM outside the physmap). Other managed
 * RAM: through the physmap. MMIO: words.
 */
static bool
addr_is_wc(uint64_t pa)
{
	if (pool_kva && pa >= gpu.pool_pa && pa < gpu.pool_pa + A6_POOL_SIZE) {
		return pool_is_wc;
	}
	if (preempt_kva && gpu.preempt_pa && gpu.preempt_size &&
	    pa >= gpu.preempt_pa && pa < gpu.preempt_pa + gpu.preempt_size) {
		return preempt_is_wc;
	}
	return pt_is_wc;
}

int
a6_write(uint64_t pa, const void *buf, size_t len)
{
	if (sweet_gpu_in_pool(pa, len)) {
		memcpy((void *)pool_addr(pa), buf, len);
		if (addr_is_wc(pa)) {
			__asm__ volatile ("dsb sy" ::: "memory");
		} else {
			nami_kpi_dcache_op((uint64_t)pool_addr(pa), len, NAMI_DCACHE_FLUSH);
		}
		return 0;
	}
	if (nami_kpi_pmap_valid_address(pa)) {
		memcpy((void *)nami_kpi_phystokv(pa), buf, len);
		nami_kpi_dcache_op(pa, len, NAMI_DCACHE_FLUSH | NAMI_DCACHE_PHYS);
		return 0;
	}
	const uint32_t *w = buf;
	for (size_t i = 0; i < len / 4; i++) {
		a6_wr(pa + 4 * i, w[i]);
	}
	return 0;
}

int
a6_read(uint64_t pa, void *buf, size_t len)
{
	if (sweet_gpu_in_pool(pa, len)) {
		if (addr_is_wc(pa)) {
			__asm__ volatile ("dsb sy" ::: "memory");
		} else {
			nami_kpi_dcache_op((uint64_t)pool_addr(pa), len, NAMI_DCACHE_FLUSH);
		}
		memcpy(buf, (const void *)pool_addr(pa), len);
		return 0;
	}
	uint32_t *w = buf;
	for (size_t i = 0; i < len / 4; i++) {
		w[i] = a6_rd(pa + 4 * i);
	}
	return 0;
}

void
a6_delay_ms(unsigned ms)
{
	nami_kpi_delay_us(ms * 1000u);
}

void
a6_delay_us(unsigned us)
{
	nami_kpi_delay_us(us);
}

static bool gpool_ready;

void
a6_log(const char *fmt, ...)
{
	va_list ap;
	/*
	 * Optional debug trail gated behind boot-arg sweetgputrail (default 0 = off;
	 * core/nami_log already mirrors printf into the 4 MiB crash-surviving ring):
	 *   sweetgputrail=1        allocate GPU_TRAIL_SIZE inside the GPU pool once ready
	 *   sweetgputrail=<pa>     map an explicit page-aligned physical debug address
	 * Layout: "A6TRAIL\0" | u32 bytes | text.
	 */
	static volatile char *trail;
	static int trail_cfg = -1;
	static uint64_t trail_arg;
	static bool trail_tried;
	if (trail_cfg < 0) {
		uint64_t v = 0;
		if (PE_parse_boot_argn("sweetgputrail", &v, sizeof(v)) && v != 0) {
			trail_arg = v;
			trail_cfg = 1;
		} else {
			trail_cfg = 0;
		}
	}
	if (trail_cfg > 0 && !trail_tried) {
		uint64_t trail_pa = 0;
		if (trail_arg == 1) {
			if (gpool_ready) {
				trail_tried = true;
				if (sweet_gpu_pool_alloc_owned_quiet(GPU_TRAIL_SIZE, &trail_pa, -2, NULL, true) != 0) {
					trail_pa = 0;
				}
			}
		} else if (trail_arg >= 0x100000ULL && (trail_arg & 0xfffULL) == 0) {
			trail_tried = true;
			trail_pa = trail_arg;
		} else {
			trail_tried = true;
		}
		if (trail_pa != 0) {
			trail = (volatile char *)nami_kpi_io_map(trail_pa, GPU_TRAIL_SIZE, NAMI_IO_MAP_WCOMB);
		}
		if (trail != NULL) {
			const char m[8] = "A6TRAIL";
			for (int i = 0; i < 8; i++) {
				trail[i] = m[i];
			}
			*(volatile uint32_t *)(trail + 8) = 0;
		}
	}
	if (trail != NULL) {
		char line[256];
		va_start(ap, fmt);
		int n = vsnprintf(line, sizeof(line), fmt, ap);
		va_end(ap);
		uint32_t used = *(volatile uint32_t *)(trail + 8);
		if (n > 0 && used + (uint32_t)n < GPU_TRAIL_SIZE - 16) {
			for (int i = 0; i < n && i < (int)sizeof(line) - 1; i++) {
				trail[16 + used + i] = line[i];
			}
			*(volatile uint32_t *)(trail + 8) = used + (uint32_t)MIN(n, (int)sizeof(line) - 1);
		}
		__asm__ volatile ("dsb sy" ::: "memory");
	}
	printf("SWEET GPU: ");
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
}

void
a6_smc(uint64_t x[8])
{
	nami_qcom_scm_call(x);
}

const uint8_t *
a6_firmware(const char *name, uint32_t *len)
{
	const void *data = NULL;
	uint32_t size = 0;
	char prop[32];
	snprintf(prop, sizeof(prop), "gpufw,%s", name);
	if (!nami_kpi_adt_get_prop("/chosen", prop, &data, &size) || data == NULL) {
		a6_log("no firmware %s in the device tree (mkpayload.py --gpufw)\n", name);
		return NULL;
	}
	*len = size;
	return (const uint8_t *)data;
}

/* ---- bring-up ---- */

/*
 * DDR (BCM MC0) and the memory NoC (SH0) at their top levels: nothing else votes them for the GPU (mainline
 * sm8150 has no GPU interconnect path either), and ABL's level left 8-thread CPU bandwidth at 13.7 GB/s
 * (19.6 GB/s voted up) and the present blit 35% slower. BCM command: commit | valid | x (avg) | y (peak).
 * Boot-arg sweetddr=0 leaves them alone.
 */
/* display_off via nami_runtime.h */
static nami_kpi_mtx_t gpu_bus_lock;
static volatile int gpu_bus_is_low;             /* 0 = top, 1 = low */
static int gpu_bus_sleep_voted;                 /* display-off low vote (gpu_bus_lock) */
static int gpu_bus_idle_voted;                  /* display-on idle-gate low vote (gpu_bus_lock) */
static int gpu_bus_idle_gate;                   /* GPU-54 G4.4: 0=always top while display on, 1=gate low on idle */
static int gpu_bus_idle_ms = 200;               /* GPU-54 G4.4: idle ms before display-on bus drop */
static uint64_t gpu_bus_transitions;
static uint64_t gpu_bus_idle_drops;
static uint64_t gpu_bus_wake_raises;

static int
gpu_bus_vote_level(bool low_power, bool quiet)
{
	uint32_t on = 1;
	PE_parse_boot_argn("sweetddr", &on, sizeof(on));
	if (!on) {
		return 0;
	}
	const char *bcm[2] = { NULL, NULL };
	a6_bcm_names(&bcm[0], &bcm[1]);
	uint32_t val = low_power
	    ? (1u << 30 | 1u << 29 | 1u << 14 | 1u)
	    : (1u << 30 | 1u << 29 | 0x3fffu << 14 | 0x3fffu);
	int last_err = 0;
	for (unsigned i = 0; i < sizeof(bcm) / sizeof(bcm[0]); i++) {
		if (!bcm[i]) {
			continue;
		}
		uint32_t off = 0;
		int rc = EBUSY;
		for (unsigned tries = 0; tries < 5; tries++) {
			rc = sweet_rpmh_vote(1, bcm[i], 1, &off, &val);
			if (rc != EBUSY) {
				break;
			}
			nami_kpi_delay_us(50);
		}
		if (!quiet || rc != 0) {
			a6_log("bus vote %s %s -> %d\n", bcm[i], low_power ? "low" : "top", rc);
		}
		if (rc != 0) {
			last_err = rc;
		}
	}
	return last_err;
}

/* Lock order: strictly sweet_gpu_lock -> gpu_bus_lock (never reverse). */
static void
gpu_bus_set_low(bool want_low, bool is_idle_drop, bool quiet)
{
	nami_kpi_mtx_lock(gpu_bus_lock);
	if (want_low) {
		if (__atomic_load_n(&gpu_bus_is_low, __ATOMIC_RELAXED) != 0) {
			if (!is_idle_drop) {
				gpu_bus_sleep_voted = 1;
				gpu_bus_idle_voted = 0;
			}
			nami_kpi_mtx_unlock(gpu_bus_lock);
			return;
		}
		if (gpu_bus_vote_level(true, quiet) == 0) {
			__atomic_store_n(&gpu_bus_is_low, 1, __ATOMIC_RELEASE);
			if (is_idle_drop) {
				gpu_bus_idle_voted = 1;
				gpu_bus_idle_drops++;
			} else {
				gpu_bus_sleep_voted = 1;
			}
			gpu_bus_transitions++;
		}
	} else {
		if (__atomic_load_n(&gpu_bus_is_low, __ATOMIC_RELAXED) == 0) {
			gpu_bus_sleep_voted = 0;
			gpu_bus_idle_voted = 0;
			nami_kpi_mtx_unlock(gpu_bus_lock);
			return;
		}
		if (gpu_bus_vote_level(false, quiet) == 0) {
			__atomic_store_n(&gpu_bus_is_low, 0, __ATOMIC_RELEASE);
			gpu_bus_sleep_voted = 0;
			gpu_bus_idle_voted = 0;
			gpu_bus_transitions++;
			gpu_bus_wake_raises++;
		}
	}
	nami_kpi_mtx_unlock(gpu_bus_lock);
}

static inline void
gpu_bus_ensure_top(void)
{
	if (__improbable(__atomic_load_n(&gpu_bus_is_low, __ATOMIC_ACQUIRE) != 0)) {
		gpu_bus_set_low(false, false, true);
	}
}

static void
gpu_bus_vote(void)
{
	nami_kpi_mtx_lock(gpu_bus_lock);
	(void)gpu_bus_vote_level(false, false);
	__atomic_store_n(&gpu_bus_is_low, 0, __ATOMIC_RELEASE);
	gpu_bus_sleep_voted = 0;
	gpu_bus_idle_voted = 0;
	nami_kpi_mtx_unlock(gpu_bus_lock);
}

static void gpu_display_opp_sync(void);
void sweet_gpu_bus_pm_tick(void);
void
sweet_gpu_bus_pm_tick(void)
{
	if (gpu_ready) {
		bool want_low = (nami_rt_param_get(NAMI_RT_DISPLAY_OFF) != 0) && ((sweet_rpmh_sw_flags() & 2u) != 0);
		if (want_low) {
			gpu_bus_set_low(true, false, false);
		} else {
			gpu_bus_set_low(false, false, false);
		}
		gpu_display_opp_sync();
		if (!nami_rt_param_get(NAMI_RT_DISPLAY_OFF) && gpu_slumbering) {
			thread_wakeup((event_t)&dcvs_chan);
		}
	}
	sweet_rpmh_sw_tick();
}

/*
 * GPU-54 G4.4: Bounded GPU activity / deadline hints to nami_qcom_cpufreq.
 * Filters isolated single-frame submits spaced >= 50 ms apart (e.g. idle Home Screen Clock
 * icon ticking every 89.1 ms per power L1 / perf L40) and rate-limits hints to <= 20 Hz.
 */
#define GPU_CLPC_BURST_GAP_MS    50ULL
#define GPU_CLPC_HINT_MIN_MS     50ULL
#define GPU_CLPC_BOOST_CLPC      3
#define GPU_CLPC_BOOST_L3_ONLY   4

static int gpu_clpc_hint;                       /* RW sysctl nami.gpu.clpc_hint (default 0 for safe A/B) */
static uint64_t gpu_clpc_last_sub_abs;
static uint64_t gpu_clpc_last_hint_abs;
static uint32_t gpu_clpc_streak;
static uint64_t gpu_clpc_bursts;
static uint64_t gpu_clpc_hints_sent;
static uint64_t gpu_clpc_l3_hints;
static uint64_t gpu_clpc_ignored_single;
static uint64_t gpu_clpc_rate_limited;

static int
gpu_clpc_emit_locked(uint64_t now, bool heavy_dcvs)
{
	if (nami_rt_param_get(NAMI_RT_DISPLAY_OFF) != 0) {
		gpu_clpc_streak = 0;
		gpu_clpc_last_sub_abs = 0;
		return 0;
	}
	if (!heavy_dcvs) {
		uint64_t gap_ns = 0;
		if (gpu_clpc_last_sub_abs != 0 && now > gpu_clpc_last_sub_abs) {
			absolutetime_to_nanoseconds(now - gpu_clpc_last_sub_abs, &gap_ns);
		}
		gpu_clpc_last_sub_abs = now;
		if (gap_ns == 0 || gap_ns >= GPU_CLPC_BURST_GAP_MS * NSEC_PER_MSEC) {
			gpu_clpc_streak = 1;
			gpu_clpc_ignored_single++;
			return 0;
		}
		gpu_clpc_streak++;
		if (gpu_clpc_streak == 2u) {
			gpu_clpc_bursts++;
		}
	}
	if (gpu_clpc_last_hint_abs != 0 && now > gpu_clpc_last_hint_abs) {
		uint64_t since_ns = 0;
		absolutetime_to_nanoseconds(now - gpu_clpc_last_hint_abs, &since_ns);
		if (since_ns < GPU_CLPC_HINT_MIN_MS * NSEC_PER_MSEC) {
			gpu_clpc_rate_limited++;
			return 0;
		}
	}
	gpu_clpc_last_hint_abs = now;
	if (__atomic_load_n(&gpu_clpc_hint, __ATOMIC_RELAXED) != 0) {
		gpu_clpc_hints_sent++;
		return GPU_CLPC_BOOST_CLPC;
	}
	gpu_clpc_l3_hints++;
	return GPU_CLPC_BOOST_L3_ONLY;
}

/*
 * ---- 0999: fence waits on the GPU interrupt (boot-arg sweetgpuirq=1, or p gpuirq 1; default off) ----
 *
 * Without it a fence wait (sweet_gpu_wait_fence_ns: Turnip's vkWaitForFences under the bridge's
 * metal2vulkan-queue-wait thread, in 1 ms IOKit calls) sleep-polls the fence word every 20 us (delay(20):
 * ~40 us a turn, ~25 wakeups per 1 ms call, ~95 ms of CPU a second in a Settings fling), and the direct
 * scanout thread looks for its frame's fence once a millisecond (GPU done -> flip 0.6 ms on average).
 * With it each submit's CACHE_FLUSH_TS also raises CP_CACHE_FLUSH_TS (CP_EVENT_WRITE IRQ bit, as Linux's
 * a6xx_submit), RBBM_INT_0_MASK lets only that through, and kgsl_3d0_irq (redfin DT: GIC SPI 300, level =
 * INTID 332, boot-arg sweetgpuirqid) wakes the fence waiters and the scanout thread. The waiters still look
 * every sweetgpuirqslice us (default 5000, the hang check's period) for the hang check and a lost interrupt; if fences keep landing
 * with no interrupt at all it goes back to polling by itself. After UniXNU cd1b9757 (whose kernel already
 * idles until the GPU interrupt inside a wait).
 */
/* Uses nami_kpi_irq_* from core/nami_kpi.h (SYS-43). */
/* Uses nami_surface_gpu_kick() from core/nami_surface.h (SYS-43). */
/*
 * 1040: on by default on redfin (validated on r64u with p gpuirq 1: backboardd wakeups ~5000/s -> ~200/s, 23k IRQs,
 * 113 late, no fallback, no fps loss); boot-arg sweetgpuirq=0 keeps the old polling, p gpuirq 0|1 switches live.
 */
static uint32_t gpu_irq_want = 1, gpu_irq_intid = 0, gpu_irq_slice_us = 5000;
static volatile bool gpu_irq_on;                /* the waiters sleep until the interrupt (else delay(20)) */
static bool gpu_irq_attached;
static uint64_t gpu_irq_slice_abs;
static volatile uint64_t gpu_irqs, gpu_irq_empty, gpu_irq_sleeps, gpu_irq_late, gpu_irq_polls;
static volatile uint32_t gpu_irq_empty_run;

static void
gpu_irq_boot_args(void)
{
	(void)nami_soc_irq(NAMI_IRQ_GPU, &gpu_irq_intid);
	PE_parse_boot_argn("sweetgpuirq", &gpu_irq_want, sizeof(gpu_irq_want));
	PE_parse_boot_argn("sweetgpuirqid", &gpu_irq_intid, sizeof(gpu_irq_intid));
	PE_parse_boot_argn("sweetgpuirqslice", &gpu_irq_slice_us, sizeof(gpu_irq_slice_us));
	if (gpu_irq_slice_us < 100 || gpu_irq_slice_us > 100000) {
		gpu_irq_slice_us = 5000;
	}
	nanoseconds_to_absolutetime((uint64_t)gpu_irq_slice_us * NSEC_PER_USEC, &gpu_irq_slice_abs);
}

/* Interrupt context (sleh_irq -> sweet_spi_dispatch): ack the RBBM status (level line), wake the waiters. */
static void
gpu_irq(__unused void *arg)
{
	uint32_t st = a6_irq_ack();
	if (st == 0) {
		gpu_irq_empty++;
		if (++gpu_irq_empty_run > 100000) {
			nami_kpi_irq_set_mask(gpu_irq_intid, true);    /* nothing to clear and it keeps coming: give up */
			gpu_irq_on = false;
			thread_wakeup((event_t)&gpu_irq_chan);
		}
		return;
	}
	gpu_irq_empty_run = 0;
	gpu_irqs++;
	if (st & A6_INT_CP_SW) {
		a6_preempt_irq_sw(&gpu);
	}
	if (st & A6_INT_CP_CACHE_FLUSH_TS) {
		a6_preempt_irq_ts(&gpu);
	}
	SWEET_TRACE(SWT_GPU_IRQ, st, a6_fence_read(&gpu), 0, 0);
	thread_wakeup((event_t)&gpu_irq_chan);
	const struct nami_display_gpu_ops *disp = nami_display_gpu();
	if (disp != NULL && disp->gpu_progress != NULL) {
		disp->gpu_progress();   /* the display's scanout thread looks now */
	}
	nami_surface_gpu_kick();
	if (__atomic_load_n(&gpu_event_active_count, __ATOMIC_RELAXED) != 0) {
		thread_wakeup((event_t)&gpu_event_chan);
	}
}

static int
gpu_irq_set(bool on, const char *why)
{
	if (!gpu_ready) {
		a6_log("gpu irq: GPU not ready (%s)\n", why);
		return -1;
	}
	if (on && !gpu_irq_attached) {
		if (gpu_irq_intid == 0) {
			(void)nami_soc_irq(NAMI_IRQ_GPU, &gpu_irq_intid);
		}
		if (gpu_irq_intid == 0) {
			a6_log("gpu irq: missing gpu board IRQ: fence waits poll\n");
			return -1;
		}
		if (gpu_irq_slice_abs == 0) {
			nanoseconds_to_absolutetime((uint64_t)gpu_irq_slice_us * NSEC_PER_USEC, &gpu_irq_slice_abs);
		}
		gpu_irq_attached = (nami_kpi_irq_attach(gpu_irq_intid, NAMI_IRQ_LEVEL_HIGH, gpu_irq, NULL) == 0);
		if (!gpu_irq_attached) {
			a6_log("gpu irq: INTID %u not attached: fence waits poll\n", gpu_irq_intid);
			return -1;
		}
	}
	nami_kpi_mtx_lock(sweet_gpu_lock);
	a6_irq_mask = on ? (A6_INT_CP_CACHE_FLUSH_TS | A6_INT_CP_SW) : 0;
	a6_irq_enable(a6_irq_mask);
	a6_submit_irq = on;
	gpu_irq_empty_run = 0;
	gpu_irq_on = on;
	nami_kpi_mtx_unlock(sweet_gpu_lock);
	if (gpu_irq_attached) {
		nami_kpi_irq_set_mask(gpu_irq_intid, !on);
	}
	thread_wakeup((event_t)&gpu_irq_chan);  /* sleepers go back to polling (off) */
	a6_log("gpu irq %s (%s): INTID %u, look every %u us\n", on ? "on" : "off", why, gpu_irq_intid, gpu_irq_slice_us);
	return 0;
}

/* p gpuirq [0|1]: switch (1 attaches kgsl_3d0_irq the first time), and the counters */
void sweet_gpu_irq_cmd(const char *s, const char *end);
void
sweet_gpu_irq_cmd(const char *s, const char *end)
{
	while (s < end && (*s == ' ' || *s == '\t')) {
		s++;
	}
	if (s < end && (*s == '0' || *s == '1')) {
		(void)gpu_irq_set(*s == '1', "p gpuirq");
	}
	printf("SWEET GPU IRQ: %s, INTID %u%s, slice %u us; irqs %llu (empty %llu); sleeps %llu, late %llu "
	    "(fence done at a slice end: a lost interrupt), poll turns %llu\n", gpu_irq_on ? "on" : "off",
	    gpu_irq_intid, gpu_irq_attached ? " attached" : "", gpu_irq_slice_us, gpu_irqs, gpu_irq_empty,
	    gpu_irq_sleeps, gpu_irq_late, gpu_irq_polls);
}

static void dcvs_boot_start(void);

static void
gpu_thread(void *arg __unused, wait_result_t wr __unused)
{
	uint64_t t0, ns;
	uint32_t delay_s = 0;
	PE_parse_boot_argn("sweetgpudelay", &delay_s, sizeof(delay_s));
	if (delay_s) {
		static int gpu_delay_chan;
		uint64_t deadline;
		clock_interval_to_deadline(delay_s, NSEC_PER_SEC, &deadline);
		(void)assert_wait_deadline(&gpu_delay_chan, THREAD_UNINT, deadline);
		thread_block(THREAD_CONTINUE_NULL);
	}
	t0 = mach_absolute_time();
	a6_log("bring-up start (sweetgpudelay=%u)\n", delay_s);
	gpu_bus_vote();
	nami_kpi_mtx_lock(sweet_gpu_lock);
	int rc = a6_power_up(&gpu);
	if (!rc) {
		a6_unmap_high(&gpu);
		gpu_ready = true;
		gpuperf_program_locked("power-up");     /* 1160: nothing unless kern.sweet_gpuperf_sel is set */
		sweet_llcc_gpu_program(A6_SMMU_CB(gpu.gpu_cb));        /* 1317 */
		gpu_ts_unblock_locked();
	}
	nami_kpi_mtx_unlock(sweet_gpu_lock);
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	a6_log("bring-up %s in %llu ms (pool 0x%llx)\n", rc ? "FAILED" : "done, GPU ready", ns / 1000000,
	    gpu.pool_pa);
	if (!rc && gpu_irq_want) {
		/* 0999; 1040: the default (klog "gpu irq on (default (1040); sweetgpuirq=0 for polling)") */
		uint32_t given = 0;
		(void)gpu_irq_set(true, PE_parse_boot_argn("sweetgpuirq", &given, sizeof(given)) ? "boot-arg sweetgpuirq" :
		    "default (1040); sweetgpuirq=0 for polling");
	} else if (!rc) {
		a6_log("gpu irq off (boot-arg sweetgpuirq=0): fence waits poll; p gpuirq 1 turns it on\n");
	}
	if (!rc) {
		dcvs_boot_start();
	}
	(void)thread_terminate(current_thread());
	thread_block(THREAD_CONTINUE_NULL);
}

void
sweet_gpu_init(void)
{
	uint32_t on = 0;
	PE_parse_boot_argn("sweetgpu", &on, sizeof(on));
	if (!on) {
		return;
	}
	if (!a6_board_addrs_init()) {
		return;
	}
	/* GPU-36: allocate pool + PT_EXTRA from unmanaged HLOS gpool and map WC in kernel_map via
	 * ml_io_map_unmappable (never ml_io_map_wcomb, which overflows the 32 MB io_submap; never WC over
	 * kmem_alloc_contig managed RAM, which aliases the cacheable physmap). Fall back to managed RAM. */
	uint64_t pool_pa_init = 0;
	vm_offset_t va = 0;
	{
		uint64_t g_pa = 0;
		if (sweet_gpu_pool_alloc_owned_quiet(A6_POOL_SIZE + A6_POOL_ALIGN, &g_pa, -2, NULL, true) == 0) {
			uint64_t aligned = (g_pa + A6_POOL_ALIGN - 1) & ~(A6_POOL_ALIGN - 1);
			if (aligned > g_pa) {
				sweet_gpu_pool_free(g_pa, aligned - g_pa);
			}
			uint64_t tail = (g_pa + A6_POOL_SIZE + A6_POOL_ALIGN) - (aligned + A6_POOL_SIZE);
			if (tail > 0) {
				sweet_gpu_pool_free(aligned + A6_POOL_SIZE, tail);
			}
			vm_offset_t wc = nami_kpi_io_map(aligned, A6_POOL_SIZE, NAMI_IO_MAP_WCOMB);
			if (wc != 0) {
				bzero((void *)wc, A6_POOL_SIZE);
				__asm__ volatile ("dsb sy" ::: "memory");
				pool_pa_init = aligned;
				pool_kva = wc;
				pool_is_wc = true;
			} else {
				sweet_gpu_pool_free(aligned, A6_POOL_SIZE);
			}
		}
	}
	if (pool_kva == 0) {
		if (nami_kpi_alloc_contig(&va, A6_POOL_SIZE, (vm_offset_t)(A6_POOL_ALIGN - 1), 0,
		    NAMI_CONTIG_DATA | NAMI_CONTIG_ZERO) != KERN_SUCCESS) {
			a6_log("no contiguous pool\n");
			return;
		}
		pool_pa_init = nami_kpi_kvtophys(va);
		pool_kva = va;
		nami_kpi_dcache_op((uint64_t)va, A6_POOL_SIZE, NAMI_DCACHE_FLUSH);
	}
	a6_init_state(&gpu, pool_pa_init);
	{
		/* GPU-13/GPU-54: allocate 20 MB (4 rings) 2MB-aligned preemption pool from unmanaged HLOS gpool (mapped WC),
		 * falling back to 10 MB (2 rings) if contiguous pool space is tight. */
		static const struct { uint64_t sz; uint32_t nr; } tries[2] = {
			{ A6_PREEMPT_POOL_SIZE, A6_NRINGS },
			{ A6_PREEMPT_POOL_SIZE_2R, 2u },
		};
		for (unsigned t = 0; t < 2; t++) {
			uint64_t want = tries[t].sz;
			uint64_t pr_pa = 0;
			if (sweet_gpu_pool_alloc_owned_quiet(want + A6_POOL_ALIGN, &pr_pa, -2, NULL, true) != 0) {
				continue;
			}
			uint64_t aligned = (pr_pa + A6_POOL_ALIGN - 1) & ~(A6_POOL_ALIGN - 1);
			if (aligned > pr_pa) {
				sweet_gpu_pool_free(pr_pa, aligned - pr_pa);
			}
			uint64_t tail = (pr_pa + want + A6_POOL_ALIGN) - (aligned + want);
			if (tail > 0) {
				sweet_gpu_pool_free(aligned + want, tail);
			}
			vm_offset_t wc = nami_kpi_io_map(aligned, want, NAMI_IO_MAP_WCOMB);
			if (wc != 0) {
				bzero((void *)wc, want);
				__asm__ volatile ("dsb sy" ::: "memory");
				gpu.preempt_pa = aligned;
				gpu.preempt_size = want;
				gpu.preempt_nrings = tries[t].nr;
				preempt_kva = wc;
				preempt_is_wc = true;
				break;
			}
			sweet_gpu_pool_free(aligned, want);
		}
		int pm = 0;
		if (PE_parse_boot_argn("sweetgpupreempt", &pm, sizeof(pm)) && pm >= 0 && pm <= 4) {
			a6_preempt_mode = pm;
		}
		int pr = 0;
		if ((PE_parse_boot_argn("namigpurings", &pr, sizeof(pr)) ||
		     PE_parse_boot_argn("sweetgpurings", &pr, sizeof(pr))) &&
		    (pr == 1 || pr == 2 || pr == 4)) {
			extern int nami_gpu_priority_rings;
			nami_gpu_priority_rings = pr;
		}
	}
	uint32_t lvl = 3;	/* redfin: sweetgpufreq=1 (275), 2 (400), 3 (500), 4 (625) */
	PE_parse_boot_argn("sweetgpufreq", &lvl, sizeof(lvl));
	{
		extern int a6_submit_wfi;
		PE_parse_boot_argn("sweetwfi", &a6_submit_wfi, sizeof(a6_submit_wfi));
		extern int a6_submit_rbts;	/* 0988 */
		PE_parse_boot_argn("sweetgputs", &a6_submit_rbts, sizeof(a6_submit_rbts));
	}
	gpu_irq_boot_args();    /* 0999 */
	gpu.perf_level = lvl;
	a6_log("level %u = %u MHz at boot (1043: kern.sweet_gpu_mhz reads it from boot); pool wc=%d\n",
	    lvl, a6_level_khz(lvl) / 1000, pool_is_wc ? 1 : 0);
	{
		uint64_t p_pa = 0;
		if (sweet_gpu_pool_alloc_owned_quiet(PT_EXTRA_SIZE, &p_pa, -2, NULL, true) == 0) {
			vm_offset_t pwc = nami_kpi_io_map(p_pa, PT_EXTRA_SIZE, NAMI_IO_MAP_WCOMB);
			if (pwc != 0) {
				bzero((void *)pwc, PT_EXTRA_SIZE);
				__asm__ volatile ("dsb sy" ::: "memory");
				pt_pa = p_pa;
				pt_kva = pwc;
				pt_is_wc = true;
			} else {
				sweet_gpu_pool_free(p_pa, PT_EXTRA_SIZE);
			}
		}
	}
	if (pt_kva == 0) {
		vm_offset_t pva = 0;
		if (nami_kpi_alloc_contig(&pva, PT_EXTRA_SIZE, PAGE_MASK, 0,
		    NAMI_CONTIG_DATA | NAMI_CONTIG_ZERO) == KERN_SUCCESS) {
			pt_pa = nami_kpi_kvtophys(pva);
			pt_kva = pva;
			nami_kpi_dcache_op((uint64_t)pva, PT_EXTRA_SIZE, NAMI_DCACHE_FLUSH);
		} else {
			a6_log("no contiguous memory for more page tables\n");
		}
	}
	thread_t thread;
	if (kernel_thread_start(gpu_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

bool
sweet_gpu_ready(void)
{
	return gpu_ready;
}

/* redfin (0964): thermal cap on the GPU level (bsd/dev/sweet_thermal.c, sweettcap bit 2); 0 = back to the boot level. */
int sweet_gpu_level_cap(unsigned max_lvl);
static uint32_t gpu_boot_lvl;           /* 1036: sweetgpufreq's level (the fixed level with kern.sweet_gpu_dcvs 0) */
static uint32_t gpu_tcap;               /* 1036: the thermal cap last asked for (0 = none) */
static int gpu_off_level = 1;           /* GPU-10 (zizhan 17ccd80): screen-off min GPU OPP level (1 = 275 MHz LOW_SVS; 0 = display-on policy) */
static int dcvs_on = 1;                 /* 1036: kern.sweet_gpu_dcvs (KMV-08: default 1, started by dcvs_boot_start) */
static int dcvs_chan;
static int gpu_mhz_now;
static void dcvs_fixed_locked(void);
static uint32_t
gpu_fixed_target_locked(void)
{
	if (!gpu_boot_lvl) {
		gpu_boot_lvl = gpu.perf_level ? gpu.perf_level : 1;
	}
	uint32_t lvl = (gpu_tcap && gpu_tcap < gpu_boot_lvl) ? gpu_tcap : gpu_boot_lvl;
	if (gpu_off_level > 0 && nami_rt_param_get(NAMI_RT_DISPLAY_OFF) != 0 && (uint32_t)gpu_off_level < lvl) {
		lvl = (uint32_t)gpu_off_level;
	}
	return lvl;
}
int
sweet_gpu_level_cap(unsigned max_lvl)
{
	extern int a6_perf_vote(struct a6_gpu *g, uint32_t lvl);
	int rc = 0;
	nami_kpi_mtx_lock(sweet_gpu_lock);
	if (!gpu_boot_lvl) {
		gpu_boot_lvl = gpu.perf_level ? gpu.perf_level : 1;
	}
	gpu_tcap = max_lvl;
	if (dcvs_on & 1) {
		/* 1036: the governor keeps the cap as its ceiling; above it now: down at once */
		if (max_lvl && gpu.perf_level > max_lvl) {
			gpu.perf_level = max_lvl;
			rc = (gpu_ready && !gpu_slumbering) ? a6_perf_vote(&gpu, max_lvl) : 0;
		}
		gpu_mhz_now = (int)(a6_level_khz(gpu.perf_level) / 1000);
		nami_kpi_mtx_unlock(sweet_gpu_lock);
		thread_wakeup((event_t)&dcvs_chan);
		return rc;
	}
	uint32_t lvl = gpu_fixed_target_locked();
	if (lvl != gpu.perf_level) {
		gpu.perf_level = lvl;   /* also what a reset/recovery brings the GPU up at */
		rc = (gpu_ready && !gpu_slumbering) ? a6_perf_vote(&gpu, lvl) : 0;
	}
	nami_kpi_mtx_unlock(sweet_gpu_lock);
	return rc;
}

/*
 * ---- 1036: GPU DCVS, kern.sweet_gpu_dcvs MASK (default 1 since KMV-08; 0 = the fixed sweetgpufreq level) ----
 *   1  on: every 16 ms the GPU busy fraction of the last window (the GMU's XO busy counter, Linux a6xx_gpu_busy; if it
 *      does not count, the CP's per-submit stamps) picks the level for ~50 % busy: up at once to the lowest level at
 *      or above 1.1 x need (need = current MHz x busy / 50 %); the top after a window over 85 % busy or 50 ms busy
 *      without a break (windows >= 95 %); down one level after 4 windows in a row that want less; the floor after
 *      80 ms idle (windows < 3 %). Touch / SwapEnd (the 0970 boost sites) hold the top for kern.sweet_gpu_dcvs_boost_ms
 *      (default 250, 0 none). 0964's thermal cap is the ceiling. Votes: HFI GX perf vote (msg 30), as 0964.
 *   2  no touch boost, 4 no SwapEnd boost
 * kern.sweet_gpu_dcvs_floor MHz (default 275 since PWR-02: the lowest level at or above it), kern.sweet_gpu_mhz (read: the level
 * voted now). Line every 5 s while on: SWEET GPU DCVS 5s: MHz:ms .. | switches N | busy P% | boosts B capped C | src S.
 * 0 again: back to sweetgpufreq's level (capped as 0964 says).
 */
static int dcvs_floor_mhz = 275, dcvs_boost_ms = 250;  /* PWR-02: floor 275 MHz by default (touch/SwapEnd boost to 625); PWR-27: 250 ms, was 1000: flowing frames renew it, the rest was an idle tail at 625 */
static int dcvs_adapt = 1;                             /* GPU-57: workload-adaptive DCVS (wake from 500 ms idle on submit, scale on job duration & dual-ring contention) */
static volatile uint64_t dcvs_boost_until;
static bool dcvs_thread_up;
static bool dcvs_asleep_idle, dcvs_submit_wake, dcvs_contention;
static uint64_t dcvs_max_job_ticks, dcvs_inflight_since;
static uint64_t dcvs_cp_busy;           /* fallback source: CP stamp ticks of the submits summed (gpu_stats_locked) */
static void gpu_stats_locked(void);

static void
dcvs_fixed_locked(void)
{
	extern int a6_perf_vote(struct a6_gpu *g, uint32_t lvl);
	uint32_t lvl = gpu_fixed_target_locked();
	if (lvl != gpu.perf_level) {
		gpu.perf_level = lvl;
		if (gpu_ready && !gpu_slumbering) {
			(void)a6_perf_vote(&gpu, lvl);
		}
	}
	gpu_mhz_now = (int)(a6_level_khz(gpu.perf_level) / 1000);
}

/* GPU-10 (zizhan 17ccd80): drop GPU OPP to gpu_off_level while display is off, restore immediately on wake. */
static void
gpu_display_opp_sync(void)
{
	/*
	 * GPU-07: with DCVS on this only wakes the DCVS thread: no sweet_gpu_lock, which a6_wake holds for ~285 ms.
	 * The display-on ioctl (SweetFramebuffer -> sweet_cpufreq_display_changed -> sweet_gpu_bus_pm_tick) used to block
	 * here behind a GMU wake in progress (r27-69: key down 584.721, "display on" only at 585.081 = wake done).
	 */
	if (dcvs_on & 1) {
		thread_wakeup((event_t)&dcvs_chan);
		return;
	}
	nami_kpi_mtx_lock(sweet_gpu_lock);
	if (!(dcvs_on & 1)) {
		uint32_t prev = gpu.perf_level;
		dcvs_fixed_locked();
		if (gpu.perf_level != prev) {
			a6_log("display %s: perf level %u -> %u (%u MHz)\n",
			    nami_rt_param_get(NAMI_RT_DISPLAY_OFF) ? "off" : "on", prev, gpu.perf_level,
			    a6_level_khz(gpu.perf_level) / 1000);
		}
	} else {
		thread_wakeup((event_t)&dcvs_chan);
	}
	nami_kpi_mtx_unlock(sweet_gpu_lock);
}

/* GPU-07: why 0 touch down, 1 key down (SweetHID). Never blocks: the DCVS thread does the wake. */
void sweet_gpu_prewake(int why);
void
sweet_gpu_prewake(int why __unused)
{
	if (!gpu_ready || !gpu_prewake_cfg || !nami_rt_param_get(NAMI_RT_DISPLAY_OFF)) {
		return;
	}
	uint64_t hold;
	nanoseconds_to_absolutetime(1000 * NSEC_PER_MSEC, &hold);
	gpu_prewake_hold_until = mach_absolute_time() + hold;  /* a slumber about to start would undo the wake ahead */
	if (!gpu_slumbering) {
		return;
	}
	if (!__atomic_exchange_n(&gpu_prewake_req, true, __ATOMIC_ACQ_REL)) {
		thread_wakeup((event_t)&dcvs_chan);
	}
}

void sweet_gpu_dcvs_boost(int why);
void
sweet_gpu_dcvs_boost(int why)
{
	/* why: 0 touch (SweetHID), 1 frames flowing (SwapEnds < 50 ms apart), 2 CPU present (0970's codes) */
	if (!(dcvs_on & 1) || dcvs_boost_ms <= 0 || (why == 0 && (dcvs_on & 2)) || (why != 0 && (dcvs_on & 4))) {
		return;
	}
	if (gpu_off_level > 0 && nami_rt_param_get(NAMI_RT_DISPLAY_OFF) != 0) {
		return;
	}
	uint64_t now = mach_absolute_time(), d;
	nanoseconds_to_absolutetime((uint64_t)dcvs_boost_ms * NSEC_PER_MSEC, &d);
	bool was = now < dcvs_boost_until;
	dcvs_boost_until = now + d;
	if (!was) {
		thread_wakeup((event_t)&dcvs_chan);     /* up now, not at the next window */
	}
}

/* display_off via nami_runtime.h */
/* pm_idle_flags & wake_opt via nami_runtime.h */

static void
dcvs_thread(void *arg __unused, wait_result_t wr __unused)
{
	uint64_t last_abs = 0, last_busy = 0, last_cp = 0, log_abs = 0;
	uint32_t quiet = 0, idle_ms = 0, busy_ms = 0, wakes_seen = 0;
	uint32_t at_ms[8] = { 0 }, switches = 0, boosts = 0, capped = 0, stuck = 0;
	uint64_t win_busy = 0, win_ticks = 0;
	bool use_cp = false, boosting = false, counter_on = false, asleep_idle = false;
	for (;;) {
		if (!(dcvs_on & 1) || !gpu_ready) {
			last_abs = 0;
			counter_on = false;
			nami_stall_idle(SWEET_STALL_GPU, "dcvs:off");  /* 1311: not watched while off */
			assert_wait((event_t)&dcvs_chan, THREAD_UNINT);
			if (!(dcvs_on & 1) || !gpu_ready) {
				thread_block(THREAD_CONTINUE_NULL);
			} else {
				nami_kpi_clear_wait(current_thread(), THREAD_AWAKENED);  /* switched on meanwhile */
			}
			continue;
		}
		nami_stall_beat(SWEET_STALL_GPU, "dcvs:lock");  /* 1311 */
		nami_kpi_mtx_lock(sweet_gpu_lock);
		if (gpu_slumbering) {
			if (!nami_rt_param_get(NAMI_RT_DISPLAY_OFF) || !gpu_slumber_cfg || gpu_prewake_req) {
				if (gpu_prewake_req && nami_rt_param_get(NAMI_RT_DISPLAY_OFF)) {
					gpu_prewake_cnt++;
				}
				gpu_prewake_req = false;
				sweet_gpu_ensure_awake_locked();
				counter_on = false;
				last_abs = 0;
				idle_ms = 0;
			}
			asleep_idle = gpu_slumbering;
			nami_kpi_mtx_unlock(sweet_gpu_lock);
			if (asleep_idle) {
				nami_stall_idle(SWEET_STALL_GPU, "dcvs:slumber");
				uint64_t dl;
				clock_interval_to_deadline(500u, NSEC_PER_MSEC, &dl);
				(void)assert_wait_deadline(&dcvs_chan, THREAD_UNINT, dl);
				thread_block(THREAD_CONTINUE_NULL);
				continue;
			}
			goto sleep;
		}
		gpu_prewake_req = false;
		if (wakes_seen != gpu_wake_cnt) {         /* GPU-07: any wake (a submit's too) restarts the idle count */
			wakes_seen = gpu_wake_cnt;
			idle_ms = 0;
		}
		if (!counter_on) {
			SWEET_WHERE(SWEET_STALL_GPU, "dcvs:counter_enable");
			a6_busy_counter_enable();
			counter_on = true;
		}
		SWEET_WHERE(SWEET_STALL_GPU, "dcvs:stats");
		gpu_stats_locked();     /* drains the CP stamps into dcvs_cp_busy (fallback source) */
		SWEET_WHERE(SWEET_STALL_GPU, "dcvs:busy_counter");
		uint64_t now = mach_absolute_time(), busy = a6_busy_counter(), cp = dcvs_cp_busy, ns = 0;
		SWEET_WHERE(SWEET_STALL_GPU, "dcvs:policy");
		uint32_t nl = a6_nlevels(), cur = gpu.perf_level >= 1 && gpu.perf_level <= nl ? gpu.perf_level : nl;
		bool submit_wake = dcvs_submit_wake;
		bool cont = dcvs_contention;
		uint64_t job_ticks = dcvs_max_job_ticks;
		dcvs_submit_wake = false;
		dcvs_contention = false;
		dcvs_max_job_ticks = 0;
		asleep_idle = false;
		dcvs_asleep_idle = false;
		if (last_abs == 0 || (dcvs_adapt && submit_wake && !cont && job_ticks == 0 && !(now < dcvs_boost_until))) {
			last_abs = now;
			last_busy = busy;
			last_cp = cp;
			if (submit_wake) {
				idle_ms = 0;
			}
			nami_kpi_mtx_unlock(sweet_gpu_lock);
			goto sleep;
		}
		absolutetime_to_nanoseconds(now - last_abs, &ns);
		uint64_t ticks = ns * 192 / 10000, db = busy - last_busy, dc = cp - last_cp;   /* 19.2 MHz */
		last_abs = now;
		last_busy = busy;
		last_cp = cp;
		if (dcvs_adapt && submit_wake) {
			/* Woke from 500 ms idle sleep on a fresh submit with boost/contention: don't dilute busy % over prior sleep. */
			db = 0;
			dc = 0;
			ns = 0;
			ticks = 1;
			idle_ms = 0;
		}
		/* the GMU counter: no count for 2 s while the CP stamps show work: the stamps instead (logged once) */
		if (!use_cp && db == 0 && dc != 0 && ++stuck >= 125) {
			use_cp = true;
			a6_log("dcvs: GMU busy counter not counting (sel0/enable written): busy from the CP stamps\n");
		} else if (db != 0) {
			stuck = 0;
		}
		uint64_t b = use_cp ? dc : db;
		if (ticks == 0) {
			ticks = 1;
		}
		if (b > ticks) {
			b = ticks;
		}
		uint32_t pct = (uint32_t)(b * 100 / ticks), win_ms = (uint32_t)(ns / NSEC_PER_MSEC);
		win_busy += b;
		win_ticks += ticks;
		if (cur < 8) {
			at_ms[cur] += win_ms;
		}
		uint32_t top = gpu_tcap && gpu_tcap < nl ? gpu_tcap : nl, floor = 1;
		while (floor < top && a6_level_khz(floor) < (uint32_t)dcvs_floor_mhz * 1000) {
			floor++;
		}
		/* GPU-10 (zizhan 17ccd80): while display is off, pin DCVS to gpu_off_level (default 1: 275 MHz LOW_SVS) */
		bool disp_off_pin = (gpu_off_level > 0 && nami_rt_param_get(NAMI_RT_DISPLAY_OFF) != 0);
		{
			static bool was_off_pin;
			if (disp_off_pin) {
				uint32_t off_lvl = (uint32_t)gpu_off_level;
				if (off_lvl < top) {
					top = off_lvl;
				}
				floor = top;
			}
			if (disp_off_pin != was_off_pin) {
				was_off_pin = disp_off_pin;
				a6_log("dcvs: display %s, levels %u..%u (%u MHz)\n",
				    disp_off_pin ? "off" : "on", floor, top, a6_level_khz(top) / 1000);
			}
		}
		bool gpu_active = !a6_all_fences_done(&gpu);
		uint64_t inflight_ms = 0;
		if (gpu_active) {
			if (dcvs_inflight_since == 0) {
				dcvs_inflight_since = now;
			} else if (now > dcvs_inflight_since) {
				uint64_t ins = 0;
				absolutetime_to_nanoseconds(now - dcvs_inflight_since, &ins);
				inflight_ms = ins / NSEC_PER_MSEC;
			}
		} else {
			dcvs_inflight_since = 0;
		}
		uint64_t job_us = (job_ticks * 10u) / 192u;
		busy_ms = pct >= 95 ? busy_ms + win_ms : 0;
		idle_ms = (pct < 3 && !gpu_active) ? idle_ms + win_ms : 0;
		uint64_t need = (uint64_t)a6_level_khz(cur) * pct / 50 * 11 / 10;
		uint32_t want = floor;
		while (want < top && a6_level_khz(want) < need) {
			want++;
		}
		bool boost = !disp_off_pin && (now < dcvs_boost_until);
		if (boost && !boosting) {
			boosts++;
		}
		boosting = boost;
		if (boost && !nami_rt_param_get(NAMI_RT_DISPLAY_OFF)) {
			gpu_bus_ensure_top();
		}
		int dcvs_clpc_code = 0;
		if (!disp_off_pin && gpu_active && (inflight_ms >= 8 || job_us >= 9000 || pct > 85)) {
			dcvs_clpc_code = gpu_clpc_emit_locked(now, true);
		}
		uint32_t lvl = cur;
		if (boost || pct > 85 || busy_ms >= 50 ||
		    (dcvs_adapt && !disp_off_pin && (job_us >= 9000 || inflight_ms >= 8))) {
			lvl = top;
			quiet = 0;
			idle_ms = 0;
		} else if (dcvs_adapt && !disp_off_pin && (job_us >= 5500 || cont) && cur < top) {
			lvl = want > cur + 1 ? want : cur + 1;
			quiet = 0;
			idle_ms = 0;
		} else if (want > cur) {
			lvl = want;
			quiet = 0;
		} else if (idle_ms >= 80) {
			lvl = floor;
			quiet = 0;
		} else if (want < cur) {
			if (++quiet >= 4) {
				lvl = cur - 1;
				quiet = 0;
			}
		} else {
			quiet = 0;
		}
		if (dcvs_adapt && !disp_off_pin && gpu_active && lvl < cur) {
			lvl = cur;
			quiet = 0;
		}
		if (lvl > top) {
			lvl = top;
			capped++;
		}
		if (lvl < floor) {
			lvl = floor;
		}
		if (lvl != cur) {
			gpu.perf_level = lvl;   /* also what a reset/recovery brings the GPU up at */
			SWEET_WHERE(SWEET_STALL_GPU, "dcvs:perf_vote");  /* 1311 */
			if (a6_perf_vote_fast(&gpu, lvl) == 0) {
				switches++;
			}
		}
		/* GPU-54 G4.4: optional display-on DDR/NoC idle bus-vote gating (default off). */
		int bus_gate = __atomic_load_n(&gpu_bus_idle_gate, __ATOMIC_RELAXED);
		int bus_ms = __atomic_load_n(&gpu_bus_idle_ms, __ATOMIC_RELAXED);
		if (bus_gate != 0 && !nami_rt_param_get(NAMI_RT_DISPLAY_OFF) && !boost && !gpu_active &&
		    idle_ms >= (uint32_t)bus_ms && !__atomic_load_n(&gpu_bus_is_low, __ATOMIC_RELAXED)) {
			gpu_bus_set_low(true, true, true);
		}
		/* GPU-36: when awake with floor >= top == cur, DCVS is a no-op; sleep 500 ms instead of 16 ms to avoid 62.5 Hz sweet_gpu_lock grabs */
		bool pinned_top = (!nami_rt_param_get(NAMI_RT_DISPLAY_OFF) && floor >= top && gpu.perf_level == top);
		asleep_idle = pinned_top || (((nami_rt_param_get(NAMI_RT_DISPLAY_OFF) && (nami_rt_param_get(NAMI_RT_PM_IDLE_FLAGS) & 1u)) || (nami_rt_param_get(NAMI_RT_WAKE_OPT) & 8u)) && !boost &&
		    !gpu_active && lvl == floor && idle_ms >= 160);
		if (bus_gate != 0 && !nami_rt_param_get(NAMI_RT_DISPLAY_OFF) && !__atomic_load_n(&gpu_bus_is_low, __ATOMIC_RELAXED) &&
		    idle_ms < (uint32_t)bus_ms) {
			asleep_idle = false;
		}
		dcvs_asleep_idle = asleep_idle && !pinned_top;
		gpu_mhz_now = (int)(a6_level_khz(gpu.perf_level) / 1000);
		if (!gpu_slumbering && gpu.preempt_ready) {
			a6_preempt_kick(&gpu);
		}
		if (gpu_slumber_cfg && nami_rt_param_get(NAMI_RT_DISPLAY_OFF) && asleep_idle && idle_ms >= 1000 && now >= gpu_prewake_hold_until &&
		    !back_fence && a6_all_fences_done(&gpu) && gpu.preempt_state == A6_PREEMPT_NONE) {
			if (gpu_irq_attached && gpu_irq_on) {
				nami_kpi_irq_set_mask(gpu_irq_intid, true);
			}
			/* GPU-48 B2: mark slumbering and drain any lock-free MMIO timestamp readers BEFORE collapsing GX/CX. */
			__atomic_store_n(&gpu_slumbering, true, __ATOMIC_RELEASE);
			gpu_ts_block_locked();
			if (a6_slumber(&gpu) == 0) {
				__atomic_fetch_add(&gpu_slumber_cnt, 1, __ATOMIC_RELAXED);
				counter_on = false;
				last_abs = 0;
			} else {
				__atomic_store_n(&gpu_slumbering, false, __ATOMIC_RELEASE);
				gpu_ts_unblock_locked();
				gpu_slumber_err++;
				if (gpu_irq_attached && gpu_irq_on) {
					nami_kpi_irq_set_mask(gpu_irq_intid, false);
				}
			}
		}
		nami_kpi_mtx_unlock(sweet_gpu_lock);
		if (dcvs_clpc_code != 0) {
			nami_cpufreq_boost(dcvs_clpc_code);
		}
		SWEET_WHERE(SWEET_STALL_GPU, "dcvs:log");        /* 1311 */
		if (log_abs == 0) {
			log_abs = now;
		}
		absolutetime_to_nanoseconds(now - log_abs, &ns);
		if (ns >= 5ULL * NSEC_PER_SEC) {
			char line[200];
			int len = snprintf(line, sizeof(line), "SWEET GPU DCVS 5s:");
			for (uint32_t i = 1; i <= nl && i < 8; i++) {
				len += snprintf(line + len, sizeof(line) - len, " %u:%u", a6_level_khz(i) / 1000, at_ms[i]);
			}
			printf("%s ms | switches %u | busy %llu%% | boosts %u capped %u | floor %d cap %u | src %s\n", line,
			    switches, win_ticks ? win_busy * 100 / win_ticks : 0, boosts, capped, dcvs_floor_mhz, gpu_tcap,
			    use_cp ? "cp" : "gmu");
			bzero(at_ms, sizeof(at_ms));
			switches = boosts = capped = 0;
			win_busy = win_ticks = 0;
			log_abs = now;
		}
sleep:
		SWEET_WHERE(SWEET_STALL_GPU, "dcvs:sleep");      /* 1311 */
		{
			uint64_t dl;
			clock_interval_to_deadline(asleep_idle ? 500u : 16u, NSEC_PER_MSEC, &dl);
			(void)assert_wait_deadline(&dcvs_chan, THREAD_UNINT, dl);
			thread_block(THREAD_CONTINUE_NULL);
		}
	}
}

/*
 * KMV-08: kern.sweet_gpu_dcvs 1 is the default; its thread starts here once the GPU is up (gpu_thread), as writing
 * the sysctl does. The fixed level to go back to with 0 stays sweetgpufreq's.
 */
static void
dcvs_boot_start(void)
{
	nami_kpi_mtx_lock(sweet_gpu_lock);
	if (!gpu_boot_lvl) {
		gpu_boot_lvl = gpu.perf_level ? gpu.perf_level : 1;     /* sweetgpufreq's, before the governor moves it */
	}
	bool start = (dcvs_on & 1) && !dcvs_thread_up;
	if (start) {
		dcvs_thread_up = true;
	}
	nami_kpi_mtx_unlock(sweet_gpu_lock);
	if (start) {
		thread_t th;
		if (kernel_thread_start(dcvs_thread, NULL, &th) != KERN_SUCCESS) {
			nami_kpi_mtx_lock(sweet_gpu_lock);
			dcvs_thread_up = false;
			nami_kpi_mtx_unlock(sweet_gpu_lock);
			a6_log("dcvs: no thread at boot; write kern.sweet_gpu_dcvs to retry\n");
			return;
		}
		thread_deallocate(th);
	}
	thread_wakeup((event_t)&dcvs_chan);
	a6_log("dcvs %d at boot (floor %d MHz, slumber %d, boot level %u)\n", dcvs_on, dcvs_floor_mhz,
	    gpu_slumber_cfg, gpu_boot_lvl);
}

static int
sysctl_sweet_gpu_dcvs (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, dcvs_on, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > 7) {
		return EINVAL;
	}
	if ((value & 1) && !dcvs_thread_up) {
		thread_t th;
		if (kernel_thread_start(dcvs_thread, NULL, &th) != KERN_SUCCESS) {
			return ENOMEM;
		}
		thread_deallocate(th);
		dcvs_thread_up = true;
	}
	nami_kpi_mtx_lock(sweet_gpu_lock);
	if (!gpu_boot_lvl) {
		gpu_boot_lvl = gpu.perf_level ? gpu.perf_level : 1;     /* sweetgpufreq's, before the governor moves it */
	}
	dcvs_on = value;
	if (!(value & 1)) {
		dcvs_fixed_locked();    /* back to sweetgpufreq's level (under the thermal cap) */
	}
	nami_kpi_mtx_unlock(sweet_gpu_lock);
	thread_wakeup((event_t)&dcvs_chan);
	printf("SWEET GPU: dcvs %d (%s; floor %d MHz, boost %d ms, level now %u = %u MHz)\n", value,
	    (value & 1) ? "on" : "off: fixed sweetgpufreq level", dcvs_floor_mhz, dcvs_boost_ms, gpu.perf_level,
	    a6_level_khz(gpu.perf_level) / 1000);
	return 0;
}

static int
sysctl_sweet_gpu_dcvs_floor (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, dcvs_floor_mhz, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > 1000) {
		return EINVAL;
	}
	dcvs_floor_mhz = value;
	printf("SWEET GPU: dcvs floor %d MHz\n", value);
	return 0;
}

static int
sysctl_sweet_gpu_dcvs_boost_ms (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, dcvs_boost_ms, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > 10000) {
		return EINVAL;
	}
	dcvs_boost_ms = value;
	printf("SWEET GPU: dcvs boost %d ms\n", value);
	return 0;
}

static int
sysctl_nami_gpu_bus_idle_gate (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	int val = __atomic_load_n(&gpu_bus_idle_gate, __ATOMIC_RELAXED), changed = 0;
	int err = nami_kpi_sysctl_io_number(req, val, sizeof(val), &val, &changed);
	if (err || !changed) {
		return err;
	}
	if (val < 0 || val > 1) {
		return EINVAL;
	}
	__atomic_store_n(&gpu_bus_idle_gate, val, __ATOMIC_RELEASE);
	if (val == 0 && !nami_rt_param_get(NAMI_RT_DISPLAY_OFF)) {
		gpu_bus_set_low(false, false, false);
	}
	thread_wakeup((event_t)&dcvs_chan);
	printf("SWEET GPU: bus_idle_gate %d (idle_ms %d)\n", val,
	    __atomic_load_n(&gpu_bus_idle_ms, __ATOMIC_RELAXED));
	return 0;
}

static int
sysctl_nami_gpu_bus_idle_ms (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	int val = __atomic_load_n(&gpu_bus_idle_ms, __ATOMIC_RELAXED), changed = 0;
	int err = nami_kpi_sysctl_io_number(req, val, sizeof(val), &val, &changed);
	if (err || !changed) {
		return err;
	}
	if (val < 20 || val > 10000) {
		return EINVAL;
	}
	__atomic_store_n(&gpu_bus_idle_ms, val, __ATOMIC_RELEASE);
	thread_wakeup((event_t)&dcvs_chan);
	return 0;
}

static int
sysctl_nami_gpu_bus_stats (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	char buf[192];
	nami_kpi_mtx_lock(gpu_bus_lock);
	int is_low = __atomic_load_n(&gpu_bus_is_low, __ATOMIC_RELAXED);
	uint64_t trans = gpu_bus_transitions;
	uint64_t drops = gpu_bus_idle_drops;
	uint64_t raises = gpu_bus_wake_raises;
	nami_kpi_mtx_unlock(gpu_bus_lock);
	int gate = __atomic_load_n(&gpu_bus_idle_gate, __ATOMIC_RELAXED);
	int ms = __atomic_load_n(&gpu_bus_idle_ms, __ATOMIC_RELAXED);
	snprintf(buf, sizeof(buf),
	    "state=%s transitions=%llu idle_drops=%llu wake_raises=%llu idle_gate=%d idle_ms=%d",
	    is_low ? "low" : "top", trans, drops, raises, gate, ms);
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}

static int
sysctl_nami_gpu_clpc_hint (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	int val = __atomic_load_n(&gpu_clpc_hint, __ATOMIC_RELAXED), changed = 0;
	int err = nami_kpi_sysctl_io_number(req, val, sizeof(val), &val, &changed);
	if (err || !changed) {
		return err;
	}
	if (val < 0 || val > 1) {
		return EINVAL;
	}
	__atomic_store_n(&gpu_clpc_hint, val, __ATOMIC_RELEASE);
	printf("SWEET GPU: clpc_hint %d (%s)\n", val, val ? "active bursts -> CPU+L3" : "off (L3 burst only)");
	return 0;
}

static int
sysctl_nami_gpu_clpc_stats (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	char buf[192];
	nami_kpi_mtx_lock(sweet_gpu_lock);
	uint64_t bursts = gpu_clpc_bursts;
	uint64_t sent = gpu_clpc_hints_sent;
	uint64_t l3 = gpu_clpc_l3_hints;
	uint64_t ignored = gpu_clpc_ignored_single;
	uint64_t limited = gpu_clpc_rate_limited;
	uint32_t streak = gpu_clpc_streak;
	nami_kpi_mtx_unlock(sweet_gpu_lock);
	int hint = __atomic_load_n(&gpu_clpc_hint, __ATOMIC_RELAXED);
	snprintf(buf, sizeof(buf),
	    "hint=%d bursts=%llu hints_sent=%llu l3_hints=%llu ignored_single=%llu rate_limited=%llu streak=%u",
	    hint, bursts, sent, l3, ignored, limited, streak);
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}

static int
sysctl_sweet_gpu_off_level (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, gpu_off_level, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > 8) {
		return EINVAL;
	}
	gpu_off_level = value;
	printf("SWEET GPU: display-off level %d\n", value);
	if (gpu_ready) {
		gpu_display_opp_sync();
	}
	return 0;
}
/*
 * 1043: kern.sweet_gpu_mhz read 0 from boot until kern.sweet_gpu_dcvs was written (gpu_mhz_now was only set by the
 * governor and dcvs_fixed_locked). Now computed on each read from the level the GPU is at (or comes up at):
 * gpu.perf_level, which is the sweetgpufreq level from boot (under 0964's cap), and DCVS's level while it runs;
 * before the GPU is set up, the sweetgpufreq boot-arg's level.
 */
static int
sysctl_sweet_gpu_mhz (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	uint32_t lvl = gpu.perf_level;
	if (lvl == 0) {
		lvl = 3;
		PE_parse_boot_argn("sweetgpufreq", &lvl, sizeof(lvl));
	}
	int mhz = (int)(a6_level_khz(lvl) / 1000);
	gpu_mhz_now = mhz;
	return nami_kpi_sysctl_io_number(req, mhz, sizeof(mhz), NULL, NULL);
}

static int
sysctl_sweet_gpu_chip_info (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	char buf[256];
	a6_chip_info_str(buf, sizeof(buf));
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}

static int
sysctl_sweet_gpu_hwcg (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	int val = a6_hwcg, changed = 0;
	int err = nami_kpi_sysctl_io_number(req, val, sizeof(val), &val, &changed);
	if (err || !changed) {
		return err;
	}
	int on = val != 0 ? 1 : 0;
	nami_kpi_mtx_lock(sweet_gpu_lock);
	a6_hwcg = on;
	if (gpu_ready && !gpu_slumbering && a6_gx_up()) {
		a6_set_hwcg(on != 0);
	}
	nami_kpi_mtx_unlock(sweet_gpu_lock);
	printf("SWEET GPU: hwcg %s\n", on ? "on" : "off");
	return 0;
}

static int
sysctl_sweet_gpu_protect (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	int val = a6_cp_protect, changed = 0;
	int err = nami_kpi_sysctl_io_number(req, val, sizeof(val), &val, &changed);
	if (err || !changed) {
		return err;
	}
	int on = val != 0 ? 1 : 0;
	nami_kpi_mtx_lock(sweet_gpu_lock);
	a6_cp_protect = on;
	if (gpu_ready && !gpu_slumbering && a6_gx_up()) {
		a6_set_cp_protect(on != 0);
	}
	nami_kpi_mtx_unlock(sweet_gpu_lock);
	printf("SWEET GPU: cp_protect %s\n", on ? "on" : "off");
	return 0;
}

/* GPU-13/GPU-54: 4-ring priority routing & preemption mode/telemetry */
int nami_gpu_priority_rings = 4;	/* GPU-54: 1=single-ring, 2=legacy 2-ring (bb vs all), 4=4-ring priority (default) */

static int
sysctl_nami_gpu_priority_rings (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	int val = __atomic_load_n(&nami_gpu_priority_rings, __ATOMIC_RELAXED), changed = 0;
	int err = nami_kpi_sysctl_io_number(req, val, sizeof(val), &val, &changed);
	if (err || !changed) {
		return err;
	}
	if (val != 1 && val != 2 && val != 4) {
		return EINVAL;
	}
	nami_kpi_mtx_lock(sweet_gpu_lock);
	__atomic_store_n(&nami_gpu_priority_rings, val, __ATOMIC_RELEASE);
	if (gpu_ready && !gpu_slumbering && gpu.preempt_ready) {
		a6_preempt_kick(&gpu);
	}
	nami_kpi_mtx_unlock(sweet_gpu_lock);
	a6_log("preempt: priority_rings=%d (hw=%u, mode=%d, cur=%u)\n",
	    val, gpu.preempt_nrings, a6_preempt_mode, gpu.cur_ring);
	return 0;
}

static int
sysctl_sweet_gpu_preempt (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	int val = a6_preempt_mode, changed = 0;
	int err = nami_kpi_sysctl_io_number(req, val, sizeof(val), &val, &changed);
	if (err || !changed) {
		return err;
	}
	if (val < 0 || val > 4) {
		return EINVAL;
	}
	nami_kpi_mtx_lock(sweet_gpu_lock);
	a6_preempt_mode = val;
	if (gpu_ready && !gpu_slumbering && gpu.preempt_ready) {
		a6_preempt_kick(&gpu);
	}
	nami_kpi_mtx_unlock(sweet_gpu_lock);
	a6_log("preempt: mode=%d (ready=%d, rings=%d/%u, cur=%u, sub=%llu/%llu/%llu/%llu)\n",
	    val, gpu.preempt_ready ? 1 : 0, nami_gpu_priority_rings, gpu.preempt_nrings, gpu.cur_ring,
	    gpu.rb[0].submits, gpu.rb[1].submits, gpu.rb[2].submits, gpu.rb[3].submits);
	return 0;
}

static int
sysctl_sweet_gpu_preempt_stats (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	char buf[640];
	nami_kpi_mtx_lock(sweet_gpu_lock);
	unsigned long pflags = a6_preempt_lock();
	int mode = a6_preempt_mode;
	int rcfg = __atomic_load_n(&nami_gpu_priority_rings, __ATOMIC_RELAXED);
	bool ready = gpu_ready;
	bool slumb = gpu_slumbering;
	int pready = gpu.preempt_ready ? 1 : 0;
	uint32_t hw_nr = gpu.preempt_nrings;
	uint32_t cur = gpu.cur_ring, next = gpu.next_ring, pstate = gpu.preempt_state;
	uint64_t rsub[A6_NRINGS], rsw[A6_NRINGS], rpre[A6_NRINGS];
	uint32_t rf[A6_NRINGS], rdone[A6_NRINGS], rr[A6_NRINGS], rw[A6_NRINGS];
	for (unsigned r = 0; r < A6_NRINGS; r++) {
		rsub[r] = gpu.rb[r].submits;
		rsw[r] = gpu.rb[r].switches_to;
		rpre[r] = gpu.rb[r].preempts_to;
		rf[r] = gpu.rb[r].fence;
		rw[r] = gpu.rb[r].wptr;
		rdone[r] = ready ? a6_ring_fence_read(&gpu, r) : 0;
		rr[r] = (ready && !slumb) ? a6_ring_rptr(&gpu, r) : 0;
	}
	uint64_t to_r0 = gpu.preempt_to_r0, to_r0_busy = gpu.preempt_to_r0_busy, to_r1 = gpu.preempt_to_r1;
	uint64_t sw = gpu.preempt_sw_irqs, ticks_sum = gpu.preempt_ticks_sum, ticks_max = gpu.preempt_ticks_max;
	uint64_t r0_sw = gpu.preempt_r0_sw_irqs, r0_sum = gpu.preempt_r0_ticks_sum, r0_max = gpu.preempt_r0_ticks_max;
	uint32_t errs = gpu.preempt_errs, last_err = gpu.preempt_last_err;
	a6_preempt_unlock(pflags);
	nami_kpi_mtx_unlock(sweet_gpu_lock);
	uint64_t avg_us = sw ? (ticks_sum * 10 / 192 / sw) : 0;
	uint64_t max_us = ticks_max * 10 / 192;
	uint64_t r0_avg_us = r0_sw ? (r0_sum * 10 / 192 / r0_sw) : 0;
	uint64_t r0_max_us = r0_max * 10 / 192;
	int off = snprintf(buf, sizeof(buf),
	    "mode=%d ready=%d rings=%d/%u cur=%u next=%u state=%u",
	    mode, pready, rcfg, hw_nr, cur, next, pstate);
	for (unsigned r = 0; r < A6_NRINGS && off > 0 && (size_t)off < sizeof(buf); r++) {
		off += snprintf(buf + off, sizeof(buf) - (size_t)off,
		    " | r%u sub=%llu f=%u/%u r/w=%x/%x sw=%llu pre=%llu",
		    r, rsub[r], rf[r], rdone[r], rr[r], rw[r], rsw[r], rpre[r]);
	}
	if (off > 0 && (size_t)off < sizeof(buf)) {
		(void)snprintf(buf + off, sizeof(buf) - (size_t)off,
		    " | to_r0=%llu (busy=%llu r0_avg=%lluus r0_max=%lluus) to_other=%llu sw_irqs=%llu avg=%lluus max=%lluus errs=%u last_err=0x%x",
		    to_r0, to_r0_busy, r0_avg_us, r0_max_us, to_r1, sw, avg_us, max_us, errs, last_err);
	}
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}

/* ---- hangs and resets (all with sweet_gpu_lock held) ---- */

/*
 * A hang is no progress: the completed fence has not moved for a while although work is queued.
 * progress_abs restarts whenever work is queued on an idle GPU.
 */
static uint32_t progress_fence[A6_NRINGS];
static uint64_t progress_abs;
/* Resets so far, and the fences each lost per ring: (lo[r], hi[r]] (the last LOST_RING of them) */
#define LOST_RING       8
static uint64_t recoveries;
static struct { uint32_t lo[A6_NRINGS], hi[A6_NRINGS]; int culprit; } lost[LOST_RING];	/* 0941: culprit = pid */

/*
 * GPU time of the submits that landed (their CP_ALWAYS_ON stamps, 19.2 MHz), by the process that queued them
 * (pid 0 = the kernel's presents), summed on every submit and logged every 5 s. Fences that fall out of the
 * stamp ring (A6_TS_SLOTS) before they are summed only count as "missed".
 */
#define GSTAT_OWNERS    6
static uint32_t gstat_next[A6_NRINGS] = { 1, 1, 1, 1 };
static uint64_t gstat_abs;
static bool gstat_force;     /* 0991: p phase: the line now, whatever the window */
static int gstat_pid[A6_NRINGS][A6_TS_SLOTS];
static char gstat_comm[A6_NRINGS][A6_TS_SLOTS][24];     /* GPU-54 G4.3: submitting comm per ring/fence slot */
static int ring_last_pid[A6_NRINGS];                    /* GPU-54 G4.3: newest submitting pid per ring */
static char ring_last_comm[A6_NRINGS][24];              /* GPU-54 G4.3: newest submitting comm per ring */
static struct { int pid; uint32_t n; uint64_t busy; } gstat_own[GSTAT_OWNERS + 1];     /* last: everyone else */
static uint32_t gstat_n, gstat_missed;
static uint64_t gstat_busy, gstat_longest;

static void tlb_stats_locked(bool flush);       /* 1039 */
static void gpu_hang_record(int pid, const char *comm, unsigned ring, bool synthetic); /* GPU-54 G4.3 */

static void
gpu_owner_locked(uint32_t fence, int pid, const char *comm)
{
	if (fence) {
		unsigned r = A6_FENCE_RING(fence);
		uint32_t seq = A6_FENCE_SEQ(fence);
		uint32_t slot = seq % A6_TS_SLOTS;
		gstat_pid[r][slot] = pid;
		ring_last_pid[r] = pid;
		const char *nm = (comm != NULL && comm[0] != '\0') ? comm : (pid == 0 ? "present" : "?");
		strlcpy(gstat_comm[r][slot], nm, sizeof(gstat_comm[r][slot]));
		strlcpy(ring_last_comm[r], nm, sizeof(ring_last_comm[r]));
	}
}

static void
gpu_stats_locked(void)
{
	for (unsigned r = 0; r < A6_NRINGS; r++) {
		uint32_t done = a6_ring_fence_read(&gpu, r);
		if (done == 0 && gpu.rb[r].fence == 0) {
			continue;
		}
		int32_t diff = A6_FENCE_DIFF(done, gstat_next[r]);
		if (diff >= (int32_t)A6_TS_SLOTS) {
			gstat_missed += (uint32_t)(diff - (int32_t)A6_TS_SLOTS + 1);
			gstat_next[r] = (done - A6_TS_SLOTS + 1u) & A6_FENCE_SEQ_MASK;
			if (gstat_next[r] == 0 || gstat_next[r] == A6_FENCE_SEQ_MASK) {
				gstat_next[r] = 1;
			}
		}
		while (A6_FENCE_DIFF(done, gstat_next[r]) >= 0) {
			uint32_t seq = gstat_next[r];
			uint64_t t = a6_submit_time_ring(&gpu, r, seq);
			int pid = gstat_pid[r][seq % A6_TS_SLOTS], o;
			if (SWEET_TRACE_ON()) {        /* 0994: the fence's raw stamps (start, end) */
				uint64_t st[2] = { 0, 0 };
				uint64_t ts_base = a6_ts_off_of(r);
				a6_read(a6_pool_pa(&gpu, A6_OFF_SCRATCH + ts_base) + 16ull * (seq % A6_TS_SLOTS), st, 16);
				SWEET_TRACE(SWT_GPU_DONE, A6_FENCE_MAKE(r, seq), st[0], st[1], pid);
			}
			for (o = 0; o < GSTAT_OWNERS && gstat_own[o].n && gstat_own[o].pid != pid; o++) {
			}
			gstat_own[o].pid = o < GSTAT_OWNERS ? pid : -1;
			gstat_own[o].n++;
			gstat_own[o].busy += t;
			gstat_n++;
			gstat_busy += t;
			dcvs_cp_busy += t;      /* 1036: DCVS fallback source */
			if (t > dcvs_max_job_ticks) {
				dcvs_max_job_ticks = t;
			}
			if (t > gstat_longest) {
				gstat_longest = t;
			}
			gstat_next[r] = (seq + 1u) & A6_FENCE_SEQ_MASK;
			if (gstat_next[r] == 0 || gstat_next[r] == A6_FENCE_SEQ_MASK) {
				gstat_next[r] = 1;
			}
		}
	}
	uint64_t now = mach_absolute_time(), ns;
	if (gstat_abs == 0) {
		gstat_abs = now;
	}
	absolutetime_to_nanoseconds(now - gstat_abs, &ns);
	if (ns < 5000000000ULL && !gstat_force) {
		return;
	}
	gstat_force = false;
	if (ns < 1000000) {
		ns = 1000000;
	}
	if (gstat_n) {
		char who[160] = "", name[24];
		size_t w = 0;
		for (int o = 0; o <= GSTAT_OWNERS && gstat_own[o].n && w < sizeof(who) - 40; o++) {
			if (gstat_own[o].pid > 0) {
				proc_name(gstat_own[o].pid, name, sizeof(name));
			} else {
				strlcpy(name, gstat_own[o].pid == 0 ? "present" : "others", sizeof(name));
			}
			w += snprintf(who + w, sizeof(who) - w, " %s %u/%llums", name, gstat_own[o].n,
			    gstat_own[o].busy / 19200);
		}
		a6_log("5s: %u submits (%u missed), GPU busy %llu ms (%llu%%), longest %llu us, mean %llu us;%s\n",
		    gstat_n, gstat_missed, gstat_busy / 19200, gstat_busy * 100 / 19200 / (ns / 1000000),
		    gstat_longest * 10 / 192, gstat_busy * 10 / 192 / gstat_n, who);
	}
	tlb_stats_locked(true);         /* 1039 */
	gstat_n = gstat_missed = 0;
	gstat_busy = gstat_longest = 0;
	bzero(gstat_own, sizeof(gstat_own));
	gstat_abs = now;
}

/* 0991: p phase (SweetFramebuffer.cpp): the GPU stats line for the phase that ends; the window restarts now */
static void
sweet_gpu_stats_flush(void)
{
	if (!gpu_ready) {
		return;
	}
	nami_kpi_mtx_lock(sweet_gpu_lock);
	gstat_force = true;
	gpu_stats_locked();
	gstat_force = false;
	nami_kpi_mtx_unlock(sweet_gpu_lock);
}

void
sweet_gpu_ensure_awake_locked(void)
{
	if (!gpu_slumbering) {
		return;
	}
	gpu_bus_ensure_top();
	uint64_t t0 = mach_absolute_time(), ns = 0;
	int rc = a6_wake(&gpu);
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	gpu_last_wake_ms = (uint32_t)(ns / NSEC_PER_MSEC);
	if (rc == 0) {
		gpu_wake_cnt++;
		tlbva_cpre = -1;
		gpuperf_program_locked("wake");
		sweet_llcc_gpu_program(A6_SMMU_CB(gpu.gpu_cb));
		a6_tlb_flush(&gpu);
		__atomic_store_n(&gpu_slumbering, false, __ATOMIC_RELEASE);
		gpu_ts_unblock_locked();
		if (gpu_irq_attached && gpu_irq_on) {
			nami_kpi_irq_set_mask(gpu_irq_intid, false);
		}
		a6_log("wake: done in %u ms (slumbers %u wakes %u)\n", gpu_last_wake_ms, gpu_slumber_cnt, gpu_wake_cnt);
	} else {
		gpu_slumber_err++;
		a6_log("wake: FAILED in %u ms\n", gpu_last_wake_ms);
	}
}

static void
gpu_note_submit_locked(void)
{
	gpu_bus_ensure_top();
	sweet_gpu_ensure_awake_locked();
	if (a6_all_fences_done(&gpu)) {
		for (unsigned r = 0; r < A6_NRINGS; r++) {
			progress_fence[r] = a6_ring_fence_read(&gpu, r);
		}
		progress_abs = mach_absolute_time();
	}
	gpu_stats_locked();
}

static bool
gpu_hung_locked(uint32_t hang_ms)
{
	/*
	 * 0152: a hang is no progress at all, not just no fence: a long client IB (WebKit) keeps the CP moving
	 * (ring rptr, IB1 base and dwords left, IB2 left change) with the fence still behind. Those count as
	 * progress; and never less than sweetgpuhang ms (default 2000).
	 */
	static uint32_t sig[4];
	static uint32_t min_ms;
	if (!min_ms && !PE_parse_boot_argn("sweetgpuhang", &min_ms, sizeof(min_ms)))
		min_ms = 2000;
	if (hang_ms < min_ms)
		hang_ms = min_ms;
	if (gpu.preempt_ready) {
		a6_preempt_kick(&gpu);
		if (gpu.preempt_state == A6_PREEMPT_TRIGGERED) {
			uint64_t dt = a6_timestamp(&gpu) - gpu.preempt_start_ts;
			if (dt > (uint64_t)hang_ms * 19200ULL) {
				a6_log("preempt timeout: cur=%u next=%u cntl=0x%x sw_irqs=%llu dt=%llu ms\n",
				    gpu.cur_ring, gpu.next_ring, a6_rd(A6_GREG(0x8a0)), gpu.preempt_sw_irqs, dt / 19200ULL);
				return true;
			}
			return false;
		}
	}
	uint32_t now_sig[4] = { a6_rd(A6_GREG(0x806)), a6_rd(A6_GREG(0x928)), a6_rd(A6_GREG(0x92a)), a6_rd(A6_GREG(0x92d)) };
	uint32_t done[A6_NRINGS];
	bool moved = false;
	for (unsigned r = 0; r < A6_NRINGS; r++) {
		done[r] = a6_ring_fence_read(&gpu, r);
		if (done[r] != progress_fence[r]) {
			moved = true;
		}
	}
	uint64_t now = mach_absolute_time(), ns;
	if (moved || a6_all_fences_done(&gpu) || memcmp(sig, now_sig, sizeof(sig))) {
		for (unsigned r = 0; r < A6_NRINGS; r++) {
			progress_fence[r] = done[r];
		}
		progress_abs = now;
		memcpy(sig, now_sig, sizeof(sig));
		return false;
	}
	absolutetime_to_nanoseconds(now - progress_abs, &ns);
	return ns > hang_ms * 1000000ULL;
}

/* Soft reset + CP re-init; everything queued is lost, its fences complete at once (waiters return). */
static void
gpu_recover_locked(const char *why)
{
	uint64_t far;
	uint32_t syn, fsr = a6_fault_status(&gpu, &far, &syn);
	uint32_t done[A6_NRINGS];
	for (unsigned r = 0; r < A6_NRINGS; r++) {
		done[r] = a6_ring_fence_read(&gpu, r);
	}
	uint32_t cur = gpu.cur_ring & A6_RING_MASK;
	a6_log("%s: GPU hang or fault (r0 %u/%u r1 %u/%u r2 %u/%u r3 %u/%u cur=%u pstate=%u pcntl=%x smmu fsr %x far %llx fsynr0 %x): reset\n",
	    why, gpu.rb[0].fence, done[0], gpu.rb[1].fence, done[1], gpu.rb[2].fence, done[2], gpu.rb[3].fence, done[3],
	    cur, gpu.preempt_state, a6_rd(A6_GREG(0x8a0)), fsr, far, syn);
	/* where the CP was: ring read pointer, IB1/IB2 (base + dwords left), SQE status */
	a6_log("%s: rb cur=%u rptr %x wptr %x (r1 %x/%x r2 %x/%x r3 %x/%x), ib1 %08x%08x rem %x, ib2 %08x%08x rem %x, rbbm status %x, sqe stat %x\n", why,
	    cur, a6_rd(A6_GREG(0x806)), gpu.rb[cur].wptr,
	    a6_ring_rptr(&gpu, 1), gpu.rb[1].wptr, a6_ring_rptr(&gpu, 2), gpu.rb[2].wptr, a6_ring_rptr(&gpu, 3), gpu.rb[3].wptr,
	    a6_rd(A6_GREG(0x929)), a6_rd(A6_GREG(0x928)), a6_rd(A6_GREG(0x92a)),
	    a6_rd(A6_GREG(0x92c)), a6_rd(A6_GREG(0x92b)), a6_rd(A6_GREG(0x92d)), a6_rd(A6_GREG(0x210)),
	    a6_rd(A6_GREG(0x908)));
	a6_log("%s: addr_mode cp=%x rb=%x hlsq=%x sp=%x uche=%x gras=%x tpl1=%x | nc rb=%x sp=%x tpl1=%x gmem=%x\n", why,
	    a6_rd(A6_GREG(0x0842)), a6_rd(A6_GREG(0x8e05)), a6_rd(A6_GREG(0xbe05)), a6_rd(A6_GREG(0xae01)),
	    a6_rd(A6_GREG(0x0e00)), a6_rd(A6_GREG(0x8601)), a6_rd(A6_GREG(0xb601)),
	    a6_rd(A6_GREG(0x8e08)), a6_rd(A6_GREG(0xae02)), a6_rd(A6_GREG(0xb604)), a6_rd(A6_GREG(0x8e50)));
	uint32_t slot_idx = (uint32_t)(recoveries % LOST_RING);
	for (unsigned r = 0; r < A6_NRINGS; r++) {
		lost[slot_idx].lo[r] = done[r];
		lost[slot_idx].hi[r] = gpu.rb[r].fence;
	}
	/* 0941 / GPU-54 G4.3: identify hung ring, pid, and comm (active ring first, else highest non-idle ring). */
	unsigned blame_ring = cur;
	int32_t cdiff = A6_FENCE_DIFF(gpu.rb[cur].fence, done[cur]);
	if (cdiff <= 0) {
		for (unsigned r = A6_NRINGS; r-- > 0;) {
			int32_t rd = A6_FENCE_DIFF(gpu.rb[r].fence, done[r]);
			if (rd > 0) {
				blame_ring = r;
				cdiff = rd;
				break;
			}
		}
	}
	uint32_t cdone = done[blame_ring];
	uint32_t next_seq = (cdone + 1u) & A6_FENCE_SEQ_MASK;
	if (next_seq == 0 || next_seq == A6_FENCE_SEQ_MASK) {
		next_seq = 1;
	}
	int culprit_pid = -1;
	char culprit_comm[24] = "?";
	if (cdiff > 0 && cdiff <= (int32_t)A6_TS_SLOTS) {
		uint32_t s = next_seq % A6_TS_SLOTS;
		culprit_pid = gstat_pid[blame_ring][s];
		strlcpy(culprit_comm, gstat_comm[blame_ring][s], sizeof(culprit_comm));
	} else if (cdiff > 0 && ring_last_pid[blame_ring] > 0) {
		culprit_pid = ring_last_pid[blame_ring];
		strlcpy(culprit_comm, ring_last_comm[blame_ring], sizeof(culprit_comm));
	}
	lost[slot_idx].culprit = culprit_pid;
	a6_log("%s: the job of pid %d (%s, ring %u) hung or faulted\n", why, culprit_pid, culprit_comm, blame_ring);
	gpu_hang_record(culprit_pid, culprit_comm, blame_ring, false);
	gpuhang_dump_locked(why);       /* 1161: kern.sweet_gpuhang_dump */
	recoveries++;
	gpu_ts_block_locked();
	if (a6_recover(&gpu)) {
		a6_log("%s: GPU not recovered\n", why);
		gpu_ready = false;
	} else {
		gpuperf_program_locked("recovery");     /* 1160: the soft reset lost the selects */
		sweet_llcc_gpu_program(A6_SMMU_CB(gpu.gpu_cb));        /* 1317: GBIF and the bank's MAIR again */
		gpu_ts_unblock_locked();
	}
	a6_fence_force(&gpu);
	nami_surface_gpu_kick();       /* GPU-19: kick after a6_recover/a6_fence_force so forced fences are visible */
	for (unsigned r = 0; r < A6_NRINGS; r++) {
		progress_fence[r] = gpu.rb[r].fence;
	}
	progress_abs = mach_absolute_time();
	tlbva_cpre = -1;
	thread_wakeup((event_t)&gpu_irq_chan);  /* 0999: interrupt waiters see the forced fence now */
	if (__atomic_load_n(&gpu_event_active_count, __ATOMIC_RELAXED) != 0) {
		thread_wakeup((event_t)&gpu_event_chan);
	}
}

/*
 * ---- 1039: kern.sweet_gpu_tlb (default 0 = a full context-bank flush, TLBIALL + TLBSYNC, after every map/unmap) ----
 *   1  unmaps of <= 512 4K pages: one TLBIVA per page on the GPU context bank (MMU-500 CB + 0x600, 64-bit store,
 *      AArch64 format VA[55:12], ASID 0 = the bank's TTBR0 ASID; our PTEs are global, nG clear, which TLBIVA matches
 *      too), then TLBSYNC and TLBSTATUS polled; maps whose 4K entries were all invalid before: no invalidate (the
 *      SMMU caches no invalid entries; page tables only gain entries; new tables hang off invalid slots). A map that
 *      replaced a valid entry (surface slot reuse, a BO mapped over another) or failed: the full flush as before.
 *   2  only the unmap part, 3 only the map part (to isolate a fault)
 * Risk: MMU-500's next-page prefetcher (CB ACTLR.CPRE; Linux turns it off for errata) could keep a prefetched entry
 * TLBIVA misses: ACTLR is logged when the mode is set. Line SWEET GPU: tlb 5s: full F | va V pages in U unmaps |
 * map skipped S (only while nonzero).
 */
static int tlb_mode;
static uint32_t tlb_full, tlb_va, tlb_unmaps, tlb_skip;

static void
tlb_after_map_locked(int rc)
{
	if (gpu_slumbering) { return; }
	if (rc == 0 && (tlb_mode == 1 || tlb_mode == 3) && !a6_map_replaced) {
		tlb_skip++;
		return;
	}
	a6_tlb_flush(&gpu);
	tlb_full++;
}

static void
tlb_after_unmap_locked(uint64_t iova, uint64_t size)
{
	if (gpu_slumbering) { return; }
	uint64_t n = (size + 0xfff) >> 12;
	if ((tlb_mode == 1 || tlb_mode == 2) && n != 0 && n <= 512) {
		uint64_t cb = A6_SMMU_CB(gpu.gpu_cb);
		volatile uint64_t *tlbiva = (volatile uint64_t *)(uintptr_t)gpu_io(cb + 0x600);
		__asm__ volatile ("dsb osh" ::: "memory");      /* the cleared PTEs before the invalidates */
		for (uint64_t i = 0; i < n; i++) {
			*tlbiva = ((iova & ~0xfffULL) + (i << 12)) >> 12;
		}
		a6_wr(cb + 0x7f0, 0);                           /* TLBSYNC */
		for (unsigned i = 0; i < 1000 && (a6_rd(cb + 0x7f4) & 1); i++) {
			nami_kpi_delay_us(10);
		}
		tlb_va += (uint32_t)n;
		tlb_unmaps++;
		return;
	}
	a6_tlb_flush(&gpu);
	tlb_full++;
}

static void
tlb_stats_locked(bool flush)
{
	if (flush && (tlb_mode || tlb_va || tlb_skip)) {
		a6_log("tlb 5s: full %u | va %u pages in %u unmaps | map skipped %u | mode %d\n", tlb_full, tlb_va,
		    tlb_unmaps, tlb_skip, tlb_mode);
	}
	if (flush) {
		tlb_full = tlb_va = tlb_unmaps = tlb_skip = 0;
	}
}

static int
sysctl_sweet_gpu_tlb (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, tlb_mode, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > 3) {
		return EINVAL;
	}
	nami_kpi_mtx_lock(sweet_gpu_lock);
	tlb_mode = value;
	a6_map_check = value == 1 || value == 3;
	uint32_t actlr = gpu_ready && value ? a6_rd(A6_SMMU_CB(gpu.gpu_cb) + 0x4) : 0;
	if (gpu_ready) {
		a6_tlb_flush(&gpu);     /* start from a clean TLB either way */
	}
	nami_kpi_mtx_unlock(sweet_gpu_lock);
	printf("SWEET GPU: tlb %d (1 per-page unmap + no flush on fresh maps, 2 unmap only, 3 map only); cb%d actlr %x%s\n",
	    value, gpu.gpu_cb, actlr, (actlr & 2) ? " (CPRE prefetch on)" : "");
	return 0;
}

/* ---- the panel ---- */

/*
 * 0905: double-buffered GPU present (boot-arg sweetfbflip=1; ios-sailfish 0164 does this on the Pixel 1).
 * The GPU blits each frame into the buffer the panel is not scanning (A6_FB_PA or A6_FB_PA + A6_FB_BUF_OFF);
 * once that blit's fence has landed, VIG0 and VIG1 are pointed at it and CTL0 flushed: with ABL's
 * autorefresh the next frame start latches both pipes at once, so the panel never shows a half-drawn frame
 * (the single-buffer path blits into the buffer being scanned out). Until the flip has latched (CTL0's
 * VIG flush bits read back clear, or two 60 Hz frames passed) nothing is written into the old buffer:
 * the present reports "busy" and the framebuffer retries on its next tick.
 */
static int fb_flip = -1;                /* boot-arg sweetfbflip */
static uint32_t scan_buf;               /* 0 = A6_FB_PA (ABL's), 1 = the second buffer */
static uint32_t back_fence;             /* latest present queued into the back buffer, 0 = none */
static uint64_t stat_flips;
static uint32_t stat_flip_late;         /* flips taken as latched by time, not by CTL0's flush bits */
/*
 * 1263: a third panel buffer for 1262's composites (nami.display.present_layers bit 2, 0x4). With two buffers a composite
 * waits until the last flip has latched (the old front buffer may still be scanned), i.e. up to a panel frame after
 * the previous composite landed; with three it draws into the one that is neither on screen nor the old front, and
 * only the flip waits. Buffer 2 is 10 MB from the GPU pool below 4 GB (the MDP reads it untranslated, as the scanout
 * slots), mapped for the GPU above the two splash buffers; taken the first time the bit is seen, kept for the boot.
 * Only composites (which cover the whole panel) draw into it. Without the bit: exactly the two-buffer rules.
 */
#define BUF_GVA(b)              (A6_GVA_FB + (uint64_t)(b) * A6_FB_BUF_OFF)
static uint32_t prev_buf;               /* the buffer scanned before the last flip: busy until that flip latched */
static int back_buf = -1;               /* the buffer back_fence's frame is in (-1: none queued) */
static int draw_buf;                    /* the buffer the present being queued draws into (present_submit_unlock) */
static int cpu_buf = 1;                 /* sweet_gpu_cpu_target's buffer, for sweet_gpu_cpu_flip */
static uint64_t fb3_pa;                 /* buffer 2, 0 = none (yet) */
static bool fb3_failed;
static uint32_t lay_buf3;               /* composites drawn into buffer 2 (the 5 s line) */
int sweet_gpu_pool_alloc(uint64_t bytes, uint64_t *pa);
void sweet_gpu_pool_free(uint64_t pa, uint64_t bytes);

static uint64_t
buf_pa(uint32_t b)
{
	return b < 2 ? A6_FB_PA + b * A6_FB_BUF_OFF : fb3_pa;
}

static bool
sweet_gpu_is_fb_pa(uint64_t pa)
{
	if (fb3_pa != 0 && pa >= fb3_pa && pa < fb3_pa + A6_FB_BUF_OFF) {
		return true;
	}
	return pa >= A6_FB_PA && pa < A6_FB_PA + 2 * A6_FB_BUF_OFF;
}

static bool
fb3_ready_locked(void)
{
	if (fb3_pa != 0) {
		return true;
	}
	if (fb3_failed || A6_FB_BUF_OFF == 0) {
		return false;
	}
	uint64_t pa = 0;
	if (sweet_gpu_pool_alloc(A6_FB_BUF_OFF, &pa) != 0 || pa == 0) {
		fb3_failed = true;
		a6_log("present: third panel buffer: no %#llx bytes in the GPU pool: two buffers\n", A6_FB_BUF_OFF);
		return false;
	}
	if (pa + A6_FB_BUF_OFF > (1ULL << 32) || (pa & 0xfff)) {
		sweet_gpu_pool_free(pa, A6_FB_BUF_OFF);
		fb3_failed = true;
		a6_log("present: third panel buffer: pool block %#llx not below 4 GB: two buffers\n", pa);
		return false;
	}
	int rc = a6_map(&gpu, BUF_GVA(2), pa, A6_FB_BUF_OFF);
	tlb_after_map_locked(rc);
	if (rc != 0) {
		a6_unmap(&gpu, BUF_GVA(2), A6_FB_BUF_OFF);
		a6_tlb_flush(&gpu);
		sweet_gpu_pool_free(pa, A6_FB_BUF_OFF);
		fb3_failed = true;
		a6_log("present: third panel buffer: GPU map failed (%d): two buffers\n", rc);
		return false;
	}
	fb3_pa = pa;
	a6_log("present: third panel buffer at PA %#llx (GPU %#llx)\n", pa, BUF_GVA(2));
	return true;
}

static bool
fb_flip_on(void)
{
	if (fb_flip < 0) {
		const struct nami_display_gpu_ops *disp = nami_display_gpu();
		if (disp == NULL) {
			return false;   /* no display driver yet: ask again */
		}
		int on = 0;
		PE_parse_boot_argn("sweetfbflip", &on, sizeof(on));
		fb_flip = on && A6_FB_BUF_OFF != 0 && disp->flip != NULL;
		if (on) {
			a6_log("present: double-buffered (%s)\n", fb_flip ? "on" : "no second buffer, or the display cannot flip");
		}
	}
	return fb_flip > 0;
}

static bool
flip_latched_locked(void)
{
	const struct nami_display_gpu_ops *disp = nami_display_gpu();
	if (disp == NULL || disp->flip_state == NULL) {
		return true;
	}
	int st = disp->flip_state();
	if (st == NAMI_DISPLAY_FLIP_LATE) {
		stat_flip_late++;
	}
	return st != NAMI_DISPLAY_FLIP_PENDING;
}

static void
flip_to_locked(uint32_t buf)
{
	const struct nami_display_gpu_ops *disp = nami_display_gpu();
	/* 1263: buffer 2 too. false: the display holds the pipes (0948); p mdp restore puts this buffer back */
	uint64_t to = buf_pa(buf);
	if (disp == NULL || disp->flip == NULL || !disp->flip(buf_pa(scan_buf), to)) {
		return;
	}
	prev_buf = scan_buf;    /* 1263 */
	scan_buf = buf;
	if (stat_flips++ < 3) {
		a6_log("present: flip %llu to 0x%llx\n", stat_flips, to);
	}
}

/* The back buffer's latest blit has landed: show it. With sweet_gpu_lock. */
static void
flip_poll_locked(void)
{
	if (back_fence && a6_fence_done(&gpu, back_fence) && flip_latched_locked()) {
		flip_to_locked(back_buf >= 0 ? (uint32_t)back_buf : scan_buf ^ 1);
		back_fence = 0;
		back_buf = -1;
	}
}

/*
 * 1263: the buffer a present draws into, -1 = none free (busy: the next tick). A frame already queued for the flip:
 * its buffer again (the GPU draws in order; the flip waits for the newest fence). Else a buffer that is not on screen
 * and, while the last flip has not latched, not the old front either. Two buffers: the one not on screen once the
 * last flip latched (as 0905). Three (NAMI_GPU_COMPOSITE_TRIPLE): also while it has not.
 */
static int
back_target_locked(bool third)
{
	if (back_fence) {
		return back_buf >= 0 ? back_buf : (int)(scan_buf ^ 1);
	}
	bool latched = flip_latched_locked();
	uint32_t nb = third && fb3_ready_locked() ? 3 : 2;
	for (uint32_t b = 0; b < nb; b++) {
		if (b != scan_buf && (latched || b != prev_buf)) {
			return (int)b;
		}
	}
	return -1;
}

/* From the framebuffer's vsync tick: a finished frame waiting in the back buffer goes on screen. */
static void
sweet_gpu_flip_poll(void)
{
	if (!gpu_ready || fb_flip <= 0 || !back_fence) {
		return;
	}
	if (nami_kpi_mtx_trylock(sweet_gpu_lock)) {
		flip_poll_locked();
		nami_kpi_mtx_unlock(sweet_gpu_lock);
	}
}

/* Before the CPU draws into A6_FB_PA again (framebuffer fallback): scan that buffer out. */
static void
sweet_gpu_scanout_front(void)
{
	if (!gpu_ready || fb_flip <= 0 || (scan_buf == 0 && !back_fence)) {
		return;
	}
	nami_kpi_mtx_lock(sweet_gpu_lock);
	back_fence = 0;
	back_buf = -1;  /* 1263 */
	if (scan_buf != 0) {
		flip_to_locked(0);
		a6_log("present: back to the front buffer for the CPU path\n");
	}
	nami_kpi_mtx_unlock(sweet_gpu_lock);
}

/* DSP-17: reset panel buffer selection to buffer 0 while blanked (before sweet_scan_leave restores DMA0). */
static void
sweet_gpu_panel_reset_front(void)
{
	nami_kpi_mtx_lock(sweet_gpu_lock);
	back_fence = 0;
	back_buf = -1;
	prev_buf = 0;
	scan_buf = 0;
	nami_kpi_mtx_unlock(sweet_gpu_lock);
}

static void
show_front(bool blanked)
{
	if (blanked) {
		sweet_gpu_panel_reset_front();
	} else {
		sweet_gpu_scanout_front();
	}
}

static uint64_t
sweet_gpu_flip_count(void)
{
	return __atomic_load_n(&stat_flips, __ATOMIC_RELAXED);
}

/*
 * 0946 (sweetfbx & 8): frames the CPU copies to the panel, past the GPU's ring. Which panel buffer to draw into
 * (physical address): with sweetfbflip=1 the one not on screen, once the last flip has latched (1: busy, try
 * again), else the scanned one; sweet_gpu_cpu_flip() then shows it at the next frame start.
 */
static int
sweet_gpu_cpu_target(uint64_t *pa)
{
	*pa = A6_FB_PA;
	if (!fb_flip_on()) {
		return 0;
	}
	nami_kpi_mtx_lock(sweet_gpu_lock);
	flip_poll_locked();
	int b = back_fence ? -1 : back_target_locked(false);     /* 1263 */
	if (b < 0) {
		nami_kpi_mtx_unlock(sweet_gpu_lock);
		return 1;
	}
	cpu_buf = b;
	*pa = buf_pa((uint32_t)b);
	nami_kpi_mtx_unlock(sweet_gpu_lock);
	return 0;
}

static void
sweet_gpu_cpu_flip(void)
{
	if (fb_flip <= 0) {
		return;
	}
	nami_kpi_mtx_lock(sweet_gpu_lock);
	flip_to_locked((uint32_t)cpu_buf);      /* 1263 */
	nami_kpi_mtx_unlock(sweet_gpu_lock);
}

static uint64_t
sweet_gpu_front_address(void)
{
	return buf_pa(scan_buf);
}

/* ---- surfaces ---- */


static int present_wait_locked(uint32_t k, const char *why);

/* 1262: 8 surface slots; a caller that cycles one layer uses only the first 4 (as before), NAMI_GPU_IMPORT_LAYERED all 8
 * (two composited rings of 3 surfaces each would otherwise remap every frame) */
#define SLOTS           8
#define SLOT_IOVA(n)    (0x100000000ULL + 0x1000000ULL * (n))
#define SLOT_MAX        0x1000000ULL
#define SLOT_PAGES      1024

static struct {
	uint64_t key;
	uint64_t pages[SLOT_PAGES];
	uint32_t npages, page_size;
	uint64_t used;          /* for LRU */
} slot[SLOTS];
static uint64_t slot_clock;

static int
sweet_gpu_surface_slot(uint64_t key)
{
	for (int i = 0; i < SLOTS; i++) {
		if (slot[i].key == key && slot[i].npages) {
			slot[i].used = ++slot_clock;
			return i;
		}
	}
	return -1;
}

static int
sweet_gpu_map_surface(uint64_t key, const uint64_t *pages, uint32_t npages, uint32_t page_size, uint32_t flags)
{
	if (!gpu_ready || npages > SLOT_PAGES || (uint64_t)npages * page_size > SLOT_MAX) {
		return -1;
	}
	int s = 0;
	int live = (flags & NAMI_GPU_IMPORT_LAYERED) ? SLOTS : 4;
	for (int i = 1; i < live; i++) {
		if (slot[i].used < slot[s].used) {
			s = i;
		}
	}
	nami_kpi_mtx_lock(sweet_gpu_lock);
	(void)present_wait_locked(0, "surface remap");
	(void)present_wait_locked(1, "surface remap");
	int rc = a6_map_pages(&gpu, SLOT_IOVA(s), pages, npages, page_size);
	tlb_after_map_locked(rc);       /* 1039 (a slot reuse replaced valid entries: full flush) */
	nami_kpi_mtx_unlock(sweet_gpu_lock);
	if (rc) {
		slot[s].npages = 0;
		return -1;
	}
	memcpy(slot[s].pages, pages, npages * sizeof(uint64_t));
	slot[s].npages = npages;
	slot[s].page_size = page_size;
	slot[s].key = key;
	slot[s].used = ++slot_clock;
	a6_log("surface %llx -> slot %d (%u pages of %u)\n", key, s, npages, page_size);
	return s;
}

static void
sweet_gpu_drop_surface(uint64_t key)
{
	nami_kpi_mtx_lock(sweet_gpu_lock);
	for (int i = 0; i < SLOTS; i++) {
		if (slot[i].key == key) {
			slot[i].npages = 0;
			slot[i].key = 0;
			slot[i].used = 0;
		}
	}
	nami_kpi_mtx_unlock(sweet_gpu_lock);
}

#define IB_OFF          A6_OFF_FREE     /* the present IBs in the pool (two, PRESENT_IB) */
#define PRESENT_IB(k)   (IB_OFF + 0x4000ULL * (k))

static uint32_t present_fence[2];      /* of the present last queued from each IB slot */
static uint32_t present_next;
static uint32_t stat_busy;	/* 0158: presents put off a tick (slot still queued) */
/*
 * 1263: composite statistics (nami.display.present_layers): which present each IB slot holds (1 = a composite), and per
 * 5 s window the composites landed, their GPU time (a6_submit_time: the IB's own run, not the wait behind CA's render
 * work), queue->fence time, and the composites put off because the last flip had not latched or the IB slot was busy.
 */
static uint8_t present_kind[2];
static uint64_t lay_gpu_ticks, lay_land_abs;
static uint32_t lay_landed, lay_flipwait, lay_slotbusy;

/* With sweet_gpu_lock: the present from IB slot k has landed (or the GPU was reset). 0, or -1 if reset. */
static int
present_wait_locked(uint32_t k, const char *why)
{
	while (present_fence[k] && !a6_fence_done(&gpu, present_fence[k])) {
		if (gpu_hung_locked(500)) {
			gpu_recover_locked(why);
			return -1;
		}
		nami_kpi_mtx_unlock(sweet_gpu_lock);
		nami_kpi_delay_us(20);
		nami_kpi_mtx_lock(sweet_gpu_lock);
	}
	return 0;
}

/*
 * 0943: when each present's blit landed, for the framebuffer's 5 s line (fence us = queued -> fence seen
 * signalled, as finely as it is polled: every present, every vsync tick and every 1 ms of the present thread
 * while a blit is out).
 */
static uint64_t present_queued_abs[2];  /* 0 = landed (or never queued) */
static uint64_t present_land_abs, present_land_n;
/* 0946: SwapEnd -> blit landed (panel-visible), per present: the framebuffer tags each present with its SwapEnd */
static uint64_t present_tag, present_swap_abs[2], present_vis_abs, present_vis_n;

static void
present_landed_locked(uint64_t now)
{
	for (uint32_t k = 0; k < 2; k++) {
		if (present_queued_abs[k] && (!present_fence[k] || a6_fence_done(&gpu, present_fence[k]))) {
			present_land_abs += now - present_queued_abs[k];
			if (present_kind[k] == 1 && present_fence[k]) {        /* 1263 */
				lay_gpu_ticks += a6_submit_time(&gpu, present_fence[k]);
				lay_land_abs += now - present_queued_abs[k];
				lay_landed++;
			}
			present_land_n++;
			present_queued_abs[k] = 0;
			if (present_swap_abs[k] != 0 && now > present_swap_abs[k]) {	/* 0946 */
				present_vis_abs += now - present_swap_abs[k];
				present_vis_n++;
			}
			present_swap_abs[k] = 0;
		}
	}
}

/* True while a present's blit is still out. Never blocks. */
static bool
sweet_gpu_present_poll(void)
{
	if (!gpu_ready || !(present_queued_abs[0] | present_queued_abs[1])) {
		return false;
	}
	if (nami_kpi_mtx_trylock(sweet_gpu_lock)) {
		present_landed_locked(mach_absolute_time());
		nami_kpi_mtx_unlock(sweet_gpu_lock);
	}
	return (present_queued_abs[0] | present_queued_abs[1]) != 0;
}

/* 1310: a frame still on its way to the panel (back buffer waiting for its fence, or a present not landed)? No lock. */
static bool
sweet_gpu_present_busy(void)
{
	return gpu_ready && ((fb_flip > 0 && back_fence != 0) || (present_queued_abs[0] | present_queued_abs[1]) != 0);
}

/* Sum (absolute time) and count of blit->fence latencies since the last call (0 when the GPU lock is busy). */
static void
sweet_gpu_present_landed(uint64_t *sum_abs, uint64_t *n)
{
	*sum_abs = *n = 0;
	if (!gpu_ready || !nami_kpi_mtx_trylock(sweet_gpu_lock)) {
		return;
	}
	*sum_abs = present_land_abs;
	*n = present_land_n;
	present_land_abs = present_land_n = 0;
	nami_kpi_mtx_unlock(sweet_gpu_lock);
}
/*
 * 0949: CPU present after the GPU. SwapEnd comes once CA has *queued* the frame's rendering, not when the GPU has
 * drawn it: the GPU blit sits behind that work on the ring by itself, a CPU copy does not. The last fence
 * submitted (at SwapEnd), and a wait for it that sleeps in 100 us steps.
 */
static uint32_t
sweet_gpu_fence_submitted(void)
{
	return gpu_ready ? gpu.rb[0].fence : 0;
}

static int
sweet_gpu_fence_wait_soft(uint32_t fence, unsigned ms)
{
	if (!gpu_ready || fence == 0) {
		return 0;
	}
	uint64_t deadline, step;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	nanoseconds_to_absolutetime(1000000ULL, &step);
	while (!a6_fence_done(&gpu, fence)) {
		uint64_t now = mach_absolute_time();
		if (!gpu_ready || now >= deadline) {
			return -1;
		}
		uint64_t wake = now + step;
		if (wake > deadline) {
			wake = deadline;
		}
		(void)assert_wait_deadline((event_t)&gpu_irq_chan, THREAD_UNINT, wake);
		if (a6_fence_done(&gpu, fence)) {
			nami_kpi_clear_wait(current_thread(), THREAD_AWAKENED);
			return 0;
		}
		thread_block(THREAD_CONTINUE_NULL);
	}
	return 0;
}

/* 0946: sum and count of SwapEnd -> blit landed since the last call (0 when the GPU lock is busy). */
static void
sweet_gpu_present_visible(uint64_t *sum_abs, uint64_t *n)
{
	*sum_abs = *n = 0;
	if (!gpu_ready || !nami_kpi_mtx_trylock(sweet_gpu_lock)) {
		return;
	}
	*sum_abs = present_vis_abs;
	*n = present_vis_n;
	present_vis_abs = present_vis_n = 0;
	nami_kpi_mtx_unlock(sweet_gpu_lock);
}

#define PANEL_W         1080
#define PANEL_H         2340
#define DISPLAY_MASK_OFF        0x500000ULL     /* 2x2 corner mattes, one per corner */
#define DISPLAY_MASK_SIDE       256u
#define DISPLAY_MASK_DIM        (DISPLAY_MASK_SIDE * 2)
#define DISPLAY_MASK_PITCH      (DISPLAY_MASK_DIM * 4)
#define DISPLAY_STAGE_OFF       0x600000ULL     /* panel-sized; only the corner bands are used */

static uint32_t display_mask_radius;

static uint64_t stat_frames, stat_clean_abs, stat_gpu_abs;

/* The four corner mattes: black, alpha = 1 - coverage of the image (SweetDisplayMask.h). */
static void
display_mask_build(uint32_t r, uint32_t ext)
{
	uint32_t *atlas = (uint32_t *)(pool_kva + DISPLAY_MASK_OFF);
	uint8_t row[DISPLAY_MASK_SIDE];
	uint32_t seg = 0;

	for (uint32_t cy = 0; cy < ext; cy++) {
		sweet_display_corner_row(r, ext, cy, &seg, row);
		for (uint32_t corner = 0; corner < 4; corner++) {
			/* Bit 0: right corner, bit 1: bottom; mirror the top-left one. */
			uint32_t ty = (corner >> 1) * DISPLAY_MASK_SIDE + ((corner & 2) ? ext - 1 - cy : cy);
			uint32_t *line = atlas + (size_t)ty * DISPLAY_MASK_DIM + (corner & 1) * DISPLAY_MASK_SIDE;
			for (uint32_t cx = 0; cx < ext; cx++) {
				line[(corner & 1) ? ext - 1 - cx : cx] = (uint32_t)(255 - row[cx]) << 24;
			}
		}
	}
	if (pool_is_wc) {
		__asm__ volatile ("dsb sy" ::: "memory");
	} else {
		nami_kpi_dcache_op((uint64_t)(uintptr_t)atlas, DISPLAY_MASK_PITCH * DISPLAY_MASK_DIM, NAMI_DCACHE_FLUSH);
	}
}

/*
 * 1262: the end of a present, shared by sweet_gpu_present and sweet_gpu_composite: with the GPU lock held, puts
 * the IB (n dwords) on the ring, unlocks, keeps the present statistics. 0 queued, 1 busy (the IB slot two presents
 * back still queued, or put off), -1 failed.
 */
static int
present_submit_unlock(uint32_t *ib, uint32_t n, uint64_t t0, uint64_t t1, uint32_t kind)
{
	/*
	 * Not waited for: the vsync timer must not block behind the Metal clients' work queued ahead of it
	 * (a waited present took 15-30 ms with metal2vulkan's frames in the ring, and the vsync notifications
	 * CA paces on came late). Two IB slots: only the one two presents back must have landed.
	 */
	uint32_t k = present_next & 1;
	/*
	 * 0158: never block the vsync tick behind client render jobs. The present of this IB slot (two frames
	 * back) still queued: 1, "busy" — the framebuffer keeps the frame and tries again on the next tick
	 * (sweetpresentwait=1: the old blocking wait).
	 */
	static int block = -1;
	if (block < 0 && !PE_parse_boot_argn("sweetpresentwait", &block, sizeof(block)))
		block = 0;
	if (!block && present_fence[k] && !a6_fence_done(&gpu, present_fence[k])) {
		if (gpu_hung_locked(500)) {
			gpu_recover_locked("present");
			nami_kpi_mtx_unlock(sweet_gpu_lock);
			return -1;
		}
		stat_busy++;
		lay_slotbusy += kind == 1;      /* 1263 */
		nami_kpi_mtx_unlock(sweet_gpu_lock);
		return 1;
	}
	int rc = present_wait_locked(k, "present");
	if (rc == 0) {
		a6_write(a6_pool_pa(&gpu, PRESENT_IB(k)), ib, 4ULL * n);
		gpu_note_submit_locked();
		present_fence[k] = a6_submit_ib_async(&gpu, a6_pool_va(PRESENT_IB(k)), n, 100);
		gpu_owner_locked(present_fence[k], 0, "present");
		present_queued_abs[k] = present_fence[k] ? mach_absolute_time() : 0;	/* 0943 */
		present_swap_abs[k] = present_fence[k] ? present_tag : 0;	/* 0946 */
		present_kind[k] = (uint8_t)kind;        /* 1263 */
		rc = present_fence[k] ? 0 : -1;
		present_next++;
		if (fb_flip > 0 && present_fence[k]) {
			back_fence = present_fence[k];	/* 0905: flipped to once it lands (flip_poll_locked) */
			back_buf = draw_buf;            /* 1263 */
			lay_buf3 += kind == 1 && draw_buf == 2;
		}
	}
	nami_kpi_mtx_unlock(sweet_gpu_lock);
	uint64_t t2 = mach_absolute_time();
	stat_clean_abs += t1 - t0;
	stat_gpu_abs += t2 - t1;
	/*
	 * 0942: the present line per window of 300 frames, readable on its own: how long the window took and the
	 * presents a second in it, the mean cache clean and blit queueing per frame, and what happened in that window
	 * only (presents put off because the previous blit was still queued, flips, flips taken as latched by time),
	 * with the mode (single buffer / flip) and the GPU clock step. The totals since boot follow in brackets.
	 */
	static uint64_t win_abs;
	static uint32_t win_busy, win_late;
	static uint64_t win_flips;
	if (win_abs == 0) {
		win_abs = t0;
	}
	if ((++stat_frames % 300) == 0) {
		uint64_t c, g, span;
		absolutetime_to_nanoseconds(stat_clean_abs, &c);
		absolutetime_to_nanoseconds(stat_gpu_abs, &g);
		absolutetime_to_nanoseconds(t2 - win_abs, &span);
		uint32_t freq = 0;
		PE_parse_boot_argn("sweetgpufreq", &freq, sizeof(freq));
		a6_log("present: 300 frames in %llu ms = %llu.%llu/s (%s, gpufreq %u); per frame clean %llu us, blit %llu us; "
		    "put off %u, flips %llu, late %u [total %llu frames, put off %u, flips %llu, late %u]\n",
		    span / 1000000, span ? 300000000000ULL / span : 0, span ? (3000000000000ULL / span) % 10 : 0,
		    fb_flip > 0 ? "flip" : "single buffer", freq, c / 1000 / 300, g / 1000 / 300, stat_busy - win_busy,
		    stat_flips - win_flips, stat_flip_late - win_late, stat_frames, stat_busy, stat_flips, stat_flip_late);
		stat_clean_abs = stat_gpu_abs = 0;
		win_abs = t2;
		win_busy = stat_busy;
		win_flips = stat_flips;
		win_late = stat_flip_late;
	}
	return rc;
}

/*
 * Blit a mapped surface, scaled to fit and centred, into the panel memory
 * (rows of fb_pitch bytes). With corner_radius, the image gets continuous
 * corners: the rows they cover go to a staging image in the pool first (same
 * blit, scissored), get the mattes blended over, and only then reach the
 * panel, which scans out continuously. The CPU rendered the source through
 * its cache: clean it through kva first (0: no clean). Waits for the GPU (a
 * few ms).
 */
static uint32_t sweet_present_ib[10 * A6_BLIT_MAX_DW]; /* guarded by sweet_gpu_lock */

static int
sweet_gpu_present(const struct nami_gpu_frame *f, struct nami_gpu_rect *placed)
{
	int s = f->surface;
	uintptr_t kva = f->kva;
	uint32_t offset = f->offset, w = f->width, h = f->height, pitch = f->pitch;
	uint32_t fb_pitch = f->panel_pitch, corner_radius = f->corner_radius;
	present_tag = f->swap_abs;      /* 0946 */
	if (!gpu_ready || s < 0 || s >= SLOTS || !slot[s].npages || w == 0 || h == 0 ||
	    (pitch & 63) || (fb_pitch & 63) || fb_pitch < PANEL_W * 4 ||
	    DISPLAY_STAGE_OFF + (uint64_t)fb_pitch * PANEL_H > A6_POOL_SIZE) {
		return -1;
	}
	uint64_t t0 = mach_absolute_time();
	if (kva) {
		nami_kpi_dcache_op((uint64_t)(uintptr_t)kva, (size_t)((uint64_t)pitch * h + offset), NAMI_DCACHE_CLEAN);
	}
	uint64_t t1 = mach_absolute_time();

	struct a6_blit frame = {
		.src_iova = SLOT_IOVA(s) + offset, .src_w = w, .src_h = h, .src_pitch = pitch,
		.sw = w, .sh = h, .dst_iova = A6_GVA_FB, .dst_pitch = fb_pitch, .filter = true,
	};
	/* Fit: full height unless the frame is relatively wider than the panel. */
	if ((uint64_t)w * PANEL_H <= (uint64_t)PANEL_W * h) {
		frame.dh = PANEL_H;
		frame.dw = (uint32_t)(((uint64_t)w * PANEL_H + h / 2) / h);
	} else {
		frame.dw = PANEL_W;
		frame.dh = (uint32_t)(((uint64_t)h * PANEL_W + w / 2) / w);
	}
	/* 0947: within 2 px of the panel: all of it (1125x2436 gave 1080x2339, and row 2339 was never written:
	 * it flickered between the two flip buffers' old contents) */
	frame.dh = PANEL_H - frame.dh <= 2 ? PANEL_H : frame.dh;
	frame.dw = PANEL_W - frame.dw <= 2 ? PANEL_W : frame.dw;
	frame.dx = (PANEL_W - frame.dw) / 2;
	frame.dy = (PANEL_H - frame.dh) / 2;
	uint32_t ext = corner_radius ? sweet_display_corner_extent(corner_radius) : 0;
	if (ext > DISPLAY_MASK_SIDE || 2 * ext >= frame.dw || 2 * ext >= frame.dh) {
		ext = 0;
	}
	nami_kpi_mtx_lock(sweet_gpu_lock);
	uint32_t *ib = sweet_present_ib;
	present_landed_locked(mach_absolute_time());	/* 0943 */
	uint64_t fb_gva = A6_GVA_FB;
	if (fb_flip_on()) {
		/* 0905: draw into the buffer that is not on screen, once the last flip has latched */
		flip_poll_locked();
		int bb = back_target_locked(false);     /* 1263 */
		if (bb < 0) {
			stat_busy++;
			nami_kpi_mtx_unlock(sweet_gpu_lock);
			return 1;
		}
		draw_buf = bb;
		fb_gva = BUF_GVA(bb);
		frame.dst_iova = fb_gva;
	}
	uint32_t n = 0;
	if (ext) {
		if (display_mask_radius != corner_radius) {
			display_mask_build(corner_radius, ext);
			display_mask_radius = corner_radius;
		}
		uint32_t top = frame.dy, bottom = frame.dy + frame.dh - ext;
		struct a6_blit b = frame;
		b.clip = true;
		b.cx0 = 0;
		b.cx1 = PANEL_W - 1;
		/* The rows between the corners straight to the panel ... */
		b.cy0 = top + ext;
		b.cy1 = bottom - 1;
		n += a6_blit_ib(&gpu, &b, ib + n);
		/* ... the corner rows to the stage ... */
		b.dst_iova = A6_GVA_POOL + DISPLAY_STAGE_OFF;
		b.cy0 = top;
		b.cy1 = top + ext - 1;
		n += a6_blit_ib(&gpu, &b, ib + n);
		b.cy0 = bottom;
		b.cy1 = bottom + ext - 1;
		n += a6_blit_ib(&gpu, &b, ib + n);
		/* ... darkened by the mattes ... */
		for (uint32_t corner = 0; corner < 4; corner++) {
			struct a6_blit matte = {
				.src_iova = A6_GVA_POOL + DISPLAY_MASK_OFF,
				.src_w = DISPLAY_MASK_DIM, .src_h = DISPLAY_MASK_DIM, .src_pitch = DISPLAY_MASK_PITCH,
				.sx = (corner & 1) * DISPLAY_MASK_SIDE, .sy = (corner >> 1) * DISPLAY_MASK_SIDE,
				.sw = ext, .sh = ext,
				.dst_iova = A6_GVA_POOL + DISPLAY_STAGE_OFF, .dst_pitch = fb_pitch,
				.dx = (corner & 1) ? frame.dx + frame.dw - ext : frame.dx,
				.dy = (corner & 2) ? bottom : top,
				.dw = ext, .dh = ext, .blend = true,
			};
			n += a6_blit_ib(&gpu, &matte, ib + n);
		}
		/* ... then copied to the panel. */
		for (uint32_t band = 0; band < 2; band++) {
			uint32_t y = band ? bottom : top;
			struct a6_blit copy = {
				.src_iova = A6_GVA_POOL + DISPLAY_STAGE_OFF,
				.src_w = PANEL_W, .src_h = PANEL_H, .src_pitch = fb_pitch,
				.sx = frame.dx, .sy = y, .sw = frame.dw, .sh = ext,
				.dst_iova = fb_gva, .dst_pitch = fb_pitch,
				.dx = frame.dx, .dy = y, .dw = frame.dw, .dh = ext,
			};
			n += a6_blit_ib(&gpu, &copy, ib + n);
		}
	} else {
		n = a6_blit_ib(&gpu, &frame, ib);
	}
	int rc = present_submit_unlock(ib, n, t0, t1, 0);
	if (rc == 1) {
		return 1;
	}
	placed->x = frame.dx;
	placed->y = frame.dy;
	placed->width = frame.dw;
	placed->height = frame.dh;
	return rc;
}

/*
 * 1263: the composite statistics since the last call (SweetFramebuffer's 5 s layers line): composites landed, their
 * mean GPU time and queue->fence time (us), composites put off for an unlatched flip / a busy IB slot.
 */
static void
sweet_gpu_layers_stats(uint32_t *landed, uint32_t *gpu_us, uint32_t *land_us, uint32_t *flipwait, uint32_t *slotbusy,
    uint32_t *buf3)
{
	*landed = *gpu_us = *land_us = *flipwait = *slotbusy = *buf3 = 0;
	if (!gpu_ready || !nami_kpi_mtx_trylock(sweet_gpu_lock)) {
		return;
	}
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(lay_land_abs, &ns);
	*landed = lay_landed;
	*gpu_us = lay_landed ? (uint32_t)(lay_gpu_ticks * 10 / 192 / lay_landed) : 0;
	*land_us = lay_landed ? (uint32_t)(ns / 1000 / lay_landed) : 0;
	*flipwait = lay_flipwait;
	*slotbusy = lay_slotbusy;
	*buf3 = lay_buf3;
	lay_gpu_ticks = lay_land_abs = 0;
	lay_landed = lay_flipwait = lay_slotbusy = lay_buf3 = 0;
	nami_kpi_mtx_unlock(sweet_gpu_lock);
}

/*
 * 1262: one swap of several layers (nami.display.present_layers), composited by the 2D engine into
 * the panel buffer that is not on screen, as Apple's display driver composites a swap's layers in hardware: layer 0
 * first (copied), each layer above blended over it (source-over), every layer scaled from its source rectangle to its
 * panel rectangle; then the corner mattes over the panel's corners. Needs 0905's flip (the back buffer is never
 * scanned out while it is drawn); layer 0 must cover the panel (there is no fill). Same IB slots, fences and statistics
 * as sweet_gpu_present. 0 queued, 1 busy (try again on the next tick), -1 not possible (the caller says why).
 */
static int
sweet_gpu_composite(const struct nami_gpu_composite *c)
{
	const struct nami_gpu_layer *ly = c->layers;
	uint32_t nl = c->nlayers, fb_pitch = c->panel_pitch, corner_radius = c->corner_radius;
	present_tag = c->swap_abs;      /* 0946 */
	if (!gpu_ready || nl == 0 || nl > 4 || (fb_pitch & 63) || fb_pitch < PANEL_W * 4 || !fb_flip_on()) {
		return -1;
	}
	for (uint32_t i = 0; i < nl; i++) {
		const struct nami_gpu_layer *l = &ly[i];
		if (l->surface < 0 || l->surface >= SLOTS || !slot[l->surface].npages || l->width == 0 || l->height == 0 || (l->pitch & 63) ||
		    l->sw == 0 || l->sh == 0 || l->sx + l->sw > l->width || l->sy + l->sh > l->height ||
		    l->dw == 0 || l->dh == 0 || l->dx + l->dw > PANEL_W || l->dy + l->dh > PANEL_H ||
		    (l->compressed && (l->data_pitch == 0 || (l->data_pitch & 63) ||
		    l->meta_pitch == 0 || (l->meta_pitch & 63)))) {
			return -1;
		}
	}
	if (ly[0].dx != 0 || ly[0].dy != 0 || ly[0].dw != PANEL_W || ly[0].dh != PANEL_H) {
		return -1;
	}
	uint64_t t0 = mach_absolute_time();
	for (uint32_t i = 0; i < nl; i++) {
		if (ly[i].kva) {
			nami_kpi_dcache_op((uint64_t)(uintptr_t)ly[i].kva, (size_t)((uint64_t)ly[i].pitch * ly[i].height + ly[i].offset), NAMI_DCACHE_CLEAN);
		}
	}
	uint64_t t1 = mach_absolute_time();
	uint32_t ext = corner_radius ? sweet_display_corner_extent(corner_radius) : 0;
	if (ext > DISPLAY_MASK_SIDE || 2 * ext >= PANEL_W) {
		ext = 0;
	}
	nami_kpi_mtx_lock(sweet_gpu_lock);
	uint32_t *ib = sweet_present_ib;
	present_landed_locked(mach_absolute_time());
	flip_poll_locked();
	int bb = back_target_locked((c->flags & NAMI_GPU_COMPOSITE_TRIPLE) != 0);      /* 1263: the third buffer */
	if (bb < 0) {
		stat_busy++;
		lay_flipwait++;         /* 1263 */
		nami_kpi_mtx_unlock(sweet_gpu_lock);
		return 1;
	}
	draw_buf = bb;
	uint64_t fb_gva = BUF_GVA(bb);
	/* 1325: single A2D init + single end flush across all layers and corner mattes */
	uint32_t n = a6_blit_begin(&gpu, ib);
	for (uint32_t i = 0; i < nl; i++) {
		const struct nami_gpu_layer *l = &ly[i];
		struct a6_blit b = {
			.src_iova = SLOT_IOVA(l->surface) + (l->compressed ? 0 : l->offset), .src_w = l->width, .src_h = l->height, .src_pitch = l->pitch,
			.sx = l->sx, .sy = l->sy, .sw = l->sw, .sh = l->sh,
			.dst_iova = fb_gva, .dst_pitch = fb_pitch,
			.dx = l->dx, .dy = l->dy, .dw = l->dw, .dh = l->dh,
			.ubwc = l->compressed != 0,
			.ubwc_meta = l->meta_offset, .ubwc_meta_pitch = l->meta_pitch,
			.ubwc_data = l->data_offset, .ubwc_data_pitch = l->data_pitch,
			.filter = (l->sw != l->dw || l->sh != l->dh), .blend = l->blend != 0,
			.premul = (c->flags & NAMI_GPU_COMPOSITE_PREMUL) != 0,     /* 1263 */
		};
		n += a6_blit_one(&gpu, &b, ib + n, i > 0);
	}
	if (ext) {
		if (display_mask_radius != corner_radius) {
			display_mask_build(corner_radius, ext);
			display_mask_radius = corner_radius;
		}
		for (uint32_t corner = 0; corner < 4; corner++) {
			struct a6_blit matte = {
				.src_iova = A6_GVA_POOL + DISPLAY_MASK_OFF,
				.src_w = DISPLAY_MASK_DIM, .src_h = DISPLAY_MASK_DIM, .src_pitch = DISPLAY_MASK_PITCH,
				.sx = (corner & 1) * DISPLAY_MASK_SIDE, .sy = (corner >> 1) * DISPLAY_MASK_SIDE,
				.sw = ext, .sh = ext,
				.dst_iova = fb_gva, .dst_pitch = fb_pitch,
				.dx = (corner & 1) ? PANEL_W - ext : 0, .dy = (corner & 2) ? PANEL_H - ext : 0,
				.dw = ext, .dh = ext, .blend = true,
			};
			n += a6_blit_one(&gpu, &matte, ib + n, corner == 0);
		}
	}
	n += a6_blit_end(&gpu, ib + n);
	return present_submit_unlock(ib, n, t0, t1, 1);
}


/*
 * ---- v2 buffer memory: RAM that XNU does not manage ----
 *
 * SWEET has no PPL, so no __ARM_PTE_PHYSMAP__: the physmap maps all managed RAM with cacheable blocks,
 * which pmap_set_cache_attributes cannot change per page. A write-combined view of a managed page is
 * then a mismatched alias: writes got lost and reads came back stale. v2 buffers come from HLOS RAM
 * below 4 GB that XNU does not manage, discovered at boot from FDT /memory minus /reserved-memory,
 * XNU managed RAM (boot_args.physBase..+memSize), kregistry+ZAP, framebuffer, and board low-RAM
 * carve-outs (wlan_pool, rmtfs_mem). Units of 16 KB (a CPU page).
 */
#define GPOOL_UNIT       0x4000ULL
#define GPOOL_ALIGN_2M   0x200000ULL
#define GPOOL_FREE_MAX   4096
#define GPOOL_MAX_RANGES 8
#define GPOOL_CAND_MAX   24
#define GPOOL_MAX_BYTES  (1024ULL << 20) /* matches sweet_gpool.c GB_MAXU (65536 x 16 KB) */

struct gpool_span {
	uint64_t pa;
	uint64_t size;
};

static struct gpool_span gpool_ranges[GPOOL_MAX_RANGES];
static uint32_t gpool_nranges;
static const char *gpool_source = "uninit";

/*
 * redfin 1142 (ws-ram-a): with boot-arg xram >= 20 (arm_vm_init.c) the VM takes the pool's RAM below
 * sweet_xram_gpool_floor; the pool keeps the rest. 0 (default) = the discovered ranges, unchanged.
 */
uint64_t sweet_xram_gpool_floor = 0;    /* KRN-05: arm_vm_init xram reclaim not ported on iOS 27 */

static void
gpool_span_subtract(struct gpool_span *spans, uint32_t *nspans, uint64_t ex_start, uint64_t ex_end)
{
	if (ex_end <= ex_start) {
		return;
	}
	uint32_t i = 0;
	while (i < *nspans) {
		uint64_t s = spans[i].pa;
		uint64_t e = s + spans[i].size;
		if (ex_end <= s || ex_start >= e) {
			i++;
			continue;
		}
		if (ex_start <= s && ex_end >= e) {
			memmove(&spans[i], &spans[i + 1], (*nspans - i - 1) * sizeof(spans[0]));
			(*nspans)--;
		} else if (ex_start <= s) {
			spans[i].pa = ex_end;
			spans[i].size = e - ex_end;
			i++;
		} else if (ex_end >= e) {
			spans[i].size = ex_start - s;
			i++;
		} else {
			/* Split into [s, ex_start) and [ex_end, e) */
			spans[i].size = ex_start - s;
			if (*nspans < GPOOL_CAND_MAX) {
				memmove(&spans[i + 2], &spans[i + 1], (*nspans - i - 1) * sizeof(spans[0]));
				spans[i + 1].pa = ex_end;
				spans[i + 1].size = e - ex_end;
				(*nspans)++;
				i += 2;
			} else {
				i++;
			}
		}
	}
}

static void
gpool_span_subtract_2m(struct gpool_span *spans, uint32_t *nspans, uint64_t pa, uint64_t size)
{
	if (size == 0) {
		return;
	}
	uint64_t s = pa & ~(GPOOL_ALIGN_2M - 1);
	uint64_t e = (pa + size + GPOOL_ALIGN_2M - 1) & ~(GPOOL_ALIGN_2M - 1);
	if (e > s) {
		gpool_span_subtract(spans, nspans, s, e);
	}
}

/*
 * Derive unmanaged HLOS GPU pool ranges below 4 GB from ABL's live FDT /memory minus
 * /reserved-memory, XNU managed RAM, kregistry+ZAP, framebuffer, and board low-RAM carve-outs.
 * Any /memory bank overlapping the SoC subsystem/TZ/PIL region (smem, cmd-db, ADSP, MPSS,
 * splash FB, klog_ll, or low reserved-memory below 0xc0000000) is skipped so TrustZone/XPU
 * gaps between PIL carve-outs are never exposed to the GPU pool.
 */
static void
gpool_discover_ranges_locked(void)
{
	gpool_nranges = 0;
	if (!nami_fdt_available()) {
		gpool_source = "no-fdt";
		printf("SWEET GPU: pool: live FDT unavailable, no GPU pool ranges\n");
		return;
	}

	/* Step 1: find the upper bound of the low subsystem/TZ/PIL DDR bank from /reserved-memory & board PAs. */
	uint64_t low_subsys_ceil = 0;
	const uint64_t low_cap = 0xc0000000ULL;
	nami_fdt_node_t rsv = nami_fdt_find_path("/reserved-memory");
	if (rsv >= 0) {
		for (nami_fdt_node_t ch = nami_fdt_first_child(rsv); ch >= 0; ch = nami_fdt_next_sibling(ch)) {
			for (uint32_t idx = 0; idx < 8; idx++) {
				uint64_t rpa = 0, rsz = 0;
				if (!(nami_fdt_get_reg(ch, idx, &rpa, &rsz) || nami_fdt_get_reg_raw(ch, idx, &rpa, &rsz))) {
					break;
				}
				if (rsz == 0) {
					continue;
				}
				if (rpa < low_cap) {
					uint64_t rend = rpa + rsz;
					if (rend > low_subsys_ceil && rend <= low_cap) {
						low_subsys_ceil = rend;
					}
				}
			}
		}
	}
	/* Round low_subsys_ceil up to 64 MB so Bank 0 (0x80000000..0xbbb00000) and its trailing XPU/ramoops gap stay excluded. */
	if (low_subsys_ceil != 0) {
		low_subsys_ceil = (low_subsys_ceil + 0x3ffffffULL) & ~0x3ffffffULL;
	}

	/* Collect known subsystem PAs to identify subsystem/PIL banks even on devices with unusual splits. */
	uint64_t subsys_pas[7] = { 0 };
	uint32_t nsubsys = 0;
	static const nami_pa_id_t subsys_ids[] = {
		NAMI_PA_SMEM, NAMI_PA_CMD_DB, NAMI_PA_ADSP_MEM, NAMI_PA_MPSS_MEM,
		NAMI_PA_SPLASH_FB, NAMI_PA_KLOG_LL, NAMI_PA_GPU_ZAP,
	};
	for (unsigned i = 0; i < sizeof(subsys_ids) / sizeof(subsys_ids[0]); i++) {
		uint64_t pa = 0;
		if (nami_soc_pa(subsys_ids[i], &pa) && pa != 0) {
			subsys_pas[nsubsys++] = pa;
		}
	}

	/* Step 2: gather /memory banks below 4 GB (MDP/scanout/DMA32 pool users require < 4 GB). */
	struct gpool_span cand[GPOOL_CAND_MAX];
	uint32_t ncand = 0;
	const uint64_t dma32_limit = 0x100000000ULL;
	nami_fdt_node_t root = nami_fdt_root();
	for (nami_fdt_node_t ch = nami_fdt_first_child(root); ch >= 0; ch = nami_fdt_next_sibling(ch)) {
		if (!nami_fdt_node_enabled(ch)) {
			continue;
		}
		const char *dtype = nami_fdt_get_string(ch, "device_type");
		bool is_mem = (dtype != NULL && strcmp(dtype, "memory") == 0) ||
		    nami_fdt_node_name_has_prefix(ch, "memory");
		if (!is_mem) {
			continue;
		}
		for (uint32_t idx = 0; idx < 16 && ncand < GPOOL_CAND_MAX; idx++) {
			uint64_t pa = 0, sz = 0;
			if (!nami_fdt_get_reg(ch, idx, &pa, &sz)) {
				break;
			}
			if (sz == 0 || pa >= dma32_limit) {
				continue;
			}
			uint64_t start = pa;
			uint64_t end = pa + sz;
			/* Skip whole bank if it lies entirely inside the low subsystem/TZ/PIL region. */
			if (end <= low_subsys_ceil) {
				continue;
			}
			bool has_subsys = false;
			for (uint32_t s = 0; s < nsubsys; s++) {
				if (subsys_pas[s] >= start && subsys_pas[s] < end) {
					has_subsys = true;
					break;
				}
			}
			if (has_subsys && end <= low_cap) {
				continue;
			}
			if (low_subsys_ceil > start) {
				start = low_subsys_ceil;
			}
			/* Keep a 64 MB cushion at the start of the HLOS bank (boot ramdisk/payload area). */
			if (start == pa && end - start > 0x4000000ULL) {
				start += 0x4000000ULL;
			}
			if (end > dma32_limit) {
				end = dma32_limit;
			}
			start = (start + GPOOL_ALIGN_2M - 1) & ~(GPOOL_ALIGN_2M - 1);
			end &= ~(GPOOL_ALIGN_2M - 1);
			if (end > start) {
				cand[ncand].pa = start;
				cand[ncand].size = end - start;
				ncand++;
			}
		}
	}

	/* Sort candidate spans by PA ascending. */
	for (uint32_t i = 1; i < ncand; i++) {
		struct gpool_span tmp = cand[i];
		uint32_t j = i;
		while (j > 0 && cand[j - 1].pa > tmp.pa) {
			cand[j] = cand[j - 1];
			j--;
		}
		cand[j] = tmp;
	}

	/* Step 3: subtract XNU managed RAM. */
	uint64_t dram_base = 0, dram_size = 0;
	if (nami_board_dram(&dram_base, &dram_size)) {
		gpool_span_subtract_2m(cand, &ncand, dram_base, dram_size);
	}

	/* Step 4: subtract every FDT /reserved-memory node with fixed reg. */
	if (rsv >= 0) {
		for (nami_fdt_node_t ch = nami_fdt_first_child(rsv); ch >= 0; ch = nami_fdt_next_sibling(ch)) {
			for (uint32_t idx = 0; idx < 8; idx++) {
				uint64_t rpa = 0, rsz = 0;
				if (!(nami_fdt_get_reg(ch, idx, &rpa, &rsz) || nami_fdt_get_reg_raw(ch, idx, &rpa, &rsz))) {
					break;
				}
				if (rsz != 0) {
					gpool_span_subtract_2m(cand, &ncand, rpa, rsz);
				}
			}
		}
	}

	/* Step 5: subtract kregistry + 4 MB window (protects kregistry_mem and 1 MB-aligned TZ ZAP at kregistry+0x100000). */
	uint64_t pa_tmp = 0;
	if (nami_soc_pa(NAMI_PA_KREGISTRY, &pa_tmp) && pa_tmp != 0) {
		gpool_span_subtract_2m(cand, &ncand, pa_tmp, 0x400000ULL);
	}

	/* Step 6: subtract framebuffer (boot_args.Video / splash_fb). */
	uint64_t fb_pa = 0;
	if (nami_board_boot_video(&fb_pa, NULL, NULL, NULL) && fb_pa != 0) {
		gpool_span_subtract_2m(cand, &ncand, fb_pa, A6_FB_SIZE ? A6_FB_SIZE : 0x1400000ULL);
	} else if (nami_soc_pa(NAMI_PA_SPLASH_FB, &fb_pa) && fb_pa != 0) {
		gpool_span_subtract_2m(cand, &ncand, fb_pa, A6_FB_SIZE ? A6_FB_SIZE : 0x1400000ULL);
	}

	/* Step 7: subtract NamiOS board low-RAM carve-outs (WLAN DMA pool 16 MB, RMTFS 2.5 MB, ABL FDT). */
	if (nami_soc_pa(NAMI_PA_WLAN_POOL, &pa_tmp) && pa_tmp != 0) {
		gpool_span_subtract_2m(cand, &ncand, pa_tmp, 0x01000000ULL);
	}
	if (nami_soc_pa(NAMI_PA_RMTFS_MEM, &pa_tmp) && pa_tmp != 0) {
		gpool_span_subtract_2m(cand, &ncand, pa_tmp, 0x00280000ULL);
	}
	if (nami_fdt_orig_pa() != 0 && nami_fdt_size() != 0) {
		gpool_span_subtract_2m(cand, &ncand, nami_fdt_orig_pa(), nami_fdt_size());
	}

	/* Step 8: subtract optional debug boot-arg PAs (sweetzappa, explicit sweetgputrail PA). */
	uint64_t ba_pa = 0;
	if (PE_parse_boot_argn("sweetzappa", &ba_pa, sizeof(ba_pa)) && ba_pa >= 0x100000ULL) {
		gpool_span_subtract_2m(cand, &ncand, ba_pa, GPOOL_ALIGN_2M);
	}
	ba_pa = 0;
	if (PE_parse_boot_argn("sweetgputrail", &ba_pa, sizeof(ba_pa)) && ba_pa >= 0x100000ULL) {
		gpool_span_subtract_2m(cand, &ncand, ba_pa, GPU_TRAIL_SIZE);
	}

	/* Step 9: copy surviving >= 2 MB spans into gpool_ranges[] (capped at GPOOL_MAX_BYTES). */
	uint64_t total = 0;
	for (uint32_t i = 0; i < ncand && gpool_nranges < GPOOL_MAX_RANGES; i++) {
		uint64_t s = (cand[i].pa + GPOOL_ALIGN_2M - 1) & ~(GPOOL_ALIGN_2M - 1);
		uint64_t e = (cand[i].pa + cand[i].size) & ~(GPOOL_ALIGN_2M - 1);
		if (e <= s) {
			continue;
		}
		uint64_t sz = e - s;
		if (total + sz > GPOOL_MAX_BYTES) {
			sz = (GPOOL_MAX_BYTES - total) & ~(GPOOL_ALIGN_2M - 1);
		}
		if (sz == 0) {
			break;
		}
		gpool_ranges[gpool_nranges].pa = s;
		gpool_ranges[gpool_nranges].size = sz;
		gpool_nranges++;
		total += sz;
	}
	gpool_source = gpool_nranges ? "fdt" : "empty";

	char line[256];
	int o = snprintf(line, sizeof(line), "SWEET GPU: pool ranges (%s): %u ranges, %llu MB total:",
	    gpool_source, gpool_nranges, total >> 20);
	for (uint32_t i = 0; i < gpool_nranges && o > 0 && (size_t)o < sizeof(line) - 32; i++) {
		o += snprintf(line + o, sizeof(line) - (size_t)o, " 0x%llx+%lluM",
		    (unsigned long long)gpool_ranges[i].pa, (unsigned long long)(gpool_ranges[i].size >> 20));
	}
	printf("%s\n", line);
}

static void
gpool_range(unsigned i, uint64_t *pa, uint64_t *size)
{
	uint64_t p = gpool_ranges[i].pa, e = gpool_ranges[i].pa + gpool_ranges[i].size, f = sweet_xram_gpool_floor;
	if (f > p) {
		p = f < e ? f : e;
	}
	*pa = p;
	*size = e - p;
}
static struct { uint64_t pa, size; } gpool_free[GPOOL_FREE_MAX];       /* sorted by address, merged */
static uint32_t gpool_nfree;
static uint64_t gpool_used, gpool_peak;
static nami_kpi_mtx_t sweet_gpool_lock;
static void gpool_init_locked(void);

/* GPU pool bytes not in use (sweet_gpu_pool_alloc), for the per-client cap in SweetAccelerator */
uint64_t sweet_gpu_pool_avail(void);
uint64_t
sweet_gpu_pool_avail(void)
{
	if (!__atomic_load_n(&gpool_ready, __ATOMIC_ACQUIRE)) {
		nami_kpi_mtx_lock(sweet_gpool_lock);
		gpool_init_locked();
		nami_kpi_mtx_unlock(sweet_gpool_lock);
	}
	uint64_t total = 0;
	for (unsigned i = 0; i < gpool_nranges; i++) {
		uint64_t rpa, rsize;
		gpool_range(i, &rpa, &rsize);
		total += rsize;
	}
	return total > gpool_used ? total - gpool_used : 0;
}

/*
 * redfin 1097: kern.sweet_gpu_pool_fit (boot-arg sweetgpufit, default 1). 0 = first fit (0115, the lowest block that
 * is big enough); 1 = best fit (the smallest block that is big enough, lowest address on a tie), which keeps the big
 * blocks whole for big buffers (WebKit.GPU's 13.5 MB RGBA16F companions, scanout slots). The free list was already
 * kept sorted and coalesced on free. New allocations only.
 */
static uint32_t gpool_fit = 0xffffffffu;
static uint64_t gpool_fails, gpool_allocs, gpool_sg_allocs;
static uint32_t gpool_fail_logged;
static uint32_t
gpool_fit_mode(void)
{
	if (gpool_fit == 0xffffffffu) {
		uint32_t v = 1;
		PE_parse_boot_argn("sweetgpufit", &v, sizeof(v));
		gpool_fit = v ? 1 : 0;
	}
	return gpool_fit;
}

/*
 * redfin 1315: kern.sweet_gpu_pool_v2 (boot-arg sweetgpupool2, default 1): the pool with size-class placement and
 * background zeroing (bsd/dev/sweet_gpool.c); 0 = the sorted free list below with the caller's bzero, as before.
 * Switched live: the free blocks move from one to the other under the pool lock.
 */
extern int sweet_gbud_on;
/* ui90 via nami_runtime.h */
void sweet_gbud_init(const uint64_t *pa, const uint64_t *size, uint32_t n);
void sweet_gbud_reset(void);
void sweet_gbud_free_import(uint64_t pa, uint64_t size);
void sweet_gbud_export(void (*cb)(uint64_t pa, uint64_t size));
int sweet_gbud_alloc(uint64_t bytes, uint64_t *pa, int owner, int *zeroed);
int sweet_gbud_alloc_sg(uint64_t bytes, uint64_t *pas, uint64_t *lens, uint32_t max_segs, uint32_t *nseg_out, int owner, int *zeroed);
void sweet_gbud_free(uint64_t pa, uint64_t bytes);
void sweet_gbud_stats(uint64_t *free_total, uint64_t *largest, uint32_t *nruns, uint64_t *zero_free);
int sweet_gbud_info(char *buf, size_t len);
static bool
gpool_v2(void)
{
	if (sweet_gbud_on < 0) {
		int v = nami_rt_flag_get(NAMI_RT_FLAG_UI90_BIT, 2);      /* 1318: boot-arg sweetui90 bit 1 */
		PE_parse_boot_argn("sweetgpupool2", &v, sizeof(v));
		sweet_gbud_on = v ? 1 : 0;
	}
	return sweet_gbud_on == 1;
}

/* Lock held: the list's free blocks into v2 (which then owns them), the list emptied. */
static void
gpool_to_v2_locked(void)
{
	uint64_t pa[GPOOL_MAX_RANGES], sz[GPOOL_MAX_RANGES];
	for (unsigned i = 0; i < gpool_nranges; i++) {
		gpool_range(i, &pa[i], &sz[i]);
	}
	sweet_gbud_init(pa, sz, gpool_nranges);
	sweet_gbud_reset();
	for (uint32_t i = 0; i < gpool_nfree; i++) {
		sweet_gbud_free_import(gpool_free[i].pa, gpool_free[i].size);
	}
	gpool_nfree = 0;
}

static void
gpool_list_add(uint64_t pa, uint64_t size)
{
	if (gpool_nfree < GPOOL_FREE_MAX) {
		gpool_free[gpool_nfree].pa = pa;
		gpool_free[gpool_nfree].size = size;
		gpool_nfree++;
	} else {
		a6_log("pool: free list full at the switch, %llu bytes at %llx leak\n", size, pa);
	}
}

/* Lock held: free bytes, the largest free block, blocks in the free list. */
static void
gpool_stats_locked(uint64_t *free_total, uint64_t *largest, uint32_t *nblocks)
{
	if (gpool_v2()) {
		sweet_gbud_stats(free_total, largest, nblocks, NULL);
		return;
	}
	uint64_t f = 0, l = 0;
	for (uint32_t i = 0; i < gpool_nfree; i++) {
		f += gpool_free[i].size;
		if (gpool_free[i].size > l) {
			l = gpool_free[i].size;
		}
	}
	*free_total = f;
	*largest = l;
	*nblocks = gpool_nfree;
}

static void gpool_init_locked(void);

/*
 * redfin 1097: the pool in the klog: "SWEET GPU: pool (why): total, free, largest free block, blocks, in use, peak,
 * allocations, refusals", the 8 largest free blocks, then one line per v2 client (SweetAccelerator: held, peak,
 * reuse cache, refusals). By `sctl kern.sweet_gpu_pool_dump=1` and at the first 8 refusals (then every 64th).
 */
void sweet_gpu_pool_dump(const char *why);
void
sweet_gpu_pool_dump(const char *why)
{
	uint64_t free_total, largest, top[8] = { 0 }, top_pa[8] = { 0 };
	uint32_t nb;
	uint64_t total = 0;
	nami_kpi_mtx_lock(sweet_gpool_lock);
	gpool_init_locked();
	for (unsigned i = 0; i < gpool_nranges; i++) {
		uint64_t rpa, rsize;
		gpool_range(i, &rpa, &rsize);
		total += rsize;
	}
	gpool_stats_locked(&free_total, &largest, &nb);
	for (uint32_t i = 0; i < gpool_nfree; i++) {
		uint64_t sz = gpool_free[i].size, at = gpool_free[i].pa;
		for (unsigned j = 0; j < 8; j++) {
			if (sz > top[j]) {
				uint64_t t = top[j], tp = top_pa[j];
				top[j] = sz;
				top_pa[j] = at;
				sz = t;
				at = tp;
			}
		}
	}
	uint64_t used = gpool_used, peak = gpool_peak, allocs = gpool_allocs, fails = gpool_fails;
	uint32_t fit = gpool_fit_mode();
	nami_kpi_mtx_unlock(sweet_gpool_lock);
	printf("SWEET GPU: pool (%s): total %llu MB, free %llu MB, largest free %llu KB, %u free blocks, in use %llu MB "
	    "(peak %llu), allocs %llu, refused %llu, %s fit\n", why, total >> 20, free_total >> 20, largest >> 10, nb, used >> 20,
	    peak >> 20, allocs, fails, fit ? "best" : "first");
	printf("SWEET GPU: pool largest free blocks (KB@PA): %llu@%llx %llu@%llx %llu@%llx %llu@%llx %llu@%llx %llu@%llx %llu@%llx %llu@%llx\n",
	    top[0] >> 10, top_pa[0], top[1] >> 10, top_pa[1], top[2] >> 10, top_pa[2], top[3] >> 10, top_pa[3],
	    top[4] >> 10, top_pa[4], top[5] >> 10, top_pa[5], top[6] >> 10, top_pa[6], top[7] >> 10, top_pa[7]);
	if (gpool_v2()) {
		char b[384];
		sweet_gbud_info(b, sizeof(b));
		printf("SWEET GPU: pool %s\n", b);     /* 1315 */
	}
	nami_gpu_accel_clients_log();
}

/* Lock held: discover ranges from FDT and populate the free list, once. */
static void
gpool_init_locked(void)
{
	if (!gpool_ready) {
		gpool_discover_ranges_locked();
		for (unsigned i = 0; i < gpool_nranges; i++) {
			uint64_t rpa, rsize;
			gpool_range(i, &rpa, &rsize);
			if (rsize == 0) {
				continue;
			}
			gpool_free[gpool_nfree].pa = rpa;
			gpool_free[gpool_nfree].size = rsize;
			gpool_nfree++;
		}
		__atomic_store_n(&gpool_ready, true, __ATOMIC_RELEASE);
		if (gpool_v2()) {
			gpool_to_v2_locked();        /* 1315 */
		}
	}
}

/*
 * First or best fit (kern.sweet_gpu_pool_fit), or 1315's v2: the physical address of `bytes` (rounded to 16 KB).
 * 0 = ok. owner: a process (1315: its pid) or -2 (the kernel's own: no zeroing). *zeroed (may be NULL): 1 = the memory
 * is zero or holds only owner's own old bytes (v2 zeroed what it had to); 0 = zeroing is the caller's.
 */
static void
gpool_list_free_locked(uint64_t pa, uint64_t size)
{
	uint32_t i = 0;
	while (i < gpool_nfree && gpool_free[i].pa < pa) {
		i++;
	}
	if (i > 0 && gpool_free[i - 1].pa + gpool_free[i - 1].size == pa) {
		gpool_free[i - 1].size += size;
		if (i < gpool_nfree && pa + size == gpool_free[i].pa) {
			gpool_free[i - 1].size += gpool_free[i].size;
			memmove(&gpool_free[i], &gpool_free[i + 1], (gpool_nfree - i - 1) * sizeof(gpool_free[0]));
			gpool_nfree--;
		}
	} else if (i < gpool_nfree && pa + size == gpool_free[i].pa) {
		gpool_free[i].pa = pa;
		gpool_free[i].size += size;
	} else if (gpool_nfree < GPOOL_FREE_MAX) {
		memmove(&gpool_free[i + 1], &gpool_free[i], (gpool_nfree - i) * sizeof(gpool_free[0]));
		gpool_free[i].pa = pa;
		gpool_free[i].size = size;
		gpool_nfree++;
	} else {
		a6_log("pool: free list full (%llu KB at 0x%llx leaked)\n", size >> 10, pa);
	}
}

int sweet_gpu_pool_alloc_owned(uint64_t bytes, uint64_t *pa, int owner, int *zeroed);
int sweet_gpu_pool_alloc_owned_quiet(uint64_t bytes, uint64_t *pa, int owner, int *zeroed, bool quiet);
int sweet_gpu_pool_alloc_sg(uint64_t bytes, uint64_t *pas, uint64_t *lens, uint32_t max_segs, uint32_t *nseg_out, int owner, int *zeroed);
void sweet_gpu_pool_free_sg(const uint64_t *pas, const uint64_t *lens, uint32_t nseg);
int
sweet_gpu_pool_alloc(uint64_t bytes, uint64_t *pa)
{
	return sweet_gpu_pool_alloc_owned(bytes, pa, -2, NULL);
}

int
sweet_gpu_pool_alloc_owned(uint64_t bytes, uint64_t *pa, int owner, int *zeroed)
{
	return sweet_gpu_pool_alloc_owned_quiet(bytes, pa, owner, zeroed, false);
}

int
sweet_gpu_pool_alloc_owned_quiet(uint64_t bytes, uint64_t *pa, int owner, int *zeroed, bool quiet)
{
	uint64_t size = (bytes + GPOOL_UNIT - 1) & ~(GPOOL_UNIT - 1);
	int rc = -1;
	bool dump = false;
	uint64_t free_total = 0, largest = 0;
	uint32_t nb = 0;
	if (zeroed) {
		*zeroed = 0;
	}
	nami_kpi_mtx_lock(sweet_gpool_lock);
	gpool_init_locked();
	uint32_t pick = gpool_nfree;
	if (gpool_v2()) {
		/* GPU-36: sweet_gbud_alloc has its own gb_lock and zeroes unlocked; drop sweet_gpool_lock across it */
		nami_kpi_mtx_unlock(sweet_gpool_lock);
		int gb_rc = sweet_gbud_alloc(size, pa, owner, zeroed);
		nami_kpi_mtx_lock(sweet_gpool_lock);
		pick = gb_rc == 0 ? GPOOL_FREE_MAX : gpool_nfree;   /* 1315 */
	}
	bool best = gpool_fit_mode() != 0;
	for (uint32_t i = 0; i < gpool_nfree && !gpool_v2(); i++) {
		if (gpool_free[i].size >= size) {
			if (!best) {
				pick = i;
				break;
			}
			if (pick == gpool_nfree || gpool_free[i].size < gpool_free[pick].size) {
				pick = i;
				if (gpool_free[i].size == size) {
					break;
				}
			}
		}
	}
	if (pick < gpool_nfree || pick == GPOOL_FREE_MAX) {
		uint32_t i = pick;
		if (pick != GPOOL_FREE_MAX) {
			*pa = gpool_free[i].pa;
			gpool_free[i].pa += size;
			gpool_free[i].size -= size;
			if (gpool_free[i].size == 0) {
				memmove(&gpool_free[i], &gpool_free[i + 1], (gpool_nfree - i - 1) * sizeof(gpool_free[0]));
				gpool_nfree--;
			}
		}
		gpool_used += size;
		gpool_allocs++;
		if (gpool_used > gpool_peak) {
			gpool_peak = gpool_used;
		}
		if (sweet_gpu_pool_log && (gpool_used >> 25) != ((gpool_used - size) >> 25)) {
			a6_log("pool: %llu MB in use (peak %llu)\n", gpool_used >> 20, gpool_peak >> 20);
		}
		rc = 0;
	} else if (!quiet) {
		gpool_fails++;
		gpool_stats_locked(&free_total, &largest, &nb);
		if (gpool_fail_logged < 8 || (gpool_fails & 63) == 0) {
			gpool_fail_logged++;
			dump = true;
		}
	}
	nami_kpi_mtx_unlock(sweet_gpool_lock);
	if (rc && !quiet) {
		/* 1097: free total and largest block tell a full pool from a fragmented one */
		a6_log("pool: no %llu bytes free (%llu MB in use, %llu MB free, largest free block %llu KB in %u blocks)\n", size,
		    gpool_used >> 20, free_total >> 20, largest >> 10, nb);
		if (dump) {
			sweet_gpu_pool_dump("refused");
		}
	}
	return rc;
}

/*
 * GPU-16: non-contiguous scatter-gather pool allocation for v2 buffers when no single
 * contiguous block fits `bytes`. Preserves contiguous fast-path alignment and eliminates
 * fragmentation-induced OOM refusals (e.g. 33 MB 4K YCbCr / 16.7 MB BGR10_XR copies).
 */
int
sweet_gpu_pool_alloc_sg(uint64_t bytes, uint64_t *pas, uint64_t *lens, uint32_t max_segs, uint32_t *nseg_out, int owner, int *zeroed)
{
	uint64_t size = (bytes + GPOOL_UNIT - 1) & ~(GPOOL_UNIT - 1);
	int rc = -1;
	bool dump = false;
	uint64_t free_total = 0, largest = 0;
	uint32_t nb = 0, nseg = 0;
	if (zeroed) {
		*zeroed = 0;
	}
	if (nseg_out) {
		*nseg_out = 0;
	}
	if (size == 0 || max_segs == 0) {
		return -1;
	}
	nami_kpi_mtx_lock(sweet_gpool_lock);
	gpool_init_locked();
	if (gpool_v2()) {
		rc = sweet_gbud_alloc_sg(size, pas, lens, max_segs, &nseg, owner, zeroed);
	} else {
		gpool_stats_locked(&free_total, &largest, &nb);
		if (free_total >= size) {
			uint64_t rem = size;
			while (rem > 0 && nseg < max_segs && gpool_nfree > 0) {
				uint32_t pick = gpool_nfree;
				for (uint32_t i = 0; i < gpool_nfree; i++) {
					if (gpool_free[i].size >= rem && (pick == gpool_nfree || gpool_free[i].size < gpool_free[pick].size)) {
						pick = i;
						if (gpool_free[i].size == rem) {
							break;
						}
					}
				}
				if (pick == gpool_nfree) {
					for (uint32_t i = 0; i < gpool_nfree; i++) {
						if (pick == gpool_nfree || gpool_free[i].size > gpool_free[pick].size) {
							pick = i;
						}
					}
				}
				if (pick == gpool_nfree) {
					break;
				}
				uint64_t take = gpool_free[pick].size < rem ? gpool_free[pick].size : rem;
				pas[nseg] = gpool_free[pick].pa;
				lens[nseg] = take;
				gpool_free[pick].pa += take;
				gpool_free[pick].size -= take;
				if (gpool_free[pick].size == 0) {
					memmove(&gpool_free[pick], &gpool_free[pick + 1], (gpool_nfree - pick - 1) * sizeof(gpool_free[0]));
					gpool_nfree--;
				}
				nseg++;
				rem -= take;
			}
			if (rem == 0) {
				rc = 0;
			} else {
				for (uint32_t k = 0; k < nseg; k++) {
					gpool_list_free_locked(pas[k], lens[k]);
				}
				nseg = 0;
			}
		}
	}
	if (rc == 0) {
		gpool_used += size;
		gpool_allocs++;
		gpool_sg_allocs++;
		if (gpool_used > gpool_peak) {
			gpool_peak = gpool_used;
		}
		if (sweet_gpu_pool_log && (gpool_used >> 25) != ((gpool_used - size) >> 25)) {
			a6_log("pool: %llu MB in use (peak %llu)\n", gpool_used >> 20, gpool_peak >> 20);
		}
		if (nseg_out) {
			*nseg_out = nseg;
		}
	} else {
		gpool_fails++;
		gpool_stats_locked(&free_total, &largest, &nb);
		if (gpool_fail_logged < 8 || (gpool_fails & 63) == 0) {
			gpool_fail_logged++;
			dump = true;
		}
	}
	nami_kpi_mtx_unlock(sweet_gpool_lock);
	if (rc) {
		a6_log("pool: no %llu bytes free (SG failed; %llu MB in use, %llu MB free, largest free block %llu KB in %u blocks)\n", size,
		    gpool_used >> 20, free_total >> 20, largest >> 10, nb);
		if (dump) {
			sweet_gpu_pool_dump("refused");
		}
	}
	return rc;
}

void
sweet_gpu_pool_free_sg(const uint64_t *pas, const uint64_t *lens, uint32_t nseg)
{
	uint64_t total = 0;
	for (uint32_t k = 0; k < nseg; k++) {
		total += (lens[k] + GPOOL_UNIT - 1) & ~(GPOOL_UNIT - 1);
	}
	if (total == 0) {
		return;
	}
	nami_kpi_mtx_lock(sweet_gpool_lock);
	gpool_used -= total;
	if (sweet_gpu_pool_log && (gpool_used >> 25) != ((gpool_used + total) >> 25)) {
		a6_log("pool: %llu MB in use (peak %llu)\n", gpool_used >> 20, gpool_peak >> 20);
	}
	for (uint32_t k = 0; k < nseg; k++) {
		uint64_t sz = (lens[k] + GPOOL_UNIT - 1) & ~(GPOOL_UNIT - 1);
		if (gpool_v2()) {
			sweet_gbud_free(pas[k], sz);
		} else {
			gpool_list_free_locked(pas[k], sz);
		}
	}
	nami_kpi_mtx_unlock(sweet_gpool_lock);
}

/* 1097: the largest block the pool could give now (for the v2 refusal lines) */
uint64_t sweet_gpu_pool_largest(void);
uint64_t
sweet_gpu_pool_largest(void)
{
	uint64_t free_total, largest;
	uint32_t nb;
	nami_kpi_mtx_lock(sweet_gpool_lock);
	gpool_init_locked();
	gpool_stats_locked(&free_total, &largest, &nb);
	nami_kpi_mtx_unlock(sweet_gpool_lock);
	return largest;
}

/*
 * redfin 1097: the v2 per-client cap and the compositor's reserve (0122: boot-args sweetgpucap / sweetgpureserve,
 * read once) are now kern.sweet_gpu_cap_mb (0 = no cap) and kern.sweet_gpu_reserve_mb, live: the boot command line
 * is full. Defaults unchanged: 256 and 160 MB. The boot-args still set the start values.
 */
uint32_t sweet_gpu_cap_mb = 0xffffffffu, sweet_gpu_reserve_mb = 0xffffffffu;
void sweet_gpu_pool_limits(uint32_t *cap_mb, uint32_t *reserve_mb);
void
sweet_gpu_pool_limits(uint32_t *cap_mb, uint32_t *reserve_mb)
{
	if (sweet_gpu_cap_mb == 0xffffffffu) {
		uint32_t v = 320;       /* GPU-16: mediaserverd Camera/ISP init peaks ~256-265 MB */
		PE_parse_boot_argn("sweetgpucap", &v, sizeof(v));
		uint32_t r = 128;       /* GPU-16: SG alloc + bounded XR/YCbCr caches reduce compositor cushion */
		PE_parse_boot_argn("sweetgpureserve", &r, sizeof(r));
		sweet_gpu_reserve_mb = r;
		sweet_gpu_cap_mb = v;
	}
	*cap_mb = sweet_gpu_cap_mb;
	*reserve_mb = sweet_gpu_reserve_mb;
}

static int
sysctl_sweet_gpu_cap_mb (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(arg2)
	uint32_t cap, reserve;
	sweet_gpu_pool_limits(&cap, &reserve);
	bool is_cap = arg1 != NULL;
	int value = 0, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, (int)(is_cap ? cap : reserve), sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > 4096) {
		return EINVAL;
	}
	if (is_cap) {
		sweet_gpu_cap_mb = (uint32_t)value;
	} else {
		sweet_gpu_reserve_mb = (uint32_t)value;
	}
	printf("SWEET GPU: v2 pool %s %d MB (1097)%s\n", is_cap ? "cap per client" : "compositor reserve", value,
	    is_cap && value == 0 ? " = no cap" : "");
	return 0;
}
static int
sysctl_nami_defer_pbind (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	int v = (int)nami_rt_param_get(NAMI_RT_DEFER_PBIND), changed = 0;
	int err = nami_kpi_sysctl_io_number(req, v, sizeof(v), &v, &changed);
	if (err == 0 && changed) {
		(void)nami_rt_param_set(NAMI_RT_DEFER_PBIND, (uint32_t)v);
	}
	return err;
}
static int
sysctl_sweet_ui_pbind (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	int v = (int)nami_rt_param_get(NAMI_RT_UI_PBIND), changed = 0;
	int err = nami_kpi_sysctl_io_number(req, v, sizeof(v), &v, &changed);
	if (err == 0 && changed) {
		(void)nami_rt_param_set(NAMI_RT_UI_PBIND, (uint32_t)(v & 0x1f));
		(void)nami_sched_ui_ctl(NAMI_SCHED_UI_APPMAIN_SYNC, 0, "pbind");
	}
	return err;
}

static int
sysctl_sweet_gpu_pool_fit (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, (int)gpool_fit_mode(), sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > 1) {
		return EINVAL;
	}
	nami_kpi_mtx_lock(sweet_gpool_lock);
	gpool_fit = (uint32_t)value;
	nami_kpi_mtx_unlock(sweet_gpool_lock);
	printf("SWEET GPU: pool %s fit (1097)\n", value ? "best" : "first");
	return 0;
}

/* kern.sweet_gpu_pool_dump: write 1 = the pool and every v2 client into the klog; read = free MB, largest free block KB */
static int
sysctl_sweet_gpu_pool_dump (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, 0, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value != 0) {
		sweet_gpu_pool_dump("sysctl");
	}
	return 0;
}

/* kern.sweet_gpu_pool_info (string, read-only): "used U free F largest L blocks N peak P allocs A refused R fit best|first" (KB) */
static int
sysctl_sweet_gpu_pool_info (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	char buf[192];
	uint64_t free_total, largest;
	uint32_t nb;
	nami_kpi_mtx_lock(sweet_gpool_lock);
	gpool_init_locked();
	gpool_stats_locked(&free_total, &largest, &nb);
	uint64_t used = gpool_used, peak = gpool_peak, allocs = gpool_allocs, fails = gpool_fails, sg = gpool_sg_allocs;
	nami_kpi_mtx_unlock(sweet_gpool_lock);
	snprintf(buf, sizeof(buf), "used %llu free %llu largest %llu blocks %u peak %llu allocs %llu sg %llu refused %llu fit %s (KB)",
	    used >> 10, free_total >> 10, largest >> 10, nb, peak >> 10, allocs, sg, fails, gpool_fit_mode() ? "best" : "first");
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}

static int
sysctl_sweet_gpu_pool_ranges (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	char buf[256];
	nami_kpi_mtx_lock(sweet_gpool_lock);
	gpool_init_locked();
	uint64_t total = 0;
	for (unsigned i = 0; i < gpool_nranges; i++) {
		uint64_t rpa, rsize;
		gpool_range(i, &rpa, &rsize);
		total += rsize;
	}
	int o = snprintf(buf, sizeof(buf), "src=%s n=%u total=%lluMB", gpool_source, gpool_nranges, total >> 20);
	for (unsigned i = 0; i < gpool_nranges && o > 0 && (size_t)o < sizeof(buf) - 32; i++) {
		uint64_t rpa, rsize;
		gpool_range(i, &rpa, &rsize);
		o += snprintf(buf + o, sizeof(buf) - (size_t)o, " 0x%llx+%lluM",
		    (unsigned long long)rpa, (unsigned long long)(rsize >> 20));
	}
	nami_kpi_mtx_unlock(sweet_gpool_lock);
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}

/* GPU-16: fast integer readout of free GPU pool MB for HakiosMetal idle/background volatile purge */
static int
sysctl_sweet_gpu_pool_avail_mb (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	int mb = (int)(sweet_gpu_pool_avail() >> 20);
	return SYSCTL_OUT(req, &mb, sizeof(mb));
}

/* 1315: kern.sweet_gpu_pool_v2 0|1 (see gpool_v2) and kern.sweet_gpu_pool_zero (v2's state and counters, string) */
static int
sysctl_sweet_gpu_pool_v2 (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int cur = gpool_v2() ? 1 : 0;
	int error = nami_kpi_sysctl_io_number(req, cur, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value != 0 && value != 1) {
		return EINVAL;
	}
	nami_kpi_mtx_lock(sweet_gpool_lock);
	gpool_init_locked();
	if (value != cur) {
		if (value) {
			sweet_gbud_on = 1;
			gpool_to_v2_locked();
		} else {
			sweet_gbud_on = 0;
			gpool_nfree = 0;
			sweet_gbud_export(gpool_list_add);
			sweet_gbud_reset();
		}
	}
	nami_kpi_mtx_unlock(sweet_gpool_lock);
	printf("SWEET GPU: pool v2 %d (1315: 1 size-class placement + background zeroing, 0 the free list + bzero)\n", value);
	return 0;
}

static int
sysctl_sweet_gpu_pool_zero (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	char buf[384];
	sweet_gbud_info(buf, sizeof(buf));
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}

/*
 * 1097: kern.sweet_gpu_pool_drainall 0|1 (default 1): when a v2 allocation finds no pool block (or would dip into
 * the reserve), every client's 0156 reuse cache goes back to the pool and it is tried once more (was: only its own).
 */
uint32_t sweet_mtl_drainall = 1;

int sweet_gpu_pool_log = 0;

/* GPU-54 G4.2: kernel-side idle Volatile BO reclaim stats and manual trigger sysctls. */
static int
sysctl_nami_gpu_reclaim_stats (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	char buf[256];
	nami_gpu_accel_reclaim_stats(buf, sizeof(buf));
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}

static int
sysctl_nami_gpu_reclaim_trigger (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, 0, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > 2) {
		return EINVAL;
	}
	if (value != 0) {
		uint64_t got = nami_gpu_accel_reclaim_idle(0, true, true, true);
		if (value == 2) {
			uint64_t drained = nami_gpu_accel_reuse_drain_all();
			printf("NAMI GPU: manual reclaim_trigger=2 reclaimed %llu KB volatile BOs + %llu KB reuse cache (%llu MB pool free)\n",
			    (unsigned long long)(got >> 10), (unsigned long long)(drained >> 10),
			    (unsigned long long)(sweet_gpu_pool_avail() >> 20));
		} else {
			printf("NAMI GPU: manual reclaim_trigger=1 reclaimed %llu KB volatile BOs (%llu MB pool free)\n",
			    (unsigned long long)(got >> 10), (unsigned long long)(sweet_gpu_pool_avail() >> 20));
		}
	}
	return 0;
}

void
sweet_gpu_pool_free(uint64_t pa, uint64_t bytes)
{
	uint64_t size = (bytes + GPOOL_UNIT - 1) & ~(GPOOL_UNIT - 1);
	nami_kpi_mtx_lock(sweet_gpool_lock);
	gpool_used -= size;
	if (sweet_gpu_pool_log && (gpool_used >> 25) != ((gpool_used + size) >> 25)) {
		a6_log("pool: %llu MB in use (peak %llu)\n", gpool_used >> 20, gpool_peak >> 20);
	}
	if (gpool_v2()) {
		sweet_gbud_free(pa, size);      /* 1315 */
		nami_kpi_mtx_unlock(sweet_gpool_lock);
		return;
	}
	uint32_t i = 0;
	while (i < gpool_nfree && gpool_free[i].pa < pa) {
		i++;
	}
	if (i > 0 && gpool_free[i - 1].pa + gpool_free[i - 1].size == pa) {
		gpool_free[i - 1].size += size;
		if (i < gpool_nfree && pa + size == gpool_free[i].pa) {
			gpool_free[i - 1].size += gpool_free[i].size;
			memmove(&gpool_free[i], &gpool_free[i + 1], (gpool_nfree - i - 1) * sizeof(gpool_free[0]));
			gpool_nfree--;
		}
	} else if (i < gpool_nfree && pa + size == gpool_free[i].pa) {
		gpool_free[i].pa = pa;
		gpool_free[i].size += size;
	} else if (gpool_nfree < GPOOL_FREE_MAX) {
		memmove(&gpool_free[i + 1], &gpool_free[i], (gpool_nfree - i) * sizeof(gpool_free[0]));
		gpool_free[i].pa = pa;
		gpool_free[i].size = size;
		gpool_nfree++;
	} else {
		a6_log("pool: free list full, %llu bytes at %llx leak\n", size, pa);
	}
	nami_kpi_mtx_unlock(sweet_gpool_lock);
}

/*
 * ---- v2 clients: Turnip's darwin backend (SweetAccelerator.cpp, NativeAdreno ABI) ----
 *
 * The client picks its GPU addresses (Turnip's own VMA heap), so each connection gets a window of
 * the one GPU address space to itself: 4 GB windows from 64 GB up, above the v1 range.
 */
#define GPU_V2_WIN_IOVA_START   0x1000000000ULL /* Software-chosen GPU virtual IOVA window start (64 GiB) */
#define WIN_SIZE        0x100000000ULL
#define WIN_COUNT       64
static uint64_t win_used;               /* bit n: window n taken */

int
sweet_gpu_window_alloc(uint64_t *base, uint64_t *size)
{
	nami_kpi_mtx_lock(sweet_gpu_lock);
	for (unsigned n = 0; n < WIN_COUNT; n++) {
		if (!(win_used & (1ULL << n))) {
			win_used |= 1ULL << n;
			nami_kpi_mtx_unlock(sweet_gpu_lock);
			*base = GPU_V2_WIN_IOVA_START + n * WIN_SIZE;
			*size = WIN_SIZE;
			return 0;
		}
	}
	nami_kpi_mtx_unlock(sweet_gpu_lock);
	return -1;
}

void
sweet_gpu_window_free(uint64_t base)
{
	if (base < GPU_V2_WIN_IOVA_START || base >= GPU_V2_WIN_IOVA_START + WIN_COUNT * WIN_SIZE) {
		return;
	}
	nami_kpi_mtx_lock(sweet_gpu_lock);
	win_used &= ~(1ULL << ((base - GPU_V2_WIN_IOVA_START) / WIN_SIZE));
	nami_kpi_mtx_unlock(sweet_gpu_lock);
}

/*
 * ---- 1316: big GPU mappings and per-VA TLB maintenance for the v2 windows ----
 * kern.sweet_gpu_bigmap (default 1): sweet_gpu_map_at maps with 2 MB blocks / 64 KB contiguous-hint groups where the
 *   physical and GPU addresses allow (a6_map_pages_big; pool buffers from 1315 are placed 2 MB / 64 KB aligned);
 *   0 = 4K entries only, as before. New mappings only (an unmap clears blocks either way).
 * kern.sweet_gpu_tlbva (default 1): for sweet_gpu_map_at / sweet_gpu_unmap_at, instead of a full context-bank flush:
 *   a map whose entries were all invalid before: nothing (the SMMU caches no invalid entry); a map that replaced a
 *   valid entry: one TLBIVA per 4K page of the range; an unmap: one TLBIVA per 2 MB block it cleared and per 4K page
 *   otherwise (TLBIVA, not TLBIVAL: walk-cache entries go too), then TLBSYNC. More than 4096 invalidates, or an
 *   unmap of more blocks than a6_unmap lists: the full flush. MMU-500's next-page prefetcher (CB ACTLR.CPRE, errata
 *   841119 / 826419, off in Linux) is turned off on the GPU bank first; when it does not stay off, unmaps take the
 *   full flush. 0 = kern.sweet_gpu_tlb's behaviour exactly (default: the full flush after every map and unmap).
 * kern.sweet_gpu_tlbva_stats: maps by kind, invalidates, full flushes, blocks / contiguous groups mapped, CPRE state.
 */
static int sweet_gpu_bigmap = -1, tlbva_mode = -1;  /* 1318: start values from boot-arg sweetui90 bits 2, 3 */

static void
ui90_switches_locked(void)
{
	if (sweet_gpu_bigmap < 0) {
		sweet_gpu_bigmap = nami_rt_flag_get(NAMI_RT_FLAG_UI90_BIT, 4);
	}
	if (tlbva_mode < 0) {
		tlbva_mode = nami_rt_flag_get(NAMI_RT_FLAG_UI90_BIT, 8);
	}
}
static int tlbva_cpre = -1;     /* -1 not looked at, 1 CPRE off (per-VA unmaps ok), 0 it stays on */
static uint32_t tlbva_actlr0;
static uint64_t tlbva_skip, tlbva_mapinv, tlbva_unmapinv, tlbva_ops, tlbva_full;
#define TLBVA_MAX       4096u

static void
tlbva_cpre_locked(void)
{
	if (gpu_slumbering || tlbva_cpre == 1) { return; }
	uint64_t cb = A6_SMMU_CB(gpu.gpu_cb);
	uint32_t a = a6_rd(cb + 0x4);
	if (tlbva_cpre < 0) {
		tlbva_actlr0 = a;
	}
	if (a & 2) {
		a6_wr(cb + 0x4, a & ~2u);
		a6_tlb_flush(&gpu);
		a = a6_rd(cb + 0x4);
	}
	int ok = (a & 2) == 0;
	if (ok != tlbva_cpre) {
		printf("SWEET GPU: tlbva: cb%d ACTLR %x -> %x, next-page prefetch %s\n", gpu.gpu_cb, tlbva_actlr0, a,
		    ok ? "off (per-VA unmaps)" : "stays ON (unmaps keep the full flush)");
	}
	tlbva_cpre = ok;
}

static void
tlbva_issue_locked(uint64_t va, uint64_t step, uint64_t n)
{
	uint64_t cb = A6_SMMU_CB(gpu.gpu_cb);
	volatile uint64_t *tlbiva = (volatile uint64_t *)(uintptr_t)gpu_io(cb + 0x600);
	for (uint64_t i = 0; i < n; i++) {
		*tlbiva = ((va & ~0xfffULL) + i * step) >> 12;
	}
	tlbva_ops += n;
}

static void
tlbva_sync_locked(void)
{
	uint64_t cb = A6_SMMU_CB(gpu.gpu_cb);
	a6_wr(cb + 0x7f0, 0);                           /* TLBSYNC */
	for (unsigned i = 0; i < 1000 && (a6_rd(cb + 0x7f4) & 1); i++) {
		nami_kpi_delay_us(10);
	}
}

static void
tlbva_after_map_locked(int rc, uint64_t iova, uint64_t n4k)
{
	if (gpu_slumbering) { return; }
	if (rc == 0 && !a6_map_replaced) {
		tlbva_skip++;
		return;
	}
	if (rc == 0 && n4k <= TLBVA_MAX) {
		__asm__ volatile ("dsb osh" ::: "memory");
		tlbva_issue_locked(iova, 0x1000, n4k);
		tlbva_sync_locked();
		tlbva_mapinv++;
		return;
	}
	a6_tlb_flush(&gpu);
	tlbva_full++;
}

static void
tlbva_after_unmap_locked(uint64_t iova, uint64_t size)
{
	if (gpu_slumbering) { return; }
	uint64_t end = iova + ((size + 0xfff) & ~0xfffULL), ops = 0;
	bool full = tlbva_cpre != 1 || a6_unmap_nblocks > A6_UNMAP_BLOCKS_MAX;
	for (uint64_t va = iova & ~0xfffULL; va < end && !full;) {
		uint64_t next = (va | 0x1fffffULL) + 1;
		next = next > end ? end : next;
		bool blk = false;
		for (uint32_t b = 0; b < a6_unmap_nblocks; b++) {
			blk = blk || a6_unmap_block_va[b] == (va & ~0x1fffffULL);
		}
		ops += blk ? 1 : (next - va) >> 12;
		va = next;
	}
	if (full || ops > TLBVA_MAX) {
		a6_tlb_flush(&gpu);
		tlbva_full++;
		return;
	}
	__asm__ volatile ("dsb osh" ::: "memory");      /* the cleared entries before the invalidates */
	for (uint64_t va = iova & ~0xfffULL; va < end;) {
		uint64_t next = (va | 0x1fffffULL) + 1;
		next = next > end ? end : next;
		bool blk = false;
		for (uint32_t b = 0; b < a6_unmap_nblocks; b++) {
			blk = blk || a6_unmap_block_va[b] == (va & ~0x1fffffULL);
		}
		tlbva_issue_locked(blk ? (va & ~0x1fffffULL) : va, 0x1000, blk ? 1 : (next - va) >> 12);
		va = next;
	}
	tlbva_sync_locked();
	tlbva_unmapinv++;
}

/* 4K pages at iova (inside the caller's window), then a TLB flush (1316: per-VA maintenance, big descriptors). */
int sweet_gpu_map_at_prot(uint64_t iova, const uint64_t *pages, uint32_t npages, uint32_t permissions);
int
sweet_gpu_map_at_prot(uint64_t iova, const uint64_t *pages, uint32_t npages, uint32_t permissions)
{
	if (!gpu_ready || npages == 0 || iova < GPU_V2_WIN_IOVA_START) {
		return -1;
	}
	bool ro = (permissions & 2u) == 0;
	nami_kpi_mtx_lock(sweet_gpu_lock);
	ui90_switches_locked();
	int saved_check = a6_map_check;
	if (tlbva_mode) {
		a6_map_check = 1;
		tlbva_cpre_locked();
	}
	int rc = sweet_gpu_bigmap ? a6_map_pages_big_prot(&gpu, iova, pages, npages, ro) :
	    a6_map_pages_prot(&gpu, iova, pages, npages, 0x1000, ro);
	if (rc) {
		a6_unmap(&gpu, iova, (uint64_t)npages << 12);
	}
	a6_map_check = saved_check;
	if (tlbva_mode) {
		tlbva_after_map_locked(rc, iova, npages);
	} else {
		tlb_after_map_locked(rc);       /* 1039 */
	}
	nami_kpi_mtx_unlock(sweet_gpu_lock);
	return rc;
}

int
sweet_gpu_map_at(uint64_t iova, const uint64_t *pages, uint32_t npages)
{
	return sweet_gpu_map_at_prot(iova, pages, npages, 3u);
}

void
sweet_gpu_unmap_at(uint64_t iova, uint64_t len)
{
	if (iova < GPU_V2_WIN_IOVA_START || len == 0) {
		return;
	}
	nami_kpi_mtx_lock(sweet_gpu_lock);
	if (gpu_ready) {
		ui90_switches_locked();
		a6_unmap(&gpu, iova, len);
		if (tlbva_mode) {
			tlbva_after_unmap_locked(iova, len);    /* 1316 */
		} else {
			tlb_after_unmap_locked(iova, len);      /* 1039 */
		}
	}
	nami_kpi_mtx_unlock(sweet_gpu_lock);
}

static int
sysctl_sweet_gpu_tlbva (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
	int *var = (int *)arg1;
	int value = 0, changed = 0;
	nami_kpi_mtx_lock(sweet_gpu_lock);
	ui90_switches_locked();
	nami_kpi_mtx_unlock(sweet_gpu_lock);
	int error = nami_kpi_sysctl_io_number(req, *var, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value != 0 && value != 1) {
		return EINVAL;
	}
	nami_kpi_mtx_lock(sweet_gpu_lock);
	*var = value;
	if (gpu_ready && !gpu_slumbering && var == &tlbva_mode) {
		if (!value && tlbva_cpre >= 0 && (tlbva_actlr0 & 2)) {
			a6_wr(A6_SMMU_CB(gpu.gpu_cb) + 0x4, tlbva_actlr0);      /* the prefetcher as it was */
			tlbva_cpre = -1;
		}
		a6_tlb_flush(&gpu);     /* start from a clean TLB either way */
	}
	nami_kpi_mtx_unlock(sweet_gpu_lock);
	printf("SWEET GPU: %s %d (1316)\n", oidp->oid_name, value);
	return 0;
}

static int
sysctl_sweet_gpu_tlbva_stats (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	char buf[256];
	snprintf(buf, sizeof(buf), "maps fresh %llu, replacing %llu; unmaps per-VA %llu; invalidates %llu; full flushes %llu; "
	    "blocks %u, 64K groups %u; cpre %d (actlr %x)", tlbva_skip, tlbva_mapinv, tlbva_unmapinv, tlbva_ops, tlbva_full,
	    a6_map_big_blocks, a6_map_big_contig, tlbva_cpre, tlbva_actlr0);
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}
static int
sysctl_sweet_gpu_llcc (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	if (sweet_gpu_llcc < 0) {
		sweet_gpu_llcc = nami_rt_flag_get(NAMI_RT_FLAG_UI90_BIT, 16);     /* 1318 */
	}
	int error = nami_kpi_sysctl_io_number(req, sweet_gpu_llcc, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value != 0 && value != 1) {
		return EINVAL;
	}
	nami_kpi_mtx_lock(sweet_gpu_lock);
	sweet_gpu_llcc = value;
	if (gpu_ready && !gpu_slumbering) {
		sweet_llcc_gpu_program(A6_SMMU_CB(gpu.gpu_cb));
		a6_tlb_flush(&gpu);
	}
	nami_kpi_mtx_unlock(sweet_gpu_lock);
	return 0;
}

static int
sysctl_sweet_gpu_llcc_info (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	char buf[256];
	nami_kpi_mtx_lock(sweet_gpu_lock);
	if (gpu_ready) {
		sweet_llcc_info(buf, sizeof(buf));
	} else {
		snprintf(buf, sizeof(buf), "GPU not ready");
	}
	nami_kpi_mtx_unlock(sweet_gpu_lock);
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}

extern int a6_wake_fast;                /* sweet_a6xx.c */

static int
sysctl_sweet_gpu_slumber (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, gpu_slumber_cfg, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value != 0 && value != 1) {
		return EINVAL;
	}
	gpu_slumber_cfg = value;
	thread_wakeup((event_t)&dcvs_chan);
	a6_log("slumber: cfg=%d\n", value);
	return 0;
}

static int
sysctl_sweet_gpu_slumber_stats (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	char buf[192];
	snprintf(buf, sizeof(buf), "cfg=%d state=%s slumbers=%u wakes=%u prewakes=%u errs=%u last_wake_ms=%u cx=%d gx=%d hfi_seq=%u",
	    gpu_slumber_cfg, gpu_slumbering ? "slumber" : "awake",
	    gpu_slumber_cnt, gpu_wake_cnt, gpu_prewake_cnt, gpu_slumber_err, gpu_last_wake_ms,
	    gpu_slumbering ? 0 : (a6_cx_up() ? 1 : 0), gpu_slumbering ? 0 : (a6_gx_up() ? 1 : 0), gpu.hfi_seq);
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}


static int sweet_scangate_flag = 1;

/* 1325: present-path GPU ring gate (0 off, 1..3 max display submits in flight when the surfaces go through the GPU) */
static int sweet_present_gate = 1;

/* 1326: per-app GPU ring backlog gate: 0 off, 1 depth-1, 2 depth-2, 3 adaptive (1 if backboardd busy, else 2) */
static int sweet_app_gpu_gate = 3;

/*
 * 1104: kern.sweet_scangate_flag 0|1 (default 1). A v2 submission may carry NativeAdrenoAbiSubmit.flags bit 0
 * (NativeAdrenoAbiSubmitWritesDisplay: hakios-metal HM_GATE_FLAG=1 sets it on a submission that writes the display
 * surface). With 1, once a process has sent one flagged submission, the scanout gate (p scanout gate 1|2|3) holds only
 * its flagged submissions: its offscreen passes, compute and pre-buffers go into the ring at once. A process that never
 * flagged (Turnip, hm without HM_GATE_FLAG, every kernel client) is gated as before (all of the swapper's submits).
 * 0 = the flag is ignored (accepted, every submission of the swapper gated as before 1104).
 * The flagged process is one pid (the newest that flagged): only the swapper (backboardd) is ever gated, and a new
 * backboardd is gated in full until its first flagged submission.
 */

/*
 * 0989: the direct scanout's "latched frame" word (scratch + A6_SCAN_WORD_OFF), which gated submits make the CP wait
 * for (p scanout gate 2); and each process's last fence (the swapper's frame is done at its own last submit, not at
 * the latest of anyone's: r39's fence waits included other clients' work queued after it).
 */
static volatile int scangate_flag_pid = -1;
static uint32_t present_disp_fences[4];
static uint32_t present_disp_idx;

static void
sweet_gpu_scan_word(uint32_t v)
{
	if (gpu_ready) {
		a6_write(a6_pool_pa(&gpu, A6_OFF_SCRATCH + A6_SCAN_WORD_OFF), &v, 4);
	}
}

static struct { int pid; uint32_t fence, prev; uint64_t seq; } pid_fence[8];
static uint64_t pid_fence_seq;

/*
 * GPU-07: background renderer pacing. The A6xx ring here is one non-preemptible ring ("this plug-in has one ring and
 * one priority"), so a wallpaper or widget frame queued just before backboardd's runs to completion first. iOS 27.3's
 * 3D Celosia poster (MercuryPosterExtension) draws ~16-17 ms IBs at up to 60 Hz while Lock/Home/NC/CC transitions
 * run: r27-68 baseline 359 poster IBs / 5.9 s of GPU time in 110 s of gestures, 45-53 % GPU busy in the windows it
 * drew, backboardd frames slipping a vsync behind it. While the compositor is active (its last submit < 150 ms ago) a
 * background renderer (process name containing "Poster", or "WidgetRenderer*") keeps one submit in flight and at most
 * one per kern.sweet_bg_gpu_pace_ms (default 33: <= 30 Hz); each wait is capped at 50 ms. When backboardd is idle the
 * poster runs unpaced (its own animation on a still Lock Screen). 0 = off. Counters: kern.sweet_bg_gpu_pace_stats.
 */
static int sweet_bg_gpu_pace_ms = 200;
static int sweet_bg_gpu_yield = 3;
/*
 * GPU-42: both are for swipes and the animation a swipe ends in. After a wake the wallpaper's own light animation keeps
 * backboardd drawing, so it held itself back and jumped in steps of 540 ms. With no swipe in the last
 * sweet_bg_gpu_swipe_ms only the shorter interval sweet_bg_gpu_calm_ms applies.
 */
static int sweet_bg_gpu_calm_ms = 33;
static int sweet_bg_gpu_swipe_ms = 1500;
/*
 * GPU-57: Poster extensions (AegirPoster, MercuryPosterExtension, etc.) are interactive foreground 3D renderers in
 * PosterBoard's wallpaper customizer. With hardware dual-ring preemption (a6_preempt_mode >= 2) protecting backboardd
 * on Ring 0, holding posters for 200-500 ms freezes interactive 3D wallpapers at ~5 fps. Default 0 keeps own-fence
 * depth-1 + yield-to-active-bb-frame (yield & 1) for posters while WidgetRenderer keeps full 200-500 ms pacing.
 * Set -1 for legacy poster throttling.
 */
static int sweet_bg_poster_pace_ms = 0;
/* touch state via nami_runtime.h */

static bool
sweet_gpu_swiping(void)
{
	struct nami_rt_touch_state ts_st;
	nami_rt_touch_state_get(&ts_st);
	uint64_t last = ts_st.swipe_abs, now = mach_absolute_time(), span;
	if (sweet_bg_gpu_calm_ms < 0 || ts_st.touch_down) {
		return true;
	}
	nanoseconds_to_absolutetime((uint64_t)MAX(sweet_bg_gpu_swipe_ms, 0) * NSEC_PER_MSEC, &span);
	return last != 0 && (now < last || now - last < span);
}
static volatile uint64_t bb_last_submit_abs, bb_prev_submit_abs;
static struct { int pid; int8_t bg; uint64_t last_abs; } bg_pid[8];
static uint32_t bg_paced, bg_depth_waits, bg_passes;
static uint64_t bg_wait_us;

static int
sweet_gpu_bg_slot(int pid)
{
	unsigned slot = 0;
	for (unsigned i = 0; i < 8; i++) {
		if (bg_pid[i].pid == pid) {
			return (int)i;
		}
		if (bg_pid[i].last_abs < bg_pid[slot].last_abs) {
			slot = i;
		}
	}
	char name[33];
	proc_selfname(name, sizeof(name));
	bg_pid[slot].pid = pid;
	if (strncmp(name, "WidgetRenderer", 14) == 0) {
		bg_pid[slot].bg = 2;
	} else if (nami_kpi_strnstr(name, "Poster", sizeof(name)) != NULL) {
		bg_pid[slot].bg = 1;
	} else {
		bg_pid[slot].bg = 0;
	}
	bg_pid[slot].last_abs = 0;
	return (int)slot;
}

static int
sysctl_sweet_bg_gpu_pace_stats (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	char buf[160];
	snprintf(buf, sizeof(buf), "pace %d ms: paced %u, depth waits %u, passed %u, waited %llu ms",
	    sweet_bg_gpu_pace_ms, bg_paced, bg_depth_waits, bg_passes, bg_wait_us / 1000);
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}

static uint32_t
sweet_gpu_fence_of(int pid)
{
	for (unsigned i = 0; i < 8; i++) {
		if (pid_fence[i].pid == pid) {
			return pid_fence[i].fence;
		}
	}
	return 0;
}
static uint32_t
sweet_gpu_prev_fence_of(int pid)
{
	for (unsigned i = 0; i < 8; i++) {
		if (pid_fence[i].pid == pid) {
			return pid_fence[i].prev;
		}
	}
	return 0;
}

/*
 * 1038: kern.sweet_gpu_ibmax N (1..128, default 16 = A6_SUBMIT_MAX as before): IBs one v2 submit may carry. The v2
 * record stays NativeAdrenoAbiSubmit; a client sending more than 16 appends the extra NativeAdrenoAbiSubmitBuffer
 * entries right after the fixed array (structure input = sizeof + (count - 16) x 24 bytes; SweetAccelerator.cpp).
 * Ring room: one submit is 27 + 4 x N dwords (539 at 128) of the 8192-dword ring; a6_submit_ibs_async_wait waits for
 * used + n + 16 < 8192 as before. Each IB is one CP_INDIRECT_BUFFER (IB1) in the ring, so N has no CP limit.
 */
static int
sysctl_sweet_gpu_ibmax (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, (int)a6_submit_max, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 1 || value > A6_SUBMIT_MAX_HW) {
		return EINVAL;
	}
	nami_kpi_mtx_lock(sweet_gpu_lock);  /* not while a submit builds its packet */
	a6_submit_max = (unsigned)value;
	nami_kpi_mtx_unlock(sweet_gpu_lock);
	printf("SWEET GPU: ibmax %d IBs per v2 submit\n", value);
	return 0;
}

unsigned sweet_gpu_ibmax(void);
unsigned
sweet_gpu_ibmax(void)
{
	return a6_submit_max;
}

/* GPU-54: submit flag priority encoding (matches NamiGPUABI.h NativeAdrenoAbiSubmitPriority* / NativeAdrenoPriority*) */
#define GPU_V2_FLAG_WRITES_DISP 1u
#define GPU_V2_FLAG_PRIO_SHIFT  3u
#define GPU_V2_FLAG_PRIO_MASK   0x38u
#define GPU_PRIO_DEFAULT        0u
#define GPU_PRIO_HIGH           1u
#define GPU_PRIO_NORMAL         2u
#define GPU_PRIO_LOW            3u
#define GPU_PRIO_COMPOSITOR     4u

enum {
	GPU_ROLE_APP         = 0,
	GPU_ROLE_COMPOSITOR  = 1,
	GPU_ROLE_SPRINGBOARD = 2,
	GPU_ROLE_BG_POSTER   = 3,
	GPU_ROLE_BG_WIDGET   = 4,
	GPU_ROLE_BG_DAEMON   = 5,
};

static uint8_t
sweet_gpu_classify_self(void)
{
	char name[33];
	proc_selfname(name, sizeof(name));
	if (strncmp(name, "backboardd", 11) == 0) {
		return GPU_ROLE_COMPOSITOR;
	}
	if (strncmp(name, "SpringBoard", 12) == 0) {
		return GPU_ROLE_SPRINGBOARD;
	}
	if (strncmp(name, "WidgetRenderer", 14) == 0) {
		return GPU_ROLE_BG_WIDGET;
	}
	if (nami_kpi_strnstr(name, "Poster", sizeof(name)) != NULL) {
		return GPU_ROLE_BG_POSTER;
	}
	if (strncmp(name, "chronod", 8) == 0 ||
	    strncmp(name, "mediaanalysisd", 15) == 0 ||
	    strncmp(name, "photoanalysisd", 15) == 0 ||
	    strncmp(name, "routined", 9) == 0 ||
	    strncmp(name, "duetexpertd", 12) == 0) {
		return GPU_ROLE_BG_DAEMON;
	}
	return GPU_ROLE_APP;
}

/* GPU-42 / GPU-54: select hardware priority ring (0..3) for the calling process + submit priority flags.
 * Lock-free (safe with or without sweet_gpu_lock). */
unsigned sweet_gpu_submit_ring_for(uint32_t submit_flags);
unsigned
sweet_gpu_submit_ring_for(uint32_t submit_flags)
{
	if (a6_preempt_mode <= 0 || !gpu.preempt_ready || !gpu_irq_on || gpu.preempt_nrings < 2) {
		return 0u;
	}
	int pid = proc_selfpid();
	bool writes_disp = (submit_flags & GPU_V2_FLAG_WRITES_DISP) != 0;
	bool is_bb = writes_disp || (scangate_flag_pid > 0 && pid == scangate_flag_pid);
	uint8_t role = is_bb ? GPU_ROLE_COMPOSITOR : sweet_gpu_classify_self();
	if (role == GPU_ROLE_COMPOSITOR) {
		return 0u;
	}
	int rings_cfg = __atomic_load_n(&nami_gpu_priority_rings, __ATOMIC_RELAXED);
	if (rings_cfg <= 1) {
		return 0u;
	}
	if (rings_cfg <= 2 || gpu.preempt_nrings < 4) {
		/* Legacy 2-ring A/B mode: Ring 0 compositor, Ring 1 everyone else (once scangate_flag_pid is known). */
		return (scangate_flag_pid > 0) ? 1u : 0u;
	}
	/* 4-ring priority routing (GPU-54):
	 *   Ring 0: backboardd / compositor (isolated above)
	 *   Ring 1: SpringBoard / foreground high-priority (Apple priority 0)
	 *   Ring 2: normal / app-default (Apple priority 1)
	 *   Ring 3: background / poster / widget / snapshot / low-priority (Apple priority 2..5)
	 */
	uint32_t prio = (submit_flags & GPU_V2_FLAG_PRIO_MASK) >> GPU_V2_FLAG_PRIO_SHIFT;
	if (prio == GPU_PRIO_LOW) {
		return 3u;
	}
	if (role == GPU_ROLE_BG_WIDGET || role == GPU_ROLE_BG_DAEMON) {
		return 3u;
	}
	if (role == GPU_ROLE_BG_POSTER) {
		return (prio == GPU_PRIO_HIGH) ? 2u : 3u;
	}
	if (prio == GPU_PRIO_HIGH || prio == GPU_PRIO_COMPOSITOR) {
		return 1u;
	}
	if (role == GPU_ROLE_SPRINGBOARD) {
		return 1u;
	}
	return 2u;
}

unsigned sweet_gpu_submit_ring(void);
unsigned
sweet_gpu_submit_ring(void)
{
	return sweet_gpu_submit_ring_for(0u);
}

/* Queue up to kern.sweet_gpu_ibmax IBs: the fence, 0 when the GPU is not usable, or 0 with *busy when the ring is full. */
uint32_t
sweet_gpu_submit_v2(const uint64_t *iova, const uint32_t *dwords, unsigned n, uint32_t flags, bool *busy)
{
	*busy = false;
	if (!gpu_ready) {
		return 0;
	}
	/* 0153: a full ring waits here (sweetringwait ms, default 2000) instead of bouncing busy back to Turnip,
	 * whose retry gives up after ~6 ms when the ring is full of other clients' work (device lost). */
	static uint32_t ring_wait_ms;
	if (!ring_wait_ms && !PE_parse_boot_argn("sweetringwait", &ring_wait_ms, sizeof(ring_wait_ms)))
		ring_wait_ms = 2000;
	/* 0985: CA's next frame waits for its last one on screen (direct scanout): here (gate 1) or in the CP (0989, gate 2) */
	int pid = proc_selfpid();
	char comm[24];
	comm[0] = '\0';
	proc_selfname(comm, sizeof(comm));
	const struct nami_display_gpu_ops *disp = nami_display_gpu();
	SWEET_TRACE_START(SWT_GPU_SUBMIT, pid, n, 0, 0);     /* 0994 */
	if (disp != NULL && disp->touch_trace_submit != NULL) {
		disp->touch_trace_submit(pid, mach_absolute_time());    /* 1107: touch -> first submit, vsync -> submit */
	}
	uint64_t pt_abs = __improbable(nami_rt_param_get(NAMI_RT_PACE_TRACE)) ? mach_absolute_time() : 0;     /* 1113 */
	/* 1104: gf bit 0 = writes the display (the client's flag), bit 1 = this pid flags its display submits */
	uint32_t gf = flags & 1u ? flags & 0xffffff01u : 0;   /* 1105: bits 8..31 = the display surface's id (gate 3) */
	if (sweet_scangate_flag) {
		if (gf) {
			scangate_flag_pid = pid;
		}
		if (pid == scangate_flag_pid) {
			gf |= 2u;
		}
	}
	uint32_t wait_ref = disp != NULL && disp->submit_gate != NULL ? disp->submit_gate(gf) : 0;
	if (sweet_app_gpu_gate > 0 && !(gf & 2u)) {
		uint32_t target = 0;
		if (sweet_app_gpu_gate == 1) {
			target = sweet_gpu_fence_of(pid);
		} else if (sweet_app_gpu_gate == 2) {
			target = sweet_gpu_prev_fence_of(pid);
		} else {
			uint32_t bb_pf = scangate_flag_pid ? sweet_gpu_fence_of(scangate_flag_pid) : 0;
			bool bb_busy = (bb_pf != 0 && !a6_fence_done(&gpu, bb_pf));
			target = bb_busy ? sweet_gpu_fence_of(pid) : sweet_gpu_prev_fence_of(pid);
		}
		if (target != 0 && !a6_fence_done(&gpu, target)) {
			SWEET_TRACE_START(SWT_GPU_GATE, pid, target, (uint32_t)sweet_app_gpu_gate, 5);
			sweet_gpu_fence_wait_soft(target, 50);
			SWEET_TRACE_END(SWT_GPU_GATE, pid, target, (uint32_t)sweet_app_gpu_gate, 5);
		}
	}
	if (pid == scangate_flag_pid) {
		uint64_t now_bb = mach_absolute_time();
		bb_prev_submit_abs = bb_last_submit_abs;
		bb_last_submit_abs = now_bb;
	} else if (sweet_bg_gpu_pace_ms > 0 && !(gf & 2u)) {    /* GPU-07 / GPU-22 / GPU-57 */
		nami_kpi_mtx_lock(sweet_gpu_lock);
		int bs = sweet_gpu_bg_slot(pid);
		int8_t bg_kind = bg_pid[bs].bg;
		uint64_t last = bg_pid[bs].last_abs;
		nami_kpi_mtx_unlock(sweet_gpu_lock);
		if (bg_kind != 0) {
			bool poster_fast = (bg_kind == 1 && sweet_bg_poster_pace_ms >= 0 &&
			    a6_preempt_mode >= 2 && gpu.preempt_ready && gpu_irq_on);
			uint64_t now = mach_absolute_time(), active, anim_gap, pace, cap;
			uint64_t pace_ms = poster_fast ? (uint64_t)sweet_bg_poster_pace_ms : (uint64_t)sweet_bg_gpu_pace_ms;
			if (!poster_fast && !sweet_gpu_swiping()) {
				pace_ms = MIN(pace_ms, (uint64_t)sweet_bg_gpu_calm_ms);
			}
			uint64_t cap_ms = pace_ms > 500u ? 500u : pace_ms;
			nanoseconds_to_absolutetime(150 * NSEC_PER_MSEC, &active);
			nanoseconds_to_absolutetime(45 * NSEC_PER_MSEC, &anim_gap);
			nanoseconds_to_absolutetime(pace_ms * NSEC_PER_MSEC, &pace);
			nanoseconds_to_absolutetime(cap_ms * NSEC_PER_MSEC, &cap);
			uint64_t bb_last = bb_last_submit_abs;
			uint64_t bb_prev = bb_prev_submit_abs;
			if (bb_last != 0 && now - bb_last < active) {
				uint32_t own = sweet_gpu_fence_of(pid);
				if (own != 0 && !a6_fence_done(&gpu, own)) {
					bg_depth_waits++;
					sweet_gpu_fence_wait_soft(own, 50);
				}
				uint64_t t = mach_absolute_time();
				if (pace_ms > 0 && last != 0 && t - last < pace) {
					uint64_t w = pace - (t - last);
					if (w > cap) {
						w = cap;
					}
					uint64_t dl = t + w;
					bg_paced++;
					(void)assert_wait_deadline((event_t)&bg_pid[bs], THREAD_UNINT, dl);
					thread_block(THREAD_CONTINUE_NULL);
				}
				/* GPU-25: while a finger is down or backboardd is actively animating (<45 ms gap),
				 * hold background widget (or legacy poster) submits (up to 500 ms total). */
				if (!poster_fast && (sweet_bg_gpu_yield & 2)) {
					uint64_t quiet, step, defer_cap, end_dl;
					nanoseconds_to_absolutetime(80 * NSEC_PER_MSEC, &quiet);
					nanoseconds_to_absolutetime(40 * NSEC_PER_MSEC, &step);
					nanoseconds_to_absolutetime(500 * NSEC_PER_MSEC, &defer_cap);
					end_dl = now + defer_cap;
					for (;;) {
						uint64_t cur = mach_absolute_time();
						if (cur >= end_dl) {
							break;
						}
						uint64_t bl = bb_last_submit_abs;
						uint64_t bp = bb_prev_submit_abs;
						bool bb_anim = bl != 0 && cur > bl && (cur - bl) < quiet &&
						    bp != 0 && bl > bp && (bl - bp) < anim_gap;
						struct nami_rt_touch_state ts_st2;
						nami_rt_touch_state_get(&ts_st2);
						if (!ts_st2.touch_down && !(bb_anim && sweet_gpu_swiping())) {
							break;
						}
						uint64_t dl = cur + step;
						if (dl > end_dl) {
							dl = end_dl;
						}
						bg_paced++;
						(void)assert_wait_deadline((event_t)&bg_pid[bs], THREAD_UNINT, dl);
						thread_block(THREAD_CONTINUE_NULL);
					}
				}
				/* GPU-22: when backboardd is actively animating (>= ~22 Hz), yield until its current
				 * GPU frame finishes so Ring 1 poster work slots into idle gaps instead of colliding. */
				if ((sweet_bg_gpu_yield & 1) && bb_prev != 0 && bb_last > bb_prev && bb_last - bb_prev < anim_gap) {
					uint32_t bb_pf = scangate_flag_pid > 0 ? sweet_gpu_fence_of(scangate_flag_pid) : 0;
					if (bb_pf != 0 && !a6_fence_done(&gpu, bb_pf)) {
						sweet_gpu_fence_wait_soft(bb_pf, 25);
					}
				}
				uint64_t bg_ns;
				absolutetime_to_nanoseconds(mach_absolute_time() - now, &bg_ns);
				bg_wait_us += bg_ns / 1000;
			} else {
				bg_passes++;
			}
			nami_kpi_mtx_lock(sweet_gpu_lock);
			if (bg_pid[bs].pid == pid) {
				bg_pid[bs].last_abs = mach_absolute_time();
			}
			nami_kpi_mtx_unlock(sweet_gpu_lock);
		}
	}
	if (sweet_present_gate > 0 && wait_ref == 0 && (gf & 1u) &&
	    !(disp != NULL && disp->direct_scanout != NULL && disp->direct_scanout())) {
		/* 1325: bound backboardd's ring backlog on multi-layer 2D present path (Maps/Photos) */
		uint32_t depth = (uint32_t)sweet_present_gate;
		if (depth > 3) {
			depth = 3;
		}
		uint32_t idx = present_disp_idx;
		if (idx >= depth) {
			uint32_t wf = present_disp_fences[(idx - depth) & 3];
			if (wf != 0 && !a6_fence_done(&gpu, wf)) {
				SWEET_TRACE_START(SWT_GPU_GATE, pid, wf, depth, 4);
				sweet_gpu_fence_wait_soft(wf, 50);
				SWEET_TRACE_END(SWT_GPU_GATE, pid, wf, depth, 4);
			}
		}
	}
	if (__improbable(pt_abs != 0) && disp != NULL && disp->pace_trace_submit != NULL) {
		disp->pace_trace_submit(pid, gf, pt_abs, mach_absolute_time());       /* 1113: entry, gate released */
	}
	nami_kpi_mtx_lock(sweet_gpu_lock);
	/* GPU-13/GPU-19/GPU-54: select and re-validate ring under sweet_gpu_lock (Ring 0..3 by role + queue priority) */
	uint32_t ring_flags = (flags & GPU_V2_FLAG_PRIO_MASK) | ((gf & 2u) ? GPU_V2_FLAG_WRITES_DISP : 0u);
	unsigned ring = sweet_gpu_submit_ring_for(ring_flags);
	/* GPU-36: if target ring is full, wait on gpu_irq_chan outside sweet_gpu_lock instead of spinning inside submit */
	for (unsigned rb_wait = 0; rb_wait < ring_wait_ms && gpu_ready && !gpu_slumbering && !a6_rb_has_room_ring(&gpu, ring, n); rb_wait++) {
		nami_kpi_mtx_unlock(sweet_gpu_lock);
		uint64_t rdl;
		clock_interval_to_deadline(1u, NSEC_PER_MSEC, &rdl);
		(void)assert_wait_deadline((event_t)&gpu_irq_chan, THREAD_UNINT, rdl);
		thread_block(THREAD_CONTINUE_NULL);
		nami_kpi_mtx_lock(sweet_gpu_lock);
		ring = sweet_gpu_submit_ring_for(ring_flags);
	}
	gpu_note_submit_locked();
	uint64_t gpu_ticks = 0;
	if (SWEET_TRACE_ON()) {        /* 0994: the GPU clock against mach time, every 50 ms at most */
		static uint64_t cal_abs, cal_every;
		if (cal_every == 0) {
			nanoseconds_to_absolutetime(50 * NSEC_PER_MSEC, &cal_every);
		}
		uint64_t t0 = mach_absolute_time();
		if (t0 - cal_abs > cal_every) {
			cal_abs = t0;
			gpu_ticks = a6_timestamp(&gpu);         /* CP_ALWAYS_ON_COUNTER, as Turnip's GetTimestamp */
			SWEET_TRACE(SWT_GPU_CAL, gpu_ticks, t0, mach_absolute_time(), 0);
		}
	}
	uint32_t fence = a6_submit_ibs_ring(&gpu, ring, iova, dwords, n, ring_wait_ms,
	    wait_ref ? a6_pool_va(A6_OFF_SCRATCH + A6_SCAN_WORD_OFF) : 0, wait_ref);
	gpu_owner_locked(fence, pid, comm);
	int clpc_boost_code = 0;
	if (fence != 0) {
		clpc_boost_code = gpu_clpc_emit_locked(mach_absolute_time(), false);
		unsigned slot = 0;      /* 0989: this pid's entry, else the oldest */
		for (unsigned i = 0; i < 8; i++) {
			if (pid_fence[i].pid == pid) {
				slot = i;
				break;
			}
			if (pid_fence[i].seq < pid_fence[slot].seq) {
				slot = i;
			}
		}
		pid_fence[slot].prev = (pid_fence[slot].pid == pid) ? pid_fence[slot].fence : 0;
		pid_fence[slot].pid = pid;
		pid_fence[slot].fence = fence;
		pid_fence[slot].seq = ++pid_fence_seq;
		if ((gf & 1u)) {
			present_disp_fences[present_disp_idx++ & 3] = fence;
		}
		if (dcvs_adapt && (dcvs_on & 1) && !nami_rt_param_get(NAMI_RT_DISPLAY_OFF)) {
			bool wake_dcvs = false;
			if (dcvs_inflight_since == 0) {
				dcvs_inflight_since = mach_absolute_time();
			}
			if (dcvs_asleep_idle) {
				dcvs_asleep_idle = false;
				dcvs_submit_wake = true;
				wake_dcvs = true;
			}
			uint32_t nl = a6_nlevels();
			uint32_t top = gpu_tcap && gpu_tcap < nl ? gpu_tcap : nl;
			if (gpu.perf_level < top) {
				bool other_busy = false;
				for (unsigned r = 0; r < A6_NRINGS; r++) {
					if (r != ring && gpu.rb[r].fence != 0 && !a6_ring_fence_done(&gpu, r, gpu.rb[r].fence)) {
						other_busy = true;
						break;
					}
				}
				uint32_t prev_same = pid_fence[slot].prev;
				bool same_busy = prev_same != 0 && !a6_fence_done(&gpu, prev_same);
				if (other_busy || same_busy) {
					dcvs_contention = true;
					wake_dcvs = true;
				}
			}
			if (wake_dcvs) {
				thread_wakeup((event_t)&dcvs_chan);
			}
		}
	}
	nami_kpi_mtx_unlock(sweet_gpu_lock);
	if (clpc_boost_code != 0) {
		nami_cpufreq_boost(clpc_boost_code);
	}
	*busy = fence == 0 && n > 0 && n <= a6_submit_max;     /* 1038 */
	SWEET_TRACE_END(SWT_GPU_SUBMIT, fence, wait_ref, pid, gpu_ticks);    /* 0994 */
	return fence;
}

bool
sweet_gpu_fence_done(uint32_t fence)
{
	return !gpu_ready || a6_fence_done(&gpu, fence);
}

/* GPU-54 G1.4: drain any pending GPU-fence -> NamiSharedEvent signals whose hardware fence has landed.
 * Safe from thread context with NO GPU locks held (called by gpu_event_worker, WaitFence, and client free). */
void sweet_gpu_event_drain_done(void);
void
sweet_gpu_event_drain_done(void)
{
	if (__atomic_load_n(&gpu_event_active_count, __ATOMIC_ACQUIRE) == 0) {
		return;
	}
	struct {
		void     *ev;
		uint64_t  value;
	} batch[16];
	uint64_t stale_abs = 0;
	nanoseconds_to_absolutetime(10000000000ULL, &stale_abs);
	for (;;) {
		uint32_t nb = 0;
		bool more = false;
		uint64_t now = mach_absolute_time();
		nami_kpi_mtx_lock(gpu_event_lock);
		for (uint32_t i = 0; i < NAMI_GPU_EVENT_SIG_MAX; i++) {
			if (!gpu_event_sigs[i].active) {
				continue;
			}
			bool done = sweet_gpu_fence_done(gpu_event_sigs[i].fence);
			bool stale = (now - gpu_event_sigs[i].queued_abs) > stale_abs;
			if (!done && !stale) {
				continue;
			}
			if (nb == 16) {
				more = true;
				break;
			}
			batch[nb].ev = gpu_event_sigs[i].ev;
			batch[nb].value = gpu_event_sigs[i].value;
			gpu_event_sigs[i].ev = NULL;
			gpu_event_sigs[i].active = false;
			__atomic_fetch_sub(&gpu_event_active_count, 1u, __ATOMIC_RELEASE);
			if (stale && !done) {
				__atomic_fetch_add(&gpu_event_st_stale, 1ULL, __ATOMIC_RELAXED);
			}
			nb++;
		}
		nami_kpi_mtx_unlock(gpu_event_lock);
		for (uint32_t j = 0; j < nb; j++) {
			nami_shared_event_signal(batch[j].ev, batch[j].value);
			nami_shared_event_release(batch[j].ev);
			__atomic_fetch_add(&gpu_event_st_signaled, 1ULL, __ATOMIC_RELAXED);
		}
		if (!more) {
			break;
		}
	}
}

static void
gpu_event_worker(void *arg, wait_result_t wr)
{
#pragma unused(arg, wr)
	for (;;) {
		sweet_gpu_event_drain_done();
		nami_kpi_mtx_lock(gpu_event_lock);
		uint32_t active = __atomic_load_n(&gpu_event_active_count, __ATOMIC_ACQUIRE);
		if (active == 0) {
			assert_wait((event_t)&gpu_event_chan, THREAD_UNINT);
			nami_kpi_mtx_unlock(gpu_event_lock);
			thread_block(THREAD_CONTINUE_NULL);
			continue;
		}
		bool any_done = false;
		for (uint32_t i = 0; i < NAMI_GPU_EVENT_SIG_MAX; i++) {
			if (gpu_event_sigs[i].active && sweet_gpu_fence_done(gpu_event_sigs[i].fence)) {
				any_done = true;
				break;
			}
		}
		if (any_done) {
			nami_kpi_mtx_unlock(gpu_event_lock);
			continue;
		}
		uint64_t dl = 0;
		clock_interval_to_deadline(2u, NSEC_PER_MSEC, &dl);
		(void)assert_wait_deadline((event_t)&gpu_event_chan, THREAD_UNINT, dl);
		nami_kpi_mtx_unlock(gpu_event_lock);
		thread_block(THREAD_CONTINUE_NULL);
	}
}

static void
gpu_event_ensure_worker(void)
{
	bool need_start = false;
	nami_kpi_mtx_lock(gpu_event_lock);
	if (!gpu_event_thread_up) {
		gpu_event_thread_up = true;
		need_start = true;
	}
	nami_kpi_mtx_unlock(gpu_event_lock);
	if (need_start) {
		thread_t th;
		if (kernel_thread_start(gpu_event_worker, NULL, &th) == KERN_SUCCESS) {
			thread_deallocate(th);
		} else {
			nami_kpi_mtx_lock(gpu_event_lock);
			gpu_event_thread_up = false;
			nami_kpi_mtx_unlock(gpu_event_lock);
		}
	}
}

/* Takes ownership of one retained NamiSharedEvent* ref; signals it when FENCE lands (or immediately if done). */
int sweet_gpu_wait_fence_ns(uint32_t fence, uint64_t timeout_ns);
void sweet_gpu_event_signal_on_fence(void *ev, uint64_t value, uint32_t fence);
void
sweet_gpu_event_signal_on_fence(void *ev, uint64_t value, uint32_t fence)
{
	if (ev == NULL) {
		return;
	}
	__atomic_fetch_add(&gpu_event_st_queued, 1ULL, __ATOMIC_RELAXED);
	if (fence == 0 || sweet_gpu_fence_done(fence)) {
		nami_shared_event_signal(ev, value);
		nami_shared_event_release(ev);
		__atomic_fetch_add(&gpu_event_st_immediate, 1ULL, __ATOMIC_RELAXED);
		__atomic_fetch_add(&gpu_event_st_signaled, 1ULL, __ATOMIC_RELAXED);
		return;
	}
	gpu_event_ensure_worker();
	bool stored = false;
	bool was_empty = false;
	nami_kpi_mtx_lock(gpu_event_lock);
	for (uint32_t i = 0; i < NAMI_GPU_EVENT_SIG_MAX; i++) {
		if (!gpu_event_sigs[i].active) {
			gpu_event_sigs[i].ev = ev;
			gpu_event_sigs[i].value = value;
			gpu_event_sigs[i].fence = fence;
			gpu_event_sigs[i].queued_abs = mach_absolute_time();
			gpu_event_sigs[i].active = true;
			was_empty = (__atomic_fetch_add(&gpu_event_active_count, 1u, __ATOMIC_RELEASE) == 0);
			stored = true;
			break;
		}
	}
	nami_kpi_mtx_unlock(gpu_event_lock);
	if (!stored) {
		/* Table full: wait synchronously without holding any lock so zero signals are dropped or leaked. */
		__atomic_fetch_add(&gpu_event_st_fallback_sync, 1ULL, __ATOMIC_RELAXED);
		(void)sweet_gpu_wait_fence_ns(fence, 2000000000ULL);
		nami_shared_event_signal(ev, value);
		nami_shared_event_release(ev);
		__atomic_fetch_add(&gpu_event_st_signaled, 1ULL, __ATOMIC_RELAXED);
		return;
	}
	if (was_empty || sweet_gpu_fence_done(fence)) {
		thread_wakeup((event_t)&gpu_event_chan);
	}
}

static int
sysctl_nami_gpu_event_stats (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	char buf[192];
	snprintf(buf, sizeof(buf), "queued=%llu signaled=%llu immediate=%llu fallback_sync=%llu stale=%llu active=%u",
	    (unsigned long long)__atomic_load_n(&gpu_event_st_queued, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&gpu_event_st_signaled, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&gpu_event_st_immediate, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&gpu_event_st_fallback_sync, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&gpu_event_st_stale, __ATOMIC_RELAXED),
	    __atomic_load_n(&gpu_event_active_count, __ATOMIC_RELAXED));
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}

/*
 * GPU-54 G4.3: per-PID GPU hang attribution & repeat-offender throttling.
 * Fixed 32-slot lock-protected table (LRU eviction, preferring non-throttled oldest entries).
 * Ring 0 (backboardd / compositor) is NEVER throttled so system UI remains insulated.
 * Lock order: sweet_gpu_lock -> gpu_hang_lock (gpu_hang_lock is a leaf lock).
 */
#define NAMI_GPU_HANG_SLOTS     32u

struct gpu_hang_entry {
	int      pid;
	char     comm[24];
	uint32_t hangs;
	uint32_t window_hangs;
	uint64_t window_start_abs;
	uint64_t last_hang_abs;
	uint64_t throttled_submits;
	uint8_t  last_ring;
	bool     throttled;
	bool     used;
};

static nami_kpi_mtx_t gpu_hang_lock;
static struct gpu_hang_entry gpu_hang_tbl[NAMI_GPU_HANG_SLOTS];
static int gpu_hang_limit = 5;          /* nami.gpu.hang_limit: 0 = track only, >0 = throttle at N hangs/window */
static int gpu_hang_window_s = 60;      /* nami.gpu.hang_window_s: window & cooldown duration in seconds */
static int gpu_hang_test_last_pid = 0;  /* nami.gpu.hang_test_pid: last synthetic test pid */
static uint64_t gpu_hang_total;         /* total attributed non-Ring-0 hangs */
static uint64_t gpu_hang_r0_total;      /* total Ring-0 hangs (never throttled) */
static uint64_t gpu_hang_throttled_total;
static uint32_t gpu_hang_throttled_active; /* atomic count of currently throttled PIDs (O(1) fast path) */

static uint64_t
gpu_hang_window_abs(void)
{
	int ws = __atomic_load_n(&gpu_hang_window_s, __ATOMIC_RELAXED);
	if (ws < 1) {
		ws = 1;
	}
	uint64_t wabs = 0;
	nanoseconds_to_absolutetime((uint64_t)ws * NSEC_PER_SEC, &wabs);
	return wabs;
}

static void
gpu_hang_record(int pid, const char *comm, unsigned ring, bool synthetic)
{
	if (ring == 0) {
		__atomic_fetch_add(&gpu_hang_r0_total, 1ULL, __ATOMIC_RELAXED);
		return;
	}
	if (pid <= 0) {
		return;
	}
	uint64_t now = mach_absolute_time();
	uint64_t win_abs = gpu_hang_window_abs();
	int limit = __atomic_load_n(&gpu_hang_limit, __ATOMIC_RELAXED);
	bool newly_throttled = false;
	uint32_t win_cnt = 0;
	char eff_comm[24];
	if (comm != NULL && comm[0] != '\0' && !(comm[0] == '?' && comm[1] == '\0')) {
		strlcpy(eff_comm, comm, sizeof(eff_comm));
	} else {
		eff_comm[0] = '\0';
		proc_name(pid, eff_comm, sizeof(eff_comm));
		if (eff_comm[0] == '\0') {
			strlcpy(eff_comm, synthetic ? "test" : "?", sizeof(eff_comm));
		}
	}

	nami_kpi_mtx_lock(gpu_hang_lock);
	__atomic_fetch_add(&gpu_hang_total, 1ULL, __ATOMIC_RELAXED);
	int slot = -1;
	int free_slot = -1;
	int evict_idle = -1;
	int evict_any = 0;
	for (uint32_t i = 0; i < NAMI_GPU_HANG_SLOTS; i++) {
		if (!gpu_hang_tbl[i].used) {
			if (free_slot < 0) {
				free_slot = (int)i;
			}
			continue;
		}
		if (gpu_hang_tbl[i].pid == pid) {
			slot = (int)i;
			break;
		}
		if (gpu_hang_tbl[i].last_hang_abs < gpu_hang_tbl[evict_any].last_hang_abs) {
			evict_any = (int)i;
		}
		if (!gpu_hang_tbl[i].throttled &&
		    (evict_idle < 0 || gpu_hang_tbl[i].last_hang_abs < gpu_hang_tbl[evict_idle].last_hang_abs)) {
			evict_idle = (int)i;
		}
	}
	if (slot < 0) {
		slot = (free_slot >= 0) ? free_slot : (evict_idle >= 0 ? evict_idle : evict_any);
		if (gpu_hang_tbl[slot].used && gpu_hang_tbl[slot].throttled &&
		    __atomic_load_n(&gpu_hang_throttled_active, __ATOMIC_RELAXED) > 0) {
			__atomic_fetch_sub(&gpu_hang_throttled_active, 1u, __ATOMIC_RELEASE);
		}
		bzero(&gpu_hang_tbl[slot], sizeof(gpu_hang_tbl[slot]));
		gpu_hang_tbl[slot].used = true;
		gpu_hang_tbl[slot].pid = pid;
		gpu_hang_tbl[slot].window_start_abs = now;
	}
	struct gpu_hang_entry *e = &gpu_hang_tbl[slot];
	if (e->last_hang_abs != 0 && (now - e->last_hang_abs) > win_abs) {
		if (e->throttled && __atomic_load_n(&gpu_hang_throttled_active, __ATOMIC_RELAXED) > 0) {
			__atomic_fetch_sub(&gpu_hang_throttled_active, 1u, __ATOMIC_RELEASE);
		}
		e->throttled = false;
		e->window_hangs = 0;
		e->window_start_abs = now;
	}
	strlcpy(e->comm, eff_comm, sizeof(e->comm));
	e->hangs++;
	e->window_hangs++;
	e->last_hang_abs = now;
	e->last_ring = (uint8_t)(ring & A6_RING_MASK);
	win_cnt = e->window_hangs;
	/* Never throttle compositor PID even if a synthetic test targets it. */
	bool is_compositor = (scangate_flag_pid > 0 && pid == scangate_flag_pid);
	if (!is_compositor && limit > 0 && e->window_hangs >= (uint32_t)limit && !e->throttled) {
		e->throttled = true;
		__atomic_fetch_add(&gpu_hang_throttled_active, 1u, __ATOMIC_RELEASE);
		newly_throttled = true;
	}
	nami_kpi_mtx_unlock(gpu_hang_lock);

	if (newly_throttled) {
		printf("NAMI GPU: throttling pid %d (%s): %u hangs in %ds window (limit %d, ring %u%s)\n",
		    pid, eff_comm, win_cnt, __atomic_load_n(&gpu_hang_window_s, __ATOMIC_RELAXED),
		    limit, ring, synthetic ? ", synthetic" : "");
	}
}

bool sweet_gpu_check_throttled(int pid, unsigned ring);
bool
sweet_gpu_check_throttled(int pid, unsigned ring)
{
	/* Ring 0 (backboardd / compositor) and kernel submits are NEVER throttled. */
	if (ring == 0 || pid <= 0 || (scangate_flag_pid > 0 && pid == scangate_flag_pid)) {
		return false;
	}
	int limit = __atomic_load_n(&gpu_hang_limit, __ATOMIC_RELAXED);
	if (limit <= 0 || __atomic_load_n(&gpu_hang_throttled_active, __ATOMIC_ACQUIRE) == 0) {
		return false;
	}
	uint64_t now = mach_absolute_time();
	uint64_t win_abs = gpu_hang_window_abs();
	bool refused = false;
	bool expired = false;
	char comm[24] = "";

	nami_kpi_mtx_lock(gpu_hang_lock);
	for (uint32_t i = 0; i < NAMI_GPU_HANG_SLOTS; i++) {
		struct gpu_hang_entry *e = &gpu_hang_tbl[i];
		if (!e->used || e->pid != pid) {
			continue;
		}
		if (e->throttled) {
			if ((now - e->last_hang_abs) > win_abs) {
				e->throttled = false;
				e->window_hangs = 0;
				if (__atomic_load_n(&gpu_hang_throttled_active, __ATOMIC_RELAXED) > 0) {
					__atomic_fetch_sub(&gpu_hang_throttled_active, 1u, __ATOMIC_RELEASE);
				}
				strlcpy(comm, e->comm, sizeof(comm));
				expired = true;
			} else {
				e->throttled_submits++;
				__atomic_fetch_add(&gpu_hang_throttled_total, 1ULL, __ATOMIC_RELAXED);
				refused = true;
			}
		}
		break;
	}
	nami_kpi_mtx_unlock(gpu_hang_lock);

	if (expired) {
		printf("NAMI GPU: unthrottled pid %d (%s): hang window expired\n", pid, comm);
	}
	return refused;
}

static int
sysctl_nami_gpu_hang_limit (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	int cur = __atomic_load_n(&gpu_hang_limit, __ATOMIC_RELAXED);
	int val = 0, changed = 0;
	int err = nami_kpi_sysctl_io_number(req, cur, sizeof(val), &val, &changed);
	if (err || !changed) {
		return err;
	}
	if (val < 0 || val > 1000) {
		return EINVAL;
	}
	__atomic_store_n(&gpu_hang_limit, val, __ATOMIC_RELEASE);
	if (val == 0) {
		nami_kpi_mtx_lock(gpu_hang_lock);
		for (uint32_t i = 0; i < NAMI_GPU_HANG_SLOTS; i++) {
			gpu_hang_tbl[i].throttled = false;
		}
		__atomic_store_n(&gpu_hang_throttled_active, 0u, __ATOMIC_RELEASE);
		nami_kpi_mtx_unlock(gpu_hang_lock);
	}
	return 0;
}

static int
sysctl_nami_gpu_hang_window_s (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	int cur = __atomic_load_n(&gpu_hang_window_s, __ATOMIC_RELAXED);
	int val = 0, changed = 0;
	int err = nami_kpi_sysctl_io_number(req, cur, sizeof(val), &val, &changed);
	if (err || !changed) {
		return err;
	}
	if (val < 1 || val > 3600) {
		return EINVAL;
	}
	__atomic_store_n(&gpu_hang_window_s, val, __ATOMIC_RELEASE);
	return 0;
}

static int
sysctl_nami_gpu_hang_test_pid (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	int cur = __atomic_load_n(&gpu_hang_test_last_pid, __ATOMIC_RELAXED);
	int val = 0, changed = 0;
	int err = nami_kpi_sysctl_io_number(req, cur, sizeof(val), &val, &changed);
	if (err || !changed) {
		return err;
	}
	if (val == -1) {
		nami_kpi_mtx_lock(gpu_hang_lock);
		bzero(gpu_hang_tbl, sizeof(gpu_hang_tbl));
		__atomic_store_n(&gpu_hang_throttled_active, 0u, __ATOMIC_RELEASE);
		nami_kpi_mtx_unlock(gpu_hang_lock);
		__atomic_store_n(&gpu_hang_test_last_pid, 0, __ATOMIC_RELAXED);
		return 0;
	}
	if (val == -2) {
		nami_kpi_mtx_lock(gpu_hang_lock);
		for (uint32_t i = 0; i < NAMI_GPU_HANG_SLOTS; i++) {
			gpu_hang_tbl[i].throttled = false;
			gpu_hang_tbl[i].window_hangs = 0;
		}
		__atomic_store_n(&gpu_hang_throttled_active, 0u, __ATOMIC_RELEASE);
		nami_kpi_mtx_unlock(gpu_hang_lock);
		return 0;
	}
	if (val <= 0) {
		return EINVAL;
	}
	__atomic_store_n(&gpu_hang_test_last_pid, val, __ATOMIC_RELAXED);
	gpu_hang_record(val, NULL, 2u, true);
	return 0;
}

static int
sysctl_nami_gpu_hang_stats (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	char buf[1024];
	uint64_t now = mach_absolute_time();
	size_t off = 0;

	nami_kpi_mtx_lock(gpu_hang_lock);
	uint32_t active = 0;
	for (uint32_t i = 0; i < NAMI_GPU_HANG_SLOTS; i++) {
		if (gpu_hang_tbl[i].used) {
			active++;
		}
	}
	int w = snprintf(buf, sizeof(buf),
	    "limit=%d window_s=%d total_hangs=%llu r0_hangs=%llu throttled_submits=%llu throttled_pids=%u entries=%u",
	    __atomic_load_n(&gpu_hang_limit, __ATOMIC_RELAXED),
	    __atomic_load_n(&gpu_hang_window_s, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&gpu_hang_total, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&gpu_hang_r0_total, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&gpu_hang_throttled_total, __ATOMIC_RELAXED),
	    __atomic_load_n(&gpu_hang_throttled_active, __ATOMIC_RELAXED),
	    active);
	if (w > 0) {
		off = (size_t)w < sizeof(buf) ? (size_t)w : (sizeof(buf) - 1);
	}
	for (uint32_t i = 0; i < NAMI_GPU_HANG_SLOTS && off + 80 < sizeof(buf); i++) {
		const struct gpu_hang_entry *e = &gpu_hang_tbl[i];
		if (!e->used) {
			continue;
		}
		uint64_t age_ns = 0;
		if (now >= e->last_hang_abs) {
			absolutetime_to_nanoseconds(now - e->last_hang_abs, &age_ns);
		}
		w = snprintf(buf + off, sizeof(buf) - off,
		    "\npid=%d comm=%s hangs=%u win=%u ring=%u throttled=%u refused=%llu age_s=%llu",
		    e->pid, e->comm, e->hangs, e->window_hangs,
		    (unsigned)e->last_ring, e->throttled ? 1u : 0u,
		    (unsigned long long)e->throttled_submits,
		    (unsigned long long)(age_ns / NSEC_PER_SEC));
		if (w > 0) {
			size_t rem = sizeof(buf) - off;
			off += (size_t)w < rem ? (size_t)w : (rem - 1);
		}
	}
	nami_kpi_mtx_unlock(gpu_hang_lock);
	return SYSCTL_OUT(req, buf, off + 1);
}

/*
 * Wait up to timeout_ns (0: look once) for a fence: 0 done, 1 timeout. A GPU that makes no progress for
 * a second is reset here (its queued work is lost; sweet_gpu_lost tells the clients).
 */
int
sweet_gpu_wait_fence_ns(uint32_t fence, uint64_t timeout_ns)
{
	/* the hang check by time, not per call: Turnip's darwin backend waits in 1 ms slices */
	static uint64_t last_check;
	uint64_t t0 = mach_absolute_time(), ns = 0, check_abs;
	nanoseconds_to_absolutetime(5000000, &check_abs);
	if (sweet_gpu_fence_done(fence)) {
		return 0;      /* 0994: already done: not traced */
	}
	SWEET_TRACE_START(SWT_GPU_WAIT, fence, timeout_ns, 0, 0);     /* 0994 */
	for (;;) {
		if (sweet_gpu_fence_done(fence)) {
			SWEET_TRACE_END(SWT_GPU_WAIT, fence, 0, gpu_ready ? a6_ring_fence_read(&gpu, A6_FENCE_RING(fence)) : 0, 0);
			return 0;
		}
		uint64_t now = mach_absolute_time();
		uint64_t prev = __atomic_load_n(&last_check, __ATOMIC_RELAXED);
		if (now - prev > check_abs && __atomic_compare_exchange_n(&last_check, &prev, now, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
			nami_kpi_mtx_lock(sweet_gpu_lock);
			if (!a6_fence_done(&gpu, fence) && gpu_hung_locked(1000)) {
				gpu_recover_locked("v2 fence wait");
			}
			nami_kpi_mtx_unlock(sweet_gpu_lock);
		}
		absolutetime_to_nanoseconds(now - t0, &ns);
		if (ns >= timeout_ns) {
			int r = sweet_gpu_fence_done(fence) ? 0 : 1;
			SWEET_TRACE_END(SWT_GPU_WAIT, fence, r, gpu_ready ? a6_ring_fence_read(&gpu, A6_FENCE_RING(fence)) : 0, 0);     /* 0994 */
			return r;
		}
		if (gpu_irq_on) {
			/* 0999: asleep until the GPU interrupt, the timeout, or the next look (hang check, lost interrupt) */
			uint64_t left_abs, left_ns = timeout_ns - ns, dl = now + gpu_irq_slice_abs;
			nanoseconds_to_absolutetime(left_ns < NSEC_PER_SEC ? left_ns : NSEC_PER_SEC, &left_abs);
			if (now + left_abs < dl) {
				dl = now + left_abs;
			}
			(void)assert_wait_deadline((event_t)&gpu_irq_chan, THREAD_UNINT, dl);
			if (sweet_gpu_fence_done(fence) || !gpu_irq_on) {
				nami_kpi_clear_wait(current_thread(), THREAD_AWAKENED);  /* landed before the wait was armed */
				continue;
			}
			gpu_irq_sleeps++;
			if (thread_block(THREAD_CONTINUE_NULL) == THREAD_TIMED_OUT && sweet_gpu_fence_done(fence)) {
				gpu_irq_late++;
				if (gpu_irqs == 0 && gpu_irq_late >= 64) {
					a6_log("gpu irq: 64 fences landed and no interrupt came: back to polling\n");
					(void)gpu_irq_set(false, "no interrupts");
				}
			}
			continue;
		}
		gpu_irq_polls++;
		nami_kpi_delay_us(20);
	}
}

/*
 * Did a reset since *epoch lose work of a client whose last fence is last_fence? Moves *epoch to now.
 * (Fences are global and in submission order: the client lost work if its last one was in a lost range.)
 */
bool
sweet_gpu_lost(uint64_t *epoch, uint32_t last_fence)
{
	bool hit = false;
	unsigned r = A6_FENCE_RING(last_fence);
	uint32_t seq = A6_FENCE_SEQ(last_fence);
	nami_kpi_mtx_lock(sweet_gpu_lock);
	if (recoveries - *epoch > LOST_RING) {
		*epoch = recoveries - LOST_RING;
	}
	for (; *epoch < recoveries; (*epoch)++) {
		uint32_t lo = lost[*epoch % LOST_RING].lo[r], hi = lost[*epoch % LOST_RING].hi[r];
		if (last_fence && A6_FENCE_DIFF(seq, lo) > 0 && A6_FENCE_DIFF(hi, seq) >= 0) {
			hit = true;
		}
	}
	nami_kpi_mtx_unlock(sweet_gpu_lock);
	return hit;
}

/*
 * 0941: sweet_gpu_lost for the render server (backboardd, SpringBoard). A reset caused by another process's job
 * also throws away the frames the compositor had queued behind it; telling Turnip so loses its device for good
 * (r18e: backboardd's screen froze with the camera running). The compositor redraws its next frame anyway, so a
 * reset whose hung job was not its own is not reported to it (logged, *spared counts them). sweetgpuspare=0: as
 * sweet_gpu_lost.
 */
bool
sweet_gpu_lost_spare(uint64_t *epoch, uint32_t last_fence, int self_pid, uint32_t *spared)
{
	static int spare = -1;
	if (spare < 0 && !PE_parse_boot_argn("sweetgpuspare", &spare, sizeof(spare))) {
		spare = 1;
	}
	bool hit = false;
	unsigned r = A6_FENCE_RING(last_fence);
	uint32_t seq = A6_FENCE_SEQ(last_fence);
	nami_kpi_mtx_lock(sweet_gpu_lock);
	if (recoveries - *epoch > LOST_RING) {
		*epoch = recoveries - LOST_RING;
	}
	for (; *epoch < recoveries; (*epoch)++) {
		uint32_t lo = lost[*epoch % LOST_RING].lo[r], hi = lost[*epoch % LOST_RING].hi[r];
		int culprit = lost[*epoch % LOST_RING].culprit;
		if (last_fence && A6_FENCE_DIFF(seq, lo) > 0 && A6_FENCE_DIFF(hi, seq) >= 0) {
			if (spare && culprit >= 0 && culprit != self_pid) {
				(*spared)++;
				a6_log("reset by pid %d's job: pid %d's queued work (fence 0x%x) lost, not reported to it\n", culprit,
				    self_pid, last_fence);
			} else {
				hit = true;
			}
		}
	}
	nami_kpi_mtx_unlock(sweet_gpu_lock);
	return hit;
}

uint64_t
sweet_gpu_recoveries(void)
{
	return __atomic_load_n(&recoveries, __ATOMIC_RELAXED);
}

uint64_t sweet_gpu_suspends(void);
uint64_t
sweet_gpu_suspends(void)
{
	return (uint64_t)__atomic_load_n(&gpu_slumber_cnt, __ATOMIC_RELAXED) +
	    __atomic_load_n(&recoveries, __ATOMIC_RELAXED);
}

uint64_t
sweet_gpu_timestamp(void)
{
	if (!__atomic_load_n(&gpu_ready, __ATOMIC_ACQUIRE)) {
		return 0;
	}
	/* GPU-48 B2: lock-free reader acquisition against GPU_TS_BLOCKED. Disabling local interrupts across
	 * the 3-4 MMIO reads guarantees gpu_ts_block_locked() drains in <1 us with zero sweet_gpu_lock contention. */
	boolean_t ie = ml_set_interrupts_enabled(FALSE);
	uint32_t st = __atomic_load_n(&gpu_ts_gate, __ATOMIC_ACQUIRE);
	for (;;) {
		if (st & GPU_TS_BLOCKED) {
			ml_set_interrupts_enabled(ie);
			return 0;
		}
		if (__atomic_compare_exchange_n(&gpu_ts_gate, &st, st + 1u, false,
		    __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
			break;
		}
	}
	uint64_t ts = a6_timestamp(&gpu);
	__atomic_fetch_sub(&gpu_ts_gate, 1u, __ATOMIC_RELEASE);
	ml_set_interrupts_enabled(ie);
	return ts;
}

/*
 * redfin 1159: kern.sweet_gpustats (default 0: no thread, no property, as before). 1: a thread publishes Apple's
 * IOAccelerator "PerformanceStatistics" dictionary on the SweetAccelerator service once a second (the key Instruments'
 * GPU track, DTServiceHub graphics/sysmontap, IOAccelMemoryInfo and the Metal HUD read). Utilization = the CP's
 * per-submit stamp ticks (start..end of each finished submit, 19.2 MHz, summed in dcvs_cp_busy by gpu_stats_locked)
 * over the window's wall time, 0..100: the time the GPU was executing work (queue wait excluded). Renderer and Tiler =
 * Device (no per-stage counters). Memory: the GPU pool (in use / total). recoveryCount: GPU resets. 0 again: the
 * thread idles and the property is removed. The dictionary is built in the thread, never in interrupt context.
 */
static int gpustats_on;
static bool gpustats_thread_up;
static int gpustats_chan;

static void
gpustats_thread(void *arg, wait_result_t wr)
{
#pragma unused(arg, wr)
	uint64_t last_abs = 0, last_cp = 0;
	bool published = false;
	for (;;) {
		if (!gpustats_on) {
			if (published) {
				nami_gpu_accel_gpustats(0, 0, 0, 0, 0, 0, 0);
				published = false;
			}
			last_abs = 0;
			assert_wait((event_t)&gpustats_chan, THREAD_UNINT);
			if (!gpustats_on) {
				thread_block(THREAD_CONTINUE_NULL);
			} else {
				nami_kpi_clear_wait(current_thread(), THREAD_AWAKENED);
			}
			continue;
		}
		uint64_t cp = last_cp, now;
		if (gpu_ready) {
			nami_kpi_mtx_lock(sweet_gpu_lock);
			gpu_stats_locked();     /* drain the finished submits' stamps */
			cp = dcvs_cp_busy;
			nami_kpi_mtx_unlock(sweet_gpu_lock);
		}
		now = mach_absolute_time();
		if (last_abs != 0) {
			uint64_t ns = 0, ticks, pct;
			absolutetime_to_nanoseconds(now - last_abs, &ns);
			ticks = ns * 192 / 10000;       /* 19.2 MHz */
			pct = ticks ? (cp - last_cp) * 100 / ticks : 0;
			if (pct > 100) {
				pct = 100;
			}
			uint64_t avail = sweet_gpu_pool_avail();
			nami_gpu_accel_gpustats(1, (uint32_t)pct, (uint32_t)pct, (uint32_t)pct, gpool_used, gpool_used + avail,
			    recoveries);
			published = true;
		}
		last_abs = now;
		last_cp = cp;
		(void)assert_wait_timeout((event_t)&gpustats_chan, THREAD_UNINT, 1000, NSEC_PER_MSEC);
		thread_block(THREAD_CONTINUE_NULL);
	}
}

static int
sysctl_sweet_gpustats (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, gpustats_on, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > 1) {
		return EINVAL;
	}
	if (value && !gpustats_thread_up) {
		thread_t th;
		if (kernel_thread_start(gpustats_thread, NULL, &th) != KERN_SUCCESS) {
			return ENOMEM;
		}
		thread_deallocate(th);
		gpustats_thread_up = true;
	}
	gpustats_on = value;
	thread_wakeup((event_t)&gpustats_chan);
	printf("SWEET GPU 1159: gpustats %d (PerformanceStatistics %s)\n", value, value ? "published every 1 s" : "removed");
	return 0;
}

#include "nami_startup.h"
#if CONFIG_NAMI_BRINGUP_DEBUG
#include "nami_poke.h"
#endif

static const struct nami_gpu_surface_ops sweet_gpu_surf_ops = {
	NAMI_OPS_INIT(NAMI_GPU_SURFACE_OPS_ABI_VERSION, struct nami_gpu_surface_ops),
	.fence_done    = sweet_gpu_fence_done,
	.wait_fence_ns = sweet_gpu_wait_fence_ns,
	.submit_ring   = sweet_gpu_submit_ring,
	.pool_alloc    = sweet_gpu_pool_alloc,
	.prewake       = sweet_gpu_prewake,
};

static uint32_t
sweet_gpu_last_fence(int pid)
{
	return pid < 0 ? sweet_gpu_fence_submitted() : sweet_gpu_fence_of(pid);
}

static void
sweet_gpu_frame_stats(struct nami_gpu_scanout_stats *out, uint32_t groups)
{
	bzero(out, sizeof(*out));
	if (groups & NAMI_GPU_STATS_LATENCY) {
		sweet_gpu_present_landed(&out->latency_abs, &out->latency_n);
		sweet_gpu_present_visible(&out->visible_abs, &out->visible_n);
	}
	if (groups & NAMI_GPU_STATS_COMPOSITE) {
		sweet_gpu_layers_stats(&out->comp_landed, &out->comp_gpu_us, &out->comp_land_us, &out->comp_flip_wait,
		    &out->comp_slot_busy, &out->comp_third_buffer);
	}
}

static const struct nami_gpu_scanout_ops sweet_gpu_scanout_ops = {
	NAMI_OPS_INIT(NAMI_GPU_SCANOUT_OPS_ABI_VERSION, struct nami_gpu_scanout_ops),
	.ready               = sweet_gpu_ready,
	.surface_find        = sweet_gpu_surface_slot,
	.surface_import      = sweet_gpu_map_surface,
	.surface_drop        = sweet_gpu_drop_surface,
	.present             = sweet_gpu_present,
	.composite           = sweet_gpu_composite,
	.flip_ready          = sweet_gpu_flip_poll,
	.poll                = sweet_gpu_present_poll,
	.busy                = sweet_gpu_present_busy,
	.frame_stats         = sweet_gpu_frame_stats,
	.last_fence          = sweet_gpu_last_fence,
	.wait_fence_soft     = sweet_gpu_fence_wait_soft,
	.frame_shown         = sweet_gpu_scan_word,
	.front_address       = sweet_gpu_front_address,
	.is_scanout_address  = sweet_gpu_is_fb_pa,
	.flip_count          = sweet_gpu_flip_count,
	.show_front          = show_front,
	.cpu_target          = sweet_gpu_cpu_target,
	.cpu_show            = sweet_gpu_cpu_flip,
	.stats_publish       = sweet_gpu_stats_flush,
};

static uint32_t
sweet_gpu_pool_flags(void)
{
	uint32_t fl = 0;
	if (sweet_mtl_drainall != 0) {
		fl |= NAMI_GPU_POOL_FLAG_DRAINALL;
	}
	if (sweet_gpu_pool_log != 0) {
		fl |= NAMI_GPU_POOL_FLAG_LOG;
	}
	return fl;
}

static const struct nami_gpu_accel_ops sweet_gpu_accel_ops = {
	NAMI_OPS_INIT(NAMI_GPU_ACCEL_OPS_ABI_VERSION, struct nami_gpu_accel_ops),
	.window_alloc           = sweet_gpu_window_alloc,
	.window_free            = sweet_gpu_window_free,
	.map_at_prot            = sweet_gpu_map_at_prot,
	.unmap_at               = sweet_gpu_unmap_at,
	.submit_v2              = sweet_gpu_submit_v2,
	.submit_ring_for        = sweet_gpu_submit_ring_for,
	.check_throttled        = sweet_gpu_check_throttled,
	.ibmax                  = sweet_gpu_ibmax,
	.event_signal_on_fence  = sweet_gpu_event_signal_on_fence,
	.event_drain_done       = sweet_gpu_event_drain_done,
	.lost                   = sweet_gpu_lost,
	.lost_spare             = sweet_gpu_lost_spare,
	.recoveries             = sweet_gpu_recoveries,
	.suspends               = sweet_gpu_suspends,
	.timestamp              = sweet_gpu_timestamp,
	.pool_alloc_owned_quiet = sweet_gpu_pool_alloc_owned_quiet,
	.pool_alloc_sg          = sweet_gpu_pool_alloc_sg,
	.pool_free_sg           = sweet_gpu_pool_free_sg,
	.pool_avail             = sweet_gpu_pool_avail,
	.pool_largest           = sweet_gpu_pool_largest,
	.pool_limits            = sweet_gpu_pool_limits,
	.pool_flags             = sweet_gpu_pool_flags,
	.get_device_info        = a6_get_device_info,
};

static const struct nami_gpu_pm_ops sweet_gpu_pm_ops = {
	NAMI_OPS_INIT(NAMI_GPU_PM_OPS_ABI_VERSION, struct nami_gpu_pm_ops),
	.bus_pm_tick = sweet_gpu_bus_pm_tick,
	.dcvs_boost  = sweet_gpu_dcvs_boost,
	.level_cap   = sweet_gpu_level_cap,
	.pool_free   = sweet_gpu_pool_free,
};

static void
sweet_gpu_register_sysctls(void)
{
	(void)nami_kpi_sysctl_add_proc("gpu", "dcvs", NAMI_SYSCTL_RW, "I", NULL, 0, sysctl_sweet_gpu_dcvs, "SWEET GPU: DCVS (0 fixed level, 1 on, +2 no touch boost, +4 no SwapEnd boost)");
	(void)nami_kpi_sysctl_add_proc("gpu", "dcvs_floor", NAMI_SYSCTL_RW, "I", NULL, 0, sysctl_sweet_gpu_dcvs_floor, "SWEET GPU: DCVS floor, MHz (lowest level at or above)");
	(void)nami_kpi_sysctl_add_proc("gpu", "dcvs_boost_ms", NAMI_SYSCTL_RW, "I", NULL, 0, sysctl_sweet_gpu_dcvs_boost_ms, "SWEET GPU: DCVS touch/SwapEnd boost at the top, ms (0 none)");
	(void)nami_kpi_sysctl_add_int("gpu", "dcvs_adapt", NAMI_SYSCTL_RW, &dcvs_adapt, "SWEET GPU: GPU-57 workload-adaptive DCVS (1=wake on submit from idle + scale on job duration/contention, 0=legacy)");
	(void)nami_kpi_sysctl_add_proc("gpu", "bus_idle_gate", NAMI_SYSCTL_RW, "I", NULL, 0, sysctl_nami_gpu_bus_idle_gate, "GPU-54 G4.4: gate MC0/SH0 bus vote to low after bus_idle_ms while display on (0=always top, 1=idle gate)");
	(void)nami_kpi_sysctl_add_proc("gpu", "bus_idle_ms", NAMI_SYSCTL_RW, "I", NULL, 0, sysctl_nami_gpu_bus_idle_ms, "GPU-54 G4.4: GPU idle ms before display-on MC0/SH0 bus vote drop (20..10000, default 200)");
	(void)nami_kpi_sysctl_add_proc("gpu", "bus_stats", NAMI_SYSCTL_RD, "A", NULL, 0, sysctl_nami_gpu_bus_stats, "GPU-54 G4.4: DDR/NoC bus-vote state, transitions, idle-drops, and wake-raises");
	(void)nami_kpi_sysctl_add_proc("gpu", "clpc_hint", NAMI_SYSCTL_RW, "I", NULL, 0, sysctl_nami_gpu_clpc_hint, "GPU-54 G4.4: report bounded GPU active bursts (>1 frame) to cpufreq/CLPC (0=off, 1=on)");
	(void)nami_kpi_sysctl_add_proc("gpu", "clpc_stats", NAMI_SYSCTL_RD, "A", NULL, 0, sysctl_nami_gpu_clpc_stats, "GPU-54 G4.4: bounded GPU burst CLPC/L3 hint telemetry");
	(void)nami_kpi_sysctl_add_proc("gpu", "off_level", NAMI_SYSCTL_RW, "I", NULL, 0, sysctl_sweet_gpu_off_level, "SWEET GPU: screen-off min OPP level (default 1 = 275 MHz LOW_SVS; 0 = display-on policy)");
	(void)nami_kpi_sysctl_add_proc("gpu", "mhz", NAMI_SYSCTL_RD, "I", NULL, 0, sysctl_sweet_gpu_mhz, "SWEET GPU: level voted now, MHz (1043: the sweetgpufreq level from boot, DCVS's level while it runs)");
	(void)nami_kpi_sysctl_add_proc("gpu", "chip_info", NAMI_SYSCTL_RD, "A", NULL, 0, sysctl_sweet_gpu_chip_info, "SYS-16: detected Adreno A6xx catalog entry, firmware, OPPs, and FB alias");
	(void)nami_kpi_sysctl_add_proc("gpu", "hwcg", NAMI_SYSCTL_RW, "I", NULL, 0, sysctl_sweet_gpu_hwcg, "SWEET GPU (GPU-39): Adreno 620 RBBM_CLOCK_CNTL* hardware clock gating (1=on, 0=off)");
	(void)nami_kpi_sysctl_add_proc("gpu", "protect", NAMI_SYSCTL_RW, "I", NULL, 0, sysctl_sweet_gpu_protect, "SWEET GPU (GPU-39): Adreno 650-family CP_PROTECT register access protection (1=on, 0=off)");
	(void)nami_kpi_sysctl_add_proc("gpu", "priority_rings", NAMI_SYSCTL_RW, "I", NULL, 0, sysctl_nami_gpu_priority_rings, "NamiOS GPU (GPU-54): active priority rings (1=single, 2=legacy 2-ring, 4=4-ring priority [default])");
	(void)nami_kpi_sysctl_add_proc("gpu", "preempt", NAMI_SYSCTL_RW, "I", NULL, 0, sysctl_sweet_gpu_preempt, "NamiOS GPU (GPU-13/GPU-54): A620 hardware preemption (0=off/single-ring, 1=L0/yield, 2=L1+GMEM, 3=L2+GMEM, 4=L1 no-GMEM)");
	(void)nami_kpi_sysctl_add_proc("gpu", "preempt_stats", NAMI_SYSCTL_RD, "A", NULL, 0, sysctl_sweet_gpu_preempt_stats, "NamiOS GPU (GPU-13/GPU-54): A620 4-ring preemption counters");
	(void)nami_kpi_sysctl_add_proc("gpu", "tlb", NAMI_SYSCTL_RW, "I", NULL, 0, sysctl_sweet_gpu_tlb, "SWEET GPU: TLB maintenance (0 full flush, 1 per-page/skip, 2 unmap, 3 map)");
	(void)nami_kpi_sysctl_add_proc("gpu", "defer_pbind", NAMI_SYSCTL_RW, "I", NULL, 0, sysctl_nami_defer_pbind, "GPU-36: bind hakios.metal.defer to P-cluster (CPU6/7)");
	(void)nami_kpi_sysctl_add_proc("gpu", "ui_pbind", NAMI_SYSCTL_RW, "I", NULL, 0, sysctl_sweet_ui_pbind, "GPU-39: AMP P-cluster bind mask (1=display 2=rs 4=soft 8=appmain 16=waiter)");
	(void)nami_kpi_sysctl_add_proc("gpu", "cap_mb", NAMI_SYSCTL_RW, "I", (void *)1, 0, sysctl_sweet_gpu_cap_mb, "SWEET GPU: v2 GPU-pool MB per non-system client (0 = no cap; boot sweetgpucap, 256)");
	(void)nami_kpi_sysctl_add_proc("gpu", "reserve_mb", NAMI_SYSCTL_RW, "I", NULL, 0, sysctl_sweet_gpu_cap_mb, "SWEET GPU: v2 GPU-pool MB kept for backboardd/SpringBoard (boot sweetgpureserve, 160)");
	(void)nami_kpi_sysctl_add_proc("gpu", "pool_fit", NAMI_SYSCTL_RW, "I", NULL, 0, sysctl_sweet_gpu_pool_fit, "SWEET GPU: pool allocation 0 first fit, 1 best fit (default; boot sweetgpufit)");
	(void)nami_kpi_sysctl_add_proc("gpu", "pool_dump", NAMI_SYSCTL_RW, "I", NULL, 0, sysctl_sweet_gpu_pool_dump, "SWEET GPU: write 1 = GPU pool state and per-client use into the klog (1097)");
	(void)nami_kpi_sysctl_add_proc("gpu", "pool_info", NAMI_SYSCTL_RD, "A", NULL, 0, sysctl_sweet_gpu_pool_info, "SWEET GPU: pool state (1097)");
	(void)nami_kpi_sysctl_add_proc("gpu", "pool_ranges", NAMI_SYSCTL_RD, "A", NULL, 0, sysctl_sweet_gpu_pool_ranges, "SYS-16: dynamic GPU pool physical RAM ranges discovered from FDT");
	(void)nami_kpi_sysctl_add_proc("gpu", "pool_avail_mb", NAMI_SYSCTL_RD, "I", NULL, 0, sysctl_sweet_gpu_pool_avail_mb, "SWEET GPU: free GPU pool in MB (GPU-16)");
	(void)nami_kpi_sysctl_add_proc("gpu", "pool_v2", NAMI_SYSCTL_RW, "I", NULL, 0, sysctl_sweet_gpu_pool_v2, "SWEET GPU: pool allocator, 1 size-class placement + background zeroing (1315), 0 free list + bzero");
	(void)nami_kpi_sysctl_add_proc("gpu", "pool_zero", NAMI_SYSCTL_RD, "A", NULL, 0, sysctl_sweet_gpu_pool_zero, "SWEET GPU: v2 pool state and zeroing counters (1315)");
	(void)nami_kpi_sysctl_add_uint("gpu", "pool_drainall", NAMI_SYSCTL_RW, &sweet_mtl_drainall, "SWEET GPU: a refused v2 allocation takes back every client's reuse cache first (1097, default 1)");
	(void)nami_kpi_sysctl_add_int("gpu", "pool_log", NAMI_SYSCTL_RW, &sweet_gpu_pool_log, "SWEET GPU: log 32 MB pool boundary crossings and v2 holds (0=quiet, 1=verbose)");
	(void)nami_kpi_sysctl_add_proc("gpu", "reclaim_stats", NAMI_SYSCTL_RD, "A", NULL, 0, sysctl_nami_gpu_reclaim_stats, "NamiOS GPU: GPU-54 G4.2 idle Volatile BO reclaim counters");
	(void)nami_kpi_sysctl_add_proc("gpu", "reclaim_trigger", NAMI_SYSCTL_RW, "I", NULL, 0, sysctl_nami_gpu_reclaim_trigger, "NamiOS GPU: GPU-54 G4.2 write 1 = reclaim idle Volatile BOs, 2 = + drain reuse caches");
	(void)nami_kpi_sysctl_add_proc("gpu", "bigmap", NAMI_SYSCTL_RW, "I", &sweet_gpu_bigmap, 0, sysctl_sweet_gpu_tlbva, "SWEET GPU: v2 maps with 2 MB blocks / 64 KB contiguous groups (1316, default 1; 0 4K only)");
	(void)nami_kpi_sysctl_add_proc("gpu", "tlbva", NAMI_SYSCTL_RW, "I", &tlbva_mode, 0, sysctl_sweet_gpu_tlbva, "SWEET GPU: v2 map/unmap per-VA TLB invalidates, CPRE off (1316, default 1; 0 kern.sweet_gpu_tlb)");
	(void)nami_kpi_sysctl_add_proc("gpu", "llcc", NAMI_SYSCTL_RW, "I", NULL, 0, sysctl_sweet_gpu_llcc, "SWEET GPU: LLCC slices GPU 12 + GPUHTW 11, GBIF SCID, system-cache attribute for new v2 maps (1317, default 1)");
	(void)nami_kpi_sysctl_add_proc("gpu", "llcc_info", NAMI_SYSCTL_RD, "A", NULL, 0, sysctl_sweet_gpu_llcc_info, "SWEET GPU: 1317 LLCC state");
	(void)nami_kpi_sysctl_add_int("gpu", "wake_fast", NAMI_SYSCTL_RW, &a6_wake_fast, "SWEET GPU: a slumber wake skips the waits that only ever time out (GPU-32, default 1)");
	(void)nami_kpi_sysctl_add_proc("gpu", "slumber", NAMI_SYSCTL_RW, "I", NULL, 0, sysctl_sweet_gpu_slumber, "SWEET GPU: 1623 Adreno 620 GMU slumber + GX/CX collapse on screen-off (0=off, 1=on)");
	(void)nami_kpi_sysctl_add_proc("gpu", "slumber_stats", NAMI_SYSCTL_RD, "A", NULL, 0, sysctl_sweet_gpu_slumber_stats, "SWEET GPU: 1623 GMU slumber telemetry");
	(void)nami_kpi_sysctl_add_int("gpu", "prewake", NAMI_SYSCTL_RW, &gpu_prewake_cfg, "SWEET GPU: GPU-07 wake the GMU on a key/touch down while the display is off (1, default) or on the first frame (0)");
	(void)nami_kpi_sysctl_add_proc("gpu", "tlbva_stats", NAMI_SYSCTL_RD, "A", NULL, 0, sysctl_sweet_gpu_tlbva_stats, "SWEET GPU: 1316 mapping / TLB counters");
	(void)nami_kpi_sysctl_add_int("display", "scangate_flag", NAMI_SYSCTL_RW, &sweet_scangate_flag, "SWEET SCANOUT: gate only display-writing submits of processes that flag them (1104, default 1)");
	(void)nami_kpi_sysctl_add_int("display", "present_gate", NAMI_SYSCTL_RW, &sweet_present_gate, "SWEET GPU: max backboardd display submits in flight on 2D present path (1325, default 1)");
	(void)nami_kpi_sysctl_add_int("display", "app_gpu_gate", NAMI_SYSCTL_RW, &sweet_app_gpu_gate, "SWEET GPU: non-backboardd app submit gate (1326: 0 off, 1 depth-1, 2 depth-2, 3 adaptive)");
	(void)nami_kpi_sysctl_add_int("gpu", "bg_gpu_pace_ms", NAMI_SYSCTL_RW, &sweet_bg_gpu_pace_ms, "SWEET GPU: GPU-07/GPU-22 min ms between background-renderer (poster/widget) submits while backboardd is drawing (0 off)");
	(void)nami_kpi_sysctl_add_int("gpu", "bg_gpu_yield", NAMI_SYSCTL_RW, &sweet_bg_gpu_yield, "SWEET GPU: GPU-22/GPU-25 bg poster/widget yield (1=wait active bb frame <=25ms, 2=defer during touch/anim <=500ms)");
	(void)nami_kpi_sysctl_add_int("gpu", "bg_gpu_calm_ms", NAMI_SYSCTL_RW, &sweet_bg_gpu_calm_ms, "SWEET GPU: GPU-42 sweet_bg_gpu_pace_ms while nobody swipes (-1: always sweet_bg_gpu_pace_ms, as before)");
	(void)nami_kpi_sysctl_add_int("gpu", "bg_gpu_swipe_ms", NAMI_SYSCTL_RW, &sweet_bg_gpu_swipe_ms, "SWEET GPU: GPU-42 ms after a finger last moved that still count as a swipe");
	(void)nami_kpi_sysctl_add_int("gpu", "bg_poster_pace_ms", NAMI_SYSCTL_RW, &sweet_bg_poster_pace_ms, "SWEET GPU: GPU-57 min ms between poster submits with preempt>=2 (0=yield+depth1 only, -1=legacy bg_gpu_pace_ms+defer)");
	(void)nami_kpi_sysctl_add_proc("gpu", "bg_gpu_pace_stats", NAMI_SYSCTL_RD, "A", NULL, 0, sysctl_sweet_bg_gpu_pace_stats, "SWEET GPU: GPU-07 background renderer pacing counters");
	(void)nami_kpi_sysctl_add_proc("gpu", "ibmax", NAMI_SYSCTL_RW, "I", NULL, 0, sysctl_sweet_gpu_ibmax, "SWEET GPU: IBs per v2 submit (1..128, default 16)");
	(void)nami_kpi_sysctl_add_proc("gpu", "event_stats", NAMI_SYSCTL_RD, "A", NULL, 0, sysctl_nami_gpu_event_stats, "NamiOS GPU: GPU-54 cross-process shared event fence signal counters");
	(void)nami_kpi_sysctl_add_proc("gpu", "hang_limit", NAMI_SYSCTL_RW, "I", NULL, 0, sysctl_nami_gpu_hang_limit, "NamiOS GPU: GPU-54 G4.3 non-Ring-0 hang limit per window before throttling (0=track only, default 5)");
	(void)nami_kpi_sysctl_add_proc("gpu", "hang_window_s", NAMI_SYSCTL_RW, "I", NULL, 0, sysctl_nami_gpu_hang_window_s, "NamiOS GPU: GPU-54 G4.3 per-PID hang attribution window & cooldown in seconds (default 60)");
	(void)nami_kpi_sysctl_add_proc("gpu", "hang_test_pid", NAMI_SYSCTL_RW, "I", NULL, 0, sysctl_nami_gpu_hang_test_pid, "NamiOS GPU: GPU-54 G4.3 test knob (pid>0 records synthetic Ring 2 hang; -1 clears table; -2 unthrottles all)");
	(void)nami_kpi_sysctl_add_proc("gpu", "hang_stats", NAMI_SYSCTL_RD, "A", NULL, 0, sysctl_nami_gpu_hang_stats, "NamiOS GPU: GPU-54 G4.3 per-PID GPU hang attribution and throttling stats");
	(void)nami_kpi_sysctl_add_proc("gpu", "gpustats", NAMI_SYSCTL_RW, "I", NULL, 0, sysctl_sweet_gpustats, "SWEET GPU: publish IOAccelerator PerformanceStatistics every 1 s (1159)");
	nami_gpu_perf_register_sysctls();
}

static void
sweet_gpu_early_init(void)
{
	sweet_gpu_lock = nami_kpi_mtx_alloc("sweet_gpu");
	gpu_event_lock = nami_kpi_mtx_alloc("sweet_gpu_event");
	gpu_bus_lock = nami_kpi_mtx_alloc("sweet_gpu_bus");
	sweet_gpool_lock = nami_kpi_mtx_alloc("sweet_gpool_mgr");
	gpu_hang_lock = nami_kpi_mtx_alloc("sweet_gpu_hang");
	sweet_gbud_init_locks();
	sweet_gpu_register_sysctls();
}
NAMI_STARTUP_ENTRY(NAMI_PHASE_BUS, "gpu_locks", sweet_gpu_early_init);

static void
sweet_gpu_startup(void)
{
	nami_gpu_pm_register(&sweet_gpu_pm_ops);        /* pool_free first: registering pool_alloc wakes its waiters */
	nami_gpu_surface_register(&sweet_gpu_surf_ops);
	nami_gpu_scanout_register(&sweet_gpu_scanout_ops);
	nami_gpu_accel_register(&sweet_gpu_accel_ops);
#if CONFIG_NAMI_BRINGUP_DEBUG
	nami_poke_register_p_cmd("gpuirq", sweet_gpu_irq_cmd);
#endif
	sweet_gpu_init();
}
NAMI_STARTUP_ENTRY(NAMI_PHASE_GRAPHICS, "gpu", sweet_gpu_startup);

#endif
