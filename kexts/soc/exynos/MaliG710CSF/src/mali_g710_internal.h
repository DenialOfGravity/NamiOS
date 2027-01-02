/*
 * mali_g710_internal.h — Internal kernel-side state and modular declarations
 * for the portable MaliG710CSF drop-in kext (SYS-78).
 *
 * Reference sequences & Valhall CSF protocol cross-checked against:
 *   - hackios-cheetah-27.2/drivers/board/lynx_mali.c (MIT / APSL-2.0)
 *   - Linux panthor (dual MIT / GPL-2.0)
 */
#ifndef _MALI_G710_INTERNAL_H_
#define _MALI_G710_INTERNAL_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_time.h>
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
#include "nami_mbox.h"
#include "nami_startup.h"
#include "nami_surface.h"
#include "nami_thermal.h"

#include "mali_g710_hw.h"

#define MALI_G710_FOURCC_AFBC        0x43424641u /* 'AFBC' */
#define MALI_RING_SIZE               0x10000u    /* 64 KiB CSG0 Queue 0 ringbuffer */
#define MALI_SUSPEND_BUF_SIZE        0x10000u    /* 64 KiB CSG0 suspend buffer */
#define MALI_FW_MAX_REGIONS          24u
#define MALI_FW_MAX_BYTES            (4u << 20)  /* 4 MiB sanity cap for mali_csffw.bin */
#define MALI_EVENT_SIG_MAX           256u
#define MALI_IB_MAX                  16u
#define MALI_PID_FENCE_SLOTS         32u

struct mali_pid_fence {
	int      pid;
	uint32_t fence;
};

/* Firmware-mapped AS0 region table (for translating MCU VAs to kernel VAs) */
struct mali_fw_region {
	uint64_t    va;
	vm_size_t   size;
	vm_offset_t kva;
};

/* Shared event completion queue entry */
struct mali_event_sig {
	void     *ev;
	uint64_t  value;
	uint32_t  fence;
	bool      active;
};

/* Main driver singleton state */
struct mali_g710_state {
	struct mali_g710_fdt_info fdt;
	struct mali_g710_hw_probe probe;

	/* Locks (strict lock order: gpu_lock -> mmu_lock; pool_lock & event_lock are independent leaf locks) */
	nami_kpi_mtx_t gpu_lock;
	nami_kpi_mtx_t mmu_lock;
	nami_kpi_mtx_t event_lock;

	/* Temporary page-aligned PMU PD mappings (unmapped immediately after probe) */
	vm_offset_t pd_g3d_page_va;
	uint32_t    pd_g3d_page_off;
	vm_offset_t pd_emb_page_va;
	uint32_t    pd_emb_page_off;

	/* Persistent GPU register & doorbell MMIO mappings (NAMI_IO_MAP_DEVICE in kernel_map) */
	vm_offset_t gpu_va;
	vm_offset_t doorbell_va;

	/* LPAE 4-level page tables: AS0 (MCU) & AS1 (user 48-bit VA space + CSG0 ring/seqno) */
	uint64_t   *as0_root;
	uint64_t    as0_root_pa;
	uint64_t   *as1_root;
	uint64_t    as1_root_pa;
	uint64_t    win_used_mask;        /* 64 x 4 GiB client VA windows */
	bool        as1_flush_pending;    /* Deferred TLB/PT flush for batched map_at_prot */

	/* CSF firmware image & MCU shared interface pointers (AS0) */
	struct mali_fw_region fw_regions[MALI_FW_MAX_REGIONS];
	uint32_t              fw_region_count;
	vm_offset_t           shared_iface_kva;
	vm_size_t             shared_iface_size;
	vm_offset_t           mcu_zone_kva;
	uint32_t              mcu_suspend_va;
	uint32_t              mcu_user_io_va;
	uint32_t              glb_version;
	uint32_t              glb_group_num;
	uint32_t              glb_group_stride;
	uint32_t             *glb_ctl;
	volatile uint32_t    *glb_in;
	volatile uint32_t    *glb_out;
	volatile uint32_t    *csg_in;
	volatile uint32_t    *csg_out;
	volatile uint32_t    *cs_in;
	volatile uint32_t    *cs_out;
	volatile uint32_t    *user_in;    /* AS0 MCU user input page (CS_INSERT) */
	volatile uint32_t    *user_out;   /* AS0 MCU user output page (CS_EXTRACT, CS_ACTIVE) */

	/* CSG0 Queue 0 ringbuffer & monotonic 64-bit fence sequence page (AS1) */
	vm_offset_t           ring_kva;
	uint64_t              ring_va;
	uint64_t              ring_insert;
	vm_offset_t           seqno_kva;
	uint64_t              seqno_va;
	volatile uint64_t    *seqno_ptr;
	/* Shared AS1 kernel tiler heap (single HEAP_SET for shared CSG0 Queue 0) */
	vm_offset_t           heap_ctx_kva;
	uint64_t              heap_ctx_va;
	vm_offset_t           heap_desc_kva;
	uint64_t              heap_desc_va;
	vm_offset_t           heap_chunk_kva[4];
	uint64_t              heap_chunk_va[4];
	uint64_t              heap_first_va;
	bool                  csg_idle;

	/* Firmware & MCU bring-up lifecycle */
	volatile uint32_t     fw_loading;  /* 1 while loader thread is still running */
	volatile uint32_t     fw_ready;    /* 1 once mali_csffw.bin loaded & parsed */
	volatile uint32_t     mcu_ready;   /* 1 once MCU + GLB + CSG0 Queue 0 are running */
	volatile uint32_t     fw_failed;   /* 1 if loader gave up */
	int                   fw_wait_chan;
	char                  fw_path[96];

	/* Fences, IRQs & recovery counters */
	uint64_t              submitted_seq;     /* guarded by gpu_lock */
	volatile uint32_t     last_submitted_fence; /* newest Ring-0 30-bit fence submitted (atomic) */
	volatile uint32_t     completed_fence;   /* last observed Ring-0 30-bit fence (atomic) */
	volatile uint32_t     flushed_fence;     /* newest fence whose GPU L2/LSC cache was flushed to DRAM */
	struct mali_pid_fence pid_fences[MALI_PID_FENCE_SLOTS]; /* guarded by gpu_lock */
	uint32_t              pid_fence_next;
	volatile uint64_t     submits_total;
	volatile uint64_t     irqs_job;
	volatile uint64_t     irqs_mmu;
	volatile uint64_t     irqs_gpu;
	volatile uint64_t     faults_total;
	volatile uint64_t     recoveries_total;
	volatile uint64_t     suspends_total;
	bool                  job_irq_attached;
	bool                  mmu_irq_attached;
	bool                  gpu_irq_attached;
	volatile uint32_t     mmu_fault_pending;
	volatile uint32_t     job_irq_empty_run;
	volatile uint32_t     mmu_irq_storm;
	volatile uint32_t     gpu_irq_storm;
	int                   fence_chan;

	/* Shared event completion queue */
	struct mali_event_sig event_sigs[MALI_EVENT_SIG_MAX];
	volatile uint32_t     event_active_count;
	bool                  event_thread_up;
	int                   event_chan;

	/* Thermal cap, DVFS clock scaling & sysctls */
	uint32_t              thermal_level_cap;
	volatile uint64_t     slc_pbha_pte; /* (pbha & 0xF) << 59 if malislc=1 enabled SLC, else 0 */
	nami_sysctl_oid_t     info_oid;

	/* ACPM DVFS controller state (managed by mali_g710_dvfs.c) */
	struct {
		nami_kpi_mtx_t            lock;
		nami_mbox_chan_t         *mbox_chan;
		struct mali_g710_dvfs_opp opps[MALI_G710_DVFS_MAX_OPPS];
		uint32_t                  opp_count;
		struct mali_g710_dvfs_gov gov;
		bool                      inited;
		bool                      worker_up;
		volatile uint32_t         wake_pending;
		volatile uint32_t         idle_asleep;
		volatile uint32_t         eff_boost_khz;
		int                       chan;
		uint32_t                  boot_g3d_khz;
		uint32_t                  boot_g3dl2_khz;
		volatile uint32_t         cur_g3d_khz;
		volatile uint32_t         cur_g3dl2_khz;
		volatile uint64_t         boost_until_ms;
		uint64_t                  last_submits;
		volatile uint32_t         transitions;
		volatile uint32_t         errors;
		uint32_t                  slc_pbha;
		int                       slc_ptid;
		nami_sysctl_oid_t         freq_oid;
		nami_sysctl_oid_t         dvfs_oid;
	} dvfs;
};

extern struct mali_g710_state g_mali;

/* ==========================================================================
 * MMIO & Cache Coherency Helpers
 * ========================================================================== */

static inline uint32_t
mali_rd32(uint32_t off)
{
	if (g_mali.gpu_va == 0u || off + 4u > MALI_GPU_MMIO_SIZE) {
		return 0u;
	}
	uint32_t v = *(volatile uint32_t *)(g_mali.gpu_va + off);
	__asm__ volatile ("dmb oshld" ::: "memory");
	return v;
}

static inline void
mali_wr32(uint32_t off, uint32_t v)
{
	if (g_mali.gpu_va == 0u || off + 4u > MALI_GPU_MMIO_SIZE) {
		return;
	}
	__asm__ volatile ("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(g_mali.gpu_va + off) = v;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static inline uint64_t
mali_rd64(uint32_t off)
{
	uint64_t lo = (uint64_t)mali_rd32(off);
	uint64_t hi = (uint64_t)mali_rd32(off + 4u);
	return lo | (hi << 32);
}

static inline void
mali_wr64(uint32_t off, uint64_t v)
{
	mali_wr32(off, (uint32_t)v);
	mali_wr32(off + 4u, (uint32_t)(v >> 32));
}

static inline void
mali_ring_doorbell(uint32_t n)
{
	if (g_mali.doorbell_va == 0u || (n + 1u) * MALI_GPU_DOORBELL_STRIDE > MALI_GPU_DOORBELL_MAP_SIZE) {
		return;
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	*(volatile uint32_t *)(g_mali.doorbell_va + (vm_offset_t)n * MALI_GPU_DOORBELL_STRIDE) = 1u;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static inline bool
mali_wait_for(uint32_t off, uint32_t mask, uint32_t want, uint32_t max_us)
{
	for (uint32_t t = 0u; t < max_us; t += 10u) {
		if ((mali_rd32(off) & mask) == want) {
			return true;
		}
		nami_kpi_delay_us(10u);
	}
	return (mali_rd32(off) & mask) == want;
}

static inline void
mali_to_gpu(const volatile void *p, size_t len)
{
	if (p == NULL || len == 0u) {
		return;
	}
	uintptr_t start = (uintptr_t)p & ~(uintptr_t)63u;
	uintptr_t end   = ((uintptr_t)p + len + 63u) & ~(uintptr_t)63u;
	nami_kpi_dcache_op((uint64_t)start, (size_t)(end - start), NAMI_DCACHE_CLEAN);
	__asm__ volatile ("dsb sy" ::: "memory");
}

static inline void
mali_from_gpu(const volatile void *p, size_t len)
{
	if (p == NULL || len == 0u) {
		return;
	}
	uintptr_t start = (uintptr_t)p & ~(uintptr_t)63u;
	uintptr_t end   = ((uintptr_t)p + len + 63u) & ~(uintptr_t)63u;
	__asm__ volatile ("dsb sy" ::: "memory");
	nami_kpi_dcache_op((uint64_t)start, (size_t)(end - start), NAMI_DCACHE_FLUSH);
}

/* ==========================================================================
 * Cross-Module Declarations
 * ========================================================================== */

/* mali_g710_csf.c */
void     mali_flush_gpu(void);
void     mali_attach_irqs(void);
void     mali_log_faults(const char *when);

/* mali_g710_mmu.c */
int      mali_mmu_init(void);
uint64_t *mali_mmu_alloc_table(void);
bool     mali_mmu_map_page(uint64_t *root, uint64_t va, uint64_t pa, uint64_t attrs);
void     mali_mmu_unmap_page(uint64_t *root, uint64_t va);
void     mali_mmu_clean_tree(uint64_t *root);
void     mali_mmu_as_program(uint32_t as, uint64_t root_pa);
void     mali_mmu_as_disable(uint32_t as);
void     mali_mmu_as_flush_range(uint32_t as, uint64_t iova, uint64_t len);
int      mali_window_alloc(uint64_t *base, uint64_t *size);
void     mali_window_free(uint64_t base);
int      mali_map_at_prot(uint64_t iova, const uint64_t *pages, uint32_t npages, uint32_t permissions);
void     mali_unmap_at(uint64_t iova, uint64_t len);

/* mali_g710_fw.c */
int      mali_fw_start_loader(void);
bool     mali_ensure_ready(uint32_t timeout_ms);
bool     mali_csg0_restart_locked(void);
bool     mali_fw_acked(volatile uint32_t *in, volatile uint32_t *out, uint32_t mask, uint32_t max_ms);

/* mali_g710_pool.c */
int      mali_pool_init(void);
int      mali_pool_alloc(uint64_t bytes, uint64_t *pa);
void     mali_pool_free(uint64_t pa, uint64_t bytes);
int      mali_pool_alloc_owned_quiet(uint64_t bytes, uint64_t *pa, int owner, int *zeroed, bool quiet);
int      mali_pool_alloc_sg(uint64_t bytes, uint64_t *pas, uint64_t *lens, uint32_t max_segs,
             uint32_t *nseg_out, int owner, int *zeroed);
void     mali_pool_free_sg(const uint64_t *pas, const uint64_t *lens, uint32_t nseg);
uint64_t mali_pool_avail(void);
uint64_t mali_pool_largest(void);
void     mali_pool_limits(uint32_t *cap_mb, uint32_t *reserve_mb);
uint32_t mali_pool_flags(void);
void     mali_pool_usage_mb(uint64_t *used_mb, uint64_t *cap_mb);

/* mali_g710_dvfs.c */
void     mali_dvfs_init(void);
void     mali_dvfs_note_submit(void);
void     mali_dvfs_boost(int why);
void     mali_dvfs_thermal_cap_changed(uint32_t max_lvl);
uint32_t mali_dvfs_cur_g3d_khz(void);
uint32_t mali_dvfs_cur_g3dl2_khz(void);

#endif /* !_MALI_G710_INTERNAL_H_ */
