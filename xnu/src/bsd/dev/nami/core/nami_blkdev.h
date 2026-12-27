/*
 * nami_blkdev.h — Generic NamiOS block-storage registration, GPT discovery,
 * 512 B logical framing, BSD root-disk plumbing, and partition write-guard (SYS-20).
 *
 * Dual-compiles in XNU (KERNEL) and standalone host unit tests (!KERNEL).
 * Lives in bsd/dev/nami/core/ and never names any hardware driver in qcom/ or periph/.
 */
#ifndef _NAMI_BLKDEV_H_
#define _NAMI_BLKDEV_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "nami_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Reserved tail of the root partition in bytes:
 *   shim rescue (256 KiB) + scratch (256 KiB) + SWEETLOG ring (4 KiB hdr + 4 MiB ring).
 * Crash record ("SWEETCR1") sits in the last 68 KiB (4 KiB hdr + 64 KiB text) of the
 * scratch region immediately below SWEETLOG.
 * At 4 KiB native blocks this equals 1153 / 1025 / 17 blocks (exact legacy layout).
 */
#define NAMI_BLKDEV_LOG_HDR_BYTES    4096u
#define NAMI_BLKDEV_LOG_RING_BYTES   (4u << 20)
#define NAMI_BLKDEV_LOG_TAIL_BYTES   (NAMI_BLKDEV_LOG_HDR_BYTES + NAMI_BLKDEV_LOG_RING_BYTES)
#define NAMI_BLKDEV_CRASH_HDR_BYTES  4096u
#define NAMI_BLKDEV_CRASH_DATA_BYTES (64u << 10)
#define NAMI_BLKDEV_CRASH_BYTES      (NAMI_BLKDEV_CRASH_HDR_BYTES + NAMI_BLKDEV_CRASH_DATA_BYTES)
#define NAMI_BLKDEV_TAIL_BYTES       ((64u + 64u) * 4096u + NAMI_BLKDEV_LOG_TAIL_BYTES)

#define NAMI_BLKDEV_MIN_BLOCK_SIZE   512u
#define NAMI_BLKDEV_MAX_BLOCK_SIZE   65536u
#define NAMI_BLKDEV_MAX_BACKENDS     8u

/* Write caller class for partition write-guard checks. */
enum nami_blkdev_writer {
	NAMI_BLKDEV_W_FS  = 0,  /* Filesystem / BSD block & char device writes */
	NAMI_BLKDEV_W_LOG = 1,  /* Kernel persistent console log & crash flusher */
};

/* Write-guard modes (nami.storage.guard / nami.ufs.guard). */
enum nami_blkdev_guard_mode {
	NAMI_BLKDEV_GUARD_OFF     = 0,
	NAMI_BLKDEV_GUARD_LOG     = 1,
	NAMI_BLKDEV_GUARD_ENFORCE = 2,
};

/* Backend capability flags. */
#define NAMI_BLKDEV_F_READONLY   (1u << 0)  /* Media/driver is read-only */
#define NAMI_BLKDEV_F_NO_GPT     (1u << 1)  /* Whole device is the root volume (no GPT) */
#define NAMI_BLKDEV_F_POLL_CRASH (1u << 2)  /* Backend provides write_blocks_polled / flush_polled */

struct nami_blkdev_info {
	uint32_t block_size;       /* Native block size in bytes (power of 2, 512..65536) */
	uint32_t max_xfer_bytes;   /* Max byte count per read_blocks / write_blocks call */
	uint64_t total_blocks;     /* Optional total device blocks (0 = unknown) */
	uint32_t flags;            /* NAMI_BLKDEV_F_* */
	uint32_t lun;              /* Informational LUN / unit index for log messages */
};

#define NAMI_BLKDEV_OPS_ABI_VERSION 1u

struct nami_blkdev_ops {
	NAMI_ABI_HEADER;
	const char *name;          /* Short driver name, e.g. "ufs", "nvme", "virtio-blk" */

	/*
	 * Optional lazy hardware probe invoked on root-device open.
	 * Fills *info_out and returns 0 on success, ENODEV/ENXIO if hardware is absent,
	 * or another errno on error. If NULL, initial_info from registration is used.
	 */
	int (*probe)(void *ctx, struct nami_blkdev_info *info_out);

	/*
	 * Read `count` native blocks starting at device-absolute `lba` into `buf`.
	 * Caller guarantees count > 0 and (uint64_t)count * block_size <= max_xfer_bytes.
	 */
	int (*read_blocks)(void *ctx, uint64_t lba, uint32_t count, void *buf);

	/*
	 * Write `count` native blocks from `buf` starting at device-absolute `lba`.
	 * Caller guarantees partition bounds and write-guard have already been checked,
	 * count > 0, and (uint64_t)count * block_size <= max_xfer_bytes.
	 */
	int (*write_blocks)(void *ctx, uint64_t lba, uint32_t count, const void *buf);

	/* Optional: flush volatile device write cache. */
	int (*flush)(void *ctx);

	/*
	 * Optional: synchronous polled write/flush for panic / WDT crash flush.
	 * Must not sleep or allocate.
	 */
	int (*write_blocks_polled)(void *ctx, uint64_t lba, uint32_t count, const void *buf);
	int (*flush_polled)(void *ctx);

	/*
	 * Optional: invoked once partition discovery and BSD registration succeed,
	 * so the backend can latch hardware-level write bounds, enable IRQs, etc.
	 */
	void (*on_ready)(void *ctx, uint64_t first_block, uint64_t nblocks, bool writable);
};

/* Active root partition geometry and write-guard state. */
struct nami_blkdev_part {
	uint64_t first_block;      /* Device-absolute first native block of partition */
	uint64_t nblocks;          /* Partition length in native blocks */
	uint64_t vol_blocks;       /* Detected HFS+/APFS volume length in native blocks (0 = unknown) */
	uint32_t block_size;       /* Native block size in bytes */
	uint32_t max_xfer_bytes;   /* Backend max transfer in bytes */
	uint32_t secsize;          /* Logical sector size exposed to BSD (default 512) */
	bool     writable;         /* Writes enabled (boot-arg + backend writable) */
};

/* Parsed UEFI GPT header metadata. */
struct nami_gpt_header_info {
	uint64_t entry_lba;
	uint64_t first_usable_lba;
	uint64_t last_usable_lba;
	uint32_t nent;
	uint32_t esz;
};

/* --- Registration --- */
int      nami_blkdev_register(const struct nami_blkdev_ops *ops, void *ctx,
             const struct nami_blkdev_info *initial_info);
uint32_t nami_blkdev_registered_count(void);

/* --- Pure helpers (compiled in both KERNEL and host unit tests) --- */
bool     nami_blkdev_valid_block_size(uint32_t block_size);
uint64_t nami_blkdev_tail_blocks(uint32_t block_size);
uint64_t nami_blkdev_log_tail_blocks(uint32_t block_size);
uint64_t nami_blkdev_crash_blocks(uint32_t block_size);

uint64_t nami_blkdev_probe_volume_blocks(const uint8_t *blk0, size_t len, uint32_t block_size);

int      nami_blkdev_parse_gpt_header(const uint8_t *hdr, uint32_t block_size,
             struct nami_gpt_header_info *out);
int      nami_blkdev_find_gpt_entry(const uint8_t *entries, uint32_t nent, uint32_t esz,
             const char *want, uint64_t *first_out, uint64_t *nblocks_out);
int      nami_blkdev_discover_partition(const struct nami_blkdev_ops *ops, void *ctx,
             const struct nami_blkdev_info *info, const char *want,
             struct nami_blkdev_part *part_out, void *scratch, size_t scratch_len);

/*
 * Check a device-absolute native-block write against:
 *   1. Hard partition bounds (ALWAYS enforced, regardless of guard_mode).
 *   2. Inner volume + reserved-tail guard (controlled by guard_mode: 0 off, 1 log, 2 enforce).
 * Returns 0 if allowed, EPERM/EINVAL if refused. Sets *violation_out = true when an inner
 * write-guard violation occurred (even in mode 1 log-only) and increments *hits_inout.
 */
int      nami_blkdev_check_write(const struct nami_blkdev_part *part, uint64_t lba, uint32_t count,
             enum nami_blkdev_writer who, int guard_mode, uint32_t *hits_inout,
             bool *violation_out, uint64_t *allowed_lo_out, uint64_t *allowed_hi_out);

/* Optional diagnostic callback invoked on inner write-guard violations. */
typedef void (*nami_blkdev_guard_log_fn)(uint64_t lba, uint32_t count,
    enum nami_blkdev_writer who, int guard_mode, uint64_t lo, uint64_t hi, uint32_t hits);

/*
 * Partition-relative byte transfer with logical <-> native block framing, read-modify-write
 * for partial native blocks, write-guard checks, and block-0 volume-resize tracking.
 * `scratch` must be at least `part->block_size` bytes.
 */
int      nami_blkdev_xfer_core(const struct nami_blkdev_ops *ops, void *ctx,
             struct nami_blkdev_part *part, int guard_mode, uint32_t *hits_inout,
             nami_blkdev_guard_log_fn log_fn, uint64_t off, uint32_t count, void *buf,
             bool is_read, uint8_t *scratch, uint32_t *done_out);

#ifndef KERNEL
/* Host unit-test helper: reset registered backend table. */
void nami_blkdev_reset_for_test(void);
#endif

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_BLKDEV_H_ */
