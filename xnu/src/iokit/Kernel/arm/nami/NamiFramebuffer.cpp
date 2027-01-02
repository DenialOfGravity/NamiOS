/*
 * Built-in IOMobileFramebuffer for SWEET: the ABL's continuous-splash
 * framebuffer (1080x2400 a8r8g8b8 in RAM, the panel scans it out by
 * itself) as the main display, driven by CoreAnimation's CPU renderer.
 *
 * IOMobileFramebuffer.framework (iOS 16.7) counts /arm-io children with
 * device_type "display-subsystem", waits for that many services matching
 * IOServiceMatching("IOMobileFramebuffer"), opens each with type 0 and
 * reads canvas-width/canvas-height from the service's provider. The class
 * here (AppleCLCD, an IOMobileFramebuffer) matches the /arm-io/disp0 nub.
 *
 * User client selectors used by CoreAnimation:
 *   3  GetLayerDefaultSurface [layer, ?] -> [IOSurface port name]
 *   4  SwapBegin -> [swap id]
 *   5  SwapEnd, struct 0x46c: +0x50 swap id, +0x54 IOSurface id per layer
 *      (4 layers), +0x64 rect a / +0xc4 rect b per layer (int x,y,w,h),
 *      +0x104 enabled layer mask
 *   6  SwapWait, 7 GetID, 8 GetDisplaySize -> [w, h],
 *   12 RequestPowerChange [state]: 0 = display off (backboardd, power
 *      button / auto-lock), else on. Off fades the panel out over a few
 *      vsyncs (halving each pixel) and keeps it black until on again;
 *      the panel itself stays powered (AMOLED black pixels are off).
 *   18 IsMainDisplay,
 *   28 GetDotPitch, 72 Enable/DisableNotifications [func, refcon, type, 0]
 * Everything else is accepted and logged once.
 *
 * SwapEnd copies the enabled layers' surfaces into the panel memory (no
 * scaling, CPU copy). Vsync (notification type 5) is a 60 Hz timer that
 * sends (count, mach_absolute_time, period) as 32-bit halves to clients that
 * enabled it, through the port they registered (IOConnectSetNotificationPort).
 *
 * The panel memory itself is published as an IOSurface and returned as the
 * default framebuffer surface. The kernel text console keeps drawing over
 * the GUI by default: boot-arg sweetfb_noconsole=1 stops drawing it from
 * the first swap on (it still reaches the persistent log; panics draw).
 */
#include "NamiSurface.h"
#include "nami_surface.h"
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOSharedDataQueue.h>
#ifndef kIOTimeOptionsSweetCritical
#define kIOTimeOptionsSweetCritical 0
#endif
#include "NamiDisplayMask.h"
#include "NamiTrace.h"     /* 0994 */
#include "../hid/SweetMotion.h"
#include "nami_stall.h"      /* 1311 */
#include "nami_display.h"
#include <pexpert/arm64/nami_board.h>
#include "nami_fdt.h"
#include "nami_iommu.h"
#include "nami_cpufreq.h"
#include <sys/sysctl.h>
#include "nami_sysctl.h"

static inline nami_iommu_domain_t *
mdp_iommu_dom(void)
{
	return nami_iommu_find(NAMI_IOMMU_DOMAIN_DISPLAY);
}

#include "nami_runtime.h"

extern "C" {
int sweet_fb_early_retire;              /* 1035: nami.display.fb_early_retire */
int sweet_scan_adapt = 1;               /* 1321: nami.display.scan_adapt */
void flush_dcache64(addr64_t addr, unsigned count, int phys);
/* display_fit_* via nami_runtime.h */
}
#include "nami_kpi.h"
#include "nami_gpu.h"

/* The GPU driver's scanout services (nami_gpu.h). No GPU driver: not ready, nothing queued, the CPU draws. */
#define FBGPU(member, call, none) \
	const struct nami_gpu_scanout_ops *g = nami_gpu_scanout(); \
	return g != NULL && g->member != NULL ? g->call : (none)
#define FBGPU_VOID(member, call) \
	const struct nami_gpu_scanout_ops *g = nami_gpu_scanout(); \
	if (g != NULL && g->member != NULL) { \
		g->call; \
	}

static bool fbgpu_ready(void) { FBGPU(ready, ready(), false); }
static int fbgpu_surface_find(uint64_t key) { FBGPU(surface_find, surface_find(key), -1); }
static int
fbgpu_surface_import(uint64_t key, const uint64_t *pages, uint32_t npages, uint32_t page_size, uint32_t flags)
{
	FBGPU(surface_import, surface_import(key, pages, npages, page_size, flags), -1);
}
static void fbgpu_surface_drop(uint64_t key) { FBGPU_VOID(surface_drop, surface_drop(key)); }
static int
fbgpu_present(const struct nami_gpu_frame *frame, struct nami_gpu_rect *placed)
{
	FBGPU(present, present(frame, placed), -1);
}
static int fbgpu_composite(const struct nami_gpu_composite *frame) { FBGPU(composite, composite(frame), -1); }
static void fbgpu_flip_ready(void) { FBGPU_VOID(flip_ready, flip_ready()); }
static bool fbgpu_poll(void) { FBGPU(poll, poll(), false); }
static bool fbgpu_busy(void) { FBGPU(busy, busy(), false); }
static void
fbgpu_frame_stats(struct nami_gpu_scanout_stats *out, uint32_t groups)
{
	bzero(out, sizeof(*out));
	FBGPU_VOID(frame_stats, frame_stats(out, groups));
}
static uint32_t fbgpu_last_fence(int pid) { FBGPU(last_fence, last_fence(pid), 0u); }
static int fbgpu_wait_fence_soft(uint32_t fence, unsigned ms) { FBGPU(wait_fence_soft, wait_fence_soft(fence, ms), 0); }
static void fbgpu_frame_shown(uint32_t seq) { FBGPU_VOID(frame_shown, frame_shown(seq)); }
static uint64_t fbgpu_front_address(void) { FBGPU(front_address, front_address(), 0ULL); }
static bool fbgpu_is_scanout_address(uint64_t pa) { FBGPU(is_scanout_address, is_scanout_address(pa), false); }
static uint64_t fbgpu_flip_count(void) { FBGPU(flip_count, flip_count(), 0ULL); }
static void fbgpu_show_front(bool blanked) { FBGPU_VOID(show_front, show_front(blanked)); }
/* without a GPU driver there is one panel buffer, the framebuffer's own (front) */
static int
fbgpu_cpu_target(uint64_t *pa, uint64_t front)
{
	*pa = front;
	FBGPU(cpu_target, cpu_target(pa), 0);
}
static void fbgpu_cpu_show(void) { FBGPU_VOID(cpu_show, cpu_show()); }
static void fbgpu_stats_publish(void) { FBGPU_VOID(stats_publish, stats_publish()); }

/* DSP-24: GPU row stride is computed dynamically from panel width and DPU/GPU alignment. */

#if defined(SWEET)
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/system.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <kern/thread_call.h>     /* 1264 */
#include <sys/errno.h>
#include <sys/proc.h>

enum {
	kSweetFBGetLayerDefaultSurface  = 3,
	kSweetFBSwapBegin               = 4,
	kSweetFBSwapEnd                 = 5,
	kSweetFBSwapWait                = 6,
	kSweetFBGetID                   = 7,
	kSweetFBGetDisplaySize          = 8,
	kSweetFBRequestPowerChange      = 12,
	kSweetFBSetGammaTable           = 17,   /* 1116: stored, traced (kern.sweet_cm_trace) */
	kSweetFBIsMainDisplay           = 18,
	kSweetFBGetGammaTable           = 27,   /* 1116: the stored table with kern.sweet_cm & 1 */
	kSweetFBGetDotPitch             = 28,
	kSweetFBSetBrightnessCorrection = 50,   /* 1116: stored */
	kSweetFBSetCanvasSize           = 53,   /* DSP-09 C: IOMobileFramebufferSetCanvasSize (2 scalars: w, h) */
	kSweetFBGetMatrix               = 54,   /* 1116: the stored matrix with kern.sweet_cm & 1 */
	kSweetFBSetMatrix               = 55,   /* 1116: DSPP PCC with kern.sweet_cm & 1 */
	kSweetFBSetParameter            = 68,   /* DSP-23: IOMobileFramebufferSetParameter (scalar [param], struct [uint64_t...]) */
	kSweetFBNotifications           = 72,
	kSweetFBChangeFrameInfo         = 73,   /* DSP-08: scalars [3, key mask] (IOMobileFramebufferFrameInfo) */
	kSweetFBSupportedFrameInfo      = 74,   /* DSP-08: scalar key index -> [key count, delivery mode], 64 B key name */
	kSweetFBGetCurrentAbsoluteTime  = 77,   /* 0943 (sweetfbx & 1) */
	kSweetFBGetBlock                = 79,   /* 0943 (sweetfbx & 1): block 0x40 = the current mode */
};
enum {
	kSweetFBParamDisplayEdr         = 6,    /* DSP-23: 16.16 display EDR factor (1/headroom; 0 = off) */
};

/*
 * 0943: boot-arg sweetfbx=MASK, display experiments (default 0 = as before 0943, but for the stats line):
 *   0x1  publish TimingElements/ColorElements (SyncRate = the panel Hz), GetBlock(0x40), sel 77 = mach time
 *   0x2  no cache clean of a frame's surface unless the CPU locked it for writing since its last present
 *   0x4  (0944) present at SwapEnd (2 frames queued, SwapEnd held when full), vsync ticks phased to the TE
 *        (0946: or, the TE counter reading 0 on redfin, to INTF1's frame counter)
 *   0x8  (0946) the CPU scales the frame onto the panel (no GPU ring), into the back buffer with sweetfbflip=1
 *   0x10 (0995) sweetvsync |= 3, 0x20 (0995) sweetfb_refresh=1 unless given (boot only; the r45 cmdline is 583 of
 *        591 characters, so no room for new boot-arg names)
 *   0x80 (0998) sweetfb_refresh=1 unless given, and IOMFBDisplayRefresh as a variable-refresh display (DCP's
 *        full key set: min/max interval and step, each with its MachTime twin): max = 3 periods, step = 1 period
 * sweetfb_hz=90: the panel at 90 Hz (DCS 0x53 0x38) and 11.1 ms ticks; anything else is 60 Hz.
 */
#define SWEET_FBX_MODES         0x1
#define SWEET_FBX_NOCLEAN       0x2
#define SWEET_FBX_SWAPQ         0x4
#define SWEET_FBX_CPUPRESENT    0x8
#define SWEET_FBX_VSYNC         0x10    /* 0995: = sweetvsync 3 (ticks without timer slop, calibration keeps its tick) */
#define SWEET_FBX_REFRESH       0x20    /* 0995: = sweetfb_refresh=1 (IOMFBDisplayRefresh from the measured period) */
#define SWEET_FBX_TRIBUF        0x40    /* 0996: = p scanout tribuf 1 at boot (SwapWait polls answer Busy, gate by depth) */
#define SWEET_FBX_VRR           0x80    /* 0998: IOMFBDisplayRefresh with max interval and step (p vsync vrr N [STEP_NS]) */
#define SWEET_FBX_NATIVE        0x200   /* DSP-02: = sweetfb_native=1 (native 1080x2340 panel size, 0 extra cmdline bytes) */
static uint32_t sweet_fbx;

/*
 * 0977: boot-arg sweetpace=MASK, poke p pace N (default 0 = as before):
 *   0x1  CA (CA_FORCE_TIMER=1) starts a frame only on a vsync notification. When drawing a frame takes longer than
 *        a tick (encode ~10-14 ms vs 11.1 ms at 90 Hz) the tick in between finds CA busy and is not used, so every
 *        frame took two ticks (22.2 ms) or three. With this bit, while frames flow (a SwapEnd within 3 ticks), a
 *        tick that comes before the SwapEnd of the frame its predecessor started is held, and sent at that SwapEnd
 *        (timestamp = then, period as usual): CA starts its next frame at once. A held tick no SwapEnd took goes at
 *        the next tick (that one, fresh), so CA never waits longer than today.
 */
static uint32_t sweet_pace;
/*
 * 0983 (ws-u-pacing2): p pace N [MIN_US] / boot-args sweetpace=N sweetpace_min=US. N & 7 is the mode:
 *   0  as before 0977: a notification on every tick
 *   1  0977: a tick that finds the frame its predecessor started still in flight is held for that SwapEnd
 *   2  render-ahead: every tick as before, plus one at each SwapEnd (CA wants ticks and none went out for MIN);
 *      a tick less than MIN after the last notification is skipped
 *   3  as 2, but a SwapEnd less than MIN after the last notification arms one at last + MIN:
 *      notifications at max(SwapEnd, last + MIN) and on the ticks, never closer than MIN
 *   4  quiet: no notifications, but for one when CA has them on and none went out for 100 ms (for a CA that keeps
 *      a clock of its own, CA_FORCE_TIMER unset; with it set this caps CA at 10 frames/s, p pace 0 restores)
 *   +16 (gate, modes 1-3) the early tick only while the 0944 swap queue is empty (the GPU has taken the frame
 *      before): r37 Control Centre / Notification Centre frames (GPU 23 ms) got slower with 0977, their present
 *      blits queued behind the next frame's render on the one ring (fence 13 -> 27-37 ms, dropped 1 -> 11)
 * MIN defaults to 8000 us. Line SWEET FB: pace 5s.
 */
static uint32_t sweet_pace_min = 2000;

/*
 * 0987: boot-arg sweetswapdone=MASK, poke p swapdone [MASK | trace]. backboardd only ever turns on notification
 * type 5 (klogs: "notifications type 5 on/off", no other type; ios-sweet NOTES: 0 hotplug, 1 power, 3 frame info,
 * 4 CRC, 5 vsync) and learns that a swap is done from SwapWait (sel 6 [id, 0x80000000, 0], twice per frame: the
 * swap before, then the one just ended). So a swap-complete event can only reach CA as a type-5 tick:
 *   0x1  swap-complete tick: a vsync notification once a frame's present is done (GPU blit fence landed, CPU copy
 *        done, direct scanout latched), at least sweetpace_min after the last notification, while CA has them on
 *   0x2  trace: the next 256 events (SwapBegin/End/Wait, the swapper's GPU submits, ticks, swap-done) with thread
 *        ids and times, printed as SWEET SWAPTRACE lines once full; p swapdone trace arms it again
 */
static uint32_t sweet_swapdone = 1;

/*
 * 0995 (ws-u-pace3): boot-args sweetvsync=MASK sweetvsync_lead=US, poke p vsync [MASK [LEAD_US]] (0 = as 0994).
 * From the 2026-10-28 page-swipe traces (sweet-trace.py --pace): the ticks came 0.7-1.5 ms after the panel edge
 * (INTF1 frame counter) instead of 0.5, and 17-20 ticks per 8 s were lost, one at almost every 33rd tick.
 *   0x1  the tick timer without timer coalescing (THREAD_CALL_DELAY_SYS_CRITICAL through IOTimerEventSource's
 *        kIOTimeOptionsSweetCritical): a kernel thread's 11 ms timer gets min(delay >> 3, 1 ms) of slop
 *        (arm timer_coalesce_kt_shift 3, kt_ns_max 1 ms)
 *   0x2  0946's calibration cannot lose a tick: the calibration tick is put 0.3 ms before the predicted edge and polls
 *        until the counter moves; with the slop it ran after the edge most times and then polled a whole period for
 *        the next one (that edge got no tick). Now a calibration tick that finds its edge gone by goes out as a
 *        normal tick, the next calibration comes 8 ticks later and earlier (margin +250 us, at most 2 ms; -50 us
 *        after a good one, at least 300 us)
 *   0x4  notifications carry the measured panel period (INTF frame counter, 11.143 ms at "90 Hz") instead of 11.111
 *   LEAD (default 500 us): ticks this long after the predicted edge (the 0946 phase)
 *   DSP-08 step 6: 0x2 and LEAD have no effect any more: the MDSS IRQ places the ticks (kern.sweet_vsync_irq) and the
 *   polled-edge phasing / calibration (phaseTick, phaseFrameCount) is gone; timer ticks free-run on the period.
 * sweetfb_refresh=1|NS (0995), p vsync refresh [NS]: publish IOMFBDisplayRefresh { displayMinRefreshInterval =
 * the period in 2^-32 s }, which CA takes for its heartbeat (the app CADisplayLinks' clock) when CA_HEARTBEAT_RATE is
 * not set (redfin-90fps-sensors-plan, 2026-10-28 13:30): 1 = the measured period (republished when it moves by more
 * than 0.01 %), NS > 1000 = that period in ns (11142700 for this panel). With CA_HEARTBEAT_RATE=90 the app ticks run
 * at 11.111 ms and drift 2.85 ms/s against the panel (a full period every 3.9 s).
 */
static uint32_t sweet_vsync, sweet_vsync_lead = 500, sweet_fb_refresh;
/*
 * 0998 (ws-u-fps): IOMFBDisplayRefresh as the A15 DCP firmware publishes it (IOMobileFramebuffer::
 * setDisplayRefreshProperties(), iphone14d6xdcp, iOS 16.7.2): displayMinRefreshInterval, displayMaxRefreshInterval,
 * displayRefreshStep, each in 2^-32 s and as ...MachTime (mach absolute time units). 0995 published only the minimum,
 * i.e. a fixed-rate panel. sweet_fb_vrr = N (2..16, 0 = off): max = N periods, step = sweet_fb_vrr_step_ns or one
 * period. Aim: UIKit's settle animations (inProcessAnimationManager) run at 30 Hz on the 90 Hz heartbeat (every
 * 3rd tick), presumably a 60 fps request quantised onto 90/n; a display CA treats as variable-rate may quantise it
 * to 90 or 45 instead. Boot: sweetfbx 0x80 (= N 3); poke p vsync vrr N [STEP_NS], then restart backboardd (CA reads
 * the property when it opens the display).
 */
static uint32_t sweet_fb_vrr, sweet_fb_vrr_step_ns;
/*
 * 1042 (kern.sweet_vsync_lock, bsd/dev/sweet_gpu.c; default 0 = as before): a runtime switch over 0995 for a full cmdline.
 * 1 = sweetvsync 7 (ticks without timer slop, calibration keeps its tick, notifications carry the measured period) and
 * sweetfb_refresh 1 (IOMFBDisplayRefresh = the measured INTF1 frame-counter period, republished when it moves > 0.01 %;
 * published at once). The ticks themselves already follow the panel's edges with sweetfbx 0x4 (0944/0946 phase on the
 * INTF1 frame counter); 0 restores the values from before (and removes IOMFBDisplayRefresh if 1042 published it).
 * CA reads IOMFBDisplayRefresh when it opens the display and only when backboardd has no CA_HEARTBEAT_RATE: restart
 * backboardd without CA_HEARTBEAT_RATE=90 for the heartbeat to take the panel's 89.7 Hz.
 * Line every 5 s while on: SWEET FB: vsync lock 5s: period .. | ticks .. | cal ok/late/lost | drift corrected ...
 */
static uint32_t sweet_vlock, sweet_vlock_old_vsync, sweet_vlock_old_refresh;
static bool sweet_vlock_published;
static uint32_t sweet_vlock_ticks;
/*
 * redfin 1049 (Yofuness 0274/0275): kern.sweet_vsyncphase US / boot-arg sweetvsyncphase=US (default 0 = off, as before).
 * Apps' CADisplayLinks fire on a fixed grid of CA's heartbeat period from mach time 0 (no frame-info presentation time);
 * with ticks free on the panel's edges that grid lands anywhere in the frame, and where it falls just before backboardd's
 * render gate edge commits miss it (on sunfish ~30 % of frames skipped at 12.5-14.8 ms after the tick). On: each tick
 * goes US us before a grid point (k * grid - US), so the display link fires US us after the tick; 0944/0946's panel-edge
 * phasing (sweetfbx 0x4) is left out while on (it comes back at the next tick after 0), and the notifications carry
 * the grid period. Sunfish runs 5000. Grid: kern.sweet_vsyncphase_grid / boot-arg sweetvsyncphasegrid, 0 (default) =
 * IOMFBDisplayRefresh's period when published (0995/1042, CA takes it without CA_HEARTBEAT_RATE), else 1 s / panel Hz
 * (CA_HEARTBEAT_RATE=90); 1..1000 = that rate in Hz, > 1000 = that period in ns. Both live (bsd/dev/sweet_gpu.c).
 * Line every 5 s while on: SWEET FB: vsync phase 5s: ... ticks .. | wake late avg/max.
 */
extern "C" uint32_t sweet_vsyncphase, sweet_vsyncphase_grid;
uint32_t sweet_vsyncphase = 0, sweet_vsyncphase_grid;	/* DSP-02: 0 on iOS 27 (no type-5 vsync client; keeps INTF1 calibration active) */
/*
 * PWR-12: kern.sweet_vsync_cont MASK (default 1). The host time a vsync notification carries (a2) is read by CA as
 * mach_continuous_time, the display's always-on clock, which it turns into its media time with the continuous-minus-
 * absolute offset it samples at display wake. Until the first AP system sleep both clocks are equal; after one, a
 * mach_absolute_time stamp put CA's frame clock behind by the time slept: every animation (rotation, app launch,
 * keyboard) finished that much later and UIKit's final layout waited for it (stale, half-rotated frames until reboot).
 *   bit 0  vsync notification host time as mach_continuous_time (0: mach_absolute_time, as before PWR-12)
 *   bit 1  GetCurrentAbsoluteTime (selector 77) answers mach_continuous_time too (off by default)
 * The pacing and statistics inside this driver stay on mach_absolute_time.
 */
extern "C" uint32_t sweet_vsync_cont;
uint32_t sweet_vsync_cont = 1;
/* 1060: RD kern.sweet_fb_frames (frames that reached the panel: statShown + 1044 scanout latches), kern.sweet_fb_hz */
extern "C" uint64_t sweet_fb_frames;
extern "C" uint32_t sweet_fb_hz;
uint64_t sweet_fb_frames;
/*
 * 1260: kern.sweet_present_honest 1 (default): a present that put nothing on the panel (the frame kept, not fitted,
 * UBWC, a p mdp test) is not counted as shown (SWEET FB 5s shown, kern.sweet_fb_frames); 0 = as before 1260.
 * The swap is retired the same either way (SwapWait/queue unchanged).
 */
extern "C" uint32_t sweet_present_honest;
uint32_t sweet_present_honest = 1;
enum { SWEET_PO_DRAWN = 0, SWEET_PO_MDPBUSY, SWEET_PO_UBWC, SWEET_PO_KEEP, SWEET_PO_NOTFIT, SWEET_PO_N };
static uint32_t sweet_po_st[SWEET_PO_N];        /* 1260: present outcomes this 5 s */
static uint32_t sweet_po_masks[16];             /* 1260: layer masks of the presented swaps this 5 s */
static const char *const sweet_po_name[SWEET_PO_N] = { "drawn", "mdp-test", "ubwc", "kept", "not-fitted" };
uint32_t sweet_fb_hz = 60;
static uint32_t sweet_vphase_ticks;
static uint64_t sweet_vphase_late_abs, sweet_vphase_late_max;
#define SWEET_VSYNC_CRIT        0x1
#define SWEET_VSYNC_CAL         0x2     /* unused since DSP-08 step 6 (the polled-edge calibration is gone) */
#define SWEET_VSYNC_PERIOD      0x4
#define SWEET_SWAPDONE_TICK     0x1
#define SWEET_SWAPDONE_TRACE    0x2
#define SWEET_ST_N              256
extern "C" uint64_t thread_tid(thread_t thread);
extern "C" thread_t current_thread(void);
static void sweet_swaptrace(char ev, uint32_t arg);
static struct { uint64_t abs, tid; uint32_t arg; char ev; } sweet_st[SWEET_ST_N];
static volatile SInt32 sweet_st_n;
static uint32_t sweet_swapdone_ticks, sweet_swapdone_events, sweet_swapdone_close;

/* 0987: one trace event (any thread, no lock); the one that fills the buffer prints it */
static void
sweet_swaptrace(char ev, uint32_t arg)
{
	if (!(sweet_swapdone & SWEET_SWAPDONE_TRACE) || sweet_st_n >= SWEET_ST_N) {
		return;
	}
	SInt32 i = OSIncrementAtomic(&sweet_st_n);
	if (i >= SWEET_ST_N) {
		return;
	}
	sweet_st[i].abs = mach_absolute_time();
	sweet_st[i].tid = thread_tid(current_thread());
	sweet_st[i].arg = arg;
	sweet_st[i].ev = ev;
	if (i != SWEET_ST_N - 1) {
		return;
	}
	IOSleep(2);     /* the last writers finish their entries */
	IOLog("SWEET SWAPTRACE: %u events: B SwapBegin id, E SwapEnd id, W/w SwapWait id in/out, S GPU submit fence, "
	    "V tick, D swap done (1 blit, 2 CPU, 3 scanout)\n", SWEET_ST_N);
	for (uint32_t k = 0; k < SWEET_ST_N; k++) {
		uint64_t ns;
		absolutetime_to_nanoseconds(sweet_st[k].abs - sweet_st[0].abs, &ns);
		IOLog("SWEET SWAPTRACE: %llu us tid %llu %c %u\n", ns / 1000, sweet_st[k].tid, sweet_st[k].ev, sweet_st[k].arg);
	}
}

#define SWEET_FB_FORMAT_420V    0x34323076u     /* '420v' video-range NV12 */
#define SWEET_FB_FORMAT_420F    0x34323066u     /* '420f' full-range NV12 */
#define SWEET_FB_FORMAT_X420    0x78343230u     /* DSP-09 B: 'x420' 10-bit P010 video-range */
#define SWEET_FB_FORMAT_XF20    0x78663230u     /* DSP-09 B: 'xf20' 10-bit P010 full-range */
#define SWEET_FB_FORMAT_W30R    0x77333072u     /* DSP-13: 'w30r' 10-bit XR10 RGB */
static inline bool sweet_is_p010_fmt(uint32_t fmt) { return fmt == SWEET_FB_FORMAT_X420 || fmt == SWEET_FB_FORMAT_XF20; }
static inline bool sweet_is_w30r_fmt(uint32_t fmt) { return fmt == SWEET_FB_FORMAT_W30R; }
static inline bool sweet_is_yuv420_fmt(uint32_t fmt) {
	return fmt == SWEET_FB_FORMAT_420V || fmt == SWEET_FB_FORMAT_420F || sweet_is_p010_fmt(fmt);
}
#define SWEET_FB_HIST_FINE      500     /* shown-frame intervals: 0.1 ms bins to 50 ms ... */
#define SWEET_FB_HIST           950     /* ... then 1 ms bins to 500 ms; longer = a pause, not counted */

#define SWEET_FB_SWAP_REC_SIZE          0x46c
#define SWEET_FB_LAYERS                 4
#define SWEET_FB_NOTIFY_TYPES           16
#define SWEET_FB_NOTIFY_VSYNC           5
#define SWEET_FB_NOTIFY_FRAMEINFO       3       /* DSP-08: IOMobileFramebufferFrameInfo, delivery mode 0/1 */
#define SWEET_FB_NOTIFY_RELBUF          7       /* GPU-26: RelbufInfo (SupportRelbufInfoCb), 5-scalar async notify (9 is ReqDCPReset!) */
#define SWEET_FB_VSYNC_US               16667
#define SWEET_FB_DOT_PITCH              458     /* ppi, as the iPhone X panel */
/*
 * The iOS userland only has status bar / layout data for real iPhone
 * screens (UIKit: "No status bar visual provider for screen", the red
 * rdar://45025538 bar for 360x800 points). The display is therefore
 * presented as the iPhone X panel, 1125x2436 (375x812 points @3x), and the
 * centered 1080x2400 part of it is shown on the 1080x2400 panel.
 * Boot-arg sweetfb_native=1 presents the real panel size instead.
 */
#define SWEET_FB_LOGICAL_W              1125
#define SWEET_FB_LOGICAL_H              2436
#define SWEET_FB_FORMAT_BGRA            0x42475241

class IOMobileFramebuffer : public IOService {
	OSDeclareDefaultStructors(IOMobileFramebuffer);
};

OSDefineMetaClassAndStructors(IOMobileFramebuffer, IOService);

class IOMobileFramebufferUserClient;

class AppleCLCD : public IOMobileFramebuffer {
	OSDeclareDefaultStructors(AppleCLCD);

	IOWorkLoop         *fWorkLoop;
	IOTimerEventSource *fVsync;
	uint64_t            fVsyncCount;
	uint64_t            fNextVsync;     /* absolute deadline of the next tick */
	uint64_t            fVsyncAbs;      /* tick period in absolute time units */
	uint64_t            fStatSwaps, fStatPresents, fStatPresentAbs;
	/* 0943: the 5 s frame statistics (fLock) */
	uint64_t            fStWin, fStLastSwap, fStLastShown, fStBlitqAbs;
	uint32_t            fStSwaps, fStShown, fStDropped, fStBlitqN, fStHistN;
	uint32_t            fStBucket[5];
	uint16_t            fStHist[SWEET_FB_HIST];

	static void vsyncFired(OSObject *owner, IOTimerEventSource *sender);
	static IOReturn resumeVsyncAction(OSObject *target, void *arg0, void *arg1, void *arg2, void *arg3);

public:
	uint64_t      fPhys;
	uint32_t      fWidth, fHeight, fRowBytes;
	uint32_t      fLogicalW, fLogicalH;     /* size reported to userland */
	uint32_t      fDotPitch;                /* ppi reported to IOMFB/MobileGestalt */
	int32_t       fOffX, fOffY;             /* logical origin of the panel */
	IOService    *fProvider;                /* DSP-09 C: /arm-io/disp0 for dynamic canvas-width/height */
	bool          applyCanvasSize(uint32_t w, uint32_t h, const char *who); /* DSP-09 C */
	uint32_t      fCornerRadius;    /* panel pixels; boot-arg sweetfb_corner_radius */
	uint32_t      fCornerExt;       /* rows/columns a corner covers */
	uint8_t      *fCornerCov;       /* fCornerExt^2 coverage, top-left corner (CPU copy) */
	uintptr_t     fPixels;          /* kernel mapping of the panel memory */
	IOMemoryMap  *fMap;
	NamiSurface *fSurface;         /* the panel memory as an IOSurface */
	IOLock       *fLock;            /* swaps and client list */
	OSArray      *fClients;
	uint32_t      fSwapID;
	bool          fConsolePaused;
	uint8_t       fPending[SWEET_FB_SWAP_REC_SIZE];     /* latest swap, not yet shown */
	bool          fDirty;
	bool          fPendingValid;  /* DSP-17: fPending holds a fresh non-scanout swap */
	uint32_t      fFlushTicks;    /* vsync ticks between panel copies */
	bool          fPowerOff;      /* RequestPowerChange(0) */
	bool          fVsyncPaused;   /* 1299: paused after fade-out while fPowerOff */
	void          resumeVsync(void);
	bool          fVsyncIdle;     /* 1310: stopped while on, idle (kern.sweet_wake_opt 0x4); with the fLock */
	uint64_t      fVidleKickAbs;  /* 1310: last restart (an idle period counts from the later of it and the last swap) */
	static IOReturn vidleResumeAction(OSObject *target, void *arg0, void *arg1, void *arg2, void *arg3);
	static IOReturn vsyncIrqAction(OSObject *target, void *arg0, void *arg1, void *arg2, void *arg3);   /* DSP-08 */
	uint64_t      vsyncPeriodAbs(void) const { return fVsyncAbs; }
	void          refreshFromPeriod(uint64_t p, uint32_t frames, uint64_t t);   /* DSP-08 */
	void          irqRefresh(void);
	void          frameInfo(uint32_t swapId, uint32_t flipFrame, uint64_t flipAbs, uint64_t now);  /* DSP-08 (fLock) */
	void          relbufInfo(uint32_t swapId, uint64_t ts1, uint64_t ts2);  /* GPU-26 (fLock) */
	uint64_t      fcPeriodNs(void) const { uint64_t ns = 0; absolutetime_to_nanoseconds(fFcPeriod, &ns); return ns; }
	IOWorkLoop    *vsyncWorkLoop(void) const { return fWorkLoop; }
	void          vidleKick(void);        /* 1310: restart the ticks if fVsyncIdle (without the fLock held) */
	bool          fWantGPU;       /* sweetgpu=1 boot-arg parsed at start */
	bool          fGPU;           /* panel switched to the GPU's stride; frames scaled to fit */
	uint32_t      fFadeStep;      /* fade-out steps done while off */
	bool          fPresentReq;    /* 0149: vsync asked the present thread for the latest frame */
	bool          fPresentThread; /* 0149: the present thread runs (else: present on the vsync tick) */
	uint8_t      *fPresentRec;    /* 0149: the present thread's copy of the swap record */
	uint64_t      fPendingAbs;    /* 0943: when fPending was swapped */
	uint64_t      fPresentRecAbs; /* 0943: ... and fPresentRec */
	uint32_t      fHz;            /* panel refresh rate in Hz (from fRefreshList) */
	uint32_t      fHwHz;          /* last panel/tear-check Hz (ABL boots at 60) */
	uint32_t      fMaxHz;         /* peak panel refresh rate from fRefreshList */
	bool          fOwnsDpuReg;    /* true if AppleCLCD installed fallback nami_dpu_ops */
	struct nami_display_refresh_list fRefreshList;
	uint32_t      fBaseTearVsync; /* DSP-02: ABL 60 Hz INTF_TEAR_SYNC_VSYNC count */
	bool          measureFcPeriod(uint32_t edges); /* DSP-02: sample INTF1 frame period */
	uint32_t      gpuRowAlign(void) const;
	uint32_t      gpuRowBytes(void) const;
	uint64_t      nominalPeriodNs(uint32_t hz = 0) const;
	uint32_t      nominalPeriodUs(uint32_t hz = 0) const;
	void          initRefreshRates(void);
	IOLock       *fDsiLock;       /* 0943: one DSI command at a time (brightness, refresh rate) */
	struct { const void *s; uint32_t id, seed; } fSeen[8];  /* 0943: surfaces' seeds at their last present */
	uint32_t      fSeenNext;
	void          publishModes(void);
	void          publishSourceLimits(void);     /* 0990 */
	void          publishScalingLimits(bool on); /* DSP-05 */
	bool          setHz(uint32_t hz, bool tc);
	void          te2Update(uint32_t hz);    /* DSP-22 */
	bool          dsiSend(const uint8_t *pkt, uint32_t size);
	bool          cpuWrote(NamiSurface *s);
	void          statShown(uint64_t swapAbs);
	void          statLine(uint64_t now);
	void          fbCmd(const char *s, const char *end);
	void          mdpCmd(const char *s, const char *end);    /* 0948: p mdp ... */
	/* 0946 */
	uint64_t      fPresentingAbs;         /* SwapEnd of the frame being presented */
	struct { uint64_t abs; uint32_t fence; } fSwapFence[4];      /* 0949: GPU fence submitted at each SwapEnd */
	uint32_t      fSwapFenceNext;
	uint64_t      fStWaitAbs;             /* 0949: CPU present waits for the GPU (fLock) */
	uint32_t      fStWaitN, fStWaitLate;
	uint64_t      fStVisAbs, fStCpuAbs;   /* SwapEnd -> panel-visible, CPU copy time (fLock) */
	uint32_t      fStVisN, fStCpuN;
	uintptr_t     fCpuDst;                /* copyRow's target while the CPU presents (0: fPixels) */
	uint32_t     *fCpuRow;                /* one panel row, built before it goes out */
	uint32_t     *fCpuX;                  /* source column for each panel column */
	uint64_t      fCpuXKey;
	uint64_t      fCpuPa[2];
	IOMemoryMap  *fCpuMap[2];
	uint64_t      fFcPeriod;              /* INTF1 frame period: measureFcPeriod, then the IRQ edge chords */
	uint64_t      fFcSmoothNs;            /* DSP-07: EWMA-smoothed INTF1 period (ns) for republish */
	uint64_t      fRefreshPubAbs;         /* DSP-07: last republish timestamp (10 s cooldown) */
	uint64_t      fRefreshNs;             /* 0995: the period published as IOMFBDisplayRefresh */
	void          publishRefresh(uint64_t ns);
	void          vsyncCmd(const char *s, const char *end);
	int           vsyncLock(int on);             /* 1042 */
	void          vsyncLockLine(void);
	uint64_t      fPhasePeriodAbs;              /* 1049: the grid period of the last phased tick */
	uint64_t      vsyncPhaseNext(uint64_t now);
	void          vsyncPhaseLine(void);
	bool          presentCPU(const uint8_t *rec);
	uintptr_t     cpuBuffer(uint64_t pa);
	uintptr_t     cpuSource(NamiSurface *s);       /* 0978 */
	struct { IOMemoryDescriptor *md; IOMemoryMap *map; } fCpuSrc[4];
	uint32_t      fCpuSrcNext;
	/* 0944 (sweetfbx & 4): frames queued at SwapEnd for the present thread, ticks phased to the TE (fLock) */
	bool          fSwapQ;
	uint8_t      *fQ;             /* two swap records */
	uint64_t      fQAbs[2];
	uint32_t      fQHead, fQn;
	uint64_t      fQRetry;        /* a put-off present is tried again from then on */
	bool          queueSwap(const uint8_t *rec, uint64_t now);
	/* 0977 (sweetpace & 1): a tick that comes while CA is still drawing goes at that frame's SwapEnd (fLock) */
	bool          fPaceSwapped;           /* a SwapEnd since the last vsync notification */
	bool          fPaceOwed;              /* a tick held for the SwapEnd of the frame in flight */
	uint64_t      fPaceOwedCount;
	uint32_t      fPaceHeld, fPaceAtSwap, fPaceLapsed;
	uint64_t      fPaceAheadAbs;          /* at-swap ticks: sum of (next tick - delivery) */
	bool          vsyncOn(void);
	void          sendVsync(uint64_t count, uint64_t now);
	void          swapDone(uint64_t now, uint32_t where);     /* 0987 (fLock) */
	IOReturn      erPoll(uint32_t id);                        /* 1035: SwapWait poll with early retire */
	/* 0983 (fLock) */
	IOTimerEventSource *fPaceTimer;       /* mode 3: the notification at last + MIN */
	bool          fPaceArmed;
	uint64_t      fPaceLastAbs;           /* the last notification sent */
	uint64_t      fVsyncContLogged;       /* PWR-12: the continuous - absolute offset last logged */
	uint32_t      fPaceEarly, fPaceSkipped, fPaceGated, fPaceDog;
	static void   paceFired(OSObject *owner, IOTimerEventSource *sender);
	bool          paceGate(void);
	uint64_t      paceMinAbs(void);

	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void addClient(IOMobileFramebufferUserClient *client);
	void removeClient(IOMobileFramebufferUserClient *client);
	void swap(const uint8_t *rec);
	void present(const uint8_t *rec);
	void presentInner(const uint8_t *rec);       /* 1260 */
	bool presentGPULayers(const uint8_t *rec, uint32_t mask);    /* 1262 */
	void presentLayoutLog(const uint8_t *rec);   /* 1260 */
	uint32_t fPresentOut;   /* 1260: SWEET_PO_* of the last present */
	bool presentShown(void) { return fPresentOut == SWEET_PO_DRAWN || !sweet_present_honest; }   /* 1260 */
	bool presentGPU(const uint8_t *rec);
	bool fPresentBusy;	/* 0158: the last present was put off (GPU busy): show fPending on the next tick */
	/* DSP-07 B.2: lazy BGRA staging buffers for NV12 ('420v'/'420f') fallback in presentGPULayers */
	IOBufferMemoryDescriptor *fYuvStage[SWEET_FB_LAYERS];
	uint64_t      fYuvStageKey[SWEET_FB_LAYERS];
	uint32_t      fYuvStageCap[SWEET_FB_LAYERS];
	bool          fYuvStagePrep[SWEET_FB_LAYERS];
	uint32_t     *fYuvX;
	bool          stageYuvLayer(uint32_t idx, NamiSurface *s, uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh,
	    uint32_t dx, uint32_t dy, uint32_t dw, uint32_t dh, bool fullPanel,
	    IOBufferMemoryDescriptor **outMd, uint64_t *outKey, uint32_t *outPitch, uint32_t *outW, uint32_t *outH,
	    uintptr_t *outKva);
	/* 0906/SYS-26: pluggable OLED panel + DSI0 command transport on its own thread: a DSI command
	 * waits for a gap between autorefresh frames, and CoreBrightness must not stall on it (as topaz 0107) */
	const struct nami_panel_ops     *fPanel;         /* SYS-26: active periph/nami_panel_* driver */
	struct nami_dsi_host             fDsiHost;       /* SYS-26: thin DSI transport callback */
	struct nami_panel_backlight_caps fBlCaps;        /* SYS-26: cached panel backlight/AAB caps */
	bool                             fHasHwDpu;      /* SYS-79c: hardware display backend present (else warm linear FB) */
	struct nami_fb_hw_info           fHwInfo;        /* SYS-79c: capabilities reported by nami_fb_hw_probe() */
	bool                             fDsiReady;      /* SYS-79c: DSI command transport initialized */
	volatile bool                    fMdpBusy;       /* SYS-79c: backend holds pipes (e.g. p mdp test) */
	uint64_t                         fLastTickAbs;   /* DSP-08: timestamp of last vsyncFired() */
	IOTimerEventSource              *fMdpTimer;      /* 0948: p mdp test auto-restore timer */
	static void mdpTimerFired(OSObject *owner, IOTimerEventSource *sender);
	IOLock        *fBlLock;
	uint32_t       fBlWant, fBlHave;        /* panel DBV; fBlHave 0 = not sent yet */
	uint32_t       fBlFails;
	bool           fBlReq;
	bool           fBlSvc;          /* 1099: AppleARMBacklight published (sweetbl=1) */
	bool           fSlpWant, fSlpHave;      /* 1186: panel blanked (DCS 0x28) for display off: wanted / sent */
	bool           fSlpBlanked;             /* DSP-17: DCS 0x28 + 0x51 0 sent for current sleep cycle */
	bool           fSlpSlpInOk;             /* DSP-17: sweet_scan_leave finished; safe to pause autorefresh + DCS 0x10 */
	bool           fSlpInHave;              /* 1624: panel in DCS 0x10 Sleep In + MDP autorefresh paused */
	uint32_t       fSlpAutoRef;             /* 1624: saved INTF_TEAR_AUTOREFRESH value */
	volatile bool  fWakeWaitFrame;          /* DSP-17: hold DCS 0x29 on wake until first fresh frame latches */
	bool           fWakeFrameLatched;       /* DSP-17: first post-wake frame has latched on MDP */
	uint64_t       fWakeFlipBase;           /* DSP-17: fbgpu_flip_count() at wake start */
	void           sleepBlank(bool off, bool waitFrame = false);
	void           sleepBlankWaitOff(void);
	void           sleepBlankAllowSlpIn(void);
	void           wakeFrameLatched(void);
	void           sleepBlankSend(bool off);
	bool           blStart(void);
	bool           dsiDcs(const uint8_t *payload, uint32_t len);
	void           blSet(uint32_t level);
	static void    blLoop(void *arg);
	IOReturn setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE;
	using IOMobileFramebuffer::copyProperty;
	OSPtr<OSObject> copyProperty(const char *aKey) const APPLE_KEXT_OVERRIDE;      /* 1099: kern.sweet_bl_trace */
	bool serializeProperties(OSSerialize *s) const APPLE_KEXT_OVERRIDE;            /* 1099 */
	void copyRow(uint32_t x, uint32_t y, const uint32_t *src, uint32_t n);
	static void presentLoop(void *arg);
};

OSDefineMetaClassAndStructors(AppleCLCD, IOMobileFramebuffer);

/* 0976: the direct scanout (below) */
static uint32_t get32(const uint8_t *p, uint32_t off);      /* 0994: the trace reads swap ids before its definition */
static bool sweet_scan_live(void);
static void sweet_scan_wake_locked(AppleCLCD *fb);
static bool sweet_scan_swap(AppleCLCD *fb, const uint8_t *rec, uint64_t now, uint32_t fence);
static void sweet_scan_wait(AppleCLCD *fb, uint32_t id);
static IOReturn sweet_scan_poll(AppleCLCD *fb, uint32_t id);    /* 0996 */
static void sweet_scan_set(AppleCLCD *fb, bool on, const char *why);
static void sweet_wk_tick(AppleCLCD *fb, uint64_t now);        /* 1264 */
static void sweet_tt_tick(uint64_t now);        /* 1107 */
static void sweet_tt_swap(uint32_t id, uint64_t now);
static void sweet_tt_latch(uint32_t swapId, uint64_t now);
static void sweet_pt_begin(uint32_t id, uint64_t now);  /* 1113 */
static void sweet_pt_swap(uint32_t id, uint64_t now, uint32_t fence, uint32_t ahead);
static void sweet_pt_poll(uint64_t now);
static void sweet_pt_flip(uint32_t id, uint64_t now);
static void sweet_pt_latch(uint32_t id, uint64_t now, uint64_t per);
static void sweet_pt_line(void);
/* pace_trace via nami_runtime.h */
static void sweet_pt_tick(uint64_t now, bool on);       /* 1114 */
static void sweet_pt_wait(IOReturn ret);
static void sweet_virq_line(bool powerOff);
static uint64_t sweet_virq_ch_t, sweet_virq_chords;
static uint32_t sweet_virq_ch_fc;
static bool sweet_virq_in_irq;
extern "C" uint32_t sweet_frame_info;      /* DSP-08 step 5 */
extern "C" uint32_t sweet_relbuf_info;     /* GPU-26 */

static AppleCLCD *sweet_fb_instance;    /* 0943: for the poke commands (p fc, p hz) */
static volatile bool sweet_scan_auto_armed;     /* 1046: sweetscanout=2 (default): direct on at the first slot swap */
static void sweet_scan_auto(AppleCLCD *fb, const uint8_t *rec);

class IOMobileFramebufferUserClient : public IOUserClient {
	OSDeclareDefaultStructors(IOMobileFramebufferUserClient);

public:
	AppleCLCD          *fFB;
	task_t              fTask;
	int                 fPid;           /* 0994: for the trace */
	mach_port_t         fPort;
	io_user_reference_t fFunc[SWEET_FB_NOTIFY_TYPES];
	io_user_reference_t fRefcon[SWEET_FB_NOTIFY_TYPES];
	uint64_t            fFrameInfoMask;  /* DSP-08: sel 73's key mask (bits = sweet_fi_keys indexes) */
	IOSharedDataQueue  *fFrameInfoQueue; /* GPU-26: delivery mode 1 IOSharedDataQueue (0x4000 B) */
	mach_port_t         fFrameInfoPort;  /* KRN-18: owned send right for fFrameInfoQueue notification port */
	bool                fFrameInfoShq;   /* GPU-26: true when sel 74 offered delivery mode 1 */
	bool                fFrameInfoTwoKey;/* GPU-26: true when sel 74 offered 2-key table */

	bool initWithTask(task_t owningTask, void *securityID, UInt32 type) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	IOReturn registerNotificationPort(mach_port_t port, UInt32 type,
	    io_user_reference_t refCon) APPLE_KEXT_OVERRIDE;
	IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options,
	    IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target,
	    void *reference) APPLE_KEXT_OVERRIDE;
	void notify(uint32_t type, const uint64_t *values, uint32_t count);
};

OSDefineMetaClassAndStructors(IOMobileFramebufferUserClient, IOUserClient);

/*
 * ---- 0906: panel brightness (redfin: Samsung S6E3HC2, command mode) ----
 *
 * The panel's DCS 0x51 takes a 10-bit level, MSB first (dsi-panel-s6e3hc2-dvt-dsc-1080p-cmd.dtsi:
 * bl_ctrl_dcs, min 0x4, max 0x3ff, high byte offset 8). It goes out as one DCS long write through
 * DSI0's command DMA (DSI ctrl v2.4 at 0x0ae94000, as topaz 0104 on SM6225): the packet sits in the
 * last MB of the cont_splash_region (0xa2200000), memory the display engine already reads through
 * ABL's mapping. The DMA is triggered once the MDP stream is idle between two autorefresh frames.
 * Three failures in a row (no CMD_DMA_DONE) turn it off for the boot. Boot-arg sweetbl_dcs=0: off.
 *
 * CoreBrightness sets IOMFBBrightnessLevel (nits, 16.16) on the framebuffer, and with an
 * AppleARMBacklight service (backlight-control) also "brightness" in IODisplayParameters units
 * (0..1023 here). The service is opt-in (sweetbl=1): with it CoreBrightness also runs digital dimming
 * over every frame, which the CPU renderer could not afford on topaz (<1 fps); with the GPU it is fine.
 */
#define SWEET_BL_MIN            0x4u
#define SWEET_BL_MAX            0x3ffu
#define SWEET_BL_MAX_NITS       500u    /* IOMFBBrightnessLevel that maps to SWEET_BL_MAX */

/*
 * redfin 1099: the cold-boot brightness bug (after every cold boot CoreBrightness sets the backlight to 1 of 1023 and
 * ignores the slider; after a backboardd restart it works). Two sysctls, boot-args sweetbltrace= / sweetblfix=.
 *
 * kern.sweet_bl_trace (default 3): "SWEET BLT:" lines, rate-limited (20 a second, bursts of 60; the number dropped
 * is printed with the next line), with the calling process:
 *   bit 0  user-space property reads (IORegistryEntryCreateCFProperty / SearchCFProperty / all properties) and
 *          writes (IORegistryEntrySetCFProperties) of AppleARMBacklight and AppleCLCD, key and value;
 *   bit 1  every IOMobileFramebuffer user-client call except the swap path (selectors 4, 5, 6, 77).
 * kern.sweet_bl_fix (default 7):
 *   bit 0  with AppleARMBacklight published, IOMFBBrightnessLevel is CoreBrightness's display brightness *factor*
 *          (16.16, 0..1.0: -[CBCAManager displayBrightnessPropertyHandler:] divides it by 65536; klogs show exactly
 *          0.00 at display off and 1.00 at display on, together with the ALS's IOHIDBacklightLevel 0x10000), not
 *          nits. 0906 drove the panel from it, so every display on/off put DBV 0x4/0x6 over the backlight's level
 *          (after a backboardd restart: 629 -> 0x275, then 0x4, then 0x6 within 0.4 s). Now it is only stored.
 *   bit 1  AppleCLCD starts with IOMFBBrightnessLevel 1.0 (a lit display's factor) instead of 250 nits when the
 *          backlight service is published, the value it has after a backboardd restart.
 *   bit 2  the ALS sends a neutral 100 lux sample at its client's ReportInterval until sensd's first sample
 *          (SweetHID.cpp), so CoreBrightness starts with ALS samples flowing, as after a backboardd restart.
 *   bit 3  publish backlight-calibration-parameters (500/155/2 nits).
 *   bit 4  fast wake & initial ALS delivery (<250 ms FirstALSSampleTimeout) in NamiHIDALS.
 *   bit 5  True Tone color ALS (crgb, ColorSupport, ALSSensorType=8, XYZHIDEvent) + AppleARMBacklight truetone-*, blr-cct-warning, crgb.
 *   bit 6  (DSP-20, opt-in) publish D421AP AAB architecture/constraint/cap tables scaled to S6E3HC2 500 nits on AppleARMBacklight.
 */
extern "C" {
uint32_t sweet_bl_trace = 0;
/* sweet_bl_fix is defined in bsd/dev/nami/core/nami_display.c */
/* sweet_bl_nits (default 1) lives in core/nami_display.c (SYS-12 step 6) */
uint32_t sweet_bl_min = SWEET_BL_MIN;   /* USR-03: optional DCS 0x51 panel floor (boot-arg sweetblmin=) */
}
static IOSimpleLock *sweet_blt_lock;
static uint64_t sweet_blt_refill;
static uint32_t sweet_blt_tokens, sweet_blt_dropped;

static bool
sweet_blt_take(uint32_t *dropped)
{
	if (sweet_blt_lock == NULL) {
		return false;
	}
	uint64_t now = mach_absolute_time(), ns;
	IOSimpleLockLock(sweet_blt_lock);
	absolutetime_to_nanoseconds(now - sweet_blt_refill, &ns);
	uint64_t add = ns / 50000000ULL;        /* one line per 50 ms */
	if (add != 0) {
		sweet_blt_tokens = (uint32_t)(sweet_blt_tokens + add > 60 ? 60 : sweet_blt_tokens + add);
		sweet_blt_refill = now;
	}
	bool ok = sweet_blt_tokens != 0;
	if (ok) {
		sweet_blt_tokens--;
		*dropped = sweet_blt_dropped;
		sweet_blt_dropped = 0;
	} else {
		sweet_blt_dropped++;
	}
	IOSimpleLockUnlock(sweet_blt_lock);
	return ok;
}

static void
sweet_blt_fmt(const OSObject *co, char *buf, size_t len)
{
	OSObject *o = const_cast<OSObject *>(co);
	OSNumber *n;
	OSBoolean *b;
	OSString *str;
	OSData *d;
	OSDictionary *dict;
	if (o == NULL) {
		strlcpy(buf, "ABSENT", len);
	} else if ((n = OSDynamicCast(OSNumber, o)) != NULL) {
		snprintf(buf, len, "%llu (%#llx)", n->unsigned64BitValue(), n->unsigned64BitValue());
	} else if ((b = OSDynamicCast(OSBoolean, o)) != NULL) {
		strlcpy(buf, b->isTrue() ? "true" : "false", len);
	} else if ((str = OSDynamicCast(OSString, o)) != NULL) {
		snprintf(buf, len, "\"%.60s\"", str->getCStringNoCopy());
	} else if ((d = OSDynamicCast(OSData, o)) != NULL) {
		snprintf(buf, len, "<data %u bytes>", d->getLength());
	} else if ((dict = OSDynamicCast(OSDictionary, o)) != NULL) {
		OSDictionary *br = OSDynamicCast(OSDictionary, dict->getObject("brightness"));
		OSNumber *v = br ? OSDynamicCast(OSNumber, br->getObject("value")) : NULL;
		if (v != NULL) {
			snprintf(buf, len, "{%u keys, brightness.value %u}", dict->getCount(), v->unsigned32BitValue());
		} else {
			/* GPU-23: name the keys and their numbers (CoreBrightness's DisplayBrightness during an EDR ramp) */
			size_t at = (size_t)snprintf(buf, len, "{%u keys:", dict->getCount());
			OSCollectionIterator *it = OSCollectionIterator::withCollection(dict);
			while (it != NULL && at + 2 < len) {
				OSSymbol *k = OSDynamicCast(OSSymbol, it->getNextObject());
				if (k == NULL) {
					break;
				}
				OSNumber *kn = OSDynamicCast(OSNumber, dict->getObject(k));
				OSDictionary *kd = OSDynamicCast(OSDictionary, dict->getObject(k));
				OSNumber *kv = kd ? OSDynamicCast(OSNumber, kd->getObject("value")) : NULL;
				if (kn != NULL) {
					at += (size_t)snprintf(buf + at, len - at, " %s=%#llx", k->getCStringNoCopy(), kn->unsigned64BitValue());
				} else if (kv != NULL) {
					at += (size_t)snprintf(buf + at, len - at, " %s.value=%#llx", k->getCStringNoCopy(), kv->unsigned64BitValue());
				} else {
					at += (size_t)snprintf(buf + at, len - at, " %s", k->getCStringNoCopy());
				}
			}
			if (it != NULL) {
				it->release();
			}
			if (at + 2 < len) {
				strlcat(buf, "}", len);
			}
		}
	} else {
		snprintf(buf, len, "<%s>", o->getMetaClass()->getClassName());
	}
}

/*
 * 1100: reads are logged once per (process, service, key, present/absent) instead of rate-limited (1099's
 * limiter dropped the 72 lines that mattered at a cold boot); writes are always logged.
 */
static uint32_t sweet_blt_seen[1024];
static uint32_t sweet_blt_nseen;

static bool
sweet_blt_first(int pid, const char *svc, const char *key, bool found)
{
	uint32_t h = 2166136261u;
	for (const char *q = svc; *q; q++) {
		h = (h ^ (uint8_t)*q) * 16777619u;
	}
	for (const char *q = key; *q; q++) {
		h = (h ^ (uint8_t)*q) * 16777619u;
	}
	h = (h ^ (uint32_t)pid) * 16777619u;
	h = (h ^ (found ? 1u : 2u)) * 16777619u;
	h |= 1;
	if (sweet_blt_lock == NULL) {
		return false;
	}
	bool first = true;
	IOSimpleLockLock(sweet_blt_lock);
	for (uint32_t i = 0; i < sweet_blt_nseen; i++) {
		if (sweet_blt_seen[i] == h) {
			first = false;
			break;
		}
	}
	if (first && sweet_blt_nseen < sizeof(sweet_blt_seen) / sizeof(sweet_blt_seen[0])) {
		sweet_blt_seen[sweet_blt_nseen++] = h;
	} else if (first) {
		first = false;  /* table full: no more read lines */
	}
	IOSimpleLockUnlock(sweet_blt_lock);
	return first;
}

/* what: "read", "write", "read-all"; user-space callers only */
static void
sweet_blt_prop(const char *svc, const char *what, const char *key, const OSObject *value)
{
	if (!(sweet_bl_trace & 1)) {
		return;
	}
	int pid = proc_selfpid();
	uint32_t dropped = 0;
	if (pid <= 0) {
		return;
	}
	if (what[0] == 'r' && !sweet_blt_first(pid, svc, key, value != NULL || what[4] == '-')) {
		return;         /* 1100: reads once each */
	}
	char name[32], v[240];
	proc_selfname(name, sizeof(name));
	sweet_blt_fmt(value, v, sizeof(v));
	if (dropped != 0) {
		IOLog("SWEET BLT: (%u lines dropped by the rate limit)\n", dropped);
	}
	bool all = strcmp(what, "read-all") == 0;
	IOLog("SWEET BLT: %s[%d] %s %s %s%s%s\n", name, pid, what, svc, key, all ? "" : " = ", all ? "" : v);
}

static void
sweet_blt_props(const char *svc, OSObject *properties)
{
	OSDictionary *d = OSDynamicCast(OSDictionary, properties);
	if (!(sweet_bl_trace & 1) || d == NULL) {
		return;
	}
	OSCollectionIterator *it = OSCollectionIterator::withCollection(d);
	if (it == NULL) {
		return;
	}
	while (OSSymbol *k = OSDynamicCast(OSSymbol, it->getNextObject())) {
		sweet_blt_prop(svc, "write", k->getCStringNoCopy(), d->getObject(k));
	}
	it->release();
}

bool
AppleCLCD::dsiDcs(const uint8_t *payload, uint32_t len)
{
	if (!fDsiReady || len == 0 || len > 28) {
		return false;
	}
	/* DCS long write (0x39): word count, type, flags last | long; payload padded with 0xff */
	uint8_t pkt[32];
	memset(pkt, 0xff, sizeof(pkt));
	pkt[0] = (uint8_t)len;
	pkt[1] = 0;
	pkt[2] = 0x39;
	pkt[3] = 0xc0;
	memcpy(pkt + 4, payload, len);
	return dsiSend(pkt, (4 + len + 3) & ~3u);
}

/*
 * 0943: one packet (4-byte header [+ payload], a multiple of 4 bytes) through the HW display
 * backend's command transport. One at a time: brightness (blLoop) and refresh rate (setHz) share it.
 */
bool
AppleCLCD::dsiSend(const uint8_t *pkt, uint32_t size)
{
	if (!fDsiReady || size < 4 || size > 32 || (size & 3)) {
		return false;
	}
	if (fDsiLock != NULL) {
		IOLockLock(fDsiLock);
	}
	bool done = nami_fb_hw_dsi_send(pkt, size);
	if (fDsiLock != NULL) {
		IOLockUnlock(fDsiLock);
	}
	return done;
}

static bool
sweet_dsi_host_send(void *ctx, const struct nami_dsi_cmd *cmd)
{
	AppleCLCD *fb = (AppleCLCD *)ctx;
	if (fb == NULL || cmd == NULL || cmd->payload == NULL || cmd->len == 0 || cmd->len > 28u) {
		return false;
	}
	if (cmd->dtype == NAMI_DSI_DCS_SHORT_WRITE) {
		uint8_t pkt[4] = { cmd->payload[0], 0x00u, 0x05u, 0x80u };
		return fb->dsiSend(pkt, sizeof(pkt));
	}
	if (cmd->dtype == NAMI_DSI_DCS_SHORT_WRITE_PARAM) {
		if (cmd->len < 2u) {
			return false;
		}
		uint8_t pkt[4] = { cmd->payload[0], cmd->payload[1], 0x15u, 0x80u };
		return fb->dsiSend(pkt, sizeof(pkt));
	}
	if (cmd->dtype == NAMI_DSI_DCS_LONG_WRITE) {
		return fb->dsiDcs(cmd->payload, cmd->len);
	}
	return false;
}

static void
sweet_dsi_host_sleep_ms(void *ctx __unused, uint32_t ms)
{
	if (ms != 0) {
		IOSleep(ms);
	}
}

#include "nami_sensors.h"

/*
 * DSP-22 / SYS-26: delegate TE2 scanline window programming to the active panel driver
 * (e.g. periph/nami_panel_s6e3hc2.c) over fDsiHost.
 */
static uint32_t sweet_te2_rise, sweet_te2_fall;         /* p te2 RISE FALL: instead of the panel's defaults */

void
AppleCLCD::te2Update(uint32_t hz)
{
	if (!(nami_sensors_als_sync() & 2) || fPanel == NULL || fPanel->set_te2 == NULL) {
		return;
	}
	bool ok = fPanel->set_te2(&fDsiHost, hz, sweet_te2_rise, sweet_te2_fall);
	static uint32_t logs;
	if (logs++ < 4 || !ok) {
		IOLog("SWEET FB: TE2 (%s) %u..%u at %u Hz %s\n",
		    fPanel->name ? fPanel->name : "panel",
		    sweet_te2_fall ? sweet_te2_rise : 0u, sweet_te2_fall, hz,
		    ok ? "sent" : "NO DMA DONE");
	}
}

/*
 * redfin 1186: kern.sweet_fb_sleep_blank (boot-arg sweetfbslp=N), default 0 = as before: at display off the panel
 * keeps its last level (DBV 0x4 after CoreBrightness's backlight 0) and shows the panel buffer (the stale boot frame).
 * 1: display off (RequestPowerChange 0, or p disp off) also blanks the panel on the brightness thread, with the
 * panel's own commands (dsi-panel-s6e3hc2-dvt-dsc-1080p-cmd: the off/lp1 sequences start with DCS 0x28 display off,
 * then 10 ms; post-nolp ends with DCS 0x29 display on): DCS 0x28, 10 ms, DCS 0x51 0x000. No sleep-in (0x10): the
 * panel stays out of sleep, so TE and the MDP's autorefresh keep running and nothing has to be re-initialised.
 * Brightness requests while blanked are only stored. Display on (always, whatever the sysctl says now): two frames
 * for the redraw to reach the panel RAM, DCS 0x29, then the stored level (0x51). klog "SWEET FB sleep-blank on|off".
 */
extern "C" {
/* sweet_fb_sleep_blank (default 1) lives in core/nami_display.c (SYS-12 step 6) */
}

/*
 * redfin 1264: kern.sweet_wakefix (boot-arg sweetwakefix=N, default 2). The "display hang after sleep/wake or a
 * backboardd restart" (kern.sweet_fb_frames stops, swipes not shown, backboardd idle; a second sleep + wake brings it
 * back) is the panel on while iOS's own display is off: `p disp on` (pa wake, 1162) turns the panel on whatever iOS
 * thinks, so with iOS asleep (its last RequestPowerChange was 0) the panel shows the last frame (or the faded black
 * buffer) and CA draws nothing until iOS itself wakes. Reproduced: iOS put to sleep by its power key, then p disp on:
 * frames +0 +0 on two swipes, backboardd idle; pa sleep + pa wake: frames again.
 * A second source, found with r74wake: a touch within ~5 s of a backboardd restart (pa wake's up-swipe) leaves
 * SpringBoard running a 90 Hz display link and sending commits with nothing to draw: vsync notifications delivered
 * 270/270, backboardd's display thread wakes on each, no SwapEnd; touches ignored until a real power off/on. A
 * SpringBoard state, not the display path: no kernel change for it (pa wake should not touch until SpringBoard is up).
 * Bit 0 (1, opt-in: it can race a wake press already in flight, e.g. pa wake's retry): `p disp on` while iOS's own state is off: 1.5 s later, if iOS has not turned its display on meanwhile
 * (an in-flight wake) and the panel is still on, one power key press (60 ms, as 1235's wake press; not within 3 s of
 * the last) so iOS wakes and draws. iOS's state: the last RequestPowerChange (any client), unknown again once the
 * client that sent it closes (a backboardd restart) and before the first one (boot): no press while unknown.
 * Bit 1 (2): watch, klog only: "panel on while iOS's display is off" once per such period (after 3 s), and a stall
 * line (scanout / MDP / queue state) when 3+ swaps came in 1 s with no frame shown (a real display-engine stall).
 * p disp prints iOS's state too. 0 = as before 1264.
 */
extern "C" {
uint32_t sweet_wakefix = 2;
/* nami_hid_key via nami_runtime.h */
}
static struct {
	IOLock        *lock;
	AppleCLCD     *fb;              /* retained while referenced here */
	int            ios;             /* iOS's own display: -1 unknown, 0 off, 1 on (the last RequestPowerChange) */
	int            iosPid;
	uint64_t       iosAbs;
	uint64_t       forcedAbs;       /* the last p disp on that found iOS's display off */
	uint64_t       pressAbs;
	uint32_t       presses, skipped, offOn, stalls;
	thread_call_t  tc;
} sweet_wk = { NULL, NULL, -1, 0, 0, 0, 0, 0, 0, 0, 0, NULL };

static void
sweet_wk_lock_enter(void)
{
	if (sweet_wk.lock == NULL) {
		IOLock *l = IOLockAlloc();
		if (l != NULL && !OSCompareAndSwapPtr(NULL, l, (void * volatile *)&sweet_wk.lock)) {
			IOLockFree(l);
		}
	}
	if (sweet_wk.lock != NULL) {
		IOLockLock(sweet_wk.lock);
	}
}

static void
sweet_wk_lock_exit(void)
{
	if (sweet_wk.lock != NULL) {
		IOLockUnlock(sweet_wk.lock);
	}
}

static uint32_t
sweet_wk_ms(uint64_t since)
{
	uint64_t ns;
	if (since == 0) {
		return 0xffffffffu;
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - since, &ns);
	return ns / NSEC_PER_MSEC > 0xffffffffull ? 0xffffffffu : (uint32_t)(ns / NSEC_PER_MSEC);
}

static const char *
sweet_wk_ios_name_locked(void)
{
	int s = sweet_wk.ios;
	return s < 0 ? "unknown" : s ? "on" : "off";
}

/* 1264: RequestPowerChange from pid: iOS's own display state */
static void
sweet_wk_ios(bool off, int pid)
{
	sweet_wk_lock_enter();
	sweet_wk.iosPid = pid;
	sweet_wk.iosAbs = mach_absolute_time();
	sweet_wk.ios = off ? 0 : 1;
	sweet_wk_lock_exit();
}

static void
sweet_wk_check(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	sweet_wk_lock_enter();
	AppleCLCD *fb = sweet_wk.fb;
	if (fb != NULL) {
		fb->retain();
	}
	sweet_wk_lock_exit();

	bool panelOff = true;
	if (fb != NULL) {
		IOLockLock(fb->fLock);
		panelOff = fb->fPowerOff;
		IOLockUnlock(fb->fLock);
		fb->release();
	}

	sweet_wk_lock_enter();
	const char *skip = NULL;
	if (!(sweet_wakefix & 1)) {
		skip = "kern.sweet_wakefix bit 0 off";
	} else if (sweet_wk.ios != 0 || sweet_wk.iosAbs > sweet_wk.forcedAbs) {
		skip = "iOS changed its display itself";
	} else if (panelOff) {
		skip = "the panel is off again";
	} else if (sweet_wk_ms(sweet_wk.pressAbs) < 3000) {
		skip = "pressed less than 3 s ago";
	}
	if (skip != NULL) {
		sweet_wk.skipped++;
		const char *ios_name = sweet_wk_ios_name_locked();
		sweet_wk_lock_exit();
		IOLog("SWEET FB: wakefix (1264): no power key (%s; iOS display %s)\n", skip, ios_name);
		return;
	}
	sweet_wk.pressAbs = mach_absolute_time();
	uint32_t presses = ++sweet_wk.presses;
	uint32_t ios_ms = sweet_wk_ms(sweet_wk.iosAbs);
	int ios_pid = sweet_wk.iosPid;
	sweet_wk_lock_exit();
	IOLog("SWEET FB: wakefix (1264): panel on (p disp on) with iOS's display off for %u ms (pid %d's RequestPowerChange 0):"
	    " power key so iOS wakes and draws (%u presses)\n", ios_ms, ios_pid, presses);
	nami_hid_key(0, 1);
	IOSleep(60);
	nami_hid_key(0, 0);
}

/* 1264: p disp on */
static void
sweet_wk_forced(AppleCLCD *fb)
{
	sweet_wk_lock_enter();
	if (!(sweet_wakefix & 1) || sweet_wk.ios != 0) {
		sweet_wk_lock_exit();
		return;
	}
	AppleCLCD *old_fb = NULL;
	if (fb != sweet_wk.fb) {
		old_fb = sweet_wk.fb;
		if (fb != NULL) {
			fb->retain();
		}
		sweet_wk.fb = fb;
	}
	if (sweet_wk.tc == NULL) {
		sweet_wk.tc = thread_call_allocate(sweet_wk_check, NULL);
	}
	if (sweet_wk.tc == NULL) {
		sweet_wk_lock_exit();
		OSSafeReleaseNULL(old_fb);
		return;
	}
	sweet_wk.forcedAbs = mach_absolute_time();
	uint64_t dl;
	clock_interval_to_deadline(1500, kMillisecondScale, &dl);
	thread_call_enter_delayed(sweet_wk.tc, dl);
	uint32_t ios_ms = sweet_wk_ms(sweet_wk.iosAbs);
	int ios_pid = sweet_wk.iosPid;
	sweet_wk_lock_exit();
	OSSafeReleaseNULL(old_fb);
	IOLog("SWEET FB: wakefix (1264): p disp on while iOS's display is off (%u ms, pid %d): power key in 1.5 s unless iOS wakes\n",
	    ios_ms, ios_pid);
}

void
AppleCLCD::sleepBlankSend(bool off)
{
	bool ok = true, ok3 = true, did_slpin = false;
	uint32_t wakeWaitMs = 0;
	bool wakeGotFrame = false, wakeTimedOut = false;
	if (fPanel == NULL) {
		IOLockLock(fBlLock);
		fSlpBlanked = off;
		fSlpHave = off;
		IOLockWakeup(fBlLock, &fSlpBlanked, false);
		IOLockUnlock(fBlLock);
		return;
	}
	if (off) {
		/* SYS-26: panel driver executes display-off + zero brightness (e.g. DCS 0x28 + 10ms + 0x51 0). */
		ok = (fPanel->blank != NULL) ? fPanel->blank(&fDsiHost, NAMI_PANEL_BLANK_DISPLAY_OFF) : false;
		fBlHave = 0;                                    /* the level goes out again at wake */
		IOLockLock(fBlLock);
		fSlpBlanked = true;
		fSlpHave = true;
		IOLockWakeup(fBlLock, &fSlpBlanked, false);
		if (nami_rt_param_get(NAMI_RT_FB_SLEEP_BLANK) & 2u) {
			/* DSP-17: wait for sweet_scan_leave() to latch restore-dma0 before pausing autorefresh */
			uint64_t dl;
			clock_interval_to_deadline(80, kMillisecondScale, &dl);
			while (fSlpWant && !fSlpSlpInOk) {
				if (IOLockSleepDeadline(fBlLock, &fSlpSlpInOk, dl, THREAD_UNINT) == THREAD_TIMED_OUT) {
					break;
				}
			}
		}
		bool stillOff = fSlpWant;
		IOLockUnlock(fBlLock);
		if (stillOff && (nami_rt_param_get(NAMI_RT_FB_SLEEP_BLANK) & 2u)) {
			if (fHasHwDpu) {
				nami_fb_hw_autorefresh_set(true, &fSlpAutoRef);
			}
			for (int i = 0; i < 20 && fDsiReady && nami_fb_hw_dsi_busy(); i++) {
				IOSleep(1);
			}
			ok3 = (fPanel->blank != NULL) ? fPanel->blank(&fDsiHost, NAMI_PANEL_BLANK_SLEEP_IN) : false;
			fSlpInHave = true;
			did_slpin = true;
		}
	} else {
		if (fSlpInHave) {
			did_slpin = true;
			ok3 = (fPanel->unblank != NULL) ?
			    fPanel->unblank(&fDsiHost, fHz, NAMI_PANEL_UNBLANK_SLEEP_OUT) : false;
			if (fHasHwDpu) {
				nami_fb_hw_autorefresh_set(false, &fSlpAutoRef);
			}
			fSlpInHave = false;
		}
		/*
		 * DSP-17: keep the panel blanked until the first fresh post-wake frame has
		 * latched on MDP and finished transferring to panel GRAM (700 ms safety bound so the
		 * display can never stay stuck blanked if no swap arrives).
		 */
		uint64_t t0 = mach_absolute_time();
		IOLockLock(fBlLock);
		bool waited = fWakeWaitFrame;
		if (fWakeWaitFrame && !fWakeFrameLatched && !fSlpWant) {
			uint64_t dl;
			clock_interval_to_deadline(700, kMillisecondScale, &dl);
			while (fWakeWaitFrame && !fWakeFrameLatched && !fSlpWant) {
				if (IOLockSleepDeadline(fBlLock, &fWakeFrameLatched, dl, THREAD_UNINT) == THREAD_TIMED_OUT) {
					wakeTimedOut = true;
					break;
				}
			}
		}
		bool aborted = fSlpWant;
		wakeGotFrame = fWakeFrameLatched;
		fWakeWaitFrame = false;
		IOLockUnlock(fBlLock);
		uint64_t wns = 0;
		absolutetime_to_nanoseconds(mach_absolute_time() - t0, &wns);
		wakeWaitMs = (uint32_t)(wns / NSEC_PER_MSEC);
		if (aborted) {
			IOLog("SWEET FB sleep-blank wake aborted (re-locked after %u ms)\n", wakeWaitMs);
			return;
		}
		if (wakeGotFrame && fHasHwDpu) {
			/* Wait for one hardware frame transfer so the fresh frame is settled in panel GRAM. */
			uint32_t fc0 = nami_fb_hw_frame_count();
			for (int i = 0; i < 25 && nami_fb_hw_frame_count() == fc0; i++) {
				IOSleep(1);
			}
			IOSleep(2);
		} else if (!waited) {
			IOSleep(34);                            /* p disp on: keep legacy 2-frame settle */
		}
		ok = (fPanel->unblank != NULL) ?
		    fPanel->unblank(&fDsiHost, fHz, NAMI_PANEL_UNBLANK_DISPLAY_ON) : false;
		(void)nami_pm_event(NAMI_PM_WAKE_STAGE, 3);            /* PWR-20 */
		if (did_slpin) {
			te2Update(fHz);         /* DSP-22: vendor registers do not outlive Sleep In */
		}
		fBlHave = 0;
		IOLockLock(fBlLock);
		fSlpBlanked = false;
		fSlpHave = false;
		IOLockUnlock(fBlLock);
	}
	nami_sensors_display(off ? 0 : 1, off ? 0 : fBlWant, fHz);     /* DSP-22 */
	IOLog("SWEET FB sleep-blank %s (1186/1624/DSP-17/SYS-26: panel %s %s%s; autoref %#x; level %#x %s%u ms)\n",
	    off ? "on" : "off", fPanel->name ? fPanel->name : "?",
	    ok ? "sent" : "NO DMA DONE",
	    did_slpin ? (off ? (ok3 ? ", slpin sent" : ", slpin NO DMA DONE") : (ok3 ? ", slpout sent" : ", slpout NO DMA DONE")) : "",
	    fHasHwDpu ? nami_fb_hw_autorefresh_get() : 0u, fBlWant,
	    off ? "stored, " : (wakeGotFrame ? "follows, frame latched in " : (wakeTimedOut ? "follows, frame TIMEOUT " : "follows, wait ")),
	    wakeWaitMs);
}

void
AppleCLCD::sleepBlank(bool off, bool waitFrame)
{
	if (fBlLock == NULL) {
		return;
	}
	bool want = off && (nami_rt_param_get(NAMI_RT_FB_SLEEP_BLANK) & 1);
	IOLockLock(fBlLock);
	if (want) {
		fWakeWaitFrame = false;
		fWakeFrameLatched = false;
		if (!fSlpWant) {
			fSlpBlanked = false;
			fSlpSlpInOk = false;
		}
		fSlpWant = true;
		fBlReq = true;
		IOLockWakeup(fBlLock, &fBlReq, false);
		IOLockWakeup(fBlLock, &fWakeFrameLatched, false);
	} else {
		fSlpSlpInOk = true;
		if (fSlpWant || fSlpHave) {
			fWakeWaitFrame = waitFrame;
			fWakeFrameLatched = false;
			fWakeFlipBase = fbgpu_flip_count();
		}
		fSlpWant = false;
		fBlReq = true;
		IOLockWakeup(fBlLock, &fBlReq, false);
		IOLockWakeup(fBlLock, &fSlpSlpInOk, false);
	}
	IOLockUnlock(fBlLock);
}

void
AppleCLCD::sleepBlankWaitOff(void)
{
	if (fBlLock == NULL || !(nami_rt_param_get(NAMI_RT_FB_SLEEP_BLANK) & 1)) {
		return;
	}
	IOLockLock(fBlLock);
	uint64_t dl;
	clock_interval_to_deadline(80, kMillisecondScale, &dl);
	while (fSlpWant && !fSlpBlanked && fBlFails < 3) {
		if (IOLockSleepDeadline(fBlLock, &fSlpBlanked, dl, THREAD_UNINT) == THREAD_TIMED_OUT) {
			break;
		}
	}
	IOLockUnlock(fBlLock);
}

void
AppleCLCD::sleepBlankAllowSlpIn(void)
{
	if (fBlLock == NULL) {
		return;
	}
	IOLockLock(fBlLock);
	fSlpSlpInOk = true;
	IOLockWakeup(fBlLock, &fSlpSlpInOk, false);
	IOLockUnlock(fBlLock);
}

void
AppleCLCD::wakeFrameLatched(void)
{
	if (!fWakeWaitFrame || fBlLock == NULL) {
		return;
	}
	IOLockLock(fBlLock);
	if (fWakeWaitFrame && !fWakeFrameLatched) {
		fWakeFrameLatched = true;
		IOLockWakeup(fBlLock, &fWakeFrameLatched, false);
	}
	IOLockUnlock(fBlLock);
}

void
AppleCLCD::blLoop(void *arg)
{
	AppleCLCD *fb = (AppleCLCD *)arg;
	for (;;) {
		IOLockLock(fb->fBlLock);
		while (!fb->fBlReq && fb->fSlpWant == fb->fSlpHave) {
			IOLockSleep(fb->fBlLock, &fb->fBlReq, THREAD_UNINT);
		}
		fb->fBlReq = false;
		uint32_t want = fb->fBlWant;
		bool slp = fb->fSlpWant;        /* 1186 */
		IOLockUnlock(fb->fBlLock);
		if (slp != fb->fSlpHave && fb->fBlFails < 3) {
			fb->sleepBlankSend(slp);
			IOLockLock(fb->fBlLock);
			want = fb->fBlWant;
			bool stillSlp = fb->fSlpHave;
			bool slpChanged = (fb->fSlpWant != fb->fSlpHave);
			IOLockUnlock(fb->fBlLock);
			if (slpChanged || stillSlp) {
				continue;
			}
		}
		if (fb->fSlpHave || want == fb->fBlHave || fb->fBlFails >= 3 || fb->fPanel == NULL ||
		    fb->fPanel->set_brightness == NULL) {
			continue;               /* 1186: blanked: the level is only stored */
		}
		bool ok = fb->fPanel->set_brightness(&fb->fDsiHost, want);
		static uint32_t logs;
		if (logs++ < 12 || !ok) {
			uint32_t dctrl = 0, dstat = 0;
			nami_fb_hw_dsi_status(&dctrl, &dstat);
			IOLog("SWEET BL: panel %s level %#x %s (dsi ctrl %#x status %#x)\n",
			    fb->fPanel->name ? fb->fPanel->name : "?", want, ok ? "set" : "NO DMA DONE",
			    dctrl, dstat);
		}
		if (ok) {
			fb->fBlHave = want;
			fb->fBlFails = 0;
			nami_sensors_display(1, want, fb->fHz);        /* DSP-22 */
		} else if (++fb->fBlFails >= 3) {
			IOLog("SWEET BL: three DSI commands without CMD_DMA_DONE: brightness off for this boot\n");
		}
		/* DSP-17: interruptible frame pacing so sleep/wake DCS 0x28/0x29 never stalls behind a 16 ms delay */
		IOLockLock(fb->fBlLock);
		if (fb->fSlpWant == fb->fSlpHave) {
			uint64_t dl;
			clock_interval_to_deadline(nami_display_hz_to_period_ms(fb->fHz), kMillisecondScale, &dl);
			while (fb->fSlpWant == fb->fSlpHave) {
				if (IOLockSleepDeadline(fb->fBlLock, &fb->fBlReq, dl, THREAD_UNINT) == THREAD_TIMED_OUT) {
					break;
				}
			}
		}
		IOLockUnlock(fb->fBlLock);
	}
}

void
AppleCLCD::blSet(uint32_t level)
{
	if (fBlLock == NULL) {
		return;
	}
	level = nami_panel_clamp_level(&fBlCaps, level, sweet_bl_min);
	IOLockLock(fBlLock);
	fBlWant = level;
	fBlReq = true;
	IOLockWakeup(fBlLock, &fBlReq, false);
	IOLockUnlock(fBlLock);
}

bool
AppleCLCD::blStart(void)
{
	uint32_t on = 1;
	PE_parse_boot_argn("sweetbl_dcs", &on, sizeof(on));
	if (!on) {
		return false;
	}
	if (fPanel == NULL || fPanel->set_brightness == NULL) {
		IOLog("SWEET BL: no pluggable panel driver matched; keeping warm bootloader panel state\n");
		return false;
	}
	if (!fHasHwDpu || !fHwInfo.has_dsi_cmd) {
		return false;   /* SYS-60/79c: DSI transport requires a hardware display backend */
	}
	uint32_t dctrl = 0, dstat = 0, dtrig = 0;
	if (!nami_fb_hw_dsi_init(&dctrl, &dstat, &dtrig)) {
		IOLog("SWEET BL: display backend DSI init failed, skipping\n");
		return false;
	}
	fDsiReady = true;
	fBlLock = IOLockAlloc();
	if (fBlLock == NULL || IOCreateThread(&AppleCLCD::blLoop, this) == NULL) {
		IOLog("SWEET BL: setup failed\n");
		fBlLock = NULL;
		return false;
	}
	{
		uint32_t fbslp = nami_rt_param_get(NAMI_RT_FB_SLEEP_BLANK);
		if (PE_parse_boot_argn("sweetfbslp", &fbslp, sizeof(fbslp))) {
			(void)nami_rt_param_set(NAMI_RT_FB_SLEEP_BLANK, fbslp);        /* 1186 */
		}
	}
	IOLog("SWEET BL: DSI0 ctrl %#x status %#x trig %#x: brightness via panel '%s' (%u..%u)\n",
	    dctrl, dstat, dtrig,
	    fPanel->name ? fPanel->name : "unknown", fBlCaps.min_level, fBlCaps.max_level);
	setProperty("IOMFBBrightnessLevel", (unsigned long long)((fBlCaps.max_nits / 2u) << 16), 32);
	return true;
}

/* CoreBrightness: IOMFBBrightnessLevel, nits as 16.16 */
IOReturn
AppleCLCD::setProperties(OSObject *properties)
{
	OSDictionary *d = OSDynamicCast(OSDictionary, properties);
	OSNumber *n = d ? OSDynamicCast(OSNumber, d->getObject("IOMFBBrightnessLevel")) : NULL;
	sweet_blt_props("AppleCLCD", properties);       /* 1099 */
	if (n == NULL || fBlLock == NULL) {
		return kIOReturnUnsupported;
	}
	uint64_t v = n->unsigned64BitValue();
	setProperty("IOMFBBrightnessLevel", v, 32);
	if ((nami_rt_param_get(NAMI_RT_BL_FIX) & 1) && fBlSvc) {
		/* 1099: CoreBrightness's brightness factor (0..1.0), not nits: the panel follows AppleARMBacklight */
		static uint64_t last = ~0ULL;
		if (v != last) {
			char name[32];
			proc_selfname(name, sizeof(name));
			IOLog("SWEET BL: %s sets IOMFBBrightnessLevel %llu.%02llu (1099: a factor, panel unchanged)\n", name,
			    v >> 16, ((v & 0xffff) * 100) >> 16);
			last = v;
		}
		return kIOReturnSuccess;
	}
	static uint32_t logs;
	if (logs++ < 8) {
		char name[32];
		proc_selfname(name, sizeof(name));
		IOLog("SWEET BL: %s sets IOMFBBrightnessLevel %llu.%02llu nits\n", name, v >> 16, ((v & 0xffff) * 100) >> 16);
	}
	blSet(nami_panel_nits_to_level(&fBlCaps, v, fBlCaps.max_nits));
	return kIOReturnSuccess;
}

/* For CoreBrightness: the service with backlight-control = true (ios-sailfish 0168, topaz 0105). sweetbl=1. */
class AppleARMBacklight : public IOService {
	OSDeclareDefaultStructors(AppleARMBacklight);

public:
	AppleCLCD *fFB;
	bool fNitsDone;
	void publish(uint32_t level);
	void publishNits(uint32_t level);
	void publishCalibration(void);  /* 1100 */
	void publishTrueTone(void);     /* 1298 */
	IOReturn setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE;
	using IOService::copyProperty;
	OSPtr<OSObject> copyProperty(const char *aKey) const APPLE_KEXT_OVERRIDE;      /* 1099: kern.sweet_bl_trace */
	bool serializeProperties(OSSerialize *s) const APPLE_KEXT_OVERRIDE;            /* 1099 */
};

OSDefineMetaClassAndStructors(AppleARMBacklight, IOService);

/* 1099: user-space reads of the brightness services (kern.sweet_bl_trace & 1) */
OSPtr<OSObject>
AppleARMBacklight::copyProperty(const char *aKey) const
{
	OSPtr<OSObject> obj = IOService::copyProperty(aKey);
	if (aKey != NULL) {
		sweet_blt_prop("AppleARMBacklight", "read", aKey, obj ? &*obj : NULL);
	}
	return obj;
}

bool
AppleARMBacklight::serializeProperties(OSSerialize *s) const
{
	sweet_blt_prop("AppleARMBacklight", "read-all", "(all properties)", NULL);
	return IOService::serializeProperties(s);
}

OSPtr<OSObject>
AppleCLCD::copyProperty(const char *aKey) const
{
	OSPtr<OSObject> obj = IOMobileFramebuffer::copyProperty(aKey);
	if (aKey != NULL) {
		sweet_blt_prop("AppleCLCD", "read", aKey, obj ? &*obj : NULL);
	}
	return obj;
}

bool
AppleCLCD::serializeProperties(OSSerialize *s) const
{
	sweet_blt_prop("AppleCLCD", "read-all", "(all properties)", NULL);
	return IOMobileFramebuffer::serializeProperties(s);
}

void
AppleARMBacklight::publish(uint32_t level)
{
	uint32_t max_lvl = (fFB != NULL && fFB->fBlCaps.max_level != 0) ? fFB->fBlCaps.max_level : SWEET_BL_MAX;
	OSDictionary *b = OSDictionary::withCapacity(3);
	OSDictionary *p = OSDictionary::withCapacity(1);
	if (b != NULL && p != NULL) {
		OSNumber *n;
		n = OSNumber::withNumber(0ULL, 32); b->setObject("min", n); OSSafeReleaseNULL(n);
		n = OSNumber::withNumber(max_lvl, 32); b->setObject("max", n); OSSafeReleaseNULL(n);
		n = OSNumber::withNumber(level, 32); b->setObject("value", n); OSSafeReleaseNULL(n);
		p->setObject("brightness", b);
		setProperty("IODisplayParameters", p);
	}
	OSSafeReleaseNULL(b);
	OSSafeReleaseNULL(p);
	publishNits(level);
}

/*
 * redfin 0973 / SYS-26: the panel's luminance in nits from active panel backlight caps
 * (overridden by /backlight max-nit-value in ADT when present). Boot-arg sweetnits=0: none.
 */
#define SWEET_BL_MIN_NITS       2u
static uint32_t
sweet_bl_max_nits(const AppleCLCD *fb = NULL)
{
	static uint32_t cached = 0;
	if (cached != 0) {
		return cached;
	}
	uint32_t v = (fb != NULL && fb->fBlCaps.max_nits != 0) ? fb->fBlCaps.max_nits : SWEET_BL_MAX_NITS;
	IORegistryEntry *bl = IORegistryEntry::fromPath("/backlight", gIODTPlane);
	if (bl != NULL) {
		OSData *prop = OSDynamicCast(OSData, bl->getProperty("max-nit-value"));
		if (prop != NULL && prop->getLength() >= sizeof(uint32_t)) {
			uint32_t dt_nits = 0;
			memcpy(&dt_nits, prop->getBytesNoCopy(), sizeof(dt_nits));
			if (dt_nits >= 50u && dt_nits <= 4000u) {
				v = dt_nits;
			}
		}
		bl->release();
	}
	cached = v;
	return v;
}

void
AppleARMBacklight::publishNits(uint32_t level)
{
	static int on = -1;
	if (on < 0) {
		uint32_t v = 1;
		PE_parse_boot_argn("sweetnits", &v, sizeof(v));
		on = v != 0;
	}
	if (!on) {
		return;
	}
	const uint32_t min_nits = (fFB != NULL && fFB->fBlCaps.min_nits != 0) ? fFB->fBlCaps.min_nits : SWEET_BL_MIN_NITS;
	const uint32_t max_lvl = (fFB != NULL && fFB->fBlCaps.max_level != 0) ? fFB->fBlCaps.max_level : SWEET_BL_MAX;
	const uint32_t max_nits = sweet_bl_max_nits(fFB);
	uint32_t nits = level * max_nits / max_lvl;
	nits = nits < min_nits ? min_nits : nits;
	if (!fNitsDone) {
		const struct {
			const char *key;
			uint32_t value;
		} fixed[] = {
			{ "MinNits", min_nits }, { "MaxNits", max_nits }, { "MaxNitsPanel", max_nits },
			{ "HardwareAccessibleMinNits", min_nits }, { "HardwareAccessibleMaxNits", max_nits },
			/* DSP-19: iOS 27.3 CoreBrightness reads user-accessible-max-nits and digital-dimming-min-nits
			 * via CBIORegistryParser::loadFixedFloat:toDestination: (16.16 fixed-point, as in D421AP ADT). */
			{ "user-accessible-max-nits", max_nits << 16 },
			{ "digital-dimming-min-nits", min_nits << 16 },
			{ "brightness-nits-cap", max_nits },
			{ "DisplayPanelLuminanceMin", min_nits }, { "DisplayPanelLuminanceMid", max_nits / 2 },
			{ "DisplayPanelLuminanceMax", max_nits },
			{ "DisplayProductLuminanceMin", min_nits }, { "DisplayProductLuminanceMid", max_nits / 2 },
			{ "DisplayProductLuminanceMax", max_nits },
		};
		for (unsigned i = 0; i < sizeof(fixed) / sizeof(fixed[0]); i++) {
			setProperty(fixed[i].key, (unsigned long long)fixed[i].value, 32);
		}
		publishCalibration();   /* 1100 */
		fNitsDone = true;
		IOLog("SWEET BL: 0973 nits published: %u..%u nits (sweetnits=0: off)\n", min_nits, max_nits);
	}
	setProperty("brightness-nits", (unsigned long long)nits, 32);
}

/*
 * redfin 1100 (kern.sweet_bl_fix & 8 at boot, default on): the panel luminance CoreBrightness really reads.
 * CBDisplayModuleHIDiOS's Display init (CoreBrightness 0x1af0d8a2c..0x1af0d8c88) takes "backlight-calibration-
 * parameters" from the backlight service (IORegistryEntryCreateCFProperty, no search), a dictionary of numbers read
 * as float: lMaxProduct/lMidProduct/lMinProduct, lMaxPanel/lMidPanel/lMinPanel (nits), current-for-max/mid-backlight,
 * hardware-max-current-limit, milliAmps2NitsScaleFactor. Absent (as with 0973's keys, which it never reads), its panel
 * range stays at the defaults 0..1 nit: backboardd logs "End ramp: ... Lmin = 0.000000, Lmax = 1.000000", "Factor=1
 * ... maxPanel=1.000000 minPanel=0.000000", "Changing nitsCap to 1.000000". At a cold boot auto-brightness turns on
 * at the first ALS sample and ramps to its target clamped to that 1 nit ("Begin ramp: L_target=1.0000 Lmax=1.000000",
 * then backboardd "brightness change:0.000977517 reason:BrightnessSystemDidChange"): DBV 1 of 1023, and every slider
 * position maps to the same 1 nit. After a backboardd restart auto-brightness stays inactive and the slider's
 * DisplayBrightness goes straight to the backlight. D22AP's ADT /backlight has LmaxProduct 674, LmidProduct 155,
 * LminProduct 2 (16.16); here the S6E3HC2 at the 500 nits 0906/0973 assume, mid 155, min 2. The current keys are
 * left out (CoreBrightness keeps its defaults for them, as now).
 */
/*
 * 1101: 1100's dictionary crashed backboardd (NULL deref in CFNumberGetValue, lr = CoreBrightness 0x1af0d8aa4): the
 * Display init does CFNumberGetValue(CFDictionaryGetValue(dict, key), kCFNumberFloatType, &f) WITHOUT a NULL check
 * for nine keys, then divides each by 65536 (16.16 fixed point):
 *   current-for-max-backlight, current-for-mid-backlight, hardware-max-current-limit (mA),
 *   lMaxProduct, lMidProduct, lMinProduct, lMaxPanel, lMidPanel, lMinPanel (nits).
 * Only milliAmps2NitsScaleFactor is checked (left out). All nine are published, as 16.16 integers. Currents: 20 mA
 * at 500 nits, 6.2 mA at 155 (proportional), 25 mA hardware limit; non-zero so no division by zero.
 * kern.sweet_bl_fix & 8 is now live: writing the sysctl publishes or removes the dictionary (then restart
 * backboardd to make CoreBrightness read it again).
 */
static AppleARMBacklight *sweet_bl_service;    /* 1101: for the kern.sweet_bl_fix handler; never released */

void
AppleARMBacklight::publishTrueTone(void)
{
	if (!(nami_rt_param_get(NAMI_RT_BL_FIX) & 32)) {
		if (getProperty("default-whitepoint-type") != NULL) {
			removeProperty("default-whitepoint-type");
		}
		if (getProperty("truetone-strength") != NULL) {
			removeProperty("truetone-strength");
		}
		if (getProperty("blr-cct-warning") != NULL) {
			removeProperty("blr-cct-warning");
		}
		if (getProperty("crgb") != NULL) {
			removeProperty("crgb");
		}
	} else {
		uint32_t wp = 1;
		uint32_t blrWarn = 2700u; /* D421AP ADT /backlight/blr-cct-warning (2700 K, CBU_GetNightShiftCCTRange) */
		static const uint32_t tt[3] = { 0x010e0000u, 0x00c8010eu, 0x00c800c8u };
		OSData *wpd = OSData::withBytes(&wp, sizeof(wp));
		OSData *ttd = OSData::withBytes(tt, sizeof(tt));
		OSData *bwd = OSData::withBytes(&blrWarn, sizeof(blrWarn));
		if (wpd != NULL) {
			setProperty("default-whitepoint-type", wpd);
			wpd->release();
		}
		if (ttd != NULL) {
			setProperty("truetone-strength", ttd);
			ttd->release();
		}
		if (bwd != NULL) {
			setProperty("blr-cct-warning", bwd);
			bwd->release();
		}
		/* DSP-20: AABC::open searches IOService parents from AppleARMBacklight for "crgb" (not NamiHIDALS). */
		setProperty("crgb", 1ULL, 32);
		IOLog("SWEET BL: 1298/DSP-20 True Tone & Night Shift properties published (kern.sweet_bl_fix & 32)\n");
	}
	static const char *const aabKeys[] = {
		"use-AAB-architecture", "aab-constraint-e2", "aab-constraint-emax",
		"aab-constraint-l0b", "aab-constraint-l2", "aab-constraint-lmax",
		"aab-cap-e", "aab-cap-l",
	};
	if (!(nami_rt_param_get(NAMI_RT_BL_FIX) & 64) || fFB == NULL || !fFB->fBlCaps.aab.valid) {
		for (unsigned i = 0; i < sizeof(aabKeys) / sizeof(aabKeys[0]); i++) {
			if (getProperty(aabKeys[i]) != NULL) {
				removeProperty(aabKeys[i]);
			}
		}
		return;
	}
	/* DSP-20 / SYS-26 (kern.sweet_bl_fix & 64, opt-in): AAB constraint & cap curves from active panel driver. */
	const struct nami_panel_aab_caps &aab = fFB->fBlCaps.aab;
	const struct { const char *key; uint32_t val; } aabU32[] = {
		{ "use-AAB-architecture", 1u },
		{ "aab-constraint-e2", aab.e2 },
		{ "aab-constraint-emax", aab.emax },
		{ "aab-constraint-l0b", aab.l0b },
		{ "aab-constraint-l2", aab.l2 },
		{ "aab-constraint-lmax", aab.lmax },
	};
	for (unsigned i = 0; i < sizeof(aabU32) / sizeof(aabU32[0]); i++) {
		OSData *d = OSData::withBytes(&aabU32[i].val, sizeof(aabU32[i].val));
		if (d != NULL) {
			setProperty(aabU32[i].key, d);
			d->release();
		}
	}
	OSData *ce = OSData::withBytes(aab.cap_e, sizeof(aab.cap_e));
	OSData *cl = OSData::withBytes(aab.cap_l, sizeof(aab.cap_l));
	if (ce != NULL) {
		setProperty("aab-cap-e", ce);
		ce->release();
	}
	if (cl != NULL) {
		setProperty("aab-cap-l", cl);
		cl->release();
	}
	IOLog("SWEET BL: DSP-20 AAB constraint/cap tables published (kern.sweet_bl_fix & 64)\n");
}

void
AppleARMBacklight::publishCalibration(void)
{
	publishTrueTone();
	if (!(nami_rt_param_get(NAMI_RT_BL_FIX) & 8)) {
		if (getProperty("backlight-calibration-parameters") != NULL) {
			removeProperty("backlight-calibration-parameters");
			IOLog("SWEET BL: 1101 backlight-calibration-parameters removed (kern.sweet_bl_fix & 8 off)\n");
		} else {
			IOLog("SWEET BL: 1101 backlight-calibration-parameters not published (kern.sweet_bl_fix & 8 off)\n");
		}
		return;
	}
#define SWEET_Q16(milli) ((unsigned long long)(((uint64_t)(milli) << 16) / 1000))
	const uint32_t max_nits = sweet_bl_max_nits(fFB);
	const uint32_t min_nits = (fFB != NULL && fFB->fBlCaps.min_nits != 0) ? fFB->fBlCaps.min_nits : SWEET_BL_MIN_NITS;
	const uint32_t panel_max = (fFB != NULL && fFB->fBlCaps.max_nits != 0) ? fFB->fBlCaps.max_nits : SWEET_BL_MAX_NITS;
	const uint32_t panel_mid = (fFB != NULL && fFB->fBlCaps.mid_nits_milli != 0) ? fFB->fBlCaps.mid_nits_milli : 155000u;
	const uint32_t mid_milli = (max_nits == panel_max) ? panel_mid : (max_nits * 310u);
	const uint32_t cur_max = (fFB != NULL && fFB->fBlCaps.current_max_ua != 0) ? fFB->fBlCaps.current_max_ua : 20000u;
	const uint32_t cur_mid = (fFB != NULL && fFB->fBlCaps.current_mid_ua != 0) ? fFB->fBlCaps.current_mid_ua : 6200u;
	const uint32_t cur_lim = (fFB != NULL && fFB->fBlCaps.current_hw_limit_ua != 0) ? fFB->fBlCaps.current_hw_limit_ua : 25000u;
	const struct {
		const char *key;
		uint32_t milli;         /* value x 1000 */
	} cal[] = {
		{ "current-for-max-backlight", cur_max }, { "current-for-mid-backlight", cur_mid },
		{ "hardware-max-current-limit", cur_lim },
		{ "lMaxProduct", max_nits * 1000 }, { "lMidProduct", mid_milli }, { "lMinProduct", min_nits * 1000 },
		{ "lMaxPanel", max_nits * 1000 }, { "lMidPanel", mid_milli }, { "lMinPanel", min_nits * 1000 },
	};
	OSDictionary *d = OSDictionary::withCapacity(sizeof(cal) / sizeof(cal[0]));
	if (d == NULL) {
		return;
	}
	for (unsigned i = 0; i < sizeof(cal) / sizeof(cal[0]); i++) {
		OSNumber *n = OSNumber::withNumber(SWEET_Q16(cal[i].milli), 32);
		if (n == NULL) {
			d->release();
			return;
		}
		d->setObject(cal[i].key, n);
		n->release();
	}
#undef SWEET_Q16
	setProperty("backlight-calibration-parameters", d);
	d->release();
	IOLog("SWEET BL: 1101 backlight-calibration-parameters published (16.16): lMax/lMid/lMin Panel+Product %u/%u/%u nits, "
	    "current max/mid/limit %u/%u.%u/%u mA\n", max_nits, mid_milli / 1000u, min_nits,
	    cur_max / 1000u, cur_mid / 1000u, (cur_mid % 1000u) / 100u, cur_lim / 1000u);
}

/* 1101: kern.sweet_bl_fix written (sweet_gpu.c): bit 8 takes effect now */
extern "C" void
sweet_bl_fix_changed(void)
{
	if (sweet_bl_service != NULL) {
		sweet_bl_service->publishCalibration();
	}
	(void)nami_hid_sensor_ctl(NAMI_HID_SENSOR_ALS_CHANGED, NULL, 0, NULL, 0);
}

/* brightness-nits (16.16) -> panel level, scaled to active panel caps / ADT max-nit-value */
static uint32_t
sweet_bl_level_for_nits(uint64_t nits_q16)
{
	const AppleCLCD *fb = (sweet_bl_service != NULL && sweet_bl_service->fFB != NULL) ?
	    sweet_bl_service->fFB : sweet_fb_instance;
	const struct nami_panel_backlight_caps *caps = fb != NULL ? &fb->fBlCaps : NULL;
	return nami_panel_nits_to_level(caps, nits_q16, sweet_bl_max_nits(fb));
}

/*
 * ---- GPU-23 / DSP-23: EDR handling on a display without per-pipe SDR DMA dimming (nami.display.edr, default 1) ----
 * On iOS 27.3 (24C69), QuartzCore assumes D421AP honors hardware display EDR scaling (CADeviceDisplaySupportsEDRFactor
 * returns 1 unless OPT[55] CA_DISABLE_DISPLAY_EDR_SCALING is set). When OPT[55]=0, backboardd sends the linear SDR
 * dimming factor (1 / headroom, 16.16 fixed point; 0 when idle) via IOMobileFramebufferSetParameter(param=6) (sel 68)
 * in lockstep with CoreBrightness ramping AppleARMBacklight brightness-nits above DisplayBrightness.Nits.
 * Because SM7250 DMA0 has no CSC/PCC block to dim UI independently of a detached VIG HDR plane:
 *   - Preferred path (NamiMetal.bundle sets OPT[55] CA_DISABLE_DISPLAY_EDR_SCALING=1 in backboardd): QuartzCore dims
 *     SDR UI/controls in linear light inside Metal and sends sel 68 factor=0, so the kernel lets the panel boost to
 *     NitsPhysical for true HDR highlights with properly dimmed controls and zero 10 s jump.
 *   - Kernel fallback (nami.display.edr=1, default): whenever backboardd sends sel 68 param=6 with 0 < factor < 1.0
 *     (i.e. OPT[55]=0, GPU did not dim SDR), clamp AppleARMBacklight to the exact SDR target (req * factor >> 16,
 *     bounded by DisplayBrightness.Nits) and give any detached w30r layer the inverse gamma-domain VIG gain; release
 *     immediately when sel 68 returns to 0 or >= 1.0 (no 10 s hold, works for P010, w30r, and composited HDR).
 *   - Legacy mode (nami.display.edr=2): GPU-23 w30r-only 10 s history hold.
 *   - Off (nami.display.edr=0): panel follows CoreBrightness unconditionally.
 */
extern "C" {
uint32_t sweet_edr = 1;
}
/* x^(1/2.2) for x = 1 + i/8 (i = 0..120, x up to 16), 1.0 = 512 */
static const uint16_t sweet_edr_g22[121] = {
	512, 540, 567, 592, 616, 638, 660, 681, 702, 721, 740, 759, 777, 794, 811, 827, 844, 859, 875, 890, 905, 919,
	934, 948, 961, 975, 988, 1001, 1014, 1027, 1040, 1052, 1064, 1076, 1088, 1100, 1111, 1123, 1134, 1145, 1156,
	1167, 1178, 1188, 1199, 1209, 1220, 1230, 1240, 1250, 1260, 1270, 1279, 1289, 1299, 1308, 1318, 1327, 1336,
	1345, 1354, 1363, 1372, 1381, 1390, 1399, 1407, 1416, 1425, 1433, 1442, 1450, 1458, 1466, 1475, 1483, 1491,
	1499, 1507, 1515, 1523, 1531, 1538, 1546, 1554, 1561, 1569, 1577, 1584, 1592, 1599, 1607, 1614, 1621, 1628,
	1636, 1643, 1650, 1657, 1664, 1671, 1678, 1685, 1692, 1699, 1706, 1713, 1720, 1726, 1733, 1740, 1747, 1753,
	1760, 1767, 1773, 1780, 1786, 1793, 1799, 1805,
};
static struct {
	volatile uint64_t seenAbs;      /* the last flip with an EDR layer on a VIG pipe */
	volatile uint64_t reqQ16;       /* CoreBrightness's latest brightness-nits */
	volatile uint64_t sdrQ16;       /* the panel's level while held */
	volatile uint64_t displayFactorQ16; /* DSP-23: latest IOMFB sel 68 param=6 (DisplayEdr) 16.16 factor */
	volatile uint64_t dbSdrNitsQ16; /* DSP-23: latest DisplayBrightness.Nits (16.16) from CoreBrightness */
	volatile bool     active;
	volatile uint16_t gainQ9;       /* the EDR layer's gamma-domain gain, 512 = 1 */
	struct { uint64_t abs, q16; } hist[128]; /* requests, one per 250 ms (or a lower one sooner): about 30 s */
	uint32_t          hpos;
	uint64_t          histAbs;
	uint32_t          holds, releases;
	volatile uint32_t displayFactorCalls;
	volatile uint32_t lastAppliedLevel;
} sweet_edr_st = { 0, 0, 0, 0, 0, false, 512, {}, 0, 0, 0, 0, 0, 0xffffffffu };

static uint16_t
sweet_edr_gain_q9(uint64_t req, uint64_t sdr)
{
	if (sdr == 0 || req <= sdr) {
		return 512;
	}
	uint64_t i = (req * 8u) / sdr;          /* boost in eighths */
	i = i < 8u ? 0u : i - 8u;
	return sweet_edr_g22[i > 120u ? 120u : i];
}

/* Legacy mode (sweet_edr == 2): end the hold 300 ms after layer gone + request near SDR, or after 10 s */
static void
sweet_edr_maybe_release(uint64_t now)
{
	if (!sweet_edr_st.active) {
		return;
	}
	uint64_t gone = 0;
	absolutetime_to_nanoseconds(now - sweet_edr_st.seenAbs, &gone);
	if (sweet_edr == 2u && gone < 300000000ULL) {
		return;
	}
	if (sweet_edr == 2u && sweet_edr_st.reqQ16 > sweet_edr_st.sdrQ16 * 105u / 100u && gone < 10000000000ULL) {
		return;
	}
	sweet_edr_st.active = false;
	sweet_edr_st.gainQ9 = 512;
	sweet_edr_st.releases++;
	IOLog("SWEET EDR: released (layer gone %llu ms): panel follows CoreBrightness again (%llu nits)\n",
	    gone / 1000000ULL, sweet_edr_st.reqQ16 >> 16);
	if (sweet_bl_service != NULL && sweet_bl_service->fFB != NULL) {
		uint32_t level = sweet_bl_level_for_nits(sweet_edr_st.reqQ16);
		sweet_edr_st.lastAppliedLevel = level;
		sweet_bl_service->fFB->blSet(level);
		sweet_bl_service->publish(level);
	}
}

/* From the backlight's brightness-nits write (or a sel 68 factor change): what the panel gets */
static uint64_t
sweet_edr_applied_nits(uint64_t reqQ16)
{
	uint64_t now = mach_absolute_time();
	sweet_edr_st.reqQ16 = reqQ16;
	uint64_t q = 0;
	nanoseconds_to_absolutetime(250000000ULL, &q);
	uint32_t last = (sweet_edr_st.hpos + 127u) % 128u;
	if (now - sweet_edr_st.histAbs >= q || reqQ16 < sweet_edr_st.hist[last].q16) {
		sweet_edr_st.hist[sweet_edr_st.hpos++ % 128u] = { now, reqQ16 };
		sweet_edr_st.histAbs = now;
	}
	uint32_t mode = sweet_edr;
	if (mode == 0u) {
		if (sweet_edr_st.active) {
			sweet_edr_st.active = false;
			sweet_edr_st.gainQ9 = 512;
			sweet_edr_st.releases++;
			IOLog("SWEET EDR: disabled: panel follows CoreBrightness (%llu.%02llu nits)\n",
			    reqQ16 >> 16, ((reqQ16 & 0xffffu) * 100u) >> 16);
		}
		return reqQ16;
	}
	if (mode == 1u) {
		/* DSP-23: sel 68 param=6 (DisplayEdr) driven clamp; auto-yields when Metal OPT[55] dims SDR (factor=0) */
		uint64_t f = __atomic_load_n(&sweet_edr_st.displayFactorQ16, __ATOMIC_ACQUIRE);
		if (f > 0u && f < 0x10000ULL) {
			uint64_t sdr = (reqQ16 * f) >> 16;
			uint64_t dbSdr = __atomic_load_n(&sweet_edr_st.dbSdrNitsQ16, __ATOMIC_ACQUIRE);
			if (dbSdr != 0u && sdr > dbSdr + 0x10000ULL) {
				sdr = dbSdr;
			}
			if (sdr * 16u < reqQ16) {
				sdr = reqQ16 / 16u;
			}
			bool was = sweet_edr_st.active;
			sweet_edr_st.sdrQ16 = sdr;
			sweet_edr_st.gainQ9 = sweet_edr_gain_q9(reqQ16, sdr);
			sweet_edr_st.active = true;
			if (!was) {
				sweet_edr_st.holds++;
				IOLog("SWEET EDR: sel68 clamp: factor %llu.%04llu, panel held at %llu.%02llu nits (req %llu.%02llu), layer gain %u/512\n",
				    f >> 16, ((f & 0xffffu) * 10000u) >> 16,
				    sdr >> 16, ((sdr & 0xffffu) * 100u) >> 16,
				    reqQ16 >> 16, ((reqQ16 & 0xffffu) * 100u) >> 16,
				    sweet_edr_st.gainQ9);
			}
			return sdr < reqQ16 ? sdr : reqQ16;
		}
		if (sweet_edr_st.active) {
			sweet_edr_st.active = false;
			sweet_edr_st.gainQ9 = 512;
			sweet_edr_st.releases++;
			IOLog("SWEET EDR: sel68 released (factor %llu.%04llu): panel follows CoreBrightness (%llu.%02llu nits)\n",
			    f >> 16, ((f & 0xffffu) * 10000u) >> 16,
			    reqQ16 >> 16, ((reqQ16 & 0xffffu) * 100u) >> 16);
		}
		return reqQ16;
	}
	sweet_edr_maybe_release(now);
	if (!sweet_edr_st.active) {
		return reqQ16;
	}
	sweet_edr_st.gainQ9 = sweet_edr_gain_q9(reqQ16, sweet_edr_st.sdrQ16);
	return reqQ16 < sweet_edr_st.sdrQ16 ? reqQ16 : sweet_edr_st.sdrQ16;
}

/* DSP-23: IOMobileFramebufferSetParameter(param=6 DisplayEdr, count=1, &factor_q16) */
static void
sweet_edr_set_display_factor(uint64_t factorQ16)
{
	uint64_t prev = __atomic_exchange_n(&sweet_edr_st.displayFactorQ16, factorQ16, __ATOMIC_ACQ_REL);
	__atomic_add_fetch(&sweet_edr_st.displayFactorCalls, 1u, __ATOMIC_RELAXED);
	static uint32_t logs;
	if ((sweet_bl_trace & 2u) || (factorQ16 != prev && logs < 8u)) {
		if (factorQ16 != prev) {
			logs++;
		}
		IOLog("SWEET EDR: sel68 DisplayEdr factor %llu.%04llu (raw %#llx, calls %u)\n",
		    factorQ16 >> 16, ((factorQ16 & 0xffffu) * 10000u) >> 16, factorQ16,
		    __atomic_load_n(&sweet_edr_st.displayFactorCalls, __ATOMIC_RELAXED));
	}
	if (sweet_edr == 1u && factorQ16 != prev && sweet_bl_service != NULL && sweet_bl_service->fFB != NULL) {
		uint64_t req = sweet_edr_st.reqQ16;
		if (req != 0u) {
			uint64_t nits_q16 = sweet_edr_applied_nits(req);
			uint32_t level = sweet_bl_level_for_nits(nits_q16);
			if (level != sweet_edr_st.lastAppliedLevel) {
				sweet_edr_st.lastAppliedLevel = level;
				sweet_bl_service->fFB->blSet(level);
				sweet_bl_service->publish(level);
			}
		}
	}
}

/* From a flip with an EDR layer on a VIG pipe (fLock held): start the legacy hold when sweet_edr == 2 */
static void
sweet_edr_seen(uint64_t now)
{
	sweet_edr_st.seenAbs = now;
	if (sweet_edr != 2u || sweet_edr_st.active || sweet_edr_st.reqQ16 == 0) {
		return;
	}
	/*
	 * The SDR level: walking back from now through the requests (one per 250 ms), past the boosted plateau (within
	 * 20% of now), down the ramp while each older request is lower still, to the level the ramp started from. The
	 * lowest request is not it: a wake fades in from 0-2 nits before the SDR plateau. No ramp in 30 s: no boost.
	 */
	uint64_t req = sweet_edr_st.reqQ16, sdr = req, win = 0;
	nanoseconds_to_absolutetime(30000000000ULL, &win);
	uint32_t k = 0;
	bool onRamp = false;
	for (; k < 128u; k++) {
		const auto &h = sweet_edr_st.hist[(sweet_edr_st.hpos + 127u - k) % 128u];
		if (h.abs == 0 || now - h.abs > win || h.q16 == 0) {
			break;
		}
		if (!onRamp) {
			if (h.q16 * 5u >= req * 4u) {
				continue;               /* still on the boosted plateau */
			}
			onRamp = true;
			sdr = h.q16;
			continue;
		}
		if (h.q16 * 100u < sdr * 97u) {
			sdr = h.q16;                /* older and lower: still the ramp */
			continue;
		}
		break;                          /* older and not lower: the plateau the ramp left */
	}
	if (sdr * 16u < req) {
		sdr = req / 16u;                /* at most the gain the table holds (16x): never a black panel */
	}
	sweet_edr_st.sdrQ16 = sdr;
	sweet_edr_st.gainQ9 = sweet_edr_gain_q9(sweet_edr_st.reqQ16, sdr);
	sweet_edr_st.active = true;
	sweet_edr_st.holds++;
	IOLog("SWEET EDR: hold: an EDR layer is on screen; panel held at %llu nits (CoreBrightness asks %llu), layer gain %u/512\n",
	    sdr >> 16, sweet_edr_st.reqQ16 >> 16, sweet_edr_st.gainQ9);
	if (sweet_bl_service != NULL && sweet_bl_service->fFB != NULL) {
		uint32_t level = sweet_bl_level_for_nits(sdr);
		sweet_edr_st.lastAppliedLevel = level;
		sweet_bl_service->fFB->blSet(level);
		sweet_bl_service->publish(level);
	}
}

/* The VIG matrix gain for a layer over S (512 = 1) */
static uint16_t
sweet_edr_layer_gain(const NamiSurface *s)
{
	if (sweet_edr == 0 || s == NULL || !sweet_edr_st.active || __atomic_load_n(&s->edrLayer, __ATOMIC_ACQUIRE) != 1) {
		return 512;
	}
	return sweet_edr_st.gainQ9;
}

IOReturn
AppleARMBacklight::setProperties(OSObject *properties)
{
	OSDictionary *d = OSDynamicCast(OSDictionary, properties);
	OSNumber *b = d ? OSDynamicCast(OSNumber, d->getObject("brightness")) : NULL;
	sweet_blt_props("AppleARMBacklight", properties);       /* 1099 */
	if (d != NULL) {
		/* DSP-23: capture CoreBrightness's explicit SDR Nits target from DisplayBrightness */
		OSDictionary *db = OSDynamicCast(OSDictionary, d->getObject("DisplayBrightness"));
		OSNumber *dn = db ? OSDynamicCast(OSNumber, db->getObject("Nits")) : NULL;
		if (dn != NULL) {
			uint64_t n = dn->unsigned64BitValue();
			uint64_t q16 = (n <= 4096u) ? (n << 16) : n;
			__atomic_store_n(&sweet_edr_st.dbSdrNitsQ16, q16, __ATOMIC_RELEASE);
		}
	}
	if (b == NULL) {
		OSNumber *bn = (d && nami_rt_param_get(NAMI_RT_BL_NITS)) ? OSDynamicCast(OSNumber, d->getObject("brightness-nits")) : NULL;
		if (bn != NULL) {
			uint64_t nits_q16 = sweet_edr_applied_nits(bn->unsigned64BitValue());     /* GPU-23 / DSP-23 */
			uint32_t level = sweet_bl_level_for_nits(nits_q16);
			sweet_edr_st.lastAppliedLevel = level;
			static uint32_t nlogs;
			if (nlogs++ < 8 || (sweet_bl_trace & 1)) {
				IOLog("SWEET BL: backlight brightness-nits %llu.%02llu -> level %u\n",
				    nits_q16 >> 16, ((nits_q16 & 0xffff) * 100) >> 16, level);
			}
			fFB->blSet(level);
			publish(level);
			return kIOReturnSuccess;
		}
		return d ? kIOReturnSuccess : kIOReturnBadArgument;
	}
	int32_t v = (int32_t)b->unsigned32BitValue();
	uint32_t max_lvl = (fFB != NULL && fFB->fBlCaps.max_level != 0) ? fFB->fBlCaps.max_level : SWEET_BL_MAX;
	uint32_t level = v < 0 ? 0 : (uint32_t)v > max_lvl ? max_lvl : (uint32_t)v;
	static uint32_t logs;
	if (logs++ < 8 || (sweet_bl_trace & 1)) {      /* 1099/1100: every one while tracing */
		IOLog("SWEET BL: backlight brightness %u\n", level);
	}
	fFB->blSet(level);
	publish(level);
	return kIOReturnSuccess;
}

static bool sweet_hw_corners_enable_boot(AppleCLCD *fb);
static void sweet_hw_corners_pool_ready(void *fb);
static const struct nami_fb_shell_cb *sweet_fb_shell_cb_get(void);

/* SYS-26 / SYS-79c: Vendor-neutral DPU ops registered with core/nami_display.c when a HW backend probes. */
static int
sweet_dpu_present_surface(void *ctx, const struct nami_dpu_surface *surf)
{
	AppleCLCD *fb = (AppleCLCD *)ctx;
	if (fb == NULL || fb->fPixels == 0) {
		return ENODEV;
	}
	if (surf == NULL || surf->pixels == NULL || surf->width == 0 || surf->height == 0 ||
	    surf->stride < surf->width * 4u) {
		return EINVAL;
	}
	if (surf->modifier != 0 && surf->modifier != NAMI_DISP_MOD_LINEAR) {
		return ENOTSUP;
	}
	if (surf->dst_x >= fb->fWidth || surf->dst_y >= fb->fHeight) {
		return 0;
	}
	uint32_t copy_w = surf->width;
	uint32_t copy_h = surf->height;
	if (copy_w > fb->fWidth - surf->dst_x) {
		copy_w = fb->fWidth - surf->dst_x;
	}
	if (copy_h > fb->fHeight - surf->dst_y) {
		copy_h = fb->fHeight - surf->dst_y;
	}
	uint8_t *dst_base = (uint8_t *)fb->fPixels;
	const uint8_t *src_base = (const uint8_t *)surf->pixels;
	size_t row_bytes = (size_t)copy_w * 4u;
	for (uint32_t y = 0; y < copy_h; y++) {
		memcpy(dst_base + (size_t)(surf->dst_y + y) * fb->fRowBytes + (size_t)surf->dst_x * 4u,
		    src_base + (size_t)y * surf->stride, row_bytes);
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	return 0;
}

static int
sweet_dpu_wait_vsync(void *ctx, uint64_t *ts_abs_out, uint64_t *seq_out)
{
	AppleCLCD *fb = (AppleCLCD *)ctx;
	if (fb == NULL) {
		return ENODEV;
	}
	uint64_t ts = 0;
	uint32_t fc = 0;
	struct nami_fb_vsync_irq_state vs;
	if (nami_fb_hw_vsync_irq_get_state(&vs) && vs.last_abs != 0) {
		ts = vs.last_abs;
		fc = vs.last_fc;
	}
	if (ts == 0) {
		ts = mach_absolute_time();
		if (fb->fHasHwDpu) {
			fc = nami_fb_hw_frame_count();
		}
	}
	if (ts_abs_out != NULL) {
		*ts_abs_out = ts;
	}
	if (seq_out != NULL) {
		*seq_out = fc;
	}
	return 0;
}

static int
sweet_dpu_set_power(void *ctx, bool on)
{
	AppleCLCD *fb = (AppleCLCD *)ctx;
	if (fb == NULL) {
		return ENODEV;
	}
	bool was_off = nami_rt_param_get(NAMI_RT_DISPLAY_OFF) != 0;
	(void)nami_rt_param_set(NAMI_RT_DISPLAY_OFF, on ? 0u : 1u);
	__asm__ volatile ("dsb ishst" ::: "memory");
	if (was_off == on) {
		sweet_hid_touch_set_ready(on);
	}
	fb->sleepBlank(!on, false);
	return 0;
}

static int
sweet_dpu_send_dsi_cmd(void *ctx, const struct nami_dsi_cmd *cmd)
{
	AppleCLCD *fb = (AppleCLCD *)ctx;
	if (fb == NULL || !fb->fDsiReady) {
		return ENODEV;
	}
	if (cmd == NULL || cmd->payload == NULL || cmd->len == 0 || cmd->len > 28u) {
		return EINVAL;
	}
	return sweet_dsi_host_send(ctx, cmd) ? 0 : EIO;
}

uint32_t
AppleCLCD::gpuRowAlign(void) const
{
	uint32_t align = fHwInfo.scanout_align ? fHwInfo.scanout_align : 64u;
	struct nami_display_caps dcaps;
	if (nami_display_caps_get(&dcaps) && dcaps.scanout_align > align) {
		align = dcaps.scanout_align;
	}
	struct nami_gpu_caps gcaps;
	if (nami_gpu_caps_get(&gcaps) && gcaps.min_linear_texture_alignment > align) {
		align = gcaps.min_linear_texture_alignment;
	}
	return align;
}

uint32_t
AppleCLCD::gpuRowBytes(void) const
{
	return nami_display_calc_gpu_rowbytes(fWidth, gpuRowAlign());
}

uint64_t
AppleCLCD::nominalPeriodNs(uint32_t hz) const
{
	uint32_t rate = hz != 0u ? hz : (fHz != 0u ? fHz : 60u);
	return nami_display_refresh_list_period_ns(&fRefreshList, rate);
}

uint32_t
AppleCLCD::nominalPeriodUs(uint32_t hz) const
{
	uint64_t ns = nominalPeriodNs(hz);
	return (uint32_t)((ns + 500ULL) / 1000ULL);
}

void
AppleCLCD::initRefreshRates(void)
{
	struct nami_panel_mode modes[NAMI_PANEL_MAX_MODES];
	uint32_t nmodes = nami_panel_get_modes(modes, NAMI_PANEL_MAX_MODES);
	uint32_t cap_max_hz = 0u;
	struct nami_display_caps dcaps;
	if (nami_display_caps_get(&dcaps)) {
		cap_max_hz = dcaps.max_refresh_hz;
	}
	uint32_t board_hz = 0u;
	(void)nami_board_prop_u32("display-refresh-hz", &board_hz);
	nami_display_build_refresh_list(modes, nmodes, cap_max_hz, board_hz, &fRefreshList);
	fMaxHz = nami_display_refresh_list_max(&fRefreshList);
}

static bool
sweet_dpu_get_caps(void *ctx, struct nami_display_caps *out)
{
	AppleCLCD *fb = (AppleCLCD *)ctx;
	if (fb == NULL || out == NULL) {
		return false;
	}
	bzero(out, sizeof(*out));
	NAMI_ABI_SET(out, NAMI_DISPLAY_CAPS_ABI_VERSION);
	strlcpy(out->driver_name, fb->fHwInfo.driver_name[0] ? fb->fHwInfo.driver_name : "nami-dpu",
	    sizeof(out->driver_name));
	out->panel_width      = fb->fWidth;
	out->panel_height     = fb->fHeight;
	out->logical_width    = fb->fLogicalW;
	out->logical_height   = fb->fLogicalH;
	out->max_refresh_hz   = fb->fMaxHz ? fb->fMaxHz : (fb->fHz ? fb->fHz : 60u);
	uint32_t hw_mods      = fb->fHwInfo.caps_mods | NAMI_DISP_MOD_LINEAR;
	uint32_t en_mods      = (nami_display_enabled_mods() & hw_mods) | NAMI_DISP_MOD_LINEAR;
	if ((hw_mods & NAMI_DISP_MOD_QCOM_UBWC) != 0 && nami_rt_param_get(NAMI_RT_UBWC_DISP) != 0) {
		en_mods |= NAMI_DISP_MOD_QCOM_UBWC;
	}
	out->supported_mods   = hw_mods;
	out->enabled_mods     = en_mods;
	out->scanout_max_pa   = fb->fHwInfo.scanout_max_pa;
	out->scanout_align    = fb->fHwInfo.scanout_align ? fb->fHwInfo.scanout_align : 64u;
	out->scanout_slot_len = nami_display_calc_slot_len(
	    fb->fWidth, fb->fHeight, fb->fLogicalW, fb->fLogicalH,
	    out->scanout_align, hw_mods, nami_surface_scan_mod_boot() != 0);
	out->scanout_carve_pa = fb->fHwInfo.scanout_carve_pa;
	return true;
}

static struct nami_dpu_ops sweet_fb_dpu_ops = {
	NAMI_OPS_INIT(NAMI_DPU_OPS_ABI_VERSION, struct nami_dpu_ops),
	.name            = "nami-fb-dpu",
	.present_surface = sweet_dpu_present_surface,
	.wait_vsync      = sweet_dpu_wait_vsync,
	.set_power       = sweet_dpu_set_power,
	.send_dsi_cmd    = sweet_dpu_send_dsi_cmd,
	.get_caps        = sweet_dpu_get_caps,
};

bool
AppleCLCD::start(IOService *provider)
{
	PE_Video video;

	if (!IOService::start(provider)) {
		return false;
	}
	nami_kpi_pe_current_console(&video);
	fPhys = video.v_baseAddr;
	fWidth = (uint32_t)video.v_width;
	fHeight = (uint32_t)video.v_height;
	fRowBytes = (uint32_t)video.v_rowBytes;
	if (fPhys == 0 || fWidth == 0 || fHeight == 0 || fRowBytes < fWidth * 4) {
		IOLog("SWEET FB: no boot framebuffer\n");
		return false;
	}
	fProvider = provider;
	/* SYS-26 / SYS-60 / SYS-79c: bind shell callbacks and probe the pluggable HW display backend. */
	bzero(&fHwInfo, sizeof(fHwInfo));
	nami_fb_hw_bind_shell(sweet_fb_shell_cb_get(), this);
	fHasHwDpu = (nami_fb_hw_probe(&fHwInfo) == 0);
	if (fHasHwDpu && fHwInfo.driver_name[0] != '\0') {
		sweet_fb_dpu_ops.name = fHwInfo.driver_name;
	}
	int native = 0;
	uint32_t fbx0 = 0, canvas_pt = 0;
	PE_parse_boot_argn("sweetfb_native", &native, sizeof(native));
	PE_parse_boot_argn("sweetfbx", &fbx0, sizeof(fbx0));
	PE_parse_boot_argn("sweetfb_canvas", &canvas_pt, sizeof(canvas_pt));
	if (fbx0 & SWEET_FBX_NATIVE) {
		native = 1;
	}
	fLogicalW = fWidth;
	fLogicalH = fHeight;
	if (!native && fWidth > 0u && fHeight > 0u) {
		if (canvas_pt == 360u) {
			fLogicalW = fWidth;
			fLogicalH = fHeight;
			native = 1;
		} else if (canvas_pt == 390u) {
			fLogicalW = 1170u;
			fLogicalH = 2532u;
		} else if (canvas_pt == 320u) {
			fLogicalW = 960u;
			fLogicalH = 2080u;
		} else if (fWidth <= SWEET_FB_LOGICAL_W && fHeight <= SWEET_FB_LOGICAL_H) {
			fLogicalW = SWEET_FB_LOGICAL_W;
			fLogicalH = SWEET_FB_LOGICAL_H;
		}
	}
	fDotPitch = (fLogicalW == fWidth && fLogicalH == fHeight) ? 476u :
	    (fLogicalW == SWEET_FB_LOGICAL_W && fLogicalH == SWEET_FB_LOGICAL_H) ? SWEET_FB_DOT_PITCH :
	    (uint32_t)((476ULL * fWidth + fLogicalW / 2u) / fLogicalW);
	fOffX = (int32_t)(fLogicalW - fWidth) / 2;
	fOffY = (int32_t)(fLogicalH - fHeight) / 2;
	{
		uint32_t ds = 1;
		PE_parse_boot_argn("sweetmdpds", &ds, sizeof(ds));
		nami_fb_hw_configure_canvas(fWidth, fHeight, fLogicalW, fLogicalH, ds != 0);
	}
	if ((fLogicalW != SWEET_FB_LOGICAL_W || fLogicalH != SWEET_FB_LOGICAL_H) && provider != NULL) {
		/*
		 * DSP-02 / DSP-09 C: IOMobileFramebuffer reads canvas-width/canvas-height from /arm-io/disp0
		 * (our IOService parent) and QuartzCore renders at the published canvas size.
		 */
		OSData *cw = OSData::withBytes(&fLogicalW, sizeof(fLogicalW));
		OSData *ch = OSData::withBytes(&fLogicalH, sizeof(fLogicalH));
		if (cw != NULL) {
			provider->setProperty("canvas-width", cw);
			cw->release();
		}
		if (ch != NULL) {
			provider->setProperty("canvas-height", ch);
			ch->release();
		}
	}
	fCornerRadius = SWEET_DISPLAY_CORNER_DEFAULT;
	PE_parse_boot_argn("sweetfb_corner_radius", &fCornerRadius, sizeof(fCornerRadius));
	if (fCornerRadius > SWEET_DISPLAY_CORNER_MAX) {
		fCornerRadius = SWEET_DISPLAY_CORNER_MAX;
	}
	fCornerExt = fCornerRadius ? sweet_display_corner_extent(fCornerRadius) : 0;
	if (2 * fCornerExt >= fWidth || 2 * fCornerExt >= fHeight) {
		fCornerExt = 0;
	}
	fCornerCov = fCornerExt ? (uint8_t *)IOMallocData((vm_size_t)fCornerExt * fCornerExt) : NULL;
	if (fCornerCov != NULL) {
		uint32_t seg = 0;
		for (uint32_t cy = 0; cy < fCornerExt; cy++) {
			sweet_display_corner_row(fCornerRadius, fCornerExt, cy, &seg, fCornerCov + cy * fCornerExt);
		}
	} else {
		fCornerExt = 0;
	}
	fLock = IOLockAlloc();
	fClients = OSArray::withCapacity(4);
	/* With the GPU (sweetgpu=1) the panel later switches to GPU-aligned rows: map that much. */
	int gpu = 0;
	PE_parse_boot_argn("sweetgpu", &gpu, sizeof(gpu));
	fWantGPU = gpu != 0;
	/* SYS-60 / DSP-24: the GPU's aligned rows need the display's stride register */
	uint32_t gpuRow = gpuRowBytes();
	uint32_t mapRowBytes = fHasHwDpu && gpu && fRowBytes < gpuRow ? gpuRow : fRowBytes;
	fSurface = (NamiSurface *)nami_surface_create_physical(fPhys, fWidth, fHeight, mapRowBytes, SWEET_FB_FORMAT_BGRA);
	fPixels = fSurface != NULL ? nami_surface_kernel_address(fSurface) : 0;
	fWorkLoop = IOWorkLoop::workLoop();
	if (fLock == NULL || fClients == NULL || fPixels == 0 || fWorkLoop == NULL) {
		IOLog("SWEET FB: setup failed\n");
		OSSafeReleaseNULL(fSurface);    /* stays published: also held by the table */
		OSSafeReleaseNULL(fWorkLoop);
		return false;
	}
	fVsync = IOTimerEventSource::timerEventSource(this, &AppleCLCD::vsyncFired);
	if (fVsync == NULL || fWorkLoop->addEventSource(fVsync) != kIOReturnSuccess) {
		IOLog("SWEET FB: no vsync timer\n");
		return false;
	}
	uint32_t hz = 0;
	bool hasHzArg = PE_parse_boot_argn("sweetfb_hz", &hz, sizeof(hz));
	fFlushTicks = (!hasHzArg || hz == 0 || hz >= 60) ? 1 : 60 / hz;
	/* 0943: sweetfb_hz=90 also runs the panel and the ticks at 90 Hz (the DCS command goes out below) */
	PE_parse_boot_argn("sweetfbx", &sweet_fbx, sizeof(sweet_fbx));
	PE_parse_boot_argn("sweetpace", &sweet_pace, sizeof(sweet_pace));      /* 0977 */
	PE_parse_boot_argn("sweetpace_min", &sweet_pace_min, sizeof(sweet_pace_min));      /* 0983 */
	PE_parse_boot_argn("sweetswapdone", &sweet_swapdone, sizeof(sweet_swapdone));      /* 0987 */
	PE_parse_boot_argn("sweetvsync", &sweet_vsync, sizeof(sweet_vsync));      /* 0995 */
	PE_parse_boot_argn("sweetvsync_lead", &sweet_vsync_lead, sizeof(sweet_vsync_lead));
	PE_parse_boot_argn("sweetvsyncphase", &sweet_vsyncphase, sizeof(sweet_vsyncphase));             /* 1049 */
	PE_parse_boot_argn("sweetvsyncphasegrid", &sweet_vsyncphase_grid, sizeof(sweet_vsyncphase_grid));
	if (sweet_vsyncphase || sweet_vsyncphase_grid) {
		IOLog("SWEET FB: vsync phase %u us, grid %u (1049: ticks US before CA's display-link grid; grid 0 auto, "
		    "<= 1000 Hz, else ns)\n", sweet_vsyncphase, sweet_vsyncphase_grid);
	}
	PE_parse_boot_argn("sweetfb_refresh", &sweet_fb_refresh, sizeof(sweet_fb_refresh));
	if (sweet_fbx & SWEET_FBX_VSYNC) {
		sweet_vsync |= SWEET_VSYNC_CRIT | SWEET_VSYNC_CAL;     /* 0995: sweetfbx 0x10 (the cmdline is nearly full) */
	}
	if (sweet_fbx & SWEET_FBX_VRR) {
		sweet_fb_vrr = 3;                                       /* 0998: sweetfbx 0x80 */
		if (sweet_fb_refresh == 0) {
			sweet_fb_refresh = 1;
		}
	}
	if ((sweet_fbx & SWEET_FBX_REFRESH) && sweet_fb_refresh == 0) {
		sweet_fb_refresh = 1;                                   /* 0995: sweetfbx 0x20 */
	}
	/* 1321: lock display timer to the panel's real measured refresh rate by default */
	sweet_vlock = 1;
	sweet_vsync |= SWEET_VSYNC_CRIT | SWEET_VSYNC_CAL | SWEET_VSYNC_PERIOD;
	sweet_fb_refresh = 1;
	if (sweet_vsync_lead > 5000) {
		sweet_vsync_lead = 5000;
	}
	if (sweet_vsync || sweet_vsync_lead != 500) {
		IOLog("SWEET FB: vsync %#x lead %u us (0995: 1 no timer slop, 4 measured period; 2 and the lead unused since DSP-08)\n",
		    sweet_vsync, sweet_vsync_lead);
	}
	if (sweet_swapdone) {
		IOLog("SWEET FB: swapdone %#x (0987: 1 tick at swap done, 2 trace)\n", sweet_swapdone);
	}
	fPaceTimer = IOTimerEventSource::timerEventSource(this, &AppleCLCD::paceFired);
	if (fPaceTimer != NULL && fWorkLoop->addEventSource(fPaceTimer) != kIOReturnSuccess) {
		fPaceTimer->release();
		fPaceTimer = NULL;
	}
	if (sweet_pace) {
		IOLog("SWEET FB: pace %u min %u us (0983 modes: 1 hold, 2 at SwapEnd, 3 max(SwapEnd, last+min), 4 quiet; +16 gate)%s\n",
		    sweet_pace, sweet_pace_min, fPaceTimer ? "" : " (no pace timer)");
	}
	fHwHz = 60;
	fHz = 60;
	fMaxHz = 60;
	sweet_fb_hz = fHz;     /* 1060 */
	fDsiLock = IOLockAlloc();
	fVsync->setTimeoutUS(SWEET_FB_VSYNC_US);
	/*
	 * 0149: panel copies on their own thread. On the vsync tick a GPU present waited ~30 ms behind the render
	 * server's GPU jobs, delaying the next vsync notification and capping the panel at ~18 updates/s.
	 */
	fPresentRec = (uint8_t *)IOMallocData(SWEET_FB_SWAP_REC_SIZE);
	int pt = 1;
	PE_parse_boot_argn("sweetfb_thread", &pt, sizeof(pt));
	/* 0944: sweetfbx & 4 (needs the present thread) */
	fQ = pt ? (uint8_t *)IOMallocData(2 * SWEET_FB_SWAP_REC_SIZE) : NULL;    /* 0946: always, for p fbx */
	if (pt && fPresentRec != NULL && IOCreateThread(&AppleCLCD::presentLoop, this) != NULL) {
		fPresentThread = true;
		fSwapQ = fQ != NULL && (sweet_fbx & SWEET_FBX_SWAPQ);
	}
	if ((sweet_fbx & SWEET_FBX_SWAPQ) && !fSwapQ) {
		IOLog("SWEET FB: sweetfbx 0x4 needs the present thread (sweetfb_thread): off\n");
	}

	setProperty(kIOUserClientClassKey, "IOMobileFramebufferUserClient");
	setProperty("external", false);
	setProperty("SupportRelbufInfoCb", 1ULL, 32);  /* GPU-26: enables IOMobileFramebufferRelbufInfo (type 7; SWEET_FB_NOTIFY_RELBUF) */
	/*
	 * 0925: a dictionary, as on an iPhone's AppleCLCD. VideoToolbox's FigGetAlignmentForIOSurfaceOutputToDisplayService
	 * takes CFDictionaryGetValue(property, "PlaneBaseAlignmentLinear"): on a number mediaserverd died
	 * ("-[__NSCFNumber objectForKey:]: unrecognized selector") whenever Camera.app's preview started.
	 */
	OSDictionary *align = OSDictionary::withCapacity(1);
	OSNumber *linear = OSNumber::withNumber((uint64_t)gpuRowAlign(), 32);
	if (align != NULL && linear != NULL) {
		align->setObject("PlaneBaseAlignmentLinear", linear);
		setProperty("DisplayPipePlaneBaseAlignment", align);
	}
	OSSafeReleaseNULL(linear);
	OSSafeReleaseNULL(align);
	publishSourceLimits();          /* 0990: sweetiomfbprops=1 */
	{
		uint32_t sc = 1;
		PE_parse_boot_argn("sweetscaling", &sc, sizeof(sc));
		publishScalingLimits(sc != 0);
	}
	if (sweet_blt_lock == NULL) {
		sweet_blt_lock = IOSimpleLockAlloc();   /* 1099 */
	}
	PE_parse_boot_argn("sweetbltrace", &sweet_bl_trace, sizeof(sweet_bl_trace));
	{
		uint32_t blf = nami_rt_param_get(NAMI_RT_BL_FIX);
		if (PE_parse_boot_argn("sweetblfix", &blf, sizeof(blf))) {
			(void)nami_rt_param_set(NAMI_RT_BL_FIX, blf);
		}
		uint32_t bln = nami_rt_param_get(NAMI_RT_BL_NITS);
		if (PE_parse_boot_argn("sweetblnits", &bln, sizeof(bln))) {
			(void)nami_rt_param_set(NAMI_RT_BL_NITS, bln);
		}
	}
	PE_parse_boot_argn("sweetblmin", &sweet_bl_min, sizeof(sweet_bl_min));
	/* SYS-26: select the matching pluggable panel driver. */
	fDsiHost.ctx = this;
	fDsiHost.send_cmd = sweet_dsi_host_send;
	fDsiHost.sleep_ms = sweet_dsi_host_sleep_ms;
	{
		char board_panel[64] = "";
		IORegistryEntry *nb = IORegistryEntry::fromPath("/chosen/nami-board", gIODTPlane);
		if (nb != NULL) {
			OSData *pp = OSDynamicCast(OSData, nb->getProperty("display-panel"));
			if (pp == NULL) {
				pp = OSDynamicCast(OSData, nb->getProperty("panel"));
			}
			if (pp != NULL && pp->getLength() > 0) {
				size_t n = pp->getLength();
				if (n >= sizeof(board_panel)) {
					n = sizeof(board_panel) - 1u;
				}
				memcpy(board_panel, pp->getBytesNoCopy(), n);
				board_panel[n] = '\0';
			}
			nb->release();
		}
		struct nami_panel_probe_info pinfo;
		bzero(&pinfo, sizeof(pinfo));
		pinfo.board_panel    = board_panel[0] ? board_panel : NULL;
		pinfo.board_codename = nami_board_codename();
		pinfo.panel_width    = fWidth;
		pinfo.panel_height   = fHeight;
		fPanel = nami_panel_select(&pinfo);
		(void)nami_panel_get_backlight_caps(&fBlCaps);
		if (fPanel != NULL) {
			IOLog("SWEET FB: panel '%s' (%s) bound (bl %u..%u, %u..%u nits)\n",
			    fPanel->name ? fPanel->name : "unknown",
			    fPanel->compatible ? fPanel->compatible : "none",
			    fBlCaps.min_level, fBlCaps.max_level, fBlCaps.min_nits, fBlCaps.max_nits);
		} else {
			IOLog("SWEET FB: no panel driver matched (registered=%u); keeping warm bootloader panel state\n",
			    nami_panel_registered_count());
		}
	}
	/* DSP-24: build supported refresh-rate list from panel modes, DPU caps, and board config. */
	initRefreshRates();
	fHz = nami_display_refresh_list_pick(&fRefreshList, hz, hasHzArg);
	sweet_fb_hz = fHz;
	fVsync->setTimeoutUS(nominalPeriodUs());
	if (blStart()) {
		uint32_t blOn = 0;
		PE_parse_boot_argn("sweetbl", &blOn, sizeof(blOn));
		AppleARMBacklight *bl = blOn ? OSTypeAlloc(AppleARMBacklight) : NULL;
		if (bl != NULL && bl->init() && bl->attach(this)) {
			bl->fFB = this;
			sweet_bl_service = bl;  /* 1101 */
			bl->retain();
			bl->setProperty("backlight-control", true);
			if (nami_rt_param_get(NAMI_RT_BL_NITS)) {
				bl->setProperty("new-backlight-architecture", true);
				if (fBlCaps.marketing_table != NULL && fBlCaps.marketing_table_len > 0) {
					OSData *mktd = OSData::withBytes(fBlCaps.marketing_table,
					    (unsigned int)(fBlCaps.marketing_table_len * sizeof(uint32_t)));
					if (mktd != NULL) {
						bl->setProperty("backlight-marketing-table", mktd);
						mktd->release();
					}
				}
			}
			bl->publish(fBlCaps.max_level / 2u);
			bl->registerService();
			fBlSvc = true;
			if (nami_rt_param_get(NAMI_RT_BL_FIX) & 2) {
				setProperty("IOMFBBrightnessLevel", 1ULL << 16, 32);   /* 1099: a lit display's factor */
			}
			IOLog("SWEET BL: AppleARMBacklight published (sweetbl=1); 1099 kern.sweet_bl_fix %#x kern.sweet_bl_trace %#x\n",
			    nami_rt_param_get(NAMI_RT_BL_FIX), sweet_bl_trace);
		}
		OSSafeReleaseNULL(bl);
	}
	if (fHz != fHwHz && !setHz(fHz, true)) {
		IOLog("SWEET FB: sweetfb_hz=%u: no %u Hz switch: %u Hz\n", fHz, fHz, fHwHz);
		fHz = fHwHz;
		sweet_fb_hz = fHz;      /* 1060 */
		fVsync->setTimeoutUS(nominalPeriodUs());
	}
	if (fHasHwDpu && fFcPeriod == 0) {
		(void)measureFcPeriod(16);
	}
	if (sweet_fbx & SWEET_FBX_MODES) {
		publishModes();
	}
	if (sweet_fb_refresh != 0) {
		/* 0995 / DSP-02: publish measured INTF1 period when available so IOMFBDisplayRefresh matches TimingElements */
		uint64_t rns = 0;
		if (sweet_fb_refresh > 1000) {
			rns = sweet_fb_refresh;
		} else if (fFcPeriod != 0) {
			absolutetime_to_nanoseconds(fFcPeriod, &rns);
		} else {
			rns = nominalPeriodNs();
		}
		publishRefresh(rns);
	}
	sweet_fb_instance = this;
	PE_parse_boot_argn("sweetwakefix", &sweet_wakefix, sizeof(sweet_wakefix));  /* 1264 */
	if (fHasHwDpu) {
		/*
		 * SYS-22 / SYS-26 / SYS-44 / SYS-79c / DSP-24: register shell DPU wrapper only as fallback
		 * so a hardware DPU kext that registered earlier (e.g. ExynosDisplayDECON) keeps its ops & caps.
		 */
		fOwnsDpuReg = (nami_dpu_register_fallback(&sweet_fb_dpu_ops, this) == 0);
		nami_surface_scan_reserve();    /* 0979: the scanout slots' memory before userland (sweetscanout) */
		{
			uint32_t sc = 0;
			PE_parse_boot_argn("sweetcorners", &sc, sizeof(sc));
			if (sc != 0) {
				if (!sweet_hw_corners_enable_boot(this)) {
					/* the strips live in the GPU pool: once more when its driver is there */
					(void)nami_gpu_pool_on_ready(sweet_hw_corners_pool_ready, this);
				}
			}
			uint32_t sd = 2;
			if (PE_parse_boot_argn("sweetdither", &sd, sizeof(sd)) && sd <= 2) {
				nami_fb_hw_set_dither_boot(sd);
			}
		}
		if (nami_surface_scan_mode() == 1) {
			sweet_scan_set(this, true, "boot-arg sweetscanout=1");  /* 0976 */
		} else if (nami_surface_scan_mode() == 2) {
			sweet_scan_auto_armed = true;   /* 1046: on at the first slot surface's swap (AppleCLCD::swap) */
		}
		IOLog("SWEET SCANOUT: sweetscanout=%u (1046: 0 off, 1 on at start, 2 = default: on at the first slot swap, "
		    "3 slots only)%s\n", nami_surface_scan_mode(), sweet_scan_auto_armed ? ": auto armed" : "");
	} else {
		/* SYS-26 / SYS-79c: warm linear framebuffer fallback when no HW display backend is registered. */
		nami_dpu_warm_fb_configure((void *)fPixels, fPhys, fWidth, fHeight, fRowBytes);
		IOLog("SWEET FB: no HW display backend registered; using warm linear framebuffer fallback (%ux%u linear)\n",
		    fWidth, fHeight);
	}
	IOLog("SWEET FB: sweetfbx %#x, panel %u Hz\n", sweet_fbx, fHz);
	registerService();
	IOLog("SWEET FB: AppleCLCD %ux%u stride %u at 0x%llx, default surface %u, presented as %ux%u (%u ppi)\n",
	    fWidth, fHeight, fRowBytes, fPhys, fSurface->id, fLogicalW, fLogicalH, fDotPitch);
	if (fHasHwDpu && fHwInfo.has_vsync_irq) {
		/* DSP-08 step 6: hardware vsync IRQ ticks by default; boot-arg sweetvirq=0|2 overrides. */
		uint32_t vm = 1;
		PE_parse_boot_argn("sweetvirq", &vm, sizeof(vm));
		if (vm != 0 && nami_fb_hw_vsync_irq_set_mode((int)vm) != 0) {
			IOLog("SWEET VIRQ: boot mode %u failed: timer ticks\n", vm);
		}
	}
	return true;
}

extern "C" void
sweet_fb_logical_size(uint32_t *w, uint32_t *h)
{
	AppleCLCD *fb = sweet_fb_instance;
	if (w != NULL) {
		*w = (fb != NULL && fb->fLogicalW != 0) ? fb->fLogicalW : SWEET_FB_LOGICAL_W;
	}
	if (h != NULL) {
		*h = (fb != NULL && fb->fLogicalH != 0) ? fb->fLogicalH : SWEET_FB_LOGICAL_H;
	}
}

static uint64_t sweet_fb_swap_count;
/*
 * 1035 (kern.sweet_fb_early_retire): the swap the present thread is presenting (accepted onto the ring when present()
 * returns shown), and the 5 s counters: retired at acceptance, SwapWait polls answered busy / done / stale (pending
 * over 100 ms: done), present-thread re-kicks from the vsync tick. All with the fLock.
 */
static bool sweet_er_presenting;
static uint32_t sweet_er_presenting_id;
static uint32_t sweet_er_acc, sweet_er_busy, sweet_er_done, sweet_er_stale, sweet_er_kick;

IOReturn
AppleCLCD::resumeVsyncAction(OSObject *target, void *arg0 __unused, void *arg1 __unused,
    void *arg2 __unused, void *arg3 __unused)
{
	AppleCLCD *fb = (AppleCLCD *)target;
	if (fb != NULL && fb->fVsync != NULL && !fb->fPowerOff) {
		fb->fNextVsync = 0;
		fb->fVsync->setTimeoutUS(fb->nominalPeriodUs());
	}
	return kIOReturnSuccess;
}

void
AppleCLCD::resumeVsync(void)
{
	if (fWorkLoop != NULL) {
		fWorkLoop->runAction(&AppleCLCD::resumeVsyncAction, this);
	}
}

/*
 * 1310: the ticks again after an idle stop (kern.sweet_wake_opt 0x4), display on or off (an off needs its fade ticks;
 * 1299 pauses them after the fade as before). Runs on the work loop like resumeVsyncAction (vsyncFired is a work-loop
 * timer: the gate orders this against a tick that is deciding to stop).
 */
IOReturn
AppleCLCD::vidleResumeAction(OSObject *target, void *arg0 __unused, void *arg1 __unused,
    void *arg2 __unused, void *arg3 __unused)
{
	AppleCLCD *fb = (AppleCLCD *)target;
	if (fb == NULL || fb->fVsync == NULL) {
		return kIOReturnSuccess;
	}
	IOLockLock(fb->fLock);
	bool idle = fb->fVsyncIdle;
	fb->fVsyncIdle = false;
	fb->fVidleKickAbs = mach_absolute_time();
	IOLockUnlock(fb->fLock);
	if (idle) {
		(void)nami_rt_param_add(NAMI_RT_VSYNC_IDLE_RESUMES, 1);
		fb->fNextVsync = 0;
		fb->fVsync->setTimeoutUS(fb->nominalPeriodUs());
	}
	return kIOReturnSuccess;
}

void
AppleCLCD::vidleKick(void)
{
	if (__improbable(fVsyncIdle) && fWorkLoop != NULL) {
		fWorkLoop->runAction(&AppleCLCD::vidleResumeAction, this);
	}
}

void
AppleCLCD::vsyncFired(OSObject *owner, IOTimerEventSource *sender)
{
	AppleCLCD *fb = (AppleCLCD *)owner;
	uint64_t now = mach_absolute_time();
	nami_stall_beat(SWEET_STALL_FB, "fb:lock");     /* 1311 */
	IOLockLock(fb->fLock);
	if (fb->fPowerOff && (nami_rt_param_get(NAMI_RT_PM_IDLE_FLAGS) & 1)) {
		uint32_t step = fb->fFadeStep;
		if (step <= 6) {
			fb->fFadeStep = step + 1;
		}
		if (step < 6) {
			sender->setTimeoutUS(fb->nominalPeriodUs());
		} else {
			fb->fVsyncPaused = true;
			nami_stall_idle(SWEET_STALL_FB, "fb:paused (display off)");   /* 1311 */
		}
		IOLockUnlock(fb->fLock);
		if (step <= 6) {
			for (uint32_t y = 0; y < fb->fHeight; y++) {
				volatile uint32_t *row = (volatile uint32_t *)(fb->fPixels + (uint64_t)y * fb->fRowBytes);
				for (uint32_t x = 0; x < fb->fWidth; x++) {
					row[x] = step < 6 ? (row[x] >> 1) & 0x7f7f7f7f : 0;
				}
			}
		}
		return;
	}
	if (__improbable(nami_rt_param_get(NAMI_RT_WAKE_OPT) & 4) && !fb->fPowerOff) {
		/*
		 * 1310: no swap for kern.sweet_vsync_idle_ms, no client with vsync notifications on (CA turns them on while it
		 * animates and, with CA_FORCE_TIMER, starts a frame only on one), nothing waiting to be shown: no re-arm.
		 * swap(), notifications on, a display change and the fDirty setters outside a tick restart it (vidleKick).
		 */
		uint64_t idle_abs, last = fb->fStLastSwap > fb->fVidleKickAbs ? fb->fStLastSwap : fb->fVidleKickAbs;
		nanoseconds_to_absolutetime((uint64_t)nami_rt_param_get(NAMI_RT_VSYNC_IDLE_MS) * NSEC_PER_MSEC, &idle_abs);
		if (last != 0 && now - last >= idle_abs && !fb->fDirty && !fb->fPresentReq && fb->fQn == 0 &&
		    !fb->fPaceOwed && !fbgpu_busy()) {
			if (fb->vsyncOn()) {
				(void)nami_rt_param_add(NAMI_RT_VSYNC_IDLE_HELD, 1);
			} else {
				fb->fVsyncIdle = true;
				nami_stall_idle(SWEET_STALL_FB, "fb:vsync idle");     /* 1311 */
				(void)nami_rt_param_add(NAMI_RT_VSYNC_IDLE_PAUSES, 1);
				IOLockUnlock(fb->fLock);
				return;
			}
		}
	}
	IOLockUnlock(fb->fLock);
	uint64_t count = ++fb->fVsyncCount;
	fb->fLastTickAbs = now;
	nami_fb_hw_vsync_irq_note_tick(now, fb->fVsyncAbs, !fb->fPowerOff, sweet_virq_in_irq);     /* DSP-08 */
	/*
	 * Fixed-rate ticks: re-arm from the previous deadline before any work.
	 * Re-arming 16.7 ms after the panel copy made "60 Hz" vsync run at
	 * ~40 Hz with jitter, and backboardd paces its frames on it.
	 */
	if (fb->fVsyncAbs == 0) {
		nanoseconds_to_absolutetime(fb->nominalPeriodNs(), &fb->fVsyncAbs);
		fb->fNextVsync = now;
	}
	if (sweet_vsyncphase != 0 && fb->fPhasePeriodAbs != 0) {
		/* 1049: how late this tick woke after its grid deadline */
		uint64_t late = now > fb->fNextVsync ? now - fb->fNextVsync : 0;
		sweet_vphase_ticks++;
		sweet_vphase_late_abs += late;
		if (late > sweet_vphase_late_max) {
			sweet_vphase_late_max = late;
		}
	}
	fb->fNextVsync += fb->fVsyncAbs;
	if (fb->fNextVsync <= now) {
		fb->fNextVsync = now + fb->fVsyncAbs;
	}
	if (sweet_vsyncphase != 0) {
		fb->fNextVsync = fb->vsyncPhaseNext(now);	/* 1049: US before CA's grid, not on the panel's edges */
	} else if ((sweet_fbx & SWEET_FBX_SWAPQ) || sweet_vlock) {
		fb->fPhasePeriodAbs = 0;
		if (sweet_virq_in_irq) {
			fb->irqRefresh();       /* DSP-08: the IRQ places the ticks; the period from its edges */
		}
		/*
		 * DSP-08 step 6: timer ticks (IRQ masked while the timer owns the tick, the 2-frame watchdog, boot-arg
		 * sweetvirq=0) free-run on the period; phaseTick / phaseFrameCount's polled-edge calibration is retired.
		 */
	} else {
		fb->fPhasePeriodAbs = 0;
	}
	if (sweet_vsync & SWEET_VSYNC_CRIT) {
		sender->wakeAtTime(kIOTimeOptionsSweetCritical, fb->fNextVsync, 0);    /* 0995: no coalescing slop */
	} else {
		sender->wakeAtTime(fb->fNextVsync);
	}
	SWEET_WHERE(SWEET_STALL_FB, "fb:flip_poll");    /* 1311 */
	fbgpu_flip_ready();	/* 0905: a finished frame in the back buffer goes on screen at this vsync */
	if (fb->fWakeWaitFrame && fbgpu_flip_count() != fb->fWakeFlipBase) {
		fb->wakeFrameLatched();
	}
	SWEET_WHERE(SWEET_STALL_FB, "fb:present_poll");
	fbgpu_poll();	/* 0943: blit->fence latency */
	SWEET_WHERE(SWEET_STALL_FB, "fb:statLine");
	fb->statLine(now);		/* 0943: every 5 s, the frame statistics */
	SWEET_WHERE(SWEET_STALL_FB, "fb:wk_tick");
	sweet_wk_tick(fb, now);		/* 1264 */
	SWEET_WHERE(SWEET_STALL_FB, "fb:notify");
	if ((sweet_fb_early_retire & 2) && fb->fSwapQ) {
		/* 1035: the flip latched at the TE this tick follows: a put-off queued frame is tried now, not 1 ms later */
		IOLockLock(fb->fLock);
		if (fb->fQn != 0 && fb->fQRetry != 0) {
			fb->fQRetry = 0;
			sweet_er_kick++;
			IOLockWakeup(fb->fLock, &fb->fPresentReq, true);
		}
		IOLockUnlock(fb->fLock);
	}
	/*
	 * CA::WindowServer::IOMFBServer::vsync_callback(fb, a1, a2, a3, refcon): a1 only goes to kdebug, a2 is
	 * the vsync's host time and a2 + a3 the next one (a3 = the refresh period, also CA's CVTimeStamp
	 * videoRefreshPeriod). a3 was 0: CA saw every frame's deadline as already past.
	 */
	IOLockLock(fb->fLock);
	bool send = true;
	uint32_t mode = sweet_pace & 7;
	if ((mode == 2 || mode == 3) && !fb->fPowerOff && fb->fPaceLastAbs != 0 && now - fb->fPaceLastAbs < fb->paceMinAbs()) {
		/* 0983: a notification went out at a SwapEnd less than MIN ago */
		fb->fPaceSkipped++;
		send = false;
	} else if (mode == 4 && !fb->fPowerOff) {
		/* 0983 quiet: one only when CA has them on and none went out for 100 ms */
		uint64_t dog;
		nanoseconds_to_absolutetime(100 * NSEC_PER_MSEC, &dog);
		send = fb->vsyncOn() && (fb->fPaceLastAbs == 0 || now - fb->fPaceLastAbs >= dog);
		fb->fPaceDog += send;
		fb->fPaceSkipped += !send;
	}
	if (mode == 1 && !fb->fPowerOff) {
		/* 0977: CA still drawing the frame the last tick started (no SwapEnd since), frames flowing: hold this one */
		bool flowing = fb->fStLastSwap != 0 && now - fb->fStLastSwap < 3 * fb->fVsyncAbs;
		if (fb->fPaceOwed) {
			fb->fPaceOwed = false;  /* no SwapEnd took it: this tick goes, as it would have */
			fb->fPaceLapsed++;
		} else if (flowing && !fb->fPaceSwapped && fb->vsyncOn()) {
			fb->fPaceOwed = true;
			fb->fPaceOwedCount = count;
			fb->fPaceHeld++;
			send = false;
		}
	}
	SWEET_TRACE(SWT_VSYNC, count, send, mode | (sweet_vsync << 8),     /* 0994; 0995: sweetvsync in bits 8+ */
	    fb->fPowerOff ? 0 : nami_fb_hw_frame_count());
	if (send) {
		SWEET_WHERE(SWEET_STALL_FB, "fb:sendVsync");    /* 1311 */
		fb->sendVsync(count, now);
		sweet_vlock_ticks++;    /* 1042 */
	}
	sweet_scan_wake_locked(fb);    /* 1322: catch INTF_FRAME_COUNT latch at vsync */
	if (fb->fPowerOff) {
		/* Fade out: halve every channel each vsync, then black, then idle. */
		uint32_t step = fb->fFadeStep;
		if (step <= 6) {
			fb->fFadeStep = step + 1;
		}
		IOLockUnlock(fb->fLock);
		if (step <= 6) {
			for (uint32_t y = 0; y < fb->fHeight; y++) {
				volatile uint32_t *row = (volatile uint32_t *)(fb->fPixels + (uint64_t)y * fb->fRowBytes);
				for (uint32_t x = 0; x < fb->fWidth; x++) {
					row[x] = step < 6 ? (row[x] >> 1) & 0x7f7f7f7f : 0;
				}
			}
		}
		return;
	}
	bool flush = fb->fDirty && (count % fb->fFlushTicks) == 0;
	uint8_t *rec = NULL;
	if (flush && fb->fPresentThread) {
		fb->fPresentReq = true;
		IOLockWakeup(fb->fLock, &fb->fPresentReq, true);
		flush = false;
	}
	if (flush) {
		rec = (uint8_t *)IOMallocData(SWEET_FB_SWAP_REC_SIZE);
		if (rec != NULL) {
			memcpy(rec, fb->fPending, SWEET_FB_SWAP_REC_SIZE);
			fb->fDirty = false;
		}
	}
	uint64_t recAbs = fb->fPendingAbs;
	IOLockUnlock(fb->fLock);
	if (rec != NULL) {
		uint64_t t0 = mach_absolute_time();
		fb->fPresentBusy = false;
		fb->fPresentingAbs = recAbs;	/* 0946 */
		SWEET_TRACE_START(SWT_PRESENT, get32(rec, 0x50), 0, 0, 0);       /* 0994 */
		SWEET_WHERE(SWEET_STALL_FB, "fb:present");      /* 1311 */
		fb->present(rec);
		SWEET_TRACE_END(SWT_PRESENT, get32(rec, 0x50), fb->fPresentBusy, 0, 0);
		fb->fStatPresentAbs += mach_absolute_time() - t0;
		if (fb->fPresentBusy) {
			IOLockLock(fb->fLock);
			fb->fDirty = true;	/* not shown: again on the next tick (fPending, maybe newer by then) */
			fb->fStDropped += fb->fPendingAbs != recAbs;	/* 0943: a newer one came meanwhile */
			IOLockUnlock(fb->fLock);
		} else if (fb->presentShown()) {      /* 1260 */
			fb->fStatPresents++;
			fb->statShown(recAbs);
			if (fb->fWakeWaitFrame && (!fb->fGPU || (sweet_fbx & SWEET_FBX_CPUPRESENT))) {
				fb->wakeFrameLatched();
			}
		}
		IOFreeData(rec, SWEET_FB_SWAP_REC_SIZE);
	}
	SWEET_WHERE(SWEET_STALL_FB, "fb:done");         /* 1311 */
}

/* 0977: with the fLock. The vsync notification to every client that has it on (values as 0121). */
void
AppleCLCD::sendVsync(uint64_t count, uint64_t now)
{
	uint64_t period = (sweet_vsync & SWEET_VSYNC_PERIOD) && fFcPeriod != 0 ? fFcPeriod : fVsyncAbs;     /* 0995 */
	if (sweet_vsyncphase != 0 && fPhasePeriodAbs != 0) {
		period = fPhasePeriodAbs;       /* 1049: the grid the ticks are on */
	}
	uint64_t host = (sweet_vsync_cont & 1) ? absolutetime_to_continuoustime(now) : now;     /* PWR-12 */
	if (__improbable(host - now != fVsyncContLogged)) {
		/* PWR-12: once per change of the offset (each AP system sleep): proof of what CA gets */
		uint64_t ns = 0;
		absolutetime_to_nanoseconds(host - now, &ns);
		fVsyncContLogged = host - now;
		IOLog("SWEET FB: vsync host time %s: +%llu ms over mach_absolute_time (time slept, kern.sweet_vsync_cont %u)\n",
		    (sweet_vsync_cont & 1) ? "continuous" : "absolute", ns / NSEC_PER_MSEC, sweet_vsync_cont);
	}
	uint64_t values[6] = {
		(uint32_t)count, (uint32_t)(count >> 32),
		(uint32_t)host, (uint32_t)(host >> 32),
		(uint32_t)period, (uint32_t)(period >> 32),
	};

	fPaceSwapped = false;
	fPaceLastAbs = now;     /* 0983 */
	sweet_tt_tick(now);     /* 1107: vsync -> submit / SwapEnd */
	if (__improbable(nami_rt_param_get(NAMI_RT_PACE_TRACE) & 4)) {
		sweet_pt_tick(now, vsyncOn());  /* 1114: what CA did with the previous tick; is the newest swap still pending */
	}
	sweet_swaptrace('V', (uint32_t)count);  /* 0987 */
	if (SWEET_TRACE_ON()) {        /* 0994 */
		uint32_t on = 0;
		for (unsigned int i = 0; i < fClients->getCount(); i++) {
			IOMobileFramebufferUserClient *c = (IOMobileFramebufferUserClient *)fClients->getObject(i);
			on += c->fFunc[SWEET_FB_NOTIFY_VSYNC] != 0 && c->fPort != MACH_PORT_NULL;
		}
		SWEET_TRACE(SWT_VSYNC_SEND, count, on, now, period);
	}
	for (unsigned int i = 0; i < fClients->getCount(); i++) {
		IOMobileFramebufferUserClient *client =
		    (IOMobileFramebufferUserClient *)fClients->getObject(i);
		client->notify(SWEET_FB_NOTIFY_VSYNC, values, 6);
	}
}

/*
 * 0987: with the fLock. A frame's present is done (where: 1 GPU blit fence landed, 2 CPU copy done, 3 direct scanout
 * latched; 1035: 4 blit accepted onto the ring): with sweetswapdone & 1, the swap-complete tick (type 5, the only notification CA takes).
 */
void
AppleCLCD::swapDone(uint64_t now, uint32_t where)
{
	sweet_swaptrace('D', where);
	SWEET_TRACE(SWT_SWAPDONE, where, 0, 0, 0);     /* 0994 */
	if (!(sweet_swapdone & SWEET_SWAPDONE_TICK) && !(where == 4 && (sweet_fb_early_retire & 1))) {
		return;
	}
	sweet_swapdone_events++;
	if (fPowerOff || !vsyncOn()) {
		return;
	}
	if (fPaceLastAbs != 0 && now - fPaceLastAbs < paceMinAbs()) {
		sweet_swapdone_close++;         /* a tick went out less than MIN ago: CA has one already */
		return;
	}
	sweet_swapdone_ticks++;
	sendVsync(fVsyncCount, now);
}

/*
 * 1035 (kern.sweet_fb_early_retire & 4): SwapWait poll (scalar 1 bit 31: CA's can_update_ frees the swap ring entry
 * before swap id, and the surface it holds, only when this answers 0 for id) on the 0944 queue path. Without it the
 * poll answers 0 at once (as before 1035): CA may draw into the surface of K-1 while K-1's present is still queued,
 * i.e. before its blit is on the ring, and that blit then reads the next frame (out-of-order / torn content). Busy while swap id still waits in the queue or is being presented;
 * 0 once its blit is on the ring (or it was replaced, or anything else). Source hazard: the blit reads CA's surface
 * from the ring, after the swap is retired. CA's next rendering into that surface is queued on the same ring after
 * the blit (one ring, in order, no preemption: sweet_a6xx.c), and the blit IB starts with CACHE_INVALIDATE + WFI and
 * ends with CCU flushes + CACHE_FLUSH_TS, so the GPU finishes reading before it writes the surface again. A CPU
 * write by CA into the surface (software layers) after retirement could still tear the frame: CA draws its
 * framebuffer surfaces with the GPU here (metal2vulkan). Pending over 100 ms: 0 (never stuck). With no queue: 0.
 */
IOReturn
AppleCLCD::erPoll(uint32_t id)
{
	if (!fSwapQ || (sweet_fbx & SWEET_FBX_CPUPRESENT)) {
		return kIOReturnSuccess;
	}
	IOLockLock(fLock);
	bool pending = false;
	uint64_t since = 0;
	if (sweet_er_presenting && sweet_er_presenting_id == id) {
		pending = true;
		since = fPresentRecAbs;
	}
	for (uint32_t i = 0; !pending && i < fQn; i++) {
		uint32_t s = (fQHead + i) % 2;
		if (get32(fQ + s * SWEET_FB_SWAP_REC_SIZE, 0x50) == id) {
			pending = true;
			since = fQAbs[s];
		}
	}
	if (pending && since != 0) {
		uint64_t ns;
		absolutetime_to_nanoseconds(mach_absolute_time() - since, &ns);
		if (ns > 100 * NSEC_PER_MSEC) {
			sweet_er_stale++;
			pending = false;
		}
	}
	if (pending) {
		sweet_er_busy++;
	} else {
		sweet_er_done++;
	}
	IOLockUnlock(fLock);
	return pending ? kIOReturnBusy : kIOReturnSuccess;
}

/* 0977: with the fLock. Does any client take vsync notifications now (CA turns them on while it animates)? */
bool
AppleCLCD::vsyncOn(void)
{
	for (unsigned int i = 0; i < fClients->getCount(); i++) {
		IOMobileFramebufferUserClient *client =
		    (IOMobileFramebufferUserClient *)fClients->getObject(i);
		if (client->fFunc[SWEET_FB_NOTIFY_VSYNC] != 0 && client->fPort != MACH_PORT_NULL) {
			return true;
		}
	}
	return false;
}

/* 0983: with the fLock. MIN in absolute time (at least 1 ms). */
uint64_t
AppleCLCD::paceMinAbs(void)
{
	uint64_t abs;
	nanoseconds_to_absolutetime((uint64_t)(sweet_pace_min < 1000 ? 1000 : sweet_pace_min) * 1000ULL, &abs);
	return abs;
}

/* 0983: with the fLock. May a tick go early (at a SwapEnd)? With +16 only while the swap queue is empty. */
bool
AppleCLCD::paceGate(void)
{
	if (!(sweet_pace & 16) || !fSwapQ || fQn == 0) {
		return true;
	}
	fPaceGated++;
	return false;
}

/* 0983 mode 3: the notification at last + MIN (unless a tick went out meanwhile). On the work loop. */
void
AppleCLCD::paceFired(OSObject *owner, __unused IOTimerEventSource *sender)
{
	AppleCLCD *fb = (AppleCLCD *)owner;
	uint64_t now = mach_absolute_time();
	IOLockLock(fb->fLock);
	if (fb->fPaceArmed) {
		fb->fPaceArmed = false;
		uint64_t min = fb->paceMinAbs();
		if ((sweet_pace & 7) == 3 && !fb->fPowerOff && fb->vsyncOn() &&
		    (fb->fPaceLastAbs == 0 || now - fb->fPaceLastAbs >= min - min / 8)) {
			fb->fPaceEarly++;
			fb->sendVsync(fb->fVsyncCount, now);
		}
	}
	IOLockUnlock(fb->fLock);
}

void
AppleCLCD::presentLoop(void *arg)
{
	AppleCLCD *fb = (AppleCLCD *)arg;
	bool bound = false;
	bool blitOut = false;   /* 0987: a present blit was out at the last look */
	for (;;) {
		/*
		 * 0946: while the CPU presents (sweetfbx & 8), this thread runs on a big core only: CPU6 (A76 gold; the
		 * render server takes CPU7 first, 0147/0962), boot-arg sweetfbcpu=N. Takes effect when it next blocks.
		 */
		bool want = (sweet_fbx & SWEET_FBX_CPUPRESENT) != 0;
		if (want != bound) {
			uint32_t cpu = 6;
			PE_parse_boot_argn("sweetfbcpu", &cpu, sizeof(cpu));
			if (nami_kpi_thread_bind_cpu(want ? (int)cpu : -1) == KERN_SUCCESS) {
				IOLog("SWEET FB: present thread %s CPU%u\n", want ? "bound to" : "unbound from", cpu);
			}
			bound = want;
		}
		IOLockLock(fb->fLock);
		for (;;) {
			/* 0944: a queued frame goes at once (a put-off one again 1 ms later) */
			bool queued = fb->fSwapQ && fb->fQn != 0 && !fb->fPowerOff;
			if (fb->fPresentReq || (queued && mach_absolute_time() >= fb->fQRetry)) {
				break;
			}
			bool out = fbgpu_poll();
			if (blitOut && !out && !(sweet_fb_early_retire & 1)) {
				fb->swapDone(mach_absolute_time(), 1);  /* 0987: the present blit's fence landed (1035 & 1: at acceptance) */
			}
			if (blitOut && !out && (sweet_fb_early_retire & 2) && queued && fb->fQRetry != 0) {
				fb->fQRetry = 0;                        /* 1035: the IB slot / back buffer is free now: try at once */
				sweet_er_kick++;
				blitOut = out;
				continue;
			}
			blitOut = out;
			if (fb->fSwapQ && out) {
				fbgpu_flip_ready();	/* 0944: a landed frame flips at once, latched by the next TE */
				if (fb->fWakeWaitFrame && fbgpu_flip_count() != fb->fWakeFlipBase) {
					fb->wakeFrameLatched();
				}
			}
			if (out || queued) {
				/* 0943: a blit is out: look at its fence every 1 ms (the stats' blit->fence latency) */
				uint64_t dl;
				clock_interval_to_deadline(1, kMillisecondScale, &dl);
				IOLockSleepDeadline(fb->fLock, &fb->fPresentReq, dl, THREAD_UNINT);
			} else {
				IOLockSleep(fb->fLock, &fb->fPresentReq, THREAD_UNINT);
			}
		}
		if (!fb->fPresentReq) {
			/* 0944: the oldest queued frame to the panel */
			uint32_t h = fb->fQHead;
			memcpy(fb->fPresentRec, fb->fQ + h * SWEET_FB_SWAP_REC_SIZE, SWEET_FB_SWAP_REC_SIZE);
			fb->fPresentRecAbs = fb->fQAbs[h];
			sweet_er_presenting = true;     /* 1035: still pending for SwapWait until present() has queued it */
			sweet_er_presenting_id = get32(fb->fPresentRec, 0x50);
			IOLockUnlock(fb->fLock);
			uint64_t t0 = mach_absolute_time();
			fb->fPresentBusy = false;
			fb->fPresentingAbs = fb->fPresentRecAbs;	/* 0946 */
			SWEET_TRACE_START(SWT_PRESENT, get32(fb->fPresentRec, 0x50), 0, 0, 0);       /* 0994 */
			fb->present(fb->fPresentRec);
			SWEET_TRACE_END(SWT_PRESENT, get32(fb->fPresentRec, 0x50), fb->fPresentBusy, 0, 0);
			fb->fStatPresentAbs += mach_absolute_time() - t0;
			bool shown = !fb->fPresentBusy, pop = shown;
			IOLockLock(fb->fLock);
			if (!shown) {
				/* the GPU still has the present before last (or a flip is not latched): a newer frame replaces it */
				pop = fb->fQn >= 2;
				fb->fStDropped += pop;
				clock_interval_to_deadline(1, kMillisecondScale, &fb->fQRetry);
			} else {
				fb->fQRetry = 0;
			}
			if (pop && fb->fQn != 0 && fb->fQHead == h) {
				fb->fQHead = (h + 1) % 2;
				fb->fQn--;
				IOLockWakeup(fb->fLock, &fb->fQn, true);   /* a held SwapEnd may go on */
			}
			sweet_er_presenting = false;
			if (shown && (sweet_fb_early_retire & 1) && !(sweet_fbx & SWEET_FBX_CPUPRESENT)) {
				/* 1035: the blit is on the ring, behind the frame's rendering and ahead of anything CA queues next */
				sweet_er_acc++;
				fb->swapDone(mach_absolute_time(), 4);
			}
			IOLockUnlock(fb->fLock);
			if (shown && fb->presentShown()) {      /* 1260 */
				fb->fStatPresents++;
				fb->statShown(fb->fPresentRecAbs);
				if (sweet_fbx & SWEET_FBX_CPUPRESENT) {
					IOLockLock(fb->fLock);
					fb->swapDone(mach_absolute_time(), 2);  /* 0987: the CPU copy is done */
					IOLockUnlock(fb->fLock);
				}
				if (fb->fWakeWaitFrame && (!fb->fGPU || (sweet_fbx & SWEET_FBX_CPUPRESENT))) {
					fb->wakeFrameLatched();
				}
			}
			continue;
		}
		fb->fPresentReq = false;
		if (fb->fSwapQ && fb->fDirty) {
			fb->fQn = 0;    /* 0944: the display came back on: the latest frame, not the queued ones */
			IOLockWakeup(fb->fLock, &fb->fQn, true);
		}
		bool go = fb->fDirty && !fb->fPowerOff;
		if (go) {
			memcpy(fb->fPresentRec, fb->fPending, SWEET_FB_SWAP_REC_SIZE);
			fb->fPresentRecAbs = fb->fPendingAbs;
			fb->fDirty = false;
		}
		IOLockUnlock(fb->fLock);
		if (go) {
			uint64_t t0 = mach_absolute_time();
			fb->fPresentBusy = false;
			fb->fPresentingAbs = fb->fPresentRecAbs;	/* 0946 */
			SWEET_TRACE_START(SWT_PRESENT, get32(fb->fPresentRec, 0x50), 0, 0, 0);       /* 0994 */
			fb->present(fb->fPresentRec);
			SWEET_TRACE_END(SWT_PRESENT, get32(fb->fPresentRec, 0x50), fb->fPresentBusy, 0, 0);
			fb->fStatPresentAbs += mach_absolute_time() - t0;
			if (fb->fPresentBusy) {
				IOLockLock(fb->fLock);
				fb->fDirty = true;
				fb->fStDropped += fb->fPendingAbs != fb->fPresentRecAbs;	/* 0943 */
				IOLockUnlock(fb->fLock);
			} else if (fb->presentShown()) {      /* 1260 */
				fb->fStatPresents++;
				fb->statShown(fb->fPresentRecAbs);
				if (sweet_fbx & SWEET_FBX_CPUPRESENT) {
					IOLockLock(fb->fLock);
					fb->swapDone(mach_absolute_time(), 2);  /* 0987: the CPU copy is done */
					IOLockUnlock(fb->fLock);
				}
				if (fb->fWakeWaitFrame && (!fb->fGPU || (sweet_fbx & SWEET_FBX_CPUPRESENT))) {
					fb->wakeFrameLatched();
				}
			}
		}
	}
}

void
AppleCLCD::addClient(IOMobileFramebufferUserClient *client)
{
	IOLockLock(fLock);
	fClients->setObject(client);
	IOLockUnlock(fLock);
}

void
AppleCLCD::removeClient(IOMobileFramebufferUserClient *client)
{
	IOLockLock(fLock);
	unsigned int i = fClients->getNextIndexOfObject(client, 0);
	if (i != (unsigned int)-1) {
		fClients->removeObject(i);
	}
	IOLockUnlock(fLock);
}

static uint32_t
get32(const uint8_t *p, uint32_t off)
{
	uint32_t v;
	memcpy(&v, p + off, 4);
	return v;
}

/*
 * 1261: the layers a SwapEnd sets. CA (QuartzCore 16.7) sends mask 0x7 / 0x80000007 with layers 1 and 2 naming
 * no surface (id 0) once it has used, or wants off, a second hardware layer: after a tap-to-focus in Camera, a
 * camera switch, a backboardd restart. Those are layers turned off, not content; bit 31 is a flag, not a layer.
 * Every path required exactly one bit, so such frames were neither scanned out nor presented ("not fitted": the
 * panel froze until CA went back to mask 0x1). kern.sweet_present_nolayer 1 (default): the mask without the bits
 * above the layers and without layers that name no surface; 0 = the raw mask (before 1261).
 */
extern "C" uint32_t sweet_present_nolayer;
uint32_t sweet_present_nolayer = 1;
static uint32_t sweet_nolayer_st;       /* 1261: presented swaps whose mask the rule changed, this 5 s */

static uint32_t
sweet_swap_mask(const uint8_t *rec, bool count = false)
{
	uint32_t raw = get32(rec, 0x104);
	if (!sweet_present_nolayer) {
		return raw;
	}
	uint32_t mask = raw & ((1u << SWEET_FB_LAYERS) - 1);
	for (uint32_t l = 0; l < SWEET_FB_LAYERS; l++) {
		if ((mask & (1u << l)) && get32(rec, 0x54 + 4 * l) == 0) {
			mask &= ~(1u << l);
		}
	}
	if (count && mask != raw) {
		sweet_nolayer_st++;
	}
	return mask;
}

/*
 * 1262: a swap's layers as Apple's display driver takes them. The SwapEnd record is IOMFB's swap record (the layout
 * the Asahi DCP driver documents as struct dcp_swap): swap id 0x50, per layer l < 4 the surface id 0x54 + 4l, the
 * source rectangle 0x64 + 16l (x, y, w, h, surface pixels), surface flags 0xa4 + 4l, 0xb4 + 4l, the destination
 * rectangle 0xc4 + 16l (x, y, w, h, display points 1125x2436), the layers this swap sets 0x104. A layer the mask sets
 * takes its new surface (id 0: off, 1261); a layer the mask does not name keeps what it had. Photos' All Photos: l0 =
 * the photo grid (Photos' own surfaces), l1 = backboardd's frame with transparent holes over it; CA sends 0x7 when
 * both change and 0x2 while only l1 does, so every frame has two live layers.
 * kern.sweet_present_layers 1: every SwapEnd is completed with the layers it keeps (its record then names every live
 * layer, so the direct scanout leaves a frame of 2+ layers to the present path) and presentGPU composites 2-4 live
 * layers (sweet_gpu_present_layers: layer 0 copied, the ones above blended source-over, each scaled from its source
 * to its destination rectangle). 1 is the default (2026-11-19); 0 = one layer only, as before 1262. The layer state is kept either way.
 */
#define SWEET_LAYERS_PREMUL     0x2     /* 1263: nami.display.present_layers bit 1: blend premultiplied (CA's surfaces) */
#define SWEET_LAYERS_TRIBUF     0x4     /* bit 2: a third panel buffer */
extern "C" uint32_t sweet_present_layers;
uint32_t sweet_present_layers = 7;	/* 1263: default 7 since 2026-11-19 (owner): bit 0 composite, bit 1 premultiplied, bit 2 third panel buffer; 3 = two buffers; 1 = 1262's blend; 0 = off */
static struct {
	uint32_t id[SWEET_FB_LAYERS];
	uint8_t  src[SWEET_FB_LAYERS][16], dst[SWEET_FB_LAYERS][16];
	uint32_t flags[SWEET_FB_LAYERS], unk[SWEET_FB_LAYERS];
} sweet_lay;
static uint32_t sweet_lay_st[5];        /* 1262, this 5 s: swaps completed, composites, layers in them, failed, busy */

static void
put32(uint8_t *p, uint32_t off, uint32_t v)
{
	memcpy(p + off, &v, 4);
}

/* 1262: with the framebuffer's lock, at SwapEnd, before anything reads the record. */
static void
sweet_swap_layers_fill(uint8_t *rec)
{
	uint32_t raw = get32(rec, 0x104), set = raw & ((1u << SWEET_FB_LAYERS) - 1), add = 0;
	if (set == 0) {
		return;         /* changes no layer */
	}
	for (uint32_t l = 0; l < SWEET_FB_LAYERS; l++) {
		if (set & (1u << l)) {
			sweet_lay.id[l] = get32(rec, 0x54 + 4 * l);
			memcpy(sweet_lay.src[l], rec + 0x64 + 16 * l, 16);
			memcpy(sweet_lay.dst[l], rec + 0xc4 + 16 * l, 16);
			sweet_lay.flags[l] = get32(rec, 0xa4 + 4 * l);
			sweet_lay.unk[l] = get32(rec, 0xb4 + 4 * l);
		} else if (sweet_present_layers && sweet_lay.id[l] != 0) {
			put32(rec, 0x54 + 4 * l, sweet_lay.id[l]);
			memcpy(rec + 0x64 + 16 * l, sweet_lay.src[l], 16);
			memcpy(rec + 0xc4 + 16 * l, sweet_lay.dst[l], 16);
			put32(rec, 0xa4 + 4 * l, sweet_lay.flags[l]);
			put32(rec, 0xb4 + 4 * l, sweet_lay.unk[l]);
			add |= 1u << l;
		}
	}
	if (add != 0) {
		put32(rec, 0x104, raw | add);
		sweet_lay_st[0]++;
	}
}

static uint32_t sweet_fb_swaps_logged;

/* Copy each enabled layer's surface into the panel memory (no scaling). */
/*
 * A swap only records the frame: copying 10 MB into the panel on every
 * swap (backboardd presents at 60 Hz) took the whole CPU. The vsync timer
 * shows the latest frame every fFlushTicks ticks (boot-arg sweetfb_hz,
 * default 10 Hz).
 */
/*
 * GPU-23: kern.sweet_fb_recdiff N (default 0) logs the next N swaps' changed 32-bit words against the previous swap
 * ("SWEET FBREC: +0xOFF old>new", words 0x50 (swap id) and 0x104 left out), to find which field carries the EDR factor
 * QuartzCore hands the display while CoreBrightness boosts the panel for HDR. Each swap counts, logged or not.
 */
extern "C" {
uint32_t sweet_fb_recdiff = 0;
}
static uint32_t sweet_fb_recprev[SWEET_FB_SWAP_REC_SIZE / 4];
static bool sweet_fb_rechave;

static void
sweet_fb_recdiff_log(const uint8_t *rec)
{
	uint32_t left = __atomic_load_n(&sweet_fb_recdiff, __ATOMIC_RELAXED);
	if (left == 0 || !__atomic_compare_exchange_n(&sweet_fb_recdiff, &left, left - 1, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
		return;
	}
	char line[240];
	size_t at = (size_t)snprintf(line, sizeof(line), "SWEET FBREC: swap %u:", get32(rec, 0x50));
	uint32_t n = 0;
	for (uint32_t o = 0; o + 4 <= SWEET_FB_SWAP_REC_SIZE; o += 4) {
		uint32_t v = get32(rec, o);
		if (sweet_fb_rechave && v != sweet_fb_recprev[o / 4] && o != 0x50 && o != 0x104) {
			if (at + 32 < sizeof(line)) {
				at += (size_t)snprintf(line + at, sizeof(line) - at, " +%#x %#x>%#x", o, sweet_fb_recprev[o / 4], v);
			}
			n++;
		}
		sweet_fb_recprev[o / 4] = v;
	}
	if (!sweet_fb_rechave) {
		/* the first one: its non-zero words, so the fields that never change are known too */
		for (uint32_t o = 0; o + 4 <= SWEET_FB_SWAP_REC_SIZE; o += 4) {
			uint32_t v = get32(rec, o);
			if (v != 0 && at + 24 < sizeof(line)) {
				at += (size_t)snprintf(line + at, sizeof(line) - at, " %#x=%#x", o, v);
			} else if (v != 0 && at + 2 < sizeof(line)) {
				IOLog("%s\n", line);
				at = (size_t)snprintf(line, sizeof(line), "SWEET FBREC: (cont)");
				at += (size_t)snprintf(line + at, sizeof(line) - at, " %#x=%#x", o, v);
			}
		}
		sweet_fb_rechave = true;
		IOLog("%s\n", line);
		return;
	}
	if (n != 0) {
		IOLog("%s%s\n", line, at + 32 >= sizeof(line) ? " ..." : "");
	}
}

void
AppleCLCD::swap(const uint8_t *rec)
{
	uint64_t now = mach_absolute_time();
	uint32_t fence = fbgpu_last_fence(-1);   /* 0949: CA's rendering of this frame is at or before it */
	SWEET_TRACE_START(SWT_SWAP, get32(rec, 0x50), fence, get32(rec, 0x104), 0);      /* 0994 */
	if (__improbable(sweet_fb_recdiff != 0)) {
		sweet_fb_recdiff_log(rec);      /* GPU-23: which swap-record words change (EDR factor hunt) */
	}
	if (__improbable(sweet_scan_auto_armed)) {
		sweet_scan_auto(this, rec);     /* 1046: before this frame's sweet_scan_live() check, so it already counts */
	}
	IOLockLock(fLock);
	fSwapFence[fSwapFenceNext].abs = now;
	fSwapFence[fSwapFenceNext].fence = fence;
	fSwapFenceNext = (fSwapFenceNext + 1) % 4;
	/* 0943: swap->swap interval (ms buckets, pauses over 500 ms not counted), and frames never shown */
	if (fStLastSwap != 0) {
		uint64_t ns;
		absolutetime_to_nanoseconds(now - fStLastSwap, &ns);
		uint64_t t = ns / 100000;       /* 0.1 ms */
		if (t <= 5000) {
			fStBucket[t <= 111 ? 0 : t <= 180 ? 1 : t <= 260 ? 2 : t <= 350 ? 3 : 4]++;
		}
	}
	static uint64_t flowing;
	if (flowing == 0) {
		nanoseconds_to_absolutetime(50 * NSEC_PER_MSEC, &flowing);
	}
	if (fStLastSwap != 0 && now - fStLastSwap < flowing) {
		nami_cpufreq_boost(1);          /* 0970: frames flowing (< 50 ms apart): animation boost */
		nami_fb_hw_notify_frame();      /* 1037/PWR-02: hold clusters >= gov_framehold % via HW backend */
	}
	fStLastSwap = now;
	fStSwaps++;
	fStDropped += fDirty;
	if ((sweet_pace & 7) == 1) {
		/* 0977: the frame in flight is done: a tick held for it goes now (0983 +16: if the queue is empty) */
		fPaceSwapped = true;
		if (fPaceOwed && !fPowerOff && paceGate()) {
			fPaceOwed = false;
			fPaceAtSwap++;
			if (fNextVsync > now) {
				fPaceAheadAbs += fNextVsync - now;
			}
			sendVsync(fPaceOwedCount, now);
		}
	} else if (((sweet_pace & 7) == 2 || (sweet_pace & 7) == 3) && !fPowerOff && vsyncOn() && paceGate()) {
		/* 0983: render-ahead: CA may start its next frame now rather than at the next tick */
		uint64_t min = paceMinAbs();
		if (fPaceLastAbs == 0 || now - fPaceLastAbs >= min) {
			fPaceEarly++;
			fPaceAtSwap++;
			if (fNextVsync > now) {
				fPaceAheadAbs += fNextVsync - now;
			}
			sendVsync(fVsyncCount, now);
		} else if ((sweet_pace & 7) == 3 && !fPaceArmed && fPaceTimer != NULL && fPaceLastAbs + min < fNextVsync) {
			fPaceArmed = true;
			fPaceTimer->wakeAtTime(fPaceLastAbs + min);
		}
	}
	if (fPowerOff) {
		/* DSP-17: ignore swaps arriving after display off so they never re-enter scanout or poison fPending */
		IOLockUnlock(fLock);
		SWEET_TRACE_END(SWT_SWAP, get32(rec, 0x50), 3, 0, 0);
		return;
	}
	if (sweet_scan_live()) {
		/* 0976: a frame on a scanout-slot surface goes to the display engine itself */
		IOLockUnlock(fLock);
		vidleKick();    /* 1310: a frame (fStLastSwap set under the fLock, so a tick that stopped is seen): ticks again */
		/* 0989: the swapper's own last submit (its frame), not the latest of any client's */
		uint32_t own = fbgpu_last_fence(proc_selfpid());
		if (sweet_scan_swap(this, rec, now, own != 0 && (int32_t)(fence - own) >= 0 ? own : fence)) {
			SWEET_TRACE_END(SWT_SWAP, get32(rec, 0x50), 1, 0, 0);    /* 0994 */
			return;
		}
		IOLockLock(fLock);
		if (fPowerOff) {
			IOLockUnlock(fLock);
			SWEET_TRACE_END(SWT_SWAP, get32(rec, 0x50), 3, 0, 0);
			return;
		}
	}
	if (fSwapQ && queueSwap(rec, now)) {
		IOLockUnlock(fLock);
		vidleKick();    /* 1310 */
		SWEET_TRACE_END(SWT_SWAP, get32(rec, 0x50), 2, 0, 0);    /* 0994 */
		return;
	}
	memcpy(fPending, rec, SWEET_FB_SWAP_REC_SIZE);
	fPendingAbs = now;
	fPendingValid = true;
	fDirty = true;
	IOLockUnlock(fLock);
	vidleKick();    /* 1310 */
	SWEET_TRACE_END(SWT_SWAP, get32(rec, 0x50), 0, 0, 0);    /* 0994 */
	if ((++sweet_fb_swap_count % 1000) == 0) {
		IOLog("SWEET FB: %llu swaps\n", sweet_fb_swap_count);
	}
}

/*
 * ---- 0943: frame statistics, display modes, refresh rate ----
 *
 * One line every 5 s while frames come (tools parse it; keep the format):
 *   SWEET FB: 5s: swaps N shown N dropped N | le11 a le18 b le26 c le35 d gt35 e | p50 X.X p95 Y.Y ms |
 *   blitq Q us fence F us | hz H
 * swaps = SwapEnds, shown = frames that went to the panel (blit queued or CPU copy done), dropped = frames
 * replaced before they were shown; le11..gt35 = swap->swap intervals (<= 11.1, 18, 26, 35 ms, longer; pauses
 * over 500 ms not counted); p50/p95 = intervals between shown frames; blitq = mean SwapEnd -> blit queued,
 * fence = mean blit queued -> its fence seen signalled (polled every 1 ms); hz = the panel's rate.
 */
void
AppleCLCD::statShown(uint64_t swapAbs)
{
	uint64_t now = mach_absolute_time();
	SWEET_TRACE(SWT_SHOWN, swapAbs, 0, 0, 0);       /* 0994 */
	IOLockLock(fLock);
	fStShown++;
	OSAddAtomic64(1, &sweet_fb_frames);    /* 1060 */
	nami_display_notify_frame_presented(); /* KRN-22 */
	if (swapAbs != 0 && now > swapAbs) {
		fStBlitqAbs += now - swapAbs;
		fStBlitqN++;
	}
	if (fStLastShown != 0) {
		uint64_t ns;
		absolutetime_to_nanoseconds(now - fStLastShown, &ns);
		uint64_t t = ns / 100000;       /* 0.1 ms */
		if (t < 5000) {
			fStHist[t < SWEET_FB_HIST_FINE ? t : SWEET_FB_HIST_FINE + (t - SWEET_FB_HIST_FINE) / 10]++;
			fStHistN++;
		}
	}
	fStLastShown = now;
	IOLockUnlock(fLock);
}

/* The interval (0.1 ms) under which pct % of the shown frames' intervals are. With fLock. */
static uint32_t
sweet_fb_pct(const uint16_t *hist, uint32_t n, uint32_t pct)
{
	uint32_t want = (n * pct + 99) / 100, acc = 0;
	for (uint32_t i = 0; n != 0 && i < SWEET_FB_HIST; i++) {
		acc += hist[i];
		if (acc >= want) {
			return i < SWEET_FB_HIST_FINE ? i : SWEET_FB_HIST_FINE + (i - SWEET_FB_HIST_FINE) * 10;
		}
	}
	return 0;
}

void
AppleCLCD::statLine(uint64_t now)
{
	uint64_t win;
	nanoseconds_to_absolutetime(5000000000ULL, &win);
	IOLockLock(fLock);
	if (fStWin == 0) {
		fStWin = now;
	}
	if (now - fStWin < win) {
		IOLockUnlock(fLock);
		return;
	}
	uint32_t swaps = fStSwaps, shown = fStShown, dropped = fStDropped, b[5];
	memcpy(b, fStBucket, sizeof(b));
	uint32_t p50 = sweet_fb_pct(fStHist, fStHistN, 50), p95 = sweet_fb_pct(fStHist, fStHistN, 95);
	uint64_t blitq = 0, fence = 0, fenceN = 0, vis = 0, visN = 0, cpu = 0, cpuN = fStCpuN, cvis = 0, cvisN = fStVisN;
	absolutetime_to_nanoseconds(fStCpuAbs, &cpu);
	absolutetime_to_nanoseconds(fStVisAbs, &cvis);
	fStCpuAbs = fStVisAbs = 0;
	fStCpuN = fStVisN = 0;
	uint64_t gw = 0, gwN = fStWaitN, gwLate = fStWaitLate;  /* 0949 */
	absolutetime_to_nanoseconds(fStWaitAbs, &gw);
	fStWaitAbs = 0;
	fStWaitN = fStWaitLate = 0;
	absolutetime_to_nanoseconds(fStBlitqAbs, &blitq);
	blitq = fStBlitqN ? blitq / 1000 / fStBlitqN : 0;
	uint32_t pHeld = fPaceHeld, pAt = fPaceAtSwap, pLapsed = fPaceLapsed;   /* 0977 */
	uint32_t pEarly = fPaceEarly, pSkip = fPaceSkipped, pGated = fPaceGated, pDog = fPaceDog;      /* 0983 */
	fPaceEarly = fPaceSkipped = fPaceGated = fPaceDog = 0;
	uint64_t pAhead = 0;
	absolutetime_to_nanoseconds(fPaceAheadAbs, &pAhead);
	fPaceHeld = fPaceAtSwap = fPaceLapsed = 0;
	fPaceAheadAbs = 0;
	uint32_t erAcc = sweet_er_acc, erBusy = sweet_er_busy, erDone = sweet_er_done, erStale = sweet_er_stale,
	    erKick = sweet_er_kick;       /* 1035 */
	sweet_er_acc = sweet_er_busy = sweet_er_done = sweet_er_stale = sweet_er_kick = 0;
	fStWin = now;
	fStSwaps = fStShown = fStDropped = fStBlitqN = fStHistN = 0;
	if (sweet_vlock) {
		IOLockUnlock(fLock);
		vsyncLockLine();        /* 1042 */
		IOLockLock(fLock);
	}
	if (sweet_vsyncphase) {
		IOLockUnlock(fLock);
		vsyncPhaseLine();       /* 1049 */
		IOLockLock(fLock);
	}
	{
		struct nami_fb_vsync_irq_state vs;
		(void)nami_fb_hw_vsync_irq_get_state(&vs);
		if (vs.mode != 0 || (sweet_frame_info & 2)) {
			bool off = fPowerOff;
			IOLockUnlock(fLock);
			sweet_virq_line(off);   /* DSP-08 (and the step-5 frame-info line) */
			IOLockLock(fLock);
		}
	}
	fStBlitqAbs = 0;
	bzero(fStBucket, sizeof(fStBucket));
	bzero(fStHist, sizeof(fStHist));
	IOLockUnlock(fLock);
	struct nami_gpu_scanout_stats gs;
	fbgpu_frame_stats(&gs, NAMI_GPU_STATS_LATENCY);
	fence = gs.latency_abs;
	fenceN = gs.latency_n;
	absolutetime_to_nanoseconds(fence, &fence);
	fence = fenceN ? fence / 1000 / fenceN : 0;
	/* 0946: SwapEnd -> panel-visible (GPU blit landed, or CPU copy done) over both paths; CPU copy time */
	vis = gs.visible_abs;
	visN = gs.visible_n;
	absolutetime_to_nanoseconds(vis, &vis);
	vis = visN + cvisN ? (vis + cvis) / 1000 / (visN + cvisN) : 0;
	cpu = cpuN ? cpu / 1000 / cpuN : 0;
	gw = gwN ? gw / 1000 / gwN : 0;
	if (swaps == 0 && shown == 0) {
		return;
	}
	IOLog("SWEET FB: 5s: swaps %u shown %u dropped %u | le11 %u le18 %u le26 %u le35 %u gt35 %u | "
	    "p50 %u.%u p95 %u.%u ms | blitq %llu us fence %llu us | hz %u | vis %llu us cpu %llu us gpuwait %llu us late %llu\n", swaps, shown,
	    dropped, b[0], b[1], b[2], b[3], b[4], p50 / 10, p50 % 10, p95 / 10, p95 % 10, blitq, fence, fHz, vis, cpu, gw, gwLate);
	{
		/* 1260: what the presents did; the layer masks of the swaps presented (non-direct) */
		uint32_t po[SWEET_PO_N], pm[16];
		IOLockLock(fLock);
		memcpy(po, sweet_po_st, sizeof(po));
		memcpy(pm, sweet_po_masks, sizeof(pm));
		bzero(sweet_po_st, sizeof(sweet_po_st));
		bzero(sweet_po_masks, sizeof(sweet_po_masks));
		IOLockUnlock(fLock);
		uint32_t nl = sweet_nolayer_st;
		sweet_nolayer_st = 0;
		if (po[0] + po[1] + po[2] + po[3] + po[4] != 0) {
			IOLog("SWEET FB: 5s present (1260): drawn %u kept %u not-fitted %u ubwc %u mdp-test %u | masks 0:%u 1:%u 2:%u "
			    "3:%u 4:%u other %u | honest %u | off layers in %u (nolayer %u)\n", po[SWEET_PO_DRAWN], po[SWEET_PO_KEEP],
			    po[SWEET_PO_NOTFIT], po[SWEET_PO_UBWC], po[SWEET_PO_MDPBUSY], pm[0], pm[1], pm[2], pm[3], pm[4],
			    po[0] + po[1] + po[2] + po[3] + po[4] - pm[0] - pm[1] - pm[2] - pm[3] - pm[4], sweet_present_honest,
			    nl, sweet_present_nolayer);
		}
		/* 1262 */
		uint32_t ls[5];
		IOLockLock(fLock);
		memcpy(ls, sweet_lay_st, sizeof(ls));
		bzero(sweet_lay_st, sizeof(sweet_lay_st));
		IOLockUnlock(fLock);
		if (sweet_present_layers || ls[0] + ls[1] + ls[3] + ls[4] != 0) {
			struct nami_gpu_scanout_stats cs;
			fbgpu_frame_stats(&cs, NAMI_GPU_STATS_COMPOSITE);       /* 1263 */
			IOLog("SWEET FB: 5s layers (1262): completed %u | composited %u (layers %u) failed %u busy %u | layers %#x | "
			    "1263: landed %u gpu %u us fence %u us | busy flip %u slot %u | buf3 %u\n",
			    ls[0], ls[1], ls[2], ls[3], ls[4], sweet_present_layers, cs.comp_landed, cs.comp_gpu_us, cs.comp_land_us,
			    cs.comp_flip_wait, cs.comp_slot_busy, cs.comp_third_buffer);
		}
	}
	if (sweet_fb_early_retire || erAcc || erBusy || erKick) {
		/* 1035: swaps retired at ring acceptance; SwapWait polls busy/done/stale; present re-kicks at the vsync tick */
		IOLog("SWEET FB: early retire 5s: retired %u | polls busy %u done %u stale %u | rekick %u | mode %d\n",
		    erAcc, erBusy, erDone, erStale, erKick, sweet_fb_early_retire);
	}
	if (sweet_pace) {
		/* 0977: ticks held for a SwapEnd, sent at one (and how much before the next tick), lapsed to the next tick */
		IOLog("SWEET FB: pace 5s: held %u at-swap %u (%llu us before the next tick) lapsed %u | early %u skipped %u "
		    "gated %u dog %u | pace %u min %u\n", pHeld, pAt, pAt ? pAhead / 1000 / pAt : 0, pLapsed, pEarly, pSkip,
		    pGated, pDog, sweet_pace, sweet_pace_min);
	}
}

/* sweetfbx & 2: has the CPU locked the surface for writing (IOSurface seed bumped) since its last present? */
bool
AppleCLCD::cpuWrote(NamiSurface *s)
{
	/* the seed: u32 at +0xc of the shared state page (SweetSurface.cpp SWEET_SURFACE_STATE_SEED), bumped by
	 * every unlock that was not read-only */
	uint32_t seed = s->state != NULL ? *(volatile uint32_t *)((uint8_t *)s->state->getBytesNoCopy() + 0xc) : 0;
	static uint32_t logs;
	for (uint32_t i = 0; i < sizeof(fSeen) / sizeof(fSeen[0]); i++) {
		if (fSeen[i].s == s && fSeen[i].id == s->id) {
			bool wrote = fSeen[i].seed != seed &&
			    (nami_surface_coh_mode() == 0 || !__atomic_load_n(&s->cohClean, __ATOMIC_ACQUIRE));
			fSeen[i].seed = seed;
			if (logs < 6) {
				logs++;
				IOLog("SWEET FB: surface %u seed %u: %s\n", s->id, seed, wrote ? "CPU-written, cleaned" : "clean skipped");
			}
			return wrote;
		}
	}
	fSeen[fSeenNext].s = s;
	fSeen[fSeenNext].id = s->id;
	fSeen[fSeenNext].seed = seed;
	fSeenNext = (fSeenNext + 1) % (sizeof(fSeen) / sizeof(fSeen[0]));
	return true;    /* first present seen: clean */
}

static void
sweet_fb_set_number(OSDictionary *d, const char *key, uint64_t v)
{
	OSNumber *n = OSNumber::withNumber(v, 32);
	if (n != NULL) {
		d->setObject(key, n);
		n->release();
	}
}

/*
 * 0990 (boot-arg sweetiomfbprops=1): the display pipe's source limits. QuartzCore os_logs "kIOMFB... missing!" when
 * the framebuffer service lacks them; the key strings (imgdump grep in QuartzCore and IOMobileFramebuffer, r39):
 * IOMFBMaxSrcPixels = { MaxSrcBufferWidth, MaxSrcBufferHeight, MaxSrcRectWidth, MaxSrcRectTotal } (read by CA's
 * maximumSourceRectPixels / maximumSourceRectWidth) and IOMFBMaxCompressedSizeInBytes. Values: buffers up to 16384,
 * a 4096-wide source rectangle, two 1125x2436 frames of source pixels in all, one uncompressed frame's bytes.
 */
void
AppleCLCD::publishSourceLimits(void)
{
	uint32_t on = 0;
	PE_parse_boot_argn("sweetiomfbprops", &on, sizeof(on));
	if (!on) {
		return;
	}
	OSDictionary *px = OSDictionary::withCapacity(4);
	if (px != NULL) {
		sweet_fb_set_number(px, "MaxSrcBufferWidth", 16384);
		sweet_fb_set_number(px, "MaxSrcBufferHeight", 16384);
		sweet_fb_set_number(px, "MaxSrcRectWidth", 4096);
		sweet_fb_set_number(px, "MaxSrcRectTotal", 2ULL * fLogicalW * fLogicalH);
		setProperty("IOMFBMaxSrcPixels", px);
		px->release();
	}
	OSNumber *n = OSNumber::withNumber(4ULL * fLogicalW * fLogicalH, 32);
	if (n != NULL) {
		setProperty("IOMFBMaxCompressedSizeInBytes", n);
		n->release();
	}
	IOLog("SWEET FB: source limits published (IOMFBMaxSrcPixels, IOMFBMaxCompressedSizeInBytes)\n");
}

/* DSP-05/07 B.2: publish IOMFBScalingLimits + clamp MaxSrcRectWidth=2560 (SM7250 QSEED3LITE max line width) */
void
AppleCLCD::publishScalingLimits(bool on)
{
	if (!on) {
		removeProperty("IOMFBScalingLimits");
		uint32_t iomfbprops = 0;
		PE_parse_boot_argn("sweetiomfbprops", &iomfbprops, sizeof(iomfbprops));
		if (iomfbprops != 0) {
			publishSourceLimits();
		} else {
			removeProperty("IOMFBMaxSrcPixels");
		}
		IOLog("SWEET FB: IOMFBScalingLimits removed\n");
		return;
	}
	OSDictionary *sl = OSDictionary::withCapacity(4);
	if (sl != NULL) {
		sweet_fb_set_number(sl, "RGBLayer_MinScaleFraction", 4);
		sweet_fb_set_number(sl, "RGBLayer_MaxScale", 20);
		sweet_fb_set_number(sl, "YUVLayer_MinScaleFraction", 4);
		sweet_fb_set_number(sl, "YUVLayer_MaxScale", 20);
		setProperty("IOMFBScalingLimits", sl);
		sl->release();
	}
	/* Clamp MaxSrcRectWidth from the active HW display backend (default 2560). */
	uint32_t maxSrcW = fHwInfo.max_scaler_linewidth != 0 ? fHwInfo.max_scaler_linewidth : 2560u;
	OSDictionary *px = OSDictionary::withCapacity(4);
	if (px != NULL) {
		sweet_fb_set_number(px, "MaxSrcBufferWidth", 16384);
		sweet_fb_set_number(px, "MaxSrcBufferHeight", 16384);
		sweet_fb_set_number(px, "MaxSrcRectWidth", maxSrcW);
		sweet_fb_set_number(px, "MaxSrcRectTotal", 2ULL * fLogicalW * fLogicalH);
		setProperty("IOMFBMaxSrcPixels", px);
		px->release();
	}
	IOLog("SWEET FB: IOMFBScalingLimits published (RGB/YUV min 1/4 max 20x, MaxSrcRectWidth %u)\n", maxSrcW);
}

/*
 * sweetfbx & 1: the display's mode as CoreAnimation reads it from IOMFB (TimingElements, ColorElements; the
 * current one by GetBlock 0x40): one timing, the presented size at the panel's rate (16.16), 8-bit RGB.
 * As upstream hackios MiniIOMobileFramebuffer (publishModes).
 */
#define SWEET_FB_TIMING_ID      1
#define SWEET_FB_COLOR_ID       1
void
AppleCLCD::publishModes(void)
{
	/*
	 * Darwin 26/27 requires binary ElementData (80 B timing, 32 B color), IsPreferred = true,
	 * DisplayAttributes, and full IOMFBDisplayRefresh alongside the dictionary attributes.
	 */
	const uint32_t hz = fHz ? fHz : (fMaxHz ? fMaxHz : 60u);
	const uint32_t hSync = 32, hBack = 42, hFront = 8, vSync = 8, vBack = 42, vFront = 32;
	const uint32_t hTotal = fLogicalW + hSync + hBack + hFront;
	const uint32_t vTotal = fLogicalH + vSync + vBack + vFront;
	uint64_t periodNs = __atomic_load_n(&fFcSmoothNs, __ATOMIC_RELAXED);
	if (periodNs == 0 && fFcPeriod != 0) {
		absolutetime_to_nanoseconds(fFcPeriod, &periodNs);
	}
	if (periodNs < 2000000ULL || periodNs > 50000000ULL) {
		periodNs = nominalPeriodNs(hz);
	}
	const uint32_t frameRate = (uint32_t)(((NSEC_PER_SEC << 16) + periodNs / 2) / periodNs);
	const uint64_t pixelClock = ((uint64_t)hTotal * vTotal * NSEC_PER_SEC + periodNs / 2) / periodNs;
	const uint32_t lineRate = (uint32_t)(((pixelClock << 16) / hTotal) / 1000u);
	uint32_t timingData[20] = {
		0, hTotal, fLogicalW, hSync, hBack, hFront, lineRate, 1, 0,
		vTotal, fLogicalH, vSync, vBack, vFront, frameRate, 1, 0,
		(uint32_t)pixelClock, 13, 0,
	};
	uint8_t colorData[32] = { 8 };
	colorData[12] = 16;

	OSDictionary *timing = OSDictionary::withCapacity(24), *horizontal = OSDictionary::withCapacity(9);
	OSDictionary *vertical = OSDictionary::withCapacity(9), *color = OSDictionary::withCapacity(12);
	OSDictionary *refresh = OSDictionary::withCapacity(6), *attributes = OSDictionary::withCapacity(1);
	OSDictionary *product = OSDictionary::withCapacity(1);
	OSArray *timings = OSArray::withCapacity(1), *colors = OSArray::withCapacity(1), *none = OSArray::withCapacity(1);
	if (timing != NULL && horizontal != NULL && vertical != NULL && color != NULL &&
	    refresh != NULL && attributes != NULL && product != NULL &&
	    timings != NULL && colors != NULL && none != NULL) {
		sweet_fb_set_number(color, "ID", SWEET_FB_COLOR_ID);
		sweet_fb_set_number(color, "ElementType", 1);
		sweet_fb_set_number(color, "StandardType", 0);
		sweet_fb_set_number(color, "PixelEncoding", 0);         /* RGB 4:4:4 */
		sweet_fb_set_number(color, "Depth", 8);
		sweet_fb_set_number(color, "Colorimetry", 16);
		sweet_fb_set_number(color, "EOTF", 0);
		sweet_fb_set_number(color, "DynamicRange", 0);
		sweet_fb_set_number(color, "SupportsDSC", 0);
		sweet_fb_set_number(color, "Score", 240999);
		color->setObject("IsPreferred", kOSBooleanTrue);
		color->setObject("IsVirtual", kOSBooleanFalse);
		if (OSData *cd = OSData::withBytes(colorData, sizeof(colorData))) {
			color->setObject("ElementData", cd);
			cd->release();
		}
		colors->setObject(color);

		sweet_fb_set_number(horizontal, "Active", fLogicalW);
		sweet_fb_set_number(horizontal, "Total", hTotal);
		sweet_fb_set_number(horizontal, "SyncWidth", hSync);
		sweet_fb_set_number(horizontal, "BackPorch", hBack);
		sweet_fb_set_number(horizontal, "FrontPorch", hFront);
		sweet_fb_set_number(horizontal, "SyncPolarity", 1);
		sweet_fb_set_number(horizontal, "PixelRepetition", 0);
		sweet_fb_set_number(horizontal, "SyncRate", lineRate);
		sweet_fb_set_number(horizontal, "PreciseSyncRate", lineRate);

		sweet_fb_set_number(vertical, "Active", fLogicalH);
		sweet_fb_set_number(vertical, "Total", vTotal);
		sweet_fb_set_number(vertical, "SyncWidth", vSync);
		sweet_fb_set_number(vertical, "BackPorch", vBack);
		sweet_fb_set_number(vertical, "FrontPorch", vFront);
		sweet_fb_set_number(vertical, "SyncPolarity", 1);
		sweet_fb_set_number(vertical, "PixelRepetition", 0);
		sweet_fb_set_number(vertical, "SyncRate", frameRate);
		sweet_fb_set_number(vertical, "PreciseSyncRate", frameRate);

		sweet_fb_set_number(timing, "ID", SWEET_FB_TIMING_ID);
		sweet_fb_set_number(timing, "ElementType", 0);
		sweet_fb_set_number(timing, "StandardType", 0);
		sweet_fb_set_number(timing, "TimingType", 3);
		sweet_fb_set_number(timing, "ScanInformation", 0);
		sweet_fb_set_number(timing, "Score", 16346);
		sweet_fb_set_number(timing, "AspectRatio", 13);
		sweet_fb_set_number(timing, "PreciseAspectRatio", (uint64_t)fLogicalW * 65536ULL / fLogicalH);
		sweet_fb_set_number(timing, "ValidPixelEncodings", 1);
		sweet_fb_set_number(timing, "MinimumVariableRefreshRate", 0);
		sweet_fb_set_number(timing, "MaximumVariableRefreshRate", 0);
		timing->setObject("IsPreferred", kOSBooleanTrue);
		timing->setObject("IsVirtual", kOSBooleanFalse);
		timing->setObject("IsOverscanned", kOSBooleanFalse);
		timing->setObject("IsInterlaced", kOSBooleanFalse);
		timing->setObject("IsSplit", kOSBooleanFalse);
		timing->setObject("IsPromoted", kOSBooleanFalse);
		timing->setObject("HorizontalAttributes", horizontal);
		timing->setObject("VerticalAttributes", vertical);
		timing->setObject("ColorModes", colors);
		timing->setObject("DiscreteMediaRefreshRates", none);
		timing->setObject("UnsafeColorElementIDs", none);
		timing->setObject("DSCRequiredColorElementIDs", none);
		if (OSData *td = OSData::withBytes(timingData, sizeof(timingData))) {
			timing->setObject("ElementData", td);
			td->release();
		}
		timings->setObject(timing);

		setProperty("TimingElements", timings);
		setProperty("ColorElements", colors);
		setProperty("DPTimingModeId", SWEET_FB_TIMING_ID, 32);
		setProperty("DisplayWidth", fLogicalW, 32);
		setProperty("DisplayHeight", fLogicalH, 32);
		setProperty("PixelClock", pixelClock, 64);
		attributes->setObject("ProductAttributes", product);
		setProperty("DisplayAttributes", attributes);
		uint64_t frameTicks = 0;
		nanoseconds_to_absolutetime(periodNs, &frameTicks);
		uint64_t minInterval = ((periodNs << 32) + 500000000ULL) / 1000000000ULL;
		sweet_fb_set_number(refresh, "displayMinRefreshInterval", minInterval);
		sweet_fb_set_number(refresh, "displayMaxRefreshInterval", minInterval);
		sweet_fb_set_number(refresh, "displayMinRefreshIntervalMachTime", frameTicks);
		sweet_fb_set_number(refresh, "displayMaxRefreshIntervalMachTime", frameTicks);
		sweet_fb_set_number(refresh, "displayRefreshStep", 0);
		sweet_fb_set_number(refresh, "displayRefreshStepMachTime", 0);
		setProperty("IOMFBDisplayRefresh", refresh);
		uint32_t mhz = (uint32_t)(((uint64_t)frameRate * 1000ULL + 32768ULL) >> 16);
		IOLog("SWEET FB: TimingElements %ux%u at %u.%03u Hz (SyncRate %#x, period %llu ns, nominal %u Hz)\n",
		    fLogicalW, fLogicalH, mhz / 1000u, mhz % 1000u, frameRate, periodNs, hz);
	}
	OSSafeReleaseNULL(timings);
	OSSafeReleaseNULL(colors);
	OSSafeReleaseNULL(none);
	OSSafeReleaseNULL(timing);
	OSSafeReleaseNULL(horizontal);
	OSSafeReleaseNULL(vertical);
	OSSafeReleaseNULL(color);
	OSSafeReleaseNULL(refresh);
	OSSafeReleaseNULL(attributes);
	OSSafeReleaseNULL(product);
}

/*
 * 0995: IOMFBDisplayRefresh { displayMinRefreshInterval } in 2^-32 s (2^32 / 90 = 47721859): CA's heartbeat when the
 * render server's environment has no CA_HEARTBEAT_RATE (the order found in QuartzCore: env, this property, 1/60).
 */
void
AppleCLCD::publishRefresh(uint64_t ns)
{
	if (ns < 1000000 || ns > 100000000) {
		return;
	}
	OSDictionary *d = OSDictionary::withCapacity(6);
	if (d == NULL) {
		return;
	}
	uint64_t v = ((ns << 32) + 500000000ULL) / 1000000000ULL;
	uint64_t abs = 0;
	nanoseconds_to_absolutetime(ns, &abs);
	sweet_fb_set_number(d, "displayMinRefreshInterval", v);
	sweet_fb_set_number(d, "displayMinRefreshIntervalMachTime", abs);
	uint64_t maxNs = 0, stepNs = 0;
	if (sweet_fb_vrr >= 2 && sweet_fb_vrr <= 16) {
		/* 0998: the DCP's full set, so that CA sees a variable-rate display (see sweet_fb_vrr) */
		maxNs = ns * sweet_fb_vrr;
		stepNs = sweet_fb_vrr_step_ns >= 1000000 && sweet_fb_vrr_step_ns <= ns ? sweet_fb_vrr_step_ns : ns;
		uint64_t maxAbs = 0, stepAbs = 0;
		sweet_fb_set_number(d, "displayMaxRefreshInterval", ((maxNs << 32) + 500000000ULL) / 1000000000ULL);
		nanoseconds_to_absolutetime(maxNs, &maxAbs);
		sweet_fb_set_number(d, "displayMaxRefreshIntervalMachTime", maxAbs);
		sweet_fb_set_number(d, "displayRefreshStep", ((stepNs << 32) + 500000000ULL) / 1000000000ULL);
		nanoseconds_to_absolutetime(stepNs, &stepAbs);
		sweet_fb_set_number(d, "displayRefreshStepMachTime", stepAbs);
	} else {
		/* DSP-02: keep all 6 DCP refresh keys present on fixed-rate modes too */
		sweet_fb_set_number(d, "displayMaxRefreshInterval", v);
		sweet_fb_set_number(d, "displayMaxRefreshIntervalMachTime", abs);
		sweet_fb_set_number(d, "displayRefreshStep", 0);
		sweet_fb_set_number(d, "displayRefreshStepMachTime", 0);
	}
	setProperty("IOMFBDisplayRefresh", d);
	d->release();
	fRefreshNs = ns;
	IOLog("SWEET FB: IOMFBDisplayRefresh displayMinRefreshInterval %llu (period %llu ns, %llu.%03llu Hz)"
	    " max %llu ns step %llu ns (0998 vrr %u)\n", v, ns, 1000000000000ULL / ns / 1000, 1000000000000ULL / ns % 1000,
	    maxNs, stepNs, sweet_fb_vrr);
}

/*
 * 0995: p vsync [MASK [LEAD_US]] | p vsync refresh [NS]: the tick options (see sweet_vsync); no argument: the state and
 * the panel period and the published refresh.
 * 0998: p vsync vrr N [STEP_NS]: IOMFBDisplayRefresh with max = N periods and the step (0 = one period); N 0 = only
 * the minimum again. Republished at once with the last published (else the measured) period.
 */
void
AppleCLCD::vsyncCmd(const char *q, const char *end)
{
	while (q < end && *q == ' ') {
		q++;
	}
	if (end - q >= 7 && !strncmp(q, "refresh", 7)) {
		q += 7;
		while (q < end && *q == ' ') {
			q++;
		}
		uint64_t ns = 0;
		while (q < end && *q >= '0' && *q <= '9') {
			ns = ns * 10 + (uint64_t)(*q++ - '0');
		}
		if (ns == 0 && fFcPeriod != 0) {
			absolutetime_to_nanoseconds(fFcPeriod, &ns);
		}
		publishRefresh(ns);
		return;
	}
	if (end - q >= 3 && !strncmp(q, "vrr", 3)) {
		q += 3;
		uint32_t n = 0, step = 0;
		while (q < end && *q == ' ') {
			q++;
		}
		while (q < end && *q >= '0' && *q <= '9') {
			n = n * 10 + (uint32_t)(*q++ - '0');
		}
		while (q < end && *q == ' ') {
			q++;
		}
		while (q < end && *q >= '0' && *q <= '9') {
			step = step * 10 + (uint32_t)(*q++ - '0');
		}
		sweet_fb_vrr = n >= 2 && n <= 16 ? n : 0;
		sweet_fb_vrr_step_ns = step;
		uint64_t ns = fRefreshNs;
		if (ns == 0 && fFcPeriod != 0) {
			absolutetime_to_nanoseconds(fFcPeriod, &ns);
		}
		if (ns == 0) {
			ns = nominalPeriodNs();
		}
		publishRefresh(ns);
		return;
	}
	bool set = false;
	uint32_t v = 0, lead = 0;
	bool haveLead = false;
	if (q < end && *q >= '0' && *q <= '9') {
		set = true;
		while (q < end && *q >= '0' && *q <= '9') {
			v = v * 10 + (uint32_t)(*q++ - '0');
		}
		while (q < end && *q == ' ') {
			q++;
		}
		while (q < end && *q >= '0' && *q <= '9') {
			haveLead = true;
			lead = lead * 10 + (uint32_t)(*q++ - '0');
		}
	}
	IOLockLock(fLock);
	if (set) {
		sweet_vsync = v;
		if (haveLead) {
			sweet_vsync_lead = lead > 5000 ? 5000 : lead;
		}
	}
	uint64_t pns = 0;
	absolutetime_to_nanoseconds(fFcPeriod, &pns);
	IOLockUnlock(fLock);
	IOLog("SWEET FB: vsync now %#x lead %u us (1 no timer slop, 4 measured period; 2 and the lead unused since DSP-08); "
	    "panel period %llu ns; refresh published %llu ns\n", sweet_vsync, sweet_vsync_lead, pns, fRefreshNs);
}

/* 1042: kern.sweet_vsync_lock 0|1 (see sweet_vlock). From the sysctl handler (no locks held). */
int
AppleCLCD::vsyncLock(int on)
{
	uint64_t ns = 0;
	IOLockLock(fLock);
	if (on && !sweet_vlock) {
		sweet_vlock_old_vsync = sweet_vsync;
		sweet_vlock_old_refresh = sweet_fb_refresh;
		sweet_vlock_published = fRefreshNs == 0;
		sweet_vsync |= SWEET_VSYNC_CRIT | SWEET_VSYNC_CAL | SWEET_VSYNC_PERIOD;
		sweet_fb_refresh = 1;
		sweet_vlock_ticks = 0;
		absolutetime_to_nanoseconds(fFcPeriod, &ns);
	} else if (!on && sweet_vlock) {
		sweet_vsync = sweet_vlock_old_vsync;
		sweet_fb_refresh = sweet_vlock_old_refresh;
	}
	bool was = sweet_vlock != 0;
	sweet_vlock = on ? 1 : 0;
	IOLockUnlock(fLock);
	if (on && !was) {
		publishRefresh(ns != 0 ? ns : nominalPeriodNs());
	} else if (!on && was && sweet_vlock_published && sweet_fb_refresh == 0) {
		removeProperty("IOMFBDisplayRefresh");
		fRefreshNs = 0;
	}
	IOLog("SWEET FB: vsync lock %d (1042: sweetvsync %#x, refresh %u, panel period %llu ns; CA takes IOMFBDisplayRefresh "
	    "at backboardd start, without CA_HEARTBEAT_RATE)\n", sweet_vlock, sweet_vsync, sweet_fb_refresh, ns);
	return 0;
}

/* 1042: from statLine, every 5 s while the lock is on */
void
AppleCLCD::vsyncLockLine(void)
{
	if (!sweet_vlock) {
		return;
	}
	IOLockLock(fLock);
	uint64_t pns = 0;
	absolutetime_to_nanoseconds(fFcPeriod, &pns);
	uint32_t ticks = sweet_vlock_ticks;
	sweet_vlock_ticks = 0;
	uint64_t rns = fRefreshNs;
	IOLockUnlock(fLock);
	IOLog("SWEET FB: vsync lock 5s: period %llu ns (%llu.%03llu Hz) published %llu ns | ticks %u\n", pns,
	    pns ? 1000000000000ULL / pns / 1000 : 0, pns ? 1000000000000ULL / pns % 1000 : 0, rns, ticks);
}

/*
 * 1049: the first point of CA's display-link grid minus sweet_vsyncphase us that is at least half a grid period after
 * NOW (a late wake skips no grid point and two ticks never come closer than half a period). Exact in ns: the grid
 * period is num / den ns (1 s / 90 is not a whole number of ns, nor of 19.2 MHz ticks).
 */
uint64_t
AppleCLCD::vsyncPhaseNext(uint64_t now)
{
	uint32_t g = sweet_vsyncphase_grid;
	uint64_t num, den, t, pns, at;
	if (g > 1000) {
		num = g;
		den = 1;
	} else if (g > 0) {
		num = NSEC_PER_SEC;
		den = g;
	} else if (fRefreshNs != 0) {
		num = fRefreshNs;
		den = 1;
	} else {
		num = NSEC_PER_SEC;
		den = fHz ? fHz : 60u;
	}
	uint64_t per = num / den;
	if (per < 1000000 || per > 100000000) {         /* outside 10..1000 Hz: the nominal panel rate */
		num = NSEC_PER_SEC;
		den = fHz ? fHz : 60u;
		per = num / den;
	}
	pns = ((uint64_t)sweet_vsyncphase * 1000) % per;
	absolutetime_to_nanoseconds(now, &t);
	t += per / 2;
	uint64_t k = ((t + pns) * den + num - 1) / num;
	nanoseconds_to_absolutetime(k * num / den - pns, &at);
	nanoseconds_to_absolutetime(per, &fPhasePeriodAbs);
	if (at <= now) {
		at = now + fPhasePeriodAbs;
	}
	return at;
}

/* 1049: from statLine, every 5 s while sweet_vsyncphase is on */
void
AppleCLCD::vsyncPhaseLine(void)
{
	uint64_t pns = 0, lsum = 0, lmax = 0;
	absolutetime_to_nanoseconds(fPhasePeriodAbs, &pns);
	absolutetime_to_nanoseconds(sweet_vphase_late_abs, &lsum);
	absolutetime_to_nanoseconds(sweet_vphase_late_max, &lmax);
	uint32_t n = sweet_vphase_ticks;
	sweet_vphase_ticks = 0;
	sweet_vphase_late_abs = sweet_vphase_late_max = 0;
	IOLog("SWEET FB: vsync phase 5s: %u us before a %llu ns grid (grid %u, refresh %llu ns, panel %u Hz) | ticks %u | "
	    "wake late avg %llu us max %llu us\n", sweet_vsyncphase, pns, sweet_vsyncphase_grid, fRefreshNs, fHz, n,
	    n ? lsum / 1000 / n : 0, lmax / 1000);
}

extern "C" int sweet_fb_vsync_lock(int on);
int
sweet_fb_vsync_lock(int on)
{
	if (sweet_fb_instance == NULL) {
		return 19;      /* ENODEV (no errno.h in this file) */
	}
	return sweet_fb_instance->vsyncLock(on);
}

/*
 * ---- DSP-08: FrameInfo / RelbufInfo state & HW vsync IRQ shell glue ----
 * Hardware IRQ handling, RD_PTR_IRQ line math, and irq-thread wakeup live in the
 * pluggable HW display backend (`nami_fb_hw_ops`); AppleCLCD owns the workloop
 * action, FrameInfo/RelbufInfo reporting, and timer watchdog.
 */
extern "C" uint32_t sweet_frame_info;
uint32_t sweet_frame_info = 51; /* GPU-26: 1|2|16|32 (offer, send, 2-key, IOSharedDataQueue mode 1) */
extern "C" int32_t sweet_frame_info_shift_us;
int32_t sweet_frame_info_shift_us;
extern "C" uint32_t sweet_relbuf_info;
uint32_t sweet_relbuf_info = 1; /* GPU-26: send type-7 RelbufInfo so CA skips kern_SwapWait polling */
static const char *const sweet_fi_keys[] = {
	"Presentation_time", "Display_refresh_interval", "Requested_presentation",
	"Frame_completion_time", "Expected_presentation_time",
};
#define SWEET_FI_KEYS           (sizeof(sweet_fi_keys) / sizeof(sweet_fi_keys[0]))
static const char *const sweet_fi_keys2[] = {
	"Presentation_time", "Requested_presentation",
};
#define SWEET_FI_KEYS2          (sizeof(sweet_fi_keys2) / sizeof(sweet_fi_keys2[0]))
static uint32_t sweet_fi_sent, sweet_fi_irq, sweet_fi_now, sweet_fi_back, sweet_fi_off, sweet_fi_seq, sweet_fi_shq_drop;
static uint32_t sweet_relbuf_sent;
/* GPU-26: ring of swapId -> SwapEnd timestamp for Requested_presentation (next TE after SwapEnd). */
static struct { uint32_t swapId; uint64_t reqAbs; } sweet_fi_req[64];
/* GPU-26 bit 64/128: median / FramePhase lead smoothing state (fLock). */
static uint64_t sweet_fi_lead_ring[15];
static uint32_t sweet_fi_lead_pos, sweet_fi_lead_n;
static uint64_t sweet_fi_lead_cur, sweet_fi_last_told;
static uint64_t sweet_fi_fp_ring[32];
static uint32_t sweet_fi_fp_pos, sweet_fi_fp_n, sweet_fi_fp_step;
static uint64_t sweet_fi_fp_lead, sweet_fi_fp_last_now;
static uint64_t sweet_fi_te_anchor, sweet_fi_te_per, sweet_fi_te_last_raw; /* DSP-18 bit 256: PLL-smoothed TE */

/* DSP-08: the IRQ tick, on the work loop gate (as the vsync timer's own action). */
IOReturn
AppleCLCD::vsyncIrqAction(OSObject *target, void *arg0 __unused, void *arg1 __unused,
    void *arg2 __unused, void *arg3 __unused)
{
	AppleCLCD *fb = (AppleCLCD *)target;
	struct nami_fb_vsync_irq_state vs;
	(void)nami_fb_hw_vsync_irq_get_state(&vs);
	if (vs.mode != 1 || fb == NULL || fb->fVsync == NULL) {
		return kIOReturnSuccess;
	}
	IOLockLock(fb->fLock);
	bool timerOwns = fb->fPowerOff || fb->fVsyncPaused || fb->fVsyncIdle;
	IOLockUnlock(fb->fLock);
	uint64_t now = mach_absolute_time(), per = fb->fVsyncAbs;
	if (timerOwns || per == 0) {
		/* off / fade / pause / idle: the timer's, as before; quiet the line until a timer tick sees the panel on */
		nami_fb_hw_vsync_irq_mask(true, false);
		return kIOReturnSuccess;
	}
	if (fb->fLastTickAbs != 0 && now - fb->fLastTickAbs < per / 2) {
		/* a fallback timer tick already ran in this frame; record the skip in backend stats */
		nami_fb_hw_vsync_irq_note_tick(now, per, true, true);
	} else {
		sweet_virq_in_irq = true;
		vsyncFired(fb, fb->fVsync);
		sweet_virq_in_irq = false;
	}
	IOLockLock(fb->fLock);
	timerOwns = fb->fPowerOff || fb->fVsyncPaused || fb->fVsyncIdle;
	IOLockUnlock(fb->fLock);
	if (!timerOwns) {
		/* the watchdog: replaces the deadline vsyncFired just armed; the next IRQ pushes it out again */
		fb->fNextVsync = now + 2 * per;
		fb->fVsync->wakeAtTime(kIOTimeOptionsSweetCritical, fb->fNextVsync, 0);
	}
	return kIOReturnSuccess;
}

/* From statLine, every 5 s while vsync IRQ or frame-info is active (fLock not held). */
static void
sweet_virq_line(bool powerOff)
{
	if (((sweet_frame_info & 2) && (sweet_fi_sent | sweet_fi_off) != 0) || (sweet_relbuf_info && sweet_relbuf_sent != 0)) {
		IOLog("SWEET FINFO 5s: sent %u (edge irq %u latch %u, moved back %u, shq_drop %u) | relbuf %u | no client %u | lead %llu\n",
		    sweet_fi_sent, sweet_fi_irq, sweet_fi_now, sweet_fi_back, sweet_fi_shq_drop, sweet_relbuf_sent, sweet_fi_off,
		    (unsigned long long)sweet_fi_fp_lead);
		sweet_fi_sent = sweet_fi_irq = sweet_fi_now = sweet_fi_back = sweet_fi_off = sweet_fi_shq_drop = sweet_relbuf_sent = 0;
	}
	nami_fb_hw_vsync_irq_5s_line(powerOff, sweet_virq_chords);
}

/*
 * The S6E3HC2's refresh rate: DCS short write 0x53 0x28 = 60 Hz, 0x53 0x38 = 90 Hz, same DSI clock and porches
 * (dsi-panel-s6e3hc2-dvt-dsc-1080p-cmd.dtsi, android-msm-redbull-4.19). Autorefresh starts one frame per TE, so
 * the MDP follows the panel. Then the vsync ticks and SyncRate. tc: also scale INTF1's tear-check vsync_count
 * (the line clock of its read pointer) by old/new rate, as the SDE driver does for a mode switch.
 */
bool
AppleCLCD::measureFcPeriod(uint32_t edges)
{
	if (!fHasHwDpu || edges == 0 || fPowerOff || (nami_fb_hw_autorefresh_get() & (1u << 31)) == 0) {
		return false;
	}
	uint64_t nomNs = nominalPeriodNs();
	uint64_t nomAbs = 0, maxWait = 0;
	nanoseconds_to_absolutetime(nomNs, &nomAbs);
	nanoseconds_to_absolutetime(nomNs * (edges + 8), &maxWait);
	uint64_t deadline = mach_absolute_time() + maxWait;
	uint64_t loAbs = nomAbs * 19 / 20, hiAbs = nomAbs * 21 / 20;
	/*
	 * DSP-04: wait until hardware frame count has settled at the target rate (2 consecutive
	 * in-band +-5% frames) before measuring.
	 */
	uint32_t f = nami_fb_hw_frame_count(), base = f, seen = 0, settled = 0;
	uint32_t settleUs[8] = {}, nSettle = 0, skipped = 0;
	uint64_t prevT = 0, t0 = 0, t1 = 0;
	while (seen < edges && (t1 = mach_absolute_time()) < deadline) {
		IODelay(20);
		uint32_t fn = nami_fb_hw_frame_count();
		if (fn == f) {
			continue;
		}
		t1 = mach_absolute_time();
		uint32_t step = fn - f;
		f = fn;
		if (settled < 2) {
			if (prevT != 0 && step == 1) {
				uint64_t dt = t1 - prevT, dtns = 0;
				absolutetime_to_nanoseconds(dt, &dtns);
				if (nSettle < 8) {
					settleUs[nSettle++] = (uint32_t)(dtns / 1000ULL);
				}
				if (dt > loAbs && dt < hiAbs) {
					settled++;
				} else {
					settled = 0;
					skipped++;
				}
			} else {
				settled = 0;
			}
			prevT = t1;
			if (settled == 2) {
				t0 = t1;
				base = f;
				seen = 0;
			}
		} else {
			seen = f - base;
		}
	}
	char sbuf[96];
	size_t slen = 0;
	sbuf[0] = '\0';
	for (uint32_t i = 0; i < nSettle && slen + 12 < sizeof(sbuf); i++) {
		int n = snprintf(sbuf + slen, sizeof(sbuf) - slen, "%s%u.%02u", i ? "," : "",
		    settleUs[i] / 1000u, (settleUs[i] % 1000u) / 10u);
		if (n > 0) {
			slen += (size_t)n;
		}
	}
	if (settled < 2 || seen < edges || t1 <= t0) {
		IOLog("SWEET FB: measureFcPeriod failed (settled %u seen %u/%u, settle %u [%u oob]: %s ms)\n",
		    settled, seen, edges, nSettle, skipped, slen ? sbuf : "-");
		return false;
	}
	uint64_t p = (t1 - t0) / seen;
	if (p <= loAbs || p >= hiAbs) {
		uint64_t pns = 0;
		absolutetime_to_nanoseconds(p, &pns);
		IOLog("SWEET FB: measureFcPeriod out-of-band %llu ns (settle %u [%u oob]: %s ms)\n",
		    pns, nSettle, skipped, slen ? sbuf : "-");
		return false;
	}
	uint64_t smoothNs = 0;
	absolutetime_to_nanoseconds(p, &smoothNs);
	if (fLock != NULL) {
		IOLockLock(fLock);
	}
	fFcPeriod = p;
	__atomic_store_n(&fFcSmoothNs, smoothNs, __ATOMIC_RELAXED);
	if (fLock != NULL) {
		IOLockUnlock(fLock);
	}
	uint64_t pns = 0;
	absolutetime_to_nanoseconds(p, &pns);
	IOLog("SWEET FB: measured INTF1 period %llu ns (%llu.%03llu Hz over %u frames; settle %u [%u oob]: %s ms)\n",
	    pns, pns ? 1000000000ULL / pns : 0, pns ? (1000000000000ULL / pns) % 1000 : 0, seen,
	    nSettle, skipped, slen ? sbuf : "-");
	return true;
}

bool
AppleCLCD::setHz(uint32_t hz, bool tc)
{
	if (!fHasHwDpu || !fHwInfo.has_dsi_cmd || fPanel == NULL || fPanel->set_refresh_hz == NULL) {
		return false;
	}
	if (fRefreshList.count > 0 && !nami_display_refresh_list_contains(&fRefreshList, hz)) {
		IOLog("SWEET FB: hz %u not in supported refresh list\n", hz);
		return false;
	}
	if (!fDsiReady) {
		if (!nami_fb_hw_dsi_init(NULL, NULL, NULL)) {
			IOLog("SWEET FB: display backend DSI init failed\n");
			return false;
		}
		fDsiReady = true;
	}
	bool ok = fPanel->set_refresh_hz(&fDsiHost, hz);
	IOLog("SWEET FB: hz %u (%s): %s\n", hz, fPanel->name ? fPanel->name : "panel", ok ? "sent" : "NO DMA DONE");
	if (!ok) {
		return false;
	}
	te2Update(hz);          /* DSP-22 */
	nami_sensors_display(fSlpHave ? 0 : 1, fSlpHave ? 0 : fBlWant, hz);
	uint32_t old = fHwHz ? fHwHz : fHz;
	uint64_t period;
	nanoseconds_to_absolutetime(nominalPeriodNs(hz), &period);
	if (fLock != NULL) {
		IOLockLock(fLock);
	}
	fHz = hz;
	fHwHz = hz;
	sweet_fb_hz = hz;      /* 1060 */
	if (fVsyncAbs != 0) {
		fVsyncAbs = period;     /* from the next tick on */
	}
	/* DSP-02: drop the old rate's period (measured again below, then the IRQ chords) */
	fFcPeriod = 0;
	__atomic_store_n(&fFcSmoothNs, 0, __ATOMIC_RELAXED);
	if (fLock != NULL) {
		IOLockUnlock(fLock);
	}
	if (fHasHwDpu && tc && old != hz) {
		nami_fb_hw_scale_tear_vsync(old, hz, &fBaseTearVsync);
	}
	if (fHasHwDpu) {
		(void)measureFcPeriod(16);
	}
	if (sweet_fb_instance != NULL) {
		if (fHasHwDpu && fOwnsDpuReg) {
			struct nami_display_caps dcaps;
			if (sweet_dpu_get_caps(this, &dcaps)) {
				nami_display_caps_register(&dcaps);
			}
		}
		if (sweet_fbx & SWEET_FBX_MODES) {
			publishModes();
		}
		if (sweet_fb_refresh != 0) {
			uint64_t rns = 0;
			if (sweet_fb_refresh > 1000) {
				rns = sweet_fb_refresh;
			} else if (fFcPeriod != 0) {
				absolutetime_to_nanoseconds(fFcPeriod, &rns);
			} else {
				rns = nominalPeriodNs(hz);
			}
			publishRefresh(rns);
		}
	}
	return true;
}

/*
 * ---- SYS-79c: Chip-neutral scanout layer descriptors & backend shell callbacks ----
 * All Qualcomm MDSS/DPU/SSPP/LM/CTL/INTF/DSPP/WB2/SMMU register logic lives in
 * pure-C `qcom/nami_mdss_fb.c` (QcomDisplayMDSS.kext) behind `core/nami_display.h`.
 */
#define SWEET_SCAN_MAX_LAYERS   NAMI_FB_HW_MAX_LAYERS

struct sweet_scan_ly {
	NamiSurface *s;                /* retained, displayUse held (for l0 in 2-layer; primary holds top layer) */
	int          mmuSlot;          /* >= 0 if mapped via display IOMMU, -1 if identity scanPA */
	uint32_t     iova;             /* 32-bit display DMA address (IOMMU slot or scanPA) */
	uint32_t     sx, sy, sw, sh;   /* source rect in surface pixels */
	uint32_t     dx, dy, dw, dh;   /* dest rect in canvas/panel pixels */
	uint32_t     yOff, uvOff;      /* DSP-05: plane 0 / plane 1 byte offsets for NV12 */
	uint32_t     yStride, uvStride;/* DSP-05: plane 0 / plane 1 strides for NV12 */
	bool         isYuv, isP010, isW30r, yuvFull; /* DSP-05/07/09/13: NV12, 10-bit P010, and 'w30r' XR10 */
	uint8_t      yuvStd;           /* 0=BT.601, 1=BT.709, 2=BT.2020 */
	bool         needClean;        /* CPU-written cached non-slot surface: clean dcache before flip */
};

/* DSP-07 B.1 / DSP-09 B: select BT.601 (0) / BT.709 (1) / BT.2020 (2) and limited/full range from IOSurface metadata */
static inline void
sweet_yuv_pick_csc(const NamiSurface *s, bool *full_out, uint8_t *std_out)
{
	bool full = (s->pixelFormat == SWEET_FB_FORMAT_420F || s->pixelFormat == SWEET_FB_FORMAT_XF20);
	uint8_t m = __atomic_load_n(&s->ycbcrMatrix, __ATOMIC_ACQUIRE);
	uint8_t std;
	if (m == 9) {
		std = 2u;       /* explicit ITU-R BT.2020 */
	} else if (m == 6 || m == 5) {
		std = 0u;       /* explicit ITU-R BT.601 */
	} else if (m == 1 || m == 7) {
		std = 1u;       /* explicit ITU-R BT.709 (or SMPTE 240M) */
	} else {
		uint8_t cp = __atomic_load_n(&s->colorPrimaries, __ATOMIC_ACQUIRE);
		uint8_t tf = __atomic_load_n(&s->transferFunction, __ATOMIC_ACQUIRE);
		if (sweet_is_p010_fmt(s->pixelFormat) && (cp == 9 || tf == 16 || tf == 18)) {
			std = 2u;       /* HDR P010 with BT.2020/PQ/HLG metadata -> BT.2020 */
		} else {
			std = (!full && (s->width >= 1280u || s->height >= 720u)) ? 1u : 0u;
		}
	}
	*full_out = full;
	*std_out = std;
}

struct sweet_scan_aux {
	uint32_t      nl;                           /* 0 = legacy full-screen single-surface, 1..3 = multi-layer */
	uint8_t       pipe[SWEET_SCAN_MAX_LAYERS];  /* NAMI_FB_PIPE_* for ly[0..nl-1] */
	sweet_scan_ly ly[SWEET_SCAN_MAX_LAYERS];    /* ly[0..nl-2].s held; ly[nl-1].s == NULL (primary holds top) */
};

static uint32_t sweet_ubwc_skipped_cnt;
static uint32_t sweet_ubwc_corners_cnt;

/* Diagnostic pattern writer for `p mdp test|scale|ssplit|dma|ca` (called via nami_fb_shell_cb.fill_pattern). */
static bool
sweet_fb_fill_pattern(uint64_t pa, uint32_t w, uint32_t h, uint32_t stride, uint32_t seam,
    IOMemoryDescriptor *into)
{
	static const uint32_t bars[8] = {
		0xffffffff, 0xffffff00, 0xff00ffff, 0xff00ff00, 0xffff00ff, 0xffff0000, 0xff0000ff, 0xff000000,
	};
	uint64_t len = round_page((uint64_t)stride * h);
	if (w == 0 || h == 0 || stride < w * 4 || len > sweet_surface_scan_len()) {
		return false;
	}
	IOBufferMemoryDescriptor *ram = OSDynamicCast(IOBufferMemoryDescriptor, into);
	IOMemoryMap *map = NULL;
	if (ram == NULL) {
		IOMemoryDescriptor *md = into;
		if (md != NULL) {
			md->retain();
		} else {
			md = pa ? IOMemoryDescriptor::withPhysicalAddress(pa, len, kIODirectionInOut) : NULL;
		}
		map = md != NULL ? md->map(kIOMapWriteCombineCache) : NULL;
		OSSafeReleaseNULL(md);
		if (map == NULL) {
			return false;
		}
	} else if (ram->getLength() < len) {
		return false;
	}
	uint8_t *base = ram != NULL ? (uint8_t *)ram->getBytesNoCopy() : (uint8_t *)map->getVirtualAddress();
	for (uint32_t y = 0; y < h; y++) {
		uint32_t *row = (uint32_t *)(base + (uint64_t)y * stride);
		for (uint32_t x = 0; x < w; x++) {
			uint32_t c;
			if (x < 4 || x + 4 >= w || y < 4 || y + 4 >= h) {
				c = 0xffffffff;
			} else if (x >= 40 && x < 240 && y >= 40 && y < 240) {
				c = 0xffff0000;
			} else if (x + 1 == seam || x == seam) {
				c = 0xffff0000;
			} else if (y < h / 2) {
				c = bars[x * 8 / w];
			} else {
				c = (x % 64 == 0 || y % 64 == 0) ? 0xffffffff : 0xff303030;
			}
			row[x] = c;
		}
	}
	if (ram != NULL) {
		flush_dcache64((addr64_t)(uintptr_t)base, (unsigned)len, FALSE);
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	OSSafeReleaseNULL(map);
	return true;
}

void
AppleCLCD::mdpTimerFired(OSObject *owner, IOTimerEventSource *sender __unused)
{
	AppleCLCD *fb = OSDynamicCast(AppleCLCD, owner);
	if (fb == NULL) {
		return;
	}
	nami_fb_hw_mdp_timer_fired();
}

void
AppleCLCD::mdpCmd(const char *s, const char *end)
{
	if (!fHasHwDpu) {
		IOLog("SWEET FB: no HW display backend\n");
		return;
	}
	nami_fb_hw_mdp_cmd(s, end);
}

/* ---- Upcall table passed to the HW display backend via nami_fb_hw_bind_shell() ---- */

static uint64_t
shell_vsync_period_abs(void *shell)
{
	AppleCLCD *fb = (AppleCLCD *)shell;
	return fb != NULL ? fb->vsyncPeriodAbs() : 0ULL;
}

static uint64_t
shell_fc_period_ns(void *shell)
{
	AppleCLCD *fb = (AppleCLCD *)shell;
	return fb != NULL ? fb->fcPeriodNs() : 0ULL;
}

static void
shell_vsync_irq_fire(void *shell)
{
	AppleCLCD *fb = (AppleCLCD *)shell;
	if (fb != NULL && fb->vsyncWorkLoop() != NULL) {
		fb->vsyncWorkLoop()->runAction(AppleCLCD::vsyncIrqAction, fb);
	}
}

static void
shell_dirty_kick(void *shell)
{
	AppleCLCD *fb = (AppleCLCD *)shell;
	if (fb == NULL) {
		return;
	}
	IOLockLock(fb->fLock);
	fb->fDirty = fb->fPendingValid;
	IOLockUnlock(fb->fLock);
	fb->vidleKick();
}

static bool
shell_is_display_awake(void *shell)
{
	AppleCLCD *fb = (AppleCLCD *)shell;
	return fb != NULL && !fb->fPowerOff;
}

static bool
shell_is_scanout_live(void *shell __unused)
{
	return sweet_scan_live();
}

static void
shell_get_geometry(void *shell, uint32_t *pw, uint32_t *ph, uint32_t *lw, uint32_t *lh, uint64_t *phys)
{
	AppleCLCD *fb = (AppleCLCD *)shell;
	if (fb == NULL) {
		return;
	}
	if (pw != NULL) *pw = fb->fWidth;
	if (ph != NULL) *ph = fb->fHeight;
	if (lw != NULL) *lw = fb->fLogicalW;
	if (lh != NULL) *lh = fb->fLogicalH;
	if (phys != NULL) *phys = fb->fPhys;
}

static void
shell_set_busy(void *shell, bool busy)
{
	AppleCLCD *fb = (AppleCLCD *)shell;
	if (fb != NULL) {
		fb->fMdpBusy = busy;
	}
}

static void
shell_mdp_timer_arm(void *shell, uint32_t secs)
{
	AppleCLCD *fb = (AppleCLCD *)shell;
	if (fb == NULL || fb->vsyncWorkLoop() == NULL) {
		return;
	}
	if (fb->fMdpTimer == NULL) {
		fb->fMdpTimer = IOTimerEventSource::timerEventSource(fb, AppleCLCD::mdpTimerFired);
		if (fb->fMdpTimer != NULL && fb->vsyncWorkLoop()->addEventSource(fb->fMdpTimer) != kIOReturnSuccess) {
			OSSafeReleaseNULL(fb->fMdpTimer);
		}
	}
	if (fb->fMdpTimer != NULL) {
		fb->fMdpTimer->setTimeoutMS(secs * 1000u);
	}
}

static void
shell_mdp_timer_cancel(void *shell)
{
	AppleCLCD *fb = (AppleCLCD *)shell;
	if (fb != NULL && fb->fMdpTimer != NULL) {
		fb->fMdpTimer->cancelTimeout();
	}
}

static bool
shell_slot_has_surface(void *shell __unused, uint32_t slot, uint64_t *pa_out, uint32_t *id_out)
{
	uint64_t pa = 0;
	NamiSurface *held = (NamiSurface *)nami_surface_scan_copy(slot, &pa);
	if (held == NULL) {
		return false;
	}
	if (pa_out != NULL) *pa_out = pa;
	if (id_out != NULL) *id_out = held->id;
	held->release();
	return true;
}

static bool
shell_fill_pattern(void *shell __unused, uint64_t pa, uint32_t w, uint32_t h,
    uint32_t stride, uint32_t seam, uint32_t slot, bool use_slot_mem, uint64_t *out_pa)
{
	if (use_slot_mem) {
		uint64_t spa = 0;
		IOMemoryDescriptor *md = (IOMemoryDescriptor *)nami_surface_scan_md(slot, &spa);
		if (out_pa != NULL) {
			*out_pa = spa;
		}
		if (md == NULL) {
			return false;
		}
		bool ok = sweet_fb_fill_pattern(spa, w, h, stride, seam, md);
		md->release();
		return ok;
	}
	if (out_pa != NULL) {
		*out_pa = pa;
	}
	return sweet_fb_fill_pattern(pa, w, h, stride, seam, NULL);
}

static NamiSurface *sweet_shell_held_surf[4];

static bool
shell_get_slot_surface(void *shell __unused, uint32_t slot, bool flush_cpu,
    struct nami_fb_hw_layer *out, uint32_t *seed_out, uint32_t *ref_id_out)
{
	if (out == NULL) {
		return false;
	}
	uint64_t pa = 0;
	NamiSurface *s = (NamiSurface *)nami_surface_scan_copy(slot, &pa);
	if (s == NULL) {
		return false;
	}
	if (flush_cpu && !s->ubwcLive && OSDynamicCast(IOBufferMemoryDescriptor, s->memory) != NULL) {
		uintptr_t va = nami_surface_kernel_address(s);
		if (va != 0) {
			flush_dcache64((addr64_t)va, (unsigned)((uint64_t)s->bytesPerRow * s->height), FALSE);
		}
	}
	bzero(out, sizeof(*out));
	out->iova            = (uint32_t)pa;
	out->surf_id         = s->id;
	out->surf_w          = s->width;
	out->surf_h          = s->height;
	out->bytes_per_row   = s->bytesPerRow;
	out->offset          = s->offset;
	out->sx              = 0;
	out->sy              = 0;
	out->sw              = s->width;
	out->sh              = s->height;
	out->ubwc_live       = s->ubwcLive ? 1u : 0u;
	out->ubwc_data_off   = s->ubwcData;
	out->ubwc_meta_off   = s->ubwcMeta;
	out->ubwc_data_pitch = s->ubwcDataPitch;
	out->ubwc_meta_pitch = s->ubwcMetaPitch;
	out->fmt_kind        = NAMI_FB_LY_FMT_BGRA;
	out->edr_gain_q9     = 512u;
	if (seed_out != NULL) {
		*seed_out = s->state != NULL ? *(volatile uint32_t *)((uint8_t *)s->state->getBytesNoCopy() + 0xc) : 0u;
	}
	uint32_t rid = 0;
	for (uint32_t i = 0; i < 4; i++) {
		if (OSCompareAndSwapPtr(NULL, s, (void * volatile *)&sweet_shell_held_surf[i])) {
			rid = i + 1u;
			break;
		}
	}
	if (rid == 0) {
		s->release();
		return false;
	}
	if (ref_id_out != NULL) {
		*ref_id_out = rid;
	}
	return true;
}

static void
shell_release_slot_surface(void *shell __unused, uint32_t ref_id)
{
	if (ref_id == 0 || ref_id > 4u) {
		return;
	}
	uint32_t idx = ref_id - 1u;
	NamiSurface *s = sweet_shell_held_surf[idx];
	if (s != NULL && OSCompareAndSwapPtr(s, NULL, (void * volatile *)&sweet_shell_held_surf[idx])) {
		s->release();
	}
}

static const struct nami_fb_shell_cb sweet_fb_shell_cb = {
	.vsync_period_abs     = shell_vsync_period_abs,
	.fc_period_ns         = shell_fc_period_ns,
	.vsync_irq_fire       = shell_vsync_irq_fire,
	.dirty_kick           = shell_dirty_kick,
	.is_display_awake     = shell_is_display_awake,
	.is_scanout_live      = shell_is_scanout_live,
	.get_geometry         = shell_get_geometry,
	.set_busy             = shell_set_busy,
	.mdp_timer_arm        = shell_mdp_timer_arm,
	.mdp_timer_cancel     = shell_mdp_timer_cancel,
	.slot_has_surface     = shell_slot_has_surface,
	.fill_pattern         = shell_fill_pattern,
	.get_slot_surface     = shell_get_slot_surface,
	.release_slot_surface = shell_release_slot_surface,
};

static const struct nami_fb_shell_cb *
sweet_fb_shell_cb_get(void)
{
	return &sweet_fb_shell_cb;
}

/*
 * ---- 0976: direct scanout (step e of docs/redfin/scanout-plan.md): boot-arg sweetscanout=1 (on) or 2 (slots
 * only, off until p scanout 1); p scanout 0|1 switches live. Inert with sweetscanout=0. 1046: 2 is the default and
 * turns direct on at the first slot swap (sweet_scan_auto); 3 = slots only (the old 2). ----
 *
 * A SwapEnd whose single layer is a CA surface in a scanout slot (0975) is not copied: it waits for the GPU fence
 * submitted at its SwapEnd (0949: SwapEnd comes when CA has queued the rendering, not when the GPU has drawn it),
 * then VIG0/VIG1 are pointed at it (SRC0_ADDR, CTL0 flush) and the next frame start latches both. The first such
 * frame switches the pipes to the scaled geometry of p mdp scale (registers saved as by p mdp test); a frame on any
 * other surface switches them back to the panel buffer (saved registers, flush) and goes the normal way.
 *
 * Never shown before its fence has landed, never written while the GPU may draw: the scanout thread (1 ms polls)
 * flips a frame only after a6 fence >= its SwapEnd fence, and one flip at a time (the next waits for the latch:
 * CTL0's VIG flush bits clear, or INTF1 frame counter +2). Back pressure: SwapEnd K returns once frame K-1 (or a
 * later one) is on screen (at most 50 ms), so with CA's surfaces used in turn CA never draws into the one shown.
 * SwapWait(id) waits (50 ms at most) until swap id or a later one is on screen. Each held frame counts in the
 * surface's displayUse; IOSurfaceIncrementUseCount/Decrement go to clientUse (logged: who uses them).
 */
static struct {
	volatile bool on;               /* frames go direct (p scanout / boot-arg) */
	uint32_t      gate;             /* 0985: 1 = the swapper's GPU submits wait on the CPU; 0 = SwapEnd back pressure
	                                 * (0979/0983); 0989: 2 = the CP waits (CP_WAIT_REG_MEM on the latched-frame word) */
	uint32_t      word;             /* 0989: the latched-frame word as last written (monotonic) */
	uint32_t      armedRef;         /* 0989: the highest reference a gated submit was given */
	uint64_t      armedAbs;         /* ... when that was armed */
	uint32_t      stGpuWait, stGpuRelease;
	bool          corners;          /* 0986: p scanout corners 1: the corner mattes drawn into each frame */
	bool          tribuf;
	bool          adaptActive;      /* 1321: 3rd buffer armed after a missed frame */
	uint32_t      adaptOnTime;      /* 1321: consecutive on-time latches since last miss */           /* 0996: p scanout tribuf 1 / sweetfbx 0x40: honest SwapWait polls, gate by depth */
	uint32_t      gateDepth;        /* 0996: the chain depth the pending gate was set for (2 = K on screen) */
	uint32_t      stTbBusy, stTbDone, stTbStale, stTbShort, stTbGate3;
	/* 1109: tribuf 2 = SwapWait polls answer "complete" only once the swap is off screen (a later one latched) */
	bool          pollRel;
	bool          queue;            /* 1110: kern.sweet_scangate_queue: a newer swap queues behind a pending one (any gate) */
	uint32_t      stRelShown, stHeldSwap, stRepeatSwap, lastSurf;
	uint64_t      stCornerAbs;
	uint32_t      stCorners;
	uint32_t      stHwCorners;      /* DSP-09 A: frames with zero-CPU DMA2 SmartDMA corners */
	int           gatePid;          /* 0985: who swapped (backboardd): its GPU submits wait for gateSeq on screen */
	volatile uint64_t gateSeq;
	uint64_t      stGateAbs;
	uint32_t      stGate, stGateWait, stGateTimeout, stAuxGateWait, stAuxGateTimeout;
	uint32_t      stFlagDisp, stFlagBare, stUnflagged;      /* 1104: the swapper's submits flagged display / bare (not gated) / from a process that never flagged */
	/* 1105: gate 3 (per surface): display submits with a surface id, without one (gated as 1), held for the surface on
	 * screen / pending a latch, wait time, 50 ms timeouts, frames whose successor's display submit passed while they
	 * were still pending (overlap), surfaces not held at all */
	uint32_t      st3Id, st3NoId, st3Shown, st3Pending, st3Timeout, st3Overlap, st3Free;
	uint64_t      st3Abs, st3OvSeq;
	bool          geom;             /* the pipes are in the scaled direct geometry (fLock) */
	bool          entering;
	bool          thread;
	uint32_t      stride;           /* rows of the surfaces the geometry was set for */
	NamiSurface *next, *flipping, *shown;  /* retained, displayUse held (fLock) */
	sweet_scan_aux nextAux, flipAux, shownAux;      /* DSP-01: 2-layer / Source Split metadata */
	struct { NamiSurface *s; sweet_scan_aux aux; uint32_t fence, swap; uint64_t seq, abs; } later[3];  /* 0991: gate 2 queue after next */
	uint32_t      laterN, stQueued, stOverflow;
	uint32_t      nextFence, nextSwap, flipSwap, flipFrame, flipFlushMask, shownSwap;
	uint64_t      nextSeq, flipSeq, shownSeq, seq, flipVirqN;
	uint64_t      nextAbs, flipSwapAbs, flipAbs;
	uint32_t      seed[SWEET_SCAN_SLOTS];
	uint32_t      slotRun;          /* 0979: slot frames in a row (direct only from 3: no switching every frame) */
	uint32_t      chain[8], chainNext;      /* 0979: the last slot frames' surfaces: CA's chain depth */
	uint64_t      chainSeq[8];              /* 0983: ... and their frame numbers */
	uint32_t      depth;                    /* 0983: frames since this frame's surface was last shown */
	uint32_t      stDepthMax, stDepthMin;
	/* 5 s statistics (fLock) */
	uint64_t      stWin, stFenceAbs, stLatchAbs, stLatchMax;
	uint32_t      stFrames, stFlips, stLatched, stDropped, stNonslot, stLate, stBp, stBpTimeout, stWait, stWaitTimeout;
	uint32_t      stEnter, stLeave, stClean, stLatchN, stLatchFc, stHold;
	uint32_t      stLayers2, stLayers3, stLayersFail, stSsplit1;    /* DSP-01/05: 2/3-layer MDP flips, fallbacks, 1-layer ssplit */
	uint32_t      stDma1, stDma2, stDma3, stDmaMix;                 /* DSP-02/05: 1/2/3-layer DMA, mixed VIG+DMA */
	uint32_t      stVigScale, stVigYuv, stVigP010;                  /* DSP-05/09: VIG0 scaled RGB, NV12, & 10-bit P010 */
	bool          wantReap;                                 /* DSP-01: periodic idle SMMU slot reap outside fLock */
	uint32_t      lastSwap, stWaitNewest;   /* 0983: the newest slot swap's id; SwapWaits on it (not waited) */
} sweet_scan;

/*
 * ---- 1116: colour management (Night Shift / True Tone) on the DSPP PCC (logs/research/nightshift-truetone-plan-2026-11-15.md
 * P0 + P1) ----
 *
 * CoreBrightness picks a white point, QuartzCore (backboardd) turns it into a 3x3 matrix and calls
 * IOMobileFramebufferSetMatrix(fb, 9, int64 S31.32[3][3], row-major) = IOMFB selector 55, then
 * SetBrightnessCorrection (50, 16.16). Before 1116 the user client dropped 17/27/50/54/55 (default: case), and its
 * GetMatrix (54) / GetGammaTable (27) answered zeros. The SM7250 DPU has a DSPP behind each layer mixer we scan out
 * through (LM0 -> DSPP0, LM1 -> DSPP1; lito-sde.dtsi qcom,sde-dspp-off <0x55000 0x57000>) with a 3x3 PCC at +0x1700.
 *
 * kern.sweet_cm_trace (default 0; no register write):
 *   bit 0  "SWEET CM:" lines for selectors 17/27 (gamma: size, checksum, a few entries), 19, 50, 51, 54, 55 (location and
 *          the nine S31.32 values as decimals; each new matrix only), 57, 68, 69, 84, and every PCC commit; at most 20
 *          lines a second (the number dropped goes with the next line)
 *   bit 1  writing a value with it dumps DSPP0/1 (PCC enable/constants/coefficients, GC, IGC/PA/gamut op modes, DSPP
 *          top) and CTL0 once, from the sysctl caller (also: p cm dump)
 * kern.sweet_cm (default 1 since KMV-08; was set late by sweet-early.sh):
 *   bit 0  the last accepted sel 55 matrix (location 9) goes to DSPP0 + DSPP1 PCC (1.0 = 0x8000, enable bit 0) at the
 *          next direct-scanout flip, its DSPP flush bits (13, 14) ORed into that flip's CTL0 flush write. With no flip
 *          (static screen) the scanout thread writes them itself once nothing is in flight (or after 50 ms), under
 *          fLock, the lock every flip is written under (no scanout thread: the caller, under fLock). GetMatrix (54)
 *          then answers the stored matrix (identity before the first one, or for another location) and GetGammaTable
 *          (27) the table last set by 17 (zeros before one). With 0 both answer zeros as before 1116. Writing 0
 *          disables PCC (bypass = identity) at the next frame.
 *   bit 1  (GPU-23, default on) gamma-domain matrix: QuartzCore's matrix is for linear light (Apple's display pipe
 *          degammas, multiplies, regammas), but the DSPP PCC here works on the gamma-encoded pixels (no IGC/GC is
 *          programmed), so a True Tone diag(0.88, 0.79, 0.63) warmed about twice as much as on an iPhone (blue 0.63
 *          is 0.36 in linear light). Each row r is scaled by g_r / s_r, where s_r is the row sum (its gain on a grey)
 *          and g_r = s_r^(1/2.2): greys and white come out exactly as Apple's linear path, the cross terms keep their
 *          proportions. 0: the matrix as received (before GPU-23).
 * The matrix is stored (and guarded) with kern.sweet_cm 0 too, so turning it on applies CoreBrightness's current state.
 * Guard (always): a matrix with a coefficient outside [-2, 2], every row sum < 0.15 (nearly black), or a row sum > 1.6 /
 * a row's positive terms > 2 (clipping) is refused and logged, the previous one stays; identity is always taken.
 * Gamma (GC/IGC) is never written: sel 17 is stored and traced only. The brightness correction (50) is stored only.
 *
 * Unverified on the phone (plan 2.1), hence the pokes: the register orientation (downstream sde_hw_color_proc_v4:
 * plane = output at +4 * plane, coefficient of input R/G/B at +0x10/+0x1c/+0x28; upstream dpu_hw_dspp.c names them the
 * other way round) and the negative encoding (until known, negatives are written as 0).
 *   p cm                       state line
 *   p cm dump                  the DSPP/CTL0 dump (as kern.sweet_cm_trace bit 1)
 *   p cm test r|g|b|warm|id|rg|neg   a fixed matrix on PCC whatever kern.sweet_cm says (until p cm test off):
 *                              r/g/b one channel only (whole screen red / green / blue: the channel order); warm =
 *                              diag(1, 0.78, 0.55); id = identity with PCC enabled (no visible change: the write path);
 *                              rg = R_out <- G_in (right orientation: red turns black, green turns yellow; transposed:
 *                              red turns green, green stays green); neg = R_out = R - 0.5 G (negatives taken: white
 *                              turns cyan-ish; written as 0: no change; read as a large positive: green turns yellow)
 *   p cm test off              back to kern.sweet_cm
 *   p cm swap [0|1]            1: write the transpose (input-major registers); no argument: toggle
 *   p cm neg 0|1|2             negatives: 0 written as 0 (default), 1 two's complement (32 bits), 2 sign-magnitude
 *                              (bit 17 sign, S2.15)
 */
#define SWEET_CM_ONE            0x8000          /* 1.0 in PCC units (S.15) */
#define SWEET_CM_GAMMA_BYTES    3084u           /* 3 x 257 x u32 */

extern "C" {
uint32_t sweet_cm_trace = 0;    /* kern.sweet_cm_trace (bsd/dev/sweet_gpu.c) */
uint32_t sweet_cm = 3;          /* kern.sweet_cm (KMV-08: default 1; GPU-23: + 2 gamma-domain matrix) */
void sweet_cm_ctl(uint32_t what);
}

static struct {
	int64_t     m[9];           /* the last accepted sel 55 matrix, location 9 (S31.32, row = output) */
	bool        have;
	int64_t     seen[9];        /* the last one received (trace: new matrices only) */
	uint32_t    seenLoc;
	bool        seenAny;
	uint32_t    gamma[SWEET_CM_GAMMA_BYTES / 4];
	uint32_t    gammaSize;      /* bytes stored from the last sel 17, 0 = none */
	uint32_t    bc;             /* sel 50 (16.16), stored only */
	int32_t     test[9];        /* p cm test (PCC units, row = output) */
	const char *testName;       /* NULL = no test */
	bool        swap;
	uint32_t    neg;
	bool        dirty;          /* PCC differs from what it should be: commit at the next flip / idle look */
	uint64_t    dirtyAbs;
	bool        on;             /* PCC enabled by the last commit */
	bool        touched;        /* PCC written at least once this boot (before that, bypass needs no write) */
	int32_t     hw[9];          /* the last commit's coefficients */
	uint32_t    nAccepted, nRefused, nCommits, nMerged, nLone, nNegClamped;
	uint64_t    checkAbs;       /* a lone commit's flush, read back at the scanout thread's next look */
	/* trace rate limit (racy by design: log lines only) */
	uint64_t    trWin;
	uint32_t    trN, trDropped;
} sweet_cm_st;

static const int32_t sweet_cm_ident[9] = { SWEET_CM_ONE, 0, 0, 0, SWEET_CM_ONE, 0, 0, 0, SWEET_CM_ONE };

/* fixed point with SHIFT fraction bits as [-]d.dddd */
static void
sweet_cm_dec(char *b, size_t n, int64_t v, uint32_t shift)
{
	uint64_t a = v < 0 ? (uint64_t)(-(v + 1)) + 1 : (uint64_t)v;
	uint64_t fr = ((a & ((1ULL << shift) - 1)) * 10000ULL) >> shift;
	snprintf(b, n, "%s%llu.%04llu", v < 0 ? "-" : "", a >> shift, fr);
}

static bool
sweet_cm_tr_take(void)
{
	uint64_t now = mach_absolute_time(), ns;
	absolutetime_to_nanoseconds(now - sweet_cm_st.trWin, &ns);
	if (sweet_cm_st.trWin == 0 || ns >= NSEC_PER_SEC) {
		sweet_cm_st.trWin = now;
		sweet_cm_st.trN = 0;
		if (sweet_cm_st.trDropped != 0) {
			IOLog("SWEET CM: (%u lines dropped by the rate limit)\n", sweet_cm_st.trDropped);
			sweet_cm_st.trDropped = 0;
		}
	}
	if (sweet_cm_st.trN >= 20) {
		sweet_cm_st.trDropped++;
		return false;
	}
	sweet_cm_st.trN++;
	return true;
}

/* nine values as "a b c | d e f | g h i" */
static void
sweet_cm_fmt9(char *b, size_t n, const int64_t *v, uint32_t shift)
{
	size_t o = 0;
	for (uint32_t i = 0; i < 9 && o + 1 < n; i++) {
		char d[24];
		sweet_cm_dec(d, sizeof(d), v[i], shift);
		int k = snprintf(b + o, n - o, "%s%s", i == 0 ? "" : (i % 3 == 0 ? " | " : " "), d);
		if (k < 0) {
			break;
		}
		o += (size_t)k;
	}
}

static void
sweet_cm_fmt9p(char *b, size_t n, const int32_t *c)
{
	int64_t v[9];
	for (uint32_t i = 0; i < 9; i++) {
		v[i] = c[i];
	}
	sweet_cm_fmt9(b, n, v, 15);
}

/* S31.32 -> PCC units (1.0 = 0x8000), rounded, clamped to [-4, 4) */
static int32_t
sweet_cm_to_pcc(int64_t v)
{
	if (v > (4LL << 32)) {
		return 0x1ffff;
	}
	if (v < -(4LL << 32)) {
		return -0x20000;
	}
	int64_t c = (v + (1LL << 16)) >> 17;
	return (int32_t)(c > 0x1ffff ? 0x1ffff : (c < -0x20000 ? -0x20000 : c));
}

static bool
sweet_cm_is_ident(const int32_t c[9])
{
	return memcmp(c, sweet_cm_ident, sizeof(sweet_cm_ident)) == 0;
}

/* Always on. NULL: taken; else why not. PCC units, row = output. */
static const char *
sweet_cm_guard(const int32_t c[9])
{
	if (sweet_cm_is_ident(c)) {
		return NULL;
	}
	bool lit = false;
	for (uint32_t i = 0; i < 9; i++) {
		if (c[i] > 2 * SWEET_CM_ONE || c[i] < -2 * SWEET_CM_ONE) {
			return "a coefficient outside [-2, 2]";
		}
	}
	for (uint32_t r = 0; r < 3; r++) {
		int32_t sum = 0, pos = 0;
		for (uint32_t k = 0; k < 3; k++) {
			sum += c[3 * r + k];
			pos += c[3 * r + k] > 0 ? c[3 * r + k] : 0;
		}
		if (sum >= SWEET_CM_ONE * 15 / 100) {
			lit = true;
		}
		if (sum > SWEET_CM_ONE * 16 / 10 || pos > 2 * SWEET_CM_ONE) {
			return "a row would clip (sum > 1.6 or positive terms > 2)";
		}
	}
	return lit ? NULL : "every row sum < 0.15 (nearly black)";
}


/* GPU-23: x^(1/2.2) for x = i / 128 (i = 0..208, x up to 1.625), in PCC units (1.0 = 0x8000) */
static const uint16_t sweet_cm_root22[209] = {
	0, 3611, 4948, 5950, 6781, 7505, 8153, 8745, 9292, 9803, 10284, 10740, 11173, 11587, 11984, 12366, 12734,
	13089, 13434, 13768, 14093, 14409, 14717, 15017, 15311, 15597, 15878, 16153, 16422, 16686, 16945, 17200,
	17450, 17695, 17937, 18175, 18409, 18640, 18867, 19091, 19312, 19530, 19745, 19958, 20167, 20375, 20579,
	20781, 20981, 21179, 21374, 21567, 21758, 21948, 22135, 22320, 22504, 22686, 22866, 23044, 23221, 23396,
	23570, 23742, 23912, 24081, 24249, 24415, 24580, 24744, 24906, 25067, 25227, 25386, 25543, 25700, 25855,
	26009, 26162, 26314, 26465, 26615, 26763, 26911, 27058, 27204, 27349, 27493, 27636, 27779, 27920, 28061,
	28201, 28340, 28478, 28615, 28751, 28887, 29022, 29156, 29290, 29423, 29555, 29686, 29817, 29947, 30076,
	30205, 30333, 30460, 30587, 30713, 30838, 30963, 31087, 31211, 31334, 31457, 31579, 31700, 31821, 31941,
	32061, 32180, 32299, 32417, 32534, 32651, 32768, 32884, 33000, 33115, 33230, 33344, 33457, 33571, 33684,
	33796, 33908, 34019, 34130, 34241, 34351, 34461, 34570, 34679, 34788, 34896, 35003, 35111, 35218, 35324,
	35430, 35536, 35641, 35746, 35851, 35955, 36059, 36163, 36266, 36369, 36471, 36574, 36675, 36777, 36878,
	36979, 37079, 37179, 37279, 37379, 37478, 37577, 37675, 37774, 37872, 37969, 38067, 38164, 38261, 38357,
	38453, 38549, 38645, 38740, 38835, 38930, 39024, 39119, 39212, 39306, 39400, 39493, 39586, 39678, 39771,
	39863, 39955, 40046, 40137, 40229, 40319, 40410, 40500, 40591, 40680, 40770, 40859,
};

/* GPU-23 (kern.sweet_cm & 2): a linear-light matrix -> its gamma-domain equivalent for greys (see the block above) */
static void
sweet_cm_gamma_domain(int32_t c[9])
{
	for (uint32_t r = 0; r < 3; r++) {
		int32_t s = c[3 * r] + c[3 * r + 1] + c[3 * r + 2];
		if (s <= SWEET_CM_ONE / 64 || s >= 208 * 256) {
			continue;       /* nearly black or past the table: as received (the guard judges the result) */
		}
		uint32_t i = (uint32_t)s >> 8, f = (uint32_t)s & 0xffu;
		int64_t g = sweet_cm_root22[i] + (((int64_t)(sweet_cm_root22[i + 1] - sweet_cm_root22[i]) * f) >> 8);
		for (uint32_t k = 0; k < 3; k++) {
			c[3 * r + k] = (int32_t)(((int64_t)c[3 * r + k] * g + s / 2) / s);
		}
	}
}

/* What PCC should hold now (fLock). False: bypass. */
static bool
sweet_cm_want_locked(int32_t c[9], const char **src)
{
	if (sweet_cm_st.testName != NULL) {
		memcpy(c, sweet_cm_st.test, sizeof(sweet_cm_st.test));
		*src = sweet_cm_st.testName;
		return true;
	}
	if ((sweet_cm & 1) && sweet_cm_st.have) {
		for (uint32_t i = 0; i < 9; i++) {
			c[i] = sweet_cm_to_pcc(sweet_cm_st.m[i]);
		}
		if (sweet_cm & 2) {
			sweet_cm_gamma_domain(c);
		}
		if (!sweet_cm_is_ident(c)) {
			*src = "SetMatrix";
			return true;
		}
	}
	memcpy(c, sweet_cm_ident, sizeof(sweet_cm_ident));
	*src = "bypass";
	return false;
}

/* Write color matrix via HW display backend (fLock). False: nothing written. */
static bool
sweet_cm_write_locked(const char *how)
{
	int32_t c[9];
	const char *src;
	bool en = sweet_cm_want_locked(c, &src);
	sweet_cm_st.dirty = false;
	if (!en && !sweet_cm_st.touched) {
		return false;   /* never written: leave bootloader state alone */
	}
	uint32_t clamped = 0;
	if (!nami_fb_hw_cm_write(en, c, sweet_cm_st.swap, sweet_cm_st.neg, &clamped)) {
		return false;
	}
	sweet_cm_st.touched = true;
	sweet_cm_st.on = en;
	memcpy(sweet_cm_st.hw, c, sizeof(c));
	sweet_cm_st.nCommits++;
	sweet_cm_st.nNegClamped += clamped;
	if (((sweet_cm_trace & 1) || sweet_cm_st.testName != NULL || sweet_cm_st.nCommits <= 3) && sweet_cm_tr_take()) {
		char t[200];
		sweet_cm_fmt9p(t, sizeof(t), c);
		IOLog("SWEET CM: PCC %s (%s, %s): [%s] swap %u neg %u%s\n", en ? "applied" : "off", src, how, t,
		    sweet_cm_st.swap, sweet_cm_st.neg, clamped ? " (negatives written as 0)" : "");
	}
	return true;
}

/* From the direct-scanout flip (fLock): true if PCC was written and must flush with the flip. */
static bool
sweet_cm_flip_locked(void)
{
	if (__probable(!sweet_cm_st.dirty)) {
		return false;
	}
	if (!sweet_cm_write_locked("flip")) {
		return false;
	}
	sweet_cm_st.nMerged++;
	return true;
}

/* A commit with its own flush (fLock): only where no flip is in flight. */
static void
sweet_cm_lone_locked(uint64_t now)
{
	if (!sweet_cm_write_locked("idle")) {
		return;
	}
	nami_fb_hw_cm_lone_flush();
	sweet_cm_st.nLone++;
	sweet_cm_st.checkAbs = now;
}

/* The scanout thread's look (fLock): a change with no flip to carry it, and the read-back of a lone flush. */
static void
sweet_cm_idle_locked(uint64_t now)
{
	uint64_t ns;
	if (sweet_cm_st.dirty && sweet_scan.flipping == NULL) {
		absolutetime_to_nanoseconds(now - sweet_cm_st.dirtyAbs, &ns);
		if (sweet_scan.next == NULL || !sweet_scan.on || ns > 50 * NSEC_PER_MSEC) {
			sweet_cm_lone_locked(now);
		}
	}
	if (sweet_cm_st.checkAbs != 0) {
		absolutetime_to_nanoseconds(now - sweet_cm_st.checkAbs, &ns);
		if (ns > 40 * NSEC_PER_MSEC) {
			sweet_cm_st.checkAbs = 0;
			if (((sweet_cm_trace & 1) || sweet_cm_st.testName != NULL || sweet_cm_st.nLone <= 3) && sweet_cm_tr_take()) {
				uint32_t f = 0, p0 = 0, p1 = 0;
				nami_fb_hw_cm_check_flush(&f, &p0, &p1);
				IOLog("SWEET CM: lone flush %u: ctl0 flush %x (DSPP bits %s after %llu ms), PCC en %x/%x\n",
				    sweet_cm_st.nLone, f, (f & 0x6000u) ? "STILL PENDING" : "latched", ns / NSEC_PER_MSEC,
				    p0, p1);
			}
		}
	}
}

/* Something changed what PCC should hold (fLock). */
static void
sweet_cm_kick_locked(AppleCLCD *fb)
{
	sweet_cm_st.dirty = true;
	sweet_cm_st.dirtyAbs = mach_absolute_time();
	if (sweet_scan.thread) {
		IOLockWakeup(fb->fLock, &sweet_scan, false);
	} else {
		sweet_cm_lone_locked(sweet_cm_st.dirtyAbs);
	}
}

/* Read only: DSPP/CTL dump via HW backend. */
static void
sweet_cm_dump(const char *why)
{
	nami_fb_hw_cm_dump(why);
}

static void
sweet_cm_state(const char *why)
{
	char t[200];
	sweet_cm_fmt9p(t, sizeof(t), sweet_cm_st.hw);
	IOLog("SWEET CM: %s: kern.sweet_cm %u trace %u | PCC %s [%s] | swap %u neg %u | test %s | SetMatrix taken %u refused "
	    "%u%s | commits %u (at a flip %u, idle %u), negatives written as 0 %u | brightness corr %#x | gamma %u bytes\n",
	    why, sweet_cm, sweet_cm_trace, sweet_cm_st.on ? "on" : (sweet_cm_st.touched ? "off" : "untouched"), t,
	    sweet_cm_st.swap, sweet_cm_st.neg, sweet_cm_st.testName ? sweet_cm_st.testName : "off", sweet_cm_st.nAccepted,
	    sweet_cm_st.nRefused, sweet_cm_st.have ? "" : " (none yet)", sweet_cm_st.nCommits, sweet_cm_st.nMerged,
	    sweet_cm_st.nLone, sweet_cm_st.nNegClamped, sweet_cm_st.bc, sweet_cm_st.gammaSize);
}

/* sel 55 (externalMethod, no lock held): guard, store, apply. The status for the trace line. */
static const char *
sweet_cm_set_matrix(AppleCLCD *fb, uint32_t loc, const int64_t m[9])
{
	if (loc != 9) {
		return "ignored (location is not 9)";
	}
	int32_t c[9];
	for (uint32_t i = 0; i < 9; i++) {
		c[i] = sweet_cm_to_pcc(m[i]);
	}
	const char *why = sweet_cm_guard(c);
	IOLockLock(fb->fLock);
	if (why != NULL) {
		sweet_cm_st.nRefused++;
		IOLockUnlock(fb->fLock);
		if ((sweet_cm || sweet_cm_trace) && sweet_cm_tr_take()) {
			char t[240];
			sweet_cm_fmt9(t, sizeof(t), m, 32);
			IOLog("SWEET CM: SetMatrix refused (%s), the previous one stays: [%s]\n", why, t);
		}
		return why;
	}
	bool change = !sweet_cm_st.have || memcmp(sweet_cm_st.m, m, sizeof(sweet_cm_st.m)) != 0;
	memcpy(sweet_cm_st.m, m, sizeof(sweet_cm_st.m));
	sweet_cm_st.have = true;
	sweet_cm_st.nAccepted++;
	if (change && (sweet_cm & 1) && sweet_cm_st.testName == NULL) {
		sweet_cm_kick_locked(fb);
	}
	IOLockUnlock(fb->fLock);
	return (sweet_cm & 1) ? "taken" : "stored (kern.sweet_cm 0)";
}

/* sel 54 with kern.sweet_cm & 1: the stored matrix, identity before one / for another location */
static void
sweet_cm_get_matrix(AppleCLCD *fb, uint32_t loc, int64_t m[9], const char **what)
{
	IOLockLock(fb->fLock);
	if (loc == 9 && sweet_cm_st.have) {
		memcpy(m, sweet_cm_st.m, sizeof(sweet_cm_st.m));
		*what = "the stored matrix";
	} else {
		for (uint32_t i = 0; i < 9; i++) {
			m[i] = (i % 4 == 0) ? (1LL << 32) : 0;
		}
		*what = "identity";
	}
	IOLockUnlock(fb->fLock);
}

/* kern.sweet_cm_trace & 1, after the selector ran (outputs filled in) */
static void
sweet_cm_trace_sel(uint32_t selector, IOExternalMethodArguments *args, IOReturn ret, const char *note)
{
	char name[32];
	switch (selector) {
	case 17: case 19: case 27: case 50: case 51: case 54: case 55: case 57: case 68: case 69: case 84:
		break;
	default:
		return;
	}
	const uint8_t *in = args->structureInputDescriptor == NULL ? (const uint8_t *)args->structureInput : NULL;
	uint32_t inSize = args->structureInputSize;
	if (selector == 55 && in != NULL && inSize >= 72) {
		int64_t m[9];
		uint32_t loc = args->scalarInputCount ? (uint32_t)args->scalarInput[0] : 0xffffffffu;
		memcpy(m, in, sizeof(m));
		if (sweet_cm_st.seenAny && loc == sweet_cm_st.seenLoc && memcmp(m, sweet_cm_st.seen, sizeof(m)) == 0) {
			return;         /* each new matrix only */
		}
		memcpy(sweet_cm_st.seen, m, sizeof(m));
		sweet_cm_st.seenLoc = loc;
		sweet_cm_st.seenAny = true;
		if (!sweet_cm_tr_take()) {
			return;
		}
		char t[240];
		sweet_cm_fmt9(t, sizeof(t), m, 32);
		proc_selfname(name, sizeof(name));
		IOLog("SWEET CM: %s SetMatrix loc %u [%s] -> 0x%x %s\n", name, loc, t, ret, note ? note : "");
		return;
	}
	if (!sweet_cm_tr_take()) {
		return;
	}
	proc_selfname(name, sizeof(name));
	if ((selector == 17 && in != NULL) || selector == 27) {
		const uint8_t *tb = selector == 17 ? in : (args->structureOutputDescriptor == NULL ?
		    (const uint8_t *)args->structureOutput : NULL);
		uint32_t sz = selector == 17 ? inSize : args->structureOutputSize, sum = 0, e[9] = { 0 };
		if (tb != NULL) {
			for (uint32_t i = 0; i + 4 <= sz; i += 4) {
				uint32_t w;
				memcpy(&w, tb + i, 4);
				sum = (sum << 1 | sum >> 31) ^ w;
			}
			for (uint32_t ch = 0; ch < 3; ch++) {
				static const uint32_t at[3] = { 0, 128, 256 };
				for (uint32_t k = 0; k < 3; k++) {
					uint32_t off = (ch * 257 + at[k]) * 4;
					if (off + 4 <= sz) {
						memcpy(&e[ch * 3 + k], tb + off, 4);
					}
				}
			}
		}
		IOLog("SWEET CM: %s %s %u bytes, checksum %08x, r[0,128,256] %x %x %x g %x %x %x b %x %x %x -> 0x%x %s\n", name,
		    selector == 17 ? "SetGammaTable" : "GetGammaTable out", sz, sum, e[0], e[1], e[2], e[3], e[4], e[5], e[6],
		    e[7], e[8], ret, note ? note : "");
		return;
	}
	if (selector == 50 && args->scalarInputCount >= 1) {
		char d[24];
		sweet_cm_dec(d, sizeof(d), (int64_t)(uint32_t)args->scalarInput[0], 16);
		IOLog("SWEET CM: %s SetBrightnessCorrection %#llx (%s) -> 0x%x (stored only)\n", name, args->scalarInput[0], d, ret);
		return;
	}
	if (selector == 54) {
		char t[240] = "";
		if (args->structureOutputDescriptor == NULL && args->structureOutput != NULL && args->structureOutputSize >= 72) {
			int64_t m[9];
			memcpy(m, args->structureOutput, sizeof(m));
			sweet_cm_fmt9(t, sizeof(t), m, 32);
		}
		IOLog("SWEET CM: %s GetMatrix loc %llu out %u: [%s] -> 0x%x %s\n", name,
		    args->scalarInputCount ? args->scalarInput[0] : 0ULL, args->structureOutputSize, t, ret, note ? note : "");
		return;
	}
	uint64_t w = 0;
	if (in != NULL && inSize > 0) {
		memcpy(&w, in, inSize < 8 ? inSize : 8);
	}
	IOLog("SWEET CM: %s sel %u in %u [%#llx %#llx] struct %u [%#llx] out %u/%u [%#llx] -> 0x%x\n", name, selector,
	    args->scalarInputCount, args->scalarInputCount ? args->scalarInput[0] : 0ULL,
	    args->scalarInputCount > 1 ? args->scalarInput[1] : 0ULL, inSize, w, args->scalarOutputCount,
	    args->structureOutputSize, args->scalarOutputCount ? args->scalarOutput[0] : 0ULL, ret);
}

/* From the sysctl handlers (bsd/dev/sweet_gpu.c, no lock held): 1 kern.sweet_cm changed, 2 dump. */
void
sweet_cm_ctl(uint32_t what)
{
	AppleCLCD *fb = sweet_fb_instance;
	if (what == 2) {
		sweet_cm_dump("kern.sweet_cm_trace");
		return;
	}
	if (fb == NULL) {
		return;
	}
	IOLockLock(fb->fLock);
	sweet_cm_kick_locked(fb);
	IOLockUnlock(fb->fLock);
	sweet_cm_state("kern.sweet_cm");
}

/* p cm ... (fbCmd, no lock held) */
static void
sweet_cm_cmd(AppleCLCD *fb, const char *q, const char *end)
{
	static const struct { const char *name; int32_t c[9]; } tests[] = {
		{ "r",    { SWEET_CM_ONE, 0, 0, 0, 0, 0, 0, 0, 0 } },
		{ "g",    { 0, 0, 0, 0, SWEET_CM_ONE, 0, 0, 0, 0 } },
		{ "b",    { 0, 0, 0, 0, 0, 0, 0, 0, SWEET_CM_ONE } },
		{ "warm", { SWEET_CM_ONE, 0, 0, 0, 0x63d7, 0, 0, 0, 0x4666 } },        /* 1, 0.78, 0.55 */
		{ "id",   { SWEET_CM_ONE, 0, 0, 0, SWEET_CM_ONE, 0, 0, 0, SWEET_CM_ONE } },
		{ "rg",   { 0, SWEET_CM_ONE, 0, 0, SWEET_CM_ONE, 0, 0, 0, SWEET_CM_ONE } },
		{ "neg",  { SWEET_CM_ONE, -0x4000, 0, 0, SWEET_CM_ONE, 0, 0, 0, SWEET_CM_ONE } },
	};
	while (q < end && *q == ' ') {
		q++;
	}
	const char *w = q;
	while (q < end && *q != ' ') {
		q++;
	}
	size_t wl = (size_t)(q - w);
	while (q < end && *q == ' ') {
		q++;
	}
	const char *a = q;
	while (q < end && *q != ' ') {
		q++;
	}
	size_t al = (size_t)(q - a);
	if (wl == 4 && !strncmp(w, "dump", 4)) {
		sweet_cm_dump("p cm dump");
		return;
	}
	if (wl == 0) {
		sweet_cm_state("p cm");
		return;
	}
	IOLockLock(fb->fLock);
	if (wl == 4 && !strncmp(w, "test", 4)) {
		if (al == 3 && !strncmp(a, "off", 3)) {
			sweet_cm_st.testName = NULL;
		} else {
			uint32_t i;
			for (i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
				if (strlen(tests[i].name) == al && !strncmp(tests[i].name, a, al)) {
					break;
				}
			}
			if (i == sizeof(tests) / sizeof(tests[0])) {
				IOLockUnlock(fb->fLock);
				IOLog("SWEET CM: p cm test r|g|b|warm|id|rg|neg|off\n");
				return;
			}
			const char *why = sweet_cm_guard(tests[i].c);
			if (why != NULL) {
				IOLockUnlock(fb->fLock);
				IOLog("SWEET CM: test %s refused by the guard (%s)\n", tests[i].name, why);
				return;
			}
			memcpy(sweet_cm_st.test, tests[i].c, sizeof(sweet_cm_st.test));
			sweet_cm_st.testName = tests[i].name;
		}
	} else if (wl == 4 && !strncmp(w, "swap", 4)) {
		sweet_cm_st.swap = al ? *a == '1' : !sweet_cm_st.swap;
	} else if (wl == 3 && !strncmp(w, "neg", 3)) {
		sweet_cm_st.neg = (al && *a >= '0' && *a <= '2') ? (uint32_t)(*a - '0') : 0;
	} else {
		IOLockUnlock(fb->fLock);
		IOLog("SWEET CM: p cm [dump | test r|g|b|warm|id|rg|neg|off | swap [0|1] | neg 0|1|2]\n");
		return;
	}
	sweet_cm_kick_locked(fb);
	IOLockUnlock(fb->fLock);
	sweet_cm_state("p cm");
}

/*
 * 0989: the latched-frame word (gate 2). Only goes up: the frame on screen, or, to release every wait armed so far
 * (gate change, scanout off, leaving the direct geometry, a wait past 50 ms), the newest reference given out.
 */
static void
sweet_scan_word_locked(uint32_t v)
{
	if ((int32_t)(v - sweet_scan.word) > 0) {
		sweet_scan.word = v;
		fbgpu_frame_shown(v);
	}
}

static void
sweet_scan_release_locked(void)
{
	if ((int32_t)(sweet_scan.armedRef - sweet_scan.word) > 0) {
		sweet_scan.stGpuRelease++;
	}
	sweet_scan_word_locked(sweet_scan.armedRef);
	sweet_scan_word_locked((uint32_t)sweet_scan.shownSeq);
}

static bool
sweet_scan_live(void)
{
	return sweet_scan.on;
}


static void
sweet_scan_hold(NamiSurface *s)
{
	s->retain();
	OSIncrementAtomic(&s->displayUse);
	nami_surface_publish_use(s);    /* 0983: in use for CA's swap chain */
}

static void
sweet_scan_drop(NamiSurface **sp)
{
	if (*sp != NULL) {
		OSDecrementAtomic(&(*sp)->displayUse);
		nami_surface_publish_use(*sp);
		(*sp)->release();
		*sp = NULL;
	}
}

static void
sweet_scan_aux_clear(sweet_scan_aux *aux)
{
	bzero(aux, sizeof(*aux));
	for (uint32_t i = 0; i < SWEET_SCAN_MAX_LAYERS; i++) {
		aux->ly[i].mmuSlot = -1;
	}
}

static void
sweet_scan_drop_frame(NamiSurface **sp, sweet_scan_aux *aux)
{
	sweet_scan_drop(sp);
	if (aux != NULL && aux->nl != 0) {
		for (uint32_t i = 0; i < SWEET_SCAN_MAX_LAYERS; i++) {
			if (aux->ly[i].s != NULL) {
				sweet_scan_drop(&aux->ly[i].s);
			}
			if (aux->ly[i].mmuSlot >= 0) {
				nami_iommu_release_slot(mdp_iommu_dom(), aux->ly[i].mmuSlot);
			}
		}
		sweet_scan_aux_clear(aux);
	}
}

/* With fLock: everything the display holds goes back. */
static void
sweet_scan_drop_all_locked(void)
{
	sweet_scan_drop_frame(&sweet_scan.next, &sweet_scan.nextAux);
	sweet_scan_drop_frame(&sweet_scan.flipping, &sweet_scan.flipAux);
	sweet_scan_drop_frame(&sweet_scan.shown, &sweet_scan.shownAux);
	while (sweet_scan.laterN > 0) {
		uint32_t i = --sweet_scan.laterN;
		sweet_scan_drop_frame(&sweet_scan.later[i].s, &sweet_scan.later[i].aux);
	}
}

/*
 * 0991: with gate 2 no frame may be dropped: the GPU work of frame K+1 sits in the ring behind a CP wait for frame K
 * on screen, so a K replaced by K+1 before its flip was never shown and K+1 never drew (r40a: 221 of 1302 CP waits
 * ran to the 50 ms release). Frames that come while one is waiting go into a queue of 3 and are flipped in order.
 */
static void
sweet_scan_pop_locked(void)
{
	if (sweet_scan.next != NULL || sweet_scan.laterN == 0) {
		return;
	}
	sweet_scan.next = sweet_scan.later[0].s;
	sweet_scan.nextAux = sweet_scan.later[0].aux;
	sweet_scan.nextFence = sweet_scan.later[0].fence;
	sweet_scan.nextSwap = sweet_scan.later[0].swap;
	sweet_scan.nextSeq = sweet_scan.later[0].seq;
	sweet_scan.nextAbs = sweet_scan.later[0].abs;
	sweet_scan.laterN--;
	for (uint32_t i = 0; i < sweet_scan.laterN; i++) {
		sweet_scan.later[i] = sweet_scan.later[i + 1];
	}
	sweet_scan.later[sweet_scan.laterN].s = NULL;
	sweet_scan_aux_clear(&sweet_scan.later[sweet_scan.laterN].aux);
}


#define SWEET_HW_CORNERS_CAP    (2u * 1024u * 1024u)    /* reusable 2 MB WC block below 4 GB for 2x(W x ext) strips */
static struct {
	IOMemoryMap *map;
	uint32_t     pa;
	uint32_t     w, h, ext, radius, stride, bot_off;
	bool         ready, failed;
} sweet_hw_corners;

/*
 * DSP-09 A: build premultiplied-alpha black corner matte strips (top + bottom, each fw x ext BGRA8888)
 * in a reusable GPU-pool WC buffer below 4 GB (identity-mapped in MDP SMMU CB2). Must be called without fLock.
 */
static bool
sweet_hw_corners_build(AppleCLCD *fb, uint32_t fw, uint32_t fh)
{
	if (fb == NULL || fb->fCornerRadius == 0 || fb->fWidth == 0 || fw < 64 || fh < 128) {
		sweet_hw_corners.ready = false;
		return false;
	}
	uint32_t r_mix = (uint32_t)(((uint64_t)fb->fCornerRadius * fw + fb->fWidth / 2u) / fb->fWidth);
	if (r_mix > SWEET_DISPLAY_CORNER_MAX) {
		r_mix = SWEET_DISPLAY_CORNER_MAX;
	}
	uint32_t ext = sweet_display_corner_extent(r_mix);
	uint32_t stride = (fw * 4u + 63u) & ~63u;
	uint64_t need = (uint64_t)stride * ext * 2u;
	if (ext == 0 || 2u * ext >= fw || 2u * ext + 32u >= fh || need > SWEET_HW_CORNERS_CAP) {
		sweet_hw_corners.ready = false;
		IOLog("SWEET SCANOUT: hw-corners geometry refused (%ux%u r=%u ext=%u need=%llu)\n", fw, fh, r_mix, ext, need);
		return false;
	}
	if (sweet_hw_corners.ready && sweet_hw_corners.w == fw && sweet_hw_corners.h == fh &&
	    sweet_hw_corners.radius == r_mix && sweet_hw_corners.ext == ext) {
		return true;
	}
	if (sweet_hw_corners.map == NULL) {
		if (sweet_hw_corners.failed) {
			return false;
		}
		uint64_t pa = 0;
		int rc = nami_gpu_pool_alloc(SWEET_HW_CORNERS_CAP, &pa);
		if (rc == ENODEV) {
			return false;           /* no GPU driver yet: not a failure */
		}
		if (rc != 0 || pa < 0x80000000ULL ||
		    pa + SWEET_HW_CORNERS_CAP > 0x100000000ULL) {
			sweet_hw_corners.failed = true;
			IOLog("SWEET SCANOUT: hw-corners pool alloc failed (pa %#llx)\n", pa);
			return false;
		}
		IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(pa, SWEET_HW_CORNERS_CAP, kIODirectionInOut);
		IOMemoryMap *map = md != NULL ? md->map(kIOMapWriteCombineCache) : NULL;
		OSSafeReleaseNULL(md);
		if (map == NULL) {
			sweet_hw_corners.failed = true;
			IOLog("SWEET SCANOUT: hw-corners map failed (pa %#llx)\n", pa);
			return false;
		}
		sweet_hw_corners.map = map;
		sweet_hw_corners.pa = (uint32_t)pa;
	}
	uint8_t *cov = (uint8_t *)IOMallocData((vm_size_t)ext);
	if (cov == NULL) {
		return false;
	}
	uint8_t *base = (uint8_t *)sweet_hw_corners.map->getVirtualAddress();
	uint32_t bot_off = stride * ext;
	sweet_hw_corners.ready = false;
	__asm__ volatile ("dsb sy" ::: "memory");
	bzero(base, (size_t)need);
	uint32_t seg = 0;
	for (uint32_t cy = 0; cy < ext; cy++) {
		sweet_display_corner_row(r_mix, ext, cy, &seg, cov);
		volatile uint32_t *trow = (volatile uint32_t *)(base + (size_t)cy * stride);
		volatile uint32_t *brow = (volatile uint32_t *)(base + bot_off + (size_t)(ext - 1u - cy) * stride);
		for (uint32_t cx = 0; cx < ext; cx++) {
			uint32_t c = cov[cx];
			if (c == 255u) {
				break;
			}
			uint32_t px = (255u - c) << 24; /* premultiplied black: R=G=B=0, A=1-cov */
			trow[cx] = px;
			trow[fw - 1u - cx] = px;
			brow[cx] = px;
			brow[fw - 1u - cx] = px;
		}
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	IOFreeData(cov, (vm_size_t)ext);
	sweet_hw_corners.w = fw;
	sweet_hw_corners.h = fh;
	sweet_hw_corners.ext = ext;
	sweet_hw_corners.radius = r_mix;
	sweet_hw_corners.stride = stride;
	sweet_hw_corners.bot_off = bot_off;
	nami_fb_hw_invalidate_corners_stage();
	__asm__ volatile ("dsb sy" ::: "memory");
	sweet_hw_corners.ready = true;
	IOLog("SWEET SCANOUT: hw-corners ready (%ux%u r=%u ext=%u stride=%u pa=%#x %llu KB)\n",
	    fw, fh, r_mix, ext, stride, sweet_hw_corners.pa, need >> 10);
	return true;
}

static inline bool
sweet_hw_corners_can_stage(AppleCLCD *fb, const sweet_scan_aux *aux)
{
	if (!sweet_scan.corners || aux == NULL || aux->nl < 1 || aux->nl > 2 || !sweet_hw_corners.ready) {
		return false;
	}
	bool ds_on = nami_fb_hw_ds_active();
	uint32_t fw = ds_on ? (fb->fLogicalW ? fb->fLogicalW : SWEET_FB_LOGICAL_W) : fb->fWidth;
	uint32_t fh = ds_on ? (fb->fLogicalH ? fb->fLogicalH : SWEET_FB_LOGICAL_H) : fb->fHeight;
	if (sweet_hw_corners.w != fw || sweet_hw_corners.h != fh) {
		return false;
	}
	for (uint32_t i = 0; i < aux->nl; i++) {
		if (aux->pipe[i] == NAMI_FB_PIPE_DMA2) {
			return false;
		}
	}
	return true;
}

static void
sweet_scan_build_hw_frame(AppleCLCD *fb, NamiSurface *s, const sweet_scan_aux *aux,
    bool cm_flush_pcc, struct nami_fb_hw_frame *frame)
{
	bzero(frame, sizeof(*frame));
	uint32_t nl = (aux != NULL && aux->nl >= 1 && aux->nl <= SWEET_SCAN_MAX_LAYERS) ? aux->nl : 0u;
	frame->nl = nl;
	frame->cm_flush_pcc = cm_flush_pcc ? 1u : 0u;
	if (nl >= 1u) {
		for (uint32_t i = 0; i < nl; i++) {
			const sweet_scan_ly *src = &aux->ly[i];
			NamiSurface *ls = (i + 1 == nl) ? s : src->s;
			struct nami_fb_hw_layer *dst = &frame->ly[i];
			dst->iova = src->iova;
			dst->sx = src->sx;
			dst->sy = src->sy;
			dst->sw = src->sw;
			dst->sh = src->sh;
			dst->dx = src->dx;
			dst->dy = src->dy;
			dst->dw = src->dw;
			dst->dh = src->dh;
			dst->y_off = src->yOff;
			dst->uv_off = src->uvOff;
			dst->y_stride = src->yStride;
			dst->uv_stride = src->uvStride;
			dst->yuv_std = src->yuvStd;
			dst->yuv_full = src->yuvFull ? 1u : 0u;
			dst->pipe = aux->pipe[i];
			dst->alpha = i > 0 ? 1u : 0u;
			if (src->isYuv) {
				dst->fmt_kind = src->isP010 ? NAMI_FB_LY_FMT_P010 : NAMI_FB_LY_FMT_NV12;
			} else if (src->isW30r) {
				dst->fmt_kind = NAMI_FB_LY_FMT_W30R;
			} else {
				dst->fmt_kind = NAMI_FB_LY_FMT_BGRA;
			}
			if (ls != NULL) {
				dst->surf_id = ls->id;
				dst->surf_w = ls->width;
				dst->surf_h = ls->height;
				dst->bytes_per_row = ls->bytesPerRow;
				dst->offset = ls->offset;
				dst->ubwc_live = ls->ubwcLive ? 1u : 0u;
				dst->ubwc_data_off = ls->ubwcData;
				dst->ubwc_meta_off = ls->ubwcMeta;
				dst->ubwc_data_pitch = ls->ubwcDataPitch;
				dst->ubwc_meta_pitch = ls->ubwcMetaPitch;
				dst->edr_gain_q9 = sweet_edr_layer_gain(ls);
				dst->edr_active = (__atomic_load_n(&ls->edrLayer, __ATOMIC_ACQUIRE) == 1) ? 1u : 0u;
			} else {
				dst->edr_gain_q9 = 512u;
			}
		}
		if (sweet_hw_corners_can_stage(fb, aux)) {
			frame->corners.enable = true;
			frame->corners.pa = sweet_hw_corners.pa;
			frame->corners.w = sweet_hw_corners.w;
			frame->corners.h = sweet_hw_corners.h;
			frame->corners.ext = sweet_hw_corners.ext;
			frame->corners.stride = sweet_hw_corners.stride;
			frame->corners.bot_off = sweet_hw_corners.bot_off;
		}
	} else if (s != NULL) {
		frame->legacy_pa = (uint32_t)s->scanPA;
		frame->legacy_surf_id = s->id;
		frame->legacy_w = s->width;
		frame->legacy_h = s->height;
		frame->legacy_stride = s->bytesPerRow;
		frame->legacy_ubwc_live = s->ubwcLive ? 1u : 0u;
		frame->legacy_ubwc_data = s->ubwcData;
		frame->legacy_ubwc_meta = s->ubwcMeta;
		frame->legacy_ubwc_data_pitch = s->ubwcDataPitch;
		frame->legacy_ubwc_meta_pitch = s->ubwcMetaPitch;
	}
}

static inline void
sweet_scan_count_ssplit_locked(uint32_t nl, uint32_t ndma, uint32_t nvig)
{
	if (nl == 3) {
		sweet_scan.stLayers3++;
		if (ndma == 3) {
			sweet_scan.stDma3++;
		} else if (ndma > 0 && nvig > 0) {
			sweet_scan.stDmaMix++;
		}
	} else if (nl == 2) {
		sweet_scan.stLayers2++;
		if (ndma == 2) {
			sweet_scan.stDma2++;
		} else if (ndma > 0 && nvig > 0) {
			sweet_scan.stDmaMix++;
		}
	} else if (nl == 1) {
		sweet_scan.stSsplit1++;
		if (ndma == 1) {
			sweet_scan.stDma1++;
		}
	}
}

static inline void
sweet_scan_note_hw_out_locked(uint32_t nl, const struct nami_fb_hw_flip_out *fout)
{
	if (fout == NULL) {
		return;
	}
	if (nl >= 1u) {
		sweet_scan_count_ssplit_locked(nl, fout->dma_cnt, fout->vig_cnt);
	}
	if (fout->hw_corners_used) {
		sweet_scan.stHwCorners++;
	}
	sweet_scan.stVigScale += fout->vig_scale_cnt;
	sweet_scan.stVigYuv += fout->vig_yuv_cnt;
	sweet_scan.stVigP010 += fout->vig_p010_cnt;
}

/* The pipes into the direct geometry, showing surface s (and aux if 1..3 layers; fence has landed). Without fLock. */
static bool
sweet_scan_enter(AppleCLCD *fb, NamiSurface *s, const sweet_scan_aux *aux)
{
	struct nami_fb_hw_frame frame;
	struct nami_fb_hw_flip_out fout;
	bzero(&fout, sizeof(fout));
	sweet_scan_build_hw_frame(fb, s, aux, false, &frame);
	bool ok = nami_fb_hw_scanout_enter(&frame, &fout);
	if (ok) {
		if (fout.edr_seen) {
			sweet_edr_seen(mach_absolute_time());
		}
		IOLockLock(fb->fLock);
		sweet_scan.geom = true;
		sweet_scan.stride = s->bytesPerRow;
		sweet_scan.stEnter++;
		sweet_scan_note_hw_out_locked(frame.nl, &fout);
		IOLockUnlock(fb->fLock);
	}
	return ok;
}

/* The pipes back to the panel buffer (presents resume). Without fLock. */
static void
sweet_scan_leave(AppleCLCD *fb, const char *why)
{
	IOLockLock(fb->fLock);
	bool was = sweet_scan.geom;
	sweet_scan.geom = false;
	sweet_scan_drop_all_locked();
	sweet_scan_release_locked();    /* 0989: no CP wait outlives the direct geometry */
	if (was) {
		sweet_scan.stLeave++;
	}
	IOLockWakeup(fb->fLock, &sweet_scan.shownSeq, false);
	IOLockUnlock(fb->fLock);
	nami_fb_hw_scanout_leave(why, was);
	if (nami_iommu_active(mdp_iommu_dom())) {
		nami_iommu_reap(mdp_iommu_dom(), true); /* DSP-01: unpin idle SMMU slots when leaving direct scanout */
	}
}

static bool
sweet_hw_corners_enable_boot(AppleCLCD *fb)
{
	bool ds_on = nami_fb_hw_ds_active();
	uint32_t fw = ds_on ? fb->fLogicalW : fb->fWidth;
	uint32_t fh = ds_on ? fb->fLogicalH : fb->fHeight;
	if (!sweet_hw_corners_build(fb, fw, fh)) {
		return false;
	}
	sweet_scan.corners = true;
	return true;
}

static void
sweet_hw_corners_pool_ready(void *fb)
{
	(void)sweet_hw_corners_enable_boot((AppleCLCD *)fb);
}

/*
 * DSP-09 C: dynamically change the logical canvas size (320pt 960x2080, 360pt 1080x2340 1:1 bypass,
 * 375pt 1125x2436 standard, 390pt 1170x2532 more-space, or custom WxH within DS0/DS1 QSEED3LITE limits).
 * Updates /arm-io/disp0 canvas-width/height, DS0/DS1 mode & symmetric lm_half, IOMFB properties, and
 * DMA2 hardware corners. Caller/userland restarts backboardd (as iOS Display Zoom does) to adopt new bounds.
 */
bool
AppleCLCD::applyCanvasSize(uint32_t w, uint32_t h, const char *who)
{
	if (fWidth == 0 || fHeight == 0 || w < 720u || w > 1440u || h < 1560u || h > 3120u) {
		IOLog("SWEET FB: canvas %ux%u refused via %s (bounds 720..1440 x 1560..3120)\n", w, h, who);
		return false;
	}
	if (w == fLogicalW && h == fLogicalH) {
		IOLog("SWEET FB: canvas already %ux%u (%u ppi, ds=%u lm_half=%u) via %s\n",
		    fLogicalW, fLogicalH, fDotPitch, nami_fb_hw_ds_active() ? 1u : 0u, nami_fb_hw_get_lm_half(), who);
		return true;
	}
	/* Exit direct scanout cleanly so backend scalers/mixers reset before changing geometry */
	if (sweet_scan_live()) {
		sweet_scan_leave(this, who);
	}
	IOLockLock(fLock);
	fLogicalW = w;
	fLogicalH = h;
	fDotPitch = (w == fWidth && h == fHeight) ? 476u :
	    (w == SWEET_FB_LOGICAL_W && h == SWEET_FB_LOGICAL_H) ? SWEET_FB_DOT_PITCH :
	    (uint32_t)((476ULL * fWidth + w / 2u) / w);
	fOffX = (int32_t)(fLogicalW - fWidth) / 2;
	fOffY = (int32_t)(fLogicalH - fHeight) / 2;
	nami_fb_hw_configure_canvas(fWidth, fHeight, w, h, true);
	fDirty = true;
	IOLockUnlock(fLock);
	if (fProvider != NULL) {
		OSData *cw = OSData::withBytes(&fLogicalW, sizeof(fLogicalW));
		OSData *ch = OSData::withBytes(&fLogicalH, sizeof(fLogicalH));
		if (cw != NULL) {
			fProvider->setProperty("canvas-width", cw);
			cw->release();
		}
		if (ch != NULL) {
			fProvider->setProperty("canvas-height", ch);
			ch->release();
		}
	}
	publishScalingLimits(true);
	if (sweet_fbx & SWEET_FBX_MODES) {
		publishModes();
	}
	if (sweet_scan.corners) {
		bool ds_on = nami_fb_hw_ds_active();
		uint32_t fw = ds_on ? fLogicalW : fWidth;
		uint32_t fh = ds_on ? fLogicalH : fHeight;
		(void)sweet_hw_corners_build(this, fw, fh);
	}
	IOLog("SWEET FB: canvas %ux%u (%u ppi, ds=%u lm_half=%u) via %s\n",
	    fLogicalW, fLogicalH, fDotPitch, nami_fb_hw_ds_active() ? 1u : 0u, nami_fb_hw_get_lm_half(), who);
	return true;
}

static uint32_t sweet_scan_surf_busy_locked(uint32_t id);      /* 1105 */

/* DSP-01: validate one SwapEnd layer and resolve its 32-bit MDP IOVA (scanSlot identity or sweet_mdpmmu). Without fLock. */
static bool
sweet_scan_prep_layer(AppleCLCD *fb, const uint8_t *rec, uint32_t l, NamiSurface *s, sweet_scan_ly *out, const char **why)
{
	bzero(out, sizeof(*out));
	out->mmuSlot = -1;
	if (s == NULL || s == fb->fSurface || s->memory == NULL) {
		*why = "no surface/memory";
		return false;
	}
	uint32_t layers_mask = nami_fb_hw_get_layers_mask();
	bool isYuv = false, isP010 = false, isW30r = false, yuvFull = false;
	uint8_t yuvStd = 1u;
	uint32_t yOff = 0, uvOff = 0, yStride = 0, uvStride = 0;
	if ((layers_mask & 32u) && sweet_is_yuv420_fmt(s->pixelFormat)) {
		if (s->planeCount < 2 || s->ubwcLive != 0 || s->width < 2 || s->height < 2) {
			*why = "yuv layout";
			return false;
		}
		isP010 = sweet_is_p010_fmt(s->pixelFormat);
		uint32_t minY = isP010 ? s->width * 2u : s->width;
		uint32_t minUv = isP010 ? ((s->width + 1u) & ~1u) * 2u : (s->width & ~1u);
		yOff = s->planes[0].offset;
		yStride = s->planes[0].bytesPerRow;
		uvOff = s->planes[1].offset;
		uvStride = s->planes[1].bytesPerRow;
		uint64_t memLen = s->memory->getLength();
		if (yStride < minY || yStride > 0xffffu || (yStride & 15) ||
		    uvStride < minUv || uvStride > 0xffffu || (uvStride & 15) ||
		    (uint64_t)yOff + (uint64_t)yStride * s->planes[0].height > memLen ||
		    (uint64_t)uvOff + (uint64_t)uvStride * s->planes[1].height > memLen) {
			*why = "yuv pitch/bounds";
			return false;
		}
		isYuv = true;
		sweet_yuv_pick_csc(s, &yuvFull, &yuvStd);
	} else if ((layers_mask & 32u) && sweet_is_w30r_fmt(s->pixelFormat)) {
		if (s->ubwcLive != 0 || s->elementWidth != 1 || s->elementHeight != 1 ||
		    (s->bytesPerRow & 15) || s->bytesPerRow < s->width * 4u || s->bytesPerRow > 0xffffu ||
		    s->width == 0 || s->height == 0 ||
		    (uint64_t)s->offset + (uint64_t)s->bytesPerRow * s->height > s->memory->getLength()) {
			*why = "w30r layout/pitch";
			return false;
		}
		isW30r = true;
	} else if (s->pixelFormat != SWEET_FB_FORMAT_BGRA || s->elementWidth != 1 || s->elementHeight != 1 ||
	    (s->bytesPerRow & 63) || s->bytesPerRow > 0xffffu || s->width == 0 || s->height == 0 ||
	    (uint64_t)s->offset + (uint64_t)s->bytesPerRow * s->height > s->memory->getLength()) {
		*why = "format/size/pitch";
		return false;
	}
	uint32_t lw = fb->fLogicalW ? fb->fLogicalW : SWEET_FB_LOGICAL_W;
	uint32_t lh = fb->fLogicalH ? fb->fLogicalH : SWEET_FB_LOGICAL_H;
	/* DSP-04: with dest scalers the mixers work in canvas pixels (lw x lh); else in panel pixels */
	bool ds_on = nami_fb_hw_ds_active();
	uint32_t fw = ds_on ? lw : (fb->fWidth ? fb->fWidth : 1080u);
	uint32_t fh = ds_on ? lh : (fb->fHeight ? fb->fHeight : 2340u);
	const uint8_t *a = rec + 0x64 + 16 * l, *b = rec + 0xc4 + 16 * l;
	uint32_t sx = get32(a, 0), sy = get32(a, 4), sw = get32(a, 8), sh = get32(a, 12);
	int32_t dx = (int32_t)get32(b, 0), dy = (int32_t)get32(b, 4);
	uint32_t dw = get32(b, 8), dh = get32(b, 12);
	if (sw == 0 || sh == 0) {
		sx = sy = 0;
		sw = s->width;
		sh = s->height;
	}
	if (dw == 0 || dh == 0) {
		dx = dy = 0;
		dw = lw;
		dh = lh;
	}
	if (isYuv) {
		sx &= ~1u;
		sy &= ~1u;
		sw &= ~1u;
		sh &= ~1u;
		if (sw < 2 || sh < 2) {
			*why = "yuv rect";
			return false;
		}
	}
	if ((uint64_t)sx + sw > s->width || (uint64_t)sy + sh > s->height || dx < 0 || dy < 0 ||
	    (uint64_t)dx + dw > lw || (uint64_t)dy + dh > lh) {
		*why = "rect bounds";
		return false;
	}
	uint32_t pdx = (uint32_t)((uint64_t)dx * fw / lw);
	uint32_t pdy = (uint32_t)((uint64_t)dy * fh / lh);
	uint32_t pdw = (uint32_t)(((uint64_t)dx + dw) * fw / lw) - pdx;
	uint32_t pdh = (uint32_t)(((uint64_t)dy + dh) * fh / lh) - pdy;
	if (fw != lw || fh != lh) {     /* DSP-07 B.5: only compensate VIG panel-scale rounding, not 1:1 DS canvas */
		if (pdx <= 3) {
			pdw += pdx;
			pdx = 0;
		}
		if (pdy <= 3) {
			pdh += pdy;
			pdy = 0;
		}
		if (pdx + pdw < fw && fw - (pdx + pdw) <= 3) {
			pdw = fw - pdx;
		}
		if (pdy + pdh < fh && fh - (pdy + pdh) <= 3) {
			pdh = fh - pdy;
		}
	}
	uint32_t max_lw = fb->fHwInfo.max_scaler_linewidth ? fb->fHwInfo.max_scaler_linewidth : 2560u;
	if (pdw == 0 || pdh == 0 || sw > max_lw || pdw > fw || pdh > fh ||
	    sw > pdw * 4u || sh > pdh * 4u || pdw > sw * 20u || pdh > sh * 20u) {
		*why = "scale/linewidth";
		return false;
	}
	if (s->ubwcLive) {
		if (sx != 0 || sy != 0 || s->ubwcDataPitch == 0 || (s->ubwcDataPitch & 63) || s->ubwcDataPitch > 0xffffu ||
		    s->ubwcMetaPitch == 0 || (s->ubwcMetaPitch & 63) || s->ubwcMetaPitch > 0xffffu ||
		    (uint64_t)s->ubwcData + (uint64_t)s->ubwcDataPitch * ((s->height + 15) & ~15u) > s->memory->getLength()) {
			*why = "ubwc geometry";
			return false;
		}
	}
	out->sx = sx;
	out->sy = sy;
	out->sw = sw;
	out->sh = sh;
	out->dx = pdx;
	out->dy = pdy;
	out->dw = pdw;
	out->dh = pdh;
	out->isYuv = isYuv;
	out->isP010 = isP010;
	out->isW30r = isW30r;
	out->yuvFull = yuvFull;
	out->yuvStd = yuvStd;
	out->yOff = yOff;
	out->uvOff = uvOff;
	out->yStride = yStride;
	out->uvStride = uvStride;
	if (s->scanSlot != 0 && s->scanPA != 0 && s->scanPA < 0x100000000ULL) {
		out->iova = (uint32_t)s->scanPA;
		out->mmuSlot = -1;
	} else {
		uint64_t iova64 = 0;
		int slot = -1;
		int err = nami_iommu_acquire_surface(mdp_iommu_dom(), s->id, (uint64_t)(uintptr_t)s->memory,
		    NAMI_IOMMU_PROT_READ, &iova64, &slot);
		if (err != 0 || iova64 > 0xffffffffULL) {
			if (err == 0 && slot >= 0) {
				nami_iommu_release_slot(mdp_iommu_dom(), slot);
			}
			*why = "mdpmmu_acquire";
			return false;
		}
		out->iova = (uint32_t)iova64;
		out->mmuSlot = slot;
	}
	return true;
}

/*
 * DSP-23: Apple IOMFB / DCP hardware layer Z-order (bottom to top).
 * Verified from 24C69 QuartzCore (AppleDisplay::detachable_layer_impl +
 * OGLDisplay::detached_layer_under_destination_p):
 *   layer 0 = detached RGB/BGRA/SDR-w30r underlay (e.g. Photos grid)
 *   layer 2 = detached YUV (NV12/P010) / EDR-w30r underlay (video / PiP)
 *   layer 1 = main composited UI framebuffer (premultiplied alpha over 0 & 2)
 *   layer 3 = post-blend overlay (above layer 1, if present)
 */
static const uint32_t sweet_layer_zorder[SWEET_FB_LAYERS] = { 0u, 2u, 1u, 3u };

/* SwapEnd (without fLock): true if the frame went direct, false for the normal path. */
static bool
sweet_scan_swap(AppleCLCD *fb, const uint8_t *rec, uint64_t now, uint32_t fence)
{
	uint32_t mask = sweet_swap_mask(rec);
	if (mask == 0) {
		return sweet_scan.geom;         /* changes no layer: the frame on screen stays */
	}
	NamiSurface *s = NULL;
	sweet_scan_aux aux;
	sweet_scan_aux_clear(&aux);
	uint32_t layers_mask = nami_fb_hw_get_layers_mask();
	uint32_t nbits = (uint32_t)__builtin_popcount(mask);
	bool ok = false;
	if (nbits == 1) {
		uint32_t l = (uint32_t)__builtin_ctz(mask);
		uint32_t id = l < SWEET_FB_LAYERS ? get32(rec, 0x54 + 4 * l) : 0;
		s = id != 0 ? (NamiSurface *)nami_surface_retain_by_id(id) : NULL;
		uint32_t lw = fb->fLogicalW ? fb->fLogicalW : SWEET_FB_LOGICAL_W;
		uint32_t lh = fb->fLogicalH ? fb->fLogicalH : SWEET_FB_LOGICAL_H;
		if (s != NULL && s->scanSlot != 0 && s->width == lw && s->height == lh &&
		    (!sweet_scan.geom || nami_fb_hw_scanout_is_ssplit() || s->bytesPerRow == sweet_scan.stride)) {
			ok = true;
			if (layers_mask & (2u | 8u)) {
				const char *why = NULL;
				if (sweet_scan_prep_layer(fb, rec, l, s, &aux.ly[0], &why)) {
					bool is1to1 = !aux.ly[0].isYuv && !aux.ly[0].isW30r && aux.ly[0].sw == aux.ly[0].dw && aux.ly[0].sh == aux.ly[0].dh;
					if ((layers_mask & 8u) && is1to1) {
						aux.nl = 1;
						aux.pipe[0] = NAMI_FB_PIPE_DMA0;
					} else if (layers_mask & (2u | 32u)) {
						aux.nl = 1;
						aux.pipe[0] = NAMI_FB_PIPE_SCALER0;
					}
				}
			}
		} else if (s != NULL && (layers_mask & 32u)) {
			const char *why = NULL;
			if (sweet_scan_prep_layer(fb, rec, l, s, &aux.ly[0], &why)) {
				bool is1to1 = !aux.ly[0].isYuv && !aux.ly[0].isW30r && aux.ly[0].sw == aux.ly[0].dw && aux.ly[0].sh == aux.ly[0].dh;
				aux.nl = 1;
				aux.pipe[0] = ((layers_mask & 8u) && is1to1) ? NAMI_FB_PIPE_DMA0 : NAMI_FB_PIPE_SCALER0;
				ok = true;
			}
		}
	} else if ((nbits == 2 && (layers_mask & 1u)) || (nbits == 3 && (layers_mask & 16u))) {
		uint32_t lid[SWEET_SCAN_MAX_LAYERS] = { 0, 0, 0 };
		uint32_t sid[SWEET_SCAN_MAX_LAYERS] = { 0, 0, 0 };
		NamiSurface *sv[SWEET_SCAN_MAX_LAYERS] = { NULL, NULL, NULL };
		uint32_t n = 0;
		for (uint32_t z = 0; z < SWEET_FB_LAYERS && n < nbits; z++) {
			uint32_t l = sweet_layer_zorder[z];
			if (!(mask & (1u << l))) {
				continue;
			}
			lid[n] = l;
			sid[n] = get32(rec, 0x54 + 4 * l);
			sv[n] = sid[n] != 0 ? (NamiSurface *)nami_surface_retain_by_id(sid[n]) : NULL;
			n++;
		}
		const char *why = NULL;
		bool all_ok = true;
		for (uint32_t i = 0; i < nbits; i++) {
			if (sv[i] == NULL || !sweet_scan_prep_layer(fb, rec, lid[i], sv[i], &aux.ly[i], &why)) {
				all_ok = false;
				break;
			}
		}
		if (all_ok) {
			if (layers_mask & 8u) {
				uint8_t nextDma = NAMI_FB_PIPE_DMA0, nextVig = NAMI_FB_PIPE_SCALER0;
				uint8_t maxVig = NAMI_FB_PIPE_SCALER0; /* keep scaler1 free for M2Scaler */
				for (uint32_t i = 0; i < nbits; i++) {
					bool is1to1 = !aux.ly[i].isYuv && !aux.ly[i].isW30r && aux.ly[i].sw == aux.ly[i].dw && aux.ly[i].sh == aux.ly[i].dh;
					if (is1to1 && nextDma <= NAMI_FB_PIPE_DMA2) {
						aux.pipe[i] = nextDma++;
					} else if (nextVig <= maxVig) {
						aux.pipe[i] = nextVig++;
					} else {
						why = "no pipe";
						all_ok = false;
						break;
					}
				}
			} else if (nbits == 2) {
				aux.pipe[0] = NAMI_FB_PIPE_SCALER0;
				aux.pipe[1] = NAMI_FB_PIPE_SCALER1;
			} else {
				why = "3-layer needs dma";
				all_ok = false;
			}
		}
		if (all_ok) {
			aux.nl = nbits;
			for (uint32_t i = 0; i + 1 < nbits; i++) {
				aux.ly[i].s = sv[i];
			}
			s = sv[nbits - 1];
			ok = true;
		} else {
			for (uint32_t i = 0; i < nbits; i++) {
				if (aux.ly[i].mmuSlot >= 0) {
					nami_iommu_release_slot(mdp_iommu_dom(), aux.ly[i].mmuSlot);
				}
				OSSafeReleaseNULL(sv[i]);
			}
			sweet_scan_aux_clear(&aux);
			IOLockLock(fb->fLock);
			sweet_scan.stLayersFail++;
			IOLockUnlock(fb->fLock);
			static uint32_t flogs;
			if ((layers_mask & 4u) && flogs < 16) {
				flogs++;
				IOLog("SWEET SCANOUT: %u-layer fallback (%s) mask %#x ids=%u,%u,%u\n",
				    nbits, why ? why : "null", mask, sid[0], sid[1], sid[2]);
			}
		}
	}
	if (!ok) {
		static uint32_t logs;
		if (logs < 8) {
			logs++;
			IOLog("SWEET SCANOUT: swap %u (layers %#x, surface %u, slot %u): not a scanout surface: the normal path\n",
			    get32(rec, 0x50), mask, s != NULL ? s->id : 0, s != NULL ? s->scanSlot : 0);
		}
		OSSafeReleaseNULL(s);
		SWEET_TRACE(SWT_SCAN_SWAP, get32(rec, 0x50), 0, 4, 0);  /* 0994 */
		IOLockLock(fb->fLock);
		sweet_scan.stNonslot++;
		sweet_scan.slotRun = 0;
		bool geom = sweet_scan.geom;
		IOLockUnlock(fb->fLock);
		if (geom) {
			sweet_scan_leave(fb, "non-slot frame");
		}
		return false;
	}
	IOLockLock(fb->fLock);
	if (!sweet_scan.on) {
		IOLockUnlock(fb->fLock);
		for (uint32_t i = 0; i < SWEET_SCAN_MAX_LAYERS; i++) {
			if (aux.ly[i].mmuSlot >= 0) {
				nami_iommu_release_slot(mdp_iommu_dom(), aux.ly[i].mmuSlot);
			}
			OSSafeReleaseNULL(aux.ly[i].s);
		}
		s->release();
		return false;
	}
	for (uint32_t i = 0; i < aux.nl; i++) {
		NamiSurface *ls = (i + 1 == aux.nl) ? s : aux.ly[i].s;
		if (aux.ly[i].mmuSlot >= 0 && ls != NULL && !ls->ubwcLive) {
			aux.ly[i].needClean = !((sweet_fbx & SWEET_FBX_NOCLEAN) && !fb->cpuWrote(ls));
		}
	}
	/*
	 * 0979: r36a's chain had one surface in a slot and one not: the pipes switched geometry on every frame (enter 70,
	 * leave 69 in 5 s). Direct only after 3 slot frames in a row; until then the normal path.
	 */
	sweet_scan.slotRun++;
	/*
	 * 0983: CA's chain depth = how many frames ago this frame's surface was last swapped (round robin). 0979 counted
	 * distinct surfaces in the last 8 frames, which after a backboardd restart (new ids next to old ones) overcounts.
	 * Unknown (first use of a surface): 2, the safe value.
	 */
	uint32_t d = 0;
	for (uint32_t i = 1; i <= 8 && d == 0; i++) {
		uint32_t k = (sweet_scan.chainNext + 8 - i) % 8;
		if (sweet_scan.chain[k] == s->id && sweet_scan.chainSeq[k] != 0) {
			d = (uint32_t)(sweet_scan.seq + 1 - sweet_scan.chainSeq[k]);
		}
	}
	sweet_scan.depth = d >= 2 ? d : 2;
	/*
	 * 1109: the surface of this swap still held by the display (on screen, flipping or queued) means CA drew into a held
	 * surface (a tear, unless the gate held its GPU work); the same surface as the last swap (a re-swap of an unchanged
	 * buffer) is counted apart. Line SCANOUT 5s tribuf: held / repeat.
	 */
	if (s->id == sweet_scan.lastSurf) {
		sweet_scan.stRepeatSwap++;
	} else if (sweet_scan_surf_busy_locked(s->id) != 0) {
		sweet_scan.stHeldSwap++;
	}
	sweet_scan.lastSurf = s->id;
	if (sweet_scan.tribuf && !sweet_scan.pollRel && sweet_scan.gateDepth > sweet_scan.depth) {
		/* 0996: drawn into a surface the relaxed gate did not wait for. 1110: not with tribuf 2, where CA reuses a
		 * surface only after its swap is off screen (a prediction miss, no hazard; "swapped held" counts real ones) */
		sweet_scan.stTbShort++;
	}
	sweet_scan.chain[sweet_scan.chainNext] = s->id;
	sweet_scan.chainSeq[sweet_scan.chainNext] = sweet_scan.seq + 1;
	sweet_scan.chainNext = (sweet_scan.chainNext + 1) % 8;
	if (sweet_scan.depth > sweet_scan.stDepthMax) {
		sweet_scan.stDepthMax = sweet_scan.depth;
	}
	if (sweet_scan.stDepthMin == 0 || sweet_scan.depth < sweet_scan.stDepthMin) {
		sweet_scan.stDepthMin = sweet_scan.depth;
	}
	if (!sweet_scan.geom && (sweet_scan.slotRun < 3 || sweet_scan.entering)) {
		sweet_scan.stHold++;
		SWEET_TRACE(SWT_SCAN_SWAP, get32(rec, 0x50), sweet_scan.seq, 3, sweet_scan.depth);       /* 0994 */
		IOLockUnlock(fb->fLock);
		for (uint32_t i = 0; i < SWEET_SCAN_MAX_LAYERS; i++) {
			if (aux.ly[i].mmuSlot >= 0) {
				nami_iommu_release_slot(mdp_iommu_dom(), aux.ly[i].mmuSlot);
			}
			OSSafeReleaseNULL(aux.ly[i].s);
		}
		s->release();
		return false;
	}
	sweet_scan_pop_locked();
	if (sweet_scan.next != NULL && (sweet_scan.gate == 2 || sweet_scan.queue) && sweet_scan.laterN < 3) {
		/* 0991: queued behind the waiting one, not dropped; 1110: also with kern.sweet_scangate_queue 1 (any gate) */
		sweet_scan_hold(s);
		s->release();
		for (uint32_t hi = 0; hi + 1 < aux.nl; hi++) {
			if (aux.ly[hi].s != NULL) {
				sweet_scan_hold(aux.ly[hi].s);
				aux.ly[hi].s->release();
			}
		}
		uint32_t i = sweet_scan.laterN++;
		sweet_scan.later[i].s = s;
		sweet_scan.later[i].aux = aux;
		sweet_scan.later[i].fence = fence;
		sweet_scan.later[i].swap = get32(rec, 0x50);
		sweet_scan.later[i].seq = ++sweet_scan.seq;
		sweet_scan.later[i].abs = now;
		sweet_scan.lastSwap = sweet_scan.later[i].swap;
		sweet_scan.gatePid = proc_selfpid();
		sweet_scan.gateSeq = sweet_scan.later[i].seq;
		sweet_scan.gateDepth = 2;
		if ((sweet_scan.tribuf || (sweet_scan_adapt && sweet_scan.adaptActive)) && sweet_scan.depth >= 3) {
			sweet_scan.gateSeq = sweet_scan.later[i].seq - 1;      /* 0996: as below */
			sweet_scan.gateDepth = 3;
			sweet_scan.stTbGate3++;
		}
		sweet_scan.stQueued++;
		sweet_scan.stFrames++;
		SWEET_TRACE(SWT_SCAN_SWAP, sweet_scan.later[i].swap, sweet_scan.later[i].seq, 1, sweet_scan.depth);    /* 0994 */
		sweet_tt_swap(sweet_scan.later[i].swap, now);   /* 1107 */
		if (__improbable(nami_rt_param_get(NAMI_RT_PACE_TRACE))) {
			sweet_pt_swap(sweet_scan.later[i].swap, now, fence, (sweet_scan.flipping != NULL) + 1 + i);   /* 1113 */
		}
		fb->fPendingValid = false;
		fb->fDirty = false;
		IOLockWakeup(fb->fLock, &sweet_scan, false);
		IOLockUnlock(fb->fLock);
		return true;
	}
	if (sweet_scan.next != NULL) {
		sweet_scan.stDropped++;         /* a newer frame before the last one was flipped */
		SWEET_TRACE(SWT_SCAN_SWAP, sweet_scan.nextSwap, sweet_scan.nextSeq, 2, 0);    /* 0994: this one is replaced */
		if (sweet_scan.gate == 2 || sweet_scan.queue) {
			sweet_scan.stOverflow++;        /* 0991: never shown: its CP waiters go on; 1110: queue full */
			sweet_scan_word_locked((uint32_t)sweet_scan.nextSeq);
		}
		sweet_scan_drop_frame(&sweet_scan.next, &sweet_scan.nextAux);
		sweet_scan_pop_locked();
		IOLockWakeup(fb->fLock, &sweet_scan.shownSeq, false);  /* 1105: a gate 3 wait on the dropped surface goes on */
		if (sweet_scan.next != NULL) {
			/* (the queue was full: the oldest went; this frame goes to the end) */
			sweet_scan_word_locked((uint32_t)sweet_scan.nextSeq);
			sweet_scan_drop_frame(&sweet_scan.next, &sweet_scan.nextAux);
			sweet_scan_pop_locked();
		}
	}
	sweet_scan_hold(s);
	s->release();
	for (uint32_t hi = 0; hi + 1 < aux.nl; hi++) {
		if (aux.ly[hi].s != NULL) {
			sweet_scan_hold(aux.ly[hi].s);
			aux.ly[hi].s->release();
		}
	}
	uint64_t seq = ++sweet_scan.seq;
	sweet_scan.next = s;
	sweet_scan.nextAux = aux;
	sweet_scan.nextFence = fence;
	sweet_scan.nextSwap = get32(rec, 0x50);
	sweet_scan.lastSwap = sweet_scan.nextSwap;
	sweet_scan.nextSeq = seq;
	sweet_scan.nextAbs = now;
	sweet_scan.stFrames++;
	SWEET_TRACE(SWT_SCAN_SWAP, sweet_scan.nextSwap, seq, 0, sweet_scan.depth);    /* 0994 */
	sweet_tt_swap(sweet_scan.nextSwap, now);        /* 1107 */
	if (__improbable(nami_rt_param_get(NAMI_RT_PACE_TRACE))) {
		sweet_pt_swap(sweet_scan.nextSwap, now, fence, sweet_scan.flipping != NULL);  /* 1113 */
	}
	fb->fPendingValid = false;
	fb->fDirty = false;
	IOLockWakeup(fb->fLock, &sweet_scan, false);
	/*
	 * Back pressure (0979: by CA's chain depth N, the different surfaces of the last 8 slot frames). CA draws frame
	 * seq + 1 into the surface of frame seq + 1 - N, which must be off screen: return once frame seq + 2 - N (or a
	 * later one) is on screen. N = 2 (r36a): this frame itself; N = 3: the one before.
	 */
	uint32_t depth = sweet_scan.depth;
	uint64_t need = seq + 2 > depth ? seq + 2 - depth : 0;
	if (!(sweet_scan.gate == 0)) {
		/*
		 * 0985: double buffering without holding CA. SwapEnd K always came before K was on screen (its fence lands
		 * ~5-12 ms later, the latch at the next frame start), so 0983's "SwapEnd K returns once K is on screen" waited
		 * on every frame (bp = frames) and CA could not even start building K+1 meanwhile. CA's frame K+1 can only
		 * write the other surface (K-1's) from the GPU, and its GPU work enters the ring through sweet_gpu_submit_v2:
		 * there the swapper's submits wait (sweet_scan_submit_gate) until frame K is on screen, i.e. until K-1's
		 * surface is no longer scanned. CA's CPU work for K+1 overlaps K's fence and latch.
		 */
		sweet_scan.gatePid = proc_selfpid();
		sweet_scan.gateSeq = seq;
		sweet_scan.gateDepth = 2;
		if ((sweet_scan.tribuf || (sweet_scan_adapt && sweet_scan.adaptActive)) && depth >= 3) {
			/*
			 * 0996: CA rotates 3 surfaces: K+1 writes the one of K-2 (if it keeps the rotation), which is free once
			 * K-1 is on screen. CA itself only reuses a surface after SwapWait said the swap after it is on screen
			 * (honest polls, sweet_scan_poll), so this gate is a second line; a frame that comes back with a shorter
			 * depth than this is counted (short).
			 */
			sweet_scan.gateSeq = seq - 1;
			sweet_scan.gateDepth = 3;
			sweet_scan.stTbGate3++;
		}
		IOLockUnlock(fb->fLock);
		return true;
	}
	if (sweet_scan.shownSeq < need && sweet_scan.geom) {
		uint64_t dl;
		clock_interval_to_deadline(50, kMillisecondScale, &dl);
		sweet_scan.stBp++;
		SWEET_TRACE_START(SWT_SCAN_BP, need, sweet_scan.shownSeq, 0, 0);       /* 0994 */
		while (sweet_scan.on && sweet_scan.geom && sweet_scan.shownSeq < need) {
			if (IOLockSleepDeadline(fb->fLock, &sweet_scan.shownSeq, dl, THREAD_UNINT) == THREAD_TIMED_OUT) {
				sweet_scan.stBpTimeout++;
				break;
			}
		}
		SWEET_TRACE_END(SWT_SCAN_BP, need, sweet_scan.shownSeq, 0, 0);
	}
	IOLockUnlock(fb->fLock);
	return true;
}

/*
 * 0985: from sweet_gpu_submit_v2, before the IBs go into the ring (without the GPU lock): the swapper's GPU work after
 * SwapEnd K waits until frame K is on screen (30 ms at most). K's own work is in the ring before its SwapEnd (0949),
 * so this cannot hold up K's fence.
 */
/*
 * 1105: with fLock. Is surface id held by the display: 1 on screen (shown), 2 flipping or queued for a latch (next,
 * later[]), 0 not held (CA may draw into it: the scanout reads it no more and will not before its next SwapEnd).
 */
static inline bool
sweet_scan_aux_has_id(const sweet_scan_aux *aux, uint32_t id)
{
	for (uint32_t i = 0; i + 1 < aux->nl; i++) {
		if (aux->ly[i].s != NULL && aux->ly[i].s->id == id) {
			return true;
		}
	}
	return false;
}

static uint32_t
sweet_scan_surf_busy_locked(uint32_t id)
{
	if ((sweet_scan.shown != NULL && sweet_scan.shown->id == id) ||
	    sweet_scan_aux_has_id(&sweet_scan.shownAux, id)) {
		return 1;
	}
	if ((sweet_scan.flipping != NULL && sweet_scan.flipping->id == id) ||
	    sweet_scan_aux_has_id(&sweet_scan.flipAux, id) ||
	    (sweet_scan.next != NULL && sweet_scan.next->id == id) ||
	    sweet_scan_aux_has_id(&sweet_scan.nextAux, id)) {
		return 2;
	}
	for (uint32_t i = 0; i < sweet_scan.laterN; i++) {
		if ((sweet_scan.later[i].s != NULL && sweet_scan.later[i].s->id == id) ||
		    sweet_scan_aux_has_id(&sweet_scan.later[i].aux, id)) {
			return 2;
		}
	}
	return 0;
}

/*
 * 1104: gf (sweet_gpu.c, kern.sweet_scangate_flag): bit 0 the submission writes the display surface, bit 1 its process
 * flags its display submissions. A bare submission (bit 1 without bit 0) of the swapper is not gated: offscreen passes,
 * compute, pre-buffers. Counted in the 5 s gate line (flag display / bare / unflagged).
 */
static bool
sweet_scan_geom_active(void)
{
	return sweet_scan.on && sweet_scan.geom;
}

/*
 * Gate non-backboardd GPU submits (e.g. MobileSlideShow Metal swapchain on DMA0) that write an
 * IOSurface currently held on-screen, flipping, or queued in multi-layer direct scanout.
 * Prevents GPU draws from overwriting a live detached scanout layer mid-frame (Photos flicker).
 */
static void
sweet_scan_wait_surfaces(const uint32_t *ids, const uint8_t *writes, uint32_t n)
{
	AppleCLCD *fb = sweet_fb_instance;
	if (n == 0 || !sweet_scan.on || !sweet_scan.geom || sweet_scan.gate == 0 || sweet_scan.gate == 4 ||
	    fb == NULL || proc_selfpid() == sweet_scan.gatePid) {
		return;
	}
	if (sweet_scan.shownAux.nl <= 1 && sweet_scan.flipAux.nl <= 1 && sweet_scan.nextAux.nl <= 1) {
		return;
	}
	IOLockLock(fb->fLock);
	uint32_t hit = 0;
	for (uint32_t i = 0; i < n; i++) {
		if (writes[i] && ids[i] != 0 && sweet_scan_surf_busy_locked(ids[i]) != 0) {
			hit = ids[i];
			break;
		}
	}
	if (hit != 0 && (sweet_scan.flipping != NULL || sweet_scan.next != NULL || sweet_scan.laterN != 0)) {
		uint64_t dl;
		clock_interval_to_deadline(50, kMillisecondScale, &dl);
		sweet_scan.stAuxGateWait++;
		while (sweet_scan.on && sweet_scan.geom && sweet_scan_surf_busy_locked(hit) != 0 &&
		    (sweet_scan.flipping != NULL || sweet_scan.next != NULL || sweet_scan.laterN != 0)) {
			if (IOLockSleepDeadline(fb->fLock, &sweet_scan.shownSeq, dl, THREAD_UNINT) == THREAD_TIMED_OUT) {
				sweet_scan.stAuxGateTimeout++;
				break;
			}
		}
	}
	IOLockUnlock(fb->fLock);
}

static uint32_t
sweet_scan_submit_gate(uint32_t gf)
{
	AppleCLCD *fb = sweet_fb_instance;
	if (!sweet_scan.on || !sweet_scan.geom || sweet_scan.gate == 0 || sweet_scan.gate == 4 || fb == NULL ||
	    proc_selfpid() != sweet_scan.gatePid) {        /* 1109: gate 4 = none (CA's own ring keeps it off held surfaces) */
		return 0;
	}
	if ((gf & 3u) == 2u) {
		OSIncrementAtomic((volatile SInt32 *)&sweet_scan.stFlagBare);     /* 1104: not the display: never gated */
		return 0;
	}
	OSIncrementAtomic((volatile SInt32 *)((gf & 1u) ? &sweet_scan.stFlagDisp : &sweet_scan.stUnflagged));
	IOLockLock(fb->fLock);
	sweet_scan.stGate++;
	SWEET_TRACE(SWT_GPU_GATE, sweet_scan.gate, sweet_scan.gateSeq, sweet_scan.shownSeq, sweet_scan.word);      /* 0994 */
	uint32_t sid = (gf & 1u) ? gf >> 8 : 0;
	if (sweet_scan.gate == 3 && sid != 0) {
		/*
		 * 1105: gate 3, a display submit that names its surface: held only while that surface is on screen or queued
		 * for a latch (50 ms at most), not until the last swap is on screen. With CA's 2-surface chain the surface of
		 * frame K+1 is K-1's, on screen until K latches: the same wait as gate 1. With 3 surfaces (tribuf 1) it is
		 * K-2's, free once K-1 latched: K+1 renders while K waits for its latch.
		 */
		sweet_scan.st3Id++;
		uint32_t b = sweet_scan_surf_busy_locked(sid);
		if (b == 1 && sweet_scan.flipping == NULL && sweet_scan.next == NULL && sweet_scan.laterN == 0) {
			/* DSP-02: sid is shown with no replacement queued; sleeping here self-deadlocks for 50 ms */
			b = 0;
		}
		if (b != 0) {
			uint64_t dl, t0 = mach_absolute_time();
			clock_interval_to_deadline(50, kMillisecondScale, &dl);
			if (b == 1) {
				sweet_scan.st3Shown++;
			} else {
				sweet_scan.st3Pending++;
			}
			SWEET_TRACE_START(SWT_GPU_GATE, proc_selfpid(), sid, sweet_scan.shownSeq, 3);
			while (sweet_scan.on && sweet_scan.geom && sweet_scan.gate == 3) {
				uint32_t cur = sweet_scan_surf_busy_locked(sid);
				if (cur == 0 || (cur == 1 && sweet_scan.flipping == NULL && sweet_scan.next == NULL && sweet_scan.laterN == 0)) {
					break;
				}
				if (IOLockSleepDeadline(fb->fLock, &sweet_scan.shownSeq, dl, THREAD_UNINT) == THREAD_TIMED_OUT) {
					sweet_scan.st3Timeout++;
					break;
				}
			}
			sweet_scan.st3Abs += mach_absolute_time() - t0;
			SWEET_TRACE_END(SWT_GPU_GATE, proc_selfpid(), sid, sweet_scan.shownSeq, 3);
		} else {
			sweet_scan.st3Free++;
		}
		if ((sweet_scan.next != NULL || sweet_scan.flipping != NULL) && sweet_scan.seq != sweet_scan.st3OvSeq) {
			sweet_scan.st3OvSeq = sweet_scan.seq;   /* the newest swap is not latched yet and its successor draws */
			sweet_scan.st3Overlap++;
		}
		IOLockUnlock(fb->fLock);
		return 0;
	}
	if (sweet_scan.gate == 3) {
		sweet_scan.st3NoId++;   /* 1105: no surface id: gated as 1 below */
	}
	if (sweet_scan.gate == 2 && sweet_scan.geom) {
		/* 0989: the CP waits instead of this thread: until the word reaches gateSeq (released after 50 ms) */
		uint32_t ref = (uint32_t)sweet_scan.gateSeq;
		if ((int32_t)(ref - sweet_scan.word) > 0) {
			if ((int32_t)(ref - sweet_scan.armedRef) > 0 || sweet_scan.armedAbs == 0) {
				sweet_scan.armedAbs = mach_absolute_time();
			}
			if ((int32_t)(ref - sweet_scan.armedRef) > 0) {
				sweet_scan.armedRef = ref;
			}
			sweet_scan.stGpuWait++;
			IOLockWakeup(fb->fLock, &sweet_scan, false);    /* the scanout thread watches the armed wait */
			IOLockUnlock(fb->fLock);
			return ref != 0 ? ref : 1;
		}
		IOLockUnlock(fb->fLock);
		return 0;
	}
	if (sweet_scan.shownSeq < sweet_scan.gateSeq && sweet_scan.geom) {
		uint64_t dl, t0 = mach_absolute_time();
		clock_interval_to_deadline(50, kMillisecondScale, &dl);    /* 0989: 30 -> 50 ms */
		sweet_scan.stGateWait++;
		SWEET_TRACE_START(SWT_GPU_GATE, proc_selfpid(), sweet_scan.gateSeq, sweet_scan.shownSeq, 0);   /* 0994 */
		while (sweet_scan.on && sweet_scan.geom && (sweet_scan.gate == 1 || sweet_scan.gate == 3) &&
		    sweet_scan.shownSeq < sweet_scan.gateSeq) {     /* 1105: 3 without a surface id waits as 1 */
			if (IOLockSleepDeadline(fb->fLock, &sweet_scan.shownSeq, dl, THREAD_UNINT) == THREAD_TIMED_OUT) {
				sweet_scan.stGateTimeout++;
				break;
			}
		}
		sweet_scan.stGateAbs += mach_absolute_time() - t0;
		SWEET_TRACE_END(SWT_GPU_GATE, proc_selfpid(), sweet_scan.gateSeq, sweet_scan.shownSeq, 0);
	}
	IOLockUnlock(fb->fLock);
	return 0;
}

/* SwapWait(id): until swap id (or a later one) is on screen, 50 ms at most. */
static void
sweet_scan_wait(AppleCLCD *fb, uint32_t id)
{
	if (!sweet_scan.on) {
		return;
	}
	/*
	 * 0983: r37a: CA calls SwapWait twice per frame, for the previous swap and for the one it just ended (scalars
	 * id, 0x80000000, ...). 0979 waited until a swap was *retired* (a later one on screen): for the newest swap that
	 * needs the next frame, which CA only makes after this returns: 50 ms timeout on every frame (10 fps). Now:
	 * until the swap is on screen (latched), and the newest one never waits (as upstream HakiOS: "a swap is on the
	 * screen as soon as it is made"). Reuse of a surface on screen is kept away by SwapEnd's back pressure and the
	 * use counts, not here.
	 */
	uint64_t dl;
	clock_interval_to_deadline(20, kMillisecondScale, &dl);
	IOLockLock(fb->fLock);
	sweet_scan.stWait++;
	if (id == sweet_scan.nextSwap || id == sweet_scan.flipSwap || (int32_t)(id - sweet_scan.lastSwap) >= 0) {
		sweet_scan.stWaitNewest++;
		IOLockUnlock(fb->fLock);
		return;
	}
	while (sweet_scan.on && sweet_scan.geom && (int32_t)(sweet_scan.shownSwap - id) < 0) {
		if (IOLockSleepDeadline(fb->fLock, &sweet_scan.shownSeq, dl, THREAD_UNINT) == THREAD_TIMED_OUT) {
			sweet_scan.stWaitTimeout++;
			break;
		}
	}
	IOLockUnlock(fb->fLock);
}

/*
 * 0996: SwapWait as a poll (p scanout tribuf 1). QuartzCore's IOMFBDisplay::can_update_ (iOS 18.2 decompile, the same
 * call r37a logged on 16.7: scalars id, 0x80000000 | (a later swap exists)) frees a swap ring entry, and the
 * framebuffer surface it holds, only when SwapWait answers 0 for the swap after it; kIOReturnBusy (0xe00002d5) means
 * "still pending" and it tries again on its next update. 0983 answered 0 for the newest swap at once, so the entry of
 * K-1 and its surface were free as soon as K was ended: CA drew K+1 into K-1's surface (a 2-surface chain) and the
 * GPU had to wait for K on screen (the 0985/0989 gate). Here a poll answers 0 only once that swap (or a later one) is
 * latched, or it is no longer pending (dropped, late, a normal-path frame); pending past 100 ms: 0 (never stuck).
 * With CA's ring of 3 that keeps K-1's surface in use until K is on screen and CA takes a third one for K+1.
 */
static IOReturn
sweet_scan_poll(AppleCLCD *fb, uint32_t id)
{
	if (!sweet_scan.on) {
		return kIOReturnSuccess;
	}
	IOLockLock(fb->fLock);
	sweet_scan.stWait++;
	uint64_t since = 0;
	bool pending = false;
	if (sweet_scan.pollRel && sweet_scan.geom && sweet_scan.shown != NULL && sweet_scan.shownSwap == id) {
		/*
		 * 1109 (tribuf 2): swap id is the one on screen: its surface is still scanned, so it is not complete. CA's
		 * can_update_ frees the ring page (and its buffer) of a swap only when this answers 0, and allocate_buffer takes a
		 * new buffer when every buffer belongs to an unfreed page: with K on its way and K-1 on screen CA draws K+1 into
		 * a third surface. Answered 0 once a later swap has latched (no time cap: the next latch or a leave ends it).
		 */
		sweet_scan.stRelShown++;
		sweet_scan.stTbBusy++;
		IOLockUnlock(fb->fLock);
		return kIOReturnBusy;
	}
	if (sweet_scan.geom && (int32_t)(sweet_scan.shownSwap - id) < 0) {
		if (sweet_scan.flipping != NULL && sweet_scan.flipSwap == id) {
			pending = true;
			since = sweet_scan.flipSwapAbs;
		} else if (sweet_scan.next != NULL && sweet_scan.nextSwap == id) {
			pending = true;
			since = sweet_scan.nextAbs;
		} else {
			for (uint32_t i = 0; i < sweet_scan.laterN; i++) {
				if (sweet_scan.later[i].s != NULL && sweet_scan.later[i].swap == id) {
					pending = true;
					since = sweet_scan.later[i].abs;
				}
			}
		}
	}
	if (pending) {
		uint64_t ns;
		absolutetime_to_nanoseconds(mach_absolute_time() - since, &ns);
		if (ns > 100 * NSEC_PER_MSEC) {
			sweet_scan.stTbStale++;
			pending = false;
		}
	}
	if (pending) {
		sweet_scan.stTbBusy++;
	} else {
		sweet_scan.stTbDone++;
	}
	IOLockUnlock(fb->fLock);
	return pending ? kIOReturnBusy : kIOReturnSuccess;
}

/*
 * 0986: corner mattes in direct mode (p scanout corners 1). The CPU present darkens the panel's rounded corners with
 * fCornerCov (copyRow); the display engine has no matte, so the drawn frame gets one itself: after its fence (the GPU
 * is done with it) and before the flip, in the surface's own corners (fCornerExt rows and columns, coverage in panel
 * pixels: the radius shows 4 % smaller after the 1125 -> 1080 scale). Pixels with no coverage are written black
 * without a read (the surface is write-combined), partly covered ones are read and dimmed, the rest is not touched:
 * about 4 x 0.21 x ext^2 writes and 4 x 2 x ext reads. CA does not draw into a frame it has swapped.
 */
static void
sweet_scan_corners(AppleCLCD *fb, NamiSurface *s)
{
	uint32_t e = fb->fCornerExt, W = s->width, H = s->height, bpr = s->bytesPerRow;
	uintptr_t va = nami_surface_kernel_address(s);
	if (e == 0 || fb->fCornerCov == NULL || va == 0 || 2 * e >= W || 2 * e >= H) {
		return;
	}
	uint64_t t0 = mach_absolute_time();
	for (uint32_t i = 0; i < 2 * e; i++) {
		uint32_t y = i < e ? i : H - 1 - (i - e);
		const uint8_t *cov = fb->fCornerCov + (size_t)(i < e ? i : i - e) * e;
		volatile uint32_t *row = (volatile uint32_t *)(va + (uint64_t)y * bpr);
		for (uint32_t x = 0; x < e; x++) {
			uint32_t c = cov[x];
			if (c == 255) {
				break;  /* the rest of this corner row is inside */
			}
			row[x] = c == 0 ? 0xff000000u : sweet_display_dim(row[x], c);
			row[W - 1 - x] = c == 0 ? 0xff000000u : sweet_display_dim(row[W - 1 - x], c);
		}
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	sweet_scan.stCornerAbs += mach_absolute_time() - t0;
	sweet_scan.stCorners++;
}

/*
 * 1044: direct-scanout smoothness (always on, a few counters per latch; fLock): latch-to-latch intervals in panel
 * periods (1/2/3/4+), p50/p95/max ms, jitter = mean |interval - previous interval|, repeats = intervals of >= 3
 * periods (one frame held >= 3 vsyncs); gaps over 100 ms are pauses (counted, not in the statistics). Touch -> latch:
 * the newest touch HID event (SweetHID, IRQ time) before the swap's SwapEnd -> that swap's latch, when < 200 ms.
 * Second line of the 5 s report: SWEET SCANOUT: 5s frames: ...
 */
/* touch state via nami_runtime.h */

/*
 * 1107 / GPU-24: kern.sweet_touch_trace (default 1; bsd/dev/sweet_gpu.c): touch -> latch in stages.
 * Up to SWEET_TT_SLOTS (16) concurrent in-flight touch events are followed (avoiding single-slot decimation
 * during 180 Hz drags; any slot older than 200 ms is expired as abandoned): IRQ time (SweetHID) -> HID event
 * dispatched (queued for backboardd) -> swapper's next GPU submit (sweet_gpu_submit_v2 entry) -> first direct
 * SwapEnd after that submit -> that swap's (or a later one's) latch. Also per vsync notification: -> submit/SwapEnd.
 * 0.2 ms bins to 200 ms (50 ms for the vsync pair); p50/p95 in the 5 s line SWEET TOUCH.
 * No locks taken: a try-lock word; a busy one drops the sample.
 */
extern "C" uint32_t sweet_touch_trace;
uint32_t sweet_touch_trace = 1;
#define SWEET_TT_BINS   1000            /* 0.2 ms */
#define SWEET_TT_SLOTS  16
struct sweet_tt_slot {
	uint32_t state;                 /* 0 free, 1 dispatched, 2 submitted, 3 swapped */
	uint32_t swapId;
	uint64_t irq, hid, sub, swap;
};
static struct {
	volatile SInt32 busy;
	volatile uint32_t nDispatched, nSubmitted, nSwapped;
	struct sweet_tt_slot sl[SWEET_TT_SLOTS];
	uint32_t n, abandoned;
	uint16_t h[5][SWEET_TT_BINS];   /* irq->hid, hid->submit, submit->swapend, swapend->latch, total */
	volatile uint64_t tick;
	volatile bool tickSub, tickSwap;
	uint16_t tv[2][250];            /* vsync -> submit, vsync -> SwapEnd */
	uint32_t tvn[2];
} sweet_tt;

static bool
sweet_tt_take(void)
{
	return sweet_touch_trace != 0 && OSCompareAndSwap(0, 1, (volatile UInt32 *)&sweet_tt.busy);
}

static void
sweet_tt_give(void)
{
	OSCompareAndSwap(1, 0, (volatile UInt32 *)&sweet_tt.busy);
}

static void
sweet_tt_bin(uint16_t *h, uint32_t bins, uint64_t abs)
{
	uint64_t ns;
	absolutetime_to_nanoseconds(abs, &ns);
	uint64_t b = ns / 200000;
	if (b < bins && h[b] != 0xffff) {
		h[b]++;
	}
}

static void
sweet_tt_tick(uint64_t now)
{
	sweet_tt.tick = now;
	sweet_tt.tickSub = false;
	sweet_tt.tickSwap = false;
}

extern "C" void sweet_touch_trace_event(uint64_t irq, uint64_t hid);
void
sweet_touch_trace_event(uint64_t irq, uint64_t hid)
{
	if (!sweet_tt_take()) {
		return;
	}
	uint64_t lim;
	nanoseconds_to_absolutetime(200 * NSEC_PER_MSEC, &lim);
	int freeIdx = -1;
	for (int i = 0; i < SWEET_TT_SLOTS; i++) {
		struct sweet_tt_slot *s = &sweet_tt.sl[i];
		if (s->state != 0 && hid > s->hid && hid - s->hid > lim) {
			if (s->state == 1 && sweet_tt.nDispatched) {
				sweet_tt.nDispatched--;
			} else if (s->state == 2 && sweet_tt.nSubmitted) {
				sweet_tt.nSubmitted--;
			} else if (s->state == 3 && sweet_tt.nSwapped) {
				sweet_tt.nSwapped--;
			}
			sweet_tt.abandoned++;
			s->state = 0;
		}
		if (s->state == 0 && freeIdx < 0) {
			freeIdx = i;
		}
	}
	if (freeIdx >= 0 && irq != 0 && hid >= irq) {
		struct sweet_tt_slot *s = &sweet_tt.sl[freeIdx];
		s->irq = irq;
		s->hid = hid;
		s->state = 1;
		sweet_tt.nDispatched++;
	}
	sweet_tt_give();
}

static void
sweet_touch_trace_submit(int pid, uint64_t now)
{
	if (pid != sweet_scan.gatePid || pid == 0 || sweet_touch_trace == 0) {
		return;
	}
	if (!sweet_tt.tickSub && sweet_tt.tick != 0 && now > sweet_tt.tick) {
		sweet_tt.tickSub = true;
		if (sweet_tt_take()) {
			sweet_tt_bin(sweet_tt.tv[0], 250, now - sweet_tt.tick);
			sweet_tt.tvn[0]++;
			sweet_tt_give();
		}
	}
	if (sweet_tt.nDispatched != 0 && sweet_tt_take()) {
		for (int i = 0; i < SWEET_TT_SLOTS; i++) {
			struct sweet_tt_slot *s = &sweet_tt.sl[i];
			if (s->state == 1 && now >= s->hid) {
				s->sub = now;
				s->state = 2;
				if (sweet_tt.nDispatched) {
					sweet_tt.nDispatched--;
				}
				sweet_tt.nSubmitted++;
			}
		}
		sweet_tt_give();
	}
}

static void
sweet_tt_swap(uint32_t id, uint64_t now)
{
	if (sweet_touch_trace == 0) {
		return;
	}
	if (!sweet_tt.tickSwap && sweet_tt.tick != 0 && now > sweet_tt.tick) {
		sweet_tt.tickSwap = true;
		if (sweet_tt_take()) {
			sweet_tt_bin(sweet_tt.tv[1], 250, now - sweet_tt.tick);
			sweet_tt.tvn[1]++;
			sweet_tt_give();
		}
	}
	if (sweet_tt.nSubmitted != 0 && sweet_tt_take()) {
		for (int i = 0; i < SWEET_TT_SLOTS; i++) {
			struct sweet_tt_slot *s = &sweet_tt.sl[i];
			if (s->state == 2 && now >= s->sub) {
				s->swap = now;
				s->swapId = id;
				s->state = 3;
				if (sweet_tt.nSubmitted) {
					sweet_tt.nSubmitted--;
				}
				sweet_tt.nSwapped++;
			}
		}
		sweet_tt_give();
	}
}

static void
sweet_tt_latch(uint32_t swapId, uint64_t now)
{
	if (sweet_tt.nSwapped == 0 || !sweet_tt_take()) {
		return;
	}
	for (int i = 0; i < SWEET_TT_SLOTS; i++) {
		struct sweet_tt_slot *s = &sweet_tt.sl[i];
		if (s->state == 3 && (int32_t)(swapId - s->swapId) >= 0 && now >= s->swap) {
			sweet_tt_bin(sweet_tt.h[0], SWEET_TT_BINS, s->hid - s->irq);
			sweet_tt_bin(sweet_tt.h[1], SWEET_TT_BINS, s->sub - s->hid);
			sweet_tt_bin(sweet_tt.h[2], SWEET_TT_BINS, s->swap - s->sub);
			sweet_tt_bin(sweet_tt.h[3], SWEET_TT_BINS, now - s->swap);
			sweet_tt_bin(sweet_tt.h[4], SWEET_TT_BINS, now - s->irq);
			sweet_tt.n++;
			s->state = 0;
			if (sweet_tt.nSwapped) {
				sweet_tt.nSwapped--;
			}
		}
	}
	sweet_tt_give();
}

static uint32_t
sweet_tt_pct(const uint16_t *h, uint32_t bins, uint32_t pct)
{
	uint32_t n = 0, acc = 0;
	for (uint32_t i = 0; i < bins; i++) {
		n += h[i];
	}
	uint32_t want = (n * pct + 99) / 100;
	for (uint32_t i = 0; n != 0 && i < bins; i++) {
		acc += h[i];
		if (acc >= want) {
			return 2 * i;   /* in 0.1 ms */
		}
	}
	return 0;
}

static void
sweet_tt_line(void)
{
	if (sweet_touch_trace == 0 || !sweet_tt_take()) {
		return;
	}
	uint32_t p[5][2], v[2][2];
	for (int k = 0; k < 5; k++) {
		p[k][0] = sweet_tt_pct(sweet_tt.h[k], SWEET_TT_BINS, 50);
		p[k][1] = sweet_tt_pct(sweet_tt.h[k], SWEET_TT_BINS, 95);
	}
	for (int k = 0; k < 2; k++) {
		v[k][0] = sweet_tt_pct(sweet_tt.tv[k], 250, 50);
		v[k][1] = sweet_tt_pct(sweet_tt.tv[k], 250, 95);
	}
	uint32_t n = sweet_tt.n, ab = sweet_tt.abandoned, tn0 = sweet_tt.tvn[0], tn1 = sweet_tt.tvn[1];
	bzero(sweet_tt.h, sizeof(sweet_tt.h));
	bzero(sweet_tt.tv, sizeof(sweet_tt.tv));
	sweet_tt.n = sweet_tt.abandoned = sweet_tt.tvn[0] = sweet_tt.tvn[1] = 0;
	sweet_tt_give();
	if (n == 0 && ab == 0 && tn0 == 0) {
		return;
	}
#define TT2(a) (a)[0] / 10, (a)[0] % 10, (a)[1] / 10, (a)[1] % 10
	IOLog("SWEET TOUCH: 5s stages n %u abandoned %u | p50/p95 ms: irq->hid %u.%u/%u.%u | hid->submit %u.%u/%u.%u | "
	    "submit->swapend %u.%u/%u.%u | swapend->latch %u.%u/%u.%u | total %u.%u/%u.%u | vsync->submit n %u %u.%u/%u.%u | "
	    "vsync->swapend n %u %u.%u/%u.%u\n", n, ab, TT2(p[0]), TT2(p[1]), TT2(p[2]), TT2(p[3]), TT2(p[4]), tn0, TT2(v[0]),
	    tn1, TT2(v[1]));
#undef TT2
}
/*
 * 1113: kern.sweet_pace_trace (default 0; bsd/dev/sweet_gpu.c): where a presented frame loses its time. Per CA swap id
 * (ring of 8): SwapBegin (IOMFB user client entry), the vsync tick before it, the swapper's first GPU submit and its last
 * display submit since the previous SwapEnd (entry, and return from the scanout gate = release), SwapEnd (+ its fence and
 * the frames still ahead of it: flipping / next / queued), GPU done (first time the kernel saw the fence landed: the
 * scanout thread's 1 ms looks / GPU interrupt, or SwapEnd if it had landed by then), flip (programmed into the pipes:
 * after the queue/previous latch released it), latch. Vsyncs per frame from latch to latch (as SCANOUT 5s frames).
 * Line every 5 s: SWEET PACE: 5s ... with mean/p95 of each stage for 3+ vsync frames and the mean for all frames, plus
 * counts of what the slow frames coincide with. 2 = also one SWEET PACE: slow line per 3+ vsync frame (16 per 5 s,
 * kept in a buffer and printed with the 5 s line, never from the latch path). No locks: a try-lock word as 1107; the
 * vsync tick is 1107's sweet_tt.tick (stored on every tick already). 0 = one load per hook.
 */
/* sweet_pace_trace is defined in bsd/dev/nami/core/nami_display.c */
#define SWEET_PT_BINS   256             /* 0.5 ms bins to 128 ms */
#define SWEET_PT_ST     8               /* idle, swap->sub, gate, sub->gpudone, gpudone->latch, wait (done->flip), flip->latch, swap->swapend */
#define SWEET_PT_SLOW   16
/*
 * 1114: kern.sweet_pace_trace & 4 (with 1 or 2; default 0): k4-1115 found a third to a half of the "slow" (3+ vsync)
 * frames of the home-screen phases to be single frames of ~40 ms CA bursts every ~89 ms outside any touch (GPU < 1 ms,
 * 8 vsyncs: the idle cadence, all of the idle phase), and the in-motion slow frames to start 1-3 ticks after the
 * previous latch with nothing ahead. Per frame, kept in a ring (SWEET_PT_RING, 3+ vsync frames; & 8 every frame) and
 * printed only on demand (kern.sweet_pace_dump=1, from the sysctl's thread, never from the latch or tick path), each
 * line with its latch time:
 *   ticks between this frame's SwapBegin and the previous one, each classed at the next tick: swap (a SwapBegin came),
 *   busy (CA polled SwapWait / can_update_ and every answer was Busy), none (no poll, no swap: nothing to draw or the
 *   thread did not run), ok (polled, got done, no swap); pend: ticks that found the newest ended swap not latched yet
 *   (its completion could not have reached CA); off: ticks while CA had the notifications off
 *   tick -> SwapBegin; tick -> the swapping thread's run start (on-core; "pre" = running since before the tick), that
 *   run's runnable wait, its CPU and class (1 CA display thread, 2 CA render-server thread)
 *   cumulative per class (CA display, CA render-server, SpringBoard's main thread) since the previous SwapBegin: on-CPU
 *   and runnable-waiting ms on big (CPU6/7) / little cores (osfmk/kern/sched_prim.c, counted when a run ends)
 *   touch: down at SwapBegin, ms since the last lift and the last event, events since the previous SwapBegin
 * 5 s line "SWEET PACE: 5s ticks ...": the tick classes, display-thread wake (tick -> on core) p50/p95, touch events
 * and the move interval p5/p50/p95/max (synthetic finger 9 and real), ring fill / lost.
 * No new locks: the 1113 try-lock word; a hook that finds it taken drops its update (counted: "missed").
 */
#define SWEET_PT_RING   2048
#define SWEET_PT_MIN(a, b)      ((a) < (b) ? (a) : (b))
struct sweet_pt_x {
	uint32_t tickBegin, onCore, curWait;            /* us; onCore 0xffffffff = running since before the tick */
	uint32_t gap[3][4];                             /* us: [display, rs, sb][run big, run little, wait big, wait little] */
	uint16_t ticks, tBusy, tNone, tOk, tPend, tOff, polls, pollsBusy, events, upAgo, evAgo;
	uint8_t cpu, cls, down, pendAtTick;
};
struct sweet_pt_rec {
	uint64_t latch;
	uint32_t id, st[SWEET_PT_ST];
	uint8_t k, ahead, nsub, pad;
	struct sweet_pt_x x;
};
extern "C" {
/* pace_tick_abs & pace helpers via nami_runtime.h */
}
static struct {
	volatile SInt32 busy;
	/* 1114: the tick being classed, gap counters since the last SwapBegin, 5 s counters, touch state, ring */
	uint64_t tAbs;
	uint32_t tPolls, tDone;
	bool tBegan, tPend, tOn;
	uint32_t gTicks, gBusy, gNone, gOk, gPend, gOff, gPolls, gPollsBusy, gEvents;
	uint64_t accPrev[15];
	bool accInit;
	uint32_t xTicks, xSwap, xBusy, xNone, xOk, xPend, xOff, xWakeN, xWakeLittle, xMissed;
	uint16_t xWake[250];                            /* 0.1 ms bins */
	uint32_t tDownMask, tEvents, tSynth, tMoves, tGaps;
	uint64_t tUpAbs, tEvAbs, tPrevAbs;
	uint16_t tDt[256];                              /* 0.25 ms bins */
	uint64_t ringW, ringR, ringLost;
	struct sweet_pt_rec ring[SWEET_PT_RING];
	struct {
		uint32_t id, fence, ahead;
		uint64_t begin, tick, sub0, subD, rel, end, done, flip;
		struct sweet_pt_x x;    /* 1114 (kern.sweet_pace_trace & 4) */
	} f[8];
	uint64_t pSub0, pSubD, pRel;    /* the swapper's submits since its last SwapEnd */
	uint32_t pSubN;
	uint64_t lastLatch, lastLatchTick, prevGpu;
	/* window */
	uint32_t n, per[4], pauses, unmatched, doneAtEnd, subBeforeBegin, noBegin;
	uint64_t sumAll[SWEET_PT_ST], sumSlow[SWEET_PT_ST];
	uint32_t nAll, nSlow;
	uint16_t h[SWEET_PT_ST][SWEET_PT_BINS];
	uint32_t cIdle, cGpu, cPrevGpu, cAhead, cWait, cGate;   /* slow frames: idle > 1 vsync, GPU > 1 vsync, ... */
	uint32_t subsAll;
	struct { uint32_t id, k, ahead, phase, prevGpu, nsub; uint32_t st[SWEET_PT_ST]; } slow[SWEET_PT_SLOW];
	uint32_t slowN, slowLost;
} sweet_pt;

static bool
sweet_pt_take(void)
{
	return OSCompareAndSwap(0, 1, (volatile UInt32 *)&sweet_pt.busy);
}

static void
sweet_pt_give(void)
{
	OSCompareAndSwap(1, 0, (volatile UInt32 *)&sweet_pt.busy);
}

static uint32_t
sweet_pt_us(uint64_t a, uint64_t b)    /* b - a in us, 0 if either is unset or b < a */
{
	if (a == 0 || b == 0 || b <= a) {
		return 0;
	}
	uint64_t ns;
	absolutetime_to_nanoseconds(b - a, &ns);
	return ns / 1000 > 0xffffffffULL ? 0xffffffffu : (uint32_t)(ns / 1000);
}

/* SwapBegin (any process: only the swapper swaps) */
static void
sweet_pt_begin(uint32_t id, uint64_t now)
{
	if (!sweet_pt_take()) {
		return;
	}
	bzero(&sweet_pt.f[id & 7], sizeof(sweet_pt.f[0]));
	sweet_pt.f[id & 7].id = id;
	sweet_pt.f[id & 7].begin = now;
	sweet_pt.f[id & 7].tick = sweet_tt.tick;
	if (nami_rt_param_get(NAMI_RT_PACE_TRACE) & 4) {
		/* 1114 */
		auto *x = &sweet_pt.f[id & 7].x;
		uint64_t t = sweet_pt.tAbs, a[15];
		struct nami_pace_thread_info ti = {};
		(void)nami_pace_ctl(NAMI_PACE_OP_CUR_THREAD, &ti);
		uint64_t ep = ti.epoch, mr = ti.made;
		uint32_t cpu = ti.cpu, cls = ti.cls;
		x->tickBegin = sweet_pt_us(t, now);
		x->onCore = t != 0 && ep >= t ? sweet_pt_us(t, ep) : 0xffffffffu;
		x->curWait = mr != ~0ULL ? sweet_pt_us(mr, ep) : 0;
		x->cpu = (uint8_t)cpu;
		x->cls = (uint8_t)cls;
		x->pendAtTick = sweet_pt.tPend;
		x->ticks = (uint16_t)SWEET_PT_MIN(sweet_pt.gTicks, 0xffff);
		x->tBusy = (uint16_t)SWEET_PT_MIN(sweet_pt.gBusy, 0xffff);
		x->tNone = (uint16_t)SWEET_PT_MIN(sweet_pt.gNone, 0xffff);
		x->tOk = (uint16_t)SWEET_PT_MIN(sweet_pt.gOk, 0xffff);
		x->tPend = (uint16_t)SWEET_PT_MIN(sweet_pt.gPend, 0xffff);
		x->tOff = (uint16_t)SWEET_PT_MIN(sweet_pt.gOff, 0xffff);
		x->polls = (uint16_t)SWEET_PT_MIN(sweet_pt.gPolls, 0xffff);
		x->pollsBusy = (uint16_t)SWEET_PT_MIN(sweet_pt.gPollsBusy, 0xffff);
		x->events = (uint16_t)SWEET_PT_MIN(sweet_pt.gEvents, 0xffff);
		sweet_pt.gTicks = sweet_pt.gBusy = sweet_pt.gNone = sweet_pt.gOk = sweet_pt.gPend = sweet_pt.gOff = 0;
		sweet_pt.gPolls = sweet_pt.gPollsBusy = sweet_pt.gEvents = 0;
		sweet_pt.tBegan = true;
		(void)nami_pace_ctl(NAMI_PACE_OP_ACC_READ, a);
		if (sweet_pt.accInit) {
			for (int c = 0; c < 3; c++) {
				for (int j = 0; j < 4; j++) {
					uint64_t d = a[c * 5 + j] - sweet_pt.accPrev[c * 5 + j];
					x->gap[c][j] = sweet_pt_us(1, 1 + d);
				}
			}
		}
		memcpy(sweet_pt.accPrev, a, sizeof(a));
		sweet_pt.accInit = true;
		uint32_t ms;
		x->down = sweet_pt.tDownMask != 0;
		ms = sweet_pt_us(sweet_pt.tUpAbs, now) / 1000;
		x->upAgo = sweet_pt.tUpAbs == 0 ? 0xffff : (uint16_t)SWEET_PT_MIN(ms, 0xfffe);
		ms = sweet_pt_us(sweet_pt.tEvAbs, now) / 1000;
		x->evAgo = sweet_pt.tEvAbs == 0 ? 0xffff : (uint16_t)SWEET_PT_MIN(ms, 0xfffe);
	}
	sweet_pt_give();
}

/*
 * 1114: a vsync notification round (sendVsync, fLock held; on = CA has them on): class the previous tick by what CA did
 * after it, and note whether the newest ended swap is still pending (not latched: a SwapWait poll on its predecessor
 * would answer Busy with tribuf 2, i.e. its completion cannot reach CA at this tick).
 */
static void
sweet_pt_tick(uint64_t now, bool on)
{
	(void)nami_rt_param64_set(NAMI_RT64_PACE_TICK_ABS, now);      /* osfmk: the first CA display-thread run after it */
	if (!sweet_pt_take()) {
		OSIncrementAtomic((volatile SInt32 *)&sweet_pt.xMissed);
		return;
	}
	if (sweet_pt.tAbs != 0) {
		if (!sweet_pt.tOn) {
			sweet_pt.xOff++;
		} else if (sweet_pt.tBegan) {
			sweet_pt.xSwap++;
		} else if (sweet_pt.tPolls == 0) {
			sweet_pt.gNone++;
			sweet_pt.xNone++;
		} else if (sweet_pt.tDone == 0) {
			sweet_pt.gBusy++;
			sweet_pt.xBusy++;
		} else {
			sweet_pt.gOk++;
			sweet_pt.xOk++;
		}
		struct nami_pace_wake_info wi = {};
		(void)nami_pace_ctl(NAMI_PACE_OP_WAKE_READ, &wi);
		uint64_t wt = wi.tick, won = wi.on;
		uint32_t wc = wi.cpu;
		if (sweet_pt.tOn && wt == sweet_pt.tAbs && won >= wt) {
			uint32_t b = sweet_pt_us(wt, won + 1) / 100;
			b = b < 250 ? b : 249;
			if (sweet_pt.xWake[b] != 0xffff) {
				sweet_pt.xWake[b]++;
			}
			sweet_pt.xWakeN++;
			sweet_pt.xWakeLittle += wc < 6;
		}
	}
	sweet_pt.tAbs = now;
	sweet_pt.tPolls = sweet_pt.tDone = 0;
	sweet_pt.tBegan = false;
	sweet_pt.tOn = on;
	sweet_pt.tPend = sweet_scan.on && sweet_scan.lastSwap != 0 && sweet_scan.shownSwap != sweet_scan.lastSwap;
	if (on) {
		sweet_pt.gTicks++;
		sweet_pt.gPend += sweet_pt.tPend;
		sweet_pt.xTicks++;
		sweet_pt.xPend += sweet_pt.tPend;
	} else {
		sweet_pt.gOff++;
	}
	sweet_pt_give();
}

/* 1114: SwapWait (CA's can_update_ poll, or a wait): its answer */
static void
sweet_pt_wait(IOReturn ret)
{
	if (!sweet_pt_take()) {
		OSIncrementAtomic((volatile SInt32 *)&sweet_pt.xMissed);
		return;
	}
	sweet_pt.tPolls++;
	sweet_pt.gPolls++;
	if (ret == kIOReturnSuccess) {
		sweet_pt.tDone++;
	} else {
		sweet_pt.gPollsBusy++;
	}
	sweet_pt_give();
}

/* 1114: iokit/Kernel/arm/hid/SweetHID.cpp, every touch event that goes out (finger 9 = the command server's swipes) */
extern "C" void sweet_pace_trace_touch(int finger, bool down, bool was, uint64_t now);
void
sweet_pace_trace_touch(int finger, bool down, bool was, uint64_t now)
{
	if (!(nami_rt_param_get(NAMI_RT_PACE_TRACE) & 4) || !sweet_pt_take()) {
		return;
	}
	uint32_t bit = 1u << (finger & 31);
	sweet_pt.tEvents++;
	sweet_pt.gEvents++;
	sweet_pt.tSynth += finger == 9;
	sweet_pt.tEvAbs = now;
	if (down && was && sweet_pt.tPrevAbs != 0 && now > sweet_pt.tPrevAbs) {
		uint32_t us = sweet_pt_us(sweet_pt.tPrevAbs, now), b = us / 250;
		b = b < 256 ? b : 255;
		if (sweet_pt.tDt[b] != 0xffff) {
			sweet_pt.tDt[b]++;
		}
		sweet_pt.tMoves++;
		sweet_pt.tGaps += us > 20000;
	}
	if (down) {
		sweet_pt.tDownMask |= bit;
		sweet_pt.tPrevAbs = now;
	} else {
		sweet_pt.tDownMask &= ~bit;
		sweet_pt.tUpAbs = now;
		sweet_pt.tPrevAbs = 0;
	}
	sweet_pt_give();
}

/* sweet_gpu_submit_v2: entry t0, after the scanout gate t1 */
static void
sweet_pace_trace_submit(int pid, uint32_t gf, uint64_t t0, uint64_t t1)
{
	if (pid != sweet_scan.gatePid || pid == 0 || !sweet_pt_take()) {
		return;
	}
	if (sweet_pt.pSub0 == 0) {
		sweet_pt.pSub0 = t0;
	}
	sweet_pt.pSubN++;
	if ((gf & 3u) != 2u) {          /* a display submit (or unflagged): the frame's own, its fence is the SwapEnd's */
		sweet_pt.pSubD = t0;
		sweet_pt.pRel = t1;
	}
	sweet_pt_give();
}

/* SwapEnd taken by the direct scanout (with fLock): ahead = frames not latched yet in front of it */
static void
sweet_pt_swap(uint32_t id, uint64_t now, uint32_t fence, uint32_t ahead)
{
	if (nami_rt_param_get(NAMI_RT_PACE_TRACE) == 0 || !sweet_pt_take()) {
		return;
	}
	auto *f = &sweet_pt.f[id & 7];
	if (f->id != id || f->end != 0) {
		bzero(f, sizeof(*f));   /* no SwapBegin seen for it (trace just turned on) */
		f->id = id;
	}
	f->sub0 = sweet_pt.pSub0;
	f->subD = sweet_pt.pSubD;
	f->rel = sweet_pt.pRel;
	f->end = now;
	f->fence = fence;
	f->ahead = ahead | (sweet_pt.pSubN << 8);
	if (fence == 0 || nami_gpu_fence_done(fence)) {
		f->done = now;
		sweet_pt.doneAtEnd++;
	}
	sweet_pt.pSub0 = sweet_pt.pSubD = sweet_pt.pRel = 0;
	sweet_pt.pSubN = 0;
	sweet_pt_give();
}

/* scanout thread, with fLock: fences of frames swapped and not yet seen done */
static void
sweet_pt_poll(uint64_t now)
{
	if (!sweet_pt_take()) {
		return;
	}
	for (int i = 0; i < 8; i++) {
		auto *f = &sweet_pt.f[i];
		if (f->end != 0 && f->done == 0 && nami_gpu_fence_done(f->fence)) {
			f->done = now;
		}
	}
	sweet_pt_give();
}

static void
sweet_pt_flip(uint32_t id, uint64_t now)
{
	if (nami_rt_param_get(NAMI_RT_PACE_TRACE) == 0 || !sweet_pt_take()) {
		return;
	}
	auto *f = &sweet_pt.f[id & 7];
	if (f->id == id && f->end != 0) {
		if (f->done == 0) {
			f->done = now;  /* the flip saw it landed this same look */
		}
		f->flip = now;
	}
	sweet_pt_give();
}

static void
sweet_pt_latch(uint32_t id, uint64_t now, uint64_t per)
{
	if (nami_rt_param_get(NAMI_RT_PACE_TRACE) == 0 || !sweet_pt_take()) {
		return;
	}
	auto *f = &sweet_pt.f[id & 7];
	uint64_t prev = sweet_pt.lastLatch;
	sweet_pt.lastLatch = now;
	uint32_t k = 0;
	if (prev != 0 && now > prev) {
		uint32_t us = sweet_pt_us(prev, now);
		if (us >= 100000) {
			sweet_pt.pauses++;
		} else {
			k = (uint32_t)((now - prev + per / 2) / per);
			k = k < 1 ? 1 : k;
			sweet_pt.per[k >= 4 ? 3 : k - 1]++;
			sweet_pt.n++;
		}
	}
	if (k == 0) {
		bzero(f, sizeof(*f));
		sweet_pt_give();
		return;
	}
	if (f->id != id || f->end == 0 || f->flip == 0) {
		sweet_pt.unmatched++;
		bzero(f, sizeof(*f));
		sweet_pt_give();
		return;
	}
	uint64_t start = f->begin != 0 ? f->begin : f->sub0;
	if (f->begin == 0) {
		sweet_pt.noBegin++;
	}
	if (f->begin != 0 && f->subD != 0 && f->subD < f->begin) {
		sweet_pt.subBeforeBegin++;
	}
	uint64_t done = f->done != 0 ? f->done : f->flip;
	uint32_t st[SWEET_PT_ST];
	st[0] = sweet_pt_us(prev, start);                       /* idle: previous latch -> this frame's SwapBegin */
	st[1] = sweet_pt_us(f->begin, f->subD);                 /* SwapBegin -> display submit (CA's CPU work) */
	st[2] = sweet_pt_us(f->subD, f->rel);                   /* scanout gate */
	st[3] = sweet_pt_us(f->rel != 0 ? f->rel : f->subD, done);     /* submit (released) -> GPU done seen */
	st[4] = sweet_pt_us(done, now);                         /* GPU done -> latch */
	st[5] = sweet_pt_us(done > f->end ? done : f->end, f->flip);  /* done and swapped -> flipped (queue / prev latch) */
	st[6] = sweet_pt_us(f->flip, now);                      /* flip -> latch (the panel edge) */
	st[7] = sweet_pt_us(f->begin, f->end);                  /* SwapBegin -> SwapEnd */
	sweet_pt.nAll++;
	for (int i = 0; i < SWEET_PT_ST; i++) {
		sweet_pt.sumAll[i] += st[i];
	}
	uint32_t perUs = sweet_pt_us(1, 1 + per);
	if (k >= 3) {
		sweet_pt.nSlow++;
		for (int i = 0; i < SWEET_PT_ST; i++) {
			sweet_pt.sumSlow[i] += st[i];
			uint32_t b = st[i] / 500;
			b = b < SWEET_PT_BINS ? b : SWEET_PT_BINS - 1;
			if (sweet_pt.h[i][b] != 0xffff) {
				sweet_pt.h[i][b]++;
			}
		}
		sweet_pt.cIdle += st[0] > perUs;
		sweet_pt.cGpu += st[3] > perUs;
		sweet_pt.cPrevGpu += sweet_pt.prevGpu > perUs;
		sweet_pt.cAhead += (f->ahead & 0xff) >= 2;
		sweet_pt.cWait += st[5] > perUs;
		sweet_pt.cGate += st[2] > 1000;
		if ((nami_rt_param_get(NAMI_RT_PACE_TRACE) & 2) && !(nami_rt_param_get(NAMI_RT_PACE_TRACE) & 4)) {       /* 1114: with 4 the ring has them, uncapped */
			if (sweet_pt.slowN < SWEET_PT_SLOW) {
				auto *r = &sweet_pt.slow[sweet_pt.slowN++];
				r->id = id;
				r->k = k;
				r->ahead = f->ahead & 0xff;
				r->nsub = f->ahead >> 8;
				r->phase = f->begin != 0 && f->tick != 0 ? sweet_pt_us(f->tick, f->begin) : 0;
				r->prevGpu = (uint32_t)sweet_pt.prevGpu;
				memcpy(r->st, st, sizeof(st));
			} else {
				sweet_pt.slowLost++;
			}
		}
	}
	if ((nami_rt_param_get(NAMI_RT_PACE_TRACE) & 4) && (k >= 3 || (nami_rt_param_get(NAMI_RT_PACE_TRACE) & 8))) {
		/* 1114: into the ring (overwrites the oldest; the dump counts what it never printed) */
		auto *r = &sweet_pt.ring[sweet_pt.ringW % SWEET_PT_RING];
		r->latch = now;
		r->id = id;
		memcpy(r->st, st, sizeof(st));
		r->k = (uint8_t)SWEET_PT_MIN(k, 255u);
		r->ahead = (uint8_t)(f->ahead & 0xff);
		r->nsub = (uint8_t)SWEET_PT_MIN(f->ahead >> 8, 255u);
		r->x = f->x;
		sweet_pt.ringW++;
	}
	sweet_pt.prevGpu = st[3];
	bzero(f, sizeof(*f));
	sweet_pt_give();
}

/* 1114: p-th percentile of a histogram (bin index; n = total) */
static uint32_t
sweet_pt_pct(const uint16_t *h, uint32_t bins, uint32_t n, uint32_t pct)
{
	uint32_t want = (n * pct + 99) / 100, acc = 0;
	for (uint32_t i = 0; n != 0 && i < bins; i++) {
		acc += h[i];
		if (acc >= want) {
			return i;
		}
	}
	return 0;
}

/*
 * 1114: kern.sweet_pace_dump=1 (bsd/dev/sweet_gpu.c, the sysctl caller's thread): print the ring since the last dump,
 * one "SWEET PACE: f" line per frame with its latch time. The records are copied out under the try-lock (hooks that
 * find it taken meanwhile drop their update), printed after. Returns the number printed.
 * 1118: the kernel log cuts a message at 255 bytes (the 1114 line lost everything after "| disp ru" and its
 * newline), so each record is printed as four lines f1..f4, each starting "SWEET PACE: fN <latch s.ms> id <id>",
 * in that order (realistic lengths 100-170 bytes; even with every field at its type's maximum each stays under
 * 255): f1 v + stages, f2 tick classes + swapper, f3 disp/rs/sb run/wait, f4 touch + ahead/subs.
 * tools-claude/pace-k5.py joins them by (latch, id). The header line is split the same way (dump / dump-key).
 */
extern "C" uint32_t sweet_pace_dump(void);
uint32_t
sweet_pace_dump(void)
{
	struct sweet_pt_rec *b = (struct sweet_pt_rec *)IOMallocData(sizeof(struct sweet_pt_rec) * SWEET_PT_RING);
	if (b == NULL) {
		return 0;
	}
	int tries = 0;
	while (!sweet_pt_take()) {
		if (++tries > 200) {
			IOFreeData(b, sizeof(struct sweet_pt_rec) * SWEET_PT_RING);
			IOLog("SWEET PACE: dump: trace word busy\n");
			return 0;
		}
		IOSleep(1);
	}
	uint64_t w = sweet_pt.ringW, r = sweet_pt.ringR, lost = 0;
	if (w - r > SWEET_PT_RING) {
		lost = w - r - SWEET_PT_RING;
		r = w - SWEET_PT_RING;
	}
	uint32_t n = (uint32_t)(w - r);
	for (uint32_t i = 0; i < n; i++) {
		b[i] = sweet_pt.ring[(r + i) % SWEET_PT_RING];
	}
	sweet_pt.ringR = w;
	sweet_pt.ringLost += lost;
	uint32_t missed = sweet_pt.xMissed;
	sweet_pt_give();
	IOLog("SWEET PACE: dump n %u lost %llu (trace %#x; ms; 1118: 4 lines f1..f4 per frame; missed updates %u)\n", n,
	    lost, nami_rt_param_get(NAMI_RT_PACE_TRACE), missed);
	IOLog("SWEET PACE: dump-key tick classes: swap/busy = CA polled SwapWait, all Busy/none = no poll, no swap/ok = "
	    "polled done, no swap; pend = newest swap not latched at the tick; run/wait = big/little ms\n");
#define PX(a) (a) / 1000, (a) % 1000 / 100
	for (uint32_t i = 0; i < n; i++) {
		auto *e = &b[i];
		auto *x = &e->x;
		uint64_t ns;
		absolutetime_to_nanoseconds(e->latch, &ns);
		char oc[16];
		if (x->onCore == 0xffffffffu) {
			strlcpy(oc, "pre", sizeof(oc));
		} else {
			snprintf(oc, sizeof(oc), "%u.%u", PX(x->onCore));
		}
		/* 1118: four messages (each under the kernel log's 255-byte cut), same latch + id, in this order */
		unsigned long long sec = ns / 1000000000ULL, msec = ns / 1000000ULL % 1000;
		IOLog("SWEET PACE: f1 %llu.%03llu id %u v %u | idle %u.%u sub %u.%u gate %u.%u gpu %u.%u done->latch %u.%u "
		    "(wait %u.%u flip->latch %u.%u)\n",
		    sec, msec, e->id, e->k, PX(e->st[0]), PX(e->st[1]), PX(e->st[2]),
		    PX(e->st[3]), PX(e->st[4]), PX(e->st[5]), PX(e->st[6]));
		IOLog("SWEET PACE: f2 %llu.%03llu id %u | ticks %u swap-gap busy %u none %u ok %u pend %u off %u polls %u/%u "
		    "busy | tick->begin %u.%u on-core %s wait %u.%u cpu %u cls %u pend-at-tick %u\n",
		    sec, msec, e->id, x->ticks, x->tBusy, x->tNone, x->tOk, x->tPend,
		    x->tOff, x->polls, x->pollsBusy, PX(x->tickBegin), oc, PX(x->curWait), x->cpu, x->cls, x->pendAtTick);
		IOLog("SWEET PACE: f3 %llu.%03llu id %u | disp run %u.%u/%u.%u wait %u.%u/%u.%u | rs run %u.%u/%u.%u wait "
		    "%u.%u/%u.%u | sb run %u.%u/%u.%u wait %u.%u/%u.%u\n",
		    sec, msec, e->id,
		    PX(x->gap[0][0]), PX(x->gap[0][1]), PX(x->gap[0][2]), PX(x->gap[0][3]),
		    PX(x->gap[1][0]), PX(x->gap[1][1]), PX(x->gap[1][2]), PX(x->gap[1][3]),
		    PX(x->gap[2][0]), PX(x->gap[2][1]), PX(x->gap[2][2]), PX(x->gap[2][3]));
		IOLog("SWEET PACE: f4 %llu.%03llu id %u | touch down %u up %u ev %u n %u | ahead %u subs %u\n",
		    sec, msec, e->id, x->down, x->upAgo, x->evAgo, x->events, e->ahead, e->nsub);
		if ((i & 7) == 7) {
			IOSleep(2);     /* (1118: every 8 records = 32 lines, as 1114's every 32 lines) */
		}
	}
#undef PX
	IOFreeData(b, sizeof(struct sweet_pt_rec) * SWEET_PT_RING);
	return n;
}

static uint32_t
sweet_pt_p95(const uint16_t *h, uint32_t n)
{
	uint32_t want = (n * 95 + 99) / 100, acc = 0;
	for (uint32_t i = 0; n != 0 && i < SWEET_PT_BINS; i++) {
		acc += h[i];
		if (acc >= want) {
			return i * 5 + 5;       /* upper edge, 0.1 ms */
		}
	}
	return 0;
}

/* with fLock, from the 5 s stats */
static void
sweet_pt_line(void)
{
	if (nami_rt_param_get(NAMI_RT_PACE_TRACE) == 0 || !sweet_pt_take()) {
		return;
	}
	if (sweet_pt.n == 0 && sweet_pt.unmatched == 0 && (!(nami_rt_param_get(NAMI_RT_PACE_TRACE) & 4) || sweet_pt.xTicks == 0)) {
		sweet_pt_give();
		return;
	}
	uint32_t ma[SWEET_PT_ST], ms[SWEET_PT_ST], p[SWEET_PT_ST];
	for (int i = 0; i < SWEET_PT_ST; i++) {
		ma[i] = sweet_pt.nAll ? (uint32_t)(sweet_pt.sumAll[i] / sweet_pt.nAll / 100) : 0;     /* 0.1 ms */
		ms[i] = sweet_pt.nSlow ? (uint32_t)(sweet_pt.sumSlow[i] / sweet_pt.nSlow / 100) : 0;
		p[i] = sweet_pt_p95(sweet_pt.h[i], sweet_pt.nSlow);
	}
#define PT1(a) (a) / 10, (a) % 10
#define PT2(i) PT1(ms[i]), PT1(p[i])
	IOLog("SWEET PACE: 5s frames %u | vsyncs 1:%u 2:%u 3:%u 4+:%u | pauses %u unmatched %u | slow(3+) n %u mean/p95 ms: "
	    "idle %u.%u/%u.%u | swap->sub %u.%u/%u.%u | gate %u.%u/%u.%u | sub->gpudone %u.%u/%u.%u | gpudone->latch %u.%u/%u.%u "
	    "(wait %u.%u/%u.%u flip->latch %u.%u/%u.%u) | swap->swapend %u.%u/%u.%u | slow with: idle>1v %u gpu>1v %u "
	    "prevgpu>1v %u ahead>=2 %u wait>1v %u gate>1ms %u\n",
	    sweet_pt.n, sweet_pt.per[0], sweet_pt.per[1], sweet_pt.per[2], sweet_pt.per[3], sweet_pt.pauses, sweet_pt.unmatched,
	    sweet_pt.nSlow, PT2(0), PT2(1), PT2(2), PT2(3), PT2(4), PT2(5), PT2(6), PT2(7), sweet_pt.cIdle, sweet_pt.cGpu,
	    sweet_pt.cPrevGpu, sweet_pt.cAhead, sweet_pt.cWait, sweet_pt.cGate);
	IOLog("SWEET PACE: 5s all n %u mean ms: idle %u.%u | swap->sub %u.%u | gate %u.%u | sub->gpudone %u.%u | "
	    "gpudone->latch %u.%u (wait %u.%u flip->latch %u.%u) | swap->swapend %u.%u | done at SwapEnd %u | sub before "
	    "SwapBegin %u | no SwapBegin %u | slow lines %u lost %u\n", sweet_pt.nAll, PT1(ma[0]), PT1(ma[1]), PT1(ma[2]),
	    PT1(ma[3]), PT1(ma[4]), PT1(ma[5]), PT1(ma[6]), PT1(ma[7]), sweet_pt.doneAtEnd, sweet_pt.subBeforeBegin,
	    sweet_pt.noBegin, sweet_pt.slowN, sweet_pt.slowLost);
	for (uint32_t j = 0; j < sweet_pt.slowN; j++) {
		auto *r = &sweet_pt.slow[j];
		uint32_t s[SWEET_PT_ST];
		for (int i = 0; i < SWEET_PT_ST; i++) {
			s[i] = r->st[i] / 100;
		}
		IOLog("SWEET PACE: slow swap %u vsyncs %u | idle %u.%u | swap->sub %u.%u | gate %u.%u | sub->gpudone %u.%u | "
		    "gpudone->latch %u.%u (wait %u.%u flip->latch %u.%u) | swap->swapend %u.%u | ahead %u | submits %u | "
		    "prev gpu %u.%u | SwapBegin %u.%u ms after tick\n", r->id, r->k, PT1(s[0]), PT1(s[1]), PT1(s[2]), PT1(s[3]),
		    PT1(s[4]), PT1(s[5]), PT1(s[6]), PT1(s[7]), r->ahead, r->nsub, PT1(r->prevGpu / 100), PT1(r->phase / 100));
	}
#undef PT2
#undef PT1
	if (nami_rt_param_get(NAMI_RT_PACE_TRACE) & 4) {
		/* 1114 */
		uint32_t wn = sweet_pt.xWakeN, mv = sweet_pt.tMoves;
		uint32_t w50 = sweet_pt_pct(sweet_pt.xWake, 250, wn, 50), w95 = sweet_pt_pct(sweet_pt.xWake, 250, wn, 95);
		uint32_t d[4] = { sweet_pt_pct(sweet_pt.tDt, 256, mv, 5), sweet_pt_pct(sweet_pt.tDt, 256, mv, 50),
			          sweet_pt_pct(sweet_pt.tDt, 256, mv, 95), 0 };
		for (int i = 255; mv != 0 && i >= 0; i--) {
			if (sweet_pt.tDt[i] != 0) {
				d[3] = (uint32_t)i;
				break;
			}
		}
		IOLog("SWEET PACE: 5s ticks %u (CA on) swap %u busy %u none %u ok %u off %u | newest swap pending at tick %u | "
		    "tick->CA display thread on core n %u p50/p95 %u.%u/%u.%u ms (on little %u) | touch events %u (synthetic %u) "
		    "moves %u dt p5/p50/p95/max %u.%02u/%u.%02u/%u.%02u/%u.%02u ms gaps>20ms %u | ring %llu unread, lost %llu | "
		    "missed %u\n", sweet_pt.xTicks, sweet_pt.xSwap, sweet_pt.xBusy, sweet_pt.xNone, sweet_pt.xOk, sweet_pt.xOff,
		    sweet_pt.xPend, wn, w50 / 10, w50 % 10, w95 / 10, w95 % 10, sweet_pt.xWakeLittle, sweet_pt.tEvents,
		    sweet_pt.tSynth, mv, d[0] / 4, d[0] % 4 * 25, d[1] / 4, d[1] % 4 * 25, d[2] / 4, d[2] % 4 * 25,
		    d[3] / 4, d[3] % 4 * 25, sweet_pt.tGaps, sweet_pt.ringW - sweet_pt.ringR, sweet_pt.ringLost, sweet_pt.xMissed);
		sweet_pt.xTicks = sweet_pt.xSwap = sweet_pt.xBusy = sweet_pt.xNone = sweet_pt.xOk = sweet_pt.xPend = 0;
		sweet_pt.xOff = sweet_pt.xWakeN = sweet_pt.xWakeLittle = 0;
		bzero(sweet_pt.xWake, sizeof(sweet_pt.xWake));
		sweet_pt.tEvents = sweet_pt.tSynth = sweet_pt.tMoves = sweet_pt.tGaps = 0;
		bzero(sweet_pt.tDt, sizeof(sweet_pt.tDt));
	}
	uint64_t ll = sweet_pt.lastLatch, pg = sweet_pt.prevGpu;
	sweet_pt.n = sweet_pt.pauses = sweet_pt.unmatched = sweet_pt.doneAtEnd = sweet_pt.subBeforeBegin = sweet_pt.noBegin = 0;
	bzero(sweet_pt.per, sizeof(sweet_pt.per));
	bzero(sweet_pt.sumAll, sizeof(sweet_pt.sumAll));
	bzero(sweet_pt.sumSlow, sizeof(sweet_pt.sumSlow));
	bzero(sweet_pt.h, sizeof(sweet_pt.h));
	sweet_pt.nAll = sweet_pt.nSlow = 0;
	sweet_pt.cIdle = sweet_pt.cGpu = sweet_pt.cPrevGpu = sweet_pt.cAhead = sweet_pt.cWait = sweet_pt.cGate = 0;
	sweet_pt.slowN = sweet_pt.slowLost = 0;
	sweet_pt.lastLatch = ll;
	sweet_pt.prevGpu = pg;
	sweet_pt_give();
}

#define SWEET_SF_BINS   1000                            /* 0.1 ms bins to 100 ms */
static struct {
	uint64_t lastLatch, prevIntv;
	uint32_t per[4], pauses, repeats, n, tn;
	uint32_t stalls, judder;                        /* GPU-24: active >=100ms stalls, 1v<->2v+ cadence flips */
	uint8_t prevPer;
	uint64_t jitAbs, maxAbs, maxStallAbs;
	uint16_t hist[SWEET_SF_BINS];
	uint16_t thist[200];                            /* touch -> latch, 1 ms bins */
} sweet_sf;

static void
sweet_scan_frame_latched(AppleCLCD *fb, uint64_t now, uint64_t swapAbs)
{
	uint64_t per = fb->fFcPeriod, ns;
	if (per == 0) {
		nanoseconds_to_absolutetime(fb->nominalPeriodNs(), &per);
	}
	struct nami_rt_touch_state ts_st = {};
	nami_rt_touch_state_get(&ts_st);
	uint64_t t0 = ts_st.touch_abs[0], t1 = ts_st.touch_abs[1];
	uint64_t t = t0 != 0 && t0 <= swapAbs ? t0 : (t1 != 0 && t1 <= swapAbs ? t1 : 0);
	if (t != 0 && now > t) {
		absolutetime_to_nanoseconds(now - t, &ns);
		if (ns < 200 * NSEC_PER_MSEC) {
			sweet_sf.thist[ns / NSEC_PER_MSEC]++;
			sweet_sf.tn++;
		}
	}
	bool touchAct = ts_st.touch_down != 0;
	if (!touchAct && t0 != 0 && now > t0) {
		uint64_t tns = 0;
		absolutetime_to_nanoseconds(now - t0, &tns);
		if (tns < 700 * NSEC_PER_MSEC) {
			touchAct = true;
		}
	}
	if (sweet_sf.lastLatch != 0 && now > sweet_sf.lastLatch) {
		uint64_t iv = now - sweet_sf.lastLatch;
		absolutetime_to_nanoseconds(iv, &ns);
		if (ns >= 100 * NSEC_PER_MSEC) {
			sweet_sf.pauses++;
			sweet_sf.prevIntv = 0;
			sweet_sf.prevPer = 0;
			if (touchAct && ns < 2000 * NSEC_PER_MSEC) {
				sweet_sf.stalls++;
				if (iv > sweet_sf.maxStallAbs) {
					sweet_sf.maxStallAbs = iv;
				}
			}
		} else {
			uint64_t k = (iv + per / 2) / per;
			uint8_t curPer = k <= 1 ? 1 : (k >= 4 ? 4 : (uint8_t)k);
			sweet_sf.per[curPer - 1]++;
			sweet_sf.repeats += k >= 3;
			if (sweet_sf.prevPer != 0 && ((sweet_sf.prevPer == 1) != (curPer == 1))) {
				sweet_sf.judder++;
			}
			sweet_sf.prevPer = curPer;
			sweet_sf.hist[ns / 100000]++;
			sweet_sf.n++;
			if (iv > sweet_sf.maxAbs) {
				sweet_sf.maxAbs = iv;
			}
			if (sweet_sf.prevIntv != 0) {
				sweet_sf.jitAbs += iv > sweet_sf.prevIntv ? iv - sweet_sf.prevIntv : sweet_sf.prevIntv - iv;
			}
			sweet_sf.prevIntv = iv;
		}
	}
	sweet_sf.lastLatch = now;
}

static uint32_t
sweet_sf_pct(const uint16_t *h, uint32_t bins, uint32_t n, uint32_t pct)
{
	uint32_t want = (n * pct + 99) / 100, acc = 0;
	for (uint32_t i = 0; n != 0 && i < bins; i++) {
		acc += h[i];
		if (acc >= want) {
			return i;
		}
	}
	return 0;
}

static void
sweet_sf_line_locked(void)
{
	uint32_t n = sweet_sf.n;
	uint32_t p50 = sweet_sf_pct(sweet_sf.hist, SWEET_SF_BINS, n, 50), p95 = sweet_sf_pct(sweet_sf.hist, SWEET_SF_BINS, n, 95);
	uint32_t t50 = sweet_sf_pct(sweet_sf.thist, 200, sweet_sf.tn, 50), t95 = sweet_sf_pct(sweet_sf.thist, 200, sweet_sf.tn, 95);
	uint64_t mx = 0, jit = 0, mxs = 0;
	absolutetime_to_nanoseconds(sweet_sf.maxAbs, &mx);
	absolutetime_to_nanoseconds(sweet_sf.jitAbs, &jit);
	absolutetime_to_nanoseconds(sweet_sf.maxStallAbs, &mxs);
	jit = n > 1 ? jit / 1000 / (n - 1) : 0;
	IOLog("SWEET SCANOUT: 5s frames: latches %u | vsyncs 1:%u 2:%u 3:%u 4+:%u | p50 %u.%u p95 %u.%u max %llu.%llu ms | "
	    "jitter %llu us | repeats>=3 %u | pauses %u | touch->latch n %u p50 %u p95 %u ms | "
	    "stalls>=100ms %u max %llu.%llu ms | judder %u\n", n, sweet_sf.per[0],
	    sweet_sf.per[1], sweet_sf.per[2], sweet_sf.per[3], p50 / 10, p50 % 10, p95 / 10, p95 % 10, mx / 1000000,
	    mx / 100000 % 10, jit, sweet_sf.repeats, sweet_sf.pauses, sweet_sf.tn, t50, t95,
	    sweet_sf.stalls, mxs / 1000000, mxs / 100000 % 10, sweet_sf.judder);
	uint64_t last = sweet_sf.lastLatch, prev = sweet_sf.prevIntv;
	uint8_t prevp = sweet_sf.prevPer;
	bzero(&sweet_sf, sizeof(sweet_sf));
	sweet_sf.lastLatch = last;
	sweet_sf.prevIntv = prev;
	sweet_sf.prevPer = prevp;
}

static void
sweet_scan_wake_locked(AppleCLCD *fb)
{
	if (sweet_scan.on && sweet_scan.flipping != NULL) {
		IOLockWakeup(fb->fLock, &sweet_scan, false);
	}
}

/* With fLock, from the scanout thread: latch, then the next flip. False: nothing in flight. */
static bool
sweet_scan_step_locked(AppleCLCD *fb, uint64_t now)
{
	if (__improbable(nami_rt_param_get(NAMI_RT_PACE_TRACE))) {
		sweet_pt_poll(now);     /* 1113: GPU done of the frames swapped and not flipped yet */
	}
	if (sweet_scan.flipping != NULL) {
		uint32_t frames = 0;
		bool bits = false;
		if (!nami_fb_hw_scanout_check_latch(sweet_scan.flipFrame, sweet_scan.flipFlushMask,
		    sweet_scan.flipVirqN, &frames, &bits)) {
			return true;
		}
		sweet_scan.stLatchFc += !bits;
		SWEET_TRACE(SWT_SCAN_LATCH, sweet_scan.flipSwap, sweet_scan.flipSeq, now - sweet_scan.flipSwapAbs, frames);  /* 0994 */
		fb->swapDone(now, 3);   /* 0987: the flipped frame is on screen */
		sweet_scan_drop_frame(&sweet_scan.shown, &sweet_scan.shownAux);
		sweet_scan.shown = sweet_scan.flipping;
		sweet_scan.shownAux = sweet_scan.flipAux;
		sweet_scan.flipping = NULL;
		sweet_scan_aux_clear(&sweet_scan.flipAux);
		uint32_t prevSwap = sweet_scan.shownSwap;
		sweet_scan.shownSeq = sweet_scan.flipSeq;
		sweet_scan_word_locked((uint32_t)sweet_scan.shownSeq);     /* 0989: the CP's wait goes on */
		sweet_scan.shownSwap = sweet_scan.flipSwap;
		sweet_fi_req[sweet_scan.flipSwap & 63u].swapId = sweet_scan.flipSwap;
		sweet_fi_req[sweet_scan.flipSwap & 63u].reqAbs = sweet_scan.flipSwapAbs;
		uint64_t l = now - sweet_scan.flipSwapAbs;
		sweet_scan_frame_latched(fb, now, sweet_scan.flipSwapAbs);    /* 1044 */
		sweet_tt_latch(sweet_scan.flipSwap, now);       /* 1107 */
		/* GPU-26: match sweet_scan_poll(): tribuf=1 releases on latch (flipSwap); pollRel holds shownSwap until replaced (prevSwap). */
		uint32_t relSwap = sweet_scan.pollRel ? prevSwap : sweet_scan.flipSwap;
		fb->relbufInfo(relSwap, now, now);
		fb->frameInfo(sweet_scan.flipSwap, sweet_scan.flipFrame, sweet_scan.flipAbs, now);    /* DSP-08 */
		if (__improbable(nami_rt_param_get(NAMI_RT_PACE_TRACE))) {
			uint64_t per = fb->fFcPeriod;   /* 1113: as sweet_scan_frame_latched */
			if (per == 0) {
				nanoseconds_to_absolutetime(fb->nominalPeriodNs(), &per);
			}
			sweet_pt_latch(sweet_scan.flipSwap, now, per);
		}
		OSAddAtomic64(1, &sweet_fb_frames);    /* 1060 */
		nami_display_notify_frame_presented(); /* KRN-22 */
		fb->wakeFrameLatched();               /* DSP-17 */
		sweet_scan.stLatched++;
		sweet_scan.stLatchN++;
		sweet_scan.stLatchAbs += l;
		if (l > sweet_scan.stLatchMax) {
			sweet_scan.stLatchMax = l;
		}
		if (sweet_scan_adapt && !sweet_scan.tribuf) {
			uint64_t per = fb->fFcPeriod;
			if (per == 0) nanoseconds_to_absolutetime(fb->nominalPeriodNs(), &per);
			bool miss = frames >= 2 || sweet_scan.laterN > 0 || (per != 0 && l > per + (per >> 2));
			if (miss) {
				sweet_scan.adaptActive = true;
				sweet_scan.adaptOnTime = 0;
			} else if (sweet_scan.adaptActive && ++sweet_scan.adaptOnTime >= 10) {
				sweet_scan.adaptActive = false;
				sweet_scan.adaptOnTime = 0;
			}
		}
		IOLockWakeup(fb->fLock, &sweet_scan.shownSeq, false);
	}
	NamiSurface *s = sweet_scan.next;
	if (s == NULL) {
		return false;
	}
	if (fbgpu_wait_fence_soft(sweet_scan.nextFence, 0) != 0) {
		uint64_t ns;
		absolutetime_to_nanoseconds(now - sweet_scan.nextAbs, &ns);
		if (ns > 200 * NSEC_PER_MSEC) {
			sweet_scan.stLate++;            /* the GPU never got there: not shown */
			if (sweet_scan_adapt && !sweet_scan.tribuf) {
				sweet_scan.adaptActive = true;
				sweet_scan.adaptOnTime = 0;
			}
			sweet_scan_word_locked((uint32_t)sweet_scan.nextSeq);     /* 0991: its CP waiters go on */
			sweet_scan_drop_frame(&sweet_scan.next, &sweet_scan.nextAux);
			sweet_scan_pop_locked();
			IOLockWakeup(fb->fLock, &sweet_scan.shownSeq, false);
			return false;
		}
		return true;
	}
	sweet_scan.stFenceAbs += now - sweet_scan.nextAbs;
	sweet_scan_aux sAux = sweet_scan.nextAux;
	/* drawn: a frame the CPU wrote (seed bumped) is cleaned first, for a RAM slot or cached SMMU surface */
	if (s->scanSlot != 0) {
		uint32_t n = s->scanSlot - 1;
		uint32_t seed = s->state != NULL ? *(volatile uint32_t *)((uint8_t *)s->state->getBytesNoCopy() + 0xc) : 0;
		if (n < SWEET_SCAN_SLOTS && sweet_scan.seed[n] != seed) {
			sweet_scan.seed[n] = seed;
			if (!s->ubwcLive && OSDynamicCast(IOBufferMemoryDescriptor, s->memory) != NULL &&
			    (nami_surface_coh_mode() == 0 || !__atomic_load_n(&s->cohClean, __ATOMIC_ACQUIRE))) {
				uintptr_t va = nami_surface_kernel_address(s);
				if (va != 0) {
					flush_dcache64((addr64_t)va, (unsigned)((uint64_t)s->bytesPerRow * s->height), FALSE);
					sweet_scan.stClean++;
				}
			}
		}
	} else if (sAux.nl >= 1 && sAux.nl <= SWEET_SCAN_MAX_LAYERS && sAux.ly[sAux.nl - 1].needClean &&
	    !s->ubwcLive && OSDynamicCast(IOBufferMemoryDescriptor, s->memory) != NULL) {
		uintptr_t va = nami_surface_kernel_address(s);
		if (va != 0) {
			uint64_t clen = s->planeCount >= 2 ? s->allocSize : (uint64_t)s->bytesPerRow * s->height;
			flush_dcache64((addr64_t)va, (unsigned)clen, FALSE);
			sweet_scan.stClean++;
		}
	}
	for (uint32_t ci = 0; ci + 1 < sAux.nl; ci++) {
		NamiSurface *s0 = sAux.ly[ci].s;
		if (s0 == NULL) {
			continue;
		}
		if (s0->scanSlot != 0) {
			uint32_t n0 = s0->scanSlot - 1;
			uint32_t seed0 = s0->state != NULL ? *(volatile uint32_t *)((uint8_t *)s0->state->getBytesNoCopy() + 0xc) : 0;
			if (n0 < SWEET_SCAN_SLOTS && sweet_scan.seed[n0] != seed0) {
				sweet_scan.seed[n0] = seed0;
				if (!s0->ubwcLive && OSDynamicCast(IOBufferMemoryDescriptor, s0->memory) != NULL &&
				    (nami_surface_coh_mode() == 0 || !__atomic_load_n(&s0->cohClean, __ATOMIC_ACQUIRE))) {
					uintptr_t va = nami_surface_kernel_address(s0);
					if (va != 0) {
						flush_dcache64((addr64_t)va, (unsigned)((uint64_t)s0->bytesPerRow * s0->height), FALSE);
						sweet_scan.stClean++;
					}
				}
			}
		} else if (sAux.ly[ci].needClean && !s0->ubwcLive && OSDynamicCast(IOBufferMemoryDescriptor, s0->memory) != NULL) {
			uintptr_t va = nami_surface_kernel_address(s0);
			if (va != 0) {
				uint64_t clen = s0->planeCount >= 2 ? s0->allocSize : (uint64_t)s0->bytesPerRow * s0->height;
				flush_dcache64((addr64_t)va, (unsigned)clen, FALSE);
				sweet_scan.stClean++;
			}
		}
	}
	if (sweet_scan.corners && !sweet_hw_corners_can_stage(fb, &sAux) &&
	    sAux.nl <= 1 && !sAux.ly[0].isYuv && s->pixelFormat == 0x42475241u) {
		if (s->ubwcLive) {
			sweet_ubwc_corners_cnt++;       /* 1111: CPU writes into compressed planes would show as garbage */
		} else {
			sweet_scan_corners(fb, s);      /* 0986 */
		}
	}
	sweet_scan.next = NULL;
	sweet_scan_aux_clear(&sweet_scan.nextAux);
	uint64_t sSeq = sweet_scan.nextSeq, sAbs = sweet_scan.nextAbs;    /* 0979: a newer frame may come while entering */
	uint32_t sSwap = sweet_scan.nextSwap;
	sweet_scan_pop_locked();        /* 0991: the next queued frame (gate 2) waits for this one's latch */
	if (!sweet_scan.geom) {
		/* the first direct frame: switch the pipes (they show s once it returns) */
		sweet_scan.entering = true;
		IOLockUnlock(fb->fLock);
		bool ok = sweet_scan_enter(fb, s, &sAux);
		IOLockLock(fb->fLock);
		sweet_scan.entering = false;
		if (!ok || !sweet_scan.on) {
			sweet_scan_drop_frame(&s, &sAux);
			if (ok) {
				IOLockUnlock(fb->fLock);
				sweet_scan_leave(fb, "scanout off");
				IOLockLock(fb->fLock);
			} else {
				sweet_scan.on = false;
				IOLog("SWEET SCANOUT: the pipes could not be switched: off\n");
			}
			IOLockWakeup(fb->fLock, &sweet_scan.shownSeq, false);
			return false;
		}
		if (!sweet_scan.geom) {
			sweet_scan_drop_frame(&s, &sAux);       /* switched back meanwhile (a non-slot frame) */
			return false;
		}
		sweet_scan_drop_frame(&sweet_scan.shown, &sweet_scan.shownAux);
		sweet_scan.shown = s;
		sweet_scan.shownAux = sAux;
		sweet_scan.shownSeq = sSeq;
		sweet_scan_word_locked((uint32_t)sweet_scan.shownSeq);
		sweet_scan.shownSwap = sSwap;
		sweet_scan.stFlips++;
		sweet_scan.stLatched++;
		sweet_scan.stLatchN++;
		sweet_scan.stLatchAbs += mach_absolute_time() - sAbs;
		sweet_sf.lastLatch = 0;         /* 1044: the pipes switched: a new run of latches */
		SWEET_TRACE(SWT_SCAN_LATCH, sSwap, sSeq, mach_absolute_time() - sAbs, 0);    /* 0994: pipes switched to it */
		fb->wakeFrameLatched();               /* DSP-17: first direct-scanout wake frame latched */
		IOLockWakeup(fb->fLock, &sweet_scan.shownSeq, false);
		return sweet_scan.next != NULL;
	}
	bool cmFlush = sweet_cm_flip_locked();
	struct nami_fb_hw_frame frame;
	struct nami_fb_hw_flip_out fout;
	bzero(&fout, sizeof(fout));
	sweet_scan_build_hw_frame(fb, s, &sAux, cmFlush, &frame);
	if (frame.nl == 0 && nami_fb_hw_scanout_is_ssplit()) {
		sweet_scan.stride = s->bytesPerRow;
	}
	nami_fb_hw_scanout_flip(&frame, &fout);
	sweet_scan_note_hw_out_locked(frame.nl, &fout);
	if (fout.edr_seen) {
		sweet_edr_seen(now);
	}
	sweet_scan.flipVirqN = fout.virq_n;
	sweet_scan.flipFrame = fout.frame_count;
	sweet_scan.flipFlushMask = fout.flush_mask;
	SWEET_TRACE(SWT_SCAN_FLIP, sSwap, sSeq, now - sAbs, sweet_scan.flipFrame);    /* 0994 */
	sweet_scan.flipping = s;
	sweet_scan.flipAux = sAux;
	sweet_scan.flipSeq = sSeq;
	sweet_scan.flipSwap = sSwap;
	if (__improbable(nami_rt_param_get(NAMI_RT_PACE_TRACE))) {
		sweet_pt_flip(sSwap, now);      /* 1113 */
	}
	sweet_scan.flipSwapAbs = sAbs;
	sweet_scan.flipAbs = now;
	sweet_scan.stFlips++;
	return true;
}

/* With fLock: one line every 5 s while frames come. */
static void
sweet_scan_stats_locked(uint64_t now)
{
	uint64_t ns;
	if (sweet_scan.stWin == 0) {
		sweet_scan.stWin = now;
		return;
	}
	absolutetime_to_nanoseconds(now - sweet_scan.stWin, &ns);
	if (ns < 5 * NSEC_PER_SEC) {
		return;
	}
	sweet_scan.stWin = now;
	uint32_t hw_ssplit = 0, hw_ds_mode = 0, hw_ds_sw = 0;
	bool hw_ds_on = false;
	nami_fb_hw_scanout_5s_stats(&sweet_ubwc_skipped_cnt, &sweet_ubwc_corners_cnt,
	    &hw_ssplit, &hw_ds_mode, &hw_ds_on, &hw_ds_sw);
	if (nami_iommu_active(mdp_iommu_dom())) {
		sweet_scan.wantReap = true;     /* DSP-01: reap stale idle SMMU slots outside fLock */
	}
	if (sweet_scan.stLayers2 != 0 || sweet_scan.stLayers3 != 0 || sweet_scan.stLayersFail != 0 || sweet_scan.stSsplit1 != 0) {
		IOLog("SWEET SCANOUT: 5s ssplit (DSP-01/02/05/09): 3-layer %u 2-layer %u fail %u 1-layer %u | dma1 %u dma2 %u dma3 %u mix %u vig_sc %u vig_yuv %u vig_p010 %u | mode %u mdp_layers %#x ds %u/%u sw %u\n",
		    sweet_scan.stLayers3, sweet_scan.stLayers2, sweet_scan.stLayersFail, sweet_scan.stSsplit1,
		    sweet_scan.stDma1, sweet_scan.stDma2, sweet_scan.stDma3, sweet_scan.stDmaMix,
		    sweet_scan.stVigScale, sweet_scan.stVigYuv, sweet_scan.stVigP010, hw_ssplit, nami_fb_hw_get_layers_mask(),
		    hw_ds_mode, hw_ds_on ? 1u : 0u, hw_ds_sw);
		sweet_scan.stLayers3 = sweet_scan.stLayers2 = sweet_scan.stLayersFail = sweet_scan.stSsplit1 = 0;
		sweet_scan.stDma1 = sweet_scan.stDma2 = sweet_scan.stDma3 = sweet_scan.stDmaMix = 0;
		sweet_scan.stVigScale = sweet_scan.stVigYuv = sweet_scan.stVigP010 = 0;
	}
	if (sweet_scan.stFrames == 0 && sweet_scan.stNonslot == 0) {
		return;
	}
	uint64_t fw = 0, lat = 0, lmax = 0;
	absolutetime_to_nanoseconds(sweet_scan.stFenceAbs, &fw);
	absolutetime_to_nanoseconds(sweet_scan.stLatchAbs, &lat);
	absolutetime_to_nanoseconds(sweet_scan.stLatchMax, &lmax);
	IOLog("SWEET SCANOUT: 5s: frames %u flips %u latched %u dropped %u nonslot %u late %u | fence %llu us swap->latch %llu "
	    "us max %llu us | bp %u timeout %u | swapwait %u timeout %u newest %u | chain %u-%u | clean %u enter %u leave %u held %u "
	    "latch-fc %u | %s\n",
	    sweet_scan.stFrames, sweet_scan.stFlips, sweet_scan.stLatched, sweet_scan.stDropped, sweet_scan.stNonslot,
	    sweet_scan.stLate, sweet_scan.stFlips ? fw / 1000 / sweet_scan.stFlips : 0,
	    sweet_scan.stLatchN ? lat / 1000 / sweet_scan.stLatchN : 0, lmax / 1000, sweet_scan.stBp, sweet_scan.stBpTimeout,
	    sweet_scan.stWait, sweet_scan.stWaitTimeout, sweet_scan.stWaitNewest, sweet_scan.stDepthMin, sweet_scan.stDepthMax,
	    sweet_scan.stClean, sweet_scan.stEnter, sweet_scan.stLeave,
	    sweet_scan.stHold, sweet_scan.stLatchFc, sweet_scan.geom ? "direct" : "panel buffer");
	sweet_sf_line_locked();         /* 1044 */
	sweet_tt_line();                /* 1107 */
	sweet_pt_line();                /* 1113 */
	{
		uint64_t gw = 0;    /* 0985 */
		absolutetime_to_nanoseconds(sweet_scan.stGateAbs, &gw);
		uint64_t cw = 0;    /* 0986 */
		absolutetime_to_nanoseconds(sweet_scan.stCornerAbs, &cw);
		IOLog("SWEET SCANOUT: 5s gate %u: submits %u waited %u (avg %llu us) timeout %u | aux %u (to %u) | cp waits %u released %u queued %u "
		    "overflow %u | corners %u (avg %llu us) hw %u | flag display %u bare %u unflagged %u\n", sweet_scan.gate, sweet_scan.stGate,
		    sweet_scan.stGateWait, sweet_scan.stGateWait ? gw / 1000 / sweet_scan.stGateWait : 0, sweet_scan.stGateTimeout,
		    sweet_scan.stAuxGateWait, sweet_scan.stAuxGateTimeout,
		    sweet_scan.stGpuWait, sweet_scan.stGpuRelease, sweet_scan.stQueued, sweet_scan.stOverflow, sweet_scan.stCorners,
		    sweet_scan.stCorners ? cw / 1000 / sweet_scan.stCorners : 0, sweet_scan.stHwCorners, sweet_scan.stFlagDisp, sweet_scan.stFlagBare,
		    sweet_scan.stUnflagged);
		sweet_scan.stFlagDisp = sweet_scan.stFlagBare = sweet_scan.stUnflagged = 0;     /* 1104 */
		sweet_scan.stGpuWait = sweet_scan.stGpuRelease = 0;    /* 1110: queued / overflow reset below (tribuf line) */
		sweet_scan.stCornerAbs = 0;
		sweet_scan.stCorners = 0;
		sweet_scan.stHwCorners = 0;
		sweet_scan.stGateAbs = 0;
		sweet_scan.stGate = sweet_scan.stGateWait = sweet_scan.stGateTimeout = 0;
		sweet_scan.stAuxGateWait = sweet_scan.stAuxGateTimeout = 0;
	}
	if (sweet_scan.gate == 3 || sweet_scan.st3Id != 0 || sweet_scan.st3NoId != 0) {
		/* 1105: gate 3; surfaces = distinct surfaces among the last 8 slot frames (CA's chain) */
		uint32_t nd = 0;
		for (uint32_t i = 0; i < 8; i++) {
			bool dup = sweet_scan.chain[i] == 0;
			for (uint32_t j = 0; j < i && !dup; j++) {
				dup = sweet_scan.chain[j] == sweet_scan.chain[i];
			}
			nd += !dup;
		}
		uint64_t w3 = 0;
		absolutetime_to_nanoseconds(sweet_scan.st3Abs, &w3);
		uint32_t nw = sweet_scan.st3Shown + sweet_scan.st3Pending;
		IOLog("SWEET SCANOUT: 5s gate3: display submits %u (no id %u, gated as 1) | free %u waited %u (on screen %u, pending "
		    "%u) avg %llu us timeout %u | overlapped frames %u of %u | surfaces %u chain %u-%u tribuf %u\n", sweet_scan.st3Id,
		    sweet_scan.st3NoId, sweet_scan.st3Free, nw, sweet_scan.st3Shown, sweet_scan.st3Pending, nw ? w3 / 1000 / nw : 0,
		    sweet_scan.st3Timeout, sweet_scan.st3Overlap, sweet_scan.stFrames, nd, sweet_scan.stDepthMin, sweet_scan.stDepthMax,
		    sweet_scan.tribuf ? 1 : 0);
		sweet_scan.st3Id = sweet_scan.st3NoId = sweet_scan.st3Shown = sweet_scan.st3Pending = 0;
		sweet_scan.st3Timeout = sweet_scan.st3Overlap = sweet_scan.st3Free = 0;
		sweet_scan.st3Abs = 0;
	}
	if (sweet_scan.tribuf) {
		/* 0996 */
		IOLog("SWEET SCANOUT: 5s tribuf %u: polls busy %u done %u stale %u | gate at K-1 %u | short %u | chain %u-%u | "
		    "on-screen busy %u | swapped held %u repeat %u | queue %u: queued %u replaced %u overflow %u late %u\n",
		    sweet_scan.pollRel ? 2 : 1,
		    sweet_scan.stTbBusy, sweet_scan.stTbDone, sweet_scan.stTbStale, sweet_scan.stTbGate3, sweet_scan.stTbShort,
		    sweet_scan.stDepthMin, sweet_scan.stDepthMax, sweet_scan.stRelShown, sweet_scan.stHeldSwap, sweet_scan.stRepeatSwap,
		    sweet_scan.queue ? 1 : 0, sweet_scan.stQueued, sweet_scan.stDropped, sweet_scan.stOverflow, sweet_scan.stLate);
		sweet_scan.stTbBusy = sweet_scan.stTbDone = sweet_scan.stTbStale = sweet_scan.stTbGate3 = sweet_scan.stTbShort = 0;
		sweet_scan.stRelShown = 0;
	}
	sweet_scan.stHeldSwap = sweet_scan.stRepeatSwap = 0;    /* 1109 */
	sweet_scan.stQueued = sweet_scan.stOverflow = 0;        /* 1110 */
	sweet_scan.stFenceAbs = sweet_scan.stLatchAbs = sweet_scan.stLatchMax = 0;
	sweet_scan.stFrames = sweet_scan.stFlips = sweet_scan.stLatched = sweet_scan.stDropped = sweet_scan.stNonslot = 0;
	sweet_scan.stLate = sweet_scan.stBp = sweet_scan.stBpTimeout = sweet_scan.stWait = sweet_scan.stWaitTimeout = 0;
	sweet_scan.stClean = sweet_scan.stEnter = sweet_scan.stLeave = sweet_scan.stLatchN = 0;
	sweet_scan.stHold = sweet_scan.stLatchFc = 0;
	sweet_scan.stWaitNewest = sweet_scan.stDepthMin = sweet_scan.stDepthMax = 0;
}

static void
sweet_scan_thread(void *arg)
{
	AppleCLCD *fb = (AppleCLCD *)arg;
	IOLockLock(fb->fLock);
	for (;;) {
		uint64_t now = mach_absolute_time();
		nami_stall_beat(SWEET_STALL_SCAN, "scan:step"); /* 1311 */
		bool busy = sweet_scan.on && sweet_scan_step_locked(fb, now);
		if (__improbable(sweet_cm_st.dirty || sweet_cm_st.checkAbs != 0)) {
			SWEET_WHERE(SWEET_STALL_SCAN, "scan:cm_idle");
			sweet_cm_idle_locked(now);      /* 1116: a PCC change with no flip to carry it */
		}
		if (sweet_scan.on) {
			SWEET_WHERE(SWEET_STALL_SCAN, "scan:stats");
			sweet_scan_stats_locked(now);
		}
		if (__improbable(sweet_scan.wantReap)) {
			sweet_scan.wantReap = false;
			IOLockUnlock(fb->fLock);
			nami_iommu_reap(mdp_iommu_dom(), false);
			IOLockLock(fb->fLock);
		}
		SWEET_WHERE(SWEET_STALL_SCAN, "scan:release");
		bool armed = (int32_t)(sweet_scan.armedRef - sweet_scan.word) > 0;
		if (armed) {
			/* 0989: a CP wait not released by a latch within 50 ms is released here (the ring must not stall) */
			uint64_t ns;
			absolutetime_to_nanoseconds(now - sweet_scan.armedAbs, &ns);
			if (ns > 50 * NSEC_PER_MSEC || !sweet_scan.on || !sweet_scan.geom || sweet_scan.gate != 2) {
				sweet_scan.stGateTimeout++;
				sweet_scan_release_locked();
				armed = false;
			}
		}
		SWEET_WHERE(SWEET_STALL_SCAN, "scan:sleep (or fLock)");  /* 1311 */
		if (busy || sweet_scan.flipping != NULL || armed) {
			uint64_t dl = 0;
			if (sweet_scan.flipping != NULL && !armed) {
				struct nami_fb_vsync_irq_state vs;
				(void)nami_fb_hw_vsync_irq_get_state(&vs);
				if (vs.latch_irq_en && vs.mode == 1 && !vs.masked) {
					static uint64_t teOff = 0, teTail = 0;
					if (__improbable(teOff == 0)) {
						nanoseconds_to_absolutetime(750000ULL, &teOff);
						nanoseconds_to_absolutetime(1500000ULL, &teTail);
					}
					uint64_t last = vs.last_abs, per = fb->vsyncPeriodAbs();
					if (last != 0 && per != 0 && now >= last && now - last < per) {
						if (now < last + teOff) {
							dl = last + teOff;
						} else if (now < last + teTail && vs.count != sweet_scan.flipVirqN) {
							clock_interval_to_deadline(200, kMicrosecondScale, &dl);
						} else {
							dl = last + per + teOff;
						}
					}
					if (dl == 0) {
						clock_interval_to_deadline(250, kMicrosecondScale, &dl);
					}
				} else {
					static uint64_t idleGap = 0;
					if (__improbable(idleGap == 0)) {
						nanoseconds_to_absolutetime(50 * NSEC_PER_MSEC, &idleGap);
					}
					bool idleFlip = sweet_scan.next == NULL && sweet_scan.laterN == 0 &&
					    sweet_sf.lastLatch != 0 && now > sweet_sf.lastLatch &&
					    (now - sweet_sf.lastLatch) >= idleGap;
					if (idleFlip) {
						uint64_t last = vs.last_abs, per = fb->vsyncPeriodAbs();
						if (vs.mode == 1 && last != 0 && per != 0 && now >= last && now - last < per) {
							uint64_t lead = 0;
							nanoseconds_to_absolutetime(2200000ULL, &lead);
							if (per > lead && now < last + per - lead) {
								dl = last + per - lead;
							}
						}
						if (dl == 0) {
							clock_interval_to_deadline(500, kMicrosecondScale, &dl);
						}
					} else {
						clock_interval_to_deadline(250, kMicrosecondScale, &dl);
					}
				}
			} else {
				clock_interval_to_deadline(1000, kMicrosecondScale, &dl);
			}
			IOLockSleepDeadline(fb->fLock, &sweet_scan, dl, THREAD_UNINT);
		} else {
			uint64_t dl;
			uint32_t ms = (fb->fPowerOff && (nami_rt_param_get(NAMI_RT_PM_IDLE_FLAGS) & 1)) ? 1000u : 100u;
			clock_interval_to_deadline(ms, kMillisecondScale, &dl);
			IOLockSleepDeadline(fb->fLock, &sweet_scan, dl, THREAD_UNINT);
		}
	}
}

/*
 * 0999: from the GPU interrupt (sweet_gpu.c, sweetgpuirq=1 / p gpuirq 1): a fence landed; the scanout thread, asleep
 * for 1 ms between looks at its next frame's fence, looks now (GPU done -> flip ~0.6 ms on average without it).
 * Interrupt context: only the wakeup (IOLockWakeup does not take the lock).
 */
static void
sweet_scan_gpu_kick(void)
{
	AppleCLCD *fb = sweet_fb_instance;
	if (fb != NULL && sweet_scan.thread && sweet_scan.on && sweet_scan.next != NULL) {
		IOLockWakeup(fb->fLock, &sweet_scan, false);
	}
}

/*
 * 1046: sweetscanout=2 (the default): direct scanout turns itself on, once, at the first SwapEnd whose single layer is
 * a scanout-slot surface of the panel's logical size, with the display on: the same sweet_scan_set as p scanout 1,
 * from backboardd's SwapEnd thread (AppleCLCD::start has made the slots, the MDP is ABL's set-up, CA's chain is in the
 * slots). Afterwards nothing differs from the live poke: display off leaves the direct geometry (0989) with
 * sweet_scan.on kept, and the next slot frames (3 in a row, 0979) enter it again. p scanout 0|1 before that disarms it.
 */
static void
sweet_scan_auto(AppleCLCD *fb, const uint8_t *rec)
{
	uint32_t mask = sweet_swap_mask(rec);
	if (mask == 0 || (mask & (mask - 1)) || fb->fPowerOff) {
		return;
	}
	uint32_t l = (uint32_t)__builtin_ctz(mask);
	uint32_t id = l < SWEET_FB_LAYERS ? get32(rec, 0x54 + 4 * l) : 0;
	NamiSurface *s = id != 0 ? (NamiSurface *)nami_surface_retain_by_id(id) : NULL;
	if (s == NULL) {
		return;
	}
	uint32_t lw = fb->fLogicalW ? fb->fLogicalW : SWEET_FB_LOGICAL_W;
	uint32_t lh = fb->fLogicalH ? fb->fLogicalH : SWEET_FB_LOGICAL_H;
	bool slot = s->scanSlot != 0 && s->width == lw && s->height == lh;
	uint32_t sid = s->id, n = s->scanSlot;
	s->release();
	bool armed_exp = true;
	if (!slot || !__atomic_compare_exchange_n(&sweet_scan_auto_armed, &armed_exp, false, false,
	    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
		return;
	}
	char name[32];
	proc_selfname(name, sizeof(name));
	IOLog("SWEET SCANOUT: auto on (1046 default sweetscanout=2): swap %u from %s, surface %u in slot %u\n",
	    get32(rec, 0x50), name, sid, n - 1);
	sweet_scan_set(fb, true, "auto (1046: sweetscanout=2, first slot swap)");
}

/*
 * 1105: kern.sweet_scangate_mode / kern.sweet_scangate_tribuf (bsd/dev/sweet_gpu.c) and p scanout gate|tribuf. Before the
 * scanout has started (no thread yet) the value is kept and taken at the start instead of the boot-arg.
 */
static int sweet_scan_gate_req = -1, sweet_scan_tribuf_req = -1;
static int sweet_scan_queue_req = -1;   /* 1112: kern.sweet_scangate_queue written before the scanout's start */

/*
 * 1112: the frame queue is the default: tribuf 2 (SwapWait busy until a later swap latched, 1109) + queue 1 (a newer swap
 * queues behind a pending one, 1110), with the gate's default 1 (boot-arg sweetscangate). Boot-arg sweetframeq=0 restores
 * the old defaults (tribuf 0, or 1 with sweetfbx 0x40; queue 0). kern.sweet_scangate_tribuf / _queue / _mode stay
 * writable and win over these defaults (before or after the scanout's start).
 */
static int
sweet_frameq_boot(void)
{
	static int fq = -1;
	if (fq < 0) {
		uint32_t v = 1;
		PE_parse_boot_argn("sweetframeq", &v, sizeof(v));
		fq = v != 0;
	}
	return fq;
}

static int
sweet_scan_tribuf_default(void)
{
	/* USR-03: iOS 27.3 QuartzCore can_update_ polls SwapWait(shownSwap, 0x80000001) to
	 * release the prior page; tribuf=2 (pollRel) returns kIOReturnBusy with no cap and
	 * deadlocks with pages_available=0. Default to tribuf=1 (busy only until latched). */
	return (sweet_frameq_boot() || (sweet_fbx & SWEET_FBX_TRIBUF) != 0) ? 1 : 0;
}

extern "C" int sweet_scan_gate_get(int what);
int
sweet_scan_gate_get(int what)
{
	if (what == 2) {
		if (!sweet_scan.thread) {
			return sweet_scan_queue_req >= 0 ? sweet_scan_queue_req : sweet_frameq_boot();   /* 1112 */
		}
		return sweet_scan.queue ? 1 : 0;        /* 1110 */
	}
	if (!sweet_scan.thread) {
		int r = what == 0 ? sweet_scan_gate_req : sweet_scan_tribuf_req;
		if (r >= 0) {
			return r;
		}
		if (what == 0) {
			uint32_t g = 3;
			PE_parse_boot_argn("sweetscangate", &g, sizeof(g));
			return g <= 4 ? (int)g : 3;
		}
		return sweet_scan_tribuf_default();     /* 1112 */
	}
	return what == 0 ? (int)sweet_scan.gate : (sweet_scan.pollRel ? 2 : (sweet_scan.tribuf ? 1 : 0));
}

extern "C" int sweet_scan_gate_put(int what, int v);
int
sweet_scan_gate_put(int what, int v)
{
	AppleCLCD *fb = sweet_fb_instance;
	if (v < 0 || v > (what == 0 ? 4 : (what == 1 ? 2 : 1))) {     /* 1109: gate 4, tribuf 2; 1110: queue 0|1 */
		return 22;     /* EINVAL (no errno.h in this file) */
	}
	if (what == 2) {
		/* 1110: the field alone (fLock not needed: read under fLock at each SwapEnd, a change takes the next one) */
		sweet_scan.queue = v != 0;
		sweet_scan_queue_req = v;       /* 1112: also the value at the scanout's start */
		IOLog("SWEET SCANOUT: queue %d (%s)\n", v, v ? "a newer swap queues behind a pending one (no replacement until 3 wait)" :
		    "a newer swap replaces a pending one (gate 2 queues)");
		return 0;
	}
	if (what == 0) {
		sweet_scan_gate_req = v;
	} else {
		sweet_scan_tribuf_req = v;
	}
	if (fb == NULL || !sweet_scan.thread) {
		IOLog("SWEET SCANOUT: %s %d at the scanout's start (1105)\n", what == 0 ? "gate" : "tribuf", v);
		return 0;
	}
	IOLockLock(fb->fLock);
	if (what == 0) {
		sweet_scan.gate = (uint32_t)v;
		sweet_scan_release_locked();    /* 0989: nothing armed survives a change */
		IOLockWakeup(fb->fLock, &sweet_scan, false);
	} else {
		sweet_scan.tribuf = v != 0;
		sweet_scan.pollRel = v == 2;    /* 1109 */
		sweet_scan.gateDepth = 2;
	}
	IOLockWakeup(fb->fLock, &sweet_scan.shownSeq, false);   /* waiters re-check under the new rule */
	IOLockUnlock(fb->fLock);
	if (what == 0) {
		IOLog("SWEET SCANOUT: gate %d (%s)\n", v, v == 0 ? "SwapEnd back pressure" : v == 1 ? "GPU submits wait on the CPU" :
		    v == 2 ? "the CP waits for the latch" : v == 3 ? "per surface: a display submit waits while its own surface is held" :
		    "none: CoreAnimation's ring (tribuf 2) keeps it off held surfaces");
	} else {
		IOLog("SWEET SCANOUT: tribuf %d (SwapWait polls %s, gate %s)\n", v,
		    v == 2 ? "busy until a later swap latched" : v ? "busy until latched" : "done at once for the newest",
		    v ? "K-1 on screen at chain 3" : "K on screen");
	}
	return 0;
}

/* p scanout 0|1 and the boot-arg: frames direct or the normal way. */
static void
sweet_scan_set(AppleCLCD *fb, bool on, const char *why)
{
	if (on && !fb->fHasHwDpu) {
		IOLog("SWEET SCANOUT: no HW display backend: stays off\n");
		return;
	}
	if (on && nami_surface_scan_mode() == 0) {
		IOLog("SWEET SCANOUT: no scanout slots (boot-arg sweetscanout=1 or 2): stays off\n");
		return;
	}
	if (on && !sweet_scan.thread) {
		uint32_t g = 3;         /* 0989 / DSP-02: boot-arg sweetscangate=0..4 (default 3, per-surface gate) */
		PE_parse_boot_argn("sweetscangate", &g, sizeof(g));
		sweet_scan.gate = g <= 4 ? g : 3;
		/* 0996; 1112: tribuf 2 + queue 1 unless boot-arg sweetframeq=0 */
		int tb = sweet_scan_tribuf_default();
		sweet_scan.tribuf = tb != 0;
		sweet_scan.pollRel = tb == 2;
		sweet_scan.queue = (sweet_scan_queue_req >= 0 ? sweet_scan_queue_req : sweet_frameq_boot()) != 0;
		if (sweet_scan_gate_req >= 0) {
			sweet_scan.gate = (uint32_t)sweet_scan_gate_req;        /* 1105: kern.sweet_scangate_mode before the start */
		}
		if (sweet_scan_tribuf_req >= 0) {
			sweet_scan.tribuf = sweet_scan_tribuf_req != 0;         /* 1105: kern.sweet_scangate_tribuf */
			sweet_scan.pollRel = sweet_scan_tribuf_req == 2;        /* 1109 */
		}
		IOLog("SWEET SCANOUT: start: gate %u tribuf %u queue %u (1112: frame queue %s, boot-arg sweetframeq)\n",
		    sweet_scan.gate, sweet_scan.pollRel ? 2 : (sweet_scan.tribuf ? 1 : 0), sweet_scan.queue ? 1 : 0,
		    sweet_frameq_boot() ? "default" : "off");
		sweet_scan.thread = IOCreateThread(sweet_scan_thread, fb) != NULL;
		if (!sweet_scan.thread) {
			IOLog("SWEET SCANOUT: no thread: stays off\n");
			return;
		}
	}
	IOLockLock(fb->fLock);
	sweet_scan.on = on;
	IOLockWakeup(fb->fLock, &sweet_scan, false);
	IOLockWakeup(fb->fLock, &sweet_scan.shownSeq, false);
	IOLockUnlock(fb->fLock);
	if (!on) {
		sweet_scan_leave(fb, "scanout off");
	}
	uint64_t pa = 0;
	uint32_t held = 0;
	for (uint32_t n = 0; n < SWEET_SCAN_SLOTS; n++) {
		NamiSurface *s = (NamiSurface *)nami_surface_scan_copy(n, &pa);
		if (s != NULL) {
			IOLog("SWEET SCANOUT: slot %u PA %#llx: surface %u, display use %d, client use %d\n", n, pa, s->id,
			    (int)s->displayUse, (int)s->clientUse);
			s->release();
			held++;
		}
	}
	IOLog("SWEET SCANOUT: %s (%s), %u slot surfaces\n", on ? "on" : "off", why, held);
}

/*
 * 1264 (kern.sweet_wakefix bit 1): on the vsync tick, klog only. (a) The panel on while iOS's display is off for 3 s:
 * once per such period. (b) 3+ SwapEnds in 1 s while no frame reached the panel (kern.sweet_fb_frames still): one line
 * of the scanout, MDP and queue state per stall (frames moving again re-arms it).
 */
static void
sweet_wk_tick(AppleCLCD *fb, uint64_t now)
{
	static uint64_t fr, frAbs, sw;
	static bool said, saidOff;
	if (!(sweet_wakefix & 2)) {
		return;
	}
	if (fb->fPowerOff) {
		frAbs = 0;
		saidOff = false;
		return;
	}
	bool logOffOn = false;
	uint32_t offMs = 0;
	int offPid = 0;
	sweet_wk_lock_enter();
	if (sweet_wk.ios != 0) {
		saidOff = false;
	} else if (!saidOff && sweet_wk_ms(sweet_wk.iosAbs) >= 3000) {
		saidOff = true;
		sweet_wk.offOn++;
		logOffOn = true;
		offMs = sweet_wk_ms(sweet_wk.iosAbs);
		offPid = sweet_wk.iosPid;
	}
	sweet_wk_lock_exit();
	if (logOffOn) {
		IOLog("SWEET FB: wakefix (1264): panel on while iOS's display is off (%u ms, pid %d): frames stop by design until "
		    "iOS wakes (power key / pa wake); not a display-engine hang\n", offMs, offPid);
	}
	uint64_t f = sweet_fb_frames, s = sweet_fb_swap_count;
	if (frAbs == 0 || f != fr) {
		fr = f;
		frAbs = now;
		sw = s;
		said = false;
		return;
	}
	uint64_t ns;
	absolutetime_to_nanoseconds(now - frAbs, &ns);
	if (said || s - sw < 3 || ns < NSEC_PER_SEC) {
		return;
	}
	said = true;
	sweet_wk_lock_enter();
	sweet_wk.stalls++;
	const char *ios_name = sweet_wk_ios_name_locked();
	sweet_wk_lock_exit();
	bool mdpActive = false, mdpScan = false;
	uint32_t intfFc = 0, ctl0Flush = 0;
	nami_fb_hw_get_diag_state(&mdpActive, &mdpScan, &intfFc, &ctl0Flush);
	IOLog("SWEET FB: wakefix (1264): stall: %llu swaps in %llu ms, no frame shown | scanout on %d geom %d entering %d next %u "
	    "flipping %u laterN %u shown %u last %u slotRun %u | mdp active %d scan %d busy %d | q %u dirty %d req %d | iOS %s | "
	    "intf1 frames %u ctl0 flush %x\n", s - sw, ns / NSEC_PER_MSEC, sweet_scan.on, sweet_scan.geom, sweet_scan.entering,
	    sweet_scan.nextSwap, sweet_scan.flipSwap, sweet_scan.laterN, sweet_scan.shownSwap, sweet_scan.lastSwap,
	    sweet_scan.slotRun, mdpActive, mdpScan, fb->fMdpBusy, fb->fQn, fb->fDirty, fb->fPresentReq,
	    ios_name, intfFc, ctl0Flush);
}

/*
 * Poke commands (bsd/dev/sweet_poke.c "p WORD"):
 *   p fc            INTF1's TE frame counter (and INTF frame counter) twice, 1 s apart: the panel's real rate,
 *                   with the tear-check configuration
 *   p te2 [RISE FALL] DSP-22: the light sensor's window in scan lines (no argument: the normal one)
 *   p dsi HH HH ... DSP-22: one DCS write to the panel (hex bytes, up to 28); diagnosis only
 *   p hz 60|90 [tc] the panel's rate now (DCS 0x53), ticks and SyncRate with it; tc: tear-check line clock too
 *   p mdp ...       0948: display-engine dump and scanout tests (above)
 *   p scanout 0|1   0976: the direct scanout off / on (needs sweetscanout 1|2|3; 1046: 2 by default); no argument: the state
 *   p scanout gate 0|1|2|3 0985: SwapEnd back pressure (0), the swapper's GPU submits wait (1, default), 0989: the
 *                          CP waits for the latch (2; boot-arg sweetscangate); 1105: 3 per surface (kern.sweet_scangate_mode)
 *   p scanout corners 0|1  0986: corner mattes drawn into each direct frame (default off)
 *   p scanout tribuf 0|1   0996: SwapWait polls (0x80000000) answer Busy until latched; gate by chain depth (off)
 *   p vsync [MASK [LEAD_US]] | p vsync refresh [NS]   0995: tick timer options, IOMFBDisplayRefresh (above)
 *   p vsync vrr N [STEP_NS]                         0998: IOMFBDisplayRefresh max = N periods, step (above)
 */
/* nami_prof_cmd via nami_runtime.h */

void
AppleCLCD::fbCmd(const char *s, const char *end)
{
	if (end - s >= 2 && !strncmp(s, "cm", 2) && (end - s == 2 || s[2] == ' ')) {
		sweet_cm_cmd(this, s + 2, end);         /* 1116 */
		return;
	}
	if (end - s >= 3 && !strncmp(s, "te2", 3)) {
		uint32_t v[2] = { 0, 0 }, k = 0;
		for (const char *q = s + 3; q < end && k < 2; k++) {
			while (q < end && (*q < '0' || *q > '9')) {
				q++;
			}
			while (q < end && *q >= '0' && *q <= '9') {
				v[k] = v[k] * 10 + (uint32_t)(*q++ - '0');
			}
		}
		if (v[0] > 0xfff || v[1] > 0xfff) {
			return;
		}
		sweet_te2_rise = v[0];
		sweet_te2_fall = v[1];
		te2Update(fHz);
		IOLog("SWEET FB: te2 window %u..%u%s\n", v[0], v[1], v[1] ? "" : " (normal)");
		return;
	}
	if (end - s >= 4 && !strncmp(s, "dsi ", 4)) {
		uint8_t b[28];
		uint32_t n = 0, d = 0, x = 0;
		for (const char *q = s + 4; q <= end && n < sizeof(b); q++) {
			char c = q < end ? *q : ' ';
			uint32_t h = c >= '0' && c <= '9' ? (uint32_t)(c - '0') : c >= 'a' && c <= 'f' ? (uint32_t)(c - 'a' + 10) :
			    c >= 'A' && c <= 'F' ? (uint32_t)(c - 'A' + 10) : 16u;
			if (h < 16) {
				x = x << 4 | h;
				d++;
			} else if (d) {
				b[n++] = (uint8_t)x;
				d = x = 0;
			}
		}
		bool ok = n != 0 && dsiDcs(b, n);
		IOLog("SWEET FB: dsi %u bytes, %#x..: %s\n", n, n ? b[0] : 0, ok ? "sent" : "NOT SENT");
		return;
	}
	if (end - s >= 7 && !strncmp(s, "scaling", 7)) {
		const char *q = s + 7;
		while (q < end && *q == ' ') {
			q++;
		}
		if (q < end && (*q == '0' || *q == '1')) {
			publishScalingLimits(*q == '1');
		} else {
			IOLog("SWEET FB: IOMFBScalingLimits is %s\n", getProperty("IOMFBScalingLimits") ? "published" : "absent");
		}
		return;
	}
	if (end - s >= 4 && !strncmp(s, "disp", 4)) {
		/*
		 * 0991: p disp: the display power state, for scripts (tools-claude/redfin-fpsbench.sh, pa disp).
		 * 1162: p disp on|off: set it, exactly as IOMobileFramebuffer's RequestPowerChange (selector 12, the power
		 * button / auto-lock path) does, so `pa wake` / `pa sleep` are deterministic instead of toggling the
		 * injected power key. No argument: unchanged read-only print.
		 */
		const char *q = s + 4;
		while (q < end && *q == ' ') {
			q++;
		}
		int want = -1;
		if (end - q >= 2 && !strncmp(q, "on", 2)) {
			want = 0;
		} else if (end - q >= 3 && !strncmp(q, "off", 3)) {
			want = 1;
		}
		if (want >= 0) {
			bool off = want == 1;
			bool needVsync = false;
			bool powerChanged = false;
			bool blanking = off && (nami_rt_param_get(NAMI_RT_FB_SLEEP_BLANK) & 1);
			if (blanking) {
				sleepBlank(true);
				sleepBlankWaitOff();
			}
			(void)nami_rt_param_set(NAMI_RT_DISPLAY_OFF, off ? 1u : 0u);
			__asm__ volatile("dsb ishst" ::: "memory");
			IOLockLock(fLock);
			if (off != fPowerOff) {
				powerChanged = true;
				fPowerOff = off;
				fFadeStep = blanking ? 7 : 0;
				if (off) {
					fDirty = false;
					fPendingValid = false;
					if (fSwapQ && fQn != 0) {
						fQn = 0;
						IOLockWakeup(fLock, &fQn, true);
					}
				} else {
					fDirty = fPendingValid;
					needVsync = fVsyncPaused;
					fVsyncPaused = false;
					if (sweet_cm_st.touched) {
						sweet_cm_kick_locked(this);     /* 1116: PCC again, in case the display power lost it */
					}
				}
			}
			IOLockUnlock(fLock);
			if (needVsync) {
				resumeVsync();
			}
			vidleKick();    /* 1310: off needs its fade ticks; on its redraw */
			nami_fb_hw_notify_display_changed();
			nami_sensors_wake();
			if (powerChanged) {
				sweet_hid_touch_set_ready(!off);
			}
			(void)nami_pm_event(NAMI_PM_NOTIFY_DISPLAY, off ? 1 : 0);
			if (off) {
				if (blanking && fPixels != 0) {
					bzero((void *)fPixels, (size_t)fRowBytes * fHeight);
					__asm__ volatile("dsb sy" ::: "memory");
				}
				if (sweet_scan_live()) {
					if (blanking) {
						nami_fb_hw_panel_reset_front();
					}
					sweet_scan_leave(this, "display off");
				} else if (blanking) {
					fbgpu_show_front(false);
				}
			}
			IOLog("SWEET FB: display %s (p disp set)\n", off ? "off" : "on");
			if (blanking) {
				sleepBlankAllowSlpIn();
			} else {
				sleepBlank(off, false); /* 1186: p disp on unblanks without waiting for iOS swap */
			}
			if (!off) {
				sweet_wk_forced(this);  /* 1264 */
			}
			return;
		}
		sweet_wk_lock_enter();
		const char *ios_name = sweet_wk_ios_name_locked();
		uint32_t ios_s = sweet_wk.ios < 0 ? 0 : sweet_wk_ms(sweet_wk.iosAbs) / 1000;
		sweet_wk_lock_exit();
		IOLog("SWEET FB: display %s (p disp; scanout %s; iOS %s %u s)\n", fPowerOff ? "off" : "on",
		    sweet_scan_live() ? "direct" : "panel buffer", ios_name, ios_s);       /* 1264 */
		return;
	}
	if (end - s >= 5 && !strncmp(s, "phase", 5)) {
		/*
		 * 0991: p phase NAME: the FB, SCANOUT and GPU stats lines of the phase that ends now (when it had frames),
		 * their windows restart, then "SWEET PHASE: NAME" (and a profiler mark). Every stats line between two
		 * PHASE lines covers only that phase (tools-claude/fps-parse.py).
		 */
		const char *q = s + 5;
		while (q < end && *q == ' ') {
			q++;
		}
		uint64_t now = mach_absolute_time();
		IOLockLock(fLock);
		fStWin = 1;
		IOLockUnlock(fLock);
		statLine(now);
		IOLockLock(fLock);
		if (sweet_scan.on) {
			sweet_scan.stWin = 1;
			sweet_scan_stats_locked(now);
		}
		sweet_scan.stWin = now;
		IOLockUnlock(fLock);
		fbgpu_stats_publish();
		IOLog("SWEET PHASE: %.*s\n", (int)(end - q > 60 ? 60 : end - q), q);
		char mk[72];
		snprintf(mk, sizeof(mk), "prof mark %.*s", (int)(end - q > 56 ? 56 : end - q), q);
		nami_prof_cmd(mk, mk + strlen(mk));
		return;
	}
	if (end - s >= 8 && !strncmp(s, "swapdone", 8)) {
		/* 0987: p swapdone [MASK | trace]: 1 swap-complete tick, 2 trace (trace = re-arm with 2 set); no argument: state */
		const char *q = s + 8;
		while (q < end && *q == ' ') {
			q++;
		}
		IOLockLock(fLock);
		if (end - q >= 5 && !strncmp(q, "trace", 5)) {
			sweet_swapdone |= SWEET_SWAPDONE_TRACE;
			sweet_st_n = 0;
		} else if (q < end && *q >= '0' && *q <= '9') {
			uint32_t v = 0;
			while (q < end && *q >= '0' && *q <= '9') {
				v = v * 10 + (uint32_t)(*q++ - '0');
			}
			if ((v & SWEET_SWAPDONE_TRACE) && !(sweet_swapdone & SWEET_SWAPDONE_TRACE)) {
				sweet_st_n = 0;
			}
			sweet_swapdone = v;
		}
		uint32_t ev = sweet_swapdone_events, tk = sweet_swapdone_ticks, cl = sweet_swapdone_close;
		sweet_swapdone_events = sweet_swapdone_ticks = sweet_swapdone_close = 0;
		IOLockUnlock(fLock);
		IOLog("SWEET FB: swapdone now %#x (1 tick at swap done, 2 trace %d/%u); since last: swap done %u, ticks %u, "
		    "within MIN %u\n", sweet_swapdone, (int)sweet_st_n, SWEET_ST_N, ev, tk, cl);
		return;
	}
	if (end - s >= 2 && s[0] == 'f' && s[1] == 'c') {
		nami_fb_hw_fc_diag_log(fHz);
		return;
	}
	if (end - s >= 2 && s[0] == 'h' && s[1] == 'z') {
		const char *q = s + 2;
		uint32_t hz = 0;
		while (q < end && *q == ' ') {
			q++;
		}
		while (q < end && *q >= '0' && *q <= '9') {
			hz = hz * 10 + (uint32_t)(*q++ - '0');
		}
		while (q < end && *q == ' ') {
			q++;
		}
		bool tc = end - q >= 2 && q[0] == 't' && q[1] == 'c';
		bool ok = setHz(hz, tc);
		IOLog("SWEET FB: hz %u%s -> %s (panel %u Hz)\n", hz, tc ? " tc" : "", ok ? "ok" : "FAILED", fHz);
		return;
	}
	if (end - s >= 3 && s[0] == 'f' && s[1] == 'b' && s[2] == 'x') {
		/* 0946: p fbx HEX: bits 0x2, 0x4 and 0x8 live (0x1 is published at boot) */
		const char *q = s + 3;
		uint32_t v = 0;
		while (q < end && *q == ' ') {
			q++;
		}
		if (end - q >= 2 && q[0] == '0' && (q[1] == 'x' || q[1] == 'X')) {
			q += 2;
		}
		for (; q < end; q++) {
			char c = *q;
			uint32_t d = c >= '0' && c <= '9' ? (uint32_t)(c - '0') : c >= 'a' && c <= 'f' ? (uint32_t)(c - 'a' + 10) :
			    c >= 'A' && c <= 'F' ? (uint32_t)(c - 'A' + 10) : 16;
			if (d == 16) {
				break;
			}
			v = v * 16 + d;
		}
		const uint32_t live = SWEET_FBX_NOCLEAN | SWEET_FBX_SWAPQ | SWEET_FBX_CPUPRESENT;
		IOLockLock(fLock);
		sweet_fbx = (sweet_fbx & ~live) | (v & live);
		bool q4 = fQ != NULL && fPresentThread && (sweet_fbx & SWEET_FBX_SWAPQ);
		if (fSwapQ && !q4 && fQn != 0) {
			/* queue off: its newest frame is fPending already; show that the old way */
			fDirty = true;
		}
		if (!q4) {
			fQn = 0;
			IOLockWakeup(fLock, &fQn, true);
		}
		fSwapQ = q4;
		fPresentReq = true;     /* the present thread (re)binds itself */
		IOLockWakeup(fLock, &fPresentReq, true);
		IOLockUnlock(fLock);
		vidleKick();            /* 1310 */
		IOLog("SWEET FB: fbx now %#x (swap queue %s)\n", sweet_fbx, q4 ? "on" : "off");
		return;
	}
	if (end - s >= 3 && s[0] == 'm' && s[1] == 'd' && s[2] == 'p') {
		mdpCmd(s + 3, end);     /* 0948 */
		return;
	}
	if (end - s >= 5 && !strncmp(s, "vsync", 5)) {
		vsyncCmd(s + 5, end);   /* 0995 */
		return;
	}
	if (end - s >= 4 && !strncmp(s, "pace", 4)) {
		/* 0977: p pace N (0 = as before, 1 = ticks held for the SwapEnd of a frame in flight); 0983: p pace N [MIN_US] */
		const char *q = s + 4;
		uint32_t v = 0, min = 0;
		while (q < end && *q == ' ') {
			q++;
		}
		while (q < end && *q >= '0' && *q <= '9') {
			v = v * 10 + (uint32_t)(*q++ - '0');
		}
		while (q < end && *q == ' ') {
			q++;
		}
		while (q < end && *q >= '0' && *q <= '9') {
			min = min * 10 + (uint32_t)(*q++ - '0');
		}
		IOLockLock(fLock);
		sweet_pace = v;
		if (min != 0) {
			sweet_pace_min = min;
		}
		fPaceArmed = false;     /* a pending mode-3 timer finds nothing to do */
		bool owed = fPaceOwed;
		fPaceOwed = false;
		fPaceSwapped = false;
		if (owed) {
			sendVsync(fPaceOwedCount, mach_absolute_time());       /* nothing stays held */
		}
		IOLockUnlock(fLock);
		IOLog("SWEET FB: pace now %u min %u us\n", sweet_pace, sweet_pace_min);
		return;
	}
	if (end - s >= 6 && !strncmp(s, "canvas", 6)) {
		/* DSP-09 C: p canvas [320|360|375|390 | W H] (dynamic logical canvas / Display Zoom via DS0/DS1) */
		const char *q = s + 6;
		uint32_t a = 0, b = 0;
		while (q < end && *q == ' ') {
			q++;
		}
		while (q < end && *q >= '0' && *q <= '9') {
			a = a * 10u + (uint32_t)(*q++ - '0');
		}
		while (q < end && *q == ' ') {
			q++;
		}
		while (q < end && *q >= '0' && *q <= '9') {
			b = b * 10u + (uint32_t)(*q++ - '0');
		}
		if (a == 0) {
			IOLog("SWEET FB: canvas %ux%u (%u ppi, ds=%u lm_half=%u, panel %ux%u); presets: 320(960x2080) 360(1080x2340) 375(1125x2436) 390(1170x2532)\n",
			    fLogicalW, fLogicalH, fDotPitch, nami_fb_hw_ds_active() ? 1u : 0u, nami_fb_hw_get_lm_half(), fWidth, fHeight);
			return;
		}
		uint32_t w = a, h = b;
		if (b == 0) {
			if (a == 360u) {
				w = fWidth; h = fHeight;
			} else if (a == 375u) {
				w = 1125u; h = 2436u;
			} else if (a == 390u) {
				w = 1170u; h = 2532u;
			} else if (a == 320u) {
				w = 960u; h = 2080u;
			} else {
				IOLog("SWEET FB: unknown canvas preset %u (use 320|360|375|390 or W H)\n", a);
				return;
			}
		}
		(void)applyCanvasSize(w, h, "p canvas");
		return;
	}
	if (end - s >= 7 && !strncmp(s, "scanout", 7)) {
		/* 0976: p scanout 0|1 */
		const char *q = s + 7;
		while (q < end && *q == ' ') {
			q++;
		}
		if (end - q >= 7 && !strncmp(q, "corners", 7)) {
			/* 0986 / DSP-09 A: p scanout corners 0|1 (DMA2 SmartDMA hardware corners on UBWC/linear/NV12) */
			const char *v = q + 7;
			while (v < end && *v == ' ') {
				v++;
			}
			bool en = v < end && *v == '1';
			if (en) {
				bool ds_on = nami_fb_hw_ds_active();
				uint32_t fw = ds_on ? fLogicalW : fWidth;
				uint32_t fh = ds_on ? fLogicalH : fHeight;
				(void)sweet_hw_corners_build(this, fw, fh);
			}
			IOLockLock(fLock);
			sweet_scan.corners = en;
			IOLockUnlock(fLock);
			IOLog("SWEET SCANOUT: corners %s (radius %u, %u rows, hw-dma2 %s)\n", sweet_scan.corners ? "on" : "off",
			    fCornerRadius, fCornerExt, sweet_hw_corners.ready ? "ready" : "off");
		} else if (end - q >= 4 && !strncmp(q, "gate", 4)) {
			/* 0985: p scanout gate 0|1; 0989: 2 */
			const char *v = q + 4;
			while (v < end && *v == ' ') {
				v++;
			}
			(void)sweet_scan_gate_put(0, v < end && *v >= '0' && *v <= '4' ? *v - '0' : 1);   /* 1105: 3; 1109: 4 */
		} else if (end - q >= 6 && !strncmp(q, "tribuf", 6)) {
			/* 0996: p scanout tribuf 0|1 */
			const char *v = q + 6;
			while (v < end && *v == ' ') {
				v++;
			}
			(void)sweet_scan_gate_put(1, v < end && (*v == '1' || *v == '2') ? *v - '0' : 0);  /* 1105; 1109: 2 */
		} else if (q < end && (*q == '0' || *q == '1')) {
			if (sweet_scan_auto_armed) {
				sweet_scan_auto_armed = false;  /* 1046: the poke decides from now on */
				IOLog("SWEET SCANOUT: auto disarmed (p scanout %c)\n", *q);
			}
			sweet_scan_set(this, *q == '1', "p scanout");
		} else {
			sweet_scan_set(this, sweet_scan.on, "p scanout (state)");
		}
		return;
	}
	IOLog("SWEET FB: poke p: fc | hz HZ [tc] | fbx HEX | mdp dump|smmu|test|scale|ca|restore | scanout 0|1 | pace N [MIN_US] | cm ...\n");
}

extern "C" void sweet_fb_cmd(const char *s, const char *end);
/* nami_bio_kbackend_ctl via nami_runtime.h */
void
sweet_fb_cmd(const char *s, const char *end)
{
	if (sweet_fb_instance == NULL) {
		IOLog("SWEET FB: no framebuffer for p %.8s\n", s);
		return;
	}
	sweet_fb_instance->fbCmd(s, end);
}

/*
 * 1126: kern.sweet_swapdone / kern.sweet_pace / kern.sweet_pace_min (bsd/dev/sweet_gpu.c) read the 0984/0987
 * variables here and write them through fbCmd, the same code path as p swapdone N / p pace N [MIN_US] (so a pace
 * change drops a pending mode-3 timer and releases an owed tick exactly as the poke does). Before the framebuffer
 * has started (no instance) the variables are only stored; start() logs and uses them as for the boot-args.
 *   k 0 swapdone, 1 pace (mode), 2 pace_min (us)
 */
extern "C" uint32_t sweet_fb_knob_get(int k);
uint32_t
sweet_fb_knob_get(int k)
{
	return k == 0 ? sweet_swapdone : k == 1 ? sweet_pace : sweet_pace_min;
}

extern "C" void sweet_fb_knob_set(int k, uint32_t v);
void
sweet_fb_knob_set(int k, uint32_t v)
{
	char cmd[40];
	if (k == 0) {
		snprintf(cmd, sizeof(cmd), "swapdone %u", v);
	} else if (k == 1) {
		snprintf(cmd, sizeof(cmd), "pace %u", v);       /* no MIN: the poke keeps sweet_pace_min */
	} else {
		snprintf(cmd, sizeof(cmd), "pace %u %u", sweet_pace, v);
	}
	if (sweet_fb_instance == NULL) {
		if (k == 0) {
			sweet_swapdone = v;
		} else if (k == 1) {
			sweet_pace = v;
		} else {
			sweet_pace_min = v;
		}
		IOLog("SWEET FB: 1126 sysctl %s (no framebuffer yet: stored)\n", cmd);
		return;
	}
	IOLog("SWEET FB: 1126 sysctl -> p %s\n", cmd);
	sweet_fb_instance->fbCmd(cmd, cmd + strlen(cmd));
}

/*
 * ---- 0944 (sweetfbx & 4): present at SwapEnd, ticks on the TE ----
 *
 * SwapEnd queues the frame (two at most) and wakes the present thread, which blits it at once instead of on the
 * next tick (where it waited up to a period and then queued behind backboardd's next GPU job). A third SwapEnd is
 * held until the oldest frame has gone to the GPU (at most 50 ms, then it replaces the newest waiting frame):
 * back-pressure, as upstream hackios MiniIOMobileFramebuffer. A present put off because the GPU still has the
 * one before last is tried again every 1 ms; a newer frame waiting replaces it. With the fLock.
 */
bool
AppleCLCD::queueSwap(const uint8_t *rec, uint64_t now)
{
	if (fPowerOff) {
		fQn = 0;                /* off: the latest frame for when it comes back on (fPending) */
		IOLockWakeup(fLock, &fQn, true);
		return false;
	}
	if (fQn >= 2) {
		uint64_t dl;
		clock_interval_to_deadline(50, kMillisecondScale, &dl);
		while (fQn >= 2 && !fPowerOff &&
		    IOLockSleepDeadline(fLock, &fQn, dl, THREAD_UNINT) != THREAD_TIMED_OUT) {
		}
	}
	uint32_t slot;
	if (fQn >= 2) {
		slot = (fQHead + 1) % 2;        /* still full: the newest waiting frame is never shown */
		fStDropped++;
	} else {
		slot = (fQHead + fQn) % 2;
		fQn++;
	}
	memcpy(fQ + slot * SWEET_FB_SWAP_REC_SIZE, rec, SWEET_FB_SWAP_REC_SIZE);
	fQAbs[slot] = now;
	memcpy(fPending, rec, SWEET_FB_SWAP_REC_SIZE);  /* the latest, for a redraw */
	fPendingAbs = now;
	IOLockWakeup(fLock, &fPresentReq, true);
	return true;
}

/*
 * ---- 0946 (sweetfbx & 8): the CPU puts each frame on the panel ----
 *
 * The GPU's present blit was queued within ~50 us of SwapEnd but landed 23-28 ms later, behind backboardd's next
 * frame on the one ring (no second ring or preemption in sweet_a6xx.c). Here the present thread scales the frame
 * itself, with the GPU path's geometry (fit, centred; 1125x2436 -> 1080x2339), nearest sample, through the corner
 * mattes (copyRow): the source's cache lines are cleaned+invalidated first (the GPU wrote it), the panel mapping
 * is write-combined. With sweetfbflip=1 it draws into the buffer not on screen and flips (latched at the next
 * frame start, no tearing); else into the scanned one. Not exactly one full-frame BGRA layer: the GPU / old CPU
 * path as before.
 */
/*
 * 0978: the source frame through a cacheable kernel mapping. NamiSurface::kernelAddress() maps a surface that is
 * not a kernel buffer (CA's, every other one on r36a) write-combined, i.e. uncached: the scaled copy read it at
 * 41 ms a frame against 4.3 ms for the cacheable one. Kept for the last 4 surfaces' memory (the map holds it);
 * the copy cleans+invalidates the lines first, as before.
 */
uintptr_t
AppleCLCD::cpuSource(NamiSurface *s)
{
	if (OSDynamicCast(IOBufferMemoryDescriptor, s->memory) != NULL) {
		return nami_surface_kernel_address(s);      /* already a cacheable kernel buffer */
	}
	for (uint32_t i = 0; i < 4; i++) {
		if (fCpuSrc[i].md == s->memory && fCpuSrc[i].map != NULL) {
			return (uintptr_t)fCpuSrc[i].map->getVirtualAddress();
		}
	}
	IOMemoryMap *map = s->memory->map(kIOMapCopybackCache);
	if (map == NULL) {
		return nami_surface_kernel_address(s);
	}
	uint32_t k = fCpuSrcNext;
	fCpuSrcNext = (k + 1) % 4;
	OSSafeReleaseNULL(fCpuSrc[k].map);
	fCpuSrc[k].md = s->memory;
	fCpuSrc[k].map = map;
	static uint32_t logs;
	if (logs < 4) {
		logs++;
		IOLog("SWEET FB: CPU present: surface %u mapped cacheable for the copy\n", s->id);
	}
	return (uintptr_t)map->getVirtualAddress();
}

uintptr_t
AppleCLCD::cpuBuffer(uint64_t pa)
{
	if (pa == fPhys) {
		return fPixels;
	}
	for (uint32_t i = 0; i < 2; i++) {
		if (fCpuMap[i] != NULL && fCpuPa[i] == pa) {
			return (uintptr_t)fCpuMap[i]->getVirtualAddress();
		}
	}
	for (uint32_t i = 0; i < 2; i++) {
		if (fCpuMap[i] == NULL) {
			uint32_t rowBytes = gpuRowBytes();
			if (fRowBytes > rowBytes) {
				rowBytes = fRowBytes;
			}
			uint64_t len = round_page((uint64_t)rowBytes * fHeight);
			IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(pa, len, kIODirectionInOut);
			fCpuMap[i] = md != NULL ? md->map(kIOMapWriteCombineCache) : NULL;
			OSSafeReleaseNULL(md);
			if (fCpuMap[i] == NULL) {
				return 0;
			}
			fCpuPa[i] = pa;
			bzero((void *)fCpuMap[i]->getVirtualAddress(), (size_t)len);    /* not on screen yet */
			IOLog("SWEET FB: CPU present: panel buffer %#llx mapped\n", pa);
			return (uintptr_t)fCpuMap[i]->getVirtualAddress();
		}
	}
	return 0;
}

/* DSP-07 B.2 / DSP-09 B: integer NV12/P010 -> BGRA row converter matching VIG_CSC_10 (0=BT.601, 1=BT.709, 2=BT.2020) */
static inline uint32_t
sweet_clamp8(int32_t v)
{
	return v < 0 ? 0u : (v > 255 ? 255u : (uint32_t)v);
}

static void
sweet_yuv_row_to_bgra(const uint8_t *yrow, const uint8_t *uvrow, const uint32_t *xmap,
    uint32_t *dst, uint32_t dw, bool full, uint8_t csc_std, bool is_p010)
{
	const int32_t cy_m = full ? 256 : 298;
	const int32_t y_off = full ? 0 : 16;
	const int32_t rv = csc_std == 2u ? (full ? 377 : 430) : (csc_std == 1u ? (full ? 403 : 459) : (full ? 359 : 409));
	const int32_t gu = csc_std == 2u ? (full ? 42 : 48) : (csc_std == 1u ? (full ? 48 : 55) : (full ? 88 : 100));
	const int32_t gv = csc_std == 2u ? (full ? 146 : 166) : (csc_std == 1u ? (full ? 120 : 136) : (full ? 183 : 208));
	const int32_t bu = csc_std == 2u ? (full ? 482 : 548) : (csc_std == 1u ? (full ? 475 : 541) : (full ? 454 : 516));
	if (is_p010) {
		const uint16_t *y16 = (const uint16_t *)yrow;
		const uint16_t *uv16 = (const uint16_t *)uvrow;
		for (uint32_t i = 0; i < dw; i++) {
			uint32_t sx = xmap[i];
			int32_t y = ((int32_t)(y16[sx] >> 8) - y_off) * cy_m + 128;
			uint32_t uvx = sx & ~1u;
			int32_t u = (int32_t)(uv16[uvx] >> 8) - 128;
			int32_t v = (int32_t)(uv16[uvx + 1u] >> 8) - 128;
			uint32_t r = sweet_clamp8((y + rv * v) >> 8);
			uint32_t g = sweet_clamp8((y - gu * u - gv * v) >> 8);
			uint32_t b = sweet_clamp8((y + bu * u) >> 8);
			dst[i] = 0xff000000u | (r << 16) | (g << 8) | b;
		}
		return;
	}
	for (uint32_t i = 0; i < dw; i++) {
		uint32_t sx = xmap[i];
		int32_t y = ((int32_t)yrow[sx] - y_off) * cy_m + 128;
		uint32_t uvx = sx & ~1u;
		int32_t u = (int32_t)uvrow[uvx] - 128;
		int32_t v = (int32_t)uvrow[uvx + 1u] - 128;
		uint32_t r = sweet_clamp8((y + rv * v) >> 8);
		uint32_t g = sweet_clamp8((y - gu * u - gv * v) >> 8);
		uint32_t b = sweet_clamp8((y + bu * u) >> 8);
		dst[i] = 0xff000000u | (r << 16) | (g << 8) | b;
	}
}

/* DSP-13: integer 'w30r' (BGR10_XR: [9:0]=B [19:10]=G [29:20]=R, 0.0=384 1.0=894) -> BGRA8 row converter */
static inline uint8_t
sweet_xr10_to_u8(uint32_t c)
{
	if (c <= 384u) {
		return 0u;
	}
	if (c >= 894u) {
		return 255u;
	}
	return (uint8_t)((c - 384u + 1u) >> 1);
}

static void
sweet_w30r_row_to_bgra(const uint32_t *srow, const uint32_t *xmap, uint32_t *dst, uint32_t dw)
{
	for (uint32_t i = 0; i < dw; i++) {
		uint32_t p = srow[xmap[i]];
		uint32_t b = sweet_xr10_to_u8(p & 0x3ffu);
		uint32_t g = sweet_xr10_to_u8((p >> 10) & 0x3ffu);
		uint32_t r = sweet_xr10_to_u8((p >> 20) & 0x3ffu);
		dst[i] = 0xff000000u | (r << 16) | (g << 8) | b;
	}
}

bool
AppleCLCD::presentCPU(const uint8_t *rec)
{
	static uint32_t why_logged, logs;
	uint32_t mask = sweet_swap_mask(rec), layer = 0, why = 0;
	bool isYuv = false, isP010 = false, isW30r = false, yuvFull = false;
	uint8_t yuvStd = 1u;
	NamiSurface *s = NULL;
	uintptr_t src = 0;
	if (mask == 0 || (mask & (mask - 1))) {
		why = 1;
	} else {
		while (!(mask & (1u << layer))) {
			layer++;
		}
		uint32_t id = layer < SWEET_FB_LAYERS ? get32(rec, 0x54 + 4 * layer) : 0;
		s = id ? (NamiSurface *)nami_surface_retain_by_id(id) : NULL;
		if (s == NULL || s == fSurface || s->memory == NULL) {
			why = 2;
		} else if (sweet_is_yuv420_fmt(s->pixelFormat) &&
		    s->planeCount >= 2 && s->ubwcLive == 0 && s->width >= 2 && s->height >= 2 &&
		    s->planes[0].bytesPerRow >= (sweet_is_p010_fmt(s->pixelFormat) ? s->width * 2u : s->width) &&
		    s->planes[1].bytesPerRow >= (sweet_is_p010_fmt(s->pixelFormat) ? ((s->width + 1u) & ~1u) * 2u : (s->width & ~1u)) &&
		    (uint64_t)s->planes[0].offset + (uint64_t)s->planes[0].bytesPerRow * s->planes[0].height <= s->memory->getLength() &&
		    (uint64_t)s->planes[1].offset + (uint64_t)s->planes[1].bytesPerRow * s->planes[1].height <= s->memory->getLength()) {
			isYuv = true;
			isP010 = sweet_is_p010_fmt(s->pixelFormat);
			sweet_yuv_pick_csc(s, &yuvFull, &yuvStd);
			if ((src = cpuSource(s)) == 0) {
				why = 4;
			}
		} else if ((s->pixelFormat != SWEET_FB_FORMAT_BGRA && !sweet_is_w30r_fmt(s->pixelFormat)) ||
		    s->ubwcLive != 0 || s->elementWidth != 1 || s->elementHeight != 1 ||
		    s->width == 0 || s->height == 0 || s->bytesPerRow < s->width * 4 ||
		    (uint64_t)s->offset + (uint64_t)s->bytesPerRow * s->height > s->memory->getLength()) {
			why = 3;
		} else if ((src = cpuSource(s)) == 0) {
			why = 4;
		} else {
			isW30r = sweet_is_w30r_fmt(s->pixelFormat);
		}
	}
	if (why == 0 && fCpuRow == NULL) {
		fCpuRow = (uint32_t *)IOMallocZeroData((vm_size_t)fWidth * 4);
		fCpuX = (uint32_t *)IOMallocZeroData((vm_size_t)fWidth * 4);
		why = fCpuRow == NULL || fCpuX == NULL ? 5 : 0;
	}
	if (why != 0) {
		if (!(why_logged & (1u << why))) {
			why_logged |= 1u << why;
			IOLog("SWEET FB: CPU present: not this frame (reason %u), the other paths\n", why);
		}
		OSSafeReleaseNULL(s);
		return false;
	}
	uint32_t w = s->width, h = s->height, pitch = s->bytesPerRow, pw = fWidth, ph = fHeight, dw, dh;
	if ((uint64_t)w * ph <= (uint64_t)pw * h) {
		dh = ph;
		dw = (uint32_t)(((uint64_t)w * ph + h / 2) / h);
	} else {
		dw = pw;
		dh = (uint32_t)(((uint64_t)h * pw + w / 2) / w);
	}
	dw = dw > pw ? pw : dw ? dw : 1;
	dh = dh > ph ? ph : dh ? dh : 1;
	dh = ph - dh <= 2 ? ph : dh;    /* 0947: as the GPU fit, the whole panel within 2 px */
	dw = pw - dw <= 2 ? pw : dw;
	uint32_t dx = (pw - dw) / 2, dy = (ph - dh) / 2;
	uint64_t key = (uint64_t)w << 32 | (uint64_t)dw << 16 | dx;
	if (key != fCpuXKey) {
		bzero(fCpuRow, (size_t)pw * 4);
		for (uint32_t i = 0; i < dw; i++) {
			fCpuX[i] = (uint32_t)(((2ULL * i + 1) * w) / (2ULL * dw));
		}
		fCpuXKey = key;
	}
	nami_cpufreq_boost(2);          /* 0970: the copy on a boosted core */
	uint64_t pa = 0;
	if (fbgpu_cpu_target(&pa, fPhys) == 1) {
		fPresentBusy = true;    /* the last flip has not latched: again soon */
		s->release();
		return true;
	}
	uintptr_t dst = cpuBuffer(pa);
	if (dst == 0) {
		s->release();
		return false;
	}
	/*
	 * 0949: the frame is read only once the GPU has drawn it. Copied at SwapEnd it was still being rendered
	 * (cleared, then filled bin by bin): black regions with a stepped edge where the GPU had got to. The fence
	 * submitted at this frame's SwapEnd (unknown: the latest), at most 50 ms.
	 */
	uint32_t fence = 0;
	IOLockLock(fLock);
	for (uint32_t i = 0; i < 4; i++) {
		if (fSwapFence[i].abs == fPresentingAbs && fPresentingAbs != 0) {
			fence = fSwapFence[i].fence;
		}
	}
	IOLockUnlock(fLock);
	if (fence == 0) {
		fence = fbgpu_last_fence(-1);
	}
	uint64_t w0 = mach_absolute_time();
	bool late = fbgpu_wait_fence_soft(fence, 50) != 0;
	uint64_t t0 = mach_absolute_time();
	IOLockLock(fLock);
	fStWaitAbs += t0 - w0;
	fStWaitN++;
	fStWaitLate += late;
	IOLockUnlock(fLock);
	const uint8_t *base = (const uint8_t *)src + s->offset;
	if (isYuv) {
		const uint8_t *ybase = (const uint8_t *)src + s->planes[0].offset;
		const uint8_t *uvbase = (const uint8_t *)src + s->planes[1].offset;
		uint32_t yst = s->planes[0].bytesPerRow, uvst = s->planes[1].bytesPerRow;
		flush_dcache64((addr64_t)(uintptr_t)ybase, (unsigned)((uint64_t)yst * s->planes[0].height), FALSE);
		flush_dcache64((addr64_t)(uintptr_t)uvbase, (unsigned)((uint64_t)uvst * s->planes[1].height), FALSE);
		fCpuDst = dst;
		for (uint32_t y = 0; y < ph; y++) {
			if (y < dy || y >= dy + dh) {
				bzero((void *)(dst + (uint64_t)y * fRowBytes), (size_t)pw * 4);
				continue;
			}
			uint32_t sy = (uint32_t)(((2ULL * (y - dy) + 1) * h) / (2ULL * dh));
			if (sy >= h) {
				sy = h - 1u;
			}
			sweet_yuv_row_to_bgra(ybase + (uint64_t)sy * yst, uvbase + (uint64_t)(sy >> 1) * uvst,
			    fCpuX, fCpuRow + dx, dw, yuvFull, yuvStd, isP010);
			copyRow(0, y, fCpuRow, pw);
		}
	} else {
		flush_dcache64((addr64_t)(uintptr_t)base, (unsigned)((uint64_t)pitch * h), FALSE);
		fCpuDst = dst;
		for (uint32_t y = 0; y < ph; y++) {
			if (y < dy || y >= dy + dh) {
				bzero((void *)(dst + (uint64_t)y * fRowBytes), (size_t)pw * 4);
				continue;
			}
			const uint32_t *srow = (const uint32_t *)(base + (uint64_t)(((2ULL * (y - dy) + 1) * h) / (2ULL * dh)) * pitch);
			uint32_t *row = fCpuRow + dx;
			if (isW30r) {
				sweet_w30r_row_to_bgra(srow, fCpuX, row, dw);
			} else {
				for (uint32_t i = 0; i < dw; i++) {
					row[i] = srow[fCpuX[i]];
				}
			}
			copyRow(0, y, fCpuRow, pw);
		}
	}
	fCpuDst = 0;
	__asm__ volatile ("dsb sy" ::: "memory");
	fbgpu_cpu_show();
	uint64_t t1 = mach_absolute_time();
	IOLockLock(fLock);
	fStCpuAbs += t1 - t0;
	fStCpuN++;
	if (fPresentingAbs != 0 && t1 > fPresentingAbs) {
		fStVisAbs += t1 - fPresentingAbs;
		fStVisN++;
	}
	IOLockUnlock(fLock);
	(void)nami_rt_param_set(NAMI_RT_DISPLAY_FIT_X, (uint32_t)(int)dx);
	(void)nami_rt_param_set(NAMI_RT_DISPLAY_FIT_Y, (uint32_t)(int)dy);
	(void)nami_rt_param_set(NAMI_RT_DISPLAY_FIT_W, (uint32_t)(int)dw);
	(void)nami_rt_param_set(NAMI_RT_DISPLAY_FIT_H, (uint32_t)(int)dh);
	if (logs < 3) {
		uint64_t ns;
		absolutetime_to_nanoseconds(t1 - t0, &ns);
		logs++;
		IOLog("SWEET FB: CPU present: surface %u %ux%u pitch %u -> %ux%u at %u,%u into %#llx in %llu us\n", s->id, w, h,
		    pitch, dw, dh, dx, dy, pa, ns / 1000);
	}
	s->release();
	return true;
}

/*
 * 0946: ticks on INTF1's frame counter (0x0ac; it counts at the panel's rate, 89.9 Hz at 90, where the tear
 * check's counter reads 0). It gives no position inside a frame, so its edge is found by polling it every 20 us:
 * at the first tick (up to 1.5 periods), then every 32 ticks from a tick put 0.3 ms before the predicted edge.
 * Between, ticks go 0.5 ms after the predicted edges, with the period measured between two edges. Three edges
 * not found: free-running ticks.
 */
/*
 * 0995 / DSP-02 / DSP-07: smooth >=16-frame chords with 7/8 EWMA to filter IODelay(20) jitter, and republish
 * TimingElements/IOMFBDisplayRefresh when the warm panel drifts > 0.025 % (~2.8 us) from fRefreshNs (10 s cooldown).
 * p: the chord's period (abs units), frames: its length, t: its end.
 */
void
AppleCLCD::refreshFromPeriod(uint64_t p, uint32_t frames, uint64_t t)
{
	if (sweet_fb_refresh != 1) {
		return;
	}
	uint64_t ns;
	absolutetime_to_nanoseconds(p, &ns);
	uint64_t smooth = __atomic_load_n(&fFcSmoothNs, __ATOMIC_RELAXED);
	if (frames >= 16) {
		smooth = smooth ? (smooth * 7 + ns + 4) / 8 : ns;
		__atomic_store_n(&fFcSmoothNs, smooth, __ATOMIC_RELAXED);
	}
	uint64_t curNs = smooth ? smooth : ns;
	uint64_t diffNs = curNs > fRefreshNs ? curNs - fRefreshNs : fRefreshNs - curNs;
	uint64_t coolAbs = 0;
	nanoseconds_to_absolutetime(10ULL * NSEC_PER_SEC, &coolAbs);
	if (fRefreshNs == 0 ||
	    (frames >= 16 && diffNs * 4000 > fRefreshNs &&
	    (fRefreshPubAbs == 0 || t - fRefreshPubAbs >= coolAbs))) {
		fRefreshPubAbs = t;
		if (sweet_fbx & SWEET_FBX_MODES) {
			publishModes();
		}
		publishRefresh(curNs);
	}
}

/*
 * DSP-08: in an IRQ tick, instead of the retired phaseTick (whose every-32nd-tick calibration IODelay-polled for the next
 * INTF_FRAME_COUNT edge: at the IRQ's phase that held the tick ~9.6 ms, a lost tick a second on r27-140): the panel
 * period from the IRQ edges themselves, a >= 32-frame chord of interrupt timestamps over INTF_FRAME_COUNT, into the
 * same fFcPeriod / EWMA / republish as the polled one. Chords over 256 frames (a masked display-off gap, where
 * mach_absolute_time may also have paused across AP sleep, display L7) only re-anchor.
 */
void
AppleCLCD::irqRefresh(void)
{
	struct nami_fb_vsync_irq_state vs;
	if (!nami_fb_hw_vsync_irq_get_state(&vs) || vs.last_abs == 0) {
		return;
	}
	uint64_t t = vs.last_abs;
	uint32_t fc = vs.last_fc;
	uint32_t frames = fc - sweet_virq_ch_fc;
	if (sweet_virq_ch_t == 0 || t <= sweet_virq_ch_t || frames == 0 || frames > 256) {
		sweet_virq_ch_t = t;
		sweet_virq_ch_fc = fc;
		return;
	}
	if (frames < 32) {
		return;
	}
	uint64_t p = (t - sweet_virq_ch_t) / frames;
	sweet_virq_ch_t = t;
	sweet_virq_ch_fc = fc;
	if (p > fVsyncAbs * 19 / 20 && p < fVsyncAbs * 21 / 20) {
		fFcPeriod = p;
		sweet_virq_chords++;
		refreshFromPeriod(p, frames, t);
	}
}

/*
 * DSP-08 step 5, with the fLock, at a direct-scanout latch: swap swapId (flushed in frame flipFrame) is on screen from
 * frame flipFrame + 1. Its TE edge: from the newest IRQ (the rd_ptr line, (thresh - init) lines after the TE it
 * follows, and INTF_FRAME_COUNT moved ~1.5-2 ms before that TE, display L13), else the latch time. Never in the future: add_timing drops a time past now.
 */
/* GPU-26: helper insertion sort for small lead windows (<= 32 samples). */
static void
sweet_fi_sort_u64(uint64_t *a, uint32_t n)
{
	for (uint32_t i = 1; i < n; i++) {
		uint64_t v = a[i];
		uint32_t j = i;
		while (j > 0 && a[j - 1] > v) {
			a[j] = a[j - 1];
			j--;
		}
		a[j] = v;
	}
}

/* GPU-26: type-7 RelbufInfo (5 scalars: swap_id, ts1_lo, ts1_hi, ts2_lo, ts2_hi), called with fLock. */
void
AppleCLCD::relbufInfo(uint32_t swapId, uint64_t ts1, uint64_t ts2)
{
	if (!sweet_relbuf_info || swapId == 0) {
		return;
	}
	uint64_t vals[5] = {
		swapId,
		(uint32_t)ts1, (uint32_t)(ts1 >> 32),
		(uint32_t)ts2, (uint32_t)(ts2 >> 32),
	};
	bool sent = false;
	for (unsigned int i = 0; i < fClients->getCount(); i++) {
		IOMobileFramebufferUserClient *c = (IOMobileFramebufferUserClient *)fClients->getObject(i);
		if (c->fFunc[SWEET_FB_NOTIFY_RELBUF] != 0 && c->fPort != MACH_PORT_NULL) {
			c->notify(SWEET_FB_NOTIFY_RELBUF, vals, 5);
			sent = true;
		}
	}
	if (sent) {
		sweet_relbuf_sent++;
	}
}

void
AppleCLCD::frameInfo(uint32_t swapId, uint32_t flipFrame, uint64_t flipAbs, uint64_t now)
{
	if (!(sweet_frame_info & 2)) {
		return;
	}
	if ((sweet_frame_info & 8) && (sweet_fi_seq++ & 15u) != 0) {
		return;
	}
	bool any = false;
	for (unsigned int i = 0; i < fClients->getCount(); i++) {
		IOMobileFramebufferUserClient *c = (IOMobileFramebufferUserClient *)fClients->getObject(i);
		bool shqOk = c->fFrameInfoShq && c->fFrameInfoQueue != NULL;
		bool asyncOk = !c->fFrameInfoShq && c->fFunc[SWEET_FB_NOTIFY_FRAMEINFO] != 0 && c->fPort != MACH_PORT_NULL;
		any |= (shqOk || asyncOk) && (c->fFrameInfoMask & 1);
	}
	if (!any) {
		sweet_fi_off++;
		return;
	}
	uint64_t per = fFcPeriod ? fFcPeriod : fVsyncAbs;
	uint32_t frame = flipFrame + 1;
	uint64_t t = 0, last = 0;
	uint32_t last_fc = 0;
	struct nami_fb_vsync_irq_state vs;
	bool have_irq = nami_fb_hw_vsync_irq_get_state(&vs) && vs.mode != 0 && vs.last_abs != 0;
	if (have_irq) {
		last = vs.last_abs;
		last_fc = vs.last_fc;
	}
	if (have_irq && per != 0 && now > last && now - last < 64 * per) {
		uint32_t init = vs.tear_init;
		uint32_t vc = vs.tear_vsync;
		uint32_t th = vs.thresh ? vs.thresh : init + 1u;
		uint64_t dns = (uint64_t)(th > init ? th - init : 0) * vc * 10000 / 192, d;      /* lines * vc / 19.2 MHz */
		nanoseconds_to_absolutetime(dns, &d);
		uint64_t te = d < per / 2 ? last - d : last + (per - (d < per ? d : per));     /* TE of last_fc */
		/* DSP-18 bit 256: PLL-smooth TE anchor so raw IRQ jitter stays inside CADisplayTimerAlignPhase's period>>7 (87 us) deadband. */
		if (sweet_frame_info & 256) {
			uint64_t pdelta = (sweet_fi_te_per > per) ? (sweet_fi_te_per - per) : (per - sweet_fi_te_per);
			if (sweet_fi_te_anchor == 0 || pdelta > per / 64 || te + per / 2 < sweet_fi_te_anchor || te > sweet_fi_te_anchor + 64 * per) {
				sweet_fi_te_anchor = te;
				sweet_fi_te_per = per;
				sweet_fi_te_last_raw = last;
			} else if (last != sweet_fi_te_last_raw) {
				uint64_t steps = (te + per / 2 - sweet_fi_te_anchor) / per;
				uint64_t pred = sweet_fi_te_anchor + steps * per;
				int64_t err = (int64_t)(te - pred);
				int64_t absErr = err < 0 ? -err : err;
				if (absErr > (int64_t)(per / 8)) {
					sweet_fi_te_anchor = te;
				} else {
					sweet_fi_te_anchor = (uint64_t)((int64_t)pred + err / 16);
				}
				sweet_fi_te_per = per;
				sweet_fi_te_last_raw = last;
			}
			te = sweet_fi_te_anchor;
		}
		if ((sweet_frame_info & 4) && flipAbs != 0) {
			int64_t k = ((int64_t)(flipAbs - te)) / (int64_t)per;  /* first TE after the flush */
			t = te + k * (int64_t)per;
			while (t <= flipAbs) {
				t += per;
			}
			while (t > flipAbs + per) {
				t -= per;
			}
		} else {
			t = te + (int64_t)(int32_t)(frame - last_fc) * (int64_t)per;
		}
		sweet_fi_irq++;
	} else {
		t = now;
		sweet_fi_now++;
	}
	uint64_t reqT = t;
	if (!(sweet_frame_info & 512) &&
	    sweet_fi_req[swapId & 63u].swapId == swapId && sweet_fi_req[swapId & 63u].reqAbs != 0 &&
	    have_irq && per != 0) {
		uint64_t sabs = sweet_fi_req[swapId & 63u].reqAbs;
		/* Target TE is the first TE after SwapEnd (so on-time frames have Presentation_time - Requested_presentation == 0). */
		int64_t rk = ((int64_t)(sabs - t)) / (int64_t)per;
		uint64_t rt = t + rk * (int64_t)per;
		while (rt <= sabs) rt += per;
		while (rt > sabs + per) rt -= per;
		reqT = rt;
	}
	/* GPU-26 bit 128: FramePhase adaptive lead (32-sample window, sorted[30] + max(period/5, p90-p10), 3/4 EWMA, period/12 slew). */
	uint64_t measLead = (now > t) ? (now - t) : 0;
	if ((sweet_frame_info & 128) && per != 0) {
		if (sweet_fi_fp_last_now != 0 && now > sweet_fi_fp_last_now + 6 * per) {
			sweet_fi_fp_n = sweet_fi_fp_pos = sweet_fi_fp_step = 0;
			sweet_fi_fp_lead = 0;
		}
		sweet_fi_fp_last_now = now;
		uint64_t sample = (flipAbs != 0 && now > flipAbs) ? (now - flipAbs) : measLead;
		if (sample > 4 * per) sample = 4 * per;
		sweet_fi_fp_ring[sweet_fi_fp_pos++ & 31u] = sample;
		if (sweet_fi_fp_n < 32) sweet_fi_fp_n++;
		if (sweet_fi_fp_n >= 8 && (sweet_fi_fp_step++ & 7u) == 0) {
			uint64_t tmp[32];
			for (uint32_t i = 0; i < sweet_fi_fp_n; i++) tmp[i] = sweet_fi_fp_ring[i];
			sweet_fi_sort_u64(tmp, sweet_fi_fp_n);
			uint32_t hiIdx = sweet_fi_fp_n >= 32 ? 30 : (sweet_fi_fp_n - 1);
			uint32_t p90Idx = (sweet_fi_fp_n * 9) / 10;
			uint32_t p10Idx = sweet_fi_fp_n / 10;
			if (p90Idx >= sweet_fi_fp_n) p90Idx = sweet_fi_fp_n - 1;
			uint64_t jitter = tmp[p90Idx] > tmp[p10Idx] ? (tmp[p90Idx] - tmp[p10Idx]) : 0;
			uint64_t margin = (per / 5 > jitter) ? (per / 5) : jitter;
			uint64_t target = tmp[hiIdx] + margin;
			uint64_t lo = per / 8;
			uint64_t hi = (sample > lo) ? sample : per;
			if (hi > per * 2) hi = per * 2;
			if (target < lo) target = lo;
			if (target > hi) target = hi;
			if (sweet_fi_fp_lead == 0) {
				sweet_fi_fp_lead = target;
			} else {
				uint64_t ewma = (sweet_fi_fp_lead * 3 + target) / 4;
				uint64_t maxSlew = per / 12;
				if (ewma > sweet_fi_fp_lead + maxSlew) ewma = sweet_fi_fp_lead + maxSlew;
				else if (ewma + maxSlew < sweet_fi_fp_lead) ewma = sweet_fi_fp_lead - maxSlew;
				sweet_fi_fp_lead = ewma;
			}
		}
		if (sweet_fi_fp_lead != 0) {
			t = (t > sweet_fi_fp_lead) ? (t - sweet_fi_fp_lead) : t;
		}
	} else if ((sweet_frame_info & 64) && per != 0) {
		/* GPU-26 bit 64: 15-sample median lead smoothing with period/16 deadband. */
		uint64_t raw = measLead;
		if (raw > 2 * per) raw = 2 * per;
		sweet_fi_lead_ring[sweet_fi_lead_pos] = raw;
		sweet_fi_lead_pos = (sweet_fi_lead_pos + 1u) % 15u;
		if (sweet_fi_lead_n < 15u) sweet_fi_lead_n++;
		uint64_t tmp[15];
		for (uint32_t i = 0; i < sweet_fi_lead_n; i++) tmp[i] = sweet_fi_lead_ring[i];
		sweet_fi_sort_u64(tmp, sweet_fi_lead_n);
		uint64_t med = tmp[sweet_fi_lead_n / 2];
		uint64_t diff = med > sweet_fi_lead_cur ? (med - sweet_fi_lead_cur) : (sweet_fi_lead_cur - med);
		if (sweet_fi_lead_cur == 0 || diff > per / 16) {
			sweet_fi_lead_cur = med;
		}
		if (sweet_fi_lead_cur != 0 && now > sweet_fi_lead_cur) {
			t = now - sweet_fi_lead_cur;
		}
	}
	if (sweet_frame_info_shift_us != 0) {
		uint64_t sh;
		int64_t us = sweet_frame_info_shift_us;
		nanoseconds_to_absolutetime((uint64_t)(us < 0 ? -us : us) * 1000ULL, &sh);
		if (us > 0) {
			t = (t > sh) ? (t - sh) : 0;
			reqT = (reqT > sh) ? (reqT - sh) : 0;
		} else {
			t += sh;
			reqT += sh;
		}
	}
	if (t > now) {
		sweet_fi_back++;
		while (t > now && per != 0) {
			t -= per;
		}
	}
	if ((sweet_frame_info & (64 | 128)) && t < sweet_fi_last_told) {
		t = sweet_fi_last_told;
	}
	if (t <= now) {
		sweet_fi_last_told = t;
	}
	if (sweet_frame_info & 512) {
		/* DSP-18 bit 512: keep Presentation_time == Requested_presentation so CA never ramps [IOMFBServer+0x5d0] immediate_render cooldown. */
		reqT = t;
	}
	for (unsigned int i = 0; i < fClients->getCount(); i++) {
		IOMobileFramebufferUserClient *c = (IOMobileFramebufferUserClient *)fClients->getObject(i);
		if (!(c->fFrameInfoMask & 1)) {
			continue;
		}
		uint64_t reqBit = c->fFrameInfoTwoKey ? 2ULL : 4ULL;
		uint64_t sendMask = 1ULL;
		uint64_t values[4];
		uint32_t cnt = 0;
		values[cnt++] = 0;      /* filled below */
		values[cnt++] = swapId;
		values[cnt++] = t;
		if (c->fFrameInfoMask & reqBit) {
			sendMask |= reqBit;
			values[cnt++] = (reqT <= t) ? reqT : t;
		}
		values[0] = sendMask;
		if (c->fFrameInfoShq && c->fFrameInfoQueue != NULL) {
			if (!c->fFrameInfoQueue->enqueue(values, cnt * sizeof(uint64_t))) {
				sweet_fi_shq_drop++;
			}
		} else {
			c->notify(SWEET_FB_NOTIFY_FRAMEINFO, values, cnt);
		}
	}
	sweet_fi_sent++;
}

static uint32_t sweet_fb_gpu_why_logged;

/* Why presentGPU fell back to the CPU copy, logged once per reason. */
static bool
gpu_fallback(uint32_t why, const char *what)
{
	if (!(sweet_fb_gpu_why_logged & (1u << why))) {
		sweet_fb_gpu_why_logged |= 1u << why;
		IOLog("SWEET FB: GPU present not used: %s\n", what);
	}
	return false;
}

/*
 * One row of the CPU copy, n pixels to panel (x, y): rows in the corner bands
 * are darkened on the way (the GPU path has its own mattes), so the panel
 * never shows the corners unmasked.
 */
void
AppleCLCD::copyRow(uint32_t x, uint32_t y, const uint32_t *src, uint32_t n)
{
	uint32_t *dst = (uint32_t *)((fCpuDst ? fCpuDst : fPixels) + (uint64_t)y * fRowBytes) + x;	/* 0946: fCpuDst */
	uint32_t e = fCornerExt;
	const uint8_t *cov = NULL;

	if (y < e) {
		cov = fCornerCov + (size_t)y * e;
	} else if (y >= fHeight - e) {
		cov = fCornerCov + (size_t)(fHeight - 1 - y) * e;
	}
	if (cov == NULL) {
		memcpy(dst, src, (size_t)n * 4);
		return;
	}
	/* [x, l): left corner, [l, r): plain, [r, end): right corner. */
	uint32_t end = x + n, l = e < end ? e : end, r = fWidth - e;
	l = l < x ? x : l;
	r = r < l ? l : (r > end ? end : r);
	for (uint32_t px = x; px < l; px++) {
		dst[px - x] = cov[px] == 255 ? src[px - x] : sweet_display_dim(src[px - x], cov[px]);
	}
	memcpy(&dst[l - x], &src[l - x], (size_t)(r - l) * 4);
	for (uint32_t px = r; px < end; px++) {
		uint32_t c = cov[fWidth - 1 - px];
		dst[px - x] = c == 255 ? src[px - x] : sweet_display_dim(src[px - x], c);
	}
}

/*
 * One full-frame BGRA layer (what backboardd swaps): the GPU scales the whole
 * iOS frame (1125x2436) to fit the panel (1053x2280 at x 13), instead of the
 * CPU copying its centre (cropping the status bar and home indicator). The
 * first time, the panel switches to the GPU's row stride and is cleared, so
 * the bars stay black. False: use the CPU copy.
 */
static int
sweet_fb_map_md(uint64_t key, IOMemoryDescriptor *md, int *out_slot, bool *prepared_here)
{
	*prepared_here = false;
	int slot = fbgpu_surface_find(key);
	if (slot >= 0) {
		*out_slot = slot;
		return 0;
	}
	/* Wire the pages for the GPU (left wired: surfaces live as long as backboardd). */
	if (md->prepare() != kIOReturnSuccess) {
		return 1;
	}
	uint64_t len = md->getLength();
	uint64_t npages64 = (len + PAGE_SIZE - 1) / PAGE_SIZE;
	if (len == 0 || npages64 > 1024) {
		md->complete();
		return 2;
	}
	uint32_t npages = (uint32_t)npages64;
	size_t bytes = (size_t)npages * sizeof(uint64_t);
	uint64_t *pages = (uint64_t *)IOMallocData(bytes);
	if (pages == NULL) {
		md->complete();
		return 2;
	}
	uint32_t n = 0;
	bool ok = true;
	for (uint64_t off = 0; off < len; off += PAGE_SIZE) {
		IOByteCount seg = 0;
		addr64_t pa = md->getPhysicalSegment(off, &seg, kIOMemoryMapperNone);
		if (pa == 0 || (pa & PAGE_MASK) != 0 || n >= npages) {
			ok = false;
			break;
		}
		pages[n++] = pa;
	}
	slot = ok ? fbgpu_surface_import(key, pages, n, PAGE_SIZE, sweet_present_layers ? NAMI_GPU_IMPORT_LAYERED : 0u) : -1;
	IOFreeData(pages, bytes);
	if (slot < 0) {
		md->complete();
		return ok ? 3 : 2;
	}
	*out_slot = slot;
	*prepared_here = true;
	return 0;
}

static int
sweet_fb_map_surface(uint32_t id, NamiSurface *s, int *out_slot, uint64_t *out_key, bool *prepared_here)
{
	uint64_t key = ((uint64_t)id << 48) ^ (uint64_t)(uintptr_t)s->memory;
	*out_key = key;
	return sweet_fb_map_md(key, s->memory, out_slot, prepared_here);
}

/* DSP-07 B.2: convert one NV12 ('420v'/'420f') layer into a cached BGRA staging buffer for presentGPULayers */
bool
AppleCLCD::stageYuvLayer(uint32_t idx, NamiSurface *s, uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh,
    uint32_t dx, uint32_t dy, uint32_t dw, uint32_t dh, bool fullPanel,
    IOBufferMemoryDescriptor **outMd, uint64_t *outKey, uint32_t *outPitch, uint32_t *outW, uint32_t *outH,
    uintptr_t *outKva)
{
	bool isW30r = (s != NULL && sweet_is_w30r_fmt(s->pixelFormat));
	if (idx >= SWEET_FB_LAYERS || s == NULL || s->memory == NULL || s->ubwcLive != 0 ||
	    (!isW30r && (!sweet_is_yuv420_fmt(s->pixelFormat) || s->planeCount < 2 || sw < 2 || sh < 2)) ||
	    sw == 0 || sh == 0 || dw == 0 || dh == 0 || dw > fWidth || dh > fHeight) {
		return false;
	}
	uint32_t yOff = 0, ySt = 0, uvOff = 0, uvSt = 0;
	uint64_t memLen = s->memory->getLength();
	bool isP010 = false;
	if (isW30r) {
		if (s->bytesPerRow < s->width * 4u ||
		    (uint64_t)s->offset + (uint64_t)s->bytesPerRow * s->height > memLen) {
			return false;
		}
	} else {
		yOff = s->planes[0].offset;
		ySt = s->planes[0].bytesPerRow;
		uvOff = s->planes[1].offset;
		uvSt = s->planes[1].bytesPerRow;
		isP010 = sweet_is_p010_fmt(s->pixelFormat);
		uint32_t minY = isP010 ? s->width * 2u : s->width;
		uint32_t minUv = isP010 ? ((s->width + 1u) & ~1u) * 2u : (s->width & ~1u);
		if (ySt < minY || uvSt < minUv ||
		    (uint64_t)yOff + (uint64_t)ySt * s->planes[0].height > memLen ||
		    (uint64_t)uvOff + (uint64_t)uvSt * s->planes[1].height > memLen) {
			return false;
		}
	}
	uintptr_t srcVa = nami_surface_kernel_address(s);
	if (srcVa == 0) {
		srcVa = cpuSource(s);
		if (srcVa == 0) {
			return false;
		}
	}
	if (fYuvX == NULL) {
		fYuvX = (uint32_t *)IOMallocZeroData((vm_size_t)fWidth * sizeof(uint32_t));
		if (fYuvX == NULL) {
			return false;
		}
	}
	uint32_t bw = fullPanel ? fWidth : dw;
	uint32_t bh = fullPanel ? fHeight : dh;
	uint32_t pitch = (bw * 4u + 63u) & ~63u;
	uint64_t need = ((uint64_t)pitch * bh + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
	if (need == 0 || need > 1024ULL * PAGE_SIZE) {
		return false;
	}
	if (fYuvStage[idx] == NULL || fYuvStageCap[idx] < need) {
		if (fYuvStage[idx] != NULL) {
			if (fbgpu_surface_find(fYuvStageKey[idx]) >= 0) {
				fbgpu_surface_drop(fYuvStageKey[idx]);
			}
			if (fYuvStagePrep[idx]) {
				fYuvStage[idx]->complete();
				fYuvStagePrep[idx] = false;
			}
			OSSafeReleaseNULL(fYuvStage[idx]);
			fYuvStageCap[idx] = 0;
			fYuvStageKey[idx] = 0;
		}
		IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
		    kIODirectionInOut | kIOMemoryKernelUserShared, (mach_vm_size_t)need, page_size);
		if (md == NULL) {
			return false;
		}
		fYuvStage[idx] = md;
		fYuvStageCap[idx] = (uint32_t)need;
		fYuvStageKey[idx] = ((uint64_t)(0x7fffu - idx) << 48) ^ (uint64_t)(uintptr_t)md;
	}
	uint8_t *dstBase = (uint8_t *)fYuvStage[idx]->getBytesNoCopy();
	if (dstBase == NULL) {
		return false;
	}
	const uint8_t *wbase = isW30r ? ((const uint8_t *)srcVa + s->offset) : NULL;
	const uint8_t *ybase = isW30r ? NULL : ((const uint8_t *)srcVa + yOff);
	const uint8_t *uvbase = isW30r ? NULL : ((const uint8_t *)srcVa + uvOff);
	if (isW30r) {
		flush_dcache64((addr64_t)(uintptr_t)wbase, (unsigned)((uint64_t)s->bytesPerRow * s->height), FALSE);
	} else {
		flush_dcache64((addr64_t)(uintptr_t)ybase, (unsigned)((uint64_t)ySt * s->planes[0].height), FALSE);
		flush_dcache64((addr64_t)(uintptr_t)uvbase, (unsigned)((uint64_t)uvSt * s->planes[1].height), FALSE);
	}
	for (uint32_t i = 0; i < dw; i++) {
		uint32_t x = sx + (uint32_t)(((2ULL * i + 1) * sw) / (2ULL * dw));
		if (x >= s->width) {
			x = s->width - 1u;
		}
		fYuvX[i] = x;
	}
	bool yuvFull = false;
	uint8_t yuvStd = 1u;
	if (!isW30r) {
		sweet_yuv_pick_csc(s, &yuvFull, &yuvStd);
	}
	uint32_t ox = fullPanel ? dx : 0u;
	uint32_t oy = fullPanel ? dy : 0u;
	if (fullPanel) {
		if (oy > 0) {
			bzero(dstBase, (size_t)oy * pitch);
		}
		if (oy + dh < bh) {
			bzero(dstBase + (size_t)(oy + dh) * pitch, (size_t)(bh - (oy + dh)) * pitch);
		}
	}
	for (uint32_t y = 0; y < dh; y++) {
		uint32_t srcy = sy + (uint32_t)(((2ULL * y + 1) * sh) / (2ULL * dh));
		if (srcy >= s->height) {
			srcy = s->height - 1u;
		}
		uint32_t *drow = (uint32_t *)(dstBase + (size_t)(oy + y) * pitch);
		if (fullPanel) {
			if (ox > 0) {
				bzero(drow, (size_t)ox * 4u);
			}
			if (ox + dw < bw) {
				bzero(drow + ox + dw, (size_t)(bw - (ox + dw)) * 4u);
			}
		}
		if (isW30r) {
			sweet_w30r_row_to_bgra((const uint32_t *)(wbase + (uint64_t)srcy * s->bytesPerRow),
			    fYuvX, drow + ox, dw);
		} else {
			sweet_yuv_row_to_bgra(ybase + (uint64_t)srcy * ySt, uvbase + (uint64_t)(srcy >> 1) * uvSt,
			    fYuvX, drow + ox, dw, yuvFull, yuvStd, isP010);
		}
	}
	*outMd = fYuvStage[idx];
	*outKey = fYuvStageKey[idx];
	*outPitch = pitch;
	*outW = bw;
	*outH = bh;
	*outKva = (uintptr_t)dstBase;
	return true;
}

bool
AppleCLCD::presentGPU(const uint8_t *rec)
{
	uint32_t mask = sweet_swap_mask(rec), layer = 0;
	if (sweet_present_layers && mask != 0 && (mask & (mask - 1))) {
		return presentGPULayers(rec, mask);    /* 1262 */
	}
	if (mask == 0 || (mask & (mask - 1))) {
		return gpu_fallback(0, "not exactly one layer");
	}
	while (!(mask & (1u << layer))) {
		layer++;
	}
	if (layer >= SWEET_FB_LAYERS) {
		return gpu_fallback(1, "layer out of range");
	}
	uint32_t id = get32(rec, 0x54 + 4 * layer);
	NamiSurface *s = id ? (NamiSurface *)nami_surface_retain_by_id(id) : NULL;
	if (s == NULL || s == fSurface || s->memory == NULL) {
		OSSafeReleaseNULL(s);
		return gpu_fallback(2, "no surface (or the panel's own)");
	}
	if (s->ubwcLive || sweet_is_yuv420_fmt(s->pixelFormat) || sweet_is_w30r_fmt(s->pixelFormat)) {
		s->release();
		return presentGPULayers(rec, mask);
	}
	if (s->pixelFormat != SWEET_FB_FORMAT_BGRA || s->elementWidth != 1 || s->elementHeight != 1 ||
	    (s->bytesPerRow % gpuRowAlign()) != 0 || s->width == 0 || s->height == 0 ||
	    (uint64_t)s->offset + (uint64_t)s->bytesPerRow * s->height > s->memory->getLength()) {
		s->release();
		return gpu_fallback(3, "surface format/size/pitch");
	}
	int slot = -1;
	uint64_t key = 0;
	bool prep_here = false;
	int mrc = sweet_fb_map_surface(id, s, &slot, &key, &prep_here);
	if (mrc != 0) {
		s->release();
		if (mrc == 1) {
			return gpu_fallback(4, "prepare() failed");
		}
		if (mrc == 2) {
			return gpu_fallback(5, "surface pages not page-aligned physical memory");
		}
		return gpu_fallback(6, "GPU mapping failed");
	}
	if (!fGPU) {
		uint32_t gpuStride = gpuRowBytes();
		IOLockLock(fLock);
		nami_fb_hw_panel_stride(gpuStride);
		fRowBytes = gpuStride;
		size_t clearBytes = (size_t)fRowBytes * fHeight;
		if (fSurface != NULL && clearBytes > fSurface->allocSize) {
			clearBytes = fSurface->allocSize;
		}
		bzero((void *)fPixels, clearBytes);
		fGPU = true;
		IOLockUnlock(fLock);
		IOLog("SWEET FB: frames now scaled to fit by the GPU (panel stride %u)\n", fRowBytes);
	}
	/* 0943 (sweetfbx & 2): no cache clean of a surface the CPU has not written (locked) since its last present */
	uintptr_t clean = (sweet_fbx & SWEET_FBX_NOCLEAN) && !cpuWrote(s) ? 0 : nami_surface_kernel_address(s);
	const struct nami_gpu_frame frame = {
		.surface = slot, .kva = clean, .offset = (uint32_t)s->offset, .width = s->width, .height = s->height,
		.pitch = s->bytesPerRow, .panel_pitch = fRowBytes, .corner_radius = fCornerRadius,
		.swap_abs = fPresentingAbs,     /* 0946: SwapEnd -> landed */
	};
	struct nami_gpu_rect placed = {};
	int rc = fbgpu_present(&frame, &placed);
	s->release();
	if (rc == 1) {
		fPresentBusy = true;	/* 0158: the GPU still has the present before last: next tick */
		return true;
	}
	if (rc) {
		return gpu_fallback(7, "GPU blit failed");
	}
	(void)nami_rt_param_set(NAMI_RT_DISPLAY_FIT_X, (uint32_t)(int)placed.x);
	(void)nami_rt_param_set(NAMI_RT_DISPLAY_FIT_Y, (uint32_t)(int)placed.y);
	(void)nami_rt_param_set(NAMI_RT_DISPLAY_FIT_W, (uint32_t)(int)placed.width);
	(void)nami_rt_param_set(NAMI_RT_DISPLAY_FIT_H, (uint32_t)(int)placed.height);
	return true;
}

/*
 * 1262: a swap of 2-4 live layers (kern.sweet_present_layers 1): each layer's surface mapped for the GPU as in
 * presentGPU, its rectangles taken from the record, then one composite (sweet_gpu_present_layers). A layer whose
 * surface is gone or is the panel's own is left out; any other layer the GPU cannot take fails the frame (the last one
 * stays: "not fitted"), never a frame with a layer missing.
 */
bool
AppleCLCD::presentGPULayers(const uint8_t *rec, uint32_t mask)
{
	struct nami_gpu_layer ly[SWEET_FB_LAYERS];
	NamiSurface *held[SWEET_FB_LAYERS];
	uint32_t held_id[SWEET_FB_LAYERS];
	IOBufferMemoryDescriptor *stage_md[SWEET_FB_LAYERS];
	uint64_t stage_key[SWEET_FB_LAYERS];
	uint64_t keys[SWEET_FB_LAYERS];
	bool prep_here[SWEET_FB_LAYERS];
	bzero(stage_md, sizeof(stage_md));
	bzero(stage_key, sizeof(stage_key));
	bzero(keys, sizeof(keys));
	bzero(prep_here, sizeof(prep_here));
	uint32_t nl = 0, why = 0;
	const char *what = NULL;
	uint32_t lw = fLogicalW ? fLogicalW : SWEET_FB_LOGICAL_W, lh = fLogicalH ? fLogicalH : SWEET_FB_LOGICAL_H;
	for (uint32_t z = 0; z < SWEET_FB_LAYERS && why == 0; z++) {
		uint32_t l = sweet_layer_zorder[z];
		if (!(mask & (1u << l))) {
			continue;
		}
		uint32_t id = get32(rec, 0x54 + 4 * l);
		NamiSurface *s = id != 0 ? (NamiSurface *)nami_surface_retain_by_id(id) : NULL;
		if (s == NULL || s == fSurface || s->memory == NULL) {
			OSSafeReleaseNULL(s);
			continue;
		}
		bool isYuv = ((sweet_is_yuv420_fmt(s->pixelFormat) && s->planeCount >= 2) ||
		    sweet_is_w30r_fmt(s->pixelFormat)) && s->ubwcLive == 0;
		if (isYuv && fbgpu_busy()) {
			/* DSP-07 B.2: wait for prior GPU present before overwriting fYuvStage */
			s->release();
			for (uint32_t i = 0; i < nl; i++) {
				held[i]->release();
			}
			fPresentBusy = true;
			return true;
		}
		held[nl] = s;
		held_id[nl] = id;
		uint32_t cur = nl;
		struct nami_gpu_layer *g = &ly[nl++];
		bzero(g, sizeof(*g));
		if (!isYuv && (s->pixelFormat != SWEET_FB_FORMAT_BGRA || s->elementWidth != 1 || s->elementHeight != 1 ||
		    (s->bytesPerRow % gpuRowAlign()) != 0 || s->width == 0 || s->height == 0 ||
		    (uint64_t)s->offset + (uint64_t)s->bytesPerRow * s->height > s->memory->getLength())) {
			why = 11;
			what = "layers: a surface's format/size/pitch";
			break;
		}
		const uint8_t *a = rec + 0x64 + 16 * l, *b = rec + 0xc4 + 16 * l;
		uint32_t sx = get32(a, 0), sy = get32(a, 4), sw = get32(a, 8), sh = get32(a, 12);
		int32_t dx = (int32_t)get32(b, 0), dy = (int32_t)get32(b, 4);
		uint32_t dw = get32(b, 8), dh = get32(b, 12);
		if (sw == 0 || sh == 0) {
			sx = sy = 0;
			sw = s->width;
			sh = s->height;
		}
		if (dw == 0 || dh == 0) {
			dx = dy = 0;
			dw = lw;
			dh = lh;
		}
		if ((uint64_t)sx + sw > s->width || (uint64_t)sy + sh > s->height || dx < 0 || dy < 0 ||
		    (uint64_t)dx + dw > lw || (uint64_t)dy + dh > lh) {
			why = 12;
			what = "layers: a rectangle outside its surface or the display";
			break;
		}
		g->sx = sx;
		g->sy = sy;
		g->sw = sw;
		g->sh = sh;
		/* display points -> panel pixels (1125x2436 -> 1080x2340: the whole panel, as presentGPU's fit) */
		g->dx = (uint32_t)((uint64_t)dx * fWidth / lw);
		g->dy = (uint32_t)((uint64_t)dy * fHeight / lh);
		g->dw = (uint32_t)(((uint64_t)dx + dw) * fWidth / lw) - g->dx;
		g->dh = (uint32_t)(((uint64_t)dy + dh) * fHeight / lh) - g->dy;
		/* within 3 px of a panel edge: to the edge (Photos' grid comes as 1125x2435: row 2339 would never be drawn,
		 * as 0947 found for the single-layer fit) */
		if (g->dx <= 3) {
			g->dw += g->dx;
			g->dx = 0;
		}
		if (g->dy <= 3) {
			g->dh += g->dy;
			g->dy = 0;
		}
		if (g->dx + g->dw < fWidth && fWidth - (g->dx + g->dw) <= 3) {
			g->dw = fWidth - g->dx;
		}
		if (g->dy + g->dh < fHeight && fHeight - (g->dy + g->dh) <= 3) {
			g->dh = fHeight - g->dy;
		}
		if (g->dw == 0 || g->dh == 0) {
			s->release();
			nl--;
			continue;
		}
		g->blend = nl > 1;      /* layer 0 (the lowest live one) is copied, the ones above blended over it */
		if (isYuv) {
			/* DSP-07 B.2: convert NV12 to cached BGRA staging buffer (letterbox layer 0 to full panel if needed) */
			bool fullPanel = (cur == 0 && (g->dx != 0 || g->dy != 0 || g->dw != fWidth || g->dh != fHeight));
			uint32_t stPitch = 0, stW = 0, stH = 0;
			uintptr_t stKva = 0;
			if (!stageYuvLayer(cur, s, sx, sy, sw, sh, g->dx, g->dy, g->dw, g->dh, fullPanel,
			    &stage_md[cur], &stage_key[cur], &stPitch, &stW, &stH, &stKva)) {
				why = 11;
				what = "layers: NV12 staging failed";
				break;
			}
			g->offset = 0;
			g->width = stW;
			g->height = stH;
			g->pitch = stPitch;
			g->sx = 0;
			g->sy = 0;
			g->sw = stW;
			g->sh = stH;
			if (fullPanel) {
				g->dx = 0;
				g->dy = 0;
				g->dw = fWidth;
				g->dh = fHeight;
			}
			g->kva = stKva;
			continue;
		}
		g->offset = s->offset;
		g->width = s->width;
		g->height = s->height;
		g->pitch = s->bytesPerRow;
		if (s->ubwcLive) {
			if (s->ubwcDataPitch == 0 || (s->ubwcDataPitch & 63) ||
			    s->ubwcMetaPitch == 0 || (s->ubwcMetaPitch & 63) ||
			    (uint64_t)s->ubwcData + (uint64_t)s->ubwcDataPitch * ((s->height + 15) & ~15u) > s->memory->getLength()) {
				why = 18;
				what = "layers: UBWC geometry";
				break;
			}
			g->compressed = 1;
			g->meta_offset = s->ubwcMeta;
			g->meta_pitch = s->ubwcMetaPitch;
			g->data_offset = s->ubwcData;
			g->data_pitch = s->ubwcDataPitch;
			g->kva = 0;
		} else {
			g->kva = (sweet_fbx & SWEET_FBX_NOCLEAN) && !cpuWrote(s) ? 0 : nami_surface_kernel_address(s);
		}
	}
	if (why == 0 && nl == 0) {
		why = 16;
		what = "layers: no live layer with a surface";
	}
	/* Map surfaces only after all layers pass geometry/format checks. */
	for (uint32_t i = 0; why == 0 && i < nl; i++) {
		int slot = -1;
		int mrc;
		if (stage_md[i] != NULL) {
			keys[i] = stage_key[i];
			mrc = sweet_fb_map_md(keys[i], stage_md[i], &slot, &prep_here[i]);
			if (mrc == 0 && prep_here[i]) {
				fYuvStagePrep[i] = true;
			}
		} else {
			mrc = sweet_fb_map_surface(held_id[i], held[i], &slot, &keys[i], &prep_here[i]);
		}
		if (mrc != 0) {
			why = (mrc == 1) ? 13 : 14;
			what = (mrc == 1) ? "layers: prepare() failed" : "layers: GPU mapping failed";
			break;
		}
		ly[i].surface = slot;
	}
	/* 1262: every layer's slot is looked up again just before the composite: a later layer's mapping may not evict
	 * an earlier one's (LRU), checked here rather than assumed */
	for (uint32_t i = 0; why == 0 && i < nl; i++) {
		if (fbgpu_surface_find(keys[i]) != ly[i].surface) {
			why = 15;
			what = "layers: a surface's GPU slot was reused within the frame";
		}
	}
	int rc = -1;
	if (why == 0) {
		if (!fGPU) {
			uint32_t gpuStride = gpuRowBytes();
			IOLockLock(fLock);
			nami_fb_hw_panel_stride(gpuStride);
			fRowBytes = gpuStride;
			size_t clearBytes = (size_t)fRowBytes * fHeight;
			if (fSurface != NULL && clearBytes > fSurface->allocSize) {
				clearBytes = fSurface->allocSize;
			}
			bzero((void *)fPixels, clearBytes);
			fGPU = true;
			IOLockUnlock(fLock);
			IOLog("SWEET FB: frames now scaled to fit by the GPU (panel stride %u)\n", fRowBytes);
		}
		const struct nami_gpu_composite comp = {
			.layers = ly, .nlayers = nl, .panel_pitch = fRowBytes, .corner_radius = fCornerRadius,
			.flags = ((sweet_present_layers & SWEET_LAYERS_PREMUL) ? NAMI_GPU_COMPOSITE_PREMUL : 0u) |
			    ((sweet_present_layers & SWEET_LAYERS_TRIBUF) ? NAMI_GPU_COMPOSITE_TRIPLE : 0u),
			.swap_abs = fPresentingAbs,
		};
		rc = fbgpu_composite(&comp);
		if (rc < 0) {
			why = 17;
			what = "layers: the GPU composite refused (no flip, layer 0 not the whole panel, or a bad rectangle)";
		}
	}
	for (uint32_t i = 0; i < nl; i++) {
		if (why != 0 && prep_here[i]) {
			fbgpu_surface_drop(keys[i]);
			if (stage_md[i] != NULL) {
				stage_md[i]->complete();
				fYuvStagePrep[i] = false;
			} else {
				held[i]->memory->complete();
			}
		}
		held[i]->release();
	}
	IOLockLock(fLock);
	if (why != 0) {
		sweet_lay_st[3]++;
	} else if (rc == 1) {
		sweet_lay_st[4]++;
	} else {
		sweet_lay_st[1]++;
		sweet_lay_st[2] += nl;
	}
	IOLockUnlock(fLock);
	if (why != 0) {
		return gpu_fallback(why, what);
	}
	if (rc == 1) {
		fPresentBusy = true;    /* the GPU still has the present before last: next tick (as presentGPU) */
		return true;
	}
	(void)nami_rt_param_set(NAMI_RT_DISPLAY_FIT_X, 0);
	(void)nami_rt_param_set(NAMI_RT_DISPLAY_FIT_Y, 0);
	(void)nami_rt_param_set(NAMI_RT_DISPLAY_FIT_W, (uint32_t)(int)fWidth);
	(void)nami_rt_param_set(NAMI_RT_DISPLAY_FIT_H, (uint32_t)(int)fHeight);
	return true;
}

void
AppleCLCD::present(const uint8_t *rec)
{
	(void)nami_pm_event(NAMI_PM_BOOTFISH_STOP, 0);          /* KRN-16: the boot fish swims in this buffer until now */
	fPresentOut = SWEET_PO_DRAWN;
	presentInner(rec);
	uint32_t mask = sweet_swap_mask(rec, true);
	IOLockLock(fLock);
	sweet_po_st[fPresentOut < SWEET_PO_N ? fPresentOut : 0]++;
	sweet_po_masks[mask & 15]++;
	IOLockUnlock(fLock);
	presentLayoutLog(rec);
}

/*
 * 1260: one line whenever the presented swaps' layout changes (layer mask, each layer's surface: size, format, slot,
 * UBWC, the panel's own) or the outcome does; at most 12 lines a minute.
 */
void
AppleCLCD::presentLayoutLog(const uint8_t *rec)
{
	static uint64_t lastSig, winAbs;
	static uint32_t lastOut = ~0u, winN;
	uint32_t mask = get32(rec, 0x104);
	uint64_t sig = mask;
	char buf[300];
	int n = 0;
	for (uint32_t l = 0; l < SWEET_FB_LAYERS; l++) {
		uint32_t id = get32(rec, 0x54 + 4 * l);
		if (!(mask & (1u << l))) {
			continue;
		}
		NamiSurface *s = id != 0 ? (NamiSurface *)nami_surface_retain_by_id(id) : NULL;
		uint32_t k = s == NULL ? 1 : (s->width * 31 + s->height) ^ (s->pixelFormat * 7) ^ (s->scanSlot ? 0x100000 : 0) ^
		    (s->ubwcLive ? 0x200000 : 0) ^ (s == fSurface ? 0x400000 : 0);
		sig = sig * 1000003ULL ^ k;
		if (n < (int)sizeof(buf) - 80) {
			const uint8_t *a = rec + 0x64 + 16 * l, *b = rec + 0xc4 + 16 * l;
			n += snprintf(buf + n, sizeof(buf) - n, " | l%u id %u %ux%u fmt %#x slot %u%s%s a %ux%u b %d,%d %ux%u f %x/%x", l,
			    id, s ? s->width : 0, s ? s->height : 0, s ? s->pixelFormat : 0, s ? s->scanSlot : 0,
			    s && s->ubwcLive ? " ubwc" : "", s && s == fSurface ? " panel" : "", get32(a, 8), get32(a, 12),
			    (int32_t)get32(b, 0), (int32_t)get32(b, 4), get32(b, 8), get32(b, 12), get32(rec, 0xa4 + 4 * l),
			    get32(rec, 0xb4 + 4 * l));
		}
		OSSafeReleaseNULL(s);
	}
	if (sig == lastSig && fPresentOut == lastOut) {
		return;
	}
	lastSig = sig;
	lastOut = fPresentOut;
	uint64_t now = mach_absolute_time(), ns = 0;
	absolutetime_to_nanoseconds(now - winAbs, &ns);
	if (ns > 60 * NSEC_PER_SEC) {
		winAbs = now;
		winN = 0;
	}
	if (winN++ >= 12) {
		return;
	}
	IOLog("SWEET FB: present layout (1260): swap %u layers %#x (live %#x) -> %s%s\n", get32(rec, 0x50), mask,
	    sweet_swap_mask(rec),
	    sweet_po_name[fPresentOut < SWEET_PO_N ? fPresentOut : 0], buf);
}

void
AppleCLCD::presentInner(const uint8_t *rec)
{
	if (fMdpBusy) {
		fPresentOut = SWEET_PO_MDPBUSY;
		return;         /* 0948: a p mdp test owns the pipes; the latest frame goes out after p mdp restore */
	}
	uint32_t mask = sweet_swap_mask(rec);       /* 1261 */
	/*
	 * 1111: a compressed (UBWC) surface is only ever scanned out directly: every present below reads it as linear rows
	 * (CPU copy, GPU blit, crop copy) and would put its compressed bytes on the panel. Such a frame is not presented
	 * (the last one stays); the direct path shows the next.
	 */
	if (!fHasHwDpu || !fbgpu_ready()) {
		for (uint32_t l = 0; nami_surface_scan_mod_boot() != 0 && mask != 0 && l < SWEET_FB_LAYERS; l++) {
			uint32_t id = (mask & (1u << l)) ? get32(rec, 0x54 + 4 * l) : 0;
			NamiSurface *u = id != 0 ? (NamiSurface *)nami_surface_retain_by_id(id) : NULL;
			bool live = u != NULL && u->ubwcLive;
			OSSafeReleaseNULL(u);
			if (live) {
				static uint32_t logs;
				sweet_ubwc_skipped_cnt++;
				if (logs < 4) {
					logs++;
					IOLog("SWEET FB: swap %u: surface %u is UBWC-compressed: not presented (only the direct scanout shows it)\n",
					    get32(rec, 0x50), id);
				}
				fPresentOut = SWEET_PO_UBWC;
				return;
			}
		}
	}


	if (!fConsolePaused) {
		int quiet = 0;
		fConsolePaused = true;
		if (PE_parse_boot_argn("sweetfb_noconsole", &quiet, sizeof(quiet)) && quiet != 0) {
			/* Not PE_initialize_console(kPEDisableScreen): its console switch
			 * writes the read-only-late cons_ops_index and panics. */
			(void)nami_rt_param_set(NAMI_RT_CONSOLE_MUTED, 1);
		}
	}

	/*
	 * 0947: once frames are fitted (GPU blit or CPU present), a swap that sets no layer (the others keep theirs)
	 * or only the panel's own surface changes nothing: it used to fall through to the crop copy below, which flips
	 * back to the first buffer and draws the cropped frame over the fitted ones: the tearing/flicker seen with
	 * the CPU present, and with the GPU path whenever it fell back.
	 */
	if (fGPU || fCpuXKey) {
		bool keep = mask == 0;
		if (!keep && !(mask & (mask - 1))) {
			uint32_t l = (uint32_t)__builtin_ctz(mask);
			uint32_t id = l < SWEET_FB_LAYERS ? get32(rec, 0x54 + 4 * l) : 0;
			keep = id == 0 || (fSurface != NULL && id == fSurface->id);
		}
		if (keep) {
			static uint32_t logs;
			if (logs < 4) {
				logs++;
				IOLog("SWEET FB: swap %u (layers %#x) kept the fitted frame on screen\n", get32(rec, 0x50), mask);
			}
			fPresentOut = SWEET_PO_KEEP;
			return;
		}
	}
	/* SYS-60: both fit paths program the panel's buffer or stride, so only on a known display */
	if (fHasHwDpu && (sweet_fbx & SWEET_FBX_CPUPRESENT) && presentCPU(rec)) {
		return;         /* 0946 */
	}
	if (fHasHwDpu && fbgpu_ready() && presentGPU(rec)) {
		return;
	}
	if (fGPU || fCpuXKey) {
		/* 0947: frames are fitted: a frame neither fit path takes is not cropped over them (see above) */
		static uint32_t logs;
		if (logs < 4) {
			logs++;
			IOLog("SWEET FB: swap %u (layers %#x) not fitted: the last frame stays\n", get32(rec, 0x50), mask);
		}
		fPresentOut = SWEET_PO_NOTFIT;
		return;
	}
	fbgpu_show_front(false);	/* 0905: the CPU copy below draws into the first panel buffer */
	if (nami_rt_param_get(NAMI_RT_DISPLAY_FIT_W)) {
		(void)nami_rt_param_set(NAMI_RT_DISPLAY_FIT_W, 0);        /* touch back to the crop mapping */
		(void)nami_rt_param_set(NAMI_RT_DISPLAY_FIT_X, 0);
		(void)nami_rt_param_set(NAMI_RT_DISPLAY_FIT_Y, 0);
		(void)nami_rt_param_set(NAMI_RT_DISPLAY_FIT_H, 0);
	}

	for (uint32_t layer = 0; layer < SWEET_FB_LAYERS; layer++) {
		uint32_t id = get32(rec, 0x54 + 4 * layer);
		const uint8_t *a = rec + 0x64 + 16 * layer;
		const uint8_t *b = rec + 0xc4 + 16 * layer;
		int32_t sx = (int32_t)get32(a, 0), sy = (int32_t)get32(a, 4);
		int32_t dx = (int32_t)get32(b, 0), dy = (int32_t)get32(b, 4);
		int32_t w = (int32_t)get32(b, 8), h = (int32_t)get32(b, 12);

		if (!(mask & (1u << layer)) || id == 0) {
			continue;
		}
		NamiSurface *s = (NamiSurface *)nami_surface_retain_by_id(id);
		if (sweet_fb_swaps_logged < 16) {
			sweet_fb_swaps_logged++;
			IOLog("SWEET FB: swap %u layer %u surface %u %ux%u fmt 0x%x bpr %u a %d,%d %ux%u b %d,%d %dx%d\n",
			    get32(rec, 0x50), layer, id, s ? s->width : 0, s ? s->height : 0,
			    s ? s->pixelFormat : 0, s ? s->bytesPerRow : 0, sx, sy, get32(a, 8),
			    get32(a, 12), dx, dy, w, h);
		}
		if (s == NULL || s == fSurface) {
			OSSafeReleaseNULL(s);
			continue;
		}
		uintptr_t src = nami_surface_kernel_address(s);
		uint32_t bpe = s->bytesPerElement ? s->bytesPerElement : 4;
		if (w <= 0 || h <= 0) {
			w = (int32_t)s->width;
			h = (int32_t)s->height;
		}
		if (sx < 0 || sy < 0) {
			sx = sy = 0;
		}
		if (dx < 0 || dy < 0) {
			dx = dy = 0;
		}
		/* Logical (presented) display coordinates -> panel coordinates. */
		dx -= fOffX;
		dy -= fOffY;
		if (dx < 0) {
			sx -= dx;
			w += dx;
			dx = 0;
		}
		if (dy < 0) {
			sy -= dy;
			h += dy;
			dy = 0;
		}
		if (w > (int32_t)s->width - sx) {
			w = (int32_t)s->width - sx;
		}
		if (h > (int32_t)s->height - sy) {
			h = (int32_t)s->height - sy;
		}
		if (w > (int32_t)fWidth - dx) {
			w = (int32_t)fWidth - dx;
		}
		if (h > (int32_t)fHeight - dy) {
			h = (int32_t)fHeight - dy;
		}
		uint64_t last = (uint64_t)s->offset + (uint64_t)(sy + h - 1) * s->bytesPerRow +
		    (uint64_t)(sx + w) * 4;
		if (w <= 0 || h <= 0 || s->elementWidth != 1 || s->elementHeight != 1 ||
		    s->memory == NULL || last > s->memory->getLength()) {
			src = 0;
		}
		if (src != 0 && bpe == 4) {
			for (int32_t y = 0; y < h; y++) {
				copyRow((uint32_t)dx, (uint32_t)(dy + y),
				    (const uint32_t *)(src + s->offset + (uint64_t)(sy + y) * s->bytesPerRow + (uint64_t)sx * 4),
				    (uint32_t)w);
			}
		}
		s->release();
	}
}

bool
IOMobileFramebufferUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type)) {
		return false;
	}
	fTask = owningTask;
	fPid = proc_selfpid();  /* 0994 */
	fFrameInfoQueue = NULL;
	fFrameInfoPort = MACH_PORT_NULL;
	fFrameInfoShq = false;
	fFrameInfoTwoKey = false;
	return true;
}

bool
IOMobileFramebufferUserClient::start(IOService *provider)
{
	fFB = OSDynamicCast(AppleCLCD, provider);
	if (fFB == NULL || !IOUserClient::start(provider)) {
		return false;
	}
	fFB->addClient(this);
	return true;
}

IOReturn
IOMobileFramebufferUserClient::clientClose(void)
{
	if (fFB != NULL && fPid != 0) {
		const char *was = NULL;
		sweet_wk_lock_enter();
		if (fPid == sweet_wk.iosPid && sweet_wk.ios >= 0) {
			was = sweet_wk_ios_name_locked();
			sweet_wk.ios = -1;      /* 1264: a backboardd restart */
		}
		sweet_wk_lock_exit();
		if (was != NULL) {
			IOLog("SWEET FB: wakefix (1264): pid %d closed: iOS display state unknown (was %s)\n", fPid, was);
		}
	}
	if (fFB != NULL) {
		fFB->removeClient(this);
		IOLockLock(fFB->fLock);
		mach_port_t old = fPort;
		fPort = MACH_PORT_NULL;
		mach_port_t oldFi = fFrameInfoPort;
		fFrameInfoPort = MACH_PORT_NULL;
		IOSharedDataQueue *q = fFrameInfoQueue;
		fFrameInfoQueue = NULL;
		if (q != NULL) {
			q->setNotificationPort(MACH_PORT_NULL);
		}
		IOLockUnlock(fFB->fLock);
		OSSafeReleaseNULL(q);
		if (old != MACH_PORT_NULL) {
			releaseNotificationPort(old);
		}
		if (oldFi != MACH_PORT_NULL) {
			releaseNotificationPort(oldFi);
		}
	}
	terminate();
	return kIOReturnSuccess;
}

IOReturn
IOMobileFramebufferUserClient::registerNotificationPort(mach_port_t port, UInt32 type,
    __unused io_user_reference_t refCon)
{
	if (type == SWEET_FB_NOTIFY_FRAMEINFO && fFrameInfoShq) {
		IOSharedDataQueue *newQ = NULL;
		IOLockLock(fFB->fLock);
		bool need = (fFrameInfoQueue == NULL);
		IOLockUnlock(fFB->fLock);
		if (need) {
			newQ = IOSharedDataQueue::withCapacity(0x4000);
		}
		IOLockLock(fFB->fLock);
		if (fFrameInfoQueue == NULL && newQ != NULL) {
			fFrameInfoQueue = newQ;
			newQ = NULL;
		}
		mach_port_t oldFi = fFrameInfoPort;
		fFrameInfoPort = port;
		if (fFrameInfoQueue != NULL) {
			fFrameInfoQueue->setNotificationPort(port);
		}
		IOLockUnlock(fFB->fLock);
		OSSafeReleaseNULL(newQ);
		if (oldFi != MACH_PORT_NULL) {
			releaseNotificationPort(oldFi);
		}
		return kIOReturnSuccess;
	}
	mach_port_t old;
	IOLockLock(fFB->fLock);
	old = fPort;
	fPort = port;
	IOLockUnlock(fFB->fLock);
	if (old != MACH_PORT_NULL) {
		releaseNotificationPort(old);
	}
	return kIOReturnSuccess;
}

IOReturn
IOMobileFramebufferUserClient::clientMemoryForType(UInt32 type, __unused IOOptionBits *options,
    IOMemoryDescriptor **memory)
{
	if (type == SWEET_FB_NOTIFY_FRAMEINFO) {
		IOMemoryDescriptor *md = NULL;
		IOLockLock(fFB->fLock);
		if (fFrameInfoQueue != NULL) {
			md = fFrameInfoQueue->getMemoryDescriptor();
		}
		IOLockUnlock(fFB->fLock);
		if (md == NULL) {
			return kIOReturnNotReady;
		}
		*memory = md;
		return kIOReturnSuccess;
	}
	return kIOReturnUnsupported;
}

/* Called with the framebuffer lock held. */
void
IOMobileFramebufferUserClient::notify(uint32_t type, const uint64_t *values, uint32_t count)
{
	OSAsyncReference64 ref;

	if (type >= SWEET_FB_NOTIFY_TYPES || fFunc[type] == 0 || fPort == MACH_PORT_NULL) {
		return;
	}
	bzero(ref, sizeof(ref));
	setAsyncReference64(ref, fPort, (mach_vm_address_t)fFunc[type], fRefcon[type], fTask);
	IOReturn r = sendAsyncResult64WithOptions(ref, kIOReturnSuccess, (io_user_reference_t *)values, count,
	    kIOUserNotifyOptionCanDrop);
	SWEET_TRACE(SWT_NOTIFY, type, fPid, r, count > 0 ? values[0] : 0);      /* 0994: r != 0: dropped */
}

static uint64_t sweet_fb_logged[2];     /* selectors already logged (< 128; 0943: each once) */

IOReturn
IOMobileFramebufferUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    __unused IOExternalMethodDispatch *dispatch, __unused OSObject *target,
    __unused void *reference)
{
	IOReturn ret = kIOReturnSuccess;
	uint64_t out[2] = { 0, 0 };
	uint32_t outCount = 0;
	bool structDone = false;        /* 0943: structureOutput filled in, not to be zeroed */
	uint32_t traceSwap = 0;         /* 0994 */
	const char *cmNote = NULL;      /* 1116 */
	SWEET_TRACE_START(SWT_IOMFB_SEL, selector, args->scalarInputCount > 0 ? args->scalarInput[0] : 0,
	    args->scalarInputCount > 1 ? args->scalarInput[1] : 0, args->structureInputSize);

	switch (selector) {
	case kSweetFBGetLayerDefaultSurface:
		if (fFB->fWantGPU || nami_surface_scan_mode() != 0) {
			/*
			 * DSP-02: never hand the live linear panel buffer (fSurface) back
			 * to CoreAnimation as a default framebuffer when GPU present or
			 * direct scanout is enabled. At 1125x2436 CA ignored it for size
			 * mismatch; at native 1080x2340 it matches, making CA alternate
			 * between the panel buffer and a UBWC scanSlot surface.
			 */
			ret = kIOReturnUnsupported;
			break;
		}
		out[0] = (mach_port_name_t)nami_surface_port_in_task(fFB->fSurface, fTask);
		outCount = 1;
		break;
	case kSweetFBSwapBegin: {
		uint64_t ptAbs = __improbable(nami_rt_param_get(NAMI_RT_PACE_TRACE)) ? mach_absolute_time() : 0;    /* 1113 */
		IOLockLock(fFB->fLock);
		out[0] = ++fFB->fSwapID;
		IOLockUnlock(fFB->fLock);
		if (ptAbs != 0) {
			sweet_pt_begin((uint32_t)out[0], ptAbs);
		}
		outCount = 1;
		sweet_swaptrace('B', (uint32_t)out[0]);  /* 0987 */
		break;
	}
	case kSweetFBSwapEnd: {
		uint8_t rec[SWEET_FB_SWAP_REC_SIZE];
		/* iOS 16 SwapEnd is 0x46c (+0), iOS 26 is 0x588/0x6e0 (+0x48), iOS 27.3 (24C69) is 0x830 (+0x88). */
		size_t off = (args->structureInputSize >= 0x830) ? 0x88 :
		             (args->structureInputSize >= 0x588) ? 0x48 : 0;
		if (args->structureInputDescriptor != NULL ||
		    args->structureInputSize < off + SWEET_FB_SWAP_REC_SIZE) {
			ret = kIOReturnBadArgument;
			break;
		}
		memcpy(rec, (const uint8_t *)args->structureInput + off, sizeof(rec));
		IOLockLock(fFB->fLock);
		sweet_swap_layers_fill(rec);    /* 1262 */
		IOLockUnlock(fFB->fLock);
		sweet_swaptrace('E', get32(rec, 0x50));  /* 0987 */
		traceSwap = get32(rec, 0x50);   /* 0994 */
		fFB->swap(rec);
		break;
	}
	case kSweetFBGetID:
		out[0] = 0;
		outCount = 1;
		break;
	case kSweetFBGetDisplaySize:
		out[0] = fFB->fLogicalW;
		out[1] = fFB->fLogicalH;
		outCount = 2;
		break;
	case kSweetFBIsMainDisplay:
		out[0] = 1;
		outCount = 1;
		break;
	case kSweetFBGetDotPitch:
		out[0] = fFB->fDotPitch ? fFB->fDotPitch : SWEET_FB_DOT_PITCH;
		outCount = 1;
		break;
	case kSweetFBSetCanvasSize:
		if (args->scalarInputCount >= 2) {
			if (!fFB->applyCanvasSize((uint32_t)args->scalarInput[0], (uint32_t)args->scalarInput[1], "IOMFBSetCanvasSize")) {
				ret = kIOReturnBadArgument;
			}
		}
		break;
	case kSweetFBSupportedFrameInfo:
		/* DSP-08/GPU-26: InfoKeyInitialize asks index 0, 1, .. until count; bit 16 = 2 keys, bit 32 = IOSharedDataQueue mode 1. */
		if ((sweet_frame_info & 1) && args->scalarInputCount >= 1 &&
		    args->structureOutputDescriptor == NULL && args->structureOutput != NULL && args->structureOutputSize >= 64) {
			bool twoKey = (sweet_frame_info & 16) != 0;
			bool shq = (sweet_frame_info & 32) != 0;
			uint32_t kcount = twoKey ? (uint32_t)SWEET_FI_KEYS2 : (uint32_t)SWEET_FI_KEYS;
			if (args->scalarInput[0] < kcount) {
				const char *const *tbl = twoKey ? sweet_fi_keys2 : sweet_fi_keys;
				if (shq && fFrameInfoQueue == NULL) {
					IOSharedDataQueue *newQ = IOSharedDataQueue::withCapacity(0x4000);
					IOLockLock(fFB->fLock);
					if (fFrameInfoQueue == NULL && newQ != NULL) {
						fFrameInfoQueue = newQ;
						newQ = NULL;
					}
					IOLockUnlock(fFB->fLock);
					OSSafeReleaseNULL(newQ);
				}
				IOLockLock(fFB->fLock);
				fFrameInfoTwoKey = twoKey;
				fFrameInfoShq = shq && (fFrameInfoQueue != NULL);
				uint32_t mode = fFrameInfoShq ? 1u : 0u;
				IOLockUnlock(fFB->fLock);
				bzero(args->structureOutput, args->structureOutputSize);
				strlcpy((char *)args->structureOutput, tbl[args->scalarInput[0]], 64);
				structDone = true;
				out[0] = kcount;
				out[1] = mode;
				outCount = 2;
			}
		}
		break;
	case kSweetFBChangeFrameInfo:
		if (args->scalarInputCount >= 2) {
			IOLockLock(fFB->fLock);
			fFrameInfoMask = args->scalarInput[1];
			IOLockUnlock(fFB->fLock);
			char name[32];
			proc_selfname(name, sizeof(name));
			IOLog("SWEET FB: %s frame info [%#llx] mask %#llx\n", name, args->scalarInput[0], args->scalarInput[1]);
		}
		break;
	case kSweetFBNotifications:
		if (args->scalarInputCount >= 3 && args->scalarInput[2] < SWEET_FB_NOTIFY_TYPES) {
			uint32_t type = (uint32_t)args->scalarInput[2];
			IOLockLock(fFB->fLock);
			fFunc[type] = args->scalarInput[0];
			fRefcon[type] = args->scalarInput[1];
			IOLockUnlock(fFB->fLock);
			if (type == SWEET_FB_NOTIFY_VSYNC && args->scalarInput[0] != 0) {
				fFB->vidleKick();       /* 1310: a vsync client: ticks again */
			}
			char name[32];
			proc_selfname(name, sizeof(name));
			IOLog("SWEET FB: %s notifications type %u %s\n", name, type,
			    args->scalarInput[0] ? "on" : "off");
		}
		break;
	case kSweetFBRequestPowerChange:
		if (args->scalarInputCount >= 1) {
			bool off = args->scalarInput[0] == 0;
			bool resumeVsync = false;
			bool powerChanged = false;
			bool blanking = off && (nami_rt_param_get(NAMI_RT_FB_SLEEP_BLANK) & 1);
			if (blanking) {
				/* DSP-17: blank OLED (DCS 0x28 + 0x51 0) BEFORE leaving direct scanout so no stale buffer flashes */
				fFB->sleepBlank(true);
				fFB->sleepBlankWaitOff();
			}
			(void)nami_rt_param_set(NAMI_RT_DISPLAY_OFF, off ? 1u : 0u);
			__asm__ volatile("dsb ishst" ::: "memory");
			IOLockLock(fFB->fLock);
			if (off != fFB->fPowerOff) {
				powerChanged = true;
				fFB->fPowerOff = off;
				fFB->fFadeStep = blanking ? 7 : 0;
				if (off) {
					fFB->fDirty = false;
					fFB->fPendingValid = false;
					if (fFB->fSwapQ && fFB->fQn != 0) {
						fFB->fQn = 0;
						IOLockWakeup(fFB->fLock, &fFB->fQn, true);
					}
				} else {
					/* DSP-17: never resurrect stale pre-sleep fPending on iOS wake; wait for fresh wake swap */
					fFB->fDirty = false;
					resumeVsync = fFB->fVsyncPaused;
					fFB->fVsyncPaused = false;
					if (sweet_cm_st.touched) {
						sweet_cm_kick_locked(fFB);      /* 1116: PCC again, in case the display power lost it */
					}
				}
			}
			IOLockUnlock(fFB->fLock);
			if (!off) {
				(void)nami_pm_event(NAMI_PM_WAKE_STAGE, 2);    /* PWR-20 */
				/* DSP-17: arm wake-frame gate before vsync resumes (and start DCS 0x11 early if in Sleep In) */
				fFB->sleepBlank(false, true);
			}
			if (resumeVsync) {
				fFB->resumeVsync();
			}
			fFB->vidleKick();       /* 1310: off pauses vsync; on restarts ticks */
			nami_fb_hw_notify_display_changed();
			nami_sensors_wake();
			if (powerChanged) {
				sweet_hid_touch_set_ready(!off);
			}
			(void)nami_pm_event(NAMI_PM_NOTIFY_DISPLAY, off ? 1 : 0);
			if (off) {
				/* DSP-17: clear buffer 0 to pure black and point panel buffer at it while panel is blanked */
				if (sweet_scan_live()) {
					if (blanking) {
						if (fFB->fPixels != 0) {
							bzero((void *)fFB->fPixels, (size_t)fFB->fRowBytes * fFB->fHeight);
							__asm__ volatile("dsb sy" ::: "memory");
						}
						nami_fb_hw_panel_reset_front();
					}
					sweet_scan_leave(fFB, "display off");
				} else if (blanking) {
					fbgpu_show_front(false);
					if (fFB->fPixels != 0) {
						bzero((void *)fFB->fPixels, (size_t)fFB->fRowBytes * fFB->fHeight);
						__asm__ volatile("dsb sy" ::: "memory");
					}
				}
			}
			sweet_wk_ios(off, proc_selfpid());     /* 1264 */
			IOLog("SWEET FB: display %s\n", off ? "off" : "on");
			if (blanking) {
				fFB->sleepBlankAllowSlpIn();
			} else if (off) {
				fFB->sleepBlank(true, false);
			}
			nami_bio_kbackend_ctl(NAMI_BIO_KB_DISPLAY, off);        /* 1235: SweetMesa screen-off Touch ID wake */
		}
		break;
	case kSweetFBGetCurrentAbsoluteTime:
		/* 0943 (sweetfbx & 1): was 0 through the default case */
		if (sweet_fbx & SWEET_FBX_MODES) {
			out[0] = (sweet_vsync_cont & 2) ? mach_continuous_time() : mach_absolute_time();     /* PWR-12 */
			outCount = 1;
		}
		break;
	case kSweetFBGetBlock:
		/* 0943 (sweetfbx & 1): block 0x40 = the current mode: colour and timing ids at +4 */
		if ((sweet_fbx & SWEET_FBX_MODES) && args->structureOutputDescriptor == NULL && args->structureOutput != NULL &&
		    args->scalarInputCount >= 1 && args->scalarInput[0] == 0x40 && args->structureOutputSize >= 12) {
			bzero(args->structureOutput, args->structureOutputSize);
			uint32_t ids[2] = { SWEET_FB_COLOR_ID, SWEET_FB_TIMING_ID };
			memcpy((uint8_t *)args->structureOutput + 4, ids, sizeof(ids));
			structDone = true;
		} else {
			ret = kIOReturnUnsupported;
		}
		break;
	case kSweetFBSwapWait:
		sweet_swaptrace('W', args->scalarInputCount >= 1 ? (uint32_t)args->scalarInput[0] : 0);  /* 0987 */
		/* 0976: with the direct scanout, until that swap is on screen (50 ms at most) */
		if (sweet_scan_live() && args->scalarInputCount >= 1) {
			static uint32_t logs;
			uint32_t id = (uint32_t)args->scalarInput[0], last = fFB->fSwapID;
			if (logs < 4) {
				logs++;
				IOLog("SWEET SCANOUT: SwapWait scalars %u: %#llx %#llx (last swap %u)\n", args->scalarInputCount,
				    args->scalarInput[0], args->scalarInputCount > 1 ? args->scalarInput[1] : 0, last);
			}
			if ((uint32_t)(last - id) < 16) {
				if ((sweet_scan.tribuf || (sweet_scan_adapt && sweet_scan.adaptActive)) && args->scalarInputCount >= 2 && (args->scalarInput[1] & 0x80000000ULL)) {
					ret = sweet_scan_poll(fFB, id);         /* 0996 */
				} else {
					sweet_scan_wait(fFB, id);
				}
			}
		} else if ((sweet_fb_early_retire & 4) && args->scalarInputCount >= 2 &&
		    (args->scalarInput[1] & 0x80000000ULL)) {
			ret = fFB->erPoll((uint32_t)args->scalarInput[0]);      /* 1035 */
		}
		sweet_swaptrace('w', args->scalarInputCount >= 1 ? (uint32_t)args->scalarInput[0] : 0);  /* 0987 */
		if (__improbable(nami_rt_param_get(NAMI_RT_PACE_TRACE) & 4)) {
			sweet_pt_wait(ret);     /* 1114: CA's can_update_ poll and its answer */
		}
		break;
	/*
	 * 1116: colour management (see sweet_cm_st). With kern.sweet_cm 0 the answers are as before 1116 (success, outputs
	 * zero-filled below); 55/17/50 are only stored.
	 */
	case kSweetFBSetMatrix:
		if (args->scalarInputCount >= 1 && args->structureInputDescriptor == NULL && args->structureInput != NULL &&
		    args->structureInputSize >= 72) {
			int64_t m[9];
			memcpy(m, args->structureInput, sizeof(m));
			cmNote = sweet_cm_set_matrix(fFB, (uint32_t)args->scalarInput[0], m);
		}
		break;
	case kSweetFBGetMatrix:
		if ((sweet_cm & 1) && args->structureOutputDescriptor == NULL && args->structureOutput != NULL &&
		    args->structureOutputSize >= 72) {
			int64_t m[9];
			sweet_cm_get_matrix(fFB, args->scalarInputCount ? (uint32_t)args->scalarInput[0] : 9, m, &cmNote);
			bzero(args->structureOutput, args->structureOutputSize);
			memcpy(args->structureOutput, m, sizeof(m));
			structDone = true;
		}
		break;
	case kSweetFBSetGammaTable:
		if (args->structureInputDescriptor == NULL && args->structureInput != NULL && args->structureInputSize > 0) {
			uint32_t n = args->structureInputSize < SWEET_CM_GAMMA_BYTES ? args->structureInputSize : SWEET_CM_GAMMA_BYTES;
			IOLockLock(fFB->fLock);
			bzero(sweet_cm_st.gamma, sizeof(sweet_cm_st.gamma));
			memcpy(sweet_cm_st.gamma, args->structureInput, n);
			sweet_cm_st.gammaSize = n;
			IOLockUnlock(fFB->fLock);
			cmNote = "(stored; GC not written)";
		}
		break;
	case kSweetFBGetGammaTable:
		if ((sweet_cm & 1) && args->structureOutputDescriptor == NULL && args->structureOutput != NULL) {
			IOLockLock(fFB->fLock);
			bzero(args->structureOutput, args->structureOutputSize);
			uint32_t n = sweet_cm_st.gammaSize < args->structureOutputSize ? sweet_cm_st.gammaSize : args->structureOutputSize;
			memcpy(args->structureOutput, sweet_cm_st.gamma, n);
			IOLockUnlock(fFB->fLock);
			structDone = true;
			cmNote = n ? "(the stored table)" : "(zeros: no table set yet)";
		}
		break;
	case kSweetFBSetBrightnessCorrection:
		if (args->scalarInputCount >= 1) {
			sweet_cm_st.bc = (uint32_t)args->scalarInput[0];
		}
		break;
	case kSweetFBSetParameter:
		if (args->scalarInputCount >= 1 && args->scalarInput[0] == kSweetFBParamDisplayEdr &&
		    args->structureInputDescriptor == NULL && args->structureInput != NULL &&
		    args->structureInputSize >= sizeof(uint64_t)) {
			uint64_t factor_q16 = 0;
			memcpy(&factor_q16, args->structureInput, sizeof(factor_q16));
			sweet_edr_set_display_factor(factor_q16);
		}
		break;
	default:
		break;
	}

	for (uint32_t i = 0; i < args->scalarOutputCount; i++) {
		args->scalarOutput[i] = i < outCount ? out[i] : 0;
	}
	if (!structDone && args->structureOutputDescriptor == NULL && args->structureOutput != NULL) {
		bzero(args->structureOutput, args->structureOutputSize);
	}
	SWEET_TRACE_END(SWT_IOMFB_SEL, selector, ret, out[0], traceSwap);      /* 0994 */
	if (__improbable(sweet_cm_trace & 1)) {
		sweet_cm_trace_sel(selector, args, ret, cmNote);        /* 1116 */
	}
	if ((sweet_bl_trace & 2) && selector != kSweetFBSwapBegin && selector != kSweetFBSwapEnd &&
	    selector != kSweetFBSwapWait && selector != kSweetFBGetCurrentAbsoluteTime &&
	    selector != kSweetFBNotifications) {         /* 1100: 72 toggles the vsync callback ~20 times a second */
		uint32_t dropped = 0;
		if (sweet_blt_take(&dropped)) {         /* 1099 */
			char name[32];
			proc_selfname(name, sizeof(name));
			if (dropped != 0) {
				IOLog("SWEET BLT: (%u lines dropped by the rate limit)\n", dropped);
			}
			IOLog("SWEET BLT: %s[%d] IOMFB sel %u in %u/%u [%#llx %#llx] out %u/%u [%#llx] -> 0x%x\n", name,
			    proc_selfpid(), selector, args->scalarInputCount, args->structureInputSize,
			    args->scalarInputCount ? args->scalarInput[0] : 0ULL,
			    args->scalarInputCount > 1 ? args->scalarInput[1] : 0ULL, args->scalarOutputCount,
			    args->structureOutputSize, args->scalarOutputCount ? args->scalarOutput[0] : 0ULL, ret);
		}
	}
	if (selector >= 128 || !(sweet_fb_logged[selector / 64] & (1ULL << (selector % 64)))) {
		if (selector < 128) {
			sweet_fb_logged[selector / 64] |= 1ULL << (selector % 64);
		}
		char name[32];
		proc_selfname(name, sizeof(name));
		IOLog("SWEET FB: %s sel %u in %u/%u [%#llx] out %u/%u -> 0x%x\n", name, selector,
		    args->scalarInputCount, args->structureInputSize, args->scalarInputCount ? args->scalarInput[0] : 0ULL,
		    args->scalarOutputCount, args->structureOutputSize, ret);
	}
	return ret;
}

#include "nami_startup.h"
#include "nami_poke.h"
static const struct nami_display_ops sweet_fb_display_ops = {
	NAMI_OPS_INIT(NAMI_DISPLAY_OPS_ABI_VERSION, struct nami_display_ops),
	.logical_size      = sweet_fb_logical_size,
	.pace_trace_touch  = sweet_pace_trace_touch,
	.touch_trace_event = sweet_touch_trace_event,
};

/* what this driver does for the GPU driver; flip stays NULL on a display whose registers it does not know */
static struct nami_display_gpu_ops sweet_fb_gpu_ops = {
	NAMI_OPS_INIT(NAMI_DISPLAY_GPU_OPS_ABI_VERSION, struct nami_display_gpu_ops),
	.submit_gate        = sweet_scan_submit_gate,
	.direct_scanout     = sweet_scan_geom_active,
	.surfaces_wait      = sweet_scan_wait_surfaces,
	.gpu_progress       = sweet_scan_gpu_kick,
	.touch_trace_submit = sweet_touch_trace_submit,
	.pace_trace_submit  = sweet_pace_trace_submit,
	.swap_trace         = sweet_swaptrace,
};

static bool
sweet_fb_gpu_flip(uint64_t from_pa, uint64_t to_pa)
{
	return nami_fb_hw_flip(from_pa, to_pa);
}

static int
sweet_fb_gpu_flip_state(void)
{
	return nami_fb_hw_flip_state();
}

static void
sweet_fb_register_hooks(void)
{
	nami_display_register(&sweet_fb_display_ops);
	if (nami_fb_hw_has_flip()) {
		sweet_fb_gpu_ops.flip       = sweet_fb_gpu_flip;
		sweet_fb_gpu_ops.flip_state = sweet_fb_gpu_flip_state;
	}
	nami_display_gpu_register(&sweet_fb_gpu_ops);
	nami_poke_register_p_fallback(sweet_fb_cmd);
}
NAMI_STARTUP_ENTRY(45, "fb_hooks", sweet_fb_register_hooks);

/* ==========================================================================
 * Generic nami.display.* sysctls (moved from qcom/nami_fb_sysctl.c, SYS-79c)
 * ========================================================================== */
extern "C" {

static int
sysctl_sweet_surfkeep SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, (int)nami_surface_get_param(NAMI_SURF_PARAM_KEEP_ROW),
	    sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > 2) {
		return EINVAL;
	}
	(void)nami_surface_set_param(NAMI_SURF_PARAM_KEEP_ROW, (uint32_t)value);
	printf("SWEET SURF: surfkeep %d (%s; new surfaces)\n", value, value == 2 ? "1096: archive-decode surfaces keep their row" :
	    value == 1 ? "1258: recorded key sets keep their row" : "every row 64-aligned");
	return 0;
}
SYSCTL_PROC(_nami_display, OID_AUTO, surfkeep, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_surfkeep, "I", "SWEET SURF: explicit rows kept: 0 none, 1 <= 9 keys (1258), 2 CA archive decode only (1096, default)");

static int
sysctl_sweet_surfpad SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, (int)nami_surface_get_param(NAMI_SURF_PARAM_PAD_ROWS),
	    sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > 1) {
		return EINVAL;
	}
	(void)nami_surface_set_param(NAMI_SURF_PARAM_PAD_ROWS, (uint32_t)value);
	printf("SWEET SURF: surfpad %d (1096: allocations padded to 4-row groups; new surfaces)\n", value);
	return 0;
}
static int
sysctl_sweet_surfpad_grew SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	uint32_t v = nami_surface_get_param(NAMI_SURF_PARAM_PAD_GREW);
	return SYSCTL_OUT(req, &v, sizeof(v));
}
SYSCTL_PROC(_nami_display, OID_AUTO, surfpad, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_surfpad, "I", "SWEET SURF: pad allocations to whole 4-row groups for GMEM 16x4 blits (1096, default 1)");
SYSCTL_PROC(_nami_display, OID_AUTO, surfpad_grew, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_surfpad_grew, "IU", "SWEET SURF: surfaces whose allocation grew by kern.sweet_surfpad (1096)");

static int
sysctl_sweet_surfalign_limits SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	uint32_t cur = nami_surface_get_param(NAMI_SURF_PARAM_ALIGN_LIMITS);
	int error = nami_kpi_sysctl_io_number(req, (int)cur, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > 65536 || (value > 1 && (value & (value - 1)) != 0)) {
		return EINVAL;
	}
	(void)nami_surface_set_param(NAMI_SURF_PARAM_ALIGN_LIMITS, (uint32_t)value);
	printf("SWEET SURF: surfalign_limits %d: selector 13 answers row mask %u (1096; processes that start IOSurface now)\n",
	    value, nami_surface_get_param(NAMI_SURF_PARAM_LIMITS_MASK));
	return 0;
}
SYSCTL_PROC(_nami_display, OID_AUTO, surfalign_limits, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_surfalign_limits, "I",
    "SWEET SURF: IOSurface limits row alignment: 1 = 0159's (64, default), 0 = none, 2^n = that (1096)");

static int
sysctl_sweet_fb_early_retire SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, sweet_fb_early_retire, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > 7) {
		return EINVAL;
	}
	sweet_fb_early_retire = value;
	printf("SWEET FB: early retire %d (1 tick at ring, 2 rekick, 4 honest SwapWait poll)\n", value);
	return 0;
}
SYSCTL_PROC(_nami_display, OID_AUTO, fb_early_retire, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_fb_early_retire, "I", "SWEET FB: early swap retire mask (1 tick, 2 rekick, 4 SwapWait poll)");

static int
sysctl_sweet_fb_knob SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1)
	int k = arg2;
	int value = (int)sweet_fb_knob_get(k), changed = 0;
	int error = nami_kpi_sysctl_io_number(req, value, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || (k == 2 && value == 0)) {
		return EINVAL;
	}
	sweet_fb_knob_set(k, (uint32_t)value);
	return 0;
}
SYSCTL_PROC(_nami_display, OID_AUTO, swapdone, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_fb_knob, "I", "SWEET FB: swapdone mask (1 tick at swap done, 2 trace) = p swapdone");
SYSCTL_PROC(_nami_display, OID_AUTO, pace, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 1, sysctl_sweet_fb_knob, "I", "SWEET FB: pace mode = p pace N");
SYSCTL_PROC(_nami_display, OID_AUTO, pace_min, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 2, sysctl_sweet_fb_knob, "I", "SWEET FB: pace min interval in us (>0) = p pace MODE MIN");

static int sweet_vsync_lock = 1;
SYSCTL_INT(_nami_display, OID_AUTO, scan_adapt, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_scan_adapt, 0,
    "SWEET SCANOUT: 1 (default) double buffer when on time, 3rd buffer after a miss");
static int
sysctl_sweet_vsync_lock SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, sweet_vsync_lock, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > 1) {
		return EINVAL;
	}
	error = sweet_fb_vsync_lock(value);
	if (error == 0) {
		sweet_vsync_lock = value;
	}
	return error;
}
SYSCTL_PROC(_nami_display, OID_AUTO, vsync_lock, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_vsync_lock, "I", "SWEET FB: vsync ticks + IOMFBDisplayRefresh on the measured panel period (0995 mask 7)");

SYSCTL_UINT(_nami_display, OID_AUTO, frame_info, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_frame_info, 0,
    "SWEET FB: CA frame info: 1 offer, 2 send, 4 TE=first, 8 1/16, 16 2-key, 32 IOSharedDataQueue, 64 median15, 128 FramePhase, 256 TE-PLL, 512 req=pres");
SYSCTL_INT(_nami_display, OID_AUTO, frame_info_shift_us, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_frame_info_shift_us, 0,
    "SWEET FB: report Presentation_time this many us earlier (signed; CA's CADisplayTimer phase follows, DSP-08)");
SYSCTL_UINT(_nami_display, OID_AUTO, relbuf_info, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_relbuf_info, 0,
    "GPU-26: 1 = send type-7 RelbufInfo (SupportRelbufInfoCb) so CA skips kern_SwapWait polling");

static int
sysctl_sweet_vsyncphase SYSCTL_HANDLER_ARGS
{
#pragma unused(arg2)
	uint32_t *var = (uint32_t *)arg1;
	int value = 0, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, (int)*var, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > 100000000) {
		return EINVAL;
	}
	*var = (uint32_t)value;
	printf("SWEET FB: %s %d (1049: vsync phase %u us, grid %u: 0 auto, <= 1000 Hz, else ns)\n", oidp->oid_name, value,
	    sweet_vsyncphase, sweet_vsyncphase_grid);
	return 0;
}
SYSCTL_PROC(_nami_display, OID_AUTO, vsyncphase, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    &sweet_vsyncphase, 0, sysctl_sweet_vsyncphase, "I", "SWEET FB: vsync ticks US before CA's display-link grid (0 off)");
SYSCTL_PROC(_nami_display, OID_AUTO, vsyncphase_grid, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    &sweet_vsyncphase_grid, 0, sysctl_sweet_vsyncphase, "I", "SWEET FB: 1049 grid: 0 auto, <= 1000 Hz, else ns");
SYSCTL_UINT(_nami_display, OID_AUTO, vsync_cont, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_vsync_cont, 0,
    "PWR-12: 1 (default) vsync notification host time as mach_continuous_time (CA's display clock), 0 mach_absolute_time "
    "(before PWR-12; stale frames after an AP system sleep); 2 also GetCurrentAbsoluteTime continuous");

SYSCTL_UINT(_nami_display, OID_AUTO, bl_min, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_bl_min, 0,
    "USR-03: minimum DCS 0x51 panel brightness level (4..1023, boot-arg sweetblmin=)");
SYSCTL_UINT(_nami_display, OID_AUTO, bl_trace, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_bl_trace, 0,
    "SWEET BLT: 1 backlight/AppleCLCD property reads+writes, 2 IOMFB user-client calls (1099)");
static int
sysctl_sweet_bl_fix SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = (int)nami_rt_param_get(NAMI_RT_BL_FIX), changed = 0;
	int error = nami_kpi_sysctl_io_number(req, value, sizeof(value), &value, &changed);
	if (error == 0 && changed) {
		(void)nami_rt_param_set(NAMI_RT_BL_FIX, (uint32_t)value);
		sweet_bl_fix_changed();
	}
	return error;
}
SYSCTL_PROC(_nami_display, OID_AUTO, bl_fix, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_sweet_bl_fix, "I",
    "1099: 1 IOMFBBrightnessLevel=factor, 2 boot 1.0, 4 ALS keep-alive, 8 cal-params, 16 fast-wake ALS, 32 TrueTone/BLR, 64 AAB curves");
SYSCTL_INT(_nami_display, OID_AUTO, present_honest, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_present_honest, 0,
    "SWEET FB 1260: 1 = only presents that drew count as shown (5 s stats, kern.sweet_fb_frames); 0 = every present");
SYSCTL_INT(_nami_display, OID_AUTO, present_nolayer, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_present_nolayer, 0,
    "SWEET FB 1261: 1 = a swap's layer naming no surface is off (not a layer), bits above 3 ignored; 0 = raw mask");
SYSCTL_INT(_nami_display, OID_AUTO, present_layers, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_present_layers, 0,
    "SWEET FB 1262: bit 0 = a swap keeps the layers it does not set and its 2-4 live layers are composited by the GPU (0 = one layer only); 1263: bit 1 (2) premultiplied blend, bit 2 (4) third panel buffer");

static int
sysctl_nami_fb_sleep_blank SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	uint32_t v = nami_rt_param_get(NAMI_RT_FB_SLEEP_BLANK);
	int changed = 0;
	int err = nami_kpi_sysctl_io_number(req, (int)v, sizeof(v), &v, &changed);
	if (err == 0 && changed) {
		(void)nami_rt_param_set(NAMI_RT_FB_SLEEP_BLANK, v);
	}
	return err;
}
SYSCTL_PROC(_nami_display, OID_AUTO, fb_sleep_blank, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, sysctl_nami_fb_sleep_blank, "IU",
    "SWEET FB 1186/1624: bit 0 = DCS 0x28 + backlight 0, bit 1 = MDP autorefresh pause + DCS 0x10/0x11 Sleep In/Out");
SYSCTL_UINT(_nami_display, OID_AUTO, wakefix, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_wakefix, 0,
    "SWEET FB 1264: bit 0 = power key 1.5 s after p disp on with iOS off (opt-in; races pa wake); "
    "bit 1 = klog watch (panel on with iOS off, swaps without frames); 0 = as before");
SYSCTL_QUAD(_nami_display, OID_AUTO, fb_frames, CTLFLAG_RD | CTLFLAG_LOCKED, &sweet_fb_frames,
    "SWEET FB: frames that reached the panel (panel-buffer shown + direct-scanout latched)");
SYSCTL_INT(_nami_display, OID_AUTO, fb_hz, CTLFLAG_RD | CTLFLAG_LOCKED, &sweet_fb_hz, 0, "SWEET FB: panel refresh, Hz");

static int sweet_fps_mode = -1;
static int
sweet_fps_get(void)
{
	if (sweet_fps_mode < 0) {
		uint32_t v = 2;
		PE_parse_boot_argn("sweetfps", &v, sizeof(v));
		sweet_fps_mode = (int)(v & 0xfu);
	}
	return sweet_fps_mode;
}
static int
sysctl_sweet_fps SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, sweet_fps_get(), sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > 15) {
		return EINVAL;
	}
	sweet_fps_mode = value;
	printf("SWEET FB: sweet_fps %d (SweetFPS.dylib mode: 0 off, 1 log, 2 rewrite [46,hz)->hz, +4 /var/tmp/sweetfps.log, +8 default)\n",
	    value);
	return 0;
}
SYSCTL_PROC(_nami_display, OID_AUTO, fps, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_fps, "I", "SWEET FB: SweetFPS.dylib CADisplayLink rate mode (0 off, 1 log, 2 rewrite to panel Hz)");

static int
sysctl_sweet_surf_inuse SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, nami_surface_inuse_mode(), sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	return nami_surface_inuse_set(value);
}
SYSCTL_PROC(_nami_display, OID_AUTO, surf_inuse, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_surf_inuse, "I", "SWEET SURF: IOSurface use counts (0 slots only, 1 all + GPU holds, +2 log, +4 no GPU, +8 lock waits)");

static void
sweet_pace_sb_refresh(void)
{
	int pid = -1;
	char nm[32] = "";
	task_t t = nami_prof_find_task("SpringBoard", 11, -1, &pid, nm, sizeof(nm));
	uint64_t tid = nami_pace_ctl(NAMI_PACE_OP_SET_SB, t);
	printf("SWEET PACE: SpringBoard pid %d main thread %llu (1114 scheduler accounting)\n", t != TASK_NULL ? pid : -1, tid);
}

static int
sysctl_sweet_pace_trace SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = (int)nami_rt_param_get(NAMI_RT_PACE_TRACE), changed = 0;
	int error = nami_kpi_sysctl_io_number(req, value, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > 15) {
		return EINVAL;
	}
	if (value & 4) {
		sweet_pace_sb_refresh();
	}
	(void)nami_rt_param_set(NAMI_RT_PACE_SCHED, (value & 4) ? 1u : 0u);
	(void)nami_rt_param_set(NAMI_RT_PACE_TRACE, (uint32_t)value);
	printf("SWEET PACE: trace %d (1113: 1 5 s lines, 2 slow lines; 1114: 4 ring + tick classes + threads + touch, "
	    "8 ring keeps every frame; kern.sweet_pace_dump=1 prints the ring)\n", value);
	return 0;
}
SYSCTL_PROC(_nami_display, OID_AUTO, pace_trace, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_sweet_pace_trace, "I",
    "SWEET PACE: 1 5 s lines, 2 slow lines (1113); 4 frame ring + ticks/threads/touch, 8 every frame (1114); default 0");

static int
sysctl_sweet_pace_dump SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, 0, sizeof(value), &value, &changed);
	if (error || !changed || value <= 0) {
		return error;
	}
	if (value == 2) {
		sweet_pace_sb_refresh();
	}
	uint32_t n = sweet_pace_dump();
	printf("SWEET PACE: dumped %u frames from the 1114 ring\n", n);
	return 0;
}
SYSCTL_PROC(_nami_display, OID_AUTO, pace_dump, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_sweet_pace_dump, "I",
    "SWEET PACE: write 1 to print the 1114 frame ring (2 also refreshes SpringBoard's thread id)");
SYSCTL_UINT(_nami_display, OID_AUTO, touch_trace, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_touch_trace, 0,
    "SWEET TOUCH: touch -> HID -> GPU submit -> SwapEnd -> latch stage trace (1107, default 1)");

SYSCTL_UINT(_nami_display, OID_AUTO, edr, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_edr, 0,
    "DSP-23/GPU-23: 1 (default) sel68 DisplayEdr SDR clamp (auto-yields to Metal OPT[55] true HDR); 2 legacy w30r 10s hold; 0 off");
SYSCTL_UINT(_nami_display, OID_AUTO, fb_recdiff, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_fb_recdiff, 0,
    "GPU-23: log the next N swaps' changed swap-record words (SWEET FBREC; EDR factor hunt), default 0");

static int
sysctl_sweet_cm_trace SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = (int)sweet_cm_trace, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, value, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > 3) {
		return EINVAL;
	}
	sweet_cm_trace = (uint32_t)value;
	printf("SWEET CM: trace %d (1116: 1 colour selectors + PCC commits, 2 DSPP/CTL0 dump now)\n", value);
	if (value & 2) {
		sweet_cm_ctl(2);
	}
	return 0;
}
SYSCTL_PROC(_nami_display, OID_AUTO, cm_trace, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_sweet_cm_trace, "I",
    "SWEET CM: 1 trace the IOMFB colour selectors and PCC commits, 2 dump DSPP0/1 + CTL0 once (1116, default 0)");

static int
sysctl_sweet_cm SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = (int)sweet_cm, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, value, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > 3) {
		return EINVAL;
	}
	sweet_cm = (uint32_t)value;
	sweet_cm_ctl(1);
	return 0;
}
SYSCTL_PROC(_nami_display, OID_AUTO, cm, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_sweet_cm, "I",
    "SWEET CM: 1 SetMatrix (sel 55) on DSPP0/1 PCC + GetMatrix/GetGammaTable read-back, +2 gamma-domain matrix (GPU-23); 0 PCC bypass (1116, default 3)");

static int
sysctl_sweet_scangate SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg2)
	int what = (int)(uintptr_t)arg1;
	int value = 0, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, sweet_scan_gate_get(what), sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > (what == 0 ? 4 : (what == 1 ? 2 : 1))) {
		return EINVAL;
	}
	return sweet_scan_gate_put(what, value);
}
SYSCTL_PROC(_nami_display, OID_AUTO, scangate_mode, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    (void *)0, 0, sysctl_sweet_scangate, "I", "SWEET SCANOUT: gate 0 back pressure, 1 CPU, 2 CP, 3 per surface (1105), 4 none (1109)");
SYSCTL_PROC(_nami_display, OID_AUTO, scangate_queue, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    (void *)2, 0, sysctl_sweet_scangate, "I", "SWEET SCANOUT: newer swaps queue behind a pending one (1110; default 1 since 1112, boot-arg sweetframeq=0: 0)");
SYSCTL_PROC(_nami_display, OID_AUTO, scangate_tribuf, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    (void *)1, 0, sysctl_sweet_scangate, "I", "SWEET SCANOUT: SwapWait polls 1 busy until latched (0996), 2 until off screen (1109; default 2 since 1112)");

static int
sysctl_nami_fast_abstime SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int v = (int)nami_rt_param_get(NAMI_RT_FAST_ABSTIME);
	int changed = 0;
	int err = nami_kpi_sysctl_io_number(req, v, sizeof(v), &v, &changed);
	if (err == 0 && changed) {
		(void)nami_rt_param_set(NAMI_RT_FAST_ABSTIME, (uint32_t)v);
	}
	return err;
}
SYSCTL_PROC(_nami_display, OID_AUTO, fast_abstime, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, sysctl_nami_fast_abstime, "I",
    "GPU-26: 1 = answer EL0 mach_absolute_time / mach_continuous_time traps in locore.s");

} /* extern "C" */
#endif /* SWEET */
