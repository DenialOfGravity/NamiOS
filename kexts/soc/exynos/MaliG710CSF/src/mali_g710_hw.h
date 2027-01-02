/*
 * mali_g710_hw.h — Pure-C dual-compilable register definitions, bitfield
 * decoders, FDT discovery, and PMU-guarded hardware probe logic for ARM
 * Mali-G710 (Valhall v10 / CSF) GPUs on Google Tensor G2 (GS201) / Exynos
 * SoCs (SYS-78).
 *
 * Hardware register layout & GS201 PMU power-domain facts verified against:
 *   - ARM Mali Valhall / CSF v10 architecture & upstream Linux `panthor`
 *     (`drivers/gpu/drm/panthor/panthor_regs.h`, dual MIT/GPL-2.0)
 *   - Pixel 7 Pro (`cheetah`) live Android 17 DTB (`/mali@28000000`,
 *     `pd-g3d@18061E00`, `pd-embedded_g3d@18062000`, GIC SPIs 0x149/0x14a/0x148)
 *   - GS201 PMU status bit-0 & Mali-G710 GPU_ID/CSF_ID register facts cross-checked
 *     against `hackios-cheetah-27.2/drivers/board/lynx_mali.c` (reference only).
 *
 * Dual-compiles in portable XNU kexts (C11), host ASan+UBSan unit tests (C11),
 * and C++20 header checks (zero kernel-private headers, zero heap allocations,
 * zero hardcoded board physical addresses).
 */
#ifndef _MALI_G710_HW_H_
#define _MALI_G710_HW_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "nami_fdt.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * 1. ARM Mali Valhall / CSF v10 Register Map (4 KiB GPU Control Page)
 * ========================================================================== */

#define MALI_GPU_CTRL_PAGE_SIZE              0x1000u

/* GPU identification & architecture feature registers */
#define MALI_REG_GPU_ID                      0x000u
#define MALI_REG_L2_FEATURES                 0x004u
#define MALI_REG_CORE_FEATURES               0x008u
#define MALI_REG_TILER_FEATURES              0x00Cu
#define MALI_REG_MEM_FEATURES                0x010u
#define MALI_REG_MMU_FEATURES                0x014u
#define MALI_REG_AS_PRESENT                  0x018u
#define MALI_REG_JS_PRESENT                  0x01Cu /* Pre-CSF JM alias */
#define MALI_REG_CSF_ID                      0x01Cu /* Valhall v10+ CSF ID */

/* GPU interrupt, command, status & fault registers */
#define MALI_REG_GPU_IRQ_RAWSTAT             0x020u
#define MALI_REG_GPU_IRQ_CLEAR               0x024u
#define MALI_REG_GPU_IRQ_MASK                0x028u
#define MALI_REG_GPU_IRQ_STATUS              0x02Cu
#define MALI_REG_GPU_COMMAND                 0x030u
#define MALI_REG_GPU_STATUS                  0x034u
#define MALI_REG_GPU_FAULTSTATUS             0x03Cu
#define MALI_REG_GPU_FAULTADDRESS_LO         0x040u
#define MALI_REG_GPU_FAULTADDRESS_HI         0x044u
#define MALI_REG_L2_CONFIG                   0x048u

/* Counters & thread/workgroup feature registers */
#define MALI_REG_CYCLE_COUNT_LO              0x090u
#define MALI_REG_CYCLE_COUNT_HI              0x094u
#define MALI_REG_TIMESTAMP_LO                0x098u
#define MALI_REG_TIMESTAMP_HI                0x09Cu
#define MALI_REG_THREAD_MAX_THREADS          0x0A0u
#define MALI_REG_THREAD_MAX_WORKGROUP_SIZE   0x0A4u
#define MALI_REG_THREAD_MAX_BARRIER_SIZE     0x0A8u
#define MALI_REG_THREAD_FEATURES             0x0ACu

/* Core present & power-ready 64-bit bitmasks (LO/HI pairs) */
#define MALI_REG_SHADER_PRESENT_LO           0x100u
#define MALI_REG_SHADER_PRESENT_HI           0x104u
#define MALI_REG_TILER_PRESENT_LO            0x110u
#define MALI_REG_TILER_PRESENT_HI            0x114u
#define MALI_REG_L2_PRESENT_LO               0x120u
#define MALI_REG_L2_PRESENT_HI               0x124u
#define MALI_REG_SHADER_READY_LO             0x140u
#define MALI_REG_SHADER_READY_HI             0x144u
#define MALI_REG_TILER_READY_LO              0x150u
#define MALI_REG_TILER_READY_HI              0x154u
#define MALI_REG_L2_READY_LO                 0x160u
#define MALI_REG_L2_READY_HI                 0x164u

/* Coherency & CSF MCU control/status registers */
#define MALI_REG_COHERENCY_FEATURES          0x300u
#define MALI_REG_COHERENCY_ENABLE            0x304u
#define MALI_REG_MCU_CONTROL                 0x700u
#define MALI_REG_MCU_STATUS                  0x704u

/* GPU_IRQ_* bits */
#define MALI_GPU_IRQ_FAULT                   (1u << 0)
#define MALI_GPU_IRQ_FAULT_MULTIPLE          (1u << 1)
#define MALI_GPU_IRQ_RESET_COMPLETED         (1u << 8)
#define MALI_GPU_IRQ_POWER_CHANGED_SINGLE    (1u << 9)
#define MALI_GPU_IRQ_POWER_CHANGED_ALL       (1u << 10)
#define MALI_GPU_IRQ_CLEAN_CACHES_COMPLETED  (1u << 17)
#define MALI_GPU_IRQ_DOORBELL_MIRROR         (1u << 18)
#define MALI_GPU_IRQ_MCU_STATUS_CHANGED      (1u << 19)

/* GPU_COMMAND encodings (CSF v10) */
#define MALI_GPU_CMD_NOP                     0x000u
#define MALI_GPU_CMD_SOFT_RESET              0x101u
#define MALI_GPU_CMD_HARD_RESET              0x201u

/* GPU_STATUS bits */
#define MALI_GPU_STATUS_ACTIVE               (1u << 0)
#define MALI_GPU_STATUS_PWR_ACTIVE           (1u << 1)
#define MALI_GPU_STATUS_PAGE_FAULT           (1u << 2)
#define MALI_GPU_STATUS_PRFCNT_ACTIVE        (1u << 3)
#define MALI_GPU_STATUS_PROTECTED_ACTIVE     (1u << 4)
#define MALI_GPU_STATUS_PROTECTED_READY      (1u << 5)

/* MCU_STATUS values */
#define MALI_MCU_STATUS_DISABLED             0u
#define MALI_MCU_STATUS_ENABLED              1u
#define MALI_MCU_STATUS_HALT                 2u
#define MALI_MCU_STATUS_FATAL                3u

/* Exynos PMU local power-domain register block layout (relative to pd-* reg base) */
#define MALI_EXYNOS_PD_CONFIG_OFF            0x00u
#define MALI_EXYNOS_PD_STATUS_OFF            0x04u
#define MALI_EXYNOS_PD_DEFAULT_PWR_MASK      0x01u

/* ==========================================================================
 * 2. Bitfield & Hardware Feature Decoders
 * ========================================================================== */

static inline uint32_t
mali_g710_popcount32(uint32_t v)
{
	uint32_t c = 0u;
	while (v != 0u) {
		v &= (v - 1u);
		c++;
	}
	return c;
}

static inline uint32_t
mali_g710_popcount64(uint64_t v)
{
	return mali_g710_popcount32((uint32_t)v) + mali_g710_popcount32((uint32_t)(v >> 32));
}

struct mali_g710_gpu_id {
	uint32_t raw;
	uint8_t  arch_major;     /* bits [31:28] (10 = Valhall 3rd gen / G710) */
	uint8_t  arch_minor;     /* bits [27:24] (8 = Odin / G710) */
	uint8_t  arch_rev;       /* bits [23:20] */
	uint8_t  product_major;  /* bits [19:16] (2 = Mali-G710, 7 = Mali-G610) */
	uint16_t product_id;     /* bits [31:16] (e.g. 0xA862 on GS201 Mali-G710) */
	uint8_t  version_major;  /* bits [15:12] (rX) */
	uint8_t  version_minor;  /* bits [11:4]  (pY) */
	uint8_t  version_status; /* bits [3:0] */
	bool     is_csf;         /* arch_major >= 10 && arch_major < 15 */
};

static inline void
mali_g710_decode_gpu_id(uint32_t raw, struct mali_g710_gpu_id *out)
{
	if (out == NULL) {
		return;
	}
	out->raw            = raw;
	out->arch_major     = (uint8_t)((raw >> 28) & 0x0Fu);
	out->arch_minor     = (uint8_t)((raw >> 24) & 0x0Fu);
	out->arch_rev       = (uint8_t)((raw >> 20) & 0x0Fu);
	out->product_major  = (uint8_t)((raw >> 16) & 0x0Fu);
	out->product_id     = (uint16_t)((raw >> 16) & 0xFFFFu);
	out->version_major  = (uint8_t)((raw >> 12) & 0x0Fu);
	out->version_minor  = (uint8_t)((raw >> 4) & 0xFFu);
	out->version_status = (uint8_t)(raw & 0x0Fu);
	out->is_csf         = (out->arch_major >= 10u && out->arch_major < 15u);
}

static inline const char *
mali_g710_product_name(const struct mali_g710_gpu_id *id)
{
	if (id == NULL || id->raw == 0u || id->raw == 0xFFFFFFFFu) {
		return "Mali-Unknown";
	}
	if (id->arch_major == 10u) {
		if (id->arch_minor == 8u) {
			if (id->product_major == 2u) {
				return "Mali-G710";
			}
			if (id->product_major == 7u) {
				return "Mali-G610";
			}
		} else if (id->arch_minor == 10u) {
			if (id->product_major == 4u) {
				return "Mali-G510";
			}
			if (id->product_major == 3u) {
				return "Mali-G310";
			}
		}
		return "Mali-Valhall-v10";
	}
	if (id->arch_major == 11u && id->arch_minor == 8u) {
		if (id->product_major == 2u) {
			return "Mali-G715";
		}
		if (id->product_major == 7u) {
			return "Mali-G615";
		}
	}
	if (id->arch_major == 12u && id->arch_minor == 8u) {
		return "Mali-G720";
	}
	if (id->arch_major >= 10u) {
		return "Mali-Valhall";
	}
	return "Mali-Legacy";
}

struct mali_g710_csf_id {
	uint32_t raw;
	uint8_t  csh_major; /* bits [31:26] */
	uint8_t  csh_minor; /* bits [25:20] */
	uint8_t  csh_rev;   /* bits [19:16] */
	uint8_t  mcu_major; /* bits [15:10] */
	uint8_t  mcu_minor; /* bits [9:4] */
	uint8_t  mcu_rev;   /* bits [3:0] */
};

static inline void
mali_g710_decode_csf_id(uint32_t raw, struct mali_g710_csf_id *out)
{
	if (out == NULL) {
		return;
	}
	out->raw       = raw;
	out->csh_major = (uint8_t)((raw >> 26) & 0x3Fu);
	out->csh_minor = (uint8_t)((raw >> 20) & 0x3Fu);
	out->csh_rev   = (uint8_t)((raw >> 16) & 0x0Fu);
	out->mcu_major = (uint8_t)((raw >> 10) & 0x3Fu);
	out->mcu_minor = (uint8_t)((raw >> 4) & 0x3Fu);
	out->mcu_rev   = (uint8_t)(raw & 0x0Fu);
}

struct mali_g710_l2_info {
	uint32_t raw;
	uint32_t line_size_bytes;
	uint32_t associativity;
	uint32_t slice_size_bytes;
	uint32_t bus_width_bits;
	uint32_t slice_count;
	uint64_t total_size_bytes;
};

static inline void
mali_g710_decode_l2_features(uint32_t l2_features, uint64_t l2_present,
    uint32_t mem_features, struct mali_g710_l2_info *out)
{
	if (out == NULL) {
		return;
	}
	memset(out, 0, sizeof(*out));
	out->raw = l2_features;

	uint32_t line_log2  = l2_features & 0xFFu;
	uint32_t assoc_log2 = (l2_features >> 8) & 0xFFu;
	uint32_t size_log2  = (l2_features >> 16) & 0xFFu;
	uint32_t bus_log2   = (l2_features >> 24) & 0xFFu;

	if (line_log2 <= 16u) {
		out->line_size_bytes = 1u << line_log2;
	}
	if (assoc_log2 <= 16u) {
		out->associativity = 1u << assoc_log2;
	}
	if (size_log2 >= 10u && size_log2 <= 30u) {
		out->slice_size_bytes = 1u << size_log2;
	}
	if (bus_log2 <= 16u) {
		out->bus_width_bits = 1u << bus_log2;
	}

	uint32_t slices = mali_g710_popcount64(l2_present);
	if (slices == 0u && mem_features != 0u) {
		slices = ((mem_features >> 8) & 0x0Fu) + 1u;
	}
	out->slice_count      = slices;
	out->total_size_bytes = (uint64_t)out->slice_size_bytes * (uint64_t)slices;
}

struct mali_g710_mmu_info {
	uint32_t raw;
	uint8_t  va_bits;
	uint8_t  pa_bits;
	uint32_t as_present;
	uint32_t as_count;
};

static inline void
mali_g710_decode_mmu(uint32_t mmu_features, uint32_t as_present,
    struct mali_g710_mmu_info *out)
{
	if (out == NULL) {
		return;
	}
	out->raw        = mmu_features;
	out->va_bits    = (uint8_t)(mmu_features & 0xFFu);
	out->pa_bits    = (uint8_t)((mmu_features >> 8) & 0xFFu);
	out->as_present = as_present;
	out->as_count   = mali_g710_popcount32(as_present);
}

struct mali_g710_tiler_info {
	uint32_t raw;
	uint32_t max_bin_size_bytes;
	uint32_t max_active_levels;
};

static inline void
mali_g710_decode_tiler_features(uint32_t raw, struct mali_g710_tiler_info *out)
{
	if (out == NULL) {
		return;
	}
	memset(out, 0, sizeof(*out));
	out->raw = raw;
	uint32_t bin_log2 = raw & 0x3Fu;
	if (bin_log2 <= 30u) {
		out->max_bin_size_bytes = 1u << bin_log2;
	}
	out->max_active_levels = (raw >> 8) & 0x0Fu;
}

struct mali_g710_thread_info {
	uint32_t raw;
	uint16_t max_registers;
	uint8_t  max_task_queue;
	uint8_t  max_tg_split;
	uint8_t  impl_tech;
	uint32_t max_threads;
	uint32_t max_workgroup_size;
	uint32_t max_barrier_size;
};

static inline void
mali_g710_decode_thread_features(uint32_t raw, uint32_t max_threads,
    uint32_t max_wg, uint32_t max_barrier, struct mali_g710_thread_info *out)
{
	if (out == NULL) {
		return;
	}
	out->raw                = raw;
	out->max_registers      = (uint16_t)(raw & 0xFFFFu);
	out->max_task_queue     = (uint8_t)((raw >> 16) & 0xFFu);
	out->max_tg_split       = (uint8_t)((raw >> 24) & 0x3Fu);
	out->impl_tech          = (uint8_t)((raw >> 30) & 0x03u);
	out->max_threads        = max_threads;
	out->max_workgroup_size = max_wg;
	out->max_barrier_size   = max_barrier;
}

/* ==========================================================================
 * 3. Dynamic FDT Discovery (Zero Hardcoded Board Addresses)
 * ========================================================================== */

#define MALI_G710_COMPAT_MAX 48u

struct mali_g710_fdt_info {
	bool     found;
	uint64_t gpu_pa;
	uint64_t gpu_size;

	/* GIC INTIDs (SPI + 32); 0 if absent in FDT */
	uint32_t irq_job;
	uint32_t irq_mmu;
	uint32_t irq_gpu;

	/* Exynos PMU power-domain safety gate (discovered dynamically from FDT) */
	bool     pd_required;
	bool     has_pd_g3d;
	uint64_t pd_g3d_pa;
	uint64_t pd_g3d_size;
	bool     has_pd_emb_g3d;
	uint64_t pd_emb_g3d_pa;
	uint64_t pd_emb_g3d_size;
	uint32_t pmu_status_reg_off; /* optional DT `gpu_pmu_status_reg_offset` */
	uint32_t pmu_pwr_mask;       /* DT `gpu_pmu_status_local_pwr_mask` (default 1) */

	/* Optional GS201 DVFS / clock metadata from DT */
	uint32_t gpu0_cmu_cal_id;
	uint32_t gpu1_cmu_cal_id;
	uint32_t dvfs_max_freq_khz;
	uint32_t dvfs_min_freq_khz;

	char     compat[MALI_G710_COMPAT_MAX];
};

static inline void
mali_g710_copy_str(char *dst, size_t cap, const char *src)
{
	if (dst == NULL || cap == 0u) {
		return;
	}
	if (src == NULL) {
		dst[0] = '\0';
		return;
	}
	size_t i = 0u;
	while (i + 1u < cap && src[i] != '\0') {
		dst[i] = src[i];
		i++;
	}
	dst[i] = '\0';
}

static inline bool
mali_g710_name_has_prefix_ci(const char *s, const char *prefix)
{
	if (s == NULL || prefix == NULL) {
		return false;
	}
	while (*prefix != '\0') {
		char a = *s++;
		char b = *prefix++;
		if (a >= 'A' && a <= 'Z') {
			a = (char)(a - 'A' + 'a');
		}
		if (b >= 'A' && b <= 'Z') {
			b = (char)(b - 'A' + 'a');
		}
		if (a != b) {
			return false;
		}
	}
	return true;
}

static inline void
mali_g710_record_pd_node(nami_fdt_node_t pd_node, const char *pd_name,
    struct mali_g710_fdt_info *out)
{
	if (pd_node == NAMI_FDT_NODE_INVALID || out == NULL) {
		return;
	}
	uint64_t pa = 0u, sz = 0u;
	if (!nami_fdt_get_reg(pd_node, 0u, &pa, &sz) || pa == 0u) {
		return;
	}
	if (sz < 0x08u) {
		sz = 0x20u;
	}

	const char *node_name = nami_fdt_node_name(pd_node);
	bool is_emb = false;
	bool is_top = false;

	if (pd_name != NULL && strcmp(pd_name, "cores") == 0) {
		is_emb = true;
	} else if (pd_name != NULL && strcmp(pd_name, "top") == 0) {
		is_top = true;
	} else if (node_name != NULL && mali_g710_name_has_prefix_ci(node_name, "pd-embedded_g3d")) {
		is_emb = true;
	} else if (node_name != NULL && mali_g710_name_has_prefix_ci(node_name, "pd-g3d")) {
		is_top = true;
	} else if (!out->has_pd_g3d) {
		is_top = true;
	} else if (!out->has_pd_emb_g3d) {
		is_emb = true;
	}

	if (is_emb && !out->has_pd_emb_g3d) {
		out->has_pd_emb_g3d  = true;
		out->pd_emb_g3d_pa   = pa;
		out->pd_emb_g3d_size = sz;
	} else if (is_top && !out->has_pd_g3d) {
		out->has_pd_g3d  = true;
		out->pd_g3d_pa   = pa;
		out->pd_g3d_size = sz;
	}

	/* Follow parent power-domain link (e.g. pd-embedded_g3d -> pd-g3d) if top PD not yet set. */
	if (!out->has_pd_g3d) {
		uint32_t parent_ph = 0u;
		if (nami_fdt_get_u32_index(pd_node, "power-domains", 0u, &parent_ph) && parent_ph != 0u) {
			nami_fdt_node_t parent_pd = nami_fdt_find_phandle(parent_ph);
			if (parent_pd != NAMI_FDT_NODE_INVALID && parent_pd != pd_node) {
				uint64_t ppa = 0u, psz = 0u;
				if (nami_fdt_get_reg(parent_pd, 0u, &ppa, &psz) && ppa != 0u) {
					out->has_pd_g3d  = true;
					out->pd_g3d_pa   = ppa;
					out->pd_g3d_size = (psz >= 0x08u) ? psz : 0x20u;
				}
			}
		}
	}
}

static inline const char *
mali_g710_stringlist_at(nami_fdt_node_t node, const char *prop_name, uint32_t index)
{
	uint32_t len = 0u;
	const char *p = (const char *)nami_fdt_get_prop(node, prop_name, &len);
	if (p == NULL || len == 0u) {
		return NULL;
	}
	uint32_t cur = 0u;
	uint32_t pos = 0u;
	while (pos < len) {
		const char *s = p + pos;
		uint32_t slen = 0u;
		while (pos + slen < len && s[slen] != '\0') {
			slen++;
		}
		if (pos + slen >= len) {
			return NULL;
		}
		if (cur == index) {
			return s;
		}
		cur++;
		pos += slen + 1u;
	}
	return NULL;
}

static inline bool
mali_g710_get_irq_any(nami_fdt_node_t node, const char *n0, const char *n1,
    const char *n2, uint32_t fallback_idx, uint32_t *out_intid)
{
	if (out_intid == NULL) {
		return false;
	}
	if (n0 != NULL && nami_fdt_get_irq_by_name(node, n0, out_intid)) {
		return true;
	}
	if (n1 != NULL && nami_fdt_get_irq_by_name(node, n1, out_intid)) {
		return true;
	}
	if (n2 != NULL && nami_fdt_get_irq_by_name(node, n2, out_intid)) {
		return true;
	}
	return nami_fdt_get_irq(node, fallback_idx, out_intid);
}

/*
 * Discover a Mali Valhall / CSF GPU node from live FDT.
 * Matches `arm,mali-valhall-csf`, `arm,mali-g710`, or `arm,malit6xx`.
 * Returns true if a valid enabled Mali node with MMIO `reg` was found.
 */
static inline bool
mali_g710_discover_fdt(struct mali_g710_fdt_info *out)
{
	if (out == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	if (!nami_fdt_available()) {
		return false;
	}

	static const char *const k_compats[] = {
		"arm,mali-valhall-csf",
		"arm,mali-g710",
		"arm,malit6xx",
	};

	nami_fdt_node_t gpu_node = NAMI_FDT_NODE_INVALID;
	const char *matched_compat = NULL;

	for (size_t c = 0u; c < sizeof(k_compats) / sizeof(k_compats[0]); c++) {
		nami_fdt_node_t n = NAMI_FDT_NODE_INVALID;
		while ((n = nami_fdt_find_compatible(n, k_compats[c])) != NAMI_FDT_NODE_INVALID) {
			if (!nami_fdt_node_enabled(n)) {
				continue;
			}
			uint64_t pa = 0u, sz = 0u;
			if (nami_fdt_get_reg(n, 0u, &pa, &sz) && pa != 0u &&
			    sz >= MALI_GPU_CTRL_PAGE_SIZE) {
				gpu_node       = n;
				matched_compat = k_compats[c];
				out->gpu_pa    = pa;
				out->gpu_size  = sz;
				break;
			}
		}
		if (gpu_node != NAMI_FDT_NODE_INVALID) {
			break;
		}
	}

	if (gpu_node == NAMI_FDT_NODE_INVALID) {
		return false;
	}

	out->found = true;
	mali_g710_copy_str(out->compat, sizeof(out->compat), matched_compat);

	/* Discover the 3 GIC SPI INTIDs (JOB, MMU, GPU). */
	(void)mali_g710_get_irq_any(gpu_node, "JOB", "gpu_job", "job", 0u, &out->irq_job);
	(void)mali_g710_get_irq_any(gpu_node, "MMU", "gpu_mmu", "mmu", 1u, &out->irq_mmu);
	(void)mali_g710_get_irq_any(gpu_node, "GPU", "gpu_gpu", "gpu", 2u, &out->irq_gpu);

	/* Optional Exynos PMU / DVFS metadata properties. */
	out->pmu_pwr_mask = MALI_EXYNOS_PD_DEFAULT_PWR_MASK;
	uint32_t mask_v = 0u;
	if (nami_fdt_get_u32(gpu_node, "gpu_pmu_status_local_pwr_mask", &mask_v) && mask_v != 0u) {
		out->pmu_pwr_mask = mask_v;
		out->pd_required  = true;
	}
	if (nami_fdt_get_u32(gpu_node, "gpu_pmu_status_reg_offset", &out->pmu_status_reg_off)) {
		out->pd_required = true;
	}
	const char *genpd_name = nami_fdt_get_string(gpu_node, "g3d_genpd_name");
	if (genpd_name != NULL && genpd_name[0] != '\0') {
		out->pd_required = true;
	}
	(void)nami_fdt_get_u32(gpu_node, "gpu0_cmu_cal_id", &out->gpu0_cmu_cal_id);
	(void)nami_fdt_get_u32(gpu_node, "gpu1_cmu_cal_id", &out->gpu1_cmu_cal_id);
	(void)nami_fdt_get_u32(gpu_node, "gpu_dvfs_max_freq", &out->dvfs_max_freq_khz);
	(void)nami_fdt_get_u32(gpu_node, "gpu_dvfs_min_freq", &out->dvfs_min_freq_khz);

	/* Resolve `power-domains` phandle list respecting each provider's `#power-domain-cells`. */
	uint32_t ncells = nami_fdt_u32_count(gpu_node, "power-domains");
	if (ncells > 0u) {
		out->pd_required = true;
		uint32_t idx = 0u;
		uint32_t pd_idx = 0u;
		while (idx < ncells && pd_idx < 8u) {
			uint32_t ph = 0u;
			if (!nami_fdt_get_u32_index(gpu_node, "power-domains", idx, &ph)) {
				break;
			}
			idx++;
			nami_fdt_node_t pd_node = (ph != 0u) ? nami_fdt_find_phandle(ph) : NAMI_FDT_NODE_INVALID;
			uint32_t arg_cells = 0u;
			if (pd_node != NAMI_FDT_NODE_INVALID) {
				(void)nami_fdt_get_u32(pd_node, "#power-domain-cells", &arg_cells);
				if (arg_cells > 4u) {
					arg_cells = 0u;
				}
				const char *pname = mali_g710_stringlist_at(gpu_node, "power-domain-names", pd_idx);
				if (nami_fdt_node_enabled(pd_node)) {
					mali_g710_record_pd_node(pd_node, pname, out);
				}
			}
			idx += arg_cells;
			pd_idx++;
		}
	}

	/* Fallback lookup by Exynos PD node names when DT marks G3D PD required. */
	if (out->pd_required && !out->has_pd_g3d) {
		nami_fdt_node_t pd_top = nami_fdt_find_by_name_prefix(NAMI_FDT_NODE_INVALID, "pd-g3d");
		if (pd_top != NAMI_FDT_NODE_INVALID && nami_fdt_node_enabled(pd_top)) {
			mali_g710_record_pd_node(pd_top, "top", out);
		}
	}
	if (out->pd_required && !out->has_pd_emb_g3d) {
		const char *want_emb = (genpd_name != NULL && genpd_name[0] != '\0')
		    ? genpd_name : "pd-embedded_g3d";
		nami_fdt_node_t pd_emb = nami_fdt_find_by_name_prefix(NAMI_FDT_NODE_INVALID, want_emb);
		if (pd_emb != NAMI_FDT_NODE_INVALID && nami_fdt_node_enabled(pd_emb)) {
			mali_g710_record_pd_node(pd_emb, "cores", out);
		}
	}

	return true;
}

/* ==========================================================================
 * 4. PMU-Guarded Read-Only Hardware Probe (Mockable for Host Unit Tests)
 * ========================================================================== */

enum mali_g710_io_space {
	MALI_G710_SPACE_PD_G3D = 0u,
	MALI_G710_SPACE_PD_EMB = 1u,
	MALI_G710_SPACE_GPU    = 2u,
};

struct mali_g710_io_ops {
	uint32_t (*rd32)(void *ctx, uint32_t space, uint32_t off);
};

enum mali_g710_probe_state {
	MALI_G710_STATE_ABSENT     = 0u,
	MALI_G710_STATE_DISABLED   = 1u,
	MALI_G710_STATE_PD_OFF     = 2u,
	MALI_G710_STATE_PD_UNKNOWN = 3u,
	MALI_G710_STATE_MAP_FAILED = 4u,
	MALI_G710_STATE_PROBED     = 5u,
	MALI_G710_STATE_BAD_ID     = 6u,
};

static inline const char *
mali_g710_state_name(enum mali_g710_probe_state st)
{
	switch (st) {
	case MALI_G710_STATE_ABSENT:     return "absent";
	case MALI_G710_STATE_DISABLED:   return "disabled";
	case MALI_G710_STATE_PD_OFF:     return "pd_off";
	case MALI_G710_STATE_PD_UNKNOWN: return "pd_unknown";
	case MALI_G710_STATE_MAP_FAILED: return "map_failed";
	case MALI_G710_STATE_PROBED:     return "probed";
	case MALI_G710_STATE_BAD_ID:     return "bad_id";
	default:                         return "unknown";
	}
}

struct mali_g710_hw_probe {
	enum mali_g710_probe_state state;

	/* Power-domain status (read BEFORE any GPU MMIO access) */
	uint32_t pd_g3d_status;
	uint32_t pd_emb_status;
	bool     pd_g3d_on;
	bool     pd_emb_on;

	/* Raw 32-bit GPU control registers */
	uint32_t gpu_id;
	uint32_t csf_id;
	uint32_t l2_features;
	uint32_t core_features;
	uint32_t tiler_features;
	uint32_t mem_features;
	uint32_t mmu_features;
	uint32_t as_present;
	uint32_t thread_features;
	uint32_t thread_max_threads;
	uint32_t thread_max_workgroup;
	uint32_t thread_max_barrier;
	uint32_t gpu_status;
	uint32_t gpu_irq_rawstat;
	uint32_t gpu_irq_mask;
	uint32_t gpu_irq_status;
	uint32_t coherency_features;
	uint32_t coherency_enable;
	uint32_t mcu_status;

	/* Raw 64-bit core present/ready bitmasks */
	uint64_t shader_present;
	uint64_t tiler_present;
	uint64_t l2_present;
	uint64_t shader_ready;
	uint64_t tiler_ready;
	uint64_t l2_ready;

	/* Decoded feature structures */
	struct mali_g710_gpu_id      id;
	struct mali_g710_csf_id      csf;
	struct mali_g710_l2_info     l2;
	struct mali_g710_mmu_info    mmu;
	struct mali_g710_tiler_info  tiler;
	struct mali_g710_thread_info thread;

	uint32_t shader_core_count;
	uint32_t tiler_core_count;
	uint32_t l2_slice_count;
};

static inline uint64_t
mali_g710_rd64(const struct mali_g710_io_ops *io, void *ctx, uint32_t off_lo)
{
	uint32_t lo = io->rd32(ctx, MALI_G710_SPACE_GPU, off_lo);
	uint32_t hi = io->rd32(ctx, MALI_G710_SPACE_GPU, off_lo + 4u);
	return ((uint64_t)hi << 32) | (uint64_t)lo;
}

/*
 * Step 1 (CRITICAL AXI SAFETY): Check Exynos G3D power domains (`pd-g3d` +0x04
 * and `pd-embedded_g3d` +0x04) BEFORE mapping or reading ANY GPU MMIO register.
 *
 * Returns true ONLY when it is safe to access GPU MMIO. If either PD is off or
 * required PDs are missing, sets `out->state` to PD_OFF / PD_UNKNOWN and
 * returns false without issuing a single read to MALI_G710_SPACE_GPU.
 */
static inline bool
mali_g710_check_power_domains(const struct mali_g710_io_ops *io, void *ctx,
    const struct mali_g710_fdt_info *fdt, struct mali_g710_hw_probe *out)
{
	if (io == NULL || io->rd32 == NULL || fdt == NULL || out == NULL || !fdt->found) {
		return false;
	}

	uint32_t pwr_mask = fdt->pmu_pwr_mask ? fdt->pmu_pwr_mask : MALI_EXYNOS_PD_DEFAULT_PWR_MASK;

	if (fdt->pd_required && !fdt->has_pd_g3d && !fdt->has_pd_emb_g3d) {
		out->pd_g3d_status = 0u;
		out->pd_emb_status = 0u;
		out->pd_g3d_on     = false;
		out->pd_emb_on     = false;
		out->state         = MALI_G710_STATE_PD_UNKNOWN;
		return false;
	}

	if (fdt->has_pd_g3d) {
		out->pd_g3d_status = io->rd32(ctx, MALI_G710_SPACE_PD_G3D, MALI_EXYNOS_PD_STATUS_OFF);
		out->pd_g3d_on     = ((out->pd_g3d_status & pwr_mask) == pwr_mask);
	} else {
		out->pd_g3d_status = 0u;
		out->pd_g3d_on     = !fdt->pd_required;
	}

	if (fdt->has_pd_emb_g3d) {
		out->pd_emb_status = io->rd32(ctx, MALI_G710_SPACE_PD_EMB, MALI_EXYNOS_PD_STATUS_OFF);
		out->pd_emb_on     = ((out->pd_emb_status & pwr_mask) == pwr_mask);
	} else {
		out->pd_emb_status = 0u;
		out->pd_emb_on     = !fdt->pd_required;
	}

	if ((fdt->has_pd_g3d && !out->pd_g3d_on) || (fdt->has_pd_emb_g3d && !out->pd_emb_on)) {
		out->state = MALI_G710_STATE_PD_OFF;
		return false;
	}
	if (fdt->pd_required && (!out->pd_g3d_on || !out->pd_emb_on)) {
		out->state = MALI_G710_STATE_PD_UNKNOWN;
		return false;
	}
	return true;
}

/*
 * Step 2: Read-only GPU identification & feature register probe.
 * Caller MUST have already verified `mali_g710_check_power_domains()` returned true
 * (or call `mali_g710_probe_hw()` which enforces the PD gate unconditionally).
 */
static inline bool
mali_g710_probe_gpu_regs(const struct mali_g710_io_ops *io, void *ctx,
    struct mali_g710_hw_probe *out)
{
	if (io == NULL || io->rd32 == NULL || out == NULL) {
		return false;
	}

	uint32_t gpu_id = io->rd32(ctx, MALI_G710_SPACE_GPU, MALI_REG_GPU_ID);
	out->gpu_id = gpu_id;
	mali_g710_decode_gpu_id(gpu_id, &out->id);

	if (gpu_id == 0u || gpu_id == 0xFFFFFFFFu) {
		out->state = MALI_G710_STATE_BAD_ID;
		return false;
	}

	out->l2_features          = io->rd32(ctx, MALI_G710_SPACE_GPU, MALI_REG_L2_FEATURES);
	out->core_features        = io->rd32(ctx, MALI_G710_SPACE_GPU, MALI_REG_CORE_FEATURES);
	out->tiler_features       = io->rd32(ctx, MALI_G710_SPACE_GPU, MALI_REG_TILER_FEATURES);
	out->mem_features         = io->rd32(ctx, MALI_G710_SPACE_GPU, MALI_REG_MEM_FEATURES);
	out->mmu_features         = io->rd32(ctx, MALI_G710_SPACE_GPU, MALI_REG_MMU_FEATURES);
	out->as_present           = io->rd32(ctx, MALI_G710_SPACE_GPU, MALI_REG_AS_PRESENT);
	out->csf_id               = io->rd32(ctx, MALI_G710_SPACE_GPU, MALI_REG_CSF_ID);

	out->gpu_irq_rawstat      = io->rd32(ctx, MALI_G710_SPACE_GPU, MALI_REG_GPU_IRQ_RAWSTAT);
	out->gpu_irq_mask         = io->rd32(ctx, MALI_G710_SPACE_GPU, MALI_REG_GPU_IRQ_MASK);
	out->gpu_irq_status       = io->rd32(ctx, MALI_G710_SPACE_GPU, MALI_REG_GPU_IRQ_STATUS);
	out->gpu_status           = io->rd32(ctx, MALI_G710_SPACE_GPU, MALI_REG_GPU_STATUS);

	out->thread_max_threads   = io->rd32(ctx, MALI_G710_SPACE_GPU, MALI_REG_THREAD_MAX_THREADS);
	out->thread_max_workgroup = io->rd32(ctx, MALI_G710_SPACE_GPU, MALI_REG_THREAD_MAX_WORKGROUP_SIZE);
	out->thread_max_barrier   = io->rd32(ctx, MALI_G710_SPACE_GPU, MALI_REG_THREAD_MAX_BARRIER_SIZE);
	out->thread_features      = io->rd32(ctx, MALI_G710_SPACE_GPU, MALI_REG_THREAD_FEATURES);

	out->shader_present       = mali_g710_rd64(io, ctx, MALI_REG_SHADER_PRESENT_LO);
	out->tiler_present        = mali_g710_rd64(io, ctx, MALI_REG_TILER_PRESENT_LO);
	out->l2_present           = mali_g710_rd64(io, ctx, MALI_REG_L2_PRESENT_LO);
	out->shader_ready         = mali_g710_rd64(io, ctx, MALI_REG_SHADER_READY_LO);
	out->tiler_ready          = mali_g710_rd64(io, ctx, MALI_REG_TILER_READY_LO);
	out->l2_ready             = mali_g710_rd64(io, ctx, MALI_REG_L2_READY_LO);

	out->coherency_features   = io->rd32(ctx, MALI_G710_SPACE_GPU, MALI_REG_COHERENCY_FEATURES);
	out->coherency_enable     = io->rd32(ctx, MALI_G710_SPACE_GPU, MALI_REG_COHERENCY_ENABLE);
	out->mcu_status           = io->rd32(ctx, MALI_G710_SPACE_GPU, MALI_REG_MCU_STATUS);

	mali_g710_decode_csf_id(out->csf_id, &out->csf);
	mali_g710_decode_l2_features(out->l2_features, out->l2_present, out->mem_features, &out->l2);
	mali_g710_decode_mmu(out->mmu_features, out->as_present, &out->mmu);
	mali_g710_decode_tiler_features(out->tiler_features, &out->tiler);
	mali_g710_decode_thread_features(out->thread_features, out->thread_max_threads,
	    out->thread_max_workgroup, out->thread_max_barrier, &out->thread);

	out->shader_core_count = mali_g710_popcount64(out->shader_present);
	out->tiler_core_count  = mali_g710_popcount64(out->tiler_present);
	out->l2_slice_count    = out->l2.slice_count;

	out->state = MALI_G710_STATE_PROBED;
	return true;
}

/* Full PMU-guarded probe: checks G3D PDs first and guarantees ZERO GPU MMIO reads if off. */
static inline bool
mali_g710_probe_hw(const struct mali_g710_io_ops *io, void *ctx,
    const struct mali_g710_fdt_info *fdt, struct mali_g710_hw_probe *out)
{
	if (out == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	if (fdt == NULL || !fdt->found) {
		out->state = MALI_G710_STATE_ABSENT;
		return false;
	}
	if (!mali_g710_check_power_domains(io, ctx, fdt, out)) {
		return false;
	}
	return mali_g710_probe_gpu_regs(io, ctx, out);
}

#ifdef __cplusplus
}
#endif

#endif /* !_MALI_G710_HW_H_ */
