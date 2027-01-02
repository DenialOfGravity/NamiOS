/*
 * nami_a7xx.c — Standalone portable Qualcomm Adreno 7xx (SM8450+ / A730/A740/A750)
 * GPU kernel kext foundation (SYS-77 Stage 3A).
 *
 * Pure C, KPI ABI v2 portable class (`depends = ["QcomSoC"]` for RPMh cmd-db BCM
 * lookups via `nami_qcom_soc.h`). Probes live FDT + `"gpu.a7xx"` data profile via
 * `core/nami_profile`, declines cleanly with one log line when absent (zero impact
 * on Pixel 5 / Adreno 6xx!), and when present wires `nami_gpu_caps`,
 * `nami_gpu_accel_ops` (including `get_device_info` + `NAMI_GPU_CAP_COHERENT_DMA`),
 * and `nami_gpu_surface_ops` behind `core/nami_gpu.h`.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <libkern/libkern.h>
#include <pexpert/arm64/nami_board.h>

#include "nami_abi.h"
#include "nami_display.h"
#include "nami_fdt.h"
#include "nami_gpu.h"
#include "nami_kpi.h"
#include "nami_profile.h"
#include "nami_qcom_soc.h"
#include "nami_startup.h"

#include "nami_a7xx_profile.h"
#include "nami_a7xx_hw.h"

#define A7_RING_BYTES           (32u * 1024u)
#define A7_RING_DWORDS          (A7_RING_BYTES / sizeof(uint32_t))
#define A7_WINDOW_BASE_START    0x0000000100000000ull
#define A7_WINDOW_SIZE          0x0000000100000000ull /* 4 GiB per-client sub-window */
#define A7_MAX_WINDOWS          3u                    /* fits within 16 GiB A730/A740 VA */
#define A7_FOURCC_UBWC          0x43574255u           /* 'UBWC' */

struct nami_a7xx_state {
	bool                             ready;
	bool                             hw_inited;
	uint32_t                         chip_id;
	const char                      *chip_src;
	const char                      *prof_owner;
	const struct nami_a7xx_profile  *prof;

	/* Mapped MMIO regions from FDT (unmapped cleanly on teardown) */
	uint64_t                         gpu_pa;
	uint64_t                         gpu_sz;
	vm_offset_t                      gpu_va;
	uint64_t                         cx_pa;
	uint64_t                         cx_sz;
	vm_offset_t                      cx_va;
	uint64_t                         gmu_pa;
	uint64_t                         gmu_sz;
	vm_offset_t                      gmu_va;

	/* Resolved RPMh cmd-db BCM addresses via QcomSoC */
	uint32_t                         bcm_mc_addr;
	uint32_t                         bcm_sh_addr;
	uint32_t                         bcm_cn_addr;
	uint32_t                         bcm_acv_addr;
	uint32_t                         gmu_chipid;
	struct nami_a7xx_hfi_bw_table_msg hfi_bw_table;

	/* BR-only ringbuffer + shared pwrup_reglist backing */
	vm_offset_t                      ring_va;
	uint64_t                         ring_pa;
	struct nami_a7xx_ring            ring;
	vm_offset_t                      pwrup_va;
	uint64_t                         pwrup_pa;
	uint32_t                         pwrup_pairs;

	/* Fence / client window state */
	nami_kpi_mtx_t                   lock;
	uint32_t                         next_fence;
	uint32_t                         done_fence;
	uint32_t                         window_bitmap;
	uint64_t                         recoveries;
	uint64_t                         suspends;

	char                             info_str[256];
	nami_sysctl_oid_t                info_oid;
};

static struct nami_a7xx_state g_a7;

/* ---- Portable MMIO helpers ---- */

static uint32_t
a7_mmio_gpu_rd32(void *ctx, uint32_t reg_dw)
{
	const struct nami_a7xx_state *s = (const struct nami_a7xx_state *)ctx;
	uint64_t off = (uint64_t)reg_dw << 2;
	if (s == NULL || s->gpu_va == 0 || off + 4u > s->gpu_sz) {
		return 0u;
	}
	uint32_t v = *(volatile uint32_t *)(s->gpu_va + (vm_offset_t)off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

static void
a7_mmio_gpu_wr32(void *ctx, uint32_t reg_dw, uint32_t val)
{
	const struct nami_a7xx_state *s = (const struct nami_a7xx_state *)ctx;
	uint64_t off = (uint64_t)reg_dw << 2;
	if (s == NULL || s->gpu_va == 0 || off + 4u > s->gpu_sz) {
		return;
	}
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(s->gpu_va + (vm_offset_t)off) = val;
}

static uint32_t
a7_mmio_gmu_rd32(void *ctx, uint32_t reg_dw)
{
	const struct nami_a7xx_state *s = (const struct nami_a7xx_state *)ctx;
	if (s == NULL || s->gmu_va == 0 || reg_dw < A7_GMU_REG_BASE_DW) {
		return 0u;
	}
	uint64_t off = (uint64_t)(reg_dw - A7_GMU_REG_BASE_DW) << 2;
	if (off + 4u > s->gmu_sz) {
		return 0u;
	}
	uint32_t v = *(volatile uint32_t *)(s->gmu_va + (vm_offset_t)off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

static void
a7_mmio_gmu_wr32(void *ctx, uint32_t reg_dw, uint32_t val)
{
	const struct nami_a7xx_state *s = (const struct nami_a7xx_state *)ctx;
	if (s == NULL || s->gmu_va == 0 || reg_dw < A7_GMU_REG_BASE_DW) {
		return;
	}
	uint64_t off = (uint64_t)(reg_dw - A7_GMU_REG_BASE_DW) << 2;
	if (off + 4u > s->gmu_sz) {
		return;
	}
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(s->gmu_va + (vm_offset_t)off) = val;
}

static uint32_t
a7_mmio_cx_rd32(void *ctx, uint32_t reg_dw)
{
	const struct nami_a7xx_state *s = (const struct nami_a7xx_state *)ctx;
	uint64_t off = (uint64_t)reg_dw << 2;
	if (s == NULL || s->cx_va == 0 || off + 4u > s->cx_sz) {
		return 0u;
	}
	uint32_t v = *(volatile uint32_t *)(s->cx_va + (vm_offset_t)off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

static void
a7_mmio_cx_wr32(void *ctx, uint32_t reg_dw, uint32_t val)
{
	const struct nami_a7xx_state *s = (const struct nami_a7xx_state *)ctx;
	uint64_t off = (uint64_t)reg_dw << 2;
	if (s == NULL || s->cx_va == 0 || off + 4u > s->cx_sz) {
		return;
	}
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(s->cx_va + (vm_offset_t)off) = val;
}

static void
a7_mmio_delay_us(void *ctx, uint32_t us)
{
	(void)ctx;
	nami_kpi_delay_us(us);
}

static const struct nami_a7xx_io_ops g_a7_io_ops = {
	.gpu_rd32 = a7_mmio_gpu_rd32,
	.gpu_wr32 = a7_mmio_gpu_wr32,
	.gmu_rd32 = a7_mmio_gmu_rd32,
	.gmu_wr32 = a7_mmio_gmu_wr32,
	.cx_rd32  = a7_mmio_cx_rd32,
	.cx_wr32  = a7_mmio_cx_wr32,
	.delay_us = a7_mmio_delay_us,
};

/* ---- FDT + profile detection ---- */

static nami_fdt_node_t
a7_find_gpu_fdt_node(uint32_t *chip_id_out, const char **src_out)
{
	if (!nami_fdt_available()) {
		return NAMI_FDT_NODE_INVALID;
	}
	static const struct {
		const char *compat;
		uint32_t    default_cid;
	} a7_compats[] = {
		{ "qcom,adreno-730.1", 0x07030001u },
		{ "qcom,adreno-730",   0x07030001u },
		{ "qcom,adreno-740.1", 0x43050a01u },
		{ "qcom,adreno-740",   0x43050a01u },
		{ "qcom,adreno-750.1", 0x43051401u },
		{ "qcom,adreno-750",   0x43051401u },
	};
	for (size_t i = 0; i < sizeof(a7_compats) / sizeof(a7_compats[0]); ++i) {
		nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, a7_compats[i].compat);
		if (n != NAMI_FDT_NODE_INVALID) {
			uint32_t cid = a7_compats[i].default_cid;
			(void)nami_fdt_get_u32(n, "qcom,chipid", &cid);
			if (chip_id_out != NULL) {
				*chip_id_out = cid;
			}
			if (src_out != NULL) {
				*src_out = a7_compats[i].compat;
			}
			return n;
		}
	}
	/* Fallback: generic qcom,adreno / qcom,kgsl-3d0 ONLY if qcom,chipid is A7xx. */
	static const char *const generic_compats[] = { "qcom,adreno", "qcom,kgsl-3d0" };
	for (size_t i = 0; i < sizeof(generic_compats) / sizeof(generic_compats[0]); ++i) {
		nami_fdt_node_t n = NAMI_FDT_NODE_INVALID;
		while ((n = nami_fdt_find_compatible(n, generic_compats[i])) != NAMI_FDT_NODE_INVALID) {
			uint32_t cid = 0u;
			if (nami_fdt_get_u32(n, "qcom,chipid", &cid) &&
			    nami_a7xx_chip_id_supported(cid)) {
				if (chip_id_out != NULL) {
					*chip_id_out = cid;
				}
				if (src_out != NULL) {
					*src_out = "fdt:qcom,chipid";
				}
				return n;
			}
		}
	}
	return NAMI_FDT_NODE_INVALID;
}

static const struct nami_a7xx_profile *
a7_lookup_profile(uint32_t cid, struct nami_profile_info *pinfo_out)
{
	const struct nami_a7xx_profile *p = NULL;
	if (cid != 0u) {
		char cid_key[16];
		snprintf(cid_key, sizeof(cid_key), "0x%08x", cid);
		p = nami_a7xx_profile_lookup(cid_key, pinfo_out);
		if (p != NULL) {
			return p;
		}
	}
	const char *model = nami_board_gpu_model();
	if (model != NULL && model[0] != '\0') {
		p = nami_a7xx_profile_lookup(model, pinfo_out);
		if (p != NULL) {
			return p;
		}
	}
	const char *soc = nami_board_soc();
	if (soc != NULL && soc[0] != '\0') {
		p = nami_a7xx_profile_lookup(soc, pinfo_out);
		if (p != NULL) {
			return p;
		}
	}
	return NULL;
}

/* ---- core/nami_gpu.h ops callbacks ---- */

static uint32_t
a7_translate_hw_caps(const struct nami_a7xx_profile *p)
{
	uint32_t f = 0u;
	if (p->hw_feature_flags & A7_HW_CAP_UBWC)          { f |= NAMI_GPU_CAP_UBWC; }
	if (p->hw_feature_flags & A7_HW_CAP_XR10)          { f |= NAMI_GPU_CAP_XR10; }
	if (p->hw_feature_flags & A7_HW_CAP_ASTC)          { f |= NAMI_GPU_CAP_ASTC; }
	if (p->hw_feature_flags & A7_HW_CAP_NONUNIFORM_TG) { f |= NAMI_GPU_CAP_NONUNIFORM_TG; }
	if (p->hw_feature_flags & A7_HW_CAP_3D)            { f |= NAMI_GPU_CAP_3D; }
	if (p->has_cached_coherent || (p->hw_feature_flags & A7_HW_CAP_COHERENT_DMA)) {
		f |= NAMI_GPU_CAP_COHERENT_DMA;
	}
	return f;
}

static void
a7_publish_caps(const struct nami_a7xx_state *s)
{
	if (s == NULL || s->prof == NULL) {
		return;
	}
	const struct nami_a7xx_profile *p = s->prof;
	struct nami_gpu_caps caps;
	memset(&caps, 0, sizeof(caps));
	NAMI_ABI_SET(&caps, NAMI_GPU_CAPS_ABI_VERSION);
	caps.valid                        = 1u;
	caps.chip_id                      = s->chip_id ? s->chip_id : p->chip_id;
	strlcpy(caps.gpu_name, p->name ? p->name : "Adreno 7xx", sizeof(caps.gpu_name));
	caps.max_threads_per_threadgroup  = p->max_threads_per_threadgroup;
	caps.max_threadgroup_memory       = p->max_threadgroup_memory;
	caps.min_linear_texture_alignment = p->min_linear_texture_alignment;
	caps.sample_count_mask            = p->sample_count_mask;
	caps.max_buffer_length            = p->max_buffer_length;
	caps.hw_feature_flags             = a7_translate_hw_caps(p);
	caps.gmem_bytes                   = p->gmem_size;
	caps.max_viewport_count           = p->max_viewport_count;
	caps.gmem_base                    = p->gmem_base;
	caps.uche_trap_base               = p->uche_trap_base;
	caps.highest_bank_bit             = p->highest_bank_bit;
	caps.ubwc_swizzle                 = p->ubwc_swizzle;
	caps.macrotile_mode               = p->macrotile_mode;
	caps.ubwc_version                 = (p->ubwc_enc_version >= 40u) ? (p->ubwc_enc_version / 10u) : p->ubwc_enc_version;
	if (caps.hw_feature_flags & NAMI_GPU_CAP_UBWC) {
		caps.surface_mod        = NAMI_DISP_MOD_QCOM_UBWC;
		caps.surface_mod_fourcc = A7_FOURCC_UBWC;
	}
	(void)nami_gpu_caps_register(&caps);
}

static bool
a7_get_device_info(struct nami_gpu_device_info *out)
{
	if (!g_a7.ready || g_a7.prof == NULL || out == NULL) {
		return false;
	}
	const struct nami_a7xx_profile *p = g_a7.prof;
	memset(out, 0, sizeof(*out));
	out->chip_id          = g_a7.chip_id ? g_a7.chip_id : p->chip_id;
	out->gmem_bytes       = p->gmem_size;
	out->gmem_base        = p->gmem_base;
	out->uche_trap_base   = p->uche_trap_base;
	out->highest_bank_bit = p->highest_bank_bit;
	out->ubwc_swizzle     = p->ubwc_swizzle;
	out->macrotile_mode   = p->macrotile_mode;
	out->ubwc_version     = (p->ubwc_enc_version >= 40u) ? (p->ubwc_enc_version / 10u) : p->ubwc_enc_version;
	out->device_flags     = 0u; /* ClientIova default */
	if (p->hw_feature_flags & A7_HW_CAP_UBWC) {
		out->surface_mod        = NAMI_DISP_MOD_QCOM_UBWC;
		out->surface_mod_fourcc = A7_FOURCC_UBWC;
	}
	return true;
}

static int
a7_window_alloc(uint64_t *base, uint64_t *size)
{
	if (!g_a7.ready || base == NULL || size == NULL) {
		return ENODEV;
	}
	nami_kpi_mtx_lock(g_a7.lock);
	for (uint32_t i = 0u; i < A7_MAX_WINDOWS; ++i) {
		if ((g_a7.window_bitmap & (1u << i)) == 0u) {
			g_a7.window_bitmap |= (1u << i);
			*base = A7_WINDOW_BASE_START + (uint64_t)i * A7_WINDOW_SIZE;
			*size = A7_WINDOW_SIZE;
			nami_kpi_mtx_unlock(g_a7.lock);
			return 0;
		}
	}
	nami_kpi_mtx_unlock(g_a7.lock);
	return ENOMEM;
}

static void
a7_window_free(uint64_t base)
{
	if (!g_a7.ready || base < A7_WINDOW_BASE_START) {
		return;
	}
	uint64_t off = base - A7_WINDOW_BASE_START;
	if ((off % A7_WINDOW_SIZE) != 0ull) {
		return;
	}
	uint32_t idx = (uint32_t)(off / A7_WINDOW_SIZE);
	if (idx >= A7_MAX_WINDOWS) {
		return;
	}
	nami_kpi_mtx_lock(g_a7.lock);
	g_a7.window_bitmap &= ~(1u << idx);
	nami_kpi_mtx_unlock(g_a7.lock);
}

static uint32_t
a7_submit_v2(const uint64_t *iova, const uint32_t *dwords, unsigned n, uint32_t flags, bool *busy)
{
	(void)iova;
	(void)dwords;
	(void)n;
	(void)flags;
	if (busy != NULL) {
		*busy = false;
	}
	/* Full SQE/GMU submission bring-up lands in SYS-77 Stage 3B (M2) on silicon. */
	return 0u;
}

static unsigned
a7_submit_ring_for(uint32_t submit_flags)
{
	(void)submit_flags;
	return 0u; /* BR-only single ring for initial bring-up */
}

static bool
a7_check_throttled(int pid, unsigned ring)
{
	(void)pid;
	(void)ring;
	return false;
}

static unsigned
a7_ibmax(void)
{
	return 64u;
}

static bool
a7_lost(uint64_t *epoch, uint32_t last_fence)
{
	(void)last_fence;
	if (epoch != NULL) {
		*epoch = 0ull;
	}
	return false;
}

static uint64_t
a7_recoveries(void)
{
	return g_a7.recoveries;
}

static uint64_t
a7_suspends(void)
{
	return g_a7.suspends;
}

static uint64_t
a7_timestamp(void)
{
	if (!g_a7.ready || g_a7.gpu_va == 0) {
		return 0ull;
	}
	uint32_t lo = a7_mmio_gpu_rd32(&g_a7, A7_REG_CP_ALWAYS_ON_COUNTER);
	uint32_t hi = a7_mmio_gpu_rd32(&g_a7, A7_REG_CP_ALWAYS_ON_COUNTER + 1u);
	return ((uint64_t)hi << 32) | (uint64_t)lo;
}

static bool
a7_surf_fence_done(uint32_t fence)
{
	return (int32_t)(g_a7.done_fence - fence) >= 0;
}

static int
a7_surf_wait_fence_ns(uint32_t fence, uint64_t timeout_ns)
{
	(void)timeout_ns;
	return a7_surf_fence_done(fence) ? 0 : ETIMEDOUT;
}

static unsigned
a7_surf_submit_ring(void)
{
	return 0u;
}

static const struct nami_gpu_accel_ops g_a7_accel_ops = {
	NAMI_OPS_INIT(NAMI_GPU_ACCEL_OPS_ABI_VERSION, struct nami_gpu_accel_ops),
	.window_alloc    = a7_window_alloc,
	.window_free     = a7_window_free,
	.submit_v2       = a7_submit_v2,
	.submit_ring_for = a7_submit_ring_for,
	.check_throttled = a7_check_throttled,
	.ibmax           = a7_ibmax,
	.lost            = a7_lost,
	.recoveries      = a7_recoveries,
	.suspends        = a7_suspends,
	.timestamp       = a7_timestamp,
	.get_device_info = a7_get_device_info,
};

static const struct nami_gpu_surface_ops g_a7_surface_ops = {
	NAMI_OPS_INIT(NAMI_GPU_SURFACE_OPS_ABI_VERSION, struct nami_gpu_surface_ops),
	.fence_done    = a7_surf_fence_done,
	.wait_fence_ns = a7_surf_wait_fence_ns,
	.submit_ring   = a7_surf_submit_ring,
};

/* ---- Startup probe ---- */

static void
a7_resolve_bcms(struct nami_a7xx_state *s)
{
	const struct nami_a7xx_profile *p = s->prof;
	if (p == NULL) {
		return;
	}
	if (p->bcm_mc != NULL)  { (void)sweet_rpmh_find(p->bcm_mc,  &s->bcm_mc_addr); }
	if (p->bcm_sh != NULL)  { (void)sweet_rpmh_find(p->bcm_sh,  &s->bcm_sh_addr); }
	if (p->bcm_cn != NULL)  { (void)sweet_rpmh_find(p->bcm_cn,  &s->bcm_cn_addr); }
	if (p->bcm_acv != NULL) { (void)sweet_rpmh_find(p->bcm_acv, &s->bcm_acv_addr); }
}

static void
nami_a7xx_startup(void)
{
	uint32_t cid = 0u;
	const char *src = "none";
	nami_fdt_node_t gpu_node = a7_find_gpu_fdt_node(&cid, &src);

	if (gpu_node == NAMI_FDT_NODE_INVALID || !nami_a7xx_chip_id_supported(cid)) {
		printf("NAMI A7XX: no Adreno 7xx GPU on %s; skipping\n", nami_board_soc());
		return;
	}

	struct nami_profile_info pinfo;
	memset(&pinfo, 0, sizeof(pinfo));
	const struct nami_a7xx_profile *prof = a7_lookup_profile(cid, &pinfo);
	if (prof == NULL) {
		printf("NAMI A7XX: detected chip_id=%#x (%s) but no gpu.a7xx profile loaded; skipping\n",
		    cid, src);
		return;
	}

	g_a7.lock = nami_kpi_mtx_alloc("nami_a7xx");
	if (g_a7.lock == NULL) {
		printf("NAMI A7XX: lock allocation failed; skipping\n");
		return;
	}

	g_a7.chip_id = cid;
	g_a7.chip_src = src;
	g_a7.prof = prof;
	g_a7.prof_owner = (pinfo.owner != NULL && pinfo.owner[0] != '\0') ? pinfo.owner : "profile";

	/* Map GPU MMIO & cx_mem if present in FDT (bounded, never panics on missing region). */
	if (nami_fdt_get_reg_by_name(gpu_node, "kgsl_3d0_reg_memory", &g_a7.gpu_pa, &g_a7.gpu_sz) &&
	    g_a7.gpu_pa != 0 && g_a7.gpu_sz >= 0x1000u) {
		g_a7.gpu_va = nami_kpi_io_map(g_a7.gpu_pa, (vm_size_t)g_a7.gpu_sz, NAMI_IO_MAP_DEVICE);
	}
	if (nami_fdt_get_reg_by_name(gpu_node, "cx_mem", &g_a7.cx_pa, &g_a7.cx_sz) &&
	    g_a7.cx_pa != 0 && g_a7.cx_sz >= 0x100u) {
		g_a7.cx_va = nami_kpi_io_map(g_a7.cx_pa, (vm_size_t)g_a7.cx_sz, NAMI_IO_MAP_DEVICE);
	}
	nami_fdt_node_t gmu_node = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,adreno-gmu");
	if (gmu_node != NAMI_FDT_NODE_INVALID &&
	    nami_fdt_get_reg_by_name(gmu_node, "gmu", &g_a7.gmu_pa, &g_a7.gmu_sz) &&
	    g_a7.gmu_pa != 0 && g_a7.gmu_sz >= 0x1000u) {
		g_a7.gmu_va = nami_kpi_io_map(g_a7.gmu_pa, (vm_size_t)g_a7.gmu_sz, NAMI_IO_MAP_DEVICE);
	}

	/* Allocate contiguous BR-only ring & GMU/IFPC pwrup_reglist backing page. */
	if (nami_kpi_alloc_contig(&g_a7.ring_va, A7_RING_BYTES, 0xfffu, 0xffffffffull,
	    NAMI_CONTIG_ZERO | NAMI_CONTIG_DATA) == KERN_SUCCESS) {
		g_a7.ring_pa = nami_kpi_kvtophys(g_a7.ring_va);
		(void)nami_a7xx_ring_init(&g_a7.ring, (uint32_t *)g_a7.ring_va, A7_RING_DWORDS);
	}
	if (nami_kpi_alloc_contig(&g_a7.pwrup_va, 4096u, 0xfffu, 0xffffffffull,
	    NAMI_CONTIG_ZERO | NAMI_CONTIG_DATA) == KERN_SUCCESS) {
		g_a7.pwrup_pa = nami_kpi_kvtophys(g_a7.pwrup_va);
	}

	a7_resolve_bcms(&g_a7);
	g_a7.gmu_chipid = nami_a7xx_derive_gmu_chipid(prof);
	{
		const struct nami_a7xx_bcm_addrs bcm_addrs = {
			.sh0 = g_a7.bcm_sh_addr,
			.mc0 = g_a7.bcm_mc_addr,
			.acv = g_a7.bcm_acv_addr,
			.cn0 = g_a7.bcm_cn_addr,
		};
		(void)nami_a7xx_hfi_build_bw_table(prof, &bcm_addrs, NULL, 0u, NULL, NULL, 1u, &g_a7.hfi_bw_table);
	}

	/* Populate dynamic pwrup_reglist image (CP_PROTECT + UBWC NC_MODE) if mapped. */
	if (g_a7.pwrup_va != 0) {
		const struct nami_a7xx_io_ops *io = (g_a7.gpu_va != 0) ? &g_a7_io_ops : NULL;
		g_a7.pwrup_pairs = nami_a7xx_build_pwrup_image(prof, io, &g_a7,
		    A7_PWRUP_F_INCLUDE_PROTECT | A7_PWRUP_F_INCLUDE_UBWC_NC,
		    (void *)g_a7.pwrup_va, 4096u);
		nami_kpi_dcache_op(g_a7.pwrup_va, 4096u,
		    NAMI_DCACHE_CLEAN | NAMI_DCACHE_POC |
		    (prof->has_cached_coherent ? NAMI_DCACHE_DMA_COHERENT : 0u));
	}

	g_a7.ready = true;
	a7_publish_caps(&g_a7);
	(void)nami_gpu_surface_register(&g_a7_surface_ops);
	(void)nami_gpu_accel_register(&g_a7_accel_ops);

	snprintf(g_a7.info_str, sizeof(g_a7.info_str),
	    "%s chip=%#x gmu_cid=%#x gen7=%u gmem=%uKB ubwc=%u.%u hbb=%u coherent=%u pdc_aop=%u pwrup=%u bcm=%#x/%#x prof=%s",
	    prof->name ? prof->name : "Adreno 7xx", g_a7.chip_id, g_a7.gmu_chipid, prof->gen7_family,
	    prof->gmem_size / 1024u, prof->ubwc_enc_version, prof->ubwc_dec_version,
	    prof->highest_bank_bit, prof->has_cached_coherent ? 1u : 0u,
	    prof->pdc_in_aop ? 1u : 0u, g_a7.pwrup_pairs,
	    g_a7.bcm_mc_addr, g_a7.bcm_sh_addr, g_a7.prof_owner);
	g_a7.info_oid = nami_kpi_sysctl_add_string("gpu", "a7xx_info", NAMI_SYSCTL_RD,
	    g_a7.info_str, sizeof(g_a7.info_str), "Adreno 7xx GPU foundation status");

	printf("NAMI A7XX: foundation ready (%s)\n", g_a7.info_str);
}

NAMI_STARTUP_ENTRY(NAMI_PHASE_GRAPHICS, "gpu-a7xx", nami_a7xx_startup);
