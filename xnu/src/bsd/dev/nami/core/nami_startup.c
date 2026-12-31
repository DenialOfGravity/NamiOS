/*
 * NamiOS phased pre-root & post-root startup runner with deferred probe
 * (SYS-12 step 3, SYS-53, SYS-71).
 *
 * Dual-compiles in XNU (KERNEL) and standalone host C11 unit tests (!KERNEL).
 */
#if !defined(KERNEL) || defined(ARM64_BOARD_CONFIG_NAMI)

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef KERNEL
#include <sys/param.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/clock.h>
#include <kern/startup.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <os/atomic_private.h>
#include "nami_startup.h"
#include "nami_iface.h"
#include "nami_kext.h"
#include "nami_sysctl.h"
#define NAMI_STARTUP_LOG(...) printf(__VA_ARGS__)
#else
#include <errno.h>
#include <stdio.h>
#include "nami_startup.h"
#ifdef NAMI_STARTUP_HOST_LOG
#define NAMI_STARTUP_LOG(...) fprintf(stderr, __VA_ARGS__)
#else
#define NAMI_STARTUP_LOG(...) ((void)0)
#endif
#endif

#ifdef KERNEL
extern const struct nami_startup_entry nami_startup_start[]
    __SECTION_START_SYM(NAMI_STARTUP_SEGMENT, NAMI_STARTUP_SECTION);
extern const struct nami_startup_entry nami_startup_end[]
    __SECTION_END_SYM(NAMI_STARTUP_SEGMENT, NAMI_STARTUP_SECTION);

extern const struct nami_rootdev_entry nami_rootdev_start[]
    __SECTION_START_SYM(NAMI_ROOTDEV_SEGMENT, NAMI_ROOTDEV_SECTION);
extern const struct nami_rootdev_entry nami_rootdev_end[]
    __SECTION_END_SYM(NAMI_ROOTDEV_SEGMENT, NAMI_ROOTDEV_SECTION);

extern const struct nami_iokit_pub_entry nami_iokit_pub_start[]
    __SECTION_START_SYM(NAMI_IOKIT_PUB_SEGMENT, NAMI_IOKIT_PUB_SECTION);
extern const struct nami_iokit_pub_entry nami_iokit_pub_end[]
    __SECTION_END_SYM(NAMI_IOKIT_PUB_SEGMENT, NAMI_IOKIT_PUB_SECTION);

static int _Atomic nami_iokit_pub_done;

void
nami_iokit_publish_run(void)
{
	if (os_atomic_xchg(&nami_iokit_pub_done, 1, acq_rel) != 0) {
		return;
	}
	uintptr_t bytes = (uintptr_t)nami_iokit_pub_end - (uintptr_t)nami_iokit_pub_start;
	size_t n = bytes / sizeof(struct nami_iokit_pub_entry);
	for (size_t i = 0; i < n; i++) {
		const struct nami_iokit_pub_entry *e = &nami_iokit_pub_start[i];
		if (e->publish != NULL) {
			e->publish();
		}
	}
	nami_kext_run_iokit_publish();
}

int
nami_rootdev_open(const char *rd_name, int *dev_out)
{
	if (rd_name == NULL || dev_out == NULL) {
		return EINVAL;
	}
	uintptr_t bytes = (uintptr_t)nami_rootdev_end - (uintptr_t)nami_rootdev_start;
	size_t n = bytes / sizeof(struct nami_rootdev_entry);
	for (size_t i = 0; i < n; i++) {
		const struct nami_rootdev_entry *e = &nami_rootdev_start[i];
		if (e->name != NULL && e->open != NULL && strcmp(rd_name, e->name) == 0) {
			return e->open(dev_out);
		}
	}
	return nami_kext_rootdev_open(rd_name, dev_out);
}
#endif /* KERNEL */

#define NAMI_STARTUP_MAX           192u
#define NAMI_STARTUP_STATUS_MAX    2048u
#define NAMI_STARTUP_DIAG_DELAY_MS 10000u

enum nami_defer_state {
	NAMI_DEFER_EMPTY     = 0u,
	NAMI_DEFER_PENDING   = 1u,
	NAMI_DEFER_RESOLVED  = 2u,
	NAMI_DEFER_EXHAUSTED = 3u,
	NAMI_DEFER_FAILED    = 4u,
};

struct nami_defer_slot {
	const struct nami_startup_entry *entry;
	uint32_t                         attempts;
	uint8_t                          state;
	int                              last_err;
	const char                      *last_trigger;
};

static uint32_t               g_startup_spin;
static uint32_t               g_startup_early_done;
static uint32_t               g_startup_done;
static uint32_t               g_boot_pass_done;
static uint32_t               g_in_dispatch;
static uint32_t               g_drain_active;
static uint32_t               g_provider_gen;
static uint32_t               g_deferred_pending;
static const char            *g_last_provider_iface;

static struct nami_defer_slot g_deferred[NAMI_STARTUP_MAX];
static uint32_t               g_deferred_count;
static struct nami_startup_stats g_stats;

#ifdef KERNEL
static thread_call_t          g_defer_tc;
static thread_call_t          g_diag_tc;
#else
static const struct nami_startup_entry *g_test_entries[NAMI_STARTUP_MAX];
static size_t                           g_test_entry_count;
#endif

static inline void
startup_lock(void)
{
	while (__atomic_exchange_n(&g_startup_spin, 1u, __ATOMIC_ACQUIRE) != 0u) {
#if defined(__aarch64__) || defined(__arm__)
		__builtin_arm_yield();
#endif
	}
}

static inline void
startup_unlock(void)
{
	__atomic_store_n(&g_startup_spin, 0u, __ATOMIC_RELEASE);
}

static bool
nami_startup_is_defer_err(int rc)
{
	return rc == -NAMI_PROBE_DEFER || rc == NAMI_PROBE_DEFER ||
	       rc == -EAGAIN || rc == EAGAIN;
}

static const char *
defer_state_str(uint8_t st)
{
	switch (st) {
	case NAMI_DEFER_PENDING:
		return "pending";
	case NAMI_DEFER_RESOLVED:
		return "resolved";
	case NAMI_DEFER_EXHAUSTED:
		return "exhausted";
	case NAMI_DEFER_FAILED:
		return "failed";
	default:
		return "empty";
	}
}

static int
nami_startup_cmp(const struct nami_startup_entry *a, const struct nami_startup_entry *b)
{
	if (a->rank != b->rank) {
		return a->rank < b->rank ? -1 : 1;
	}
	const char *na = a->name ? a->name : "";
	const char *nb = b->name ? b->name : "";
	return strcmp(na, nb);
}

static size_t
nami_startup_collect_range(const struct nami_startup_entry **out_list, size_t max_entries,
    uint32_t min_rank, uint32_t max_rank, bool warn_misaligned)
{
	const struct nami_startup_entry *raw[NAMI_STARTUP_MAX];
	size_t raw_n = 0;

#ifdef KERNEL
	uintptr_t bytes = (uintptr_t)nami_startup_end - (uintptr_t)nami_startup_start;
	if (warn_misaligned && (bytes % sizeof(struct nami_startup_entry) != 0)) {
		NAMI_STARTUP_LOG("NAMI STARTUP: misaligned section size %lu (entry %zu)\n",
		    (unsigned long)bytes, sizeof(struct nami_startup_entry));
	}
	raw_n = bytes / sizeof(struct nami_startup_entry);
	if (raw_n > NAMI_STARTUP_MAX) {
		NAMI_STARTUP_LOG("NAMI STARTUP: clamping %zu built-in entries to %u\n",
		    raw_n, (unsigned)NAMI_STARTUP_MAX);
		raw_n = NAMI_STARTUP_MAX;
	}
	for (size_t i = 0; i < raw_n; i++) {
		raw[i] = &nami_startup_start[i];
	}
	if (raw_n < NAMI_STARTUP_MAX) {
		raw_n += nami_kext_collect_startup_entries(&raw[raw_n], NAMI_STARTUP_MAX - raw_n);
	}
#else
	(void)warn_misaligned;
	raw_n = g_test_entry_count;
	if (raw_n > NAMI_STARTUP_MAX) {
		raw_n = NAMI_STARTUP_MAX;
	}
	for (size_t i = 0; i < raw_n; i++) {
		raw[i] = g_test_entries[i];
	}
#endif

	size_t n = 0;
	for (size_t i = 0; i < raw_n && n < max_entries; i++) {
		const struct nami_startup_entry *e = raw[i];
		if (e == NULL || e->fn == NULL) {
			continue;
		}
		if (e->rank < min_rank || e->rank > max_rank) {
			continue;
		}
		out_list[n++] = e;
	}

	/* Insertion sort by (rank, name). */
	for (size_t i = 1; i < n; i++) {
		const struct nami_startup_entry *cur = out_list[i];
		size_t j = i;
		while (j > 0 && nami_startup_cmp(cur, out_list[j - 1]) < 0) {
			out_list[j] = out_list[j - 1];
			j--;
		}
		out_list[j] = cur;
	}
	return n;
}

static void
nami_startup_record_deferred(const struct nami_startup_entry *e, uint8_t state, int err)
{
	startup_lock();
	if (g_deferred_count < NAMI_STARTUP_MAX) {
		struct nami_defer_slot *slot = &g_deferred[g_deferred_count++];
		slot->entry = e;
		slot->attempts = 1u;
		slot->state = state;
		slot->last_err = err;
		slot->last_trigger = NULL;
		g_stats.deferred_total++;
		if (state == NAMI_DEFER_PENDING) {
			__atomic_fetch_add(&g_deferred_pending, 1u, __ATOMIC_ACQ_REL);
			g_stats.deferred_pending++;
		} else if (state == NAMI_DEFER_FAILED) {
			g_stats.deferred_failed++;
		}
	}
	startup_unlock();
}

static void
nami_startup_invoke_once(const struct nami_startup_entry *e)
{
	const char *name = e->name ? e->name : "?";
	NAMI_STARTUP_LOG("NAMI STARTUP: [%u] %s\n", (unsigned)e->rank, name);

	if ((e->flags & NAMI_STARTUP_F_PROBABLE) == 0u) {
		/* Legacy KPI v2 void (*fn)(void) entry: run once unchanged. */
		e->fn();
		return;
	}

	int rc = e->probe_fn();
	if (rc == 0) {
		return;
	}
	if (nami_startup_is_defer_err(rc)) {
		NAMI_STARTUP_LOG("NAMI STARTUP: [%u] %s deferred (%d)\n",
		    (unsigned)e->rank, name, rc);
		nami_startup_record_deferred(e, NAMI_DEFER_PENDING, rc);
	} else {
		NAMI_STARTUP_LOG("NAMI STARTUP: [%u] %s failed (%d)\n",
		    (unsigned)e->rank, name, rc);
		nami_startup_record_deferred(e, NAMI_DEFER_FAILED, rc);
	}
}

static void
nami_startup_drain_deferred(const char *trigger, uint32_t max_rank)
{
	if (__atomic_load_n(&g_deferred_pending, __ATOMIC_ACQUIRE) == 0u) {
		return;
	}
	if (__atomic_exchange_n(&g_drain_active, 1u, __ATOMIC_ACQUIRE) != 0u) {
		return;
	}

	const char *cur_trigger = (trigger != NULL && trigger[0] != '\0') ? trigger : "provider";
	for (;;) {
		for (uint32_t pass = 0; pass < NAMI_STARTUP_MAX; pass++) {
			uint32_t gen_before = __atomic_load_n(&g_provider_gen, __ATOMIC_ACQUIRE);
			uint32_t pending_idx[NAMI_STARTUP_MAX];
			uint32_t pending_n = 0;

			startup_lock();
			for (uint32_t i = 0; i < g_deferred_count; i++) {
				if (g_deferred[i].state == NAMI_DEFER_PENDING &&
				    g_deferred[i].entry != NULL &&
				    g_deferred[i].entry->rank <= max_rank) {
					pending_idx[pending_n++] = i;
				}
			}
			startup_unlock();

			if (pending_n == 0u) {
				break;
			}

			bool made_progress = false;
			for (uint32_t k = 0; k < pending_n; k++) {
				uint32_t idx = pending_idx[k];
				const struct nami_startup_entry *e = NULL;
				uint32_t attempt = 0;

				startup_lock();
				if (g_deferred[idx].state == NAMI_DEFER_PENDING) {
					e = g_deferred[idx].entry;
					g_deferred[idx].attempts++;
					attempt = g_deferred[idx].attempts;
					g_deferred[idx].last_trigger = cur_trigger;
				}
				startup_unlock();

				if (e == NULL || e->probe_fn == NULL) {
					continue;
				}

				int rc = e->probe_fn();
				const char *name = e->name ? e->name : "?";

				startup_lock();
				if (g_deferred[idx].state == NAMI_DEFER_PENDING) {
					g_deferred[idx].last_err = rc;
					if (rc == 0) {
						g_deferred[idx].state = NAMI_DEFER_RESOLVED;
						__atomic_fetch_sub(&g_deferred_pending, 1u, __ATOMIC_ACQ_REL);
						if (g_stats.deferred_pending > 0u) {
							g_stats.deferred_pending--;
						}
						g_stats.deferred_resolved++;
						made_progress = true;
						startup_unlock();
						NAMI_STARTUP_LOG("NAMI STARTUP: [%u] %s resolved on attempt %u (trigger=%s)\n",
						    (unsigned)e->rank, name, (unsigned)attempt, cur_trigger);
						continue;
					}
					if (nami_startup_is_defer_err(rc)) {
						if (attempt >= NAMI_STARTUP_DEFER_MAX_RETRIES) {
							g_deferred[idx].state = NAMI_DEFER_EXHAUSTED;
							__atomic_fetch_sub(&g_deferred_pending, 1u, __ATOMIC_ACQ_REL);
							if (g_stats.deferred_pending > 0u) {
								g_stats.deferred_pending--;
							}
							g_stats.deferred_exhausted++;
							startup_unlock();
							NAMI_STARTUP_LOG(
							    "NAMI STARTUP: [%u] %s deferred EXHAUSTED after %u attempts (last=%d)\n",
							    (unsigned)e->rank, name, (unsigned)attempt, rc);
							continue;
						}
					} else {
						g_deferred[idx].state = NAMI_DEFER_FAILED;
						__atomic_fetch_sub(&g_deferred_pending, 1u, __ATOMIC_ACQ_REL);
						if (g_stats.deferred_pending > 0u) {
							g_stats.deferred_pending--;
						}
						g_stats.deferred_failed++;
						startup_unlock();
						NAMI_STARTUP_LOG("NAMI STARTUP: [%u] %s failed on attempt %u (%d)\n",
						    (unsigned)e->rank, name, (unsigned)attempt, rc);
						continue;
					}
				}
				startup_unlock();
			}

			uint32_t gen_after = __atomic_load_n(&g_provider_gen, __ATOMIC_ACQUIRE);
			if (!made_progress && gen_after == gen_before) {
				break;
			}
			if (gen_after != gen_before) {
				const char *latest = __atomic_load_n(&g_last_provider_iface, __ATOMIC_ACQUIRE);
				if (latest != NULL && latest[0] != '\0') {
					cur_trigger = latest;
				}
			}
		}

		uint32_t gen_end = __atomic_load_n(&g_provider_gen, __ATOMIC_ACQUIRE);
		__atomic_store_n(&g_drain_active, 0u, __ATOMIC_RELEASE);
		if (__atomic_load_n(&g_provider_gen, __ATOMIC_ACQUIRE) != gen_end &&
		    __atomic_load_n(&g_deferred_pending, __ATOMIC_ACQUIRE) != 0u &&
		    __atomic_exchange_n(&g_drain_active, 1u, __ATOMIC_ACQUIRE) == 0u) {
			const char *latest = __atomic_load_n(&g_last_provider_iface, __ATOMIC_ACQUIRE);
			if (latest != NULL && latest[0] != '\0') {
				cur_trigger = latest;
			}
			continue;
		}
		break;
	}
}

static void
nami_startup_log_deferred_summary(bool late_check)
{
	struct nami_startup_stats st;
	struct nami_defer_slot snap[NAMI_STARTUP_MAX];
	uint32_t snap_n = 0;

	startup_lock();
	st = g_stats;
	snap_n = g_deferred_count;
	if (snap_n > NAMI_STARTUP_MAX) {
		snap_n = NAMI_STARTUP_MAX;
	}
	if (snap_n > 0u) {
		memcpy(snap, g_deferred, (size_t)snap_n * sizeof(snap[0]));
	}
	startup_unlock();

	uint32_t unresolved = st.deferred_pending + st.deferred_exhausted + st.deferred_failed;
	if (late_check && unresolved == 0u) {
		return;
	}
	if (st.deferred_total == 0u && !late_check) {
		return;
	}

	NAMI_STARTUP_LOG(
	    "NAMI STARTUP: %sdeferred total=%u resolved=%u pending=%u exhausted=%u failed=%u\n",
	    late_check ? "post-boot " : "",
	    (unsigned)st.deferred_total, (unsigned)st.deferred_resolved,
	    (unsigned)st.deferred_pending, (unsigned)st.deferred_exhausted,
	    (unsigned)st.deferred_failed);

	for (uint32_t i = 0; i < snap_n; i++) {
		if (snap[i].state == NAMI_DEFER_PENDING ||
		    snap[i].state == NAMI_DEFER_EXHAUSTED ||
		    snap[i].state == NAMI_DEFER_FAILED) {
			const struct nami_startup_entry *e = snap[i].entry;
			NAMI_STARTUP_LOG(
			    "NAMI STARTUP: unresolved [%u] %s state=%s attempts=%u/%u last_err=%d\n",
			    e ? (unsigned)e->rank : 0u,
			    (e && e->name) ? e->name : "?",
			    defer_state_str(snap[i].state),
			    (unsigned)snap[i].attempts,
			    (unsigned)NAMI_STARTUP_DEFER_MAX_RETRIES,
			    snap[i].last_err);
		}
	}
}

#ifdef KERNEL
static void
nami_startup_defer_tc(thread_call_param_t p0, thread_call_param_t p1)
{
#pragma unused(p0, p1)
	const char *iface = __atomic_load_n(&g_last_provider_iface, __ATOMIC_ACQUIRE);
	nami_startup_drain_deferred(iface ? iface : "late-provider", 0xffffffffu);
}

static void
nami_startup_diag_tc(thread_call_param_t p0, thread_call_param_t p1)
{
#pragma unused(p0, p1)
	nami_startup_log_deferred_summary(true);
}
#endif

void
nami_startup_notify_provider(const char *iface)
{
	if (iface != NULL && iface[0] != '\0') {
		__atomic_store_n(&g_last_provider_iface, iface, __ATOMIC_RELEASE);
	}
	__atomic_fetch_add(&g_provider_gen, 1u, __ATOMIC_ACQ_REL);
	__atomic_fetch_add(&g_stats.provider_events, 1u, __ATOMIC_RELAXED);

	/* Fast path: no pending deferred drivers -> zero locks, zero scheduling. */
	if (__atomic_load_n(&g_deferred_pending, __ATOMIC_ACQUIRE) == 0u) {
		return;
	}
	/* Inside startup loop: dispatch loop drains cleanly once current entry returns. */
	if (__atomic_load_n(&g_in_dispatch, __ATOMIC_ACQUIRE) != 0u) {
		return;
	}

#ifdef KERNEL
	/* Late post-boot provider registration: drain asynchronously to avoid lock inversion. */
	if (__atomic_load_n(&g_startup_done, __ATOMIC_ACQUIRE) != 0u && g_defer_tc != NULL) {
		thread_call_enter(g_defer_tc);
	}
#else
	/* Host unit tests: drain synchronously after dispatch completes. */
	if (__atomic_load_n(&g_startup_done, __ATOMIC_ACQUIRE) != 0u) {
		nami_startup_drain_deferred(iface ? iface : "late-provider", 0xffffffffu);
	}
#endif
}

bool
nami_startup_boot_pass_done(void)
{
	return __atomic_load_n(&g_boot_pass_done, __ATOMIC_ACQUIRE) != 0u;
}

void
nami_startup_get_stats(struct nami_startup_stats *out)
{
	if (out == NULL) {
		return;
	}
	startup_lock();
	*out = g_stats;
	out->provider_events = __atomic_load_n(&g_stats.provider_events, __ATOMIC_RELAXED);
	startup_unlock();
}

static void
nami_startup_run_list(const struct nami_startup_entry *const *list, size_t n, uint32_t max_rank)
{
	__atomic_fetch_add(&g_in_dispatch, 1u, __ATOMIC_ACQ_REL);
	for (size_t i = 0; i < n; i++) {
		uint32_t gen_before = __atomic_load_n(&g_provider_gen, __ATOMIC_ACQUIRE);
		nami_startup_invoke_once(list[i]);
		uint32_t gen_after = __atomic_load_n(&g_provider_gen, __ATOMIC_ACQUIRE);
		if (gen_after != gen_before &&
		    __atomic_load_n(&g_deferred_pending, __ATOMIC_ACQUIRE) != 0u) {
			const char *iface = __atomic_load_n(&g_last_provider_iface, __ATOMIC_ACQUIRE);
			nami_startup_drain_deferred(iface ? iface : list[i]->name, max_rank);
		}
	}
	__atomic_fetch_sub(&g_in_dispatch, 1u, __ATOMIC_ACQ_REL);
}

void
nami_startup_run_early(void)
{
	if (__atomic_exchange_n(&g_startup_early_done, 1u, __ATOMIC_ACQ_REL) != 0u) {
		return;
	}

	const struct nami_startup_entry *list[NAMI_STARTUP_MAX];
	size_t n = nami_startup_collect_range(list, NAMI_STARTUP_MAX,
	    0u, NAMI_PHASE_PREROOT_MAX, true);
	if (n == 0) {
		return;
	}
	NAMI_STARTUP_LOG("NAMI STARTUP: running %zu pre-root entries\n", n);
	nami_startup_run_list(list, n, NAMI_PHASE_PREROOT_MAX);

	startup_lock();
	g_stats.early_ran = (uint32_t)n;
	startup_unlock();
}
#ifdef KERNEL
STARTUP(EARLY_BOOT, STARTUP_RANK_SECOND, nami_startup_run_early);
#endif

void
nami_startup_run(void)
{
	if (__atomic_exchange_n(&g_startup_done, 1u, __ATOMIC_ACQ_REL) != 0u) {
		return;
	}

	/* Defensive fallback: ensure pre-root entries ran even if called out of order. */
	nami_startup_run_early();

#ifdef KERNEL
	if (g_defer_tc == NULL) {
		g_defer_tc = thread_call_allocate(nami_startup_defer_tc, NULL);
	}
	if (g_diag_tc == NULL) {
		g_diag_tc = thread_call_allocate(nami_startup_diag_tc, NULL);
	}
#endif

	/* Drain any pre-root deferred entries satisfied between early boot and root open. */
	if (__atomic_load_n(&g_deferred_pending, __ATOMIC_ACQUIRE) != 0u) {
		nami_startup_drain_deferred("post-iokit", 0xffffffffu);
	}

	const struct nami_startup_entry *list[NAMI_STARTUP_MAX];
	size_t n = nami_startup_collect_range(list, NAMI_STARTUP_MAX,
	    NAMI_PHASE_PREROOT_MAX + 1u, 0xffffffffu, false);
	if (n == 0) {
		NAMI_STARTUP_LOG("NAMI STARTUP: 0 entries\n");
	} else {
		NAMI_STARTUP_LOG("NAMI STARTUP: running %zu entries\n", n);
		nami_startup_run_list(list, n, 0xffffffffu);
	}

	startup_lock();
	g_stats.post_ran = (uint32_t)n;
	startup_unlock();

	/* Mark the main boot sweep complete and run one final drain for optional-peer fallbacks. */
	__atomic_store_n(&g_boot_pass_done, 1u, __ATOMIC_RELEASE);
	if (__atomic_load_n(&g_deferred_pending, __ATOMIC_ACQUIRE) != 0u) {
		nami_startup_drain_deferred("boot-pass-done", 0xffffffffu);
	}

	if (n > 0) {
		NAMI_STARTUP_LOG("NAMI STARTUP: done (%zu entries)\n", n);
	}
	nami_startup_log_deferred_summary(false);

#ifdef KERNEL
	if (__atomic_load_n(&g_deferred_pending, __ATOMIC_ACQUIRE) != 0u && g_diag_tc != NULL) {
		uint64_t dl = 0;
		clock_interval_to_deadline(NAMI_STARTUP_DIAG_DELAY_MS, kMillisecondScale, &dl);
		thread_call_enter_delayed(g_diag_tc, dl);
	}
	nami_iface_log_summary();
#endif
}

static size_t
nami_startup_format_status(char *buf, size_t cap)
{
	if (buf == NULL || cap == 0u) {
		return 0u;
	}
	struct nami_startup_stats st;
	struct nami_defer_slot snap[NAMI_STARTUP_MAX];
	uint32_t snap_n = 0;

	startup_lock();
	st = g_stats;
	st.provider_events = __atomic_load_n(&g_stats.provider_events, __ATOMIC_RELAXED);
	snap_n = g_deferred_count;
	if (snap_n > NAMI_STARTUP_MAX) {
		snap_n = NAMI_STARTUP_MAX;
	}
	if (snap_n > 0u) {
		memcpy(snap, g_deferred, (size_t)snap_n * sizeof(snap[0]));
	}
	startup_unlock();

	int n = snprintf(buf, cap,
	    "early=%u post=%u deferred=%u resolved=%u pending=%u exhausted=%u failed=%u providers=%u\n",
	    (unsigned)st.early_ran, (unsigned)st.post_ran,
	    (unsigned)st.deferred_total, (unsigned)st.deferred_resolved,
	    (unsigned)st.deferred_pending, (unsigned)st.deferred_exhausted,
	    (unsigned)st.deferred_failed, (unsigned)st.provider_events);
	size_t off = (n > 0) ? ((size_t)n < cap ? (size_t)n : cap - 1u) : 0u;

	for (uint32_t i = 0; i < snap_n && off + 1u < cap; i++) {
		const struct nami_startup_entry *e = snap[i].entry;
		int k = snprintf(buf + off, cap - off,
		    "entry=%s rank=%u state=%s attempts=%u last_err=%d\n",
		    (e && e->name) ? e->name : "?",
		    e ? (unsigned)e->rank : 0u,
		    defer_state_str(snap[i].state),
		    (unsigned)snap[i].attempts,
		    snap[i].last_err);
		if (k > 0) {
			off = (off + (size_t)k < cap) ? (off + (size_t)k) : (cap - 1u);
		}
	}
	return off;
}

#ifdef KERNEL
static int
sysctl_nami_debug_startup SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	static char out_buf[NAMI_STARTUP_STATUS_MAX];
	size_t len = nami_startup_format_status(out_buf, sizeof(out_buf));
	return SYSCTL_OUT(req, out_buf, len + 1u);
}

SYSCTL_PROC(_nami_debug, OID_AUTO, startup, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, sysctl_nami_debug_startup, "A",
    "Pre-root/post-root NAMI_STARTUP_ENTRY counts and deferred-probe resolution state");
#else
void
nami_startup_test_reset(void)
{
	g_startup_spin = 0u;
	g_startup_early_done = 0u;
	g_startup_done = 0u;
	g_boot_pass_done = 0u;
	g_in_dispatch = 0u;
	g_drain_active = 0u;
	g_provider_gen = 0u;
	g_deferred_pending = 0u;
	g_last_provider_iface = NULL;
	memset(g_deferred, 0, sizeof(g_deferred));
	g_deferred_count = 0u;
	memset(&g_stats, 0, sizeof(g_stats));
	memset(g_test_entries, 0, sizeof(g_test_entries));
	g_test_entry_count = 0u;
}

void
nami_startup_test_set_entries(const struct nami_startup_entry *const *entries, size_t count)
{
	if (count > NAMI_STARTUP_MAX) {
		count = NAMI_STARTUP_MAX;
	}
	g_test_entry_count = count;
	for (size_t i = 0; i < count; i++) {
		g_test_entries[i] = entries[i];
	}
}

size_t
nami_startup_test_format_status(char *buf, size_t cap)
{
	return nami_startup_format_status(buf, cap);
}

void
nami_startup_test_log_unresolved(void)
{
	nami_startup_log_deferred_summary(true);
}
#endif /* KERNEL */

#endif /* !KERNEL || ARM64_BOARD_CONFIG_NAMI */
