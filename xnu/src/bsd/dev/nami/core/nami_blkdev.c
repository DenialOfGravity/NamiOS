/*
 * nami_blkdev.c — Generic NamiOS block-storage registration, GPT partition discovery,
 * 512 B <-> native-block framing, BSD block/char root-disk plumbing, write-guard,
 * async I/O worker, and persistent console/crash log flusher (SYS-20).
 *
 * Dual-compiles in XNU (KERNEL) and standalone host unit tests (!KERNEL).
 */
#if !defined(KERNEL) || defined(ARM64_BOARD_CONFIG_NAMI)

#ifdef KERNEL
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/buf.h>
#include <sys/conf.h>
#include <sys/disk.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/uio.h>
#include <sys/sysctl.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <libkern/libkern.h>
#include <libkern/crc.h>
#include <os/atomic_private.h>
#include "nami_sysctl.h"
#include "nami_startup.h"
#include "nami_log.h"
#include "nami_kpi.h"

extern kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *);
extern void thread_deallocate(thread_t);
extern void thread_set_thread_name(thread_t, const char *);
extern int hz;
#else
#include <errno.h>
#include <limits.h>
#include <string.h>
#endif

#include "nami_blkdev.h"

#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif
#ifndef MAX
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#endif

/* --------------------------------------------------------------------------
 * Backend registry (shared between KERNEL and host unit tests)
 * -------------------------------------------------------------------------- */

struct nami_blkdev_slot {
	const struct nami_blkdev_ops *ops;
	void                         *ctx;
	struct nami_blkdev_info       initial_info;
	bool                          has_initial_info;
};

static struct nami_blkdev_slot g_blkdev_slots[NAMI_BLKDEV_MAX_BACKENDS];
static uint32_t g_blkdev_slot_count;

bool
nami_blkdev_valid_block_size(uint32_t block_size)
{
	return block_size >= NAMI_BLKDEV_MIN_BLOCK_SIZE &&
	       block_size <= NAMI_BLKDEV_MAX_BLOCK_SIZE &&
	       (block_size & (block_size - 1u)) == 0;
}

int
nami_blkdev_register(const struct nami_blkdev_ops *ops, void *ctx,
    const struct nami_blkdev_info *initial_info)
{
	if (!NAMI_ABI_CHECK("nami_blkdev_ops", ops, NAMI_BLKDEV_OPS_ABI_VERSION)) {
		return EINVAL;
	}
	if (ops->name == NULL || ops->read_blocks == NULL || ops->write_blocks == NULL) {
		return EINVAL;
	}
	if (ops->probe == NULL) {
		if (initial_info == NULL || !nami_blkdev_valid_block_size(initial_info->block_size) ||
		    initial_info->max_xfer_bytes < initial_info->block_size) {
			return EINVAL;
		}
	}
	if (g_blkdev_slot_count >= NAMI_BLKDEV_MAX_BACKENDS) {
		return ENOSPC;
	}
	struct nami_blkdev_slot *s = &g_blkdev_slots[g_blkdev_slot_count++];
	s->ops = ops;
	s->ctx = ctx;
	if (initial_info != NULL) {
		s->initial_info = *initial_info;
		s->has_initial_info = true;
	} else {
		memset(&s->initial_info, 0, sizeof(s->initial_info));
		s->has_initial_info = false;
	}
	return 0;
}

uint32_t
nami_blkdev_registered_count(void)
{
	return g_blkdev_slot_count;
}

#ifndef KERNEL
void
nami_blkdev_reset_for_test(void)
{
	memset(g_blkdev_slots, 0, sizeof(g_blkdev_slots));
	g_blkdev_slot_count = 0;
}
#endif

/* --------------------------------------------------------------------------
 * Pure geometry, GPT, volume header, write-guard & framing helpers
 * -------------------------------------------------------------------------- */

static inline uint32_t
blk_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t
blk_le64(const uint8_t *p)
{
	return (uint64_t)blk_le32(p) | ((uint64_t)blk_le32(p + 4) << 32);
}

static inline uint32_t
blk_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

uint64_t
nami_blkdev_tail_blocks(uint32_t block_size)
{
	if (!nami_blkdev_valid_block_size(block_size)) {
		return 0;
	}
	return ((uint64_t)NAMI_BLKDEV_TAIL_BYTES + block_size - 1u) / block_size;
}

uint64_t
nami_blkdev_log_tail_blocks(uint32_t block_size)
{
	if (!nami_blkdev_valid_block_size(block_size)) {
		return 0;
	}
	return ((uint64_t)NAMI_BLKDEV_LOG_TAIL_BYTES + block_size - 1u) / block_size;
}

uint64_t
nami_blkdev_crash_blocks(uint32_t block_size)
{
	if (!nami_blkdev_valid_block_size(block_size)) {
		return 0;
	}
	return ((uint64_t)NAMI_BLKDEV_CRASH_BYTES + block_size - 1u) / block_size;
}

/*
 * Parse HFS+/HFSX volume header (byte +1024, BE) or APFS NXSB container superblock
 * (byte +32, LE) and return volume size in native `block_size` blocks (rounded up),
 * or 0 if unrecognized/invalid.
 */
uint64_t
nami_blkdev_probe_volume_blocks(const uint8_t *blk0, size_t len, uint32_t block_size)
{
	if (blk0 == NULL || !nami_blkdev_valid_block_size(block_size)) {
		return 0;
	}
	if (len >= 1024u + 48u) {
		const uint8_t *h = blk0 + 1024u;
		if ((h[0] == 'H' && h[1] == '+') || (h[0] == 'H' && h[1] == 'X')) {
			uint32_t bsz = blk_be32(h + 40);
			uint32_t tot = blk_be32(h + 44);
			if (bsz < 512u || (bsz & (bsz - 1u)) != 0 || tot == 0) {
				return 0;
			}
			uint64_t bytes = (uint64_t)bsz * (uint64_t)tot;
			if (bytes > UINT64_MAX - (block_size - 1u)) {
				return 0;
			}
			return (bytes + block_size - 1u) / block_size;
		}
	}
	if (len >= 48u && blk0[32] == 'N' && blk0[33] == 'X' && blk0[34] == 'S' && blk0[35] == 'B') {
		uint32_t bsz = blk_le32(blk0 + 36);
		uint64_t tot = blk_le64(blk0 + 40);
		if (bsz < 4096u || bsz > 65536u || (bsz & (bsz - 1u)) != 0 || tot == 0 ||
		    tot > (UINT64_MAX - block_size) / bsz) {
			return 0;
		}
		return (tot * (uint64_t)bsz + block_size - 1u) / block_size;
	}
	return 0;
}

#define NAMI_GPT_MAX_TABLE_BYTES (1u << 20)

int
nami_blkdev_parse_gpt_header(const uint8_t *hdr, uint32_t block_size,
    struct nami_gpt_header_info *out)
{
	if (hdr == NULL || out == NULL || !nami_blkdev_valid_block_size(block_size)) {
		return EINVAL;
	}
	if (memcmp(hdr, "EFI PART", 8) != 0) {
		return ENXIO;
	}
	uint32_t hdr_size = blk_le32(hdr + 12);
	if (hdr_size < 92u || hdr_size > block_size) {
		return ENXIO;
	}
	uint64_t first_usable = blk_le64(hdr + 40);
	uint64_t last_usable  = blk_le64(hdr + 48);
	uint64_t entry_lba    = blk_le64(hdr + 72);
	uint32_t nent         = blk_le32(hdr + 80);
	uint32_t esz          = blk_le32(hdr + 84);
	if (entry_lba < 2u || esz != 128u || nent == 0) {
		return ENXIO;
	}
	if ((uint64_t)nent * (uint64_t)esz > NAMI_GPT_MAX_TABLE_BYTES) {
		return ENXIO;
	}
	if (last_usable != 0 && last_usable < first_usable) {
		return ENXIO;
	}
	out->entry_lba = entry_lba;
	out->first_usable_lba = first_usable;
	out->last_usable_lba = last_usable;
	out->nent = nent;
	out->esz = esz;
	return 0;
}

int
nami_blkdev_find_gpt_entry(const uint8_t *entries, uint32_t nent, uint32_t esz,
    const char *want, uint64_t *first_out, uint64_t *nblocks_out)
{
	if (entries == NULL || want == NULL || want[0] == '\0' ||
	    first_out == NULL || nblocks_out == NULL || esz != 128u) {
		return EINVAL;
	}
	for (uint32_t i = 0; i < nent; i++) {
		const uint8_t *e = entries + (size_t)i * esz;
		/* Skip unused entries (all-zero 16-byte Type GUID). */
		uint8_t type_or = 0;
		for (unsigned b = 0; b < 16u; b++) {
			type_or |= e[b];
		}
		if (type_or == 0) {
			continue;
		}
		char name[37];
		unsigned c;
		bool bad_char = false;
		for (c = 0; c < 36u; c++) {
			uint16_t ch = (uint16_t)(e[56u + 2u * c] | ((uint16_t)e[57u + 2u * c] << 8));
			if (ch == 0) {
				break;
			}
			if (ch > 0x7fu) {
				bad_char = true;
				break;
			}
			name[c] = (char)ch;
		}
		if (bad_char) {
			continue;
		}
		name[c] = '\0';
		if (strcmp(name, want) != 0) {
			continue;
		}
		uint64_t first = blk_le64(e + 32);
		uint64_t last  = blk_le64(e + 40);
		if (first < 2u || last < first || (last - first) == UINT64_MAX) {
			return ENXIO;
		}
		*first_out = first;
		*nblocks_out = (last - first) + 1u;
		return 0;
	}
	return ENOENT;
}

int
nami_blkdev_discover_partition(const struct nami_blkdev_ops *ops, void *ctx,
    const struct nami_blkdev_info *info, const char *want,
    struct nami_blkdev_part *part_out, void *scratch, size_t scratch_len)
{
	if (ops == NULL || ops->read_blocks == NULL || info == NULL ||
	    want == NULL || part_out == NULL || scratch == NULL) {
		return EINVAL;
	}
	uint32_t bs = info->block_size;
	if (!nami_blkdev_valid_block_size(bs) || info->max_xfer_bytes < bs) {
		return EINVAL;
	}
	size_t min_scratch = MAX((size_t)bs, (size_t)4096u);
	if (scratch_len < min_scratch) {
		return EINVAL;
	}

	uint8_t *buf = (uint8_t *)scratch;
	uint64_t first = 0, nblocks = 0;

	if ((info->flags & NAMI_BLKDEV_F_NO_GPT) != 0 || strcmp(want, "raw") == 0) {
		if (info->total_blocks == 0) {
			return ENXIO;
		}
		first = 0;
		nblocks = info->total_blocks;
	} else {
		int err = ops->read_blocks(ctx, 1u, 1u, buf);
		if (err != 0) {
			return err;
		}
		struct nami_gpt_header_info gpt;
		err = nami_blkdev_parse_gpt_header(buf, bs, &gpt);
		if (err != 0) {
			return err;
		}
		/* Read GPT entry array in chunks that fit both scratch and max_xfer_bytes. */
		uint32_t cap_bytes = (uint32_t)MIN((uint64_t)scratch_len, (uint64_t)info->max_xfer_bytes);
		uint32_t chunk_blks = cap_bytes / bs;
		if (chunk_blks == 0) {
			return EINVAL;
		}
		uint32_t ents_per_blk = bs / gpt.esz; /* bs >= 512 (pow2), esz == 128 => exact */
		uint32_t remaining = gpt.nent;
		uint64_t cur_lba = gpt.entry_lba;
		bool found = false;
		while (remaining > 0) {
			uint32_t need_blks = (remaining + ents_per_blk - 1u) / ents_per_blk;
			uint32_t take_blks = MIN(need_blks, chunk_blks);
			uint32_t take_ents = MIN(remaining, take_blks * ents_per_blk);
			err = ops->read_blocks(ctx, cur_lba, take_blks, buf);
			if (err != 0) {
				return err;
			}
			err = nami_blkdev_find_gpt_entry(buf, take_ents, gpt.esz, want, &first, &nblocks);
			if (err == 0) {
				found = true;
				break;
			}
			if (err != ENOENT) {
				return err;
			}
			cur_lba += take_blks;
			remaining -= take_ents;
		}
		if (!found) {
			return ENOENT;
		}
		if (first > UINT64_MAX - nblocks) {
			return ENXIO;
		}
		if (info->total_blocks != 0 &&
		    (first >= info->total_blocks || nblocks > info->total_blocks - first)) {
			return ENXIO;
		}
	}

	memset(part_out, 0, sizeof(*part_out));
	part_out->first_block = first;
	part_out->nblocks = nblocks;
	part_out->block_size = bs;
	part_out->max_xfer_bytes = info->max_xfer_bytes;
	part_out->secsize = 512u;
	part_out->writable = false;

	/* Probe volume header (HFS+ at +1024 or APFS NXSB at +32) in first 4 KiB. */
	uint32_t probe_bytes = MAX(bs, 4096u);
	uint32_t probe_blks = probe_bytes / bs;
	if (nblocks >= probe_blks && (uint64_t)probe_blks * bs <= info->max_xfer_bytes) {
		if (ops->read_blocks(ctx, first, probe_blks, buf) == 0) {
			part_out->vol_blocks = nami_blkdev_probe_volume_blocks(buf, probe_bytes, bs);
		}
	}
	return 0;
}

int
nami_blkdev_check_write(const struct nami_blkdev_part *part, uint64_t lba, uint32_t count,
    enum nami_blkdev_writer who, int guard_mode, uint32_t *hits_inout,
    bool *violation_out, uint64_t *allowed_lo_out, uint64_t *allowed_hi_out)
{
	if (violation_out != NULL) {
		*violation_out = false;
	}
	if (allowed_lo_out != NULL) {
		*allowed_lo_out = 0;
	}
	if (allowed_hi_out != NULL) {
		*allowed_hi_out = 0;
	}
	if (part == NULL || !part->writable || part->nblocks == 0 ||
	    !nami_blkdev_valid_block_size(part->block_size) || count == 0 ||
	    part->first_block > UINT64_MAX - part->nblocks) {
		return EPERM;
	}
	if (part->max_xfer_bytes != 0 &&
	    (uint64_t)count > (uint64_t)part->max_xfer_bytes / part->block_size) {
		return EINVAL;
	}
	/*
	 * Hard partition-bounds interlock (ALWAYS enforced, even when guard_mode == 0):
	 * prevents any write to MBR, GPT, or any Android partition outside the root partition.
	 */
	if (lba < part->first_block) {
		return EPERM;
	}
	uint64_t rel = lba - part->first_block;
	if (rel >= part->nblocks || count > part->nblocks - rel) {
		return EPERM;
	}

	uint64_t tail_blocks = nami_blkdev_tail_blocks(part->block_size);
	if (guard_mode == NAMI_BLKDEV_GUARD_OFF || part->nblocks <= tail_blocks) {
		return 0;
	}

	uint64_t end = rel + count; /* overflow-free: count <= nblocks - rel */
	uint64_t lo, hi;
	if (who == NAMI_BLKDEV_W_LOG) {
		uint64_t log_blocks = nami_blkdev_log_tail_blocks(part->block_size);
		uint64_t crash_blocks = nami_blkdev_crash_blocks(part->block_size);
		lo = part->nblocks - log_blocks - crash_blocks;
		hi = part->nblocks;
	} else {
		lo = 0;
		hi = part->nblocks - tail_blocks;
		if (part->vol_blocks != 0 && part->vol_blocks < hi) {
			hi = part->vol_blocks;
		}
	}
	if (allowed_lo_out != NULL) {
		*allowed_lo_out = lo;
	}
	if (allowed_hi_out != NULL) {
		*allowed_hi_out = hi;
	}
	if (rel >= lo && end <= hi) {
		return 0;
	}

	if (violation_out != NULL) {
		*violation_out = true;
	}
	if (hits_inout != NULL) {
		(*hits_inout)++;
	}
	return guard_mode == NAMI_BLKDEV_GUARD_ENFORCE ? EPERM : 0;
}

int
nami_blkdev_xfer_core(const struct nami_blkdev_ops *ops, void *ctx,
    struct nami_blkdev_part *part, int guard_mode, uint32_t *hits_inout,
    nami_blkdev_guard_log_fn log_fn, uint64_t off, uint32_t count, void *buf,
    bool is_read, uint8_t *scratch, uint32_t *done_out)
{
	if (done_out != NULL) {
		*done_out = 0;
	}
	if (ops == NULL || part == NULL || !nami_blkdev_valid_block_size(part->block_size) ||
	    part->nblocks == 0 || scratch == NULL || (count > 0 && buf == NULL)) {
		return EINVAL;
	}
	if (!is_read && !part->writable) {
		return EROFS;
	}
	uint32_t bs = part->block_size;
	if (part->nblocks > UINT64_MAX / bs) {
		return EINVAL;
	}
	uint64_t part_bytes = part->nblocks * bs;
	if (off > part_bytes || count > part_bytes - off) {
		return EINVAL;
	}
	if (count == 0) {
		return 0;
	}
	uint32_t max_blks = part->max_xfer_bytes / bs;
	if (max_blks == 0) {
		return EINVAL;
	}

	uint8_t *io_buf = (uint8_t *)buf;
	uint32_t done = 0;
	int err = 0;

	while (done < count) {
		uint64_t pos = off + done;
		uint64_t rel_blk = pos / bs;
		uint32_t skip = (uint32_t)(pos % bs);
		uint32_t rem = count - done;

		if (skip != 0 || rem < bs) {
			uint32_t chunk = MIN(rem, bs - skip);
			uint64_t abs_lba = part->first_block + rel_blk;
			if (is_read) {
				err = ops->read_blocks(ctx, abs_lba, 1u, scratch);
				if (err == 0) {
					memcpy(io_buf + done, scratch + skip, chunk);
				}
			} else {
				bool viol = false;
				uint64_t lo = 0, hi = 0;
				err = nami_blkdev_check_write(part, abs_lba, 1u, NAMI_BLKDEV_W_FS,
				    guard_mode, hits_inout, &viol, &lo, &hi);
				if (viol && log_fn != NULL) {
					log_fn(abs_lba, 1u, NAMI_BLKDEV_W_FS, guard_mode, lo, hi,
					    hits_inout ? *hits_inout : 0);
				}
				if (err == 0) {
					err = ops->read_blocks(ctx, abs_lba, 1u, scratch);
				}
				if (err == 0) {
					memcpy(scratch + skip, io_buf + done, chunk);
					if (rel_blk == 0 && bs >= 4096u) {
						uint64_t vb = nami_blkdev_probe_volume_blocks(scratch, bs, bs);
						if (vb != 0 && vb != part->vol_blocks) {
							part->vol_blocks = vb;
						}
					}
					err = ops->write_blocks(ctx, abs_lba, 1u, scratch);
				}
			}
			if (err != 0) {
				break;
			}
			done += chunk;
		} else {
			uint32_t blks = MIN(rem / bs, max_blks);
			uint32_t bytes = blks * bs;
			uint64_t abs_lba = part->first_block + rel_blk;
			if (is_read) {
				err = ops->read_blocks(ctx, abs_lba, blks, io_buf + done);
			} else {
				bool viol = false;
				uint64_t lo = 0, hi = 0;
				err = nami_blkdev_check_write(part, abs_lba, blks, NAMI_BLKDEV_W_FS,
				    guard_mode, hits_inout, &viol, &lo, &hi);
				if (viol && log_fn != NULL) {
					log_fn(abs_lba, blks, NAMI_BLKDEV_W_FS, guard_mode, lo, hi,
					    hits_inout ? *hits_inout : 0);
				}
				if (err == 0) {
					if (rel_blk == 0 && bytes >= 4096u) {
						uint64_t vb = nami_blkdev_probe_volume_blocks(io_buf + done, 4096u, bs);
						if (vb != 0 && vb != part->vol_blocks) {
							part->vol_blocks = vb;
						}
					}
					err = ops->write_blocks(ctx, abs_lba, blks, io_buf + done);
				}
			}
			if (err != 0) {
				break;
			}
			done += bytes;
		}
	}

	if (done_out != NULL) {
		*done_out = done;
	}
	return err;
}

/* --------------------------------------------------------------------------
 * XNU kernel BSD root-disk, sysctl, async worker, and persistent log layer
 * -------------------------------------------------------------------------- */
#ifdef KERNEL

static struct {
	const struct nami_blkdev_ops *ops;
	void                         *ctx;
	struct nami_blkdev_info       info;
	struct nami_blkdev_part       part;
	uint8_t                      *rmw_buf;
	int                           bmajor;
	int                           cmajor;
	dev_t                         bdev;
	bool                          ready;
	char                          part_name[64];
} nb;

static LCK_GRP_DECLARE(nami_blkdev_grp, "nami_blkdev");
static LCK_MTX_DECLARE(nami_blkdev_lock, &nami_blkdev_grp);

static int nami_blkdev_guard = NAMI_BLKDEV_GUARD_LOG; /* 0 off, 1 log, 2 enforce */
static uint32_t nami_blkdev_guard_hits;

SYSCTL_NODE(_nami, OID_AUTO, storage, CTLFLAG_RW | CTLFLAG_LOCKED, 0,
    "Generic block-storage and root-disk controls");

static int
sysctl_nami_blkdev_guard SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, nami_blkdev_guard, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > 2) {
		return EINVAL;
	}
	nami_blkdev_guard = value;
	printf("SWEET UFS GUARD: mode %d (%s)\n", value,
	    value == 2 ? "enforce" : value == 1 ? "log" : "off");
	return 0;
}

SYSCTL_PROC(_nami_storage, OID_AUTO, guard, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_nami_blkdev_guard, "I", "NamiOS storage write guard: 0 off, 1 log, 2 enforce");
SYSCTL_UINT(_nami_storage, OID_AUTO, guard_hits, CTLFLAG_RD | CTLFLAG_LOCKED,
    &nami_blkdev_guard_hits, 0, "NamiOS storage write guard violations since boot");

/* Backwards-compatible aliases under nami.ufs.* (used by Knobs.json / scripts). */
SYSCTL_PROC(_nami_ufs, OID_AUTO, guard, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_nami_blkdev_guard, "I", "SWEET UFS write guard: 0 off, 1 log, 2 enforce");
SYSCTL_UINT(_nami_ufs, OID_AUTO, guard_hits, CTLFLAG_RD | CTLFLAG_LOCKED,
    &nami_blkdev_guard_hits, 0, "SWEET UFS write guard violations since boot");

static int
sysctl_nami_storage_info SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char s[256];
	int n = snprintf(s, sizeof(s),
	    "ready=%d backend=%s part=%s bs=%u sec=%u first=0x%llx nblocks=%llu vol=%llu rw=%d guard=%d hits=%u",
	    nb.ready ? 1 : 0,
	    (nb.ops != NULL && nb.ops->name != NULL) ? nb.ops->name : "none",
	    nb.part_name[0] ? nb.part_name : "-",
	    nb.part.block_size, nb.part.secsize,
	    (unsigned long long)nb.part.first_block,
	    (unsigned long long)nb.part.nblocks,
	    (unsigned long long)nb.part.vol_blocks,
	    nb.part.writable ? 1 : 0,
	    nami_blkdev_guard, nami_blkdev_guard_hits);
	return SYSCTL_OUT(req, s, (size_t)MIN(n, (int)sizeof(s) - 1) + 1);
}
SYSCTL_PROC(_nami_storage, OID_AUTO, info, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_nami_storage_info, "A", "Active NamiOS root block device geometry and status");

static void
nami_blkdev_log_guard_violation(uint64_t lba, uint32_t count, enum nami_blkdev_writer who,
    int guard_mode, uint64_t lo, uint64_t hi, uint32_t hits)
{
	if (hits <= 50u || (hits % 1000u) == 0) {
		char name[32] = "?";
		proc_selfname(name, sizeof(name));
		printf("SWEET UFS GUARD: %s write lun %u lba 0x%llx n %u from %s%s "
		    "(allowed rel 0x%llx-0x%llx, hit %u)\n",
		    guard_mode == NAMI_BLKDEV_GUARD_ENFORCE ? "refused" : "would refuse",
		    nb.info.lun, (unsigned long long)lba, count, name,
		    who == NAMI_BLKDEV_W_LOG ? " [sweetlog]" : "",
		    (unsigned long long)lo, (unsigned long long)hi, hits);
	}
}

static int
nami_blkdev_write_guarded(uint64_t lba, uint32_t count, const void *buf,
    enum nami_blkdev_writer who, bool polled)
{
	bool viol = false;
	uint64_t lo = 0, hi = 0;
	int err = nami_blkdev_check_write(&nb.part, lba, count, who, nami_blkdev_guard,
	    &nami_blkdev_guard_hits, &viol, &lo, &hi);
	if (viol) {
		nami_blkdev_log_guard_violation(lba, count, who, nami_blkdev_guard, lo, hi,
		    nami_blkdev_guard_hits);
	}
	if (err != 0) {
		if (!viol) {
			printf("NAMI BLKDEV: refusing write of %u blocks at 0x%llx (out of partition)\n",
			    count, (unsigned long long)lba);
		}
		return err;
	}
	if (polled) {
		if (nb.ops->write_blocks_polled == NULL) {
			return ENOTSUP;
		}
		return nb.ops->write_blocks_polled(nb.ctx, lba, count, buf);
	}
	return nb.ops->write_blocks(nb.ctx, lba, count, buf);
}

static int
nami_blkdev_open(__unused dev_t dev, int flags, __unused int devtype, __unused struct proc *p)
{
	if (!nb.ready) {
		return ENXIO;
	}
	return ((flags & FWRITE) && !nb.part.writable) ? EROFS : 0;
}

static int
nami_blkdev_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static int
nami_blkdev_xfer(uint64_t off, uint32_t count, caddr_t kaddr, bool rd, uint32_t *donep)
{
	uint64_t prev_vol = nb.part.vol_blocks;
	lck_mtx_lock(&nami_blkdev_lock);
	int error = nami_blkdev_xfer_core(nb.ops, nb.ctx, &nb.part, nami_blkdev_guard,
	    &nami_blkdev_guard_hits, nami_blkdev_log_guard_violation,
	    off, count, kaddr, rd, nb.rmw_buf, donep);
	uint64_t new_vol = nb.part.vol_blocks;
	lck_mtx_unlock(&nami_blkdev_lock);
	if (new_vol != prev_vol && new_vol != 0) {
		printf("SWEET UFS GUARD: volume now %llu blocks\n", (unsigned long long)new_vol);
	}
	return error;
}

static void
nami_blkdev_serve(buf_t bp)
{
	int error = 0;
	caddr_t vaddr = NULL;
	uint64_t off = (uint64_t)buf_blkno(bp) * nb.part.secsize;
	uint32_t count = buf_count(bp), done = 0;
	uint64_t part_bytes = nb.part.nblocks * nb.part.block_size;
	bool rd = (buf_flags(bp) & B_READ) != 0;

	buf_setresid(bp, count);
	if (!rd && !nb.part.writable) {
		error = EROFS;
		goto done;
	}
	if (off > part_bytes || count > part_bytes - off) {
		error = EINVAL;
		goto done;
	}
	if (count == 0) {
		goto done;
	}
	if ((buf_flags(bp) & (B_PHYS | B_CLUSTER)) == B_PHYS) {
		printf("NAMI BLKDEV: B_PHYS buffer refused\n");
		error = ENOTSUP;
		goto done;
	}
	/*
	 * DSP-05 + FS-03: map only this request's range, and map writes READ-only so
	 * pmap_construct_pte does not re-dirty page-out UPL pages in kernel_pmap.
	 */
	if (buf_map_range_with_prot(bp, &vaddr, rd ? VM_PROT_DEFAULT : VM_PROT_READ)) {
		error = EIO;
		goto done;
	}
	error = nami_blkdev_xfer(off, count, vaddr, rd, &done);
	buf_setresid(bp, count - done);
	buf_unmap_range(bp);

done:
	if (error) {
		buf_seterror(bp, error);
	}
	buf_biodone(bp);
}

/*
 * FS-04: generic B_ASYNC I/O worker queue (cluster read-ahead & async write-behind).
 */
#define NAMI_BLK_QUEUE  128u
static buf_t blk_q[NAMI_BLK_QUEUE];
static uint64_t blk_q_t0[NAMI_BLK_QUEUE];
static uint64_t blk_ms10, blk_ms100;
static uint32_t blk_q_head, blk_q_tail;
static LCK_MTX_DECLARE(blk_q_lock, &nami_blkdev_grp);
static int nami_blk_async = 3;
static bool blk_q_running;
static struct {
	uint64_t queued_rd, queued_wr, inline_full, served;
	uint32_t deepest;
	uint64_t wait_max_abs[2], wait_sum_abs[2], served_rw[2];
	uint64_t over10ms[2], over100ms[2];
} blk_qs;

static void
nami_blk_async_worker(__unused void *arg, __unused wait_result_t wr)
{
	thread_set_thread_name(current_thread(), "nami_blkdev_async");
	for (;;) {
		lck_mtx_lock(&blk_q_lock);
		while (blk_q_head == blk_q_tail) {
			msleep(&blk_q_head, &blk_q_lock, PRIBIO, "blkq", NULL);
		}
		uint32_t i = blk_q_head++ % NAMI_BLK_QUEUE;
		buf_t bp = blk_q[i];
		uint64_t waited = mach_absolute_time() - blk_q_t0[i];
		int w = (buf_flags(bp) & B_READ) ? 0 : 1;
		blk_qs.served++;
		blk_qs.served_rw[w]++;
		blk_qs.wait_sum_abs[w] += waited;
		if (waited > blk_qs.wait_max_abs[w]) {
			blk_qs.wait_max_abs[w] = waited;
		}
		blk_qs.over10ms[w] += (waited > blk_ms10);
		blk_qs.over100ms[w] += (waited > blk_ms100);
		lck_mtx_unlock(&blk_q_lock);
		nami_blkdev_serve(bp);
	}
}

static void
nami_blkdev_strategy(buf_t bp)
{
	int flags = buf_flags(bp);
	int want = (flags & B_READ) ? 1 : 2;

	if ((flags & B_ASYNC) && (os_atomic_load(&nami_blk_async, relaxed) & want) && blk_q_running) {
		bool queued = false;
		lck_mtx_lock(&blk_q_lock);
		uint32_t depth = blk_q_tail - blk_q_head;
		if (depth < NAMI_BLK_QUEUE) {
			uint32_t i = blk_q_tail++ % NAMI_BLK_QUEUE;
			blk_q[i] = bp;
			blk_q_t0[i] = mach_absolute_time();
			if (want == 1) {
				blk_qs.queued_rd++;
			} else {
				blk_qs.queued_wr++;
			}
			if (depth + 1u > blk_qs.deepest) {
				blk_qs.deepest = depth + 1u;
			}
			queued = true;
			wakeup_one((caddr_t)&blk_q_head);
		} else {
			blk_qs.inline_full++;
		}
		lck_mtx_unlock(&blk_q_lock);
		if (queued) {
			return;
		}
	}
	nami_blkdev_serve(bp);
}

static void
nami_blk_async_start(void)
{
	uint32_t on = 3, pri = 47;
	thread_t thread;

	if (PE_parse_boot_argn("blkasync", &on, sizeof(on)) ||
	    PE_parse_boot_argn("ufsasync", &on, sizeof(on))) {
		os_atomic_store(&nami_blk_async, (int)(on & 3u), relaxed);
	}
	nanoseconds_to_absolutetime(10 * NSEC_PER_MSEC, &blk_ms10);
	nanoseconds_to_absolutetime(100 * NSEC_PER_MSEC, &blk_ms100);
	if (!PE_parse_boot_argn("blkasyncpri", &pri, sizeof(pri))) {
		PE_parse_boot_argn("ufsasyncpri", &pri, sizeof(pri));
	}
	if (pri < 4 || pri > 81) {
		pri = 47;
	}
	if (nami_kpi_kernel_thread_start_priority(nami_blk_async_worker, NULL, (integer_t)pri,
	    &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
		blk_q_running = true;
	} else {
		printf("NAMI BLKDEV: no async worker thread: every request served inline\n");
	}
	printf("NAMI BLKDEV: async worker %s, mode=%d, priority %u\n",
	    blk_q_running ? "on" : "off", os_atomic_load(&nami_blk_async, relaxed), pri);
}

static int
sysctl_nami_blk_async SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int val = os_atomic_load(&nami_blk_async, relaxed);
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err == 0 && req->newptr != USER_ADDR_NULL) {
		if (val < 0 || val > 3) {
			return EINVAL;
		}
		os_atomic_store(&nami_blk_async, val, relaxed);
	}
	return err;
}
SYSCTL_PROC(_nami_ufs, OID_AUTO, async, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0,
    sysctl_nami_blk_async, "I",
    "FS-04: B_ASYNC requests served by the driver worker: 1 reads, 2 writes, 0 none");

static int
sysctl_nami_blk_async_stats SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char s[384];
	uint64_t mx[2], sm[2];

	lck_mtx_lock(&blk_q_lock);
	uint32_t depth = blk_q_tail - blk_q_head;
	for (int w = 0; w < 2; w++) {
		absolutetime_to_nanoseconds(blk_qs.wait_max_abs[w], &mx[w]);
		absolutetime_to_nanoseconds(blk_qs.wait_sum_abs[w], &sm[w]);
	}
	int n = snprintf(s, sizeof(s),
	    "mode %d worker %d queued_rd %llu queued_wr %llu served %llu inline_full %llu depth %u deepest %u | "
	    "rd wait avg_us %llu max_us %llu >10ms %llu >100ms %llu | "
	    "wr wait avg_us %llu max_us %llu >10ms %llu >100ms %llu",
	    os_atomic_load(&nami_blk_async, relaxed), blk_q_running ? 1 : 0,
	    blk_qs.queued_rd, blk_qs.queued_wr, blk_qs.served,
	    blk_qs.inline_full, depth, blk_qs.deepest,
	    blk_qs.served_rw[0] ? sm[0] / blk_qs.served_rw[0] / 1000 : 0, mx[0] / 1000,
	    blk_qs.over10ms[0], blk_qs.over100ms[0],
	    blk_qs.served_rw[1] ? sm[1] / blk_qs.served_rw[1] / 1000 : 0, mx[1] / 1000,
	    blk_qs.over10ms[1], blk_qs.over100ms[1]);
	lck_mtx_unlock(&blk_q_lock);
	return SYSCTL_OUT(req, s, (size_t)MIN(n, (int)sizeof(s) - 1) + 1);
}
SYSCTL_PROC(_nami_ufs, OID_AUTO, async_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0,
    sysctl_nami_blk_async_stats, "A", "FS-04: async worker counters");

static int
nami_blkdev_ioctl(__unused dev_t dev, u_long cmd, caddr_t data, __unused int flag,
    __unused struct proc *p, int is_char)
{
	uint32_t *f = (uint32_t *)data;
	uint64_t *o = (uint64_t *)data;

	switch (cmd) {
	case DKIOCGETBLOCKSIZE:
		*f = nb.part.secsize;
		return 0;
	case DKIOCSETBLOCKSIZE:
		if (is_char) {
			return ENODEV;
		}
		if (*f < DEV_BSIZE || *f > nb.part.block_size || (*f & (*f - 1u)) != 0) {
			return EINVAL;
		}
		nb.part.secsize = *f;
		return 0;
	case DKIOCGETPHYSICALBLOCKSIZE:
		*f = nb.part.block_size;
		return 0;
	case DKIOCGETBLOCKCOUNT:
		*o = (nb.part.nblocks * nb.part.block_size) / nb.part.secsize;
		return 0;
	case DKIOCISWRITABLE:
		*f = nb.part.writable ? 1u : 0u;
		return 0;
	case DKIOCSYNCHRONIZE:
	case DKIOCSYNCHRONIZECACHE: {
		if (!nb.part.writable || nb.ops->flush == NULL) {
			return 0;
		}
		return nb.ops->flush(nb.ctx);
	}
	case DKIOCGETMAXBLOCKCOUNTREAD:
		*o = nb.part.max_xfer_bytes / nb.part.secsize;
		return 0;
	case DKIOCGETMAXBLOCKCOUNTWRITE:
		*o = nb.part.writable ? (nb.part.max_xfer_bytes / nb.part.secsize) : 0;
		return 0;
	case DKIOCGETMAXSEGMENTCOUNTREAD:
	case DKIOCGETMAXSEGMENTCOUNTWRITE:
		*o = 1;
		return 0;
	default:
		return ENOTTY;
	}
}

static int
nami_blkdev_bioctl(dev_t dev, u_long cmd, caddr_t data, int flag, struct proc *p)
{
	return nami_blkdev_ioctl(dev, cmd, data, flag, p, 0);
}

static int
nami_blkdev_cioctl(dev_t dev, u_long cmd, caddr_t data, int flag, struct proc *p)
{
	return nami_blkdev_ioctl(dev, cmd, data, flag, p, 1);
}

static int
nami_blkdev_psize(__unused dev_t dev)
{
	if (!nb.ready) {
		return -1;
	}
	uint64_t secs = (nb.part.nblocks * nb.part.block_size) / nb.part.secsize;
	return (int)MIN(secs, (uint64_t)INT_MAX);
}

/*
 * Raw (character device) I/O through a kernel buffer with uiomove (no physio).
 */
#define NAMI_BLK_RAW_CHUNK (128u << 10)

static int
nami_blkdev_rw(struct uio *uio, bool rd)
{
	uint64_t part_bytes = nb.part.nblocks * nb.part.block_size;
	int error = 0;

	if (!nb.ready) {
		return ENXIO;
	}
	if (!rd && !nb.part.writable) {
		return EROFS;
	}
	if (uio_offset(uio) < 0 || (uio_offset(uio) % nb.part.secsize) != 0 ||
	    (uio_resid(uio) % nb.part.secsize) != 0) {
		return EINVAL;
	}
	char *kbuf = kalloc_data(NAMI_BLK_RAW_CHUNK, Z_WAITOK);
	if (kbuf == NULL) {
		return ENOMEM;
	}
	while (uio_resid(uio) > 0) {
		uint64_t off = (uint64_t)uio_offset(uio);
		if (off >= part_bytes) {
			error = rd ? 0 : ENOSPC;
			break;
		}
		uint32_t n = (uint32_t)MIN(MIN((uint64_t)uio_resid(uio), (uint64_t)NAMI_BLK_RAW_CHUNK),
		    part_bytes - off);
		uint32_t done = 0;
		if (rd) {
			error = nami_blkdev_xfer(off, n, kbuf, true, &done);
			if (done) {
				int e2 = uiomove(kbuf, (int)done, uio);
				error = error ? error : e2;
			}
		} else {
			error = uiomove(kbuf, (int)n, uio);
			if (error) {
				break;
			}
			error = nami_blkdev_xfer(off, n, kbuf, false, &done);
			if (done < n) {
				uio_setresid(uio, uio_resid(uio) + (n - done));
				uio_setoffset(uio, (off_t)(off + done));
			}
		}
		if (error) {
			break;
		}
	}
	kfree_data(kbuf, NAMI_BLK_RAW_CHUNK);
	return error;
}

static int
nami_blkdev_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	return nami_blkdev_rw(uio, true);
}

static int
nami_blkdev_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	return nami_blkdev_rw(uio, false);
}

static const struct bdevsw nami_blkdev_bdevsw = {
	.d_open     = nami_blkdev_open,
	.d_close    = nami_blkdev_close,
	.d_strategy = nami_blkdev_strategy,
	.d_ioctl    = nami_blkdev_bioctl,
	.d_dump     = eno_dump,
	.d_psize    = nami_blkdev_psize,
	.d_type     = D_DISK,
};

static const struct cdevsw nami_blkdev_cdevsw = {
	.d_open       = nami_blkdev_open,
	.d_close      = nami_blkdev_close,
	.d_read       = nami_blkdev_read,
	.d_write      = nami_blkdev_write,
	.d_ioctl      = nami_blkdev_cioctl,
	.d_stop       = eno_stop,
	.d_reset      = eno_reset,
	.d_ttys       = NULL,
	.d_select     = eno_select,
	.d_mmap       = eno_mmap,
	.d_strategy   = eno_strat,
	.d_reserved_1 = eno_getc,
	.d_reserved_2 = eno_putc,
	.d_type       = D_DISK,
};

/* --------------------------------------------------------------------------
 * Persistent console log flusher ("SWEETLOG") & crash slot ("SWEETCR1")
 * -------------------------------------------------------------------------- */

#define SWEET_LOG_SECS    10u
#define SWEET_LOG_EARLY_S 120u
#define SWEET_PREVLOG_MAX (64u << 10)

static int sweet_log_chan;
static uint32_t sweet_log_secs = SWEET_LOG_SECS;

struct sweet_log_header {
	char     magic[8];
	uint32_t version, size;
	uint64_t total, seq;
	char     uuid[40];
};

static char sweet_prevlog_text[SWEET_PREVLOG_MAX + 1];
static uint32_t sweet_prevlog_len;
static char sweet_prevlog[160] = "no log of the previous boot";
SYSCTL_STRING(_nami_ufs, OID_AUTO, prevlog, CTLFLAG_RD | CTLFLAG_LOCKED,
    sweet_prevlog, sizeof(sweet_prevlog),
    "KRN-15: the previous boot's console log on storage, as last flushed (text: nami.ufs.prevlog_text)");

static int
sysctl_sweet_prevlog_text SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	return SYSCTL_OUT(req, sweet_prevlog_text, sweet_prevlog_len + 1);
}
SYSCTL_PROC(_nami_ufs, OID_AUTO, prevlog_text, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_prevlog_text, "A",
    "KRN-15: the last 64 KiB of the previous boot's console log");

static void
nami_blk_log_kick(void)
{
	wakeup(&sweet_log_chan);
}

static void
nami_blk_prevlog_read(void)
{
	uint32_t bs = nb.part.block_size;
	uint64_t log_blks = nami_blkdev_log_tail_blocks(bs);
	uint32_t hdr_blks = NAMI_BLKDEV_LOG_HDR_BYTES / bs;
	if (hdr_blks == 0) {
		hdr_blks = 1u;
	}
	if (nb.part.nblocks < log_blks) {
		return;
	}
	uint64_t base = nb.part.first_block + nb.part.nblocks - log_blks;
	uint32_t buf_sz = MAX(bs, NAMI_BLKDEV_LOG_HDR_BYTES);
	uint8_t *buf = kalloc_data(buf_sz, Z_WAITOK);
	if (buf == NULL) {
		return;
	}
	struct sweet_log_header h;
	int error = nb.ops->read_blocks(nb.ctx, base, hdr_blks, buf);
	if (error == 0) {
		memcpy(&h, buf, sizeof(h));
		if ((memcmp(h.magic, "SWEETLOG", 8) != 0 && memcmp(h.magic, "NAMILOG\0", 8) != 0) ||
		    h.version != 1 || h.size != SWEET_LOG_SIZE || h.total == 0) {
			kfree_data(buf, buf_sz);
			return;
		}
		uint64_t pos = h.total > SWEET_PREVLOG_MAX ? h.total - SWEET_PREVLOG_MAX : 0;
		while (pos < h.total && error == 0) {
			uint32_t off = (uint32_t)(pos % SWEET_LOG_SIZE);
			uint32_t in = off % bs;
			uint32_t n = (uint32_t)MIN((uint64_t)(bs - in), h.total - pos);
			error = nb.ops->read_blocks(nb.ctx, base + hdr_blks + off / bs, 1u, buf);
			if (error == 0) {
				memcpy(sweet_prevlog_text + sweet_prevlog_len, buf + in, n);
				sweet_prevlog_len += n;
				pos += n;
			}
		}
	}
	kfree_data(buf, buf_sz);
	if (error != 0) {
		printf("SWEET LOG: reading the previous boot's log failed (%d)\n", error);
		return;
	}
	for (uint32_t i = 0; i < sweet_prevlog_len; i++) {
		if (sweet_prevlog_text[i] == 0) {
			sweet_prevlog_text[i] = ' ';
		}
	}
	h.uuid[sizeof(h.uuid) - 1] = 0;
	snprintf(sweet_prevlog, sizeof(sweet_prevlog), "%llu bytes, %llu flushes, uuid %s",
	    (unsigned long long)h.total, (unsigned long long)h.seq,
	    h.uuid[0] ? h.uuid : "?");
	printf("SWEET LOG: previous boot's log: %s\n", sweet_prevlog);
}

static void
nami_blk_log_thread(__unused void *arg, __unused wait_result_t wr)
{
	uint32_t bs = nb.part.block_size;
	uint64_t log_blks = nami_blkdev_log_tail_blocks(bs);
	uint32_t hdr_blks = MAX(NAMI_BLKDEV_LOG_HDR_BYTES / bs, 1u);
	uint64_t base = nb.part.first_block + nb.part.nblocks - log_blks;
	uint32_t io_bytes = MIN(nb.part.max_xfer_bytes, 256u << 10);
	io_bytes = MAX(io_bytes, MAX(bs, NAMI_BLKDEV_LOG_HDR_BYTES));
	uint32_t io_blks = io_bytes / bs;
	uint8_t *io_buf = kalloc_data((size_t)io_blks * bs, Z_WAITOK);
	if (io_buf == NULL) {
		printf("SWEET LOG: out of memory for log flusher buffer\n");
		return;
	}
	uint64_t flushed = 0, seq = 0;

	thread_set_thread_name(current_thread(), "nami_blkdev_log");
	printf("SWEET LOG: console log to the last %llu KiB of the partition (block 0x%llx)\n",
	    (unsigned long long)((log_blks * bs) >> 10), (unsigned long long)base);
	for (;;) {
		bool early = nami_log_abs_to_ms(mach_absolute_time()) < SWEET_LOG_EARLY_S * 1000ull;
		(void)tsleep(&sweet_log_chan, PZERO, "sweetlog", hz * (early ? 1 : (int)sweet_log_secs));
		uint64_t total = sweet_log_position();
		if (total == flushed) {
			continue;
		}
		uint64_t pos = total - flushed >= SWEET_LOG_SIZE ? total - SWEET_LOG_SIZE : flushed;
		int error = 0;

		while (pos < total && error == 0) {
			uint32_t off = (uint32_t)(pos % SWEET_LOG_SIZE);
			uint32_t blk = off / bs;
			uint64_t need = ((uint64_t)(off % bs) + (total - pos) + bs - 1u) / bs;
			uint32_t n = (uint32_t)MIN(MIN(need, (uint64_t)(SWEET_LOG_SIZE / bs - blk)),
			    (uint64_t)io_blks);
			nami_log_read_ring((uint64_t)blk * bs, io_buf, n * bs);
			error = nami_blkdev_write_guarded(base + hdr_blks + blk, n, io_buf,
			    NAMI_BLKDEV_W_LOG, false);
			pos += (uint64_t)(blk + n) * bs - off;
		}
		if (error == 0) {
			struct sweet_log_header h = {
				.magic = { 'S', 'W', 'E', 'E', 'T', 'L', 'O', 'G' },
				.version = 1, .size = SWEET_LOG_SIZE, .total = total, .seq = ++seq,
			};
			{
				extern char kernel_uuid_string[];
				strlcpy(h.uuid, kernel_uuid_string, sizeof(h.uuid));
			}
			bzero(io_buf, hdr_blks * bs);
			memcpy(io_buf, &h, sizeof(h));
			error = nami_blkdev_write_guarded(base, hdr_blks, io_buf,
			    NAMI_BLKDEV_W_LOG, false);
		}
		if (error == 0 && nb.ops->flush != NULL) {
			error = nb.ops->flush(nb.ctx);
		}
		if (error != 0) {
			printf("SWEET LOG: write failed (%d), stopping\n", error);
			kfree_data(io_buf, (size_t)io_blks * bs);
			return;
		}
		flushed = total;
	}
}

struct sweet_crash_header {
	char     magic[8];      /* "SWEETCR1" */
	uint32_t version;       /* 1 */
	uint32_t len;           /* bytes of text (<= 65536) */
	uint32_t crc32;         /* CRC32 over text[0..len-1] */
	uint32_t seq;           /* monotonic crash sequence */
	uint64_t uptime_ns;     /* mach_absolute_time() in ns */
	char     reason[32];    /* "panic", "wdt-bark", "manual" */
	char     uuid[40];      /* kern.uuid */
};

static char sweet_crash_prev_text[NAMI_BLKDEV_CRASH_DATA_BYTES + 1];
static uint32_t sweet_crash_prev_len;
static uint32_t sweet_crash_seq;
static uint32_t _Atomic sweet_crash_busy;
/* Static BSS crash staging buffer so panic/WDT crash flush never allocates. */
static uint8_t sweet_crash_stage[NAMI_BLKDEV_CRASH_BYTES];

static uint64_t
nami_blk_crash_lba(void)
{
	uint32_t bs = nb.part.block_size;
	return nb.part.first_block + nb.part.nblocks -
	       nami_blkdev_log_tail_blocks(bs) - nami_blkdev_crash_blocks(bs);
}

static void
nami_blk_crash_flush(const char *reason)
{
	uint32_t bs = nb.part.block_size;
	if (!nb.ready || !nb.part.writable || bs == 0 ||
	    nb.part.nblocks < nami_blkdev_tail_blocks(bs) ||
	    nb.ops->write_blocks_polled == NULL) {
		return;
	}
	uint32_t crash_blks = (uint32_t)nami_blkdev_crash_blocks(bs);
	if ((uint64_t)crash_blks * bs > sizeof(sweet_crash_stage) ||
	    (uint64_t)crash_blks * bs > nb.part.max_xfer_bytes) {
		return;
	}
	if (!os_atomic_cmpxchg(&sweet_crash_busy, 0u, 1u, acquire)) {
		return;
	}
	uint8_t *dst = sweet_crash_stage + NAMI_BLKDEV_CRASH_HDR_BYTES;
	uint64_t total = sweet_log_position();
	uint32_t len = total > NAMI_BLKDEV_CRASH_DATA_BYTES ?
	    NAMI_BLKDEV_CRASH_DATA_BYTES : (uint32_t)total;
	uint64_t from = total - len;
	bzero(sweet_crash_stage, crash_blks * bs);
	nami_log_read_ring(from, dst, len);

	struct sweet_crash_header h;
	bzero(&h, sizeof(h));
	memcpy(h.magic, "SWEETCR1", 8);
	h.version = 1;
	h.len = len;
	h.crc32 = crc32(0, dst, len);
	h.seq = ++sweet_crash_seq;
	absolutetime_to_nanoseconds(mach_absolute_time(), &h.uptime_ns);
	strlcpy(h.reason, reason ? reason : "unknown", sizeof(h.reason));
	{
		extern char kernel_uuid_string[];
		strlcpy(h.uuid, kernel_uuid_string, sizeof(h.uuid));
	}
	memcpy(sweet_crash_stage, &h, sizeof(h));

	uint64_t lba = nami_blk_crash_lba();
	if (nami_blkdev_write_guarded(lba, crash_blks, sweet_crash_stage,
	    NAMI_BLKDEV_W_LOG, true) == 0) {
		if (nb.ops->flush_polled != NULL) {
			(void)nb.ops->flush_polled(nb.ctx);
		}
	}
	os_atomic_store(&sweet_crash_busy, 0u, release);
}

static void
nami_blk_crash_read_boot(void)
{
	uint32_t bs = nb.part.block_size;
	if (!nb.ready || nb.part.nblocks < nami_blkdev_tail_blocks(bs)) {
		return;
	}
	uint32_t crash_blks = (uint32_t)nami_blkdev_crash_blocks(bs);
	if ((uint64_t)crash_blks * bs > sizeof(sweet_crash_stage) ||
	    (uint64_t)crash_blks * bs > nb.part.max_xfer_bytes) {
		return;
	}
	uint64_t lba = nami_blk_crash_lba();
	int err = nb.ops->read_blocks(nb.ctx, lba, crash_blks, sweet_crash_stage);
	if (err == 0) {
		struct sweet_crash_header h;
		memcpy(&h, sweet_crash_stage, sizeof(h));
		if (memcmp(h.magic, "SWEETCR1", 8) == 0 && h.version == 1 &&
		    h.len <= NAMI_BLKDEV_CRASH_DATA_BYTES) {
			const uint8_t *txt = sweet_crash_stage + NAMI_BLKDEV_CRASH_HDR_BYTES;
			uint32_t calc = crc32(0, txt, h.len);
			if (calc == h.crc32) {
				sweet_crash_seq = h.seq;
				sweet_crash_prev_len = h.len;
				memcpy(sweet_crash_prev_text, txt, h.len);
				sweet_crash_prev_text[h.len] = '\0';
				h.reason[sizeof(h.reason) - 1] = '\0';
				h.uuid[sizeof(h.uuid) - 1] = '\0';
				char summary[256];
				snprintf(summary, sizeof(summary),
				    "ufs crash #%u (%s), %u bytes, uptime %llu.%03llu s, uuid %s",
				    h.seq, h.reason, h.len,
				    h.uptime_ns / NSEC_PER_SEC, (h.uptime_ns % NSEC_PER_SEC) / NSEC_PER_MSEC,
				    h.uuid);
				nami_log_set_lastlog(summary);
				printf("SWEET LASTLOG: %s\n", summary);
			} else {
				printf("SWEET LASTLOG: crash CRC mismatch (got 0x%x want 0x%x)\n",
				    calc, h.crc32);
			}
		}
	}
}

static int
sysctl_sweet_lastlog_text SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	if (sweet_crash_prev_len == 0) {
		return SYSCTL_OUT(req, "", 1);
	}
	return SYSCTL_OUT(req, sweet_crash_prev_text, sweet_crash_prev_len + 1);
}
SYSCTL_PROC(_nami_ufs, OID_AUTO, lastlog_text, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_lastlog_text, "A",
    "1400 (SYS-01): previous boot's crash record text (up to 64 KiB)");

static int
sysctl_sweet_crash_flush SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int val = 0, changed = 0;
	int err = nami_kpi_sysctl_io_number(req, val, sizeof(val), &val, &changed);
	if (err == 0 && changed && val == 1) {
		nami_blk_crash_flush("manual");
	}
	return err;
}
SYSCTL_PROC(_nami_ufs, OID_AUTO, crash_flush, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_crash_flush, "I",
    "1400 (SYS-01): write 1 to flush last 64 KiB of klog to crash slot now");

static const struct nami_log_sink_ops blkdev_log_sink = {
	NAMI_OPS_INIT(NAMI_LOG_SINK_OPS_ABI_VERSION, struct nami_log_sink_ops),
	.kick        = nami_blk_log_kick,
	.crash_flush = nami_blk_crash_flush,
};

static void
nami_blk_log_start(void)
{
	uint32_t on = 1;
	thread_t thread;

	nami_log_register_sink(&blkdev_log_sink);
	PE_parse_boot_argn("sweetlog", &on, sizeof(on));
	uint64_t log_blks = nami_blkdev_log_tail_blocks(nb.part.block_size);
	if (!on || !nb.part.writable || nb.part.nblocks < 2u * log_blks) {
		return;
	}
	PE_parse_boot_argn("ufslogsecs", &sweet_log_secs, sizeof(sweet_log_secs));
	if (sweet_log_secs == 0 || sweet_log_secs > 60) {
		sweet_log_secs = SWEET_LOG_SECS;
	}
	nami_blk_crash_read_boot();
	nami_blk_prevlog_read();
	if (kernel_thread_start(nami_blk_log_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/* --------------------------------------------------------------------------
 * Root device attachment (rd=namiroot0 and backwards-compatible rd=ufsroot0)
 * -------------------------------------------------------------------------- */

static int
nami_blkdev_attach_root(const char *rd_name)
{
	if (g_blkdev_slot_count == 0) {
		printf("NAMI BLKDEV: no block-storage backend registered for %s\n", rd_name);
		return ENOENT;
	}

	char want[64] = "userdata";
	if (!PE_parse_boot_argn("root_part", want, sizeof(want))) {
		PE_parse_boot_argn("ufsroot", want, sizeof(want));
	}
	uint32_t rw = 0;
	if (!PE_parse_boot_argn("blkdev_rw", &rw, sizeof(rw))) {
		PE_parse_boot_argn("ufsrw", &rw, sizeof(rw));
	}

	int last_err = ENOENT;
	bool any_probed = false;

	for (uint32_t i = 0; i < g_blkdev_slot_count; i++) {
		struct nami_blkdev_slot *s = &g_blkdev_slots[i];
		struct nami_blkdev_info info;
		memset(&info, 0, sizeof(info));

		int err = 0;
		if (s->ops->probe != NULL) {
			err = s->ops->probe(s->ctx, &info);
			if (err != 0) {
				if (err == ENODEV || err == ENXIO) {
					printf("NAMI BLKDEV: backend \"%s\" absent/not ready (%d), skipping\n",
					    s->ops->name, err);
				} else {
					printf("NAMI BLKDEV: backend \"%s\" probe failed (%d)\n",
					    s->ops->name, err);
					last_err = err;
				}
				continue;
			}
		} else if (s->has_initial_info) {
			info = s->initial_info;
		} else {
			continue;
		}

		if (!nami_blkdev_valid_block_size(info.block_size) ||
		    info.max_xfer_bytes < info.block_size) {
			printf("NAMI BLKDEV: backend \"%s\" reported invalid geometry (bs=%u max_xfer=%u)\n",
			    s->ops->name, info.block_size, info.max_xfer_bytes);
			last_err = EINVAL;
			continue;
		}
		any_probed = true;

		size_t scratch_sz = MAX((size_t)info.block_size, (size_t)16384u);
		scratch_sz = MIN(scratch_sz, (size_t)MAX(info.max_xfer_bytes, info.block_size));
		if (scratch_sz < MAX((size_t)info.block_size, (size_t)4096u)) {
			scratch_sz = MAX((size_t)info.block_size, (size_t)4096u);
		}
		uint8_t *scratch = kalloc_data(scratch_sz, Z_WAITOK);
		if (scratch == NULL) {
			return ENOMEM;
		}

		struct nami_blkdev_part part;
		err = nami_blkdev_discover_partition(s->ops, s->ctx, &info, want,
		    &part, scratch, scratch_sz);
		kfree_data(scratch, scratch_sz);
		if (err != 0) {
			printf("NAMI BLKDEV: backend \"%s\" partition \"%s\" lookup failed (%d)\n",
			    s->ops->name, want, err);
			last_err = err;
			continue;
		}

		uint8_t *rmw = kalloc_data(info.block_size, Z_WAITOK);
		if (rmw == NULL) {
			return ENOMEM;
		}

		int bmajor = bdevsw_add(-1, &nami_blkdev_bdevsw);
		if (bmajor < 0) {
			kfree_data(rmw, info.block_size);
			return ENXIO;
		}
		int cmajor = cdevsw_add_with_bdev(-1, &nami_blkdev_cdevsw, bmajor);
		if (cmajor < 0) {
			kfree_data(rmw, info.block_size);
			return ENXIO;
		}

		nb.ops = s->ops;
		nb.ctx = s->ctx;
		nb.info = info;
		nb.part = part;
		nb.part.secsize = DEV_BSIZE;
		nb.part.writable = (rw != 0) && ((info.flags & NAMI_BLKDEV_F_READONLY) == 0);
		nb.rmw_buf = rmw;
		nb.bmajor = bmajor;
		nb.cmajor = cmajor;
		nb.bdev = makedev(bmajor, 0);
		strlcpy(nb.part_name, want, sizeof(nb.part_name));

		devfs_make_node(nb.bdev, DEVFS_BLOCK, UID_ROOT, GID_OPERATOR, 0640, "namiroot0");
		devfs_make_node(makedev(cmajor, 0), DEVFS_CHAR, UID_ROOT, GID_OPERATOR, 0640, "rnamiroot0");
		devfs_make_node(nb.bdev, DEVFS_BLOCK, UID_ROOT, GID_OPERATOR, 0640, "ufsroot0");
		devfs_make_node(makedev(cmajor, 0), DEVFS_CHAR, UID_ROOT, GID_OPERATOR, 0640, "rufsroot0");

		nb.ready = true;

		if (nb.ops->on_ready != NULL) {
			nb.ops->on_ready(nb.ctx, nb.part.first_block, nb.part.nblocks, nb.part.writable);
		}
		nami_blk_async_start();

		printf("NAMI BLKDEV: backend \"%s\" part \"%s\" (LUN %u): first block 0x%llx, "
		    "%llu MiB (%u B native, %u B logical), %s\n",
		    nb.ops->name, want, nb.info.lun,
		    (unsigned long long)nb.part.first_block,
		    (unsigned long long)((nb.part.nblocks * nb.part.block_size) >> 20),
		    nb.part.block_size, nb.part.secsize,
		    nb.part.writable ? "read-write" : "read-only");
		printf("SWEET UFS GUARD: mode %d, volume %llu of %llu blocks, tail %llu blocks\n",
		    nami_blkdev_guard, (unsigned long long)nb.part.vol_blocks,
		    (unsigned long long)nb.part.nblocks,
		    (unsigned long long)nami_blkdev_tail_blocks(nb.part.block_size));

		nami_blk_log_start();
		nami_startup_run();
		return 0;
	}

	if (!any_probed) {
		printf("NAMI BLKDEV: no block-storage hardware probed for %s\n", rd_name);
		return ENOENT;
	}
	return last_err;
}

static int
nami_blkdev_open_root(const char *rd_name, dev_t *dev)
{
	if (!nb.ready) {
		int err = nami_blkdev_attach_root(rd_name);
		if (err != 0) {
			return err;
		}
	}
	*dev = nb.bdev;
	return 0;
}

static int
nami_blkdev_rootdev_nami(dev_t *dev)
{
	return nami_blkdev_open_root("namiroot0", dev);
}
NAMI_ROOTDEV_ENTRY("namiroot0", nami_blkdev_rootdev_nami);

static int
nami_blkdev_rootdev_ufs(dev_t *dev)
{
	return nami_blkdev_open_root("ufsroot0", dev);
}
NAMI_ROOTDEV_ENTRY("ufsroot0", nami_blkdev_rootdev_ufs);

#endif /* KERNEL */
#endif /* !KERNEL || ARM64_BOARD_CONFIG_NAMI */
