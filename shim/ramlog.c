/*
 * RAM log rescue. XNU keeps its console in a 4 MiB ring in its BSS
 * (sweet_ufs.c) and copies it to UFS every few seconds; a crash or hang
 * that resets the phone loses the unflushed tail. DRAM survives the warm
 * reset into fastboot, so before jumping to XNU the shim leaves a mailbox
 * above XNU's DRAM range (validated against FDT /memory) with the ring's
 * location, and the next shim boot copies the ring's last bytes to the
 * rescue area on UFS.
 *
 * All physical addresses are derived dynamically from FDT /memory and the
 * payload's (phys_base, mem_size) — zero hardcoded SM7250 addresses.
 * On Pixel 5 (xnu 0x100000000+0x17ec00000, RAM top 0x280000000), this
 * produces mirror=0x27f200000 and mailbox=0x27f800000 seamlessly.
 */
#include "log.h"
#include "ramlog.h"
#include "ufs.h"
#include "util.h"

#define RING_SIZE	(4u << 20)
#define MIRROR_SIZE	(RING_SIZE + 0x1000ULL)
#define MAILBOX_SIZE	0x1000ULL
#define RESCUE_DATA	((UFS_RESCUE_BLOCKS - 1) * 4096u)

/* Offsets above xnu_end (matching mkadt.py: pram +4M, mirror +6M, mailbox +12M, top guard +16M..+20M). */
#define STASH_MIRROR_OFF	0x600000ULL
#define STASH_MAILBOX_OFF	0xc00000ULL
/* Offsets below RAM top when no payload is present (probe-only run). */
#define TOP_MIRROR_BACK		0x0e00000ULL
#define TOP_MAILBOX_BACK	0x0800000ULL
#define TOP_GUARD_BYTES		0x0400000ULL

struct mailbox {
	char magic[8];			/* "SWEETRAM" */
	uint64_t ring_pa, total_pa, ring_size;
};

static uint8_t rescue_buf[16 * 4096];	/* written in 16-block chunks */

static int ramlog_enabled;
static uint64_t mirror_pa, mailbox_pa;
static uint64_t valid_lo, valid_hi;
static struct fdt_mem_region saved_mem[FDT_MAX_MEM_REGIONS];
static int saved_n_mem;

static int in_mem_regions(const struct fdt_mem_region *mem, int n_mem, uint64_t addr, uint64_t len)
{
	if (len == 0 || addr + len < addr)
		return 0;
	for (int i = 0; i < n_mem; i++) {
		uint64_t r0 = mem[i].base;
		uint64_t r1 = r0 + mem[i].size;
		if (r1 < r0)
			continue;
		if (addr >= r0 && addr + len <= r1)
			return 1;
	}
	return 0;
}

static int ring_ptr_valid(uint64_t addr, uint64_t len)
{
	if ((addr & 7ULL) || addr + len < addr)
		return 0;
	if (valid_hi > valid_lo)
		return addr >= valid_lo && addr + len <= valid_hi;
	return in_mem_regions(saved_mem, saved_n_mem, addr, len);
}

int ramlog_init(const struct fdt_mem_region *mem, int n_mem,
		uint64_t xnu_base, uint64_t xnu_size)
{
	ramlog_enabled = 0;
	mirror_pa = 0;
	mailbox_pa = 0;
	valid_lo = 0;
	valid_hi = 0;
	saved_n_mem = 0;

	if (!mem || n_mem <= 0) {
		log_printf("ramlog: no FDT /memory ranges, skipped\n");
		return 0;
	}
	int copy_n = n_mem < FDT_MAX_MEM_REGIONS ? n_mem : FDT_MAX_MEM_REGIONS;
	for (int i = 0; i < copy_n; i++)
		saved_mem[i] = mem[i];
	saved_n_mem = copy_n;

	uint64_t cand_mirror = 0, cand_mailbox = 0;
	if (xnu_size != 0 && xnu_base + xnu_size > xnu_base) {
		uint64_t xnu_end = xnu_base + xnu_size;
		cand_mirror = xnu_end + STASH_MIRROR_OFF;
		cand_mailbox = xnu_end + STASH_MAILBOX_OFF;
		valid_lo = xnu_base;
		valid_hi = xnu_end;
	} else {
		/* No payload: locate the highest DRAM bank with >= 32 MiB and mirror Pixel 5's top layout. */
		uint64_t best_top = 0;
		for (int i = 0; i < copy_n; i++) {
			if (mem[i].size < (32ULL << 20))
				continue;
			uint64_t top = mem[i].base + mem[i].size;
			if (top > best_top)
				best_top = top;
		}
		if (best_top > TOP_MIRROR_BACK) {
			cand_mirror = best_top - TOP_MIRROR_BACK;
			cand_mailbox = best_top - TOP_MAILBOX_BACK;
		}
	}

	if (!cand_mirror || !cand_mailbox ||
	    !in_mem_regions(saved_mem, saved_n_mem, cand_mirror, MIRROR_SIZE) ||
	    !in_mem_regions(saved_mem, saved_n_mem, cand_mailbox, MAILBOX_SIZE + TOP_GUARD_BYTES)) {
		log_printf("ramlog: no safe stash above XNU in FDT /memory, skipped\n");
		return 0;
	}

	mirror_pa = cand_mirror;
	mailbox_pa = cand_mailbox;
	ramlog_enabled = 1;
	log_printf("ramlog: mirror %lx mailbox %lx\n", mirror_pa, mailbox_pa);
	return 1;
}

static int magic_ok(const volatile char *m, const char *want)
{
	for (int i = 0; i < 8; i++)
		if (m[i] != want[i])
			return 0;
	return 1;
}

void ramlog_arm(uint64_t ring_pa, uint64_t total_pa)
{
	if (!ramlog_enabled || !mailbox_pa)
		return;
	volatile struct mailbox *mb = (volatile struct mailbox *)(uintptr_t)mailbox_pa;
	mb->ring_pa = ring_pa;
	mb->total_pa = total_pa;
	mb->ring_size = RING_SIZE;
	const char *m = "SWEETRAM";
	for (int i = 0; i < 8; i++)
		mb->magic[i] = m[i];
	__asm__ volatile("dsb sy" ::: "memory");
	log_printf("ramlog: armed @%lx, ring %lx total %lx\n", mailbox_pa, ring_pa, total_pa);
}

static int rescue_from(uint64_t ring, uint64_t total, const char *what);

void ramlog_rescue(void)
{
	if (!ramlog_enabled || !mirror_pa || !mailbox_pa)
		return;
	volatile char *mh = (volatile char *)(uintptr_t)mirror_pa;
	if ((magic_ok(mh, "SWEETMIR") || magic_ok(mh, "NAMIMIR\0")) &&
	    *(volatile uint32_t *)(uintptr_t)(mirror_pa + 16) == RING_SIZE) {
		uint64_t total = *(volatile uint64_t *)(uintptr_t)(mirror_pa + 8);
		mh[0] = 0;
		rescue_from(mirror_pa + 0x1000, total, "uncached mirror");
		return;
	}
	volatile struct mailbox *mb = (volatile struct mailbox *)(uintptr_t)mailbox_pa;
	if (!magic_ok(mb->magic, "SWEETRAM") && !magic_ok(mb->magic, "NAMIRAM\0")) {
		log_printf("ramlog: no mailbox\n");
		return;
	}
	uint64_t ring = mb->ring_pa, totp = mb->total_pa;
	mb->magic[0] = 0;	/* one rescue per kernel run */
	if (mb->ring_size != RING_SIZE || !ring_ptr_valid(ring, RING_SIZE) ||
	    !ring_ptr_valid(totp, sizeof(uint64_t))) {
		log_printf("ramlog: bad mailbox ring %lx total %lx\n", ring, totp);
		return;
	}
	rescue_from(ring, *(volatile uint64_t *)(uintptr_t)totp,
		    "cached ring (stale where caches were dirty)");
}

static int rescue_from(uint64_t ring, uint64_t total, const char *what)
{
	uint32_t n = total < RESCUE_DATA ? (uint32_t)total : RESCUE_DATA;
	uint64_t start = total - n;
	/* Block 0: header "SWEETRSC", u64 total, u32 bytes; then the bytes. */
	uint32_t blocks = 1 + (n + 4095) / 4096;
	for (uint32_t b = 0; b < blocks; b += 16) {
		uint32_t c = blocks - b < 16 ? blocks - b : 16;
		for (uint32_t i = 0; i < c * 4096; i++) {
			uint64_t at = (uint64_t)b * 4096 + i;	/* byte offset in the rescue area */
			uint8_t v = 0;
			if (at >= 4096 && at - 4096 < n)
				v = *(volatile uint8_t *)(uintptr_t)(ring + (start + at - 4096) % RING_SIZE);
			rescue_buf[i] = v;
		}
		if (b == 0) {
			const char *m = "SWEETRSC";
			for (int i = 0; i < 8; i++)
				rescue_buf[i] = (uint8_t)m[i];
			for (int i = 0; i < 8; i++)
				rescue_buf[8 + i] = (uint8_t)(total >> (8 * i));
			for (int i = 0; i < 4; i++)
				rescue_buf[16 + i] = (uint8_t)(n >> (8 * i));
		}
		if (ufs_rescue_write(b, c, rescue_buf)) {
			log_printf("ramlog: rescue write failed\n");
			return -1;
		}
	}
	log_printf("ramlog: rescued %u bytes of %lu from the previous kernel (%s)\n", n, total, what);
	return 0;
}
