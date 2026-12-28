/*
 * redfin 1314: kernel-owned CPU cache coherency for IOSurfaces the GPU uses (kern.sweet_surf_coh, bsd/dev/sweet_mem.c).
 *
 * The A620 does not snoop the CPU caches: the GPU reads and writes memory. Until 1314 hakios-metal did all the
 * maintenance itself (dc civac of every imported surface it named before a submission whose seed had moved, and of
 * every written import after each fence: 0.85-1.9 ms for the 11 MB display surface, also when no CPU ever reads it).
 * With 1314, as an IOSurface behaves on iOS (Apple GPUs are coherent, IOSurfaceLock syncs with the GPU):
 *   - a CPU write (IOSurfaceUnlock without kIOSurfaceLockReadOnly: the seed moves) marks the surface CPU-dirty; a
 *     surface starts CPU-dirty. The next flagged submission that names it cleans + invalidates it before the job runs.
 *   - a flagged submission that writes it stores its fence in the surface. The next IOSurfaceLock (any process) waits
 *     for that fence (at most 1 s) and invalidates the surface's CPU caches; a surface nobody locks costs nothing.
 * Flagged submissions: NativeAdrenoAbiSubmitKernelCoherent (SweetGPUABI.h), only for imports BoMap reported as
 * NativeAdrenoAbiMapKernelCoherent. Unflagged submissions (older userland): nothing here, as before.
 * Maintenance by VA through the surface's kernel view (its buffer's own mapping, or the write-combined map of a
 * physical surface): ARMv8 cache maintenance by VA acts on the physical line whatever the VA's attributes.
 */
#include <pexpert/arm64/board_config.h>
#if defined(SWEET)
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <sys/sysctl.h>
#include "nami_sysctl.h"
#include "nami_gpu.h"
#include "nami_surface.h"
#include "NamiSurface.h"

extern "C" {
void FlushPoC_DcacheRegion(vm_offset_t va, unsigned length);
int sweet_surf_coh_stats(char *buf, size_t len);
void proc_selfname(char *buf, int size);
}

static struct {
	volatile uint64_t cleans, cleanBytes, cleanSkips, marks, invals, invalBytes, lockWaits, lockLate, lockWaitNs, lockBusy;
} coh_st;

/* GPU-48 B3: pure-leaf lock serializing per-surface in-flight clean/invalidate waits (never held across coh_flush or fence waits). */
static IOLock *coh_lock;

static bool
coh_ensure_lock(void)
{
	if (__atomic_load_n(&coh_lock, __ATOMIC_ACQUIRE) == NULL) {
		IOLock *l = IOLockAlloc();
		if (l != NULL && !OSCompareAndSwapPtr(NULL, l, (void * volatile *)&coh_lock)) {
			IOLockFree(l);
		}
	}
	return __atomic_load_n(&coh_lock, __ATOMIC_ACQUIRE) != NULL;
}

static inline uint32_t
coh_newer_fence(uint32_t a, uint32_t b)
{
	if (a == 0) {
		return b;
	}
	if (b == 0) {
		return a;
	}
	return (int32_t)((b - a) << 1) > 0 ? b : a;
}

static void
coh_flush(NamiSurface *s, volatile uint64_t *nops, volatile uint64_t *nbytes)
{
	if (s->mapCache == kIOMapWriteCombineCache) {
		__asm__ volatile ("dsb sy" ::: "memory");
		return;
	}
	uintptr_t va = s->kernelAddress();
	uint64_t len = s->memory != NULL ? s->memory->getLength() : 0;
	if (va == 0 || len == 0) {
		return;
	}
	for (uint64_t off = 0; off < len;) {
		uint64_t n = len - off > (1ULL << 30) ? (1ULL << 30) : len - off;
		FlushPoC_DcacheRegion((vm_offset_t)(va + off), (unsigned)n);
		off += n;
	}
	__atomic_fetch_add(nops, 1, __ATOMIC_RELAXED);
	__atomic_fetch_add(nbytes, len, __ATOMIC_RELAXED);
}

extern "C" void
nami_surface_coh_before_impl(const uint32_t *ids, const uint64_t *pas, uint32_t n, uint32_t coh_flags)
{
	if ((coh_flags & NAMI_SURF_COH_HW_COHERENT) != 0) {
		__asm__ volatile ("dmb ish" ::: "memory");
		return;
	}
	for (uint32_t i = 0; i < n; i++) {
		NamiSurface *s = sweet_surface_copy(ids[i]);
		if (s == NULL) {
			continue;
		}
		if (s->pa0 == pas[i]) {
			/* GPU-48 B3: cohClean is only set 0->1 AFTER coh_flush() completes. Fast path is lock-free when clean. */
			if (__atomic_load_n(&s->cohClean, __ATOMIC_ACQUIRE) != 0) {
				__atomic_fetch_add(&coh_st.cleanSkips, 1, __ATOMIC_RELAXED);
			} else if (coh_ensure_lock()) {
				IOLockLock(coh_lock);
				for (;;) {
					if (__atomic_load_n(&s->cohClean, __ATOMIC_ACQUIRE) != 0) {
						IOLockUnlock(coh_lock);
						__atomic_fetch_add(&coh_st.cleanSkips, 1, __ATOMIC_RELAXED);
						break;
					}
					if (s->cohCleaning) {
						IOLockSleep(coh_lock, (event_t)&s->cohCleaning, THREAD_UNINT);
						continue;
					}
					uint64_t dirty = __atomic_load_n(&s->cohDirtyGen, __ATOMIC_ACQUIRE);
					s->cohCleaning = 1;
					IOLockUnlock(coh_lock);

					coh_flush(s, &coh_st.cleans, &coh_st.cleanBytes);

					IOLockLock(coh_lock);
					if (__atomic_load_n(&s->cohDirtyGen, __ATOMIC_ACQUIRE) == dirty) {
						__atomic_store_n(&s->cohClean, 1, __ATOMIC_RELEASE);
					}
					s->cohCleaning = 0;
					IOLockWakeup(coh_lock, (event_t)&s->cohCleaning, false);
					IOLockUnlock(coh_lock);
					break;
				}
			} else {
				/* Allocation fallback (should never happen): flush safely without setting cohClean early. */
				uint64_t dirty = __atomic_load_n(&s->cohDirtyGen, __ATOMIC_ACQUIRE);
				coh_flush(s, &coh_st.cleans, &coh_st.cleanBytes);
				if (__atomic_load_n(&s->cohDirtyGen, __ATOMIC_ACQUIRE) == dirty) {
					__atomic_store_n(&s->cohClean, 1, __ATOMIC_RELEASE);
				}
			}
		}
		s->release();
	}
}

void
sweet_surface_coh_before(const uint32_t *ids, const uint64_t *pas, uint32_t n)
{
	nami_surface_coh_before_impl(ids, pas, n, NAMI_SURF_COH_NONE);
}

extern "C" void
nami_surface_coh_after_impl(const uint32_t *ids, const uint64_t *pas, const uint8_t *writes,
    uint32_t n, uint32_t queue_id, uint64_t fence64, uint32_t coh_flags)
{
	if (fence64 == 0 || fence64 == NAMI_SURF_FENCE_CANCEL || (uint32_t)fence64 == 0xffffffffu) {
		return;
	}
	uint32_t fence = (uint32_t)fence64;
	uint32_t ring = queue_id & 1u;
	bool hw_coh = (coh_flags & NAMI_SURF_COH_HW_COHERENT) != 0;
	for (uint32_t i = 0; i < n; i++) {
		if (!writes[i]) {
			continue;
		}
		NamiSurface *s = sweet_surface_copy(ids[i]);
		if (s == NULL) {
			continue;
		}
		if (s->pa0 == pas[i]) {
			__atomic_store_n(&s->cohHwCoherent, hw_coh ? 1 : 0, __ATOMIC_RELEASE);
			/* GPU-19: per-ring newest fence (31-bit seq in bits 0..30, ring tag in bit 31) */
			volatile uint32_t *slot = &s->cohWriteFence[ring];
			uint32_t old = __atomic_load_n(slot, __ATOMIC_RELAXED);
			while ((old == 0 || (int32_t)((fence - old) << 1) > 0) &&
			    !__atomic_compare_exchange_n(slot, &old, fence, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
			}
			/* GPU-16: bump IOSurface seed (+0xc) on GPU writes, matching Apple IOGPU/AGX and SweetM2Scaler
			 * so cross-process consumers (backboardd HM_XR_REUSE, HM_YCBCR, CoreAnimation) see fresh pixels */
			if (s->state != NULL) {
				volatile uint32_t *seed = (volatile uint32_t *)((uint8_t *)s->state->getBytesNoCopy() + 0xcu);
				__atomic_fetch_add(seed, 1u, __ATOMIC_RELEASE);
			}
			__atomic_fetch_add(&coh_st.marks, 1, __ATOMIC_RELAXED);
		}
		s->release();
	}
}

void
sweet_surface_coh_after(const uint32_t *ids, const uint64_t *pas, const uint8_t *writes, uint32_t n, uint32_t fence)
{
	nami_surface_coh_after_impl(ids, pas, writes, n, (fence >> 31) & 1u, (uint64_t)fence, NAMI_SURF_COH_NONE);
}

/*
 * GPU-42: a job that uses a surface the other GPU ring is still writing.
 *
 * A Metal client may present a drawable as soon as its command buffer is scheduled (CAMetalLayer
 * presentsWithTransaction: commit, waitUntilScheduled, present; MercuryPosterExtension, the 3D wallpaper, does): on
 * iOS the GPU stack makes the compositor's job wait for the drawing. With one ring the order of submission did that.
 * With preemption (kern.sweet_gpu_preempt) backboardd has ring 0 to itself and overtakes ring 1, so it composed
 * half-drawn wallpapers: pieces of it flashed. So the submitter waits here, before its job is queued, for the other
 * ring's newest fence that writes a surface it uses (no wait in the CP: a waiting ring 0 would keep ring 1 out).
 *   kern.sweet_gpu_xring   0 off, 1 count only, 2 wait (default)
 */
#define SWEET_XRING_WAIT_NS     200000000ULL
static int sweet_gpu_xring = 2;
SYSCTL_INT(_nami_gpu, OID_AUTO, xring, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_gpu_xring, 0,
    "SWEET GPU (GPU-42): job uses a surface the other ring still writes: 0 ignore, 1 count, 2 wait for it (default)");
static struct {
	volatile uint64_t jobs, hits, waitNs, maxNs, late, overwrites;
	char last[16];
	uint32_t w, h;
} xring_st;

extern "C" void
nami_surface_xqueue_wait_impl(const uint32_t *ids, const uint64_t *pas, const uint8_t *writes,
    uint32_t n, uint32_t queue_id)
{
	int mode = sweet_gpu_xring;
	if (mode == 0) {
		return;
	}
	uint32_t my_ring = queue_id & 1u;
	uint32_t other = my_ring ^ 1u, fence = 0, w = 0, h = 0;
	bool any_write = false;
	for (uint32_t i = 0; i < n; i++) {
		if (writes[i]) {
			any_write = true;
			break;
		}
	}
	/* GPU-48 B8: acyclic pending-wait order (max depth 1): Ring 0 always waits for Ring 1 pending writes;
	 * Ring 1 waits for Ring 0 pending writes only when its own submission is read-only (!any_write). */
	bool wait_pending = (mode >= 2) && (my_ring == 0 || !any_write);
	uint64_t pend_dl = 0;
	if (wait_pending) {
		uint64_t budget_abs = 0;
		nanoseconds_to_absolutetime(SWEET_XRING_WAIT_NS, &budget_abs);
		pend_dl = mach_absolute_time() + budget_abs;
	}
	for (uint32_t i = 0; i < n; i++) {
		NamiSurface *s = sweet_surface_copy(ids[i]);
		if (s == NULL) {
			continue;
		}
		if (s->pa0 == pas[i]) {
			uint32_t gwf = 0, u = 0;
			sweet_surface_xring_sample(s, other, wait_pending, pend_dl, &gwf, &u);
			uint32_t cwf = __atomic_load_n(&s->cohWriteFence[other], __ATOMIC_ACQUIRE);
			uint32_t f = coh_newer_fence(cwf, gwf);
			if (f != 0 && !nami_gpu_fence_done(f) && (fence == 0 || (int32_t)((f - fence) << 1) > 0)) {
				fence = f;
				w = s->width;
				h = s->height;
			}
			if (writes[i] && u != 0 && u != f && !nami_gpu_fence_done(u)) {
				__atomic_fetch_add(&xring_st.overwrites, 1, __ATOMIC_RELAXED);
				/* GPU-48 B8: wait for cross-ring WAR (other ring's active read) so we don't overwrite in-use pixels. */
				if (fence == 0 || (int32_t)((u - fence) << 1) > 0) {
					fence = u;
					w = s->width;
					h = s->height;
				}
			}
		}
		s->release();
	}
	__atomic_fetch_add(&xring_st.jobs, 1, __ATOMIC_RELAXED);
	if (fence == 0) {
		return;
	}
	__atomic_fetch_add(&xring_st.hits, 1, __ATOMIC_RELAXED);
	proc_selfname(xring_st.last, sizeof(xring_st.last));
	xring_st.w = w;
	xring_st.h = h;
	if (mode < 2) {
		return;
	}
	uint64_t t0 = mach_absolute_time(), ns = 0;
	if (nami_gpu_wait_fence_ns(fence, SWEET_XRING_WAIT_NS) != 0) {
		__atomic_fetch_add(&xring_st.late, 1, __ATOMIC_RELAXED);
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	__atomic_fetch_add(&xring_st.waitNs, ns, __ATOMIC_RELAXED);
	if (ns > xring_st.maxNs) {
		xring_st.maxNs = ns;
	}
}

void
sweet_surface_xring_wait(const uint32_t *ids, const uint64_t *pas, const uint8_t *writes, uint32_t n)
{
	nami_surface_xqueue_wait_impl(ids, pas, writes, n, nami_gpu_submit_ring());
}

static int
sysctl_sweet_gpu_xring_stats SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[224];
	snprintf(buf, sizeof(buf), "mode %d: jobs with surfaces %llu, used one the other ring was writing %llu "
	    "(last %.15s %ux%u), waited %llu us (max %llu us, gave up %llu), wrote one the other ring was using %llu",
	    sweet_gpu_xring, xring_st.jobs, xring_st.hits, xring_st.last, xring_st.w, xring_st.h,
	    xring_st.waitNs / 1000, xring_st.maxNs / 1000, xring_st.late, xring_st.overwrites);
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}
SYSCTL_PROC(_nami_gpu, OID_AUTO, xring_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0,
    sysctl_sweet_gpu_xring_stats, "A", "SWEET GPU (GPU-42): jobs that used a surface the other ring was still writing");

/*
 * 1318: who locks surfaces a flagged GPU job is still writing (the last 8: process, size, wait or skip). With
 * kern.sweet_surf_coh 1 (default) such a lock does not wait: it goes ahead as before 1314 (the CPU sees what memory
 * holds now) and the invalidate stays pending for the first lock after the job. 2: it waits for the job (<= 1 s) as
 * IOSurfaceLock does on iOS, unless the lock asks kIOSurfaceLockAvoidSync.
 */
#define kSweetLockAvoidSync     0x2u
static struct { char name[16]; uint32_t w, h, us, how; } coh_who[8];
static uint32_t coh_who_n;

static void
coh_note(NamiSurface *s, uint32_t us, uint32_t how)
{
	uint32_t i = __atomic_fetch_add(&coh_who_n, 1, __ATOMIC_RELAXED) & 7;
	proc_selfname(coh_who[i].name, sizeof(coh_who[i].name));
	coh_who[i].w = s->width;
	coh_who[i].h = s->height;
	coh_who[i].us = us;
	coh_who[i].how = how;
}

void
sweet_surface_coh_lock(NamiSurface *s, uint32_t options)
{
	for (;;) {
		uint32_t f[2] = {
			__atomic_load_n(&s->cohWriteFence[0], __ATOMIC_ACQUIRE),
			__atomic_load_n(&s->cohWriteFence[1], __ATOMIC_ACQUIRE),
		};
		if (f[0] == 0 && f[1] == 0) {
			/* GPU-48 B3: fast path lock-free only when no write fence AND no invalidation is in flight. */
			if (__atomic_load_n(&s->cohInvalBusy, __ATOMIC_ACQUIRE) == 0) {
				return;
			}
			if (!coh_ensure_lock()) {
				return;
			}
			IOLockLock(coh_lock);
			while (s->cohInvalBusy) {
				IOLockSleep(coh_lock, (event_t)&s->cohInvalBusy, THREAD_UNINT);
			}
			IOLockUnlock(coh_lock);
			continue;
		}
		/* GPU-19: two-pass check-before-clear so an early return on a busy Ring 1 fence never drops Ring 0 (or vice versa) */
		for (uint32_t r = 0; r < 2; r++) {
			if (f[r] == 0 || nami_gpu_fence_done(f[r])) {
				continue;
			}
			if (sweet_surf_coh_get() != 2 || (options & kSweetLockAvoidSync) != 0) {
				__atomic_fetch_add(&coh_st.lockBusy, 1, __ATOMIC_RELAXED);
				coh_note(s, 0, (options & 1) ? 'r' : 'w');
				return;         /* the job is still running: no wait, the invalidates stay for a lock after it */
			}
			uint64_t t0 = mach_absolute_time(), ns = 0;
			bool late = nami_gpu_wait_fence_ns(f[r], 1000000000ULL) != 0;
			absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
			__atomic_fetch_add(&coh_st.lockWaits, 1, __ATOMIC_RELAXED);
			__atomic_fetch_add(&coh_st.lockWaitNs, ns, __ATOMIC_RELAXED);
			if (late) {
				__atomic_fetch_add(&coh_st.lockLate, 1, __ATOMIC_RELAXED);
			}
			coh_note(s, (uint32_t)(ns / 1000), 'W');
		}
		if (!coh_ensure_lock()) {
			coh_flush(s, &coh_st.invals, &coh_st.invalBytes);
			for (uint32_t r = 0; r < 2; r++) {
				if (f[r] != 0) {
					uint32_t exp = f[r];
					(void)__atomic_compare_exchange_n(&s->cohWriteFence[r], &exp, 0, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
				}
			}
			return;
		}
		IOLockLock(coh_lock);
		if (s->cohInvalBusy) {
			IOLockSleep(coh_lock, (event_t)&s->cohInvalBusy, THREAD_UNINT);
			IOLockUnlock(coh_lock);
			continue;
		}
		uint32_t cur[2] = {
			__atomic_load_n(&s->cohWriteFence[0], __ATOMIC_ACQUIRE),
			__atomic_load_n(&s->cohWriteFence[1], __ATOMIC_ACQUIRE),
		};
		if (cur[0] == 0 && cur[1] == 0) {
			IOLockUnlock(coh_lock);
			return;
		}
		bool newer_busy = false;
		for (uint32_t r = 0; r < 2; r++) {
			if (cur[r] != 0 && cur[r] != f[r] && !nami_gpu_fence_done(cur[r])) {
				newer_busy = true;
			}
		}
		if (newer_busy) {
			IOLockUnlock(coh_lock);
			continue;
		}
		/* GPU-48 B3: keep cohWriteFence[r] intact while coh_flush() runs; clear via CAS only AFTER completion. */
		__atomic_store_n(&s->cohInvalBusy, 1, __ATOMIC_RELEASE);
		IOLockUnlock(coh_lock);

		if (__atomic_load_n(&s->cohHwCoherent, __ATOMIC_ACQUIRE) != 0) {
			__asm__ volatile ("dmb ish" ::: "memory");
		} else {
			coh_flush(s, &coh_st.invals, &coh_st.invalBytes);
		}

		IOLockLock(coh_lock);
		for (uint32_t r = 0; r < 2; r++) {
			if (cur[r] != 0) {
				uint32_t exp = cur[r];
				(void)__atomic_compare_exchange_n(&s->cohWriteFence[r], &exp, 0, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
			}
		}
		__atomic_store_n(&s->cohInvalBusy, 0, __ATOMIC_RELEASE);
		IOLockWakeup(coh_lock, (event_t)&s->cohInvalBusy, false);
		IOLockUnlock(coh_lock);
		return;
	}
}

void
sweet_surface_coh_unlock(NamiSurface *s, bool readOnly)
{
	if (!readOnly) {
		__atomic_store_n(&s->cohClean, 0, __ATOMIC_RELEASE);
		__atomic_fetch_add(&s->cohDirtyGen, 1, __ATOMIC_ACQ_REL);
	}
}

int
sweet_surf_coh_stats(char *buf, size_t len)
{
	int n = snprintf(buf, len, "mode %d: cleans %llu (%llu MB) skipped %llu | write marks %llu | lock invalidates %llu (%llu MB), "
	    "waits %llu (%llu us, late %llu), locks of a running job not waited %llu | last (r/w no wait, W waited us):",
	    sweet_surf_coh_get(), coh_st.cleans, coh_st.cleanBytes >> 20, coh_st.cleanSkips, coh_st.marks, coh_st.invals,
	    coh_st.invalBytes >> 20, coh_st.lockWaits, coh_st.lockWaitNs / 1000, coh_st.lockLate, coh_st.lockBusy);
	uint32_t last = coh_who_n;
	for (uint32_t k = 0; k < 8 && k < last && n > 0 && (size_t)n < len; k++) {
		uint32_t i = (last - 1 - k) & 7;
		n += snprintf(buf + n, len - (size_t)n, " %.15s %ux%u %c%u", coh_who[i].name, coh_who[i].w, coh_who[i].h,
		    (char)coh_who[i].how, coh_who[i].us);
	}
	return n;
}
#endif /* SWEET */
