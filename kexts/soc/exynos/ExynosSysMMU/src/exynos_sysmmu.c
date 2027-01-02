/*
 * exynos_sysmmu.c — Standalone portable Samsung Exynos / Google Tensor G2
 * (GS201) SysMMU v8 multi-domain IOMMU drop-in kext (SYS-78 Phase 2).
 *
 * Discovers `samsung,sysmmu-v8`, `samsung,pcie-sysmmu`, `google,gs101-sysmmu`,
 * and `google,gs201-sysmmu` nodes in live FDT, maps each SysMMU's MMIO window
 * via portable KPI ABI v2, and registers `struct nami_iommu_ops` domains with
 * `core/nami_iommu.h` (display, video, camera, PCIe, audio, generic).
 *
 * Each domain starts safely in its bootloader/bypass state and activates
 * translation lazily on `enable()` / `attach()` / `acquire_surface()`.
 * Supports:
 *   - 36-bit PA 2-level FLPD (16 KiB) / SLPD (1 KiB) page tables (covering
 *     GS201's 10 GiB high-DRAM at 0x8_8000_0000..0xb_0000_0000)
 *   - Dynamic IOVA mapping (`alloc_map`, `map_surface`, `map_phys`, `map_pin`,
 *     `unmap`, `sync`) on top of Layer 2 `nami_kpi_dma_*`
 *   - Fast-path LRU-cached display/scaler surface slots (`acquire_surface`,
 *     `release_slot`, `reap`)
 *   - Hardware fault IRQ handling & telemetry (`get_status`, `log_status`)
 *
 * On boards without a SysMMU FDT node (e.g. Pixel 5 / Qualcomm or QEMU), logs
 * one clean line, declines `nami_iommu_ops`, and allocates nothing.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <libkern/libkern.h>

#include "nami_abi.h"
#include "nami_fdt.h"
#include "nami_iface.h"
#include "nami_iommu.h"
#include "nami_kpi.h"
#include "nami_startup.h"

#include "exynos_sysmmu_hw.h"

#define EXYNOS_SYSMMU_MAX_MAPS      256u
#define EXYNOS_SYSMMU_SLAB_SIZE     0x4000u /* 16 KiB slab = 16 x 1 KiB L2 SLPD tables */
#define EXYNOS_SYSMMU_SLAB_TABLES   (EXYNOS_SYSMMU_SLAB_SIZE / EXYNOS_SYSMMU_LV2_TABLE_SIZE)
#define EXYNOS_SYSMMU_MAX_SLABS     64u

static const char *const g_exynos_sysmmu_compats[] = {
	"samsung,sysmmu-v8",
	"samsung,pcie-sysmmu",
	"google,gs201-sysmmu",
	"google,gs101-sysmmu",
};

struct exynos_sysmmu_map_ent {
	uint64_t       iova;
	uint64_t       len;
	nami_dma_pin_t pin;
	uint32_t       prot;
	bool           owns_pin;
};

struct exynos_sysmmu_slot {
	uint32_t       surf_id;
	uint64_t       mem_key;
	uint64_t       len;
	nami_dma_pin_t pin;
	uint32_t       refs;
	uint64_t       last_use;
	uint32_t       prot;
};

struct exynos_sysmmu_lv2_ref {
	uint32_t *va;
	uint64_t  pa;
};

struct exynos_sysmmu_domain {
	bool                          used;
	bool                          active;
	bool                          irq_attached;
	struct exynos_sysmmu_hw       hw;
	vm_offset_t                   mmio_va;
	nami_kpi_mtx_t                lock;
	char                          dom_name[32];

	/* 2-level 36-bit PA page tables (allocated lazily on enable/attach) */
	uint32_t                     *flpd_va;
	uint64_t                      flpd_pa;
	bool                          flpd_external;
	struct exynos_sysmmu_lv2_ref *lv2; /* EXYNOS_SYSMMU_LV1_ENTRIES entries */

	/* Slab allocator for 1 KiB L2 SLPD tables */
	vm_offset_t                   slabs_va[EXYNOS_SYSMMU_MAX_SLABS];
	uint32_t                      slab_count;
	vm_offset_t                   cur_slab_va;
	uint64_t                      cur_slab_pa;
	uint32_t                      cur_slab_used;
	uint32_t                      tables_alloc;

	/* Dynamic IOVA mappings */
	struct exynos_sysmmu_map_ent  maps[EXYNOS_SYSMMU_MAX_MAPS];
	uint32_t                      map_count;
	uint64_t                      mapped_bytes;

	/* Cached display/scaler surface slots */
	struct exynos_sysmmu_slot     slots[EXYNOS_SYSMMU_SLOTS];
	uint64_t                      slot_use_gen;
	uint32_t                      slot_hits;
	uint32_t                      slot_misses;
	uint32_t                      slot_evicts;

	/* Fault telemetry (updated from IRQ or status poll) */
	uint32_t                      faults;
	uint32_t                      last_fsr;
	uint32_t                      last_sid;
	uint64_t                      last_far;
};

static struct exynos_sysmmu_domain g_sysmmu_domains[EXYNOS_SYSMMU_MAX_DOMAINS];
static uint32_t                    g_sysmmu_domain_count;

/* ==========================================================================
 * MMIO backend
 * ========================================================================== */

static uint32_t
exynos_sysmmu_mmio_rd32(void *io_ctx, uint32_t off)
{
	struct exynos_sysmmu_domain *d = (struct exynos_sysmmu_domain *)io_ctx;
	if (d == NULL || d->mmio_va == 0 || (uint64_t)off + 4ULL > d->hw.info.reg_size) {
		return 0u;
	}
	return *(volatile uint32_t *)(d->mmio_va + off);
}

static void
exynos_sysmmu_mmio_wr32(void *io_ctx, uint32_t off, uint32_t val)
{
	struct exynos_sysmmu_domain *d = (struct exynos_sysmmu_domain *)io_ctx;
	if (d == NULL || d->mmio_va == 0 || (uint64_t)off + 4ULL > d->hw.info.reg_size) {
		return;
	}
	*(volatile uint32_t *)(d->mmio_va + off) = val;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static void
exynos_sysmmu_mmio_delay_us(void *io_ctx, uint32_t us)
{
	(void)io_ctx;
	nami_kpi_delay_us(us);
}

static const struct exynos_sysmmu_io_ops g_exynos_sysmmu_mmio_ops = {
	.rd32     = exynos_sysmmu_mmio_rd32,
	.wr32     = exynos_sysmmu_mmio_wr32,
	.delay_us = exynos_sysmmu_mmio_delay_us,
};

/* ==========================================================================
 * Fault IRQ handler & polling
 * ========================================================================== */

static void
exynos_sysmmu_record_fault_locked(struct exynos_sysmmu_domain *d,
    const struct exynos_sysmmu_fault *flt)
{
	d->faults++;
	d->last_fsr = flt->int_status;
	d->last_sid = flt->axid;
	d->last_far = flt->fault_va;
}

static void
exynos_sysmmu_irq_handler(void *arg)
{
	struct exynos_sysmmu_domain *d = (struct exynos_sysmmu_domain *)arg;
	if (d == NULL || !d->used) {
		return;
	}
	struct exynos_sysmmu_fault flt;
	if (exynos_sysmmu_hw_poll_fault(&d->hw, &flt)) {
		__atomic_fetch_add(&d->faults, 1u, __ATOMIC_RELAXED);
		__atomic_store_n(&d->last_fsr, flt.int_status, __ATOMIC_RELAXED);
		__atomic_store_n(&d->last_sid, flt.axid, __ATOMIC_RELAXED);
		__atomic_store_n(&d->last_far, flt.fault_va, __ATOMIC_RELAXED);
	}
}

static void
exynos_sysmmu_poll_faults_locked(struct exynos_sysmmu_domain *d)
{
	if (!d->active) {
		return;
	}
	struct exynos_sysmmu_fault flt;
	if (exynos_sysmmu_hw_poll_fault(&d->hw, &flt)) {
		exynos_sysmmu_record_fault_locked(d, &flt);
		printf("NAMI EXYNOS-SYSMMU [%s]: %s %s VA=%#llx AXID=%#x INT=%#x\n",
		    d->dom_name, flt.is_write ? "WRITE" : "READ",
		    exynos_sysmmu_fault_type_name(flt.fault_type),
		    (unsigned long long)flt.fault_va, flt.axid, flt.int_status);
	}
}

/* ==========================================================================
 * 2-level FLPD/SLPD page-table management (caller holds d->lock)
 * ========================================================================== */

static int
exynos_sysmmu_ensure_flpd_locked(struct exynos_sysmmu_domain *d, uint64_t external_pa)
{
	if (d->lv2 == NULL) {
		size_t lv2_bytes = EXYNOS_SYSMMU_LV1_ENTRIES * sizeof(struct exynos_sysmmu_lv2_ref);
		d->lv2 = (struct exynos_sysmmu_lv2_ref *)nami_kpi_alloc(lv2_bytes);
		if (d->lv2 == NULL) {
			return ENOMEM;
		}
	}
	if (d->flpd_va != NULL) {
		return 0;
	}

	if (external_pa != 0ULL) {
		if (!exynos_sysmmu_pa_valid(external_pa, EXYNOS_SYSMMU_LV1_TABLE_ALIGN - 1ULL)) {
			return EINVAL;
		}
		vm_offset_t va = nami_kpi_io_map(external_pa, EXYNOS_SYSMMU_LV1_TABLE_SIZE,
		    NAMI_IO_MAP_WCOMB);
		if (va == 0) {
			return ENOMEM;
		}
		d->flpd_va = (uint32_t *)va;
		d->flpd_pa = external_pa;
		d->flpd_external = true;
		return 0;
	}

	vm_offset_t va = 0;
	kern_return_t kr = nami_kpi_alloc_contig(&va, EXYNOS_SYSMMU_LV1_TABLE_SIZE,
	    EXYNOS_SYSMMU_LV1_TABLE_ALIGN - 1u, EXYNOS_SYSMMU_MAX_PA,
	    NAMI_CONTIG_DATA | NAMI_CONTIG_ZERO);
	if (kr != KERN_SUCCESS || va == 0) {
		return ENOMEM;
	}
	uint64_t pa = nami_kpi_kvtophys(va);
	if (!exynos_sysmmu_pa_valid(pa, EXYNOS_SYSMMU_LV1_TABLE_ALIGN - 1ULL)) {
		nami_kpi_kmem_free(va, EXYNOS_SYSMMU_LV1_TABLE_SIZE);
		return ENOMEM;
	}
	nami_kpi_dcache_op((uint64_t)va, EXYNOS_SYSMMU_LV1_TABLE_SIZE, NAMI_DCACHE_CLEAN);
	d->flpd_va = (uint32_t *)va;
	d->flpd_pa = pa;
	d->flpd_external = false;
	d->tables_alloc++;
	return 0;
}

static int
exynos_sysmmu_alloc_lv2_locked(struct exynos_sysmmu_domain *d, uint32_t lv1_idx)
{
	if (d->lv2[lv1_idx].va != NULL) {
		return 0;
	}
	if (d->cur_slab_va == 0 || d->cur_slab_used >= EXYNOS_SYSMMU_SLAB_TABLES) {
		if (d->slab_count >= EXYNOS_SYSMMU_MAX_SLABS) {
			return ENOMEM;
		}
		vm_offset_t va = 0;
		kern_return_t kr = nami_kpi_alloc_contig(&va, EXYNOS_SYSMMU_SLAB_SIZE,
		    EXYNOS_SYSMMU_SLAB_SIZE - 1u, EXYNOS_SYSMMU_MAX_PA,
		    NAMI_CONTIG_DATA | NAMI_CONTIG_ZERO);
		if (kr != KERN_SUCCESS || va == 0) {
			return ENOMEM;
		}
		uint64_t pa = nami_kpi_kvtophys(va);
		if (!exynos_sysmmu_pa_valid(pa, EXYNOS_SYSMMU_LV2_TABLE_ALIGN - 1ULL)) {
			nami_kpi_kmem_free(va, EXYNOS_SYSMMU_SLAB_SIZE);
			return ENOMEM;
		}
		nami_kpi_dcache_op((uint64_t)va, EXYNOS_SYSMMU_SLAB_SIZE, NAMI_DCACHE_CLEAN);
		d->slabs_va[d->slab_count++] = va;
		d->cur_slab_va = va;
		d->cur_slab_pa = pa;
		d->cur_slab_used = 0u;
	}

	uint64_t off = (uint64_t)d->cur_slab_used * EXYNOS_SYSMMU_LV2_TABLE_SIZE;
	uint32_t *lv2_va = (uint32_t *)(d->cur_slab_va + (vm_offset_t)off);
	uint64_t  lv2_pa = d->cur_slab_pa + off;
	d->cur_slab_used++;
	d->tables_alloc++;

	uint32_t flpd_ent = exynos_sysmmu_make_lv1_page(lv2_pa);
	if (flpd_ent == 0u) {
		return EINVAL;
	}
	d->lv2[lv1_idx].va = lv2_va;
	d->lv2[lv1_idx].pa = lv2_pa;
	d->flpd_va[lv1_idx] = flpd_ent;
	if (!d->flpd_external) {
		nami_kpi_dcache_op((uint64_t)(uintptr_t)&d->flpd_va[lv1_idx],
		    sizeof(uint32_t), NAMI_DCACHE_CLEAN);
	}
	return 0;
}

static int
exynos_sysmmu_map_pages_locked(struct exynos_sysmmu_domain *d, uint64_t iova, uint64_t len,
    nami_dma_pin_t pin, uint32_t prot)
{
	if (d->flpd_va == NULL || d->lv2 == NULL || !exynos_sysmmu_iova_valid(iova, len)) {
		return EINVAL;
	}

	uint64_t off = 0ULL;
	while (off < len) {
		uint64_t cur_iova = iova + off;
		uint32_t l1 = exynos_sysmmu_lv1_index(cur_iova);
		uint32_t l2 = exynos_sysmmu_lv2_index(cur_iova);
		if (pin != NULL) {
			int rc = exynos_sysmmu_alloc_lv2_locked(d, l1);
			if (rc != 0) {
				return rc;
			}
		} else if (d->lv2[l1].va == NULL) {
			uint64_t skip = EXYNOS_SYSMMU_SECT_SIZE - (cur_iova & EXYNOS_SYSMMU_SECT_MASK);
			if (skip > len - off) {
				skip = len - off;
			}
			off += skip;
			continue;
		}

		uint32_t *slpd = d->lv2[l1].va;
		uint32_t count = EXYNOS_SYSMMU_LV2_ENTRIES - l2;
		uint64_t rem_pages = (len - off) >> EXYNOS_SYSMMU_PAGE_SHIFT;
		if ((uint64_t)count > rem_pages) {
			count = (uint32_t)rem_pages;
		}

		for (uint32_t i = 0u; i < count; i++) {
			if (pin != NULL) {
				uint64_t seg_pa = 0ULL;
				uint64_t seg_len = 0ULL;
				uint64_t pa = nami_kpi_dma_get_segment(pin,
				    off + ((uint64_t)i << EXYNOS_SYSMMU_PAGE_SHIFT),
				    &seg_pa, &seg_len);
				if (pa == 0ULL) {
					pa = seg_pa;
				}
				uint32_t pte = 0u;
				if (d->hw.has_vcr) {
					if (exynos_sysmmu_pa_valid(pa, EXYNOS_SYSMMU_PAGE_MASK)) {
						uint32_t v8_attr = (prot & NAMI_IOMMU_PROT_COHERENT) != 0u ? (1u << 2) : 0u;
						pte = ((uint32_t)(pa >> EXYNOS_SYSMMU_PA_SHIFT) & EXYNOS_LV2_SPAGE_PA_MASK) |
						      v8_attr | EXYNOS_LV2_SPAGE;
					}
				} else {
					pte = exynos_sysmmu_make_lv2_spage(pa, prot);
				}
				if (pte == 0u) {
					return EFAULT;
				}
				slpd[l2 + i] = pte;
			} else {
				slpd[l2 + i] = EXYNOS_LV2_FAULT;
			}
		}
		nami_kpi_dcache_op((uint64_t)(uintptr_t)&slpd[l2],
		    (size_t)count * sizeof(uint32_t), NAMI_DCACHE_CLEAN);
		off += ((uint64_t)count << EXYNOS_SYSMMU_PAGE_SHIFT);
	}

	__asm__ volatile ("dsb sy" ::: "memory");
	if (d->active) {
		exynos_sysmmu_hw_tlb_flush_range(&d->hw, iova, len);
	}
	return 0;
}

static bool
exynos_sysmmu_range_overlaps_locked(const struct exynos_sysmmu_domain *d,
    uint64_t iova, uint64_t len, uint64_t gap)
{
	for (uint32_t i = 0u; i < d->map_count; i++) {
		uint64_t s = d->maps[i].iova;
		uint64_t e = s + d->maps[i].len + gap;
		if (iova < e && s < iova + len + gap) {
			return true;
		}
	}
	return false;
}

static uint64_t
exynos_sysmmu_alloc_iova_locked(const struct exynos_sysmmu_domain *d, uint64_t len)
{
	if (len == 0ULL || len > EXYNOS_SYSMMU_IOVA_DYN_LIMIT - EXYNOS_SYSMMU_IOVA_DYN_BASE) {
		return 0ULL;
	}
	uint64_t a = EXYNOS_SYSMMU_IOVA_DYN_BASE;
	for (;;) {
		bool moved = false;
		for (uint32_t i = 0u; i < d->map_count; i++) {
			uint64_t end = d->maps[i].iova + d->maps[i].len + EXYNOS_SYSMMU_IOVA_GAP;
			if (a < end && d->maps[i].iova < a + len + EXYNOS_SYSMMU_IOVA_GAP) {
				a = (end + EXYNOS_SYSMMU_IOVA_GAP - 1ULL) & ~(EXYNOS_SYSMMU_IOVA_GAP - 1ULL);
				moved = true;
			}
		}
		if (a + len > EXYNOS_SYSMMU_IOVA_DYN_LIMIT) {
			return 0ULL;
		}
		if (!moved) {
			return a;
		}
	}
}

static void
exynos_sysmmu_sync_pin(nami_dma_pin_t pin, uint64_t off, uint64_t len, uint32_t sync_op)
{
	uint32_t dcache_flags = (sync_op == NAMI_IOMMU_SYNC_TO_DEVICE)
	    ? (NAMI_DCACHE_CLEAN | NAMI_DCACHE_PHYS)
	    : (NAMI_DCACHE_FLUSH | NAMI_DCACHE_PHYS);
	uint64_t end = off + len;
	for (uint64_t o = off & ~EXYNOS_SYSMMU_PAGE_MASK; o < end; o += EXYNOS_SYSMMU_PAGE_SIZE) {
		uint64_t pa = nami_kpi_dma_get_segment(pin, o, NULL, NULL);
		if (pa == 0ULL || !nami_kpi_pmap_valid_address(pa)) {
			continue;
		}
		uint64_t a = (o < off) ? off : o;
		uint64_t b = (o + EXYNOS_SYSMMU_PAGE_SIZE < end) ? (o + EXYNOS_SYSMMU_PAGE_SIZE) : end;
		nami_kpi_dcache_op(pa + (a - o), (size_t)(b - a), dcache_flags);
	}
}

/* ==========================================================================
 * struct nami_iommu_ops implementation
 * ========================================================================== */

static int
exynos_sysmmu_probe_hw_locked(struct exynos_sysmmu_domain *d)
{
	if (d->hw.version_raw != 0u) {
		return 0;
	}
	uint32_t ver = exynos_sysmmu_hw_probe_version(&d->hw);
	uint32_t ctrl = exynos_sysmmu_hw_rd32(&d->hw, EXYNOS_SYSMMU_CTRL);
	uint32_t vm0 = d->hw.has_vcr ? exynos_sysmmu_hw_rd32(&d->hw, exynos_sysmmu_vm_off(&d->hw) + EXYNOS_SYSMMU_CTRL) : 0u;
	printf("NAMI EXYNOS-SYSMMU [%s]: probe ver=%#x capa0=%#x capa1=%#x vcr=%u ctrl=%#x vm0=%#x\n",
	    d->dom_name, ver, d->hw.capa0, d->hw.capa1, d->hw.has_vcr ? 1u : 0u, ctrl, vm0);
	if (ver == 0u || ver == 0xFFFFFFFFu) {
		d->hw.version_raw = 0u;
		return ENODEV;
	}
	return 0;
}

static int
exynos_sysmmu_enable_locked(struct exynos_sysmmu_domain *d, uint64_t external_flpd_pa)
{
	int rc = exynos_sysmmu_probe_hw_locked(d);
	if (rc != 0) {
		return rc;
	}
	rc = exynos_sysmmu_ensure_flpd_locked(d, external_flpd_pa);
	if (rc != 0) {
		return rc;
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	rc = exynos_sysmmu_hw_enable(&d->hw, d->flpd_pa);
	if (rc != 0) {
		return rc;
	}
	if (d->hw.info.has_irq && !d->irq_attached) {
		if (nami_kpi_irq_attach(d->hw.info.irq_intid, NAMI_IRQ_LEVEL_HIGH,
		    exynos_sysmmu_irq_handler, d) == 0) {
			d->irq_attached = true;
		}
	}
	__atomic_store_n(&d->active, true, __ATOMIC_RELEASE);
	return 0;
}

static int
exynos_sysmmu_op_enable(void *ctx)
{
	struct exynos_sysmmu_domain *d = (struct exynos_sysmmu_domain *)ctx;
	if (d == NULL || !d->used) {
		return EINVAL;
	}
	nami_kpi_mtx_lock(d->lock);
	int rc = d->active ? 0 : exynos_sysmmu_enable_locked(d, 0ULL);
	nami_kpi_mtx_unlock(d->lock);
	return rc;
}

static int
exynos_sysmmu_op_disable(void *ctx)
{
	struct exynos_sysmmu_domain *d = (struct exynos_sysmmu_domain *)ctx;
	if (d == NULL || !d->used) {
		return EINVAL;
	}
	nami_kpi_mtx_lock(d->lock);
	int rc = exynos_sysmmu_hw_disable(&d->hw);
	__atomic_store_n(&d->active, false, __ATOMIC_RELEASE);
	bool detach_irq = d->irq_attached;
	d->irq_attached = false;
	nami_kpi_mtx_unlock(d->lock);

	if (detach_irq) {
		(void)nami_kpi_irq_detach(d->hw.info.irq_intid);
	}
	return rc;
}

static bool
exynos_sysmmu_op_active(void *ctx)
{
	struct exynos_sysmmu_domain *d = (struct exynos_sysmmu_domain *)ctx;
	if (d == NULL || !d->used) {
		return false;
	}
	return __atomic_load_n(&d->active, __ATOMIC_ACQUIRE);
}

static int
exynos_sysmmu_op_attach(void *ctx, const struct nami_iommu_attach_cfg *cfg)
{
	struct exynos_sysmmu_domain *d = (struct exynos_sysmmu_domain *)ctx;
	if (d == NULL || !d->used || cfg == NULL) {
		return EINVAL;
	}
	nami_kpi_mtx_lock(d->lock);
	int rc = exynos_sysmmu_enable_locked(d, cfg->table_pa);
	nami_kpi_mtx_unlock(d->lock);
	return rc;
}

static void
exynos_sysmmu_drop_all_maps(struct exynos_sysmmu_domain *d)
{
	nami_dma_pin_t pins[EXYNOS_SYSMMU_MAX_MAPS];
	uint32_t npins = 0u;

	nami_kpi_mtx_lock(d->lock);
	for (uint32_t i = 0u; i < d->map_count; i++) {
		(void)exynos_sysmmu_map_pages_locked(d, d->maps[i].iova, d->maps[i].len, NULL, 0u);
		if (d->maps[i].owns_pin && d->maps[i].pin != NULL) {
			pins[npins++] = d->maps[i].pin;
		}
	}
	d->map_count = 0u;
	d->mapped_bytes = 0ULL;
	if (d->active) {
		exynos_sysmmu_hw_tlb_flush_all(&d->hw);
	}
	nami_kpi_mtx_unlock(d->lock);

	for (uint32_t i = 0u; i < npins; i++) {
		nami_kpi_dma_unpin(pins[i]);
	}
}

static void
exynos_sysmmu_op_detach(void *ctx)
{
	struct exynos_sysmmu_domain *d = (struct exynos_sysmmu_domain *)ctx;
	if (d == NULL || !d->used) {
		return;
	}
	exynos_sysmmu_drop_all_maps(d);
	(void)exynos_sysmmu_op_disable(ctx);
}

static void
exynos_sysmmu_op_reset(void *ctx, const char *reason)
{
	struct exynos_sysmmu_domain *d = (struct exynos_sysmmu_domain *)ctx;
	if (d == NULL || !d->used) {
		return;
	}
	exynos_sysmmu_drop_all_maps(d);
	printf("NAMI EXYNOS-SYSMMU [%s]: reset (%s)\n",
	    d->dom_name, reason ? reason : "unspecified");
}

static int
exynos_sysmmu_insert_pin(struct exynos_sysmmu_domain *d, nami_dma_pin_t pin, uint64_t len,
    uint64_t fixed_iova, uint32_t prot, bool owns_pin, uint64_t *iova_out)
{
	uint64_t aligned_len = (len + EXYNOS_SYSMMU_PAGE_MASK) & ~EXYNOS_SYSMMU_PAGE_MASK;
	if (aligned_len == 0ULL) {
		return EINVAL;
	}

	nami_kpi_mtx_lock(d->lock);
	if (!d->active) {
		int pr_rc = exynos_sysmmu_probe_hw_locked(d);
		if (pr_rc != 0) {
			nami_kpi_mtx_unlock(d->lock);
			return pr_rc;
		}
		int fl_rc = exynos_sysmmu_ensure_flpd_locked(d, 0ULL);
		if (fl_rc != 0) {
			nami_kpi_mtx_unlock(d->lock);
			return fl_rc;
		}
	}
	if (d->map_count >= EXYNOS_SYSMMU_MAX_MAPS) {
		nami_kpi_mtx_unlock(d->lock);
		return ENOSPC;
	}

	uint64_t iova = fixed_iova;
	if (iova != 0ULL) {
		if (!exynos_sysmmu_iova_valid(iova, aligned_len) ||
		    exynos_sysmmu_range_overlaps_locked(d, iova, aligned_len, 0ULL)) {
			nami_kpi_mtx_unlock(d->lock);
			return EADDRINUSE;
		}
	} else {
		iova = exynos_sysmmu_alloc_iova_locked(d, aligned_len);
		if (iova == 0ULL) {
			nami_kpi_mtx_unlock(d->lock);
			return ENOSPC;
		}
	}

	int rc = exynos_sysmmu_map_pages_locked(d, iova, aligned_len, pin, prot);
	if (rc != 0) {
		(void)exynos_sysmmu_map_pages_locked(d, iova, aligned_len, NULL, 0u);
		nami_kpi_mtx_unlock(d->lock);
		return rc;
	}

	if (!d->active) {
		int en_rc = exynos_sysmmu_enable_locked(d, 0ULL);
		if (en_rc != 0) {
			(void)exynos_sysmmu_map_pages_locked(d, iova, aligned_len, NULL, 0u);
			nami_kpi_mtx_unlock(d->lock);
			return en_rc;
		}
	}

	struct exynos_sysmmu_map_ent *ent = &d->maps[d->map_count++];
	ent->iova = iova;
	ent->len = aligned_len;
	ent->pin = pin;
	ent->prot = prot;
	ent->owns_pin = owns_pin;
	d->mapped_bytes += aligned_len;
	nami_kpi_mtx_unlock(d->lock);

	if ((prot & (NAMI_IOMMU_MAP_NO_SYNC | NAMI_IOMMU_PROT_COHERENT)) == 0u) {
		exynos_sysmmu_sync_pin(pin, 0ULL, aligned_len, NAMI_IOMMU_SYNC_FROM_DEVICE);
	}
	*iova_out = iova;
	return 0;
}

static int
exynos_sysmmu_op_alloc_map(void *ctx, uint64_t size, uint64_t fixed_iova, uint32_t prot,
    void **kva_out, uint64_t *iova_out, uint64_t *mapped_len_out)
{
	struct exynos_sysmmu_domain *d = (struct exynos_sysmmu_domain *)ctx;
	if (d == NULL || !d->used || size == 0ULL || iova_out == NULL) {
		return EINVAL;
	}
	uint64_t aligned_len = (size + EXYNOS_SYSMMU_PAGE_MASK) & ~EXYNOS_SYSMMU_PAGE_MASK;
	void *kva = NULL;
	int err = 0;
	nami_dma_pin_t pin = nami_kpi_dma_alloc_kbuf(aligned_len, &kva, &err);
	if (pin == NULL) {
		return err ? err : ENOMEM;
	}
	int rc = exynos_sysmmu_insert_pin(d, pin, aligned_len, fixed_iova, prot, true, iova_out);
	if (rc != 0) {
		nami_kpi_dma_unpin(pin);
		return rc;
	}
	if (kva_out != NULL) {
		*kva_out = kva;
	}
	if (mapped_len_out != NULL) {
		*mapped_len_out = aligned_len;
	}
	return 0;
}

static int
exynos_sysmmu_op_map_surface(void *ctx, uint32_t surf_id, uint64_t fixed_iova, uint32_t prot,
    uint64_t *iova_out, uint64_t *mapped_len_out, struct nami_iommu_surface_info *info_out)
{
	struct exynos_sysmmu_domain *d = (struct exynos_sysmmu_domain *)ctx;
	if (d == NULL || !d->used || surf_id == 0u || iova_out == NULL) {
		return EINVAL;
	}
	uint64_t len = 0ULL;
	struct nami_dma_surface_info sinfo;
	memset(&sinfo, 0, sizeof(sinfo));
	int err = 0;
	nami_dma_pin_t pin = nami_kpi_dma_pin_surface(surf_id, &len, &sinfo, &err);
	if (pin == NULL) {
		return err ? err : ENOENT;
	}
	uint64_t aligned_len = (len + EXYNOS_SYSMMU_PAGE_MASK) & ~EXYNOS_SYSMMU_PAGE_MASK;
	int rc = exynos_sysmmu_insert_pin(d, pin, aligned_len, fixed_iova, prot, true, iova_out);
	if (rc != 0) {
		nami_kpi_dma_unpin(pin);
		return rc;
	}
	if (mapped_len_out != NULL) {
		*mapped_len_out = aligned_len;
	}
	if (info_out != NULL) {
		info_out->width = sinfo.width;
		info_out->height = sinfo.height;
		info_out->bytes_per_row = sinfo.bytes_per_row;
		info_out->pixel_format = sinfo.pixel_format;
	}
	return 0;
}

static int
exynos_sysmmu_op_map_phys(void *ctx, uint64_t pa, uint64_t len, uint64_t fixed_iova,
    uint32_t prot, uint64_t *iova_out)
{
	struct exynos_sysmmu_domain *d = (struct exynos_sysmmu_domain *)ctx;
	if (d == NULL || !d->used || len == 0ULL || iova_out == NULL ||
	    !exynos_sysmmu_pa_valid(pa, EXYNOS_SYSMMU_PAGE_MASK)) {
		return EINVAL;
	}
	uint64_t aligned_len = (len + EXYNOS_SYSMMU_PAGE_MASK) & ~EXYNOS_SYSMMU_PAGE_MASK;
	int err = 0;
	nami_dma_pin_t pin = nami_kpi_dma_pin_phys(pa, aligned_len, &err);
	if (pin == NULL) {
		return err ? err : EFAULT;
	}
	int rc = exynos_sysmmu_insert_pin(d, pin, aligned_len, fixed_iova,
	    prot | NAMI_IOMMU_MAP_NO_SYNC, true, iova_out);
	if (rc != 0) {
		nami_kpi_dma_unpin(pin);
		return rc;
	}
	return 0;
}

static int
exynos_sysmmu_op_map_pin(void *ctx, void *dma_pin, uint64_t len, uint64_t fixed_iova,
    uint32_t prot, uint64_t *iova_out)
{
	struct exynos_sysmmu_domain *d = (struct exynos_sysmmu_domain *)ctx;
	if (d == NULL || !d->used || dma_pin == NULL || len == 0ULL || iova_out == NULL) {
		return EINVAL;
	}
	return exynos_sysmmu_insert_pin(d, (nami_dma_pin_t)dma_pin, len, fixed_iova,
	    prot, false, iova_out);
}

static int
exynos_sysmmu_op_unmap(void *ctx, uint64_t iova)
{
	struct exynos_sysmmu_domain *d = (struct exynos_sysmmu_domain *)ctx;
	if (d == NULL || !d->used) {
		return EINVAL;
	}
	nami_dma_pin_t unpin = NULL;
	nami_kpi_mtx_lock(d->lock);
	int found = -1;
	for (uint32_t i = 0u; i < d->map_count; i++) {
		if (d->maps[i].iova == iova) {
			found = (int)i;
			break;
		}
	}
	if (found < 0) {
		nami_kpi_mtx_unlock(d->lock);
		return ENOENT;
	}
	struct exynos_sysmmu_map_ent ent = d->maps[found];
	(void)exynos_sysmmu_map_pages_locked(d, ent.iova, ent.len, NULL, 0u);
	d->mapped_bytes -= ent.len;
	d->maps[found] = d->maps[--d->map_count];
	if (ent.owns_pin) {
		unpin = ent.pin;
	}
	nami_kpi_mtx_unlock(d->lock);

	if (unpin != NULL) {
		nami_kpi_dma_unpin(unpin);
	}
	return 0;
}

static int
exynos_sysmmu_op_sync(void *ctx, uint64_t iova, uint64_t off, uint64_t len, uint32_t sync_op)
{
	struct exynos_sysmmu_domain *d = (struct exynos_sysmmu_domain *)ctx;
	if (d == NULL || !d->used) {
		return EINVAL;
	}
	nami_kpi_mtx_lock(d->lock);
	int found = -1;
	for (uint32_t i = 0u; i < d->map_count; i++) {
		if (iova >= d->maps[i].iova && iova < d->maps[i].iova + d->maps[i].len) {
			found = (int)i;
			break;
		}
	}
	if (found < 0) {
		nami_kpi_mtx_unlock(d->lock);
		return ENOENT;
	}
	struct exynos_sysmmu_map_ent ent = d->maps[found];
	uint64_t base = iova - ent.iova;
	if (off > ent.len - base) {
		nami_kpi_mtx_unlock(d->lock);
		return EINVAL;
	}
	uint64_t total_off = base + off;
	uint64_t avail = ent.len - total_off;
	uint64_t sync_len = (len != 0ULL) ? len : avail;
	if (sync_len > avail) {
		nami_kpi_mtx_unlock(d->lock);
		return EINVAL;
	}
	exynos_sysmmu_sync_pin(ent.pin, total_off, sync_len, sync_op);
	nami_kpi_mtx_unlock(d->lock);
	return 0;
}

/* ---- Fast-path LRU display-surface slot cache ---- */

static int
exynos_sysmmu_op_acquire_surface(void *ctx, uint32_t surf_id, uint64_t mem_key,
    uint32_t prot, uint64_t *iova_out, int *slot_out)
{
	struct exynos_sysmmu_domain *d = (struct exynos_sysmmu_domain *)ctx;
	if (d == NULL || !d->used || surf_id == 0u || iova_out == NULL || slot_out == NULL) {
		return EINVAL;
	}
	if (!__atomic_load_n(&d->active, __ATOMIC_ACQUIRE)) {
		int rc = exynos_sysmmu_op_enable(ctx);
		if (rc != 0) {
			return rc;
		}
	}

	nami_kpi_mtx_lock(d->lock);
	for (uint32_t i = 0u; i < EXYNOS_SYSMMU_SLOTS; i++) {
		struct exynos_sysmmu_slot *s = &d->slots[i];
		if (s->pin != NULL && s->surf_id == surf_id && s->mem_key == mem_key) {
			uint64_t iova = exynos_sysmmu_slot_iova(i);
			if ((prot & NAMI_IOMMU_PROT_WRITE) != 0u &&
			    (s->prot & NAMI_IOMMU_PROT_WRITE) == 0u) {
				int rc = exynos_sysmmu_map_pages_locked(d, iova, s->len, s->pin, prot);
				if (rc != 0) {
					nami_kpi_mtx_unlock(d->lock);
					return rc;
				}
				s->prot |= NAMI_IOMMU_PROT_WRITE;
			}
			s->refs++;
			s->last_use = ++d->slot_use_gen;
			d->slot_hits++;
			*iova_out = iova;
			*slot_out = (int)i;
			nami_kpi_mtx_unlock(d->lock);
			return 0;
		}
	}
	nami_kpi_mtx_unlock(d->lock);

	/* Miss: pin IOSurface outside the domain mutex */
	uint64_t len = 0ULL;
	struct nami_dma_surface_info info;
	memset(&info, 0, sizeof(info));
	int err = 0;
	nami_dma_pin_t pin = nami_kpi_dma_pin_surface(surf_id, &len, &info, &err);
	if (pin == NULL) {
		return err ? err : ENOENT;
	}
	len = (len + EXYNOS_SYSMMU_PAGE_MASK) & ~EXYNOS_SYSMMU_PAGE_MASK;
	if (len == 0ULL || len > EXYNOS_SYSMMU_SLOT_STRIDE) {
		nami_kpi_dma_unpin(pin);
		return E2BIG;
	}

	nami_kpi_mtx_lock(d->lock);
	/* Re-check for racing acquire of the same surface */
	for (uint32_t i = 0u; i < EXYNOS_SYSMMU_SLOTS; i++) {
		struct exynos_sysmmu_slot *s = &d->slots[i];
		if (s->pin != NULL && s->surf_id == surf_id && s->mem_key == mem_key) {
			uint64_t iova = exynos_sysmmu_slot_iova(i);
			s->refs++;
			s->last_use = ++d->slot_use_gen;
			d->slot_hits++;
			*iova_out = iova;
			*slot_out = (int)i;
			nami_kpi_mtx_unlock(d->lock);
			nami_kpi_dma_unpin(pin);
			return 0;
		}
	}

	int victim = -1;
	uint64_t best_use = ~0ULL;
	for (uint32_t i = 0u; i < EXYNOS_SYSMMU_SLOTS; i++) {
		if (d->slots[i].pin == NULL) {
			victim = (int)i;
			break;
		}
		if (d->slots[i].refs == 0u && d->slots[i].last_use < best_use) {
			best_use = d->slots[i].last_use;
			victim = (int)i;
		}
	}
	if (victim < 0) {
		nami_kpi_mtx_unlock(d->lock);
		nami_kpi_dma_unpin(pin);
		return ENOSPC;
	}

	uint32_t idx = (uint32_t)victim;
	uint64_t iova = exynos_sysmmu_slot_iova(idx);
	nami_dma_pin_t old_pin = NULL;
	if (d->slots[idx].pin != NULL) {
		(void)exynos_sysmmu_map_pages_locked(d, iova, d->slots[idx].len, NULL, 0u);
		old_pin = d->slots[idx].pin;
		d->slots[idx].pin = NULL;
		d->slot_evicts++;
	}

	int rc = exynos_sysmmu_map_pages_locked(d, iova, len, pin, prot);
	if (rc != 0) {
		(void)exynos_sysmmu_map_pages_locked(d, iova, len, NULL, 0u);
		nami_kpi_mtx_unlock(d->lock);
		if (old_pin != NULL) {
			nami_kpi_dma_unpin(old_pin);
		}
		nami_kpi_dma_unpin(pin);
		return rc;
	}

	d->slots[idx].surf_id = surf_id;
	d->slots[idx].mem_key = mem_key;
	d->slots[idx].len = len;
	d->slots[idx].pin = pin;
	d->slots[idx].refs = 1u;
	d->slots[idx].last_use = ++d->slot_use_gen;
	d->slots[idx].prot = prot;
	d->slot_misses++;
	*iova_out = iova;
	*slot_out = (int)idx;
	nami_kpi_mtx_unlock(d->lock);

	if (old_pin != NULL) {
		nami_kpi_dma_unpin(old_pin);
	}
	return 0;
}

static void
exynos_sysmmu_op_release_slot(void *ctx, int slot)
{
	struct exynos_sysmmu_domain *d = (struct exynos_sysmmu_domain *)ctx;
	if (d == NULL || !d->used || slot < 0 || (uint32_t)slot >= EXYNOS_SYSMMU_SLOTS) {
		return;
	}
	nami_kpi_mtx_lock(d->lock);
	if (d->slots[slot].refs > 0u) {
		d->slots[slot].refs--;
	}
	nami_kpi_mtx_unlock(d->lock);
}

static void
exynos_sysmmu_op_reap(void *ctx, bool all_idle)
{
	struct exynos_sysmmu_domain *d = (struct exynos_sysmmu_domain *)ctx;
	if (d == NULL || !d->used || !__atomic_load_n(&d->active, __ATOMIC_ACQUIRE)) {
		return;
	}
	nami_dma_pin_t pins[EXYNOS_SYSMMU_SLOTS];
	uint32_t npins = 0u;

	nami_kpi_mtx_lock(d->lock);
	for (uint32_t i = 0u; i < EXYNOS_SYSMMU_SLOTS; i++) {
		struct exynos_sysmmu_slot *s = &d->slots[i];
		if (s->pin != NULL && s->refs == 0u &&
		    (all_idle || d->slot_use_gen > s->last_use + 256ULL)) {
			(void)exynos_sysmmu_map_pages_locked(d, exynos_sysmmu_slot_iova(i), s->len, NULL, 0u);
			pins[npins++] = s->pin;
			memset(s, 0, sizeof(*s));
		}
	}
	exynos_sysmmu_poll_faults_locked(d);
	nami_kpi_mtx_unlock(d->lock);

	for (uint32_t i = 0u; i < npins; i++) {
		nami_kpi_dma_unpin(pins[i]);
	}
}

static int
exynos_sysmmu_op_get_status(void *ctx, struct nami_iommu_status *out)
{
	struct exynos_sysmmu_domain *d = (struct exynos_sysmmu_domain *)ctx;
	if (d == NULL || !d->used || out == NULL) {
		return EINVAL;
	}
	nami_kpi_mtx_lock(d->lock);
	exynos_sysmmu_poll_faults_locked(d);
	uint32_t slot_used = 0u;
	uint64_t slot_bytes = 0ULL;
	for (uint32_t i = 0u; i < EXYNOS_SYSMMU_SLOTS; i++) {
		if (d->slots[i].pin != NULL) {
			slot_used++;
			slot_bytes += d->slots[i].len;
		}
	}
	out->active = d->active;
	out->context_id = d->hw.info.vid;
	out->maps = d->map_count + slot_used;
	out->tables = d->tables_alloc;
	out->faults = __atomic_load_n(&d->faults, __ATOMIC_RELAXED);
	out->last_fsr = __atomic_load_n(&d->last_fsr, __ATOMIC_RELAXED);
	out->last_sid = __atomic_load_n(&d->last_sid, __ATOMIC_RELAXED);
	out->last_far = __atomic_load_n(&d->last_far, __ATOMIC_RELAXED);
	out->mapped_bytes = d->mapped_bytes + slot_bytes;
	nami_kpi_mtx_unlock(d->lock);
	return 0;
}

static void
exynos_sysmmu_op_log_status(void *ctx)
{
	struct exynos_sysmmu_domain *d = (struct exynos_sysmmu_domain *)ctx;
	if (d == NULL || !d->used) {
		return;
	}
	struct nami_iommu_status st;
	memset(&st, 0, sizeof(st));
	(void)exynos_sysmmu_op_get_status(ctx, &st);
	printf("NAMI EXYNOS-SYSMMU [%s]: %s pa=%#llx v%u.%u.%u maps=%u tables=%u bytes=%llu faults=%u (hits=%u misses=%u evicts=%u)\n",
	    d->dom_name, st.active ? "ON" : "bypass",
	    (unsigned long long)d->hw.info.reg_pa,
	    EXYNOS_SYSMMU_VER_MAJOR(d->hw.version_raw),
	    EXYNOS_SYSMMU_VER_MINOR(d->hw.version_raw),
	    EXYNOS_SYSMMU_VER_REV(d->hw.version_raw),
	    st.maps, st.tables, (unsigned long long)st.mapped_bytes, st.faults,
	    d->slot_hits, d->slot_misses, d->slot_evicts);
}

static const struct nami_iommu_ops g_exynos_sysmmu_ops = {
	NAMI_OPS_INIT(NAMI_IOMMU_OPS_ABI_VERSION, struct nami_iommu_ops),
	.name            = "exynos-sysmmu-v8",
	.enable          = exynos_sysmmu_op_enable,
	.disable         = exynos_sysmmu_op_disable,
	.active          = exynos_sysmmu_op_active,
	.attach          = exynos_sysmmu_op_attach,
	.detach          = exynos_sysmmu_op_detach,
	.reset           = exynos_sysmmu_op_reset,
	.alloc_map       = exynos_sysmmu_op_alloc_map,
	.map_surface     = exynos_sysmmu_op_map_surface,
	.map_phys        = exynos_sysmmu_op_map_phys,
	.map_pin         = exynos_sysmmu_op_map_pin,
	.unmap           = exynos_sysmmu_op_unmap,
	.sync            = exynos_sysmmu_op_sync,
	.acquire_surface = exynos_sysmmu_op_acquire_surface,
	.release_slot    = exynos_sysmmu_op_release_slot,
	.reap            = exynos_sysmmu_op_reap,
	.get_status      = exynos_sysmmu_op_get_status,
	.log_status      = exynos_sysmmu_op_log_status,
};

/* ==========================================================================
 * FDT discovery & pre-root startup registration
 * ========================================================================== */

static bool
exynos_sysmmu_node_bound(nami_fdt_node_t node)
{
	for (uint32_t i = 0u; i < g_sysmmu_domain_count; i++) {
		if (g_sysmmu_domains[i].used && g_sysmmu_domains[i].hw.info.node == node) {
			return true;
		}
	}
	return false;
}

static bool
exynos_sysmmu_init_one(nami_fdt_node_t node, const char *compat)
{
	if (g_sysmmu_domain_count >= EXYNOS_SYSMMU_MAX_DOMAINS ||
	    exynos_sysmmu_node_bound(node)) {
		return false;
	}

	struct exynos_sysmmu_fdt_info info;
	if (!exynos_sysmmu_parse_fdt_node(node, compat, &info)) {
		return false;
	}

	struct exynos_sysmmu_domain *d = &g_sysmmu_domains[g_sysmmu_domain_count];
	memset(d, 0, sizeof(*d));
	d->hw.info = info;
	d->hw.io = &g_exynos_sysmmu_mmio_ops;
	d->hw.io_ctx = d;

	d->mmio_va = nami_kpi_io_map(info.reg_pa, (vm_size_t)info.reg_size, NAMI_IO_MAP_DEVICE);
	if (d->mmio_va == 0) {
		printf("NAMI EXYNOS-SYSMMU: '%s' pa=%#llx MMIO map failed\n",
		    info.port_name, (unsigned long long)info.reg_pa);
		return false;
	}

	d->lock = nami_kpi_mtx_alloc("exynos_sysmmu");
	if (d->lock == NULL) {
		nami_kpi_io_unmap(d->mmio_va, (vm_size_t)info.reg_size);
		d->mmio_va = 0;
		return false;
	}

	snprintf(d->dom_name, sizeof(d->dom_name), "exynos-%s",
	    info.port_name[0] ? info.port_name : "sysmmu");
	d->used = true;
	/*
	 * Defer MMU_VERSION MMIO probe until a client attaches/activates a stream:
	 * ABL leaves peripheral power domains (MFC, PCIe, G2D, CSIS, and some DPU
	 * sub-blocks) clock-gated at handoff, so touching SysMMU MMIO during early
	 * pre-root boot can stall the AXI bus.
	 */

	int rc = nami_iommu_register_domain(&g_exynos_sysmmu_ops, d, info.domain_kind,
	    d->dom_name, info.reg_pa, info.phandle);
	if (rc != 0) {
		d->used = false;
		nami_kpi_mtx_free(d->lock);
		d->lock = NULL;
		nami_kpi_io_unmap(d->mmio_va, (vm_size_t)info.reg_size);
		d->mmio_va = 0;
		return false;
	}

	g_sysmmu_domain_count++;
	return true;
}

static bool
exynos_sysmmu_is_priority_kind(uint32_t kind)
{
	return kind == NAMI_IOMMU_DOMAIN_DISPLAY ||
	       kind == NAMI_IOMMU_DOMAIN_VIDEO   ||
	       kind == NAMI_IOMMU_DOMAIN_PCIE    ||
	       kind == NAMI_IOMMU_DOMAIN_AUDIO;
}

static void
exynos_sysmmu_startup(void)
{
	if (nami_kpi_abi_version() != NAMI_KPI_ABI_VERSION) {
		printf("NAMI EXYNOS-SYSMMU: KPI ABI mismatch; skipping\n");
		nami_iface_decline("nami_iommu_ops", "kpi-abi-mismatch");
		return;
	}
	if (!nami_fdt_available()) {
		printf("NAMI EXYNOS-SYSMMU: no FDT available; skipping\n");
		nami_iface_decline("nami_iommu_ops", "no-fdt");
		return;
	}

	size_t ncompats = sizeof(g_exynos_sysmmu_compats) / sizeof(g_exynos_sysmmu_compats[0]);

	/* Pass 1: prioritize Display, Video, PCIe, and Audio SysMMUs first. */
	for (uint32_t pass = 0u; pass < 2u; pass++) {
		for (size_t c = 0u; c < ncompats; c++) {
			const char *compat = g_exynos_sysmmu_compats[c];
			for (nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, compat);
			    n != NAMI_FDT_NODE_INVALID && g_sysmmu_domain_count < EXYNOS_SYSMMU_MAX_DOMAINS;
			    n = nami_fdt_find_compatible(n, compat)) {
				if (!nami_fdt_node_enabled(n)) {
					continue;
				}
				struct exynos_sysmmu_fdt_info probe;
				if (!exynos_sysmmu_parse_fdt_node(n, compat, &probe)) {
					continue;
				}
				bool prio = exynos_sysmmu_is_priority_kind(probe.domain_kind);
				if ((pass == 0u && !prio) || (pass == 1u && prio)) {
					continue;
				}
				(void)exynos_sysmmu_init_one(n, compat);
			}
		}
	}

	if (g_sysmmu_domain_count == 0u) {
		printf("NAMI EXYNOS-SYSMMU: no SysMMU v8 node in FDT; skipping\n");
		nami_iface_decline("nami_iommu_ops", "no-fdt-node");
		return;
	}

	printf("NAMI EXYNOS-SYSMMU: registered %u SysMMU v8 domains\n", g_sysmmu_domain_count);
}
NAMI_STARTUP_ENTRY(NAMI_PHASE_IOMMU, "exynos-sysmmu", exynos_sysmmu_startup);
