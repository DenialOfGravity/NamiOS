/*
 * redfin 1311: kernel stall detector (debug, observe-only). Core: osfmk/arm64/sweet_stall.c; sysctls:
 * bsd/dev/sweet_stall_ctl.c. Shared C/C++ interface (bsd/dev, osfmk/kern, iokit/Kernel/arm).
 *
 * Heartbeats: a periodic kernel thread calls sweet_stall_beat(ID, "tag") once per loop and SWEET_WHERE(ID, "tag")
 * before each step that can block or touch hardware (plain stores). sweet_stall_idle() before an untimed wait
 * (not watched until the next beat). MMIO breadcrumbs: sweet_mmio_enter(tag, pa) just before and sweet_mmio_exit()
 * just after a hardware access, any context (one slot per CPU for threads, one for interrupt context).
 */
#ifndef SWEET_STALL_H
#define SWEET_STALL_H
#include <stdbool.h>
#include <stdint.h>
#include "nami_runtime.h"
#ifdef __cplusplus
extern "C" {
#endif

enum {
	SWEET_STALL_TS = 0,     /* ts_thread, sweet_thermal.c (1 s) */
	SWEET_STALL_GOV,        /* cf_gov_thread_fn, sweet_cpufreq.c */
	SWEET_STALL_EDGE,       /* sweet_edge_tick thread_call, osfmk/kern/sched_clutch.c (5 s) */
	SWEET_STALL_GPU,        /* dcvs_thread, sweet_gpu.c */
	SWEET_STALL_SCAN,       /* sweet_scan_thread, SweetFramebuffer.cpp (SWEET SCANOUT 5 s lines) */
	SWEET_STALL_USB,        /* ud_thread, sweet_usb.c (SWEET USB: ue0 10 s lines) */
	SWEET_STALL_WLAN,       /* sweet_wlan_thread, sweet_wlan.c */
	SWEET_STALL_FB,         /* AppleCLCD::vsyncFired, SweetFramebuffer.cpp (SWEET FB 5 s lines) */
	SWEET_STALL_TEST,       /* kern.sweet_stall_test */
	SWEET_STALL_N = 16
};

struct sweet_stall_hb {
	const char *name;
	uint32_t period_ms;
	uint32_t deref;                 /* the thread is permanent: its state and stack may be read in a dump */
	volatile uint32_t cpu;          /* CPU of the last beat */
	volatile uint64_t last;         /* mach_absolute_time of the last beat; 0 = not watched */
	const char *volatile where;     /* the step the thread is in */
	void *volatile thread;          /* thread of the last beat */
};
extern struct sweet_stall_hb sweet_stall_hb[SWEET_STALL_N];

void sweet_stall_beat(unsigned id, const char *where);
void sweet_stall_idle(unsigned id, const char *where);
#define SWEET_WHERE(id, tag)    nami_stall_ctl(NAMI_STALL_OP_WHERE, (id), (tag))

/* 1311 / SYS-55: vendor-neutral watchdog bark dump callback (invoked by SoC WDT IRQ handler) */
bool nami_stall_wdt_bark_enabled(void);
void nami_stall_wdt_bark_irq(uint32_t intid, uint32_t bark_s, uint32_t bite_s, uint32_t status);

void sweet_mmio_enter(const char *tag, uint64_t pa);
void sweet_mmio_exit(void);

static inline void
nami_stall_beat(unsigned id, const char *where)
{
	nami_stall_ctl(NAMI_STALL_OP_BEAT, id, where);
}

static inline void
nami_stall_idle(unsigned id, const char *where)
{
	nami_stall_ctl(NAMI_STALL_OP_IDLE, id, where);
}

static inline void
nami_mmio_enter(const char *tag, uint64_t pa)
{
	nami_mmio_trace(true, tag, pa);
}

static inline void
nami_mmio_exit(void)
{
	nami_mmio_trace(false, NULL, 0);
}

#ifdef __cplusplus
}
#endif
#endif /* SWEET_STALL_H */
