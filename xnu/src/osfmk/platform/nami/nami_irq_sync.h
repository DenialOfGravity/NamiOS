/*
 * nami_irq_sync.h - attach/detach of an interrupt handler against its dispatch (SYS-59).
 *
 * Used by nami_gic_spi.c (SPI/ESPI slots, per-CPU marks) and nami_gic_its.c (LPI slots).
 * Plain C atomics only, so tools/tests/test_sys59_kpi.py compiles this file on the host.
 *
 * Two independent problems:
 *
 * 1. Handler and argument are two words. A writer updates them while another CPU may be
 *    dispatching, so each slot is a sequence lock: odd while being written; the reader
 *    retries until it saw one even value on both sides of its two loads. Writers are
 *    serialised by the caller's lock and hold it with interrupts off, so a reader never
 *    spins on a writer it has itself interrupted. Dispatch writes nothing shared.
 *
 * 2. Detach must know when no CPU still runs the old handler. Each CPU has a word of its
 *    own (its own cache line) saying which INTID it is dispatching, with a count so two
 *    runs of one INTID differ. Dispatch: write the word, DMB ISH, read the slot.
 *    Detach: write the slot, DMB ISH, read the words. With both barriers either the
 *    dispatch sees the cleared slot or the detach sees the mark (store-buffering pattern;
 *    a release/acquire pair alone does not order a store before a later load).
 *    The mark is cleared with a store-release, so what the handler wrote is visible to
 *    the detacher that saw the mark go.
 *
 * Cost per device interrupt: one store to a CPU-local line, one DMB ISH, a few loads and
 * one store-release. No lock, no read-modify-write, no line shared between CPUs is written.
 */
#ifndef _NAMI_IRQ_SYNC_H_
#define _NAMI_IRQ_SYNC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef void (*nami_irq_fn_t)(void *arg);

struct nami_irq_pair {
	uint32_t      seq;
	nami_irq_fn_t fn;
	void         *arg;
};

/* Caller serialises writers and has interrupts off. */
static inline void
nami_irq_pair_write(struct nami_irq_pair *p, nami_irq_fn_t fn, void *arg)
{
	uint32_t seq = __atomic_load_n(&p->seq, __ATOMIC_RELAXED);

	__atomic_store_n(&p->seq, seq + 1u, __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_RELEASE);
	__atomic_store_n(&p->fn, fn, __ATOMIC_RELAXED);
	__atomic_store_n(&p->arg, arg, __ATOMIC_RELAXED);
	__atomic_store_n(&p->seq, seq + 2u, __ATOMIC_RELEASE);
}

/* Returns the handler (NULL: none) and, through *arg, the argument registered with it. */
static inline nami_irq_fn_t
nami_irq_pair_read(const struct nami_irq_pair *p, void **arg)
{
	for (;;) {
		uint32_t seq = __atomic_load_n(&p->seq, __ATOMIC_ACQUIRE);
		nami_irq_fn_t fn = __atomic_load_n(&p->fn, __ATOMIC_RELAXED);
		void *a = __atomic_load_n(&p->arg, __ATOMIC_RELAXED);

		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		if ((seq & 1u) == 0u && __atomic_load_n(&p->seq, __ATOMIC_RELAXED) == seq) {
			*arg = a;
			return fn;
		}
	}
}

/* One per CPU. word = count << 32 | INTID being dispatched; INTID 0 (an SGI) means none. */
struct nami_irq_cpu {
	uint64_t word;
} __attribute__((aligned(128)));

/* Only the CPU that owns c calls enter and exit, with interrupts off; dispatch does not nest. */
static inline void
nami_irq_cpu_enter(struct nami_irq_cpu *c, uint32_t intid)
{
	uint64_t count = (__atomic_load_n(&c->word, __ATOMIC_RELAXED) >> 32) + 1u;

	__atomic_store_n(&c->word, (count << 32) | intid, __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
}

static inline void
nami_irq_cpu_exit(struct nami_irq_cpu *c)
{
	uint64_t w = __atomic_load_n(&c->word, __ATOMIC_RELAXED);

	__atomic_store_n(&c->word, w & ~0xffffffffULL, __ATOMIC_RELEASE);
}

/*
 * After the slot of intid was cleared: waits until every CPU that was dispatching intid
 * has left that dispatch. expired() is polled while waiting; false: gave up.
 */
static inline bool
nami_irq_cpus_wait(const struct nami_irq_cpu *cpus, unsigned ncpus, uint32_t intid,
    bool (*expired)(void *ctx), void *ctx)
{
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	for (unsigned i = 0; i < ncpus; i++) {
		uint64_t w = __atomic_load_n(&cpus[i].word, __ATOMIC_ACQUIRE);

		if ((uint32_t)w != intid) {
			continue;
		}
		while (__atomic_load_n(&cpus[i].word, __ATOMIC_ACQUIRE) == w) {
			if (expired(ctx)) {
				return false;
			}
#if defined(__aarch64__)
			__asm__ volatile ("yield");
#endif
		}
	}
	return true;
}

#endif /* _NAMI_IRQ_SYNC_H_ */
