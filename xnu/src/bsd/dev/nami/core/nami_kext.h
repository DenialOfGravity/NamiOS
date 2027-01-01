/*
 * nami_kext.h — NamiOS drop-in kext metadata, boot manifest ABI, and in-kernel
 * activation interface (SYS-29).
 *
 * Dual-compiles in XNU (KERNEL), standalone kext objects, and host unit tests
 * (!KERNEL). The manifest layout here is shared with tools/nami-kext-link.py
 * (enforced by _Static_assert / static_assert).
 */
#ifndef _NAMI_KEXT_H_
#define _NAMI_KEXT_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(KERNEL) && defined(XNU_KERNEL_PRIVATE)
#include <libkern/section_keywords.h>
#include "nami_kpi.h"
#define __NAMI_KEXT_PLACE_IN_SECTION(segsect) __PLACE_IN_SECTION(segsect)
#else
#ifdef KERNEL
#include "nami_kpi.h"
#endif
#ifndef NAMI_KPI_ABI_VERSION
#define NAMI_KPI_ABI_VERSION 2u
#endif
#define __NAMI_KEXT_PLACE_IN_SECTION(segsect) __attribute__((used, section(segsect)))
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_KEXT_MAGIC             "NAMIKEXT"
#define NAMI_KEXT_META_VERSION      1u
#define NAMI_KEXT_META_SEGMENT      "__DATA_CONST"
#define NAMI_KEXT_META_SECTION      "__nami_kext_meta"
#define NAMI_KEXT_NAME_MAX          48u
#define NAMI_KEXT_VERSION_MAX       24u

#define NAMI_KEXT_MANIFEST_VERSION  1u
#define NAMI_KEXT_MANIFEST_F_DEPS   0x1u /* uint64_t dep_mask[count] follows entries[count] (SYS-61) */
#define NAMI_KEXT_MAX_BUNDLED       64u
#define NAMI_KEXT_DT_PROP           "NamiKexts"

/*
 * Embedded per-kext descriptor placed in __DATA_CONST,__nami_kext_meta by
 * NAMI_KEXT_META(name, version). Checked both at host prelink time
 * (tools/nami-kext-link.py) and at boot time (core/nami_kext.c).
 */
struct nami_kext_meta {
	char     magic[8];                       /* "NAMIKEXT" */
	uint32_t meta_version;                   /* NAMI_KEXT_META_VERSION (1) */
	uint32_t kpi_abi_version;                /* NAMI_KPI_ABI_VERSION at build time */
	uint32_t flags;                          /* NAMI_KEXT_F_*; host tools only */
	uint32_t reserved;                       /* 0 */
	char     name[NAMI_KEXT_NAME_MAX];       /* NUL-terminated kext identifier */
	char     version[NAMI_KEXT_VERSION_MAX]; /* NUL-terminated version string */
} __attribute__((aligned(8)));

#if defined(__cplusplus)
static_assert(sizeof(struct nami_kext_meta) == 96, "nami_kext_meta must be 96 bytes");
#else
_Static_assert(sizeof(struct nami_kext_meta) == 96, "nami_kext_meta must be 96 bytes");
#endif

/* A platform kext: the chip layer that other kexts may call directly, one way (SYS-62). `platform = true` in kext.toml. */
#define NAMI_KEXT_F_PLATFORM        0x1u
/* Build-bound kext (SYS-61): compiled with private XNU headers; tied to one kernel LC_UUID via __nami_build_id. */
#define NAMI_KEXT_F_BUILD_BOUND     0x2u
/* Portable kext (SYS-61): public XNU + core/ headers only, closed KPI export list; works across all KPI v2 kernels. */
#define NAMI_KEXT_F_PORTABLE        0x4u

/*
 * Kernel build-binding stamp placed in __DATA_CONST,__nami_build_id (SYS-61).
 * Kept in a separate section so struct nami_kext_meta stays 96 bytes and KPI
 * ABI remains v2.  The 1-byte `kind` tag allows adding a private-header hash
 * kind later without changing the section format or bumping KPI v2.
 */
#define NAMI_BUILD_ID_SEGMENT       "__DATA_CONST"
#define NAMI_BUILD_ID_SECTION       "__nami_build_id"
#define NAMI_BUILD_ID_MAGIC         "NAMIBLD1"
#define NAMI_BUILD_ID_KIND_UUID     1u /* 16-byte raw kernel Mach-O LC_UUID in value[0..15] */
#define NAMI_BUILD_ID_KIND_ABI_HASH 2u /* 32-byte SHA-256 XNU type-layout hash in value[0..31] (SYS-74) */

struct nami_build_id_record {
	char    magic[8];        /* "NAMIBLD1" */
	uint8_t kind;            /* NAMI_BUILD_ID_KIND_* */
	uint8_t len;             /* valid byte count in value[] (16 for UUID, 32 for ABI_HASH) */
	uint8_t reserved[6];     /* 0 */
	uint8_t value[32];       /* kernel LC_UUID (16B, zero-padded) or 32B ABI layout SHA-256 */
} __attribute__((aligned(8)));

#if defined(__cplusplus)
static_assert(sizeof(struct nami_build_id_record) == 48, "nami_build_id_record must be 48 bytes");
#else
_Static_assert(sizeof(struct nami_build_id_record) == 48, "nami_build_id_record must be 48 bytes");
#endif

#define NAMI_KEXT_BUILD_ID_UUID(b0, b1, b2, b3, b4, b5, b6, b7, b8, b9, b10, b11, b12, b13, b14, b15) \
	static const struct nami_build_id_record \
	__NAMI_KEXT_PLACE_IN_SECTION(NAMI_BUILD_ID_SEGMENT "," NAMI_BUILD_ID_SECTION) \
	__attribute__((used, aligned(8))) \
	__nami_kext_build_id_rec = { \
		.magic    = { 'N', 'A', 'M', 'I', 'B', 'L', 'D', '1' }, \
		.kind     = NAMI_BUILD_ID_KIND_UUID, \
		.len      = 16u, \
		.reserved = { 0, 0, 0, 0, 0, 0 }, \
		.value    = { \
			(uint8_t)(b0),  (uint8_t)(b1),  (uint8_t)(b2),  (uint8_t)(b3), \
			(uint8_t)(b4),  (uint8_t)(b5),  (uint8_t)(b6),  (uint8_t)(b7), \
			(uint8_t)(b8),  (uint8_t)(b9),  (uint8_t)(b10), (uint8_t)(b11), \
			(uint8_t)(b12), (uint8_t)(b13), (uint8_t)(b14), (uint8_t)(b15), \
			0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, \
		}, \
	}

#define NAMI_KEXT_BUILD_ID_ABI_HASH( \
    b0,  b1,  b2,  b3,  b4,  b5,  b6,  b7, \
    b8,  b9,  b10, b11, b12, b13, b14, b15, \
    b16, b17, b18, b19, b20, b21, b22, b23, \
    b24, b25, b26, b27, b28, b29, b30, b31) \
	static const struct nami_build_id_record \
	__NAMI_KEXT_PLACE_IN_SECTION(NAMI_BUILD_ID_SEGMENT "," NAMI_BUILD_ID_SECTION) \
	__attribute__((used, aligned(8))) \
	__nami_kext_build_id_rec = { \
		.magic    = { 'N', 'A', 'M', 'I', 'B', 'L', 'D', '1' }, \
		.kind     = NAMI_BUILD_ID_KIND_ABI_HASH, \
		.len      = 32u, \
		.reserved = { 0, 0, 0, 0, 0, 0 }, \
		.value    = { \
			(uint8_t)(b0),  (uint8_t)(b1),  (uint8_t)(b2),  (uint8_t)(b3), \
			(uint8_t)(b4),  (uint8_t)(b5),  (uint8_t)(b6),  (uint8_t)(b7), \
			(uint8_t)(b8),  (uint8_t)(b9),  (uint8_t)(b10), (uint8_t)(b11), \
			(uint8_t)(b12), (uint8_t)(b13), (uint8_t)(b14), (uint8_t)(b15), \
			(uint8_t)(b16), (uint8_t)(b17), (uint8_t)(b18), (uint8_t)(b19), \
			(uint8_t)(b20), (uint8_t)(b21), (uint8_t)(b22), (uint8_t)(b23), \
			(uint8_t)(b24), (uint8_t)(b25), (uint8_t)(b26), (uint8_t)(b27), \
			(uint8_t)(b28), (uint8_t)(b29), (uint8_t)(b30), (uint8_t)(b31), \
		}, \
	}

/*
 * Companion per-kext sorted type-ID dependency list for NAMI_BUILD_ID_KIND_ABI_HASH (SYS-74).
 * Placed in __DATA_CONST,__nami_abi_deps: header (16B) immediately followed by
 * `count` strictly ascending uint64_t type_id values.
 */
#define NAMI_ABI_DEPS_SEGMENT       "__DATA_CONST"
#define NAMI_ABI_DEPS_SECTION       "__nami_abi_deps"
#define NAMI_ABI_DEPS_MAGIC         "NAMIABID"
#define NAMI_ABI_DEPS_VERSION       1u

struct nami_abi_deps_header {
	char     magic[8];          /* "NAMIABID" */
	uint32_t version;           /* NAMI_ABI_DEPS_VERSION (1) */
	uint32_t count;             /* number of sorted uint64_t type_ids following */
} __attribute__((aligned(8)));

#if defined(__cplusplus)
static_assert(sizeof(struct nami_abi_deps_header) == 16, "nami_abi_deps_header must be 16 bytes");
#else
_Static_assert(sizeof(struct nami_abi_deps_header) == 16, "nami_abi_deps_header must be 16 bytes");
#endif

#define NAMI_KEXT_ABI_DEPS(count_val, ...) \
	static const struct { \
		struct nami_abi_deps_header hdr; \
		uint64_t type_ids[(count_val)]; \
	} __nami_kext_abi_deps_rec \
	__NAMI_KEXT_PLACE_IN_SECTION(NAMI_ABI_DEPS_SEGMENT "," NAMI_ABI_DEPS_SECTION) \
	__attribute__((used, aligned(8))) = { \
		.hdr = { \
			.magic   = { 'N', 'A', 'M', 'I', 'A', 'B', 'I', 'D' }, \
			.version = NAMI_ABI_DEPS_VERSION, \
			.count   = (uint32_t)(count_val), \
		}, \
		.type_ids = { __VA_ARGS__ }, \
	}

/*
 * Base-kernel embedded private type-layout table placed in __DATA_CONST,__nami_kabi (SYS-74).
 * Stamped post-link by tools/nami_abi_hash.py from kernel DWARF objects and read both by
 * host prelink tools (tools/nami-kext-link.py) and at boot time by core/nami_kext.c.
 */
#define NAMI_KERNEL_ABI_SEGMENT     "__DATA_CONST"
#define NAMI_KERNEL_ABI_SECTION     "__nami_kabi"
#define NAMI_KERNEL_ABI_MAGIC       "NAMIKABI"
#define NAMI_KERNEL_ABI_VERSION     1u
#define NAMI_KERNEL_ABI_MAX_ENTRIES 8192u

struct nami_kernel_abi_entry {
	uint64_t type_id;           /* sorted strictly ascending */
	uint8_t  layout_hash[16];   /* first 16 bytes of SHA-256(canonical DWARF layout) */
} __attribute__((aligned(8)));

#if defined(__cplusplus)
static_assert(sizeof(struct nami_kernel_abi_entry) == 24, "nami_kernel_abi_entry must be 24 bytes");
#else
_Static_assert(sizeof(struct nami_kernel_abi_entry) == 24, "nami_kernel_abi_entry must be 24 bytes");
#endif

struct nami_kernel_abi_header {
	char     magic[8];          /* "NAMIKABI" */
	uint32_t version;           /* NAMI_KERNEL_ABI_VERSION (1) */
	uint32_t count;             /* active sorted entries (0 = unstamped) */
	uint32_t max_entries;       /* capacity (NAMI_KERNEL_ABI_MAX_ENTRIES) */
	uint32_t flags;             /* 0 */
	uint64_t reserved;          /* 0 */
} __attribute__((aligned(8)));

#if defined(__cplusplus)
static_assert(sizeof(struct nami_kernel_abi_header) == 32, "nami_kernel_abi_header must be 32 bytes");
#else
_Static_assert(sizeof(struct nami_kernel_abi_header) == 32, "nami_kernel_abi_header must be 32 bytes");
#endif

struct nami_kernel_abi_table {
	struct nami_kernel_abi_header hdr;
	struct nami_kernel_abi_entry  entries[NAMI_KERNEL_ABI_MAX_ENTRIES];
} __attribute__((aligned(8)));

/*
 * Platform interface ABI records placed in __DATA_CONST,__nami_plat_abi
 * (SYS-64).  Kept in a separate section so struct nami_kext_meta stays 96 bytes
 * and layout-compatible with released tools.  A platform kext stamps PROVIDES
 * with its interface header version; any consumer kext compiled against that
 * header stamps REQUIRES with the version it saw.  tools/nami-kext-link.py and
 * tools/build-device-kexts.py compare them generically (no hard-coded names).
 */
#define NAMI_PLAT_ABI_SEGMENT       "__DATA_CONST"
#define NAMI_PLAT_ABI_SECTION       "__nami_plat_abi"
#define NAMI_PLAT_ABI_MAGIC         "NAMIPLAT"
#define NAMI_PLAT_ABI_PROVIDES      1u
#define NAMI_PLAT_ABI_REQUIRES      2u

struct nami_plat_abi_record {
	char     magic[8];                       /* "NAMIPLAT" */
	uint32_t role;                           /* NAMI_PLAT_ABI_PROVIDES or NAMI_PLAT_ABI_REQUIRES */
	uint32_t abi_version;                    /* platform interface version (>= 1) */
	char     platform[NAMI_KEXT_NAME_MAX];   /* NUL-terminated platform kext name */
} __attribute__((aligned(8)));

#if defined(__cplusplus)
static_assert(sizeof(struct nami_plat_abi_record) == 64, "nami_plat_abi_record must be 64 bytes");
#else
_Static_assert(sizeof(struct nami_plat_abi_record) == 64, "nami_plat_abi_record must be 64 bytes");
#endif

#define NAMI_KEXT_PLATFORM_ABI_REC(sym_id, role_val, plat_str, ver_val) \
	static const struct nami_plat_abi_record \
	__NAMI_KEXT_PLACE_IN_SECTION(NAMI_PLAT_ABI_SEGMENT "," NAMI_PLAT_ABI_SECTION) \
	__attribute__((used, aligned(8))) \
	sym_id = { \
		.magic       = { 'N', 'A', 'M', 'I', 'P', 'L', 'A', 'T' }, \
		.role        = (uint32_t)(role_val), \
		.abi_version = (uint32_t)(ver_val), \
		.platform    = plat_str, \
	}

#define __NAMI_PLAT_ABI_CAT2(a, b) a##b
#define __NAMI_PLAT_ABI_CAT(a, b)  __NAMI_PLAT_ABI_CAT2(a, b)

#define NAMI_KEXT_PLATFORM_PROVIDE(plat_str, ver_val) \
	NAMI_KEXT_PLATFORM_ABI_REC(__NAMI_PLAT_ABI_CAT(__nami_plat_abi_provide_rec_, __COUNTER__), \
	    NAMI_PLAT_ABI_PROVIDES, plat_str, ver_val)

#define NAMI_KEXT_PLATFORM_REQUIRE(plat_str, ver_val) \
	NAMI_KEXT_PLATFORM_ABI_REC(__NAMI_PLAT_ABI_CAT(__nami_plat_abi_require_rec_, __COUNTER__), \
	    NAMI_PLAT_ABI_REQUIRES, plat_str, ver_val)

#ifdef XNU_KERNEL_PRIVATE
#define NAMI_KEXT_META(name_str, ver_str) NAMI_KEXT_META_FLAGS(name_str, ver_str, 0u)
#else
#define NAMI_KEXT_META(name_str, ver_str) NAMI_KEXT_META_FLAGS(name_str, ver_str, NAMI_KEXT_F_PORTABLE)
#endif

#define NAMI_KEXT_META_FLAGS(name_str, ver_str, kext_flags) \
	static const struct nami_kext_meta \
	__NAMI_KEXT_PLACE_IN_SECTION(NAMI_KEXT_META_SEGMENT "," NAMI_KEXT_META_SECTION) \
	__attribute__((used, aligned(8))) \
	__nami_kext_meta_info = { \
		.magic           = { 'N', 'A', 'M', 'I', 'K', 'E', 'X', 'T' }, \
		.meta_version    = NAMI_KEXT_META_VERSION, \
		.kpi_abi_version = NAMI_KPI_ABI_VERSION, \
		.flags           = (kext_flags), \
		.reserved        = 0u, \
		.name            = name_str, \
		.version         = ver_str, \
	}

/* Virtual address range (vmaddr == 0 && vmsize == 0 means absent). */
struct nami_kext_range {
	uint64_t vmaddr;
	uint64_t vmsize;
};

#if defined(__cplusplus)
static_assert(sizeof(struct nami_kext_range) == 16, "nami_kext_range must be 16 bytes");
#else
_Static_assert(sizeof(struct nami_kext_range) == 16, "nami_kext_range must be 16 bytes");
#endif

/*
 * One bundled drop-in kext entry inside the prelinked NAMIKEXT boot manifest.
 * Segments text_rx / data_const_ro / data_rw are 16 KiB page-aligned for strict
 * W^X page-table protection during arm_vm_init().
 */
struct nami_kext_entry {
	char     name[NAMI_KEXT_NAME_MAX];       /* NUL-terminated kext name */
	char     version[NAMI_KEXT_VERSION_MAX]; /* NUL-terminated kext version */
	uint32_t kpi_abi_version;                /* NAMI_KPI_ABI_VERSION from kext */
	uint32_t flags;                          /* reserved, 0 */
	struct nami_kext_range text_rx;          /* __TEXT (ROX) */
	struct nami_kext_range data_const_ro;    /* __DATA_CONST + GOT (RNX) */
	struct nami_kext_range data_rw;          /* __DATA + __BOOTDATA + __bss (RWNX) */
	struct nami_kext_range sec_fdt;          /* __DATA_CONST,__nami_fdt */
	struct nami_kext_range sec_mod_init;     /* __DATA,__mod_init_func */
	struct nami_kext_range sec_rootdev;      /* __DATA_CONST,__nami_rootdev */
	struct nami_kext_range sec_iokit_pub;    /* __DATA_CONST,__nami_iokit_pub */
	struct nami_kext_range sec_startup;      /* __DATA_CONST,__nami_init */
	struct nami_kext_range sec_xnu_init;     /* __BOOTDATA/__DATA_CONST,__init_entry_set */
	struct nami_kext_range sec_meta;         /* __DATA_CONST,__nami_kext_meta */
};

#if defined(__cplusplus)
static_assert(sizeof(struct nami_kext_entry) == 240, "nami_kext_entry must be 240 bytes");
#else
_Static_assert(sizeof(struct nami_kext_entry) == 240, "nami_kext_entry must be 240 bytes");
#endif

/*
 * Prelinked NAMIKEXT boot manifest placed at the start of the ADT
 * /chosen/memory-map "NamiKexts" region (immediately followed by entries[count]).
 */
struct nami_kext_manifest {
	char     magic[8];        /* "NAMIKEXT" */
	uint32_t version;         /* NAMI_KEXT_MANIFEST_VERSION (1) */
	uint32_t kpi_abi_version; /* expected NAMI_KPI_ABI_VERSION */
	uint32_t count;           /* number of nami_kext_entry records following */
	uint32_t header_size;     /* sizeof(struct nami_kext_manifest) == 64 */
	uint32_t entry_size;      /* sizeof(struct nami_kext_entry) == 240 */
	uint32_t flags;           /* NAMI_KEXT_MANIFEST_F_* (0 on pre-SYS-61 manifests) */
	uint64_t region_vmaddr;   /* start VA of manifest + kext segments (16 KiB aligned) */
	uint64_t region_vmsize;   /* total VA length of manifest + kext segments (16 KiB aligned) */
	uint64_t manifest_crc32;  /* IEEE CRC32 over header (crc32=0) + entries[count] (+ dep_mask[count]) */
	uint64_t pad;             /* 0 */
};

#if defined(__cplusplus)
static_assert(sizeof(struct nami_kext_manifest) == 64, "nami_kext_manifest must be 64 bytes");
#else
_Static_assert(sizeof(struct nami_kext_manifest) == 64, "nami_kext_manifest must be 64 bytes");
#endif

#define NAMI_KEXT_PROT_RX  1u
#define NAMI_KEXT_PROT_RO  2u
#define NAMI_KEXT_PROT_RW  3u

typedef void (*nami_kext_protect_fn)(uint64_t vmaddr, uint64_t vmsize, uint32_t prot);

#ifdef KERNEL
struct nami_startup_entry;

void     nami_kext_early_init(const void *boot_args_ptr);
bool     nami_kext_region(uint64_t *out_vmaddr, uint64_t *out_vmsize);
void     nami_kext_apply_protections(nami_kext_protect_fn fn);
void     nami_kext_run_fdt_resolvers(void);
void     nami_kext_run_mod_init(void);
int      nami_kext_rootdev_open(const char *rd_name, int *dev_out);
void     nami_kext_run_iokit_publish(void);
size_t   nami_kext_collect_startup_entries(const struct nami_startup_entry **out_list,
             size_t max_entries);
uint32_t nami_kext_loaded_count(void);
uint32_t nami_kext_rejected_count(void);
const char *nami_kext_summary_string(void);
/* Return the owning bundled kext name for `ptr`, "kernel" if built-in, or "unknown" if NULL. */
const char *nami_kext_owner_of_addr(const void *ptr);
/*
 * Panic-safe address attribution for bundled drop-in kexts (SYS-69).
 * If `addr` lies in a bundled kext segment, returns the kext name, sets *offset_out
 * to the byte offset from that segment base, and sets *seg_out to "text"/"ro"/"rw".
 */
const char *nami_kext_addr_info(uint64_t addr, uint64_t *offset_out, const char **seg_out);
/* Format "<KextName>+0x<off>" (or "<KextName>(ro|rw)+0x<off>") into `buf`; returns true if in a kext. */
bool        nami_kext_panic_format_addr(uint64_t addr, char *buf, size_t cap);

/* What the boot image brought, for whoever asks (nami_query.c). */
struct nami_kext_info {
	const char *name;
	const char *version;
	uint32_t    abi;
	uint32_t    flags;
	uint32_t    code;       /* CRC-32 (zlib) of text_rx + data_const_ro + data_rw as they came; only if loaded */
	bool        loaded;
};
bool     nami_kext_manifest_crc(uint32_t *out_crc);     /* false: no manifest, or a rejected one */
const char *nami_kext_manifest_error(void);             /* NULL: none */
bool     nami_kext_info(uint32_t idx, struct nami_kext_info *out);
#endif /* KERNEL */

#ifdef __cplusplus
}
#endif

#endif /* !_NAMI_KEXT_H_ */
