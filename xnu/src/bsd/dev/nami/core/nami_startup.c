/*
 * NamiOS ranked post-root startup runner (SYS-12 step 3).
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <sys/systm.h>
#include <sys/errno.h>
#include <libkern/libkern.h>
#include <os/atomic_private.h>
#include "nami_startup.h"
#include "nami_kext.h"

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

#define NAMI_STARTUP_MAX 128

static int _Atomic nami_startup_done;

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

void
nami_startup_run(void)
{
	if (os_atomic_xchg(&nami_startup_done, 1, acq_rel) != 0) {
		return;
	}

	uintptr_t bytes = (uintptr_t)nami_startup_end - (uintptr_t)nami_startup_start;
	if (bytes % sizeof(struct nami_startup_entry) != 0) {
		printf("NAMI STARTUP: misaligned section size %lu (entry %zu)\n",
		    (unsigned long)bytes, sizeof(struct nami_startup_entry));
	}

	size_t n = bytes / sizeof(struct nami_startup_entry);
	if (n > NAMI_STARTUP_MAX) {
		printf("NAMI STARTUP: clamping %zu entries to %u\n", n, NAMI_STARTUP_MAX);
		n = NAMI_STARTUP_MAX;
	}

	const struct nami_startup_entry *list[NAMI_STARTUP_MAX];
	for (size_t i = 0; i < n; i++) {
		list[i] = &nami_startup_start[i];
	}
	if (n < NAMI_STARTUP_MAX) {
		n += nami_kext_collect_startup_entries(&list[n], NAMI_STARTUP_MAX - n);
	}
	if (n == 0) {
		printf("NAMI STARTUP: 0 entries\n");
		return;
	}

	/* Insertion sort by (rank, name). */
	for (size_t i = 1; i < n; i++) {
		const struct nami_startup_entry *cur = list[i];
		size_t j = i;
		while (j > 0 && nami_startup_cmp(cur, list[j - 1]) < 0) {
			list[j] = list[j - 1];
			j--;
		}
		list[j] = cur;
	}

	printf("NAMI STARTUP: running %zu entries\n", n);
	for (size_t i = 0; i < n; i++) {
		const struct nami_startup_entry *e = list[i];
		if (e->fn == NULL) {
			continue;
		}
		printf("NAMI STARTUP: [%u] %s\n", e->rank, e->name ? e->name : "?");
		e->fn();
	}
	printf("NAMI STARTUP: done (%zu entries)\n", n);
}

#endif /* ARM64_BOARD_CONFIG_NAMI */
