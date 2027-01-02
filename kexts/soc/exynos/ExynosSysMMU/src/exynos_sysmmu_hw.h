/*
 * exynos_sysmmu_hw.h — Samsung Exynos / Google Tensor G2 (GS201) SysMMU v8
 * register layout, 36-bit 2-level page-table math, fault decoder, FDT parser,
 * and dual-compiled hardware state-machine helpers (SYS-78 Phase 2).
 *
 * Grounded in:
 *   - Upstream Linux `drivers/iommu/exynos-iommu.c` (SysMMU v5/v7/v8 control,
 *     PT_BASE_PPN, TLB invalidation, fault status/VA/info, ARM short-descriptor
 *     FLPD/SLPD 2-level format)
 *   - Pixel 7 Pro (`cheetah` / GS201 B0) merged FDT (`samsung,sysmmu-v8` for
 *     DPU/MFC/BO/CSIS/DNS/ASOC and `samsung,pcie-sysmmu` for PCIe_CH0/CH1)
 *   - Samsung SysMMU v7/v8 36-bit physical-address descriptor encoding
 *     (`PA[35:12]` shifted by 4 bits so GS201's 12 GiB LPDDR5 high-DRAM at
 *     `0x8_8000_0000..0xb_0000_0000` is addressed losslessly in 32-bit PTEs)
 *
 * Pure C11/C++20 header with zero XNU-private dependencies; dual-compiled in
 * ExynosSysMMU.kext (KERNEL) and standalone host ASan/UBSan unit tests (!KERNEL).
 */
#ifndef _EXYNOS_SYSMMU_HW_H_
#define _EXYNOS_SYSMMU_HW_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef KERNEL
#include <sys/errno.h>
#include "nami_fdt.h"
#include "nami_iommu.h"
#else
#include <errno.h>
#include "nami_fdt.h"
#include "nami_iommu.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * Samsung Exynos SysMMU v8 / GS101 / GS201 register offsets
 * ========================================================================== */

#define EXYNOS_SYSMMU_CTRL               0x0000u
#define EXYNOS_SYSMMU_CFG                0x0004u
#define EXYNOS_SYSMMU_STATUS             0x0008u
#define EXYNOS_SYSMMU_PT_BASE_PPN        0x000Cu
#define EXYNOS_SYSMMU_FLUSHTLB           0x0010u
#define EXYNOS_SYSMMU_FLUSH_ENTRY        0x0014u
#define EXYNOS_SYSMMU_FLUSH_RANGE_START  0x0020u
#define EXYNOS_SYSMMU_FLUSH_RANGE_END    0x0024u
#define EXYNOS_SYSMMU_FLUSH_RANGE        0x0028u
#define EXYNOS_SYSMMU_VERSION            0x0034u
#define EXYNOS_SYSMMU_CAPA0              0x0870u /* SysMMU v7/v8 capability 0 */
#define EXYNOS_SYSMMU_CAPA1              0x0874u /* SysMMU v7/v8 capability 1 */
#define EXYNOS_SYSMMU_CAPA1_VCR_ENABLED  (1u << 14)
#define EXYNOS_SYSMMU_INT_STATUS         0x0060u
#define EXYNOS_SYSMMU_INT_CLEAR          0x0064u
#define EXYNOS_SYSMMU_FAULT_VA           0x0070u /* AR (read) or unified fault VA */
#define EXYNOS_SYSMMU_FAULT_INFO         0x0078u /* AR/unified fault transaction info */
#define EXYNOS_SYSMMU_FAULT_AW_VA        0x0080u /* AW (write) fault VA on dual-channel v8 */
#define EXYNOS_SYSMMU_FAULT_AW_INFO      0x0088u /* AW fault transaction info */

/* Multi-VID bank base for `samsung,pcie-sysmmu` (VID 0..3 at +0x8000 + vid*0x1000) */
#define EXYNOS_SYSMMU_VID_BASE           0x8000u
#define EXYNOS_SYSMMU_VID_STRIDE         0x1000u
#define EXYNOS_SYSMMU_MAX_VID            4u

/* CTRL register bits */
#define EXYNOS_SYSMMU_CTRL_DISABLE       0x00000000u /* Bypass / pass-through */
#define EXYNOS_SYSMMU_CTRL_ENABLE        (1u << 0)   /* Enable IOVA translation */
#define EXYNOS_SYSMMU_CTRL_BLOCK         (1u << 1)   /* Stall incoming DMA during PT update */
#define EXYNOS_SYSMMU_CTRL_INT_ENABLE    (1u << 2)   /* Enable fault IRQ generation */
#define EXYNOS_SYSMMU_CTRL_FAULT_STALL   (1u << 3)   /* Stall faulting transaction */

/* CFG register bits */
#define EXYNOS_SYSMMU_CFG_QOS_SHIFT      7u
#define EXYNOS_SYSMMU_CFG_QOS_MASK       (0xFu << EXYNOS_SYSMMU_CFG_QOS_SHIFT)
#define EXYNOS_SYSMMU_CFG_QOS_OVERRIDE   (1u << 11)
#define EXYNOS_SYSMMU_CFG_FLPDCACHE      (1u << 20)
#define EXYNOS_SYSMMU_CFG_SYSSEL         (1u << 22)
#define EXYNOS_SYSMMU_CFG_ACGEN          (1u << 24)

/* STATUS register bits */
#define EXYNOS_SYSMMU_STATUS_IDLE        (1u << 0)

/* FLUSHTLB / FLUSH_RANGE trigger value */
#define EXYNOS_SYSMMU_FLUSH_ALL_CMD      0x00000001u

/* INT_STATUS / INT_CLEAR bits */
#define EXYNOS_SYSMMU_INT_AR_PAGE_FAULT  (1u << 0)
#define EXYNOS_SYSMMU_INT_AW_PAGE_FAULT  (1u << 1)
#define EXYNOS_SYSMMU_INT_AR_MULTI_HIT   (1u << 2)
#define EXYNOS_SYSMMU_INT_AW_MULTI_HIT   (1u << 3)
#define EXYNOS_SYSMMU_INT_AR_SECURITY    (1u << 4)
#define EXYNOS_SYSMMU_INT_AW_SECURITY    (1u << 5)
#define EXYNOS_SYSMMU_INT_AR_ACCESS      (1u << 6)
#define EXYNOS_SYSMMU_INT_AW_ACCESS      (1u << 7)
#define EXYNOS_SYSMMU_INT_ALL_FAULTS     0x000000FFu
#define EXYNOS_SYSMMU_INT_AW_MASK        (EXYNOS_SYSMMU_INT_AW_PAGE_FAULT | \
                                          EXYNOS_SYSMMU_INT_AW_MULTI_HIT  | \
                                          EXYNOS_SYSMMU_INT_AW_SECURITY   | \
                                          EXYNOS_SYSMMU_INT_AW_ACCESS)

/* FAULT_INFO bitfields */
#define EXYNOS_SYSMMU_FINFO_AXID_MASK    0x0000FFFFu
#define EXYNOS_SYSMMU_FINFO_RW_WRITE     (1u << 20)
#define EXYNOS_SYSMMU_FINFO_TYPE_SHIFT   21u
#define EXYNOS_SYSMMU_FINFO_TYPE_MASK    0x07u

/* Fault type codes */
#define EXYNOS_SYSMMU_FAULT_PAGE         0u
#define EXYNOS_SYSMMU_FAULT_AR_MULTIHIT  1u
#define EXYNOS_SYSMMU_FAULT_AW_MULTIHIT  2u
#define EXYNOS_SYSMMU_FAULT_BUS_ERROR    3u
#define EXYNOS_SYSMMU_FAULT_AR_SECURITY  4u
#define EXYNOS_SYSMMU_FAULT_AR_ACCESS    5u
#define EXYNOS_SYSMMU_FAULT_AW_SECURITY  6u
#define EXYNOS_SYSMMU_FAULT_AW_ACCESS    7u

/* VERSION bitfields */
#define EXYNOS_SYSMMU_VER_MAJOR(v)       (((v) >> 28) & 0x0Fu)
#define EXYNOS_SYSMMU_VER_MINOR(v)       (((v) >> 21) & 0x7Fu)
#define EXYNOS_SYSMMU_VER_REV(v)         (((v) >> 12) & 0x1FFu)

/* ==========================================================================
 * 36-bit PA 2-level short-descriptor page-table geometry (SysMMU v7/v8)
 *
 *   IOVA space : 32-bit (4 GiB)
 *   L1 (FLPD)  : 4096 entries x 4 B = 16 KiB (16 KiB aligned), 1 MiB / entry
 *   L2 (SLPD)  : 256 entries  x 4 B =  1 KiB ( 1 KiB aligned), 4 KiB / entry
 *   PA range   : 36-bit (up to 64 GiB; covers GS201 high DRAM 0x8_8000_0000+)
 *
 * Encoding stores PA >> 4 in the upper descriptor bits so 36-bit PAs fit
 * losslessly in 32-bit FLPD/SLPD entries with zero flag bit overlap:
 *   - L1 Page Table (SLPD): [31:6]  = PA[35:10], [1:0] = 0b01
 *   - L1 1 MiB Section:     [31:16] = PA[35:20], [15:2] = attrs, [1:0] = 0b10
 *   - L2 4 KiB Small Page:  [31:8]  = PA[35:12], [7:2] = attrs,  [1:0] = 0b10
 *   - L2 64 KiB Large Page: [31:12] = PA[35:16], [11:2] = attrs, [1:0] = 0b01
 * ========================================================================== */

#define EXYNOS_SYSMMU_PA_BITS            36u
#define EXYNOS_SYSMMU_MAX_PA             ((1ULL << EXYNOS_SYSMMU_PA_BITS) - 1ULL)
#define EXYNOS_SYSMMU_PA_SHIFT           4u

#define EXYNOS_SYSMMU_PAGE_SHIFT         12u
#define EXYNOS_SYSMMU_PAGE_SIZE          (1ULL << EXYNOS_SYSMMU_PAGE_SHIFT)     /* 4 KiB */
#define EXYNOS_SYSMMU_PAGE_MASK          (EXYNOS_SYSMMU_PAGE_SIZE - 1ULL)

#define EXYNOS_SYSMMU_LPAGE_SIZE         (1ULL << 16)                           /* 64 KiB */
#define EXYNOS_SYSMMU_LPAGE_MASK         (EXYNOS_SYSMMU_LPAGE_SIZE - 1ULL)
#define EXYNOS_SYSMMU_LPAGE_ENTRIES      16u                                    /* 16 consecutive L2 entries */

#define EXYNOS_SYSMMU_SECT_SHIFT         20u
#define EXYNOS_SYSMMU_SECT_SIZE          (1ULL << EXYNOS_SYSMMU_SECT_SHIFT)     /* 1 MiB */
#define EXYNOS_SYSMMU_SECT_MASK          (EXYNOS_SYSMMU_SECT_SIZE - 1ULL)

#define EXYNOS_SYSMMU_LV1_ENTRIES        4096u
#define EXYNOS_SYSMMU_LV1_TABLE_SIZE     (EXYNOS_SYSMMU_LV1_ENTRIES * 4u)       /* 16 KiB */
#define EXYNOS_SYSMMU_LV1_TABLE_ALIGN    EXYNOS_SYSMMU_LV1_TABLE_SIZE

#define EXYNOS_SYSMMU_LV2_ENTRIES        256u
#define EXYNOS_SYSMMU_LV2_TABLE_SIZE     (EXYNOS_SYSMMU_LV2_ENTRIES * 4u)       /* 1 KiB */
#define EXYNOS_SYSMMU_LV2_TABLE_ALIGN    EXYNOS_SYSMMU_LV2_TABLE_SIZE

/* Descriptor type bits [1:0] */
#define EXYNOS_PTE_TYPE_MASK             0x00000003u
#define EXYNOS_LV1_FAULT                 0x00000000u
#define EXYNOS_LV1_PAGE                  0x00000001u
#define EXYNOS_LV1_SECTION               0x00000002u

#define EXYNOS_LV2_FAULT                 0x00000000u
#define EXYNOS_LV2_LPAGE                 0x00000001u
#define EXYNOS_LV2_SPAGE                 0x00000002u

/* Physical address field masks inside 32-bit shifted descriptors */
#define EXYNOS_LV1_PAGE_PA_MASK          0xFFFFFFC0u /* PA[35:10] >> 4 */
#define EXYNOS_LV1_SECT_PA_MASK          0xFFFF0000u /* PA[35:20] >> 4 */
#define EXYNOS_LV2_SPAGE_PA_MASK         0xFFFFFF00u /* PA[35:12] >> 4 */
#define EXYNOS_LV2_LPAGE_PA_MASK         0xFFFFF000u /* PA[35:16] >> 4 */

/* Protection & coherency attribute bits in L2 small-page [7:2] and L1 section [7:2] */
#define EXYNOS_PTE_ATTR_SHAREABLE        (1u << 2) /* IO-coherent (ACE-Lite / CCI) */
#define EXYNOS_PTE_ATTR_CACHEABLE        (1u << 3) /* Inner/outer write-back cacheable */
#define EXYNOS_PTE_ATTR_READ             (1u << 4) /* Device read permission */
#define EXYNOS_PTE_ATTR_WRITE            (1u << 5) /* Device write permission */
#define EXYNOS_PTE_ATTR_RO               (1u << 6) /* Explicit read-only marker */

/* Optional ARM64 4 KiB LPAE long-descriptor leaf constants (for future v9/LPAE) */
#define EXYNOS_LPAE_DESC_PAGE            0x0000000000000003ULL
#define EXYNOS_LPAE_ATTR_AF              (1ULL << 10)
#define EXYNOS_LPAE_ATTR_SH_ISH          (3ULL << 8)
#define EXYNOS_LPAE_ATTR_SH_OSH          (2ULL << 8)
#define EXYNOS_LPAE_ATTR_AP_RO           (1ULL << 7)
#define EXYNOS_LPAE_ATTR_AP_RW           (1ULL << 6)
#define EXYNOS_LPAE_ATTR_XN              (3ULL << 53)
#define EXYNOS_LPAE_PA_MASK              0x0000FFFFFFFFF000ULL

/* Domain IOVA layout (within 32-bit SysMMU v8 VA space) */
#define EXYNOS_SYSMMU_IOVA_MIN           0x01000000ULL /* 16 MiB (avoid NULL/low pages) */
#define EXYNOS_SYSMMU_IOVA_DYN_BASE      0x10000000ULL /* General dynamic allocations */
#define EXYNOS_SYSMMU_IOVA_DYN_LIMIT     0x40000000ULL
#define EXYNOS_SYSMMU_IOVA_SLOT_BASE     0x40000000ULL /* Display/scaler LRU surface slots */
#define EXYNOS_SYSMMU_SLOT_STRIDE        0x02000000ULL /* 32 MiB per slot (fits 1440x3120x4 = 17.1 MiB) */
#define EXYNOS_SYSMMU_SLOTS              32u           /* 32 x 32 MiB = 1 GiB (0x40000000..0x80000000) */
#define EXYNOS_SYSMMU_IOVA_MAX           0xF0000000ULL
#define EXYNOS_SYSMMU_IOVA_GAP           0x00010000ULL /* 64 KiB guard gap between dynamic maps */

#define EXYNOS_SYSMMU_MAX_DOMAINS        16u
#define EXYNOS_SYSMMU_IDLE_POLL_LIMIT    1000u

/* ==========================================================================
 * Pure page-table descriptor & alignment helpers
 * ========================================================================== */

static inline bool
exynos_sysmmu_pa_valid(uint64_t pa, uint64_t align_mask)
{
	return (pa <= EXYNOS_SYSMMU_MAX_PA) && ((pa & align_mask) == 0ULL);
}

static inline bool
exynos_sysmmu_iova_valid(uint64_t iova, uint64_t len)
{
	if (len == 0ULL) {
		return false;
	}
	if ((iova & EXYNOS_SYSMMU_PAGE_MASK) != 0ULL || (len & EXYNOS_SYSMMU_PAGE_MASK) != 0ULL) {
		return false;
	}
	if (iova < EXYNOS_SYSMMU_IOVA_MIN || iova > EXYNOS_SYSMMU_IOVA_MAX) {
		return false;
	}
	if (len > EXYNOS_SYSMMU_IOVA_MAX - iova) {
		return false;
	}
	return true;
}

static inline uint32_t
exynos_sysmmu_lv1_index(uint64_t iova)
{
	return (uint32_t)((iova >> EXYNOS_SYSMMU_SECT_SHIFT) & (EXYNOS_SYSMMU_LV1_ENTRIES - 1u));
}

static inline uint32_t
exynos_sysmmu_lv2_index(uint64_t iova)
{
	return (uint32_t)((iova >> EXYNOS_SYSMMU_PAGE_SHIFT) & (EXYNOS_SYSMMU_LV2_ENTRIES - 1u));
}

static inline uint32_t
exynos_sysmmu_prot_to_attrs(uint32_t prot)
{
	uint32_t attrs = 0u;
	if ((prot & NAMI_IOMMU_PROT_READ) != 0u || (prot & NAMI_IOMMU_PROT_WRITE) == 0u) {
		attrs |= EXYNOS_PTE_ATTR_READ;
	}
	if ((prot & NAMI_IOMMU_PROT_WRITE) != 0u) {
		attrs |= EXYNOS_PTE_ATTR_WRITE;
	} else {
		attrs |= EXYNOS_PTE_ATTR_RO;
	}
	if ((prot & NAMI_IOMMU_PROT_COHERENT) != 0u) {
		attrs |= EXYNOS_PTE_ATTR_SHAREABLE | EXYNOS_PTE_ATTR_CACHEABLE;
	}
	return attrs;
}

/* Encode L1 FLPD pointer to 1 KiB-aligned L2 SLPD table. Returns 0 on invalid PA. */
static inline uint32_t
exynos_sysmmu_make_lv1_page(uint64_t lv2_pa)
{
	if (!exynos_sysmmu_pa_valid(lv2_pa, EXYNOS_SYSMMU_LV2_TABLE_ALIGN - 1ULL)) {
		return 0u;
	}
	return ((uint32_t)(lv2_pa >> EXYNOS_SYSMMU_PA_SHIFT) & EXYNOS_LV1_PAGE_PA_MASK) |
	       EXYNOS_LV1_PAGE;
}

/* Decode L2 table PA from L1 FLPD page-table entry. Returns 0 if not a page-table entry. */
static inline uint64_t
exynos_sysmmu_lv1_page_pa(uint32_t lv1_ent)
{
	if ((lv1_ent & EXYNOS_PTE_TYPE_MASK) != EXYNOS_LV1_PAGE) {
		return 0ULL;
	}
	return ((uint64_t)(lv1_ent & EXYNOS_LV1_PAGE_PA_MASK)) << EXYNOS_SYSMMU_PA_SHIFT;
}

/* Encode L1 FLPD 1 MiB section entry. Returns 0 on invalid PA. */
static inline uint32_t
exynos_sysmmu_make_lv1_section(uint64_t pa, uint32_t prot)
{
	if (!exynos_sysmmu_pa_valid(pa, EXYNOS_SYSMMU_SECT_MASK)) {
		return 0u;
	}
	return ((uint32_t)(pa >> EXYNOS_SYSMMU_PA_SHIFT) & EXYNOS_LV1_SECT_PA_MASK) |
	       exynos_sysmmu_prot_to_attrs(prot) | EXYNOS_LV1_SECTION;
}

/* Decode 1 MiB section PA from L1 FLPD entry. */
static inline uint64_t
exynos_sysmmu_lv1_section_pa(uint32_t lv1_ent)
{
	if ((lv1_ent & EXYNOS_PTE_TYPE_MASK) != EXYNOS_LV1_SECTION) {
		return 0ULL;
	}
	return ((uint64_t)(lv1_ent & EXYNOS_LV1_SECT_PA_MASK)) << EXYNOS_SYSMMU_PA_SHIFT;
}

/* Encode L2 SLPD 4 KiB small-page entry. Returns 0 on invalid PA. */
static inline uint32_t
exynos_sysmmu_make_lv2_spage(uint64_t pa, uint32_t prot)
{
	if (!exynos_sysmmu_pa_valid(pa, EXYNOS_SYSMMU_PAGE_MASK)) {
		return 0u;
	}
	return ((uint32_t)(pa >> EXYNOS_SYSMMU_PA_SHIFT) & EXYNOS_LV2_SPAGE_PA_MASK) |
	       exynos_sysmmu_prot_to_attrs(prot) | EXYNOS_LV2_SPAGE;
}

/* Decode 4 KiB small-page PA from L2 SLPD entry. */
static inline uint64_t
exynos_sysmmu_lv2_spage_pa(uint32_t lv2_ent)
{
	if ((lv2_ent & EXYNOS_PTE_TYPE_MASK) != EXYNOS_LV2_SPAGE) {
		return 0ULL;
	}
	return ((uint64_t)(lv2_ent & EXYNOS_LV2_SPAGE_PA_MASK)) << EXYNOS_SYSMMU_PA_SHIFT;
}

/* Encode L2 SLPD 64 KiB large-page entry (caller replicates across 16 slots). */
static inline uint32_t
exynos_sysmmu_make_lv2_lpage(uint64_t pa, uint32_t prot)
{
	if (!exynos_sysmmu_pa_valid(pa, EXYNOS_SYSMMU_LPAGE_MASK)) {
		return 0u;
	}
	return ((uint32_t)(pa >> EXYNOS_SYSMMU_PA_SHIFT) & EXYNOS_LV2_LPAGE_PA_MASK) |
	       exynos_sysmmu_prot_to_attrs(prot) | EXYNOS_LV2_LPAGE;
}

/* Decode 64 KiB large-page PA from L2 SLPD entry. */
static inline uint64_t
exynos_sysmmu_lv2_lpage_pa(uint32_t lv2_ent)
{
	if ((lv2_ent & EXYNOS_PTE_TYPE_MASK) != EXYNOS_LV2_LPAGE) {
		return 0ULL;
	}
	return ((uint64_t)(lv2_ent & EXYNOS_LV2_LPAGE_PA_MASK)) << EXYNOS_SYSMMU_PA_SHIFT;
}

/* Encode PT_BASE_PPN register value for a 16 KiB-aligned FLPD root table. */
static inline bool
exynos_sysmmu_pt_base_ppn(uint64_t flpd_pa, uint32_t *ppn_out)
{
	if (ppn_out == NULL ||
	    !exynos_sysmmu_pa_valid(flpd_pa, EXYNOS_SYSMMU_LV1_TABLE_ALIGN - 1ULL)) {
		return false;
	}
	*ppn_out = (uint32_t)(flpd_pa >> EXYNOS_SYSMMU_PAGE_SHIFT);
	return true;
}

/* ARM64 4 KiB LPAE long-descriptor leaf helper (dual-format verification). */
static inline uint64_t
exynos_sysmmu_make_lpae_page(uint64_t pa, uint32_t prot)
{
	if ((pa & EXYNOS_SYSMMU_PAGE_MASK) != 0ULL || (pa & ~EXYNOS_LPAE_PA_MASK) != 0ULL) {
		return 0ULL;
	}
	uint64_t pte = (pa & EXYNOS_LPAE_PA_MASK) | EXYNOS_LPAE_DESC_PAGE |
	               EXYNOS_LPAE_ATTR_AF | EXYNOS_LPAE_ATTR_AP_RW | EXYNOS_LPAE_ATTR_XN;
	if ((prot & NAMI_IOMMU_PROT_WRITE) == 0u) {
		pte |= EXYNOS_LPAE_ATTR_AP_RO;
	}
	if ((prot & NAMI_IOMMU_PROT_COHERENT) != 0u) {
		pte |= EXYNOS_LPAE_ATTR_SH_ISH;
	} else {
		pte |= EXYNOS_LPAE_ATTR_SH_OSH;
	}
	return pte;
}

static inline uint64_t
exynos_sysmmu_lpae_page_pa(uint64_t pte)
{
	if ((pte & 3ULL) != EXYNOS_LPAE_DESC_PAGE) {
		return 0ULL;
	}
	return pte & EXYNOS_LPAE_PA_MASK;
}

/* Compute IOVA for cached display-surface slot index [0..EXYNOS_SYSMMU_SLOTS-1]. */
static inline uint64_t
exynos_sysmmu_slot_iova(uint32_t slot)
{
	if (slot >= EXYNOS_SYSMMU_SLOTS) {
		return 0ULL;
	}
	return EXYNOS_SYSMMU_IOVA_SLOT_BASE + (uint64_t)slot * EXYNOS_SYSMMU_SLOT_STRIDE;
}

/* ==========================================================================
 * Fault decoding & FDT classification helpers
 * ========================================================================== */

struct exynos_sysmmu_fault {
	uint32_t int_status;
	uint32_t fault_info;
	uint32_t fault_type;
	uint32_t axid;
	uint64_t fault_va;
	bool     is_write;
};

static inline const char *
exynos_sysmmu_fault_type_name(uint32_t ftype)
{
	switch (ftype) {
	case EXYNOS_SYSMMU_FAULT_PAGE:        return "PAGE_FAULT";
	case EXYNOS_SYSMMU_FAULT_AR_MULTIHIT: return "AR_MULTIHIT";
	case EXYNOS_SYSMMU_FAULT_AW_MULTIHIT: return "AW_MULTIHIT";
	case EXYNOS_SYSMMU_FAULT_BUS_ERROR:   return "BUS_ERROR";
	case EXYNOS_SYSMMU_FAULT_AR_SECURITY: return "AR_SECURITY";
	case EXYNOS_SYSMMU_FAULT_AR_ACCESS:   return "AR_ACCESS";
	case EXYNOS_SYSMMU_FAULT_AW_SECURITY: return "AW_SECURITY";
	case EXYNOS_SYSMMU_FAULT_AW_ACCESS:   return "AW_ACCESS";
	default:                              return "UNKNOWN";
	}
}

static inline void
exynos_sysmmu_decode_fault(uint32_t int_status, uint32_t fault_va, uint32_t fault_info,
    struct exynos_sysmmu_fault *out)
{
	if (out == NULL) {
		return;
	}
	memset(out, 0, sizeof(*out));
	out->int_status = int_status;
	out->fault_info = fault_info;
	out->fault_va = (uint64_t)fault_va;
	out->axid = fault_info & EXYNOS_SYSMMU_FINFO_AXID_MASK;
	out->is_write = ((fault_info & EXYNOS_SYSMMU_FINFO_RW_WRITE) != 0u) ||
	                ((int_status & EXYNOS_SYSMMU_INT_AW_MASK) != 0u);
	out->fault_type = (fault_info >> EXYNOS_SYSMMU_FINFO_TYPE_SHIFT) & EXYNOS_SYSMMU_FINFO_TYPE_MASK;
}

static inline bool
exynos_sysmmu_str_starts_with(const char *s, const char *prefix)
{
	if (s == NULL || prefix == NULL) {
		return false;
	}
	while (*prefix != '\0') {
		if (*s++ != *prefix++) {
			return false;
		}
	}
	return true;
}

/* Classify a GS101/GS201 SysMMU FDT node into a core/nami_iommu.h domain kind. */
static inline uint32_t
exynos_sysmmu_classify_domain_kind(const char *port_name, const char *compat)
{
	if (compat != NULL && strcmp(compat, "samsung,pcie-sysmmu") == 0) {
		return NAMI_IOMMU_DOMAIN_PCIE;
	}
	if (port_name != NULL) {
		if (exynos_sysmmu_str_starts_with(port_name, "DPU")) {
			return NAMI_IOMMU_DOMAIN_DISPLAY;
		}
		if (exynos_sysmmu_str_starts_with(port_name, "MFC") ||
		    strcmp(port_name, "BO") == 0) {
			return NAMI_IOMMU_DOMAIN_VIDEO;
		}
		if (exynos_sysmmu_str_starts_with(port_name, "PCIe")) {
			return NAMI_IOMMU_DOMAIN_PCIE;
		}
		if (exynos_sysmmu_str_starts_with(port_name, "CSIS") ||
		    exynos_sysmmu_str_starts_with(port_name, "DNS")  ||
		    exynos_sysmmu_str_starts_with(port_name, "IPP")  ||
		    exynos_sysmmu_str_starts_with(port_name, "ITSC") ||
		    exynos_sysmmu_str_starts_with(port_name, "MCSC") ||
		    exynos_sysmmu_str_starts_with(port_name, "TNR")  ||
		    exynos_sysmmu_str_starts_with(port_name, "G3AA") ||
		    exynos_sysmmu_str_starts_with(port_name, "GDC")  ||
		    exynos_sysmmu_str_starts_with(port_name, "SCSC")) {
			return NAMI_IOMMU_DOMAIN_CAMERA;
		}
		if (exynos_sysmmu_str_starts_with(port_name, "ASOC") ||
		    exynos_sysmmu_str_starts_with(port_name, "AUD")) {
			return NAMI_IOMMU_DOMAIN_AUDIO;
		}
	}
	return NAMI_IOMMU_DOMAIN_GENERIC;
}

/* ==========================================================================
 * FDT descriptor & MMIO abstraction (for host unit tests & kernel driver)
 * ========================================================================== */

struct exynos_sysmmu_fdt_info {
	nami_fdt_node_t node;
	const char     *compat;
	uint64_t        reg_pa;
	uint64_t        reg_size;
	uint32_t        irq_intid;
	bool            has_irq;
	uint32_t        phandle;
	uint32_t        qos;
	bool            has_qos;
	uint32_t        vid;
	bool            is_pcie;
	uint32_t        default_tlb;
	uint32_t        domain_kind;
	char            port_name[32];
};

static inline void
exynos_sysmmu_copy_str(char *dst, size_t cap, const char *src)
{
	if (cap == 0u) {
		return;
	}
	if (src == NULL) {
		dst[0] = '\0';
		return;
	}
	size_t i = 0u;
	while (src[i] != '\0' && i + 1u < cap) {
		dst[i] = src[i];
		i++;
	}
	dst[i] = '\0';
}

static inline bool
exynos_sysmmu_parse_fdt_node(nami_fdt_node_t node, const char *matched_compat,
    struct exynos_sysmmu_fdt_info *out)
{
	if (node == NAMI_FDT_NODE_INVALID || out == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	out->node = node;
	out->compat = matched_compat;

	if (!nami_fdt_get_reg(node, 0u, &out->reg_pa, &out->reg_size) ||
	    out->reg_pa == 0ULL || out->reg_size < 0x100u) {
		return false;
	}

	out->has_irq = nami_fdt_get_irq(node, 0u, &out->irq_intid);
	if (!nami_fdt_get_u32(node, "phandle", &out->phandle)) {
		(void)nami_fdt_get_u32(node, "linux,phandle", &out->phandle);
	}
	out->has_qos = nami_fdt_get_u32(node, "qos", &out->qos);
	if (out->has_qos && out->qos > 15u) {
		out->qos = 15u;
	}
	(void)nami_fdt_get_u32(node, "sysmmu,default_tlb", &out->default_tlb);

	out->is_pcie = (matched_compat != NULL && strcmp(matched_compat, "samsung,pcie-sysmmu") == 0);
	if (out->is_pcie) {
		(void)nami_fdt_get_u32(node, "pcie-vid-num", &out->vid);
		if (out->vid >= EXYNOS_SYSMMU_MAX_VID) {
			out->vid = 0u;
		}
	}

	const char *pname = nami_fdt_get_string(node, "port-name");
	if (pname == NULL || pname[0] == '\0') {
		pname = nami_fdt_node_name(node);
	}
	exynos_sysmmu_copy_str(out->port_name, sizeof(out->port_name), pname);
	out->domain_kind = exynos_sysmmu_classify_domain_kind(out->port_name, matched_compat);
	return true;
}

struct exynos_sysmmu_io_ops {
	uint32_t (*rd32)(void *io_ctx, uint32_t off);
	void     (*wr32)(void *io_ctx, uint32_t off, uint32_t val);
	void     (*delay_us)(void *io_ctx, uint32_t us);
};

struct exynos_sysmmu_hw {
	struct exynos_sysmmu_fdt_info      info;
	const struct exynos_sysmmu_io_ops *io;
	void                              *io_ctx;
	uint32_t                           version_raw;
	uint32_t                           capa0;
	uint32_t                           capa1;
	bool                               has_vcr;
	uint32_t                           reg_base_off; /* 0 for normal, VID bank offset if needed */
};

static inline uint32_t
exynos_sysmmu_hw_rd32(const struct exynos_sysmmu_hw *hw, uint32_t off)
{
	return hw->io->rd32(hw->io_ctx, hw->reg_base_off + off);
}

static inline void
exynos_sysmmu_hw_wr32(const struct exynos_sysmmu_hw *hw, uint32_t off, uint32_t val)
{
	hw->io->wr32(hw->io_ctx, hw->reg_base_off + off, val);
}

static inline uint32_t
exynos_sysmmu_hw_probe_version(struct exynos_sysmmu_hw *hw)
{
	if (hw == NULL || hw->io == NULL || hw->io->rd32 == NULL) {
		return 0u;
	}
	hw->version_raw = exynos_sysmmu_hw_rd32(hw, EXYNOS_SYSMMU_VERSION);
	hw->capa0 = exynos_sysmmu_hw_rd32(hw, EXYNOS_SYSMMU_CAPA0);
	hw->capa1 = exynos_sysmmu_hw_rd32(hw, EXYNOS_SYSMMU_CAPA1);
	hw->has_vcr = (hw->capa1 & EXYNOS_SYSMMU_CAPA1_VCR_ENABLED) != 0u;
	return hw->version_raw;
}

static inline bool
exynos_sysmmu_hw_wait_idle(const struct exynos_sysmmu_hw *hw)
{
	for (uint32_t i = 0u; i < EXYNOS_SYSMMU_IDLE_POLL_LIMIT; i++) {
		if ((exynos_sysmmu_hw_rd32(hw, EXYNOS_SYSMMU_STATUS) & EXYNOS_SYSMMU_STATUS_IDLE) != 0u) {
			return true;
		}
		if (hw->io->delay_us != NULL) {
			hw->io->delay_us(hw->io_ctx, 1u);
		}
	}
	return false;
}

static inline uint32_t
exynos_sysmmu_vm_off(const struct exynos_sysmmu_hw *hw)
{
	return hw->has_vcr ? (EXYNOS_SYSMMU_VID_BASE + (hw->info.vid * EXYNOS_SYSMMU_VID_STRIDE)) : 0u;
}

static inline void
exynos_sysmmu_hw_tlb_flush_all(const struct exynos_sysmmu_hw *hw)
{
	if (hw == NULL || hw->io == NULL || hw->io->wr32 == NULL) {
		return;
	}
	exynos_sysmmu_hw_wr32(hw, exynos_sysmmu_vm_off(hw) + EXYNOS_SYSMMU_FLUSHTLB,
	    EXYNOS_SYSMMU_FLUSH_ALL_CMD);
}

static inline void
exynos_sysmmu_hw_tlb_flush_range(const struct exynos_sysmmu_hw *hw, uint64_t iova, uint64_t len)
{
	if (hw == NULL || hw->io == NULL || hw->io->wr32 == NULL || len == 0ULL) {
		return;
	}
	/*
	 * SysMMU v8 VCR (CAPA1_VCR_ENABLED) uses a different VM0 range-invalidate
	 * register layout (0x8018 trigger, not 0x8028); writing 0x8028 raises an
	 * ARM64 SError on GS201 sysmmu@1C100000. Use VM0 ALL_INV (0x8010), which
	 * is single-write and hardware-verified on GS201.
	 */
	if (hw->has_vcr) {
		exynos_sysmmu_hw_tlb_flush_all(hw);
		return;
	}
	if (len <= EXYNOS_SYSMMU_PAGE_SIZE) {
		exynos_sysmmu_hw_wr32(hw, EXYNOS_SYSMMU_FLUSH_ENTRY,
		    (uint32_t)(iova & ~EXYNOS_SYSMMU_PAGE_MASK));
		return;
	}
	uint64_t start = iova & ~EXYNOS_SYSMMU_PAGE_MASK;
	uint64_t end = (iova + len - 1ULL) & ~EXYNOS_SYSMMU_PAGE_MASK;
	exynos_sysmmu_hw_wr32(hw, EXYNOS_SYSMMU_FLUSH_RANGE_START, (uint32_t)start);
	exynos_sysmmu_hw_wr32(hw, EXYNOS_SYSMMU_FLUSH_RANGE_END, (uint32_t)end);
	exynos_sysmmu_hw_wr32(hw, EXYNOS_SYSMMU_FLUSH_RANGE, EXYNOS_SYSMMU_FLUSH_ALL_CMD);
}

/*
 * Program PT_BASE_PPN + CFG (QoS) and switch SysMMU from bypass into active
 * translation mode with fault interrupts enabled.
 */
static inline int
exynos_sysmmu_hw_enable(const struct exynos_sysmmu_hw *hw, uint64_t flpd_pa)
{
	if (hw == NULL || hw->io == NULL || hw->io->rd32 == NULL || hw->io->wr32 == NULL) {
		return EINVAL;
	}
	uint32_t ppn = 0u;
	if (!exynos_sysmmu_pt_base_ppn(flpd_pa, &ppn)) {
		return EINVAL;
	}

	if (hw->has_vcr) {
		uint32_t vm = exynos_sysmmu_vm_off(hw);
		uint32_t cfg = 0u;
		if (hw->info.has_qos) {
			cfg = EXYNOS_SYSMMU_CFG_QOS_OVERRIDE |
			      ((hw->info.qos & 0xFu) << EXYNOS_SYSMMU_CFG_QOS_SHIFT);
		}
		exynos_sysmmu_hw_wr32(hw, vm + EXYNOS_SYSMMU_CTRL, EXYNOS_SYSMMU_CTRL_DISABLE);
		exynos_sysmmu_hw_wr32(hw, EXYNOS_SYSMMU_INT_CLEAR, 0xFFFFFFFFu);
		exynos_sysmmu_hw_wr32(hw, EXYNOS_SYSMMU_CFG, cfg);
		exynos_sysmmu_hw_wr32(hw, EXYNOS_SYSMMU_CTRL,
		    EXYNOS_SYSMMU_CTRL_ENABLE | EXYNOS_SYSMMU_CTRL_INT_ENABLE);
		exynos_sysmmu_hw_wr32(hw, vm + EXYNOS_SYSMMU_PT_BASE_PPN, ppn);
		exynos_sysmmu_hw_wr32(hw, vm + EXYNOS_SYSMMU_FLUSHTLB, EXYNOS_SYSMMU_FLUSH_ALL_CMD);
		exynos_sysmmu_hw_wr32(hw, vm + EXYNOS_SYSMMU_CTRL, EXYNOS_SYSMMU_CTRL_ENABLE);
		exynos_sysmmu_hw_wr32(hw, vm + EXYNOS_SYSMMU_FLUSHTLB, EXYNOS_SYSMMU_FLUSH_ALL_CMD);
		return 0;
	}

	/* Block incoming bus transactions while reprogramming PT_BASE_PPN */
	uint32_t ctrl = exynos_sysmmu_hw_rd32(hw, EXYNOS_SYSMMU_CTRL);
	exynos_sysmmu_hw_wr32(hw, EXYNOS_SYSMMU_CTRL, ctrl | EXYNOS_SYSMMU_CTRL_BLOCK);
	(void)exynos_sysmmu_hw_wait_idle(hw);

	uint32_t cfg = exynos_sysmmu_hw_rd32(hw, EXYNOS_SYSMMU_CFG);
	cfg |= EXYNOS_SYSMMU_CFG_FLPDCACHE;
	if (hw->info.has_qos) {
		cfg = (cfg & ~EXYNOS_SYSMMU_CFG_QOS_MASK) |
		      EXYNOS_SYSMMU_CFG_QOS_OVERRIDE |
		      ((hw->info.qos & 0xFu) << EXYNOS_SYSMMU_CFG_QOS_SHIFT);
	}
	exynos_sysmmu_hw_wr32(hw, EXYNOS_SYSMMU_CFG, cfg);
	exynos_sysmmu_hw_wr32(hw, EXYNOS_SYSMMU_PT_BASE_PPN, ppn);
	exynos_sysmmu_hw_wr32(hw, EXYNOS_SYSMMU_INT_CLEAR, EXYNOS_SYSMMU_INT_ALL_FAULTS);
	exynos_sysmmu_hw_tlb_flush_all(hw);

	/* Enable translation + fault interrupts and release block */
	exynos_sysmmu_hw_wr32(hw, EXYNOS_SYSMMU_CTRL,
	    EXYNOS_SYSMMU_CTRL_ENABLE | EXYNOS_SYSMMU_CTRL_INT_ENABLE);
	return 0;
}

/* Switch SysMMU cleanly back to bypass (pass-through) mode. */
static inline int
exynos_sysmmu_hw_disable(const struct exynos_sysmmu_hw *hw)
{
	if (hw == NULL || hw->io == NULL || hw->io->rd32 == NULL || hw->io->wr32 == NULL) {
		return EINVAL;
	}
	if (hw->has_vcr) {
		uint32_t vm = exynos_sysmmu_vm_off(hw);
		exynos_sysmmu_hw_wr32(hw, vm + EXYNOS_SYSMMU_CTRL, EXYNOS_SYSMMU_CTRL_DISABLE);
		exynos_sysmmu_hw_wr32(hw, vm + EXYNOS_SYSMMU_FLUSHTLB, EXYNOS_SYSMMU_FLUSH_ALL_CMD);
		exynos_sysmmu_hw_wr32(hw, EXYNOS_SYSMMU_CTRL, EXYNOS_SYSMMU_CTRL_DISABLE);
		return 0;
	}
	uint32_t ctrl = exynos_sysmmu_hw_rd32(hw, EXYNOS_SYSMMU_CTRL);
	exynos_sysmmu_hw_wr32(hw, EXYNOS_SYSMMU_CTRL, ctrl | EXYNOS_SYSMMU_CTRL_BLOCK);
	(void)exynos_sysmmu_hw_wait_idle(hw);
	exynos_sysmmu_hw_tlb_flush_all(hw);
	exynos_sysmmu_hw_wr32(hw, EXYNOS_SYSMMU_CTRL, EXYNOS_SYSMMU_CTRL_DISABLE);
	return 0;
}

static inline bool
exynos_sysmmu_hw_is_enabled(const struct exynos_sysmmu_hw *hw)
{
	if (hw == NULL || hw->io == NULL || hw->io->rd32 == NULL) {
		return false;
	}
	return (exynos_sysmmu_hw_rd32(hw, EXYNOS_SYSMMU_CTRL) & EXYNOS_SYSMMU_CTRL_ENABLE) != 0u;
}

/*
 * Check and clear pending SysMMU v8 fault status. Returns true if a fault was
 * pending and populates `*out`.
 */
static inline bool
exynos_sysmmu_hw_poll_fault(const struct exynos_sysmmu_hw *hw, struct exynos_sysmmu_fault *out)
{
	if (hw == NULL || hw->io == NULL || hw->io->rd32 == NULL || hw->io->wr32 == NULL) {
		return false;
	}
	uint32_t istat = exynos_sysmmu_hw_rd32(hw, EXYNOS_SYSMMU_INT_STATUS) & EXYNOS_SYSMMU_INT_ALL_FAULTS;
	if (istat == 0u) {
		return false;
	}
	bool aw = (istat & EXYNOS_SYSMMU_INT_AW_MASK) != 0u;
	uint32_t fva = exynos_sysmmu_hw_rd32(hw, aw ? EXYNOS_SYSMMU_FAULT_AW_VA : EXYNOS_SYSMMU_FAULT_VA);
	uint32_t finfo = exynos_sysmmu_hw_rd32(hw, aw ? EXYNOS_SYSMMU_FAULT_AW_INFO : EXYNOS_SYSMMU_FAULT_INFO);
	if (out != NULL) {
		exynos_sysmmu_decode_fault(istat, fva, finfo, out);
	}
	exynos_sysmmu_hw_wr32(hw, EXYNOS_SYSMMU_INT_CLEAR, istat);
	return true;
}

#ifdef __cplusplus
}
#endif

#endif /* !_EXYNOS_SYSMMU_HW_H_ */
