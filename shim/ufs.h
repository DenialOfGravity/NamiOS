#pragma once
#include <stdint.h>

/*
 * Scratch area at the end of userdata, in 4K blocks. The last 1025 blocks
 * belong to the XNU persistent console log (ring + header); the shim's log
 * goes in the 64 blocks before them, and the RAM log rescue (ramlog.c) in
 * the 64 blocks before that.
 */
#define UFS_XNU_LOG_BLOCKS	1025u
#define UFS_SCRATCH_BLOCKS	64u
#define UFS_SCRATCH_TAIL	(UFS_XNU_LOG_BLOCKS + UFS_SCRATCH_BLOCKS)
#define UFS_RESCUE_BLOCKS	64u

/* JEDEC UFSHCI inline-crypto / PRDT masks (JESD223). */
#define UFS_UTRD_DW0_CRYPTO_EN	(1u << 23)
#define UFS_UTRD_DW0_CCI_MASK	0xffu
#define UFS_PRDT_DBC_MASK	0x3ffffu	/* bits [17:0]; bits [31:18] must be 0 (clears inline-crypto bits) */
#define UFS_PRDT_MAX_BYTES	(UFS_PRDT_DBC_MASK + 1u)

struct ufs_utrd {
	uint32_t dw0, dw1, dw2, dw3;
	uint32_t ucdba, ucdbau;
	uint32_t resp;		/* [31:16] response UPIU offset, [15:0] length (DWORDs) */
	uint32_t prdt;		/* [31:16] PRDT offset (DWORDs), [15:0] entries */
};

struct ufs_prdt_entry {
	uint32_t addr_lo, addr_hi, rsvd, dbc;
};

/* Maximum ASCII length of a GPT partition name (36 UTF-16LE units incl. NUL). */
#define UFS_PART_NAME_MAX	36u

/* Populate UTRD + optional single PRDT entry with all inline-crypto bits cleared. */
int ufs_fill_utrd_prdt(struct ufs_utrd *u, struct ufs_prdt_entry *p,
		       uint64_t ucd_pa, uint64_t buf_pa, uint32_t len, int dir);

/*
 * Validate/normalize a device-pack UFS partition name.
 * Returns 1 if `part` names a valid non-empty partition (copied into `out`),
 * or 0 if denied (NULL, "", "none", or invalid characters; writes "" to `out`).
 */
int ufs_policy_normalize_part(const char *part, char *out, uint32_t cap);

/*
 * Scan whitespace-delimited `bootargs` for the last `key=value` token.
 * Returns 1 if `key=` was present (copying raw value into `out`), 0 if absent.
 */
int ufs_parse_bootarg_part(const char *bootargs, const char *key, char *out, uint32_t cap);

/*
 * Initialize polled UFS access scoped strictly to `part_name`.
 * Default-deny: NULL, "", "none", or invalid `part_name` returns -1 before
 * touching any UFS MMIO. Writes stay disabled unless `allow_write != 0`
 * (and are unconditionally refused when compiled with -DSHIM_NO_UFS_WRITE).
 */
int ufs_init(uintptr_t base, const char *part_name, int allow_write);
int ufs_write_is_allowed(void);
int ufs_scratch_read(uint32_t idx, uint32_t count, void *buf);
int ufs_scratch_write(uint32_t idx, uint32_t count, const void *buf);
int ufs_rescue_write(uint32_t idx, uint32_t count, const void *buf);
