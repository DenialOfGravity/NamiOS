/*
 * test_nami_blkdev.c — Standalone host unit test suite for core/nami_blkdev.{c,h} (SYS-20).
 *
 * Tests:
 *   1. Backend registration validation and capacity bounds.
 *   2. UEFI GPT discovery (4 KiB UFS-like and 512 B virtio-blk/eMMC-like disks,
 *      chunked GPT table reads, corrupt headers, empty GUIDs, non-ASCII names,
 *      raw/no-GPT mode).
 *   3. HFS+/HFSX and APFS NXSB volume-header size probing and overflow guards.
 *   4. Partition write-guard & hard partition-bounds safety (protected Android
 *      partitions before/after root ALWAYS refused even in guard mode 0; inner
 *      volume + reserved-tail + log/crash-slot boundaries in modes 0/1/2).
 *   5. 512 B <-> 4 KiB logical framing, read-modify-write preservation of
 *      adjacent sectors, aligned fast-path (no spurious reads), multi-chunk
 *      transfers, dynamic volume resize tracking, and zero corruption of
 *      protected Android canary regions.
 */
#include <assert.h>
#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nami_blkdev.h"

/* --------------------------------------------------------------------------
 * Mock block device backing store
 * -------------------------------------------------------------------------- */

struct mock_disk {
	uint8_t *data;
	uint64_t total_blocks;
	uint32_t block_size;
	uint32_t max_xfer_bytes;
	uint32_t read_calls;
	uint32_t write_calls;
	uint32_t flush_calls;
	uint64_t last_write_lba;
	uint32_t last_write_count;
	bool     fail_next_read;
	bool     fail_next_write;
};

static struct mock_disk *
mock_disk_create(uint64_t total_blocks, uint32_t block_size, uint32_t max_xfer_bytes, uint8_t fill)
{
	struct mock_disk *d = (struct mock_disk *)calloc(1, sizeof(*d));
	assert(d != NULL);
	d->total_blocks = total_blocks;
	d->block_size = block_size;
	d->max_xfer_bytes = max_xfer_bytes;
	size_t bytes = (size_t)(total_blocks * block_size);
	d->data = (uint8_t *)malloc(bytes);
	assert(d->data != NULL);
	memset(d->data, fill, bytes);
	return d;
}

static void
mock_disk_destroy(struct mock_disk *d)
{
	free(d->data);
	free(d);
}

static int
mock_read_blocks(void *ctx, uint64_t lba, uint32_t count, void *buf)
{
	struct mock_disk *d = (struct mock_disk *)ctx;
	d->read_calls++;
	if (d->fail_next_read) {
		d->fail_next_read = false;
		return EIO;
	}
	if (count == 0 || (uint64_t)count * d->block_size > d->max_xfer_bytes) {
		return EINVAL;
	}
	if (lba >= d->total_blocks || count > d->total_blocks - lba) {
		return EIO;
	}
	memcpy(buf, d->data + lba * d->block_size, (size_t)count * d->block_size);
	return 0;
}

static int
mock_write_blocks(void *ctx, uint64_t lba, uint32_t count, const void *buf)
{
	struct mock_disk *d = (struct mock_disk *)ctx;
	d->write_calls++;
	d->last_write_lba = lba;
	d->last_write_count = count;
	if (d->fail_next_write) {
		d->fail_next_write = false;
		return EIO;
	}
	if (count == 0 || (uint64_t)count * d->block_size > d->max_xfer_bytes) {
		return EINVAL;
	}
	if (lba >= d->total_blocks || count > d->total_blocks - lba) {
		return EIO;
	}
	memcpy(d->data + lba * d->block_size, buf, (size_t)count * d->block_size);
	return 0;
}

static int
mock_flush(void *ctx)
{
	struct mock_disk *d = (struct mock_disk *)ctx;
	d->flush_calls++;
	return 0;
}

static const struct nami_blkdev_ops mock_ops = {
	NAMI_OPS_INIT(NAMI_BLKDEV_OPS_ABI_VERSION, struct nami_blkdev_ops),
	.name         = "mock",
	.read_blocks  = mock_read_blocks,
	.write_blocks = mock_write_blocks,
	.flush        = mock_flush,
};

/* --------------------------------------------------------------------------
 * GPT & volume header builders
 * -------------------------------------------------------------------------- */

static void
put_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

static void
put_le64(uint8_t *p, uint64_t v)
{
	put_le32(p, (uint32_t)v);
	put_le32(p + 4, (uint32_t)(v >> 32));
}

static void
put_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

static void
write_gpt_header(struct mock_disk *d, uint64_t entry_lba, uint32_t nent, uint32_t esz)
{
	uint8_t *h = d->data + 1u * d->block_size;
	memset(h, 0, d->block_size);
	memcpy(h, "EFI PART", 8);
	put_le32(h + 8, 0x00010000u);        /* revision 1.0 */
	put_le32(h + 12, 92u);               /* header size */
	put_le64(h + 24, 1u);                /* my LBA */
	put_le64(h + 40, entry_lba + ((uint64_t)nent * esz + d->block_size - 1u) / d->block_size);
	put_le64(h + 48, d->total_blocks - 2u);
	put_le64(h + 72, entry_lba);
	put_le32(h + 80, nent);
	put_le32(h + 84, esz);
}

static void
write_gpt_entry(struct mock_disk *d, uint64_t entry_lba, uint32_t idx, uint32_t esz,
    const char *name, uint64_t first, uint64_t last, bool zero_guid)
{
	uint8_t *e = d->data + entry_lba * d->block_size + (size_t)idx * esz;
	memset(e, 0, esz);
	if (!zero_guid) {
		e[0] = 0xAF;
		e[1] = 0x3D;
		e[15] = 0x01;
	}
	e[16] = (uint8_t)(idx + 1u); /* unique GUID */
	put_le64(e + 32, first);
	put_le64(e + 40, last);
	for (size_t i = 0; name[i] != '\0' && i < 36u; i++) {
		e[56u + 2u * i] = (uint8_t)name[i];
		e[57u + 2u * i] = 0;
	}
}

static void
write_apfs_nxsb(uint8_t *blk0, uint32_t block_size, uint64_t total_blocks)
{
	memset(blk0, 0, 4096u);
	blk0[32] = 'N';
	blk0[33] = 'X';
	blk0[34] = 'S';
	blk0[35] = 'B';
	put_le32(blk0 + 36, block_size);
	put_le64(blk0 + 40, total_blocks);
}

static void
write_hfs_header(uint8_t *blk0, uint32_t block_size, uint32_t total_blocks, bool hfsx)
{
	memset(blk0, 0, 4096u);
	uint8_t *h = blk0 + 1024u;
	h[0] = 'H';
	h[1] = hfsx ? 'X' : '+';
	put_be32(h + 40, block_size);
	put_be32(h + 44, total_blocks);
}

/* --------------------------------------------------------------------------
 * Test cases
 * -------------------------------------------------------------------------- */

static void
test_registration(void)
{
	nami_blkdev_reset_for_test();
	assert(nami_blkdev_registered_count() == 0);

	/* Invalid inputs rejected */
	assert(nami_blkdev_register(NULL, NULL, NULL) == EINVAL);
	struct nami_blkdev_ops bad_ops = mock_ops;
	bad_ops.name = NULL;
	assert(nami_blkdev_register(&bad_ops, NULL, NULL) == EINVAL);

	/* probe == NULL requires valid initial_info */
	assert(nami_blkdev_register(&mock_ops, NULL, NULL) == EINVAL);
	struct nami_blkdev_info bad_info = { .block_size = 3000, .max_xfer_bytes = 4096 };
	assert(nami_blkdev_register(&mock_ops, NULL, &bad_info) == EINVAL);
	struct nami_blkdev_info good_info = { .block_size = 4096, .max_xfer_bytes = 65536 };

	for (uint32_t i = 0; i < NAMI_BLKDEV_MAX_BACKENDS; i++) {
		assert(nami_blkdev_register(&mock_ops, NULL, &good_info) == 0);
		assert(nami_blkdev_registered_count() == i + 1u);
	}
	assert(nami_blkdev_register(&mock_ops, NULL, &good_info) == ENOSPC);
	nami_blkdev_reset_for_test();
	printf("  [PASS] registration validation & capacity\n");
}

static void
test_volume_probe(void)
{
	uint8_t blk[4096];

	/* APFS 4 KiB blocks on 4 KiB device */
	write_apfs_nxsb(blk, 4096u, 500000u);
	assert(nami_blkdev_probe_volume_blocks(blk, sizeof(blk), 4096u) == 500000u);
	/* Same APFS container on 512 B native device => 8x native blocks */
	assert(nami_blkdev_probe_volume_blocks(blk, sizeof(blk), 512u) == 500000u * 8u);

	/* HFS+ and HFSX */
	write_hfs_header(blk, 4096u, 123456u, false);
	assert(nami_blkdev_probe_volume_blocks(blk, sizeof(blk), 4096u) == 123456u);
	write_hfs_header(blk, 8192u, 1000u, true);
	assert(nami_blkdev_probe_volume_blocks(blk, sizeof(blk), 4096u) == 2000u);

	/* Invalid / overflow rejected */
	write_apfs_nxsb(blk, 3000u, 100u);
	assert(nami_blkdev_probe_volume_blocks(blk, sizeof(blk), 4096u) == 0);
	write_apfs_nxsb(blk, 4096u, 0u);
	assert(nami_blkdev_probe_volume_blocks(blk, sizeof(blk), 4096u) == 0);
	write_apfs_nxsb(blk, 4096u, UINT64_MAX);
	assert(nami_blkdev_probe_volume_blocks(blk, sizeof(blk), 4096u) == 0);
	memset(blk, 0, sizeof(blk));
	assert(nami_blkdev_probe_volume_blocks(blk, sizeof(blk), 4096u) == 0);
	printf("  [PASS] APFS & HFS+/HFSX volume header probing\n");
}

static void
test_gpt_discovery_4k_and_512(void)
{
	/* 4 KiB native block disk (UFS-like), small 4 KiB scratch to force chunked GPT reading */
	struct mock_disk *d = mock_disk_create(4096u, 4096u, 16u * 4096u, 0xA5);
	write_gpt_header(d, 2u, 128u, 128u);
	write_gpt_entry(d, 2u, 0u, 128u, "boot_a", 16u, 99u, false);
	/* Stale deleted entry with matching name "ios27" but all-zero Type GUID: MUST be skipped */
	write_gpt_entry(d, 2u, 1u, 128u, "ios27", 100u, 150u, true);
	/* Non-ASCII name entry in block 2 (index 33, second 4 KiB GPT block!) */
	write_gpt_entry(d, 2u, 33u, 128u, "ios27", 200u, 250u, false);
	/* Corrupt char 5 to non-ASCII 0x0100: must not match "ios27" */
	d->data[2u * 4096u + 33u * 128u + 56u + 2u * 5u] = 0x00;
	d->data[2u * 4096u + 33u * 128u + 57u + 2u * 5u] = 0x01;
	/* Real ios27 entry in 3rd 4 KiB GPT block (index 65) */
	write_gpt_entry(d, 2u, 65u, 128u, "ios27", 500u, 3499u, false);
	write_gpt_entry(d, 2u, 66u, 128u, "userdata", 3500u, 4000u, false);
	write_apfs_nxsb(d->data + 500u * 4096u, 4096u, 1500u);

	struct nami_blkdev_info info = {
		.block_size = 4096u,
		.max_xfer_bytes = 16u * 4096u,
		.total_blocks = d->total_blocks,
	};
	struct nami_blkdev_part part;
	uint8_t tiny_scratch[4096]; /* Forces 1-block chunked GPT reading across 4 blocks! */

	assert(nami_blkdev_discover_partition(&mock_ops, d, &info, "ios27", &part,
	    tiny_scratch, sizeof(tiny_scratch)) == 0);
	assert(part.first_block == 500u);
	assert(part.nblocks == 3000u);
	assert(part.vol_blocks == 1500u);
	assert(part.writable == false); /* Always read-only until caller enables */

	/* Missing partition returns ENOENT */
	assert(nami_blkdev_discover_partition(&mock_ops, d, &info, "nonexistent", &part,
	    tiny_scratch, sizeof(tiny_scratch)) == ENOENT);

	/* Partition exceeding total_blocks rejected */
	write_gpt_entry(d, 2u, 67u, 128u, "overflow_part", 4000u, 5000u, false);
	assert(nami_blkdev_discover_partition(&mock_ops, d, &info, "overflow_part", &part,
	    tiny_scratch, sizeof(tiny_scratch)) == ENXIO);

	/* Corrupt GPT header rejected */
	d->data[1u * 4096u] = 'X';
	assert(nami_blkdev_discover_partition(&mock_ops, d, &info, "ios27", &part,
	    tiny_scratch, sizeof(tiny_scratch)) == ENXIO);

	/* Raw / NO_GPT mode */
	info.flags = NAMI_BLKDEV_F_NO_GPT;
	assert(nami_blkdev_discover_partition(&mock_ops, d, &info, "ios27", &part,
	    tiny_scratch, sizeof(tiny_scratch)) == 0);
	assert(part.first_block == 0u && part.nblocks == d->total_blocks);
	mock_disk_destroy(d);

	/* 512 B native block disk (virtio-blk / eMMC style) */
	struct mock_disk *d512 = mock_disk_create(20000u, 512u, 8192u, 0x5A);
	write_gpt_header(d512, 2u, 128u, 128u);
	write_gpt_entry(d512, 2u, 10u, 128u, "ios27", 1000u, 18999u, false);
	write_apfs_nxsb(d512->data + 1000u * 512u, 4096u, 500u); /* 500 * 4KiB = 4000 * 512B */
	struct nami_blkdev_info info512 = {
		.block_size = 512u,
		.max_xfer_bytes = 8192u,
		.total_blocks = d512->total_blocks,
	};
	uint8_t scratch4k[4096];
	assert(nami_blkdev_discover_partition(&mock_ops, d512, &info512, "ios27", &part,
	    scratch4k, sizeof(scratch4k)) == 0);
	assert(part.first_block == 1000u);
	assert(part.nblocks == 18000u);
	assert(part.vol_blocks == 4000u);
	mock_disk_destroy(d512);

	/* Crafted GPT header overflow check (nent * esz wraps 32-bit) */
	uint8_t bad_hdr[4096];
	memset(bad_hdr, 0, sizeof(bad_hdr));
	memcpy(bad_hdr, "EFI PART", 8);
	put_le32(bad_hdr + 12, 92u);
	put_le64(bad_hdr + 72, 2u);
	put_le32(bad_hdr + 80, 0x02000001u); /* 0x02000001 * 128 wraps 32-bit to 128! */
	put_le32(bad_hdr + 84, 128u);
	struct nami_gpt_header_info gpt_info;
	assert(nami_blkdev_parse_gpt_header(bad_hdr, 4096u, &gpt_info) == ENXIO);

	printf("  [PASS] GPT discovery (4 KiB + 512 B + chunked + corrupt/overflow)\n");
}

static void
test_write_guard_safety(void)
{
	/*
	 * Simulate Pixel 5 UFS partition layout:
	 *   LBA 0..499:     MBR, GPT, Android partitions (boot_a, xbl, abl, modem, ...)
	 *   LBA 500..3499:  ios27 partition (nblocks = 3000, vol_blocks = 1500)
	 *     rel 0..1499:      APFS volume (allowed for FS)
	 *     rel 1500..1846:   unallocated partition space beyond APFS volume (guard blocks FS)
	 *     rel 1847..1957:   reserved shim rescue + scratch (1153 tail = nblocks - 1153 = 1847)
	 *     rel 1958..1974:   17-block SWEETCR1 crash slot (nblocks - 1025 - 17 = 1958)
	 *     rel 1975..2999:   1025-block SWEETLOG ring (nblocks - 1025 = 1975)
	 *   LBA 3500..4095: Android partitions after ios27 + backup GPT
	 */
	assert(nami_blkdev_tail_blocks(4096u) == 1153u);
	assert(nami_blkdev_log_tail_blocks(4096u) == 1025u);
	assert(nami_blkdev_crash_blocks(4096u) == 17u);

	struct nami_blkdev_part part = {
		.first_block = 500u,
		.nblocks = 3000u,
		.vol_blocks = 1500u,
		.block_size = 4096u,
		.max_xfer_bytes = 256u * 4096u,
		.secsize = 512u,
		.writable = false,
	};
	uint32_t hits = 0;
	bool viol = false;
	uint64_t lo = 0, hi = 0;

	/* 1. Read-only partition refuses ALL writes even in mode 0 */
	assert(nami_blkdev_check_write(&part, 500u, 1u, NAMI_BLKDEV_W_FS,
	    NAMI_BLKDEV_GUARD_OFF, &hits, &viol, &lo, &hi) == EPERM);
	assert(nami_blkdev_check_write(&part, 500u + 2999u, 1u, NAMI_BLKDEV_W_LOG,
	    NAMI_BLKDEV_GUARD_OFF, &hits, &viol, &lo, &hi) == EPERM);

	part.writable = true;

	/* 2. Hard partition bounds ALWAYS refuse protected Android partitions, EVEN IN GUARD MODE 0! */
	int modes[3] = { NAMI_BLKDEV_GUARD_OFF, NAMI_BLKDEV_GUARD_LOG, NAMI_BLKDEV_GUARD_ENFORCE };
	for (int m = 0; m < 3; m++) {
		int gm = modes[m];
		/* MBR / GPT / pre-partition Android partitions */
		assert(nami_blkdev_check_write(&part, 0u, 1u, NAMI_BLKDEV_W_FS, gm, &hits, &viol, NULL, NULL) == EPERM);
		assert(nami_blkdev_check_write(&part, 1u, 1u, NAMI_BLKDEV_W_FS, gm, &hits, &viol, NULL, NULL) == EPERM);
		assert(nami_blkdev_check_write(&part, 499u, 1u, NAMI_BLKDEV_W_FS, gm, &hits, &viol, NULL, NULL) == EPERM);
		assert(nami_blkdev_check_write(&part, 499u, 2u, NAMI_BLKDEV_W_FS, gm, &hits, &viol, NULL, NULL) == EPERM);
		/* Post-partition Android partitions & boundary crossing */
		assert(nami_blkdev_check_write(&part, 3500u, 1u, NAMI_BLKDEV_W_FS, gm, &hits, &viol, NULL, NULL) == EPERM);
		assert(nami_blkdev_check_write(&part, 3499u, 2u, NAMI_BLKDEV_W_FS, gm, &hits, &viol, NULL, NULL) == EPERM);
		assert(nami_blkdev_check_write(&part, 3500u, 1u, NAMI_BLKDEV_W_LOG, gm, &hits, &viol, NULL, NULL) == EPERM);
		assert(nami_blkdev_check_write(&part, 3499u, 2u, NAMI_BLKDEV_W_LOG, gm, &hits, &viol, NULL, NULL) == EPERM);
		/* Zero count & integer wraparound */
		assert(nami_blkdev_check_write(&part, 500u, 0u, NAMI_BLKDEV_W_FS, gm, &hits, &viol, NULL, NULL) == EPERM);
		assert(nami_blkdev_check_write(&part, UINT64_MAX, 1u, NAMI_BLKDEV_W_FS, gm, &hits, &viol, NULL, NULL) == EPERM);
		assert(nami_blkdev_check_write(&part, 500u, UINT32_MAX, NAMI_BLKDEV_W_FS, gm, &hits, &viol, NULL, NULL) == EINVAL);
	}
	assert(hits == 0); /* Out-of-partition refusals are hard errors, not inner-guard hits */

	/* 3. Valid FS writes inside volume [0, 1500) */
	assert(nami_blkdev_check_write(&part, 500u, 1u, NAMI_BLKDEV_W_FS,
	    NAMI_BLKDEV_GUARD_ENFORCE, &hits, &viol, &lo, &hi) == 0);
	assert(!viol && lo == 0u && hi == 1500u);
	assert(nami_blkdev_check_write(&part, 500u + 1499u, 1u, NAMI_BLKDEV_W_FS,
	    NAMI_BLKDEV_GUARD_ENFORCE, &hits, &viol, &lo, &hi) == 0);
	assert(!viol);

	/* 4. FS write crossing volume end (rel 1499, count 2 -> end 1501 > 1500) */
	assert(nami_blkdev_check_write(&part, 500u + 1499u, 2u, NAMI_BLKDEV_W_FS,
	    NAMI_BLKDEV_GUARD_ENFORCE, &hits, &viol, &lo, &hi) == EPERM);
	assert(viol && hits == 1u);

	/* Log-only mode (1) logs violation and increments hits, returns 0 */
	assert(nami_blkdev_check_write(&part, 500u + 1500u, 1u, NAMI_BLKDEV_W_FS,
	    NAMI_BLKDEV_GUARD_LOG, &hits, &viol, &lo, &hi) == 0);
	assert(viol && hits == 2u);

	/* Off mode (0) allows inner partition write with no violation */
	assert(nami_blkdev_check_write(&part, 500u + 1500u, 1u, NAMI_BLKDEV_W_FS,
	    NAMI_BLKDEV_GUARD_OFF, &hits, &viol, &lo, &hi) == 0);
	assert(!viol && hits == 2u);

	/* 5. FS write into reserved tail even when vol_blocks == 0 (unknown volume size) */
	struct nami_blkdev_part part_novol = part;
	part_novol.vol_blocks = 0;
	/* Last allowed FS block = 3000 - 1153 - 1 = 1846 */
	assert(nami_blkdev_check_write(&part_novol, 500u + 1846u, 1u, NAMI_BLKDEV_W_FS,
	    NAMI_BLKDEV_GUARD_ENFORCE, &hits, &viol, &lo, &hi) == 0);
	assert(!viol && hi == 1847u);
	/* First reserved tail block = 1847 -> REFUSED */
	assert(nami_blkdev_check_write(&part_novol, 500u + 1847u, 1u, NAMI_BLKDEV_W_FS,
	    NAMI_BLKDEV_GUARD_ENFORCE, &hits, &viol, &lo, &hi) == EPERM);
	assert(viol && hits == 3u);

	/* 6. LOG writer: allowed ONLY in [1958, 3000) (crash slot + SWEETLOG) */
	assert(nami_blkdev_check_write(&part, 500u + 1958u, 17u, NAMI_BLKDEV_W_LOG,
	    NAMI_BLKDEV_GUARD_ENFORCE, &hits, &viol, &lo, &hi) == 0);
	assert(!viol && lo == 1958u && hi == 3000u);
	assert(nami_blkdev_check_write(&part, 500u + 1975u, 256u, NAMI_BLKDEV_W_LOG,
	    NAMI_BLKDEV_GUARD_ENFORCE, &hits, &viol, &lo, &hi) == 0);
	assert(!viol);
	/* LOG writer 1 block below crash slot (1957) -> REFUSED */
	assert(nami_blkdev_check_write(&part, 500u + 1957u, 1u, NAMI_BLKDEV_W_LOG,
	    NAMI_BLKDEV_GUARD_ENFORCE, &hits, &viol, &lo, &hi) == EPERM);
	assert(viol && hits == 4u);
	/* LOG writer touching block 0 (filesystem) -> REFUSED */
	assert(nami_blkdev_check_write(&part, 500u, 1u, NAMI_BLKDEV_W_LOG,
	    NAMI_BLKDEV_GUARD_ENFORCE, &hits, &viol, &lo, &hi) == EPERM);
	assert(viol && hits == 5u);

	printf("  [PASS] write-guard & hard partition-bounds safety\n");
}

static void
test_framing_rmw_and_canaries(void)
{
	/*
	 * 4 KiB native blocks, 512 B logical sectors.
	 * Android canary bytes (0xC3) fill [0..500) and [3500..4096) blocks.
	 */
	const uint64_t part_first = 500u;
	const uint64_t part_nblocks = 3000u;
	struct mock_disk *d = mock_disk_create(4096u, 4096u, 4u * 4096u, 0xC3);
	write_gpt_header(d, 2u, 128u, 128u);
	write_gpt_entry(d, 2u, 0u, 128u, "ios27", part_first, part_first + part_nblocks - 1u, false);

	/* Fill partition with deterministic byte pattern, plus APFS NXSB at block 0 */
	for (uint64_t b = 0; b < part_nblocks; b++) {
		memset(d->data + (part_first + b) * 4096u, (int)(b & 0x7fu), 4096u);
	}
	write_apfs_nxsb(d->data + part_first * 4096u, 4096u, 1500u);

	/* Save snapshot of protected regions before & after partition */
	size_t pre_bytes = (size_t)(part_first * 4096u);
	size_t post_off  = (size_t)((part_first + part_nblocks) * 4096u);
	size_t post_bytes = (size_t)((d->total_blocks - (part_first + part_nblocks)) * 4096u);
	uint8_t *pre_snap = (uint8_t *)malloc(pre_bytes);
	uint8_t *post_snap = (uint8_t *)malloc(post_bytes);
	assert(pre_snap != NULL && post_snap != NULL);
	memcpy(pre_snap, d->data, pre_bytes);
	memcpy(post_snap, d->data + post_off, post_bytes);

	struct nami_blkdev_info info = {
		.block_size = 4096u,
		.max_xfer_bytes = 4u * 4096u, /* 16 KiB max xfer to force multi-chunk splits */
		.total_blocks = d->total_blocks,
	};
	struct nami_blkdev_part part;
	uint8_t scratch[4096];
	assert(nami_blkdev_discover_partition(&mock_ops, d, &info, "ios27", &part,
	    scratch, sizeof(scratch)) == 0);
	part.writable = true;

	uint32_t hits = 0, done = 0;

	/* 1. Unaligned 512 B write inside block 10 at offset +1536 */
	uint8_t w512[512], r4k[4096];
	memset(w512, 0xEE, sizeof(w512));
	assert(nami_blkdev_xfer_core(&mock_ops, d, &part, NAMI_BLKDEV_GUARD_ENFORCE, &hits, NULL,
	    10u * 4096u + 1536u, 512u, w512, false, scratch, &done) == 0);
	assert(done == 512u);

	/* Read full block 10 and confirm surrounding bytes were preserved intact */
	assert(nami_blkdev_xfer_core(&mock_ops, d, &part, NAMI_BLKDEV_GUARD_ENFORCE, &hits, NULL,
	    10u * 4096u, 4096u, r4k, true, scratch, &done) == 0);
	assert(done == 4096u);
	for (size_t i = 0; i < 4096u; i++) {
		uint8_t expected = (i >= 1536u && i < 2048u) ? 0xEE : 10u;
		assert(r4k[i] == expected);
	}

	/* 2. Cross-block unaligned transfer: head (3584 B) + 6 aligned blocks (24 KiB, split across 16 KiB max_xfer) + tail (1024 B) */
	const uint32_t span_off = 20u * 4096u + 512u;
	const uint32_t span_len = 3584u + 6u * 4096u + 1024u;
	uint8_t *wspan = (uint8_t *)malloc(span_len);
	uint8_t *rspan = (uint8_t *)malloc(span_len);
	assert(wspan != NULL && rspan != NULL);
	for (uint32_t i = 0; i < span_len; i++) {
		wspan[i] = (uint8_t)((i * 31u + 7u) & 0xffu);
	}
	assert(nami_blkdev_xfer_core(&mock_ops, d, &part, NAMI_BLKDEV_GUARD_ENFORCE, &hits, NULL,
	    span_off, span_len, wspan, false, scratch, &done) == 0);
	assert(done == span_len);

	assert(nami_blkdev_xfer_core(&mock_ops, d, &part, NAMI_BLKDEV_GUARD_ENFORCE, &hits, NULL,
	    span_off, span_len, rspan, true, scratch, &done) == 0);
	assert(done == span_len);
	assert(memcmp(wspan, rspan, span_len) == 0);

	/* Check unaligned head prefix (first 512 B of block 20) and tail suffix (last 3072 B of block 27) untouched */
	assert(nami_blkdev_xfer_core(&mock_ops, d, &part, NAMI_BLKDEV_GUARD_ENFORCE, &hits, NULL,
	    20u * 4096u, 512u, r4k, true, scratch, &done) == 0);
	for (size_t i = 0; i < 512u; i++) {
		assert(r4k[i] == 20u);
	}
	assert(nami_blkdev_xfer_core(&mock_ops, d, &part, NAMI_BLKDEV_GUARD_ENFORCE, &hits, NULL,
	    27u * 4096u + 1024u, 3072u, r4k, true, scratch, &done) == 0);
	for (size_t i = 0; i < 3072u; i++) {
		assert(r4k[i] == 27u);
	}
	free(wspan);
	free(rspan);

	/* 3. Aligned multi-block write performs ZERO extra read_blocks calls */
	uint8_t w24k[6u * 4096u];
	memset(w24k, 0x77, sizeof(w24k));
	uint32_t reads_before = d->read_calls;
	uint32_t writes_before = d->write_calls;
	assert(nami_blkdev_xfer_core(&mock_ops, d, &part, NAMI_BLKDEV_GUARD_ENFORCE, &hits, NULL,
	    100u * 4096u, sizeof(w24k), w24k, false, scratch, &done) == 0);
	assert(done == sizeof(w24k));
	assert(d->read_calls == reads_before);        /* Zero RMW reads on aligned path */
	assert(d->write_calls == writes_before + 2u); /* 4 blocks + 2 blocks (max_xfer = 4 blocks) */

	/* 4. Guard enforcement refuses unaligned write into reserved/beyond-vol region BEFORE touching disk */
	uint8_t before_byte = d->data[(part_first + 1600u) * 4096u + 512u];
	uint32_t w_before = d->write_calls;
	assert(nami_blkdev_xfer_core(&mock_ops, d, &part, NAMI_BLKDEV_GUARD_ENFORCE, &hits, NULL,
	    1600u * 4096u + 512u, 512u, w512, false, scratch, &done) == EPERM);
	assert(done == 0);
	assert(hits == 1u);
	assert(d->write_calls == w_before);
	assert(d->data[(part_first + 1600u) * 4096u + 512u] == before_byte);

	/* 5. Block-0 APFS resize write dynamically updates part.vol_blocks */
	uint8_t new_nxsb[4096];
	write_apfs_nxsb(new_nxsb, 4096u, 1700u);
	assert(nami_blkdev_xfer_core(&mock_ops, d, &part, NAMI_BLKDEV_GUARD_ENFORCE, &hits, NULL,
	    0u, 4096u, new_nxsb, false, scratch, &done) == 0);
	assert(part.vol_blocks == 1700u);
	/* Now block 1600 is inside the grown volume and succeeds! */
	assert(nami_blkdev_xfer_core(&mock_ops, d, &part, NAMI_BLKDEV_GUARD_ENFORCE, &hits, NULL,
	    1600u * 4096u + 512u, 512u, w512, false, scratch, &done) == 0);
	assert(done == 512u);

	/* 6. Out-of-partition offset refused cleanly */
	assert(nami_blkdev_xfer_core(&mock_ops, d, &part, NAMI_BLKDEV_GUARD_OFF, &hits, NULL,
	    part_nblocks * 4096u, 512u, w512, false, scratch, &done) == EINVAL);
	assert(nami_blkdev_xfer_core(&mock_ops, d, &part, NAMI_BLKDEV_GUARD_OFF, &hits, NULL,
	    part_nblocks * 4096u - 512u, 1024u, w512, false, scratch, &done) == EINVAL);

	/* 7. Protected Android canary regions before & after ios27 are 100% byte-identical */
	assert(memcmp(d->data, pre_snap, pre_bytes) == 0);
	assert(memcmp(d->data + post_off, post_snap, post_bytes) == 0);

	free(pre_snap);
	free(post_snap);
	mock_disk_destroy(d);
	printf("  [PASS] 512 B <-> 4 KiB framing, RMW, fast-path, resize & canary integrity\n");
}

int
main(void)
{
	printf("Running nami_blkdev host unit tests...\n");
	test_registration();
	test_volume_probe();
	test_gpt_discovery_4k_and_512();
	test_write_guard_safety();
	test_framing_rmw_and_canaries();
	printf("ALL nami_blkdev HOST UNIT TESTS PASSED.\n");
	return 0;
}
