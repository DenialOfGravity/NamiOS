/*
 * nami_iommu.h — Vendor-neutral IOMMU / DMA-domain broker in core/ (SYS-70).
 *
 * KPI ABI v2 DMA / Surface / IOMMU Layer Boundary
 * ===============================================
 * NamiOS separates buffer lifetime, physical page pinning, and hardware IOVA
 * translation into three strictly non-overlapping layers:
 *
 *   Layer 1 — Surface Lifetime & Coherency (core/nami_surface.h,
 *             iokit/Kernel/arm/nami/NamiSurface{,Coh}.cpp):
 *       Owns IOSurface retention, pixel/modifier layout (LINEAR, UBWC, AFBC),
 *       multi-queue GPU holds/fences, CPU-view locks, and CPU/device coherency
 *       state.  Never programs IOMMU page tables or allocates IOVAs.
 *
 *   Layer 2 — Physical Page Pinning & Scatter-Gather (core/nami_kpi.h
 *             `nami_kpi_dma_*`, iokit/Kernel/arm/nami/NamiVideoMMU.cpp):
 *       Pins user ranges, physical carveouts, IOSurface backing descriptors,
 *       and kernel DMA buffers into opaque `nami_dma_pin_t` handles and yields
 *       physical segments via `nami_kpi_dma_get_segment()`.  Never touches
 *       IOMMU/SMMU hardware registers or allocates IOVAs.
 *       (Full `nami_kpi_dma_*` signature unification stays in SYS-79.)
 *
 *   Layer 3 — Device IOVA & IOMMU Domain Mapping (this header, core/nami_iommu.h):
 *       Vendor-neutral IOMMU broker (`struct nami_iommu_ops`,
 *       `nami_iommu_domain_t`) implemented by SoC drivers (ARM SMMUv2/v3,
 *       Samsung Exynos SysMMU v8, MediaTek IOMMU).  Maps pinned buffers and
 *       IOSurfaces into device IOVA spaces, manages context-bank/domain
 *       translation lifecycle, fast-path cached surface slots for display
 *       scanout / M2M scalers, IOVA-range cache sync, and fault telemetry.
 *
 * Decouples Display (`QcomDisplayMDSS`), Video/Camera (`QcomCameraVenus`), and
 * future vendor drivers from SoC-private SMMU calls so they carry zero direct
 * SMMU imports from a platform kext.
 *
 * Hot-path note: `nami_iommu_find(kind)`, `nami_iommu_active()`,
 * `nami_iommu_acquire_surface()`, `nami_iommu_release_slot()`, and
 * `nami_iommu_reap()` take zero locks in core/ (one acquire load + direct
 * provider call) so per-frame display scanout adds zero locking overhead.
 *
 * Pure C99/C11/C++20 header with zero XNU-private dependencies.
 */
#ifndef _NAMI_IOMMU_H_
#define _NAMI_IOMMU_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "nami_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_IOMMU_OPS_ABI_VERSION 1u

/* Well-known IOMMU domain kinds for O(1) lock-free lookup via nami_iommu_find(). */
#define NAMI_IOMMU_DOMAIN_GENERIC  0u
#define NAMI_IOMMU_DOMAIN_DISPLAY  1u /* Display controller / scanout / M2M scaler domain */
#define NAMI_IOMMU_DOMAIN_VIDEO    2u /* Hardware video codec domain (e.g. Venus / MFC) */
#define NAMI_IOMMU_DOMAIN_CAMERA   3u /* Camera ISP / ICP / IFE domain */
#define NAMI_IOMMU_DOMAIN_GPU      4u /* GPU external IOMMU domain (if not GPU-managed) */
#define NAMI_IOMMU_DOMAIN_PCIE     5u /* PCIe root complex IOMMU domain */
#define NAMI_IOMMU_DOMAIN_AUDIO    6u /* Audio DSP / DMA domain */
#define NAMI_IOMMU_DOMAIN_MAX      8u

/* Protection and mapping flags (`uint32_t prot`). */
#define NAMI_IOMMU_PROT_READ       (1u << 0)
#define NAMI_IOMMU_PROT_WRITE      (1u << 1)
#define NAMI_IOMMU_PROT_RW         (NAMI_IOMMU_PROT_READ | NAMI_IOMMU_PROT_WRITE)
#define NAMI_IOMMU_PROT_COHERENT   (1u << 2) /* Hardware IO-coherent (ACE-Lite/CCI/CMN) */
#define NAMI_IOMMU_MAP_NO_SYNC     (1u << 3) /* Skip initial PoC cache flush at map time */

/* CPU cache sync directions for nami_iommu_sync(). */
#define NAMI_IOMMU_SYNC_TO_DEVICE   1u /* Clean CPU cache to PoC (CPU wrote, device reads) */
#define NAMI_IOMMU_SYNC_FROM_DEVICE 2u /* Clean+Invalidate to PoC (device wrote, CPU reads) */

typedef struct nami_iommu_domain nami_iommu_domain_t;

/* Optional attach configuration when binding to a pre-configured bank/table. */
struct nami_iommu_attach_cfg {
	uint32_t context_id; /* SoC context bank / stream-group / ASID hint */
	uint32_t flags;      /* Reserved (0) */
	uint64_t table_pa;   /* Optional root page-table PA (0 = driver reads or allocates) */
};

/* Surface geometry metadata optionally returned by nami_iommu_map_surface(). */
struct nami_iommu_surface_info {
	uint32_t width;
	uint32_t height;
	uint32_t bytes_per_row;
	uint32_t pixel_format;
};

/* Vendor-neutral IOMMU domain status and fault telemetry snapshot. */
struct nami_iommu_status {
	bool     active;
	uint8_t  reserved[3];
	uint32_t context_id;
	uint32_t maps;
	uint32_t tables;
	uint32_t faults;
	uint32_t last_fsr;
	uint32_t last_sid;
	uint32_t reserved2;
	uint64_t mapped_bytes;
	uint64_t last_far;
};

struct nami_iommu_ops {
	NAMI_ABI_HEADER;
	const char *name;

	/* Domain lifecycle (each optional depending on domain model) */
	int  (*enable)(void *ctx);
	int  (*disable)(void *ctx);
	bool (*active)(void *ctx);
	int  (*attach)(void *ctx, const struct nami_iommu_attach_cfg *cfg);
	void (*detach)(void *ctx);
	void (*reset)(void *ctx, const char *reason);

	/* Dynamic IOVA mapping on top of Layer 2 nami_kpi_dma_* pins */
	int  (*alloc_map)(void *ctx, uint64_t size, uint64_t fixed_iova, uint32_t prot,
	         void **kva_out, uint64_t *iova_out, uint64_t *mapped_len_out);
	int  (*map_surface)(void *ctx, uint32_t surf_id, uint64_t fixed_iova, uint32_t prot,
	         uint64_t *iova_out, uint64_t *mapped_len_out,
	         struct nami_iommu_surface_info *info_out);
	int  (*map_phys)(void *ctx, uint64_t pa, uint64_t len, uint64_t fixed_iova,
	         uint32_t prot, uint64_t *iova_out);
	int  (*map_pin)(void *ctx, void *dma_pin, uint64_t len, uint64_t fixed_iova,
	         uint32_t prot, uint64_t *iova_out);
	int  (*unmap)(void *ctx, uint64_t iova);
	int  (*sync)(void *ctx, uint64_t iova, uint64_t off, uint64_t len, uint32_t sync_op);

	/* Fast-path LRU-cached surface slots (display scanout / M2M scalers) */
	int  (*acquire_surface)(void *ctx, uint32_t surf_id, uint64_t mem_key, uint32_t prot,
	         uint64_t *iova_out, int *slot_out);
	void (*release_slot)(void *ctx, int slot);
	void (*reap)(void *ctx, bool all_idle);

	/* Diagnostics & fault telemetry */
	int  (*get_status)(void *ctx, struct nami_iommu_status *out);
	void (*log_status)(void *ctx);
};

/* Registration & discovery */
int                  nami_iommu_register(const struct nami_iommu_ops *ops);
int                  nami_iommu_register_provider(const struct nami_iommu_ops *ops, void *ctx,
                         uint32_t fdt_phandle);
int                  nami_iommu_register_domain(const struct nami_iommu_ops *ops, void *ctx,
                         uint32_t kind, const char *name, uint64_t ctrl_pa, uint32_t fdt_phandle);
nami_iommu_domain_t *nami_iommu_find(uint32_t kind);
nami_iommu_domain_t *nami_iommu_find_by_name(const char *name);
nami_iommu_domain_t *nami_iommu_find_by_pa(uint64_t ctrl_pa);
nami_iommu_domain_t *nami_iommu_find_by_phandle(uint32_t fdt_phandle);
const char          *nami_iommu_domain_name(nami_iommu_domain_t *dom);

/* Domain lifecycle */
int  nami_iommu_enable(nami_iommu_domain_t *dom);
int  nami_iommu_disable(nami_iommu_domain_t *dom);
bool nami_iommu_active(nami_iommu_domain_t *dom);
int  nami_iommu_attach(nami_iommu_domain_t *dom, const struct nami_iommu_attach_cfg *cfg);
void nami_iommu_detach(nami_iommu_domain_t *dom);
void nami_iommu_reset(nami_iommu_domain_t *dom, const char *reason);

/* Dynamic IOVA mapping */
int  nami_iommu_alloc_map(nami_iommu_domain_t *dom, uint64_t size, uint64_t fixed_iova,
         uint32_t prot, void **kva_out, uint64_t *iova_out, uint64_t *mapped_len_out);
int  nami_iommu_map_surface(nami_iommu_domain_t *dom, uint32_t surf_id, uint64_t fixed_iova,
         uint32_t prot, uint64_t *iova_out, uint64_t *mapped_len_out,
         struct nami_iommu_surface_info *info_out);
int  nami_iommu_map_phys(nami_iommu_domain_t *dom, uint64_t pa, uint64_t len,
         uint64_t fixed_iova, uint32_t prot, uint64_t *iova_out);
int  nami_iommu_map_pin(nami_iommu_domain_t *dom, void *dma_pin, uint64_t len,
         uint64_t fixed_iova, uint32_t prot, uint64_t *iova_out);
int  nami_iommu_unmap(nami_iommu_domain_t *dom, uint64_t iova);
int  nami_iommu_sync(nami_iommu_domain_t *dom, uint64_t iova, uint64_t off,
         uint64_t len, uint32_t sync_op);

/* Cached-slot surface mapping */
int  nami_iommu_acquire_surface(nami_iommu_domain_t *dom, uint32_t surf_id, uint64_t mem_key,
         uint32_t prot, uint64_t *iova_out, int *slot_out);
void nami_iommu_release_slot(nami_iommu_domain_t *dom, int slot);
void nami_iommu_reap(nami_iommu_domain_t *dom, bool all_idle);

/* Diagnostics & fault telemetry */
int      nami_iommu_get_status(nami_iommu_domain_t *dom, struct nami_iommu_status *out);
uint32_t nami_iommu_faults(nami_iommu_domain_t *dom);
void     nami_iommu_log_status(nami_iommu_domain_t *dom);

#ifndef KERNEL
void nami_iommu_reset_for_test(void);
#endif

#ifdef __cplusplus
}
#endif

#endif /* !_NAMI_IOMMU_H_ */
