/*
 * mali_g710_csf.c — Standalone portable pure-C ARM Mali-G710 MC10 CSF
 * (Valhall v10) GPU hardware probe & capability kext for Google Tensor G2
 * (GS201 / Pixel 7 Pro `cheetah`) and Exynos SoCs (SYS-78).
 *
 * Out-of-tree (`in_tree = false`), `class = "portable"`, KPI ABI v2, zero
 * peer kext dependencies (`depends = []`), zero `FROM_MACROS`, zero private
 * Apple exports, zero hardcoded board physical addresses.
 *
 * Safety:
 *   - Discovers `/mali@...`, GIC SPI INTIDs (`JOB`/`MMU`/`GPU`), and both
 *     Exynos G3D power domains (`pd-g3d` and `pd-embedded_g3d`) dynamically
 *     from live FDT.
 *   - Checks BOTH `pd-g3d` (+0x04 status bit 0) AND `pd-embedded_g3d` (+0x04
 *     status bit 0) BEFORE mapping or reading ANY GPU control register,
 *     preventing AXI bus hangs when G3D is powered off.
 *   - Unmaps temporary PMU and GPU MMIO windows immediately after the read-only
 *     probe completes so later power-domain transitions cannot fault.
 *   - Supports `namimali=0` boot-arg to disable cleanly.
 *   - Cleanly declines on non-Mali boards (Pixel 5 / Qualcomm, QEMU virt).
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

#include "nami_abi.h"
#include "nami_display.h"
#include "nami_fdt.h"
#include "nami_gpu.h"
#include "nami_iface.h"
#include "nami_kpi.h"
#include "nami_startup.h"

#include "mali_g710_hw.h"

#define MALI_G710_FOURCC_AFBC 0x43424641u /* 'AFBC' */

struct mali_g710_state {
	struct mali_g710_fdt_info fdt;
	struct mali_g710_hw_probe probe;

	/* Temporary page-aligned MMIO mappings held only during probe */
	vm_offset_t pd_g3d_page_va;
	uint32_t    pd_g3d_page_off;
	vm_offset_t pd_emb_page_va;
	uint32_t    pd_emb_page_off;
	vm_offset_t gpu_va;

	/* Recorded thermal GPU cap level from ExynosThermalTMU (nami_gpu_level_cap) */
	uint32_t    thermal_level_cap;

	nami_sysctl_oid_t info_oid;
};

static struct mali_g710_state g_mali;

/* ==========================================================================
 * MMIO Read Callback (Bounded & Read-Only)
 * ========================================================================== */

static uint32_t
mali_g710_io_rd32(void *ctx, uint32_t space, uint32_t off)
{
	const struct mali_g710_state *st = (const struct mali_g710_state *)ctx;
	vm_offset_t va = 0u;

	switch (space) {
	case MALI_G710_SPACE_PD_G3D:
		if (st->pd_g3d_page_va != 0u &&
		    (uint64_t)st->pd_g3d_page_off + (uint64_t)off + 4u <= MALI_GPU_CTRL_PAGE_SIZE) {
			va = st->pd_g3d_page_va + st->pd_g3d_page_off + off;
		}
		break;
	case MALI_G710_SPACE_PD_EMB:
		if (st->pd_emb_page_va != 0u &&
		    (uint64_t)st->pd_emb_page_off + (uint64_t)off + 4u <= MALI_GPU_CTRL_PAGE_SIZE) {
			va = st->pd_emb_page_va + st->pd_emb_page_off + off;
		}
		break;
	case MALI_G710_SPACE_GPU:
		if (st->gpu_va != 0u && off + 4u <= MALI_GPU_CTRL_PAGE_SIZE) {
			va = st->gpu_va + off;
		}
		break;
	default:
		break;
	}

	if (va == 0u) {
		return 0u;
	}
	uint32_t v = *(volatile uint32_t *)va;
	__asm__ volatile ("dmb oshld" ::: "memory");
	return v;
}

static const struct mali_g710_io_ops g_mali_io_ops = {
	.rd32 = mali_g710_io_rd32,
};

static void
mali_g710_unmap_temp_regions(struct mali_g710_state *st)
{
	if (st->gpu_va != 0u) {
		nami_kpi_io_unmap(st->gpu_va, MALI_GPU_CTRL_PAGE_SIZE);
		st->gpu_va = 0u;
	}
	if (st->pd_emb_page_va != 0u) {
		nami_kpi_io_unmap(st->pd_emb_page_va, MALI_GPU_CTRL_PAGE_SIZE);
		st->pd_emb_page_va = 0u;
		st->pd_emb_page_off = 0u;
	}
	if (st->pd_g3d_page_va != 0u) {
		nami_kpi_io_unmap(st->pd_g3d_page_va, MALI_GPU_CTRL_PAGE_SIZE);
		st->pd_g3d_page_va = 0u;
		st->pd_g3d_page_off = 0u;
	}
}

/* ==========================================================================
 * Core GPU Caps & Thermal Cap Hook (core/nami_gpu.h)
 * ========================================================================== */

static int
mali_g710_level_cap(unsigned max_lvl)
{
	__atomic_store_n(&g_mali.thermal_level_cap, (uint32_t)max_lvl, __ATOMIC_RELAXED);
	return 0;
}

static const struct nami_gpu_pm_ops g_mali_pm_ops = {
	NAMI_OPS_INIT(NAMI_GPU_PM_OPS_ABI_VERSION, struct nami_gpu_pm_ops),
	.level_cap = mali_g710_level_cap,
};

static void
mali_g710_publish_caps(const struct mali_g710_hw_probe *p)
{
	struct nami_gpu_caps caps;
	memset(&caps, 0, sizeof(caps));
	NAMI_ABI_SET(&caps, NAMI_GPU_CAPS_ABI_VERSION);

	caps.valid   = 1u;
	caps.chip_id = p->gpu_id;

	const char *prod = mali_g710_product_name(&p->id);
	if (p->shader_core_count > 0u) {
		snprintf(caps.gpu_name, sizeof(caps.gpu_name), "ARM %s MC%u",
		    prod, p->shader_core_count);
	} else {
		snprintf(caps.gpu_name, sizeof(caps.gpu_name), "ARM %s", prod);
	}

	uint32_t max_wg = p->thread.max_workgroup_size;
	if (max_wg == 0u || max_wg > 2048u) {
		max_wg = 1024u;
	}
	caps.max_threads_per_threadgroup  = max_wg;
	caps.max_threadgroup_memory       = 32768u;
	caps.min_linear_texture_alignment = 64u;
	caps.sample_count_mask            = (1u << 1) | (1u << 2) | (1u << 4);
	caps.max_buffer_length            = 256ULL << 20;
	caps.hw_feature_flags             = NAMI_GPU_CAP_AFBC | NAMI_GPU_CAP_ASTC |
	    NAMI_GPU_CAP_XR10 | NAMI_GPU_CAP_NONUNIFORM_TG | NAMI_GPU_CAP_3D;
	caps.gmem_bytes                   = (p->l2.total_size_bytes <= 0xFFFFFFFFULL)
	    ? (uint32_t)p->l2.total_size_bytes : 0u;
	caps.max_viewport_count           = 16u;
	caps.surface_mod                  = NAMI_DISP_MOD_ARM_AFBC;
	caps.surface_mod_fourcc           = MALI_G710_FOURCC_AFBC;

	(void)nami_gpu_caps_register(&caps);
}

/* ==========================================================================
 * Dynamic Portable Sysctl: `nami.gpu.mali_info`
 * ========================================================================== */

static int
sysctl_mali_g710_info(__unused struct sysctl_oid *oidp, __unused void *arg1,
    __unused int arg2, struct sysctl_req *req)
{
	char buf[384];
	const struct mali_g710_fdt_info *f = &g_mali.fdt;
	const struct mali_g710_hw_probe *p = &g_mali.probe;
	uint32_t cap = __atomic_load_n(&g_mali.thermal_level_cap, __ATOMIC_RELAXED);
	int len;

	if (p->state == MALI_G710_STATE_PROBED) {
		len = snprintf(buf, sizeof(buf),
		    "state=%s prod=%s gpu_id=0x%08x arch=%u.%u.%u r%up%u csf_id=0x%08x "
		    "mcu=%u.%u.%u csh=%u.%u.%u cores=%u shader=0x%llx tiler=0x%llx l2=0x%llx "
		    "l2_kb=%llu(%ux%u) va=%u pa=%u as=%u(0x%x) pd_g3d=0x%x pd_emb=0x%x "
		    "irq=%u/%u/%u gpu_stat=0x%x mcu_stat=0x%x tcap=%u",
		    mali_g710_state_name(p->state),
		    mali_g710_product_name(&p->id),
		    p->gpu_id,
		    p->id.arch_major, p->id.arch_minor, p->id.arch_rev,
		    p->id.version_major, p->id.version_minor,
		    p->csf_id,
		    p->csf.mcu_major, p->csf.mcu_minor, p->csf.mcu_rev,
		    p->csf.csh_major, p->csf.csh_minor, p->csf.csh_rev,
		    p->shader_core_count,
		    (unsigned long long)p->shader_present,
		    (unsigned long long)p->tiler_present,
		    (unsigned long long)p->l2_present,
		    (unsigned long long)(p->l2.total_size_bytes >> 10),
		    p->l2.slice_count,
		    p->l2.slice_size_bytes >> 10,
		    p->mmu.va_bits, p->mmu.pa_bits,
		    p->mmu.as_count, p->mmu.as_present,
		    p->pd_g3d_status, p->pd_emb_status,
		    f->irq_job, f->irq_mmu, f->irq_gpu,
		    p->gpu_status, p->mcu_status, cap);
	} else {
		len = snprintf(buf, sizeof(buf),
		    "state=%s gpu_pa=0x%llx pd_g3d=0x%x(on=%u) pd_emb=0x%x(on=%u) "
		    "gpu_id=0x%08x irq=%u/%u/%u tcap=%u",
		    mali_g710_state_name(p->state),
		    (unsigned long long)f->gpu_pa,
		    p->pd_g3d_status, p->pd_g3d_on ? 1u : 0u,
		    p->pd_emb_status, p->pd_emb_on ? 1u : 0u,
		    p->gpu_id,
		    f->irq_job, f->irq_mmu, f->irq_gpu, cap);
	}

	if (len < 0) {
		buf[0] = '\0';
	}
	return nami_kpi_sysctl_io_string(req, buf, sizeof(buf), 0, NULL);
}

/* ==========================================================================
 * Phased Startup Entry (NAMI_PHASE_GRAPHICS)
 * ========================================================================== */

static void
mali_g710_startup(void)
{
	uint32_t on = 1u;
	(void)PE_parse_boot_argn("namimali", &on, sizeof(on));
	if (on == 0u) {
		g_mali.probe.state = MALI_G710_STATE_DISABLED;
		printf("NAMI MALI-G710: disabled by boot-arg (namimali=0)\n");
		nami_iface_decline("nami_gpu_caps", "boot-arg-disabled");
		nami_iface_decline("nami_gpu_pm_ops", "boot-arg-disabled");
		return;
	}

	if (!mali_g710_discover_fdt(&g_mali.fdt)) {
		g_mali.probe.state = MALI_G710_STATE_ABSENT;
		printf("NAMI MALI-G710: absent in FDT, declining\n");
		nami_iface_decline("nami_gpu_caps", "no-mali-node");
		nami_iface_decline("nami_gpu_pm_ops", "no-mali-node");
		return;
	}

	/*
	 * CRITICAL AXI SAFETY: Map and check BOTH Exynos G3D power domains
	 * (`pd-g3d` +0x04 and `pd-embedded_g3d` +0x04) BEFORE mapping or reading
	 * ANY GPU MMIO register (`gpu_pa`).
	 */
	if (g_mali.fdt.has_pd_g3d) {
		uint64_t page_pa = g_mali.fdt.pd_g3d_pa & ~((uint64_t)MALI_GPU_CTRL_PAGE_SIZE - 1u);
		g_mali.pd_g3d_page_off = (uint32_t)(g_mali.fdt.pd_g3d_pa - page_pa);
		g_mali.pd_g3d_page_va  = nami_kpi_io_map(page_pa, MALI_GPU_CTRL_PAGE_SIZE,
		    NAMI_IO_MAP_DEVICE);
		if (g_mali.pd_g3d_page_va == 0u) {
			g_mali.probe.state = MALI_G710_STATE_MAP_FAILED;
			mali_g710_unmap_temp_regions(&g_mali);
			printf("NAMI MALI-G710: failed to map pd-g3d (0x%llx), deferring MMIO probe\n",
			    (unsigned long long)g_mali.fdt.pd_g3d_pa);
			nami_iface_decline("nami_gpu_caps", "pd-map-failed");
			nami_iface_decline("nami_gpu_pm_ops", "pd-map-failed");
			goto register_sysctl;
		}
	}

	if (g_mali.fdt.has_pd_emb_g3d) {
		uint64_t page_pa = g_mali.fdt.pd_emb_g3d_pa & ~((uint64_t)MALI_GPU_CTRL_PAGE_SIZE - 1u);
		g_mali.pd_emb_page_off = (uint32_t)(g_mali.fdt.pd_emb_g3d_pa - page_pa);
		g_mali.pd_emb_page_va  = nami_kpi_io_map(page_pa, MALI_GPU_CTRL_PAGE_SIZE,
		    NAMI_IO_MAP_DEVICE);
		if (g_mali.pd_emb_page_va == 0u) {
			g_mali.probe.state = MALI_G710_STATE_MAP_FAILED;
			mali_g710_unmap_temp_regions(&g_mali);
			printf("NAMI MALI-G710: failed to map pd-embedded_g3d (0x%llx), deferring MMIO probe\n",
			    (unsigned long long)g_mali.fdt.pd_emb_g3d_pa);
			nami_iface_decline("nami_gpu_caps", "pd-map-failed");
			nami_iface_decline("nami_gpu_pm_ops", "pd-map-failed");
			goto register_sysctl;
		}
	}

	if (!mali_g710_check_power_domains(&g_mali_io_ops, &g_mali, &g_mali.fdt, &g_mali.probe)) {
		mali_g710_unmap_temp_regions(&g_mali);
		printf("NAMI MALI-G710: G3D power domain off (g3d=0x%x emb=0x%x), deferring MMIO probe\n",
		    g_mali.probe.pd_g3d_status, g_mali.probe.pd_emb_status);
		nami_iface_decline("nami_gpu_caps", "g3d-pd-off");
		nami_iface_decline("nami_gpu_pm_ops", "g3d-pd-off");
		goto register_sysctl;
	}

	/* Power domains verified ON: map only the 4 KiB GPU control page for read-only probe. */
	g_mali.gpu_va = nami_kpi_io_map(g_mali.fdt.gpu_pa, MALI_GPU_CTRL_PAGE_SIZE, NAMI_IO_MAP_DEVICE);
	if (g_mali.gpu_va == 0u) {
		g_mali.probe.state = MALI_G710_STATE_MAP_FAILED;
		mali_g710_unmap_temp_regions(&g_mali);
		printf("NAMI MALI-G710: failed to map GPU control page (0x%llx)\n",
		    (unsigned long long)g_mali.fdt.gpu_pa);
		nami_iface_decline("nami_gpu_caps", "gpu-map-failed");
		nami_iface_decline("nami_gpu_pm_ops", "gpu-map-failed");
		goto register_sysctl;
	}

	bool ok = mali_g710_probe_gpu_regs(&g_mali_io_ops, &g_mali, &g_mali.probe);
	mali_g710_unmap_temp_regions(&g_mali);

	if (!ok) {
		printf("NAMI MALI-G710: invalid GPU_ID=0x%08x (pd g3d=0x%x emb=0x%x), declining\n",
		    g_mali.probe.gpu_id, g_mali.probe.pd_g3d_status, g_mali.probe.pd_emb_status);
		nami_iface_decline("nami_gpu_caps", "bad-gpu-id");
		nami_iface_decline("nami_gpu_pm_ops", "bad-gpu-id");
		goto register_sysctl;
	}

	const struct mali_g710_hw_probe *p = &g_mali.probe;
	printf("NAMI MALI-G710: GPU_ID=0x%08x (%s arch=%u.%u.%u prod=0x%04x r%up%u) "
	    "cores=%u (shader=0x%llx tiler=0x%llx l2=0x%llx) L2=%lluKB(%ux%uKB) "
	    "MMU=%uVA/%uPA AS=%u(0x%x) CSF_ID=0x%08x(mcu=%u.%u.%u csh=%u.%u.%u) "
	    "pd=0x%x/0x%x irq=%u/%u/%u\n",
	    p->gpu_id, mali_g710_product_name(&p->id),
	    p->id.arch_major, p->id.arch_minor, p->id.arch_rev, p->id.product_id,
	    p->id.version_major, p->id.version_minor,
	    p->shader_core_count,
	    (unsigned long long)p->shader_present,
	    (unsigned long long)p->tiler_present,
	    (unsigned long long)p->l2_present,
	    (unsigned long long)(p->l2.total_size_bytes >> 10),
	    p->l2.slice_count, p->l2.slice_size_bytes >> 10,
	    p->mmu.va_bits, p->mmu.pa_bits,
	    p->mmu.as_count, p->mmu.as_present,
	    p->csf_id,
	    p->csf.mcu_major, p->csf.mcu_minor, p->csf.mcu_rev,
	    p->csf.csh_major, p->csf.csh_minor, p->csf.csh_rev,
	    p->pd_g3d_status, p->pd_emb_status,
	    g_mali.fdt.irq_job, g_mali.fdt.irq_mmu, g_mali.fdt.irq_gpu);

	mali_g710_publish_caps(p);
	(void)nami_gpu_pm_register(&g_mali_pm_ops);
	nami_iface_decline("nami_gpu_accel_ops", "csf-fw-pending");

register_sysctl:
	g_mali.info_oid = nami_kpi_sysctl_add_proc("gpu", "mali_info", NAMI_SYSCTL_RD, "A",
	    NULL, 0, sysctl_mali_g710_info,
	    "ARM Mali-G710 CSF GPU probe state, PD status, GPU_ID, CSF_ID, and core masks");
}

NAMI_STARTUP_ENTRY(NAMI_PHASE_GRAPHICS, "mali-g710-csf", mali_g710_startup);
