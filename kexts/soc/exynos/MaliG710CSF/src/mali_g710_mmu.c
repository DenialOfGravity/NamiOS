/*
 * mali_g710_mmu.c — 48-bit ARMv8/LPAE 4-level page table manager and client VA
 * window allocator for ARM Mali-G710 CSF (Valhall v10) (SYS-78).
 *
 * Manages:
 *   - AS0 (MCU address space: firmware sections + <28-bit MCU zone)
 *   - AS1 (User 48-bit VA space: 64 x 4 GiB client windows 0x1_0000_0000..0x41_0000_0000,
 *          plus kernel-half CSG0 ringbuffer & sequence page at 0x8000_0000_0000)
 *
 * Reference LPAE & Mali AS_COMMAND flush sequences cross-checked against:
 *   - hackios-cheetah-27.2/drivers/board/lynx_mali.c (MIT / APSL-2.0)
 *   - Linux panthor / io-pgtable-arm (dual MIT / GPL-2.0)
 *
 * 100% portable KPI ABI v2 pure C (zero FROM_MACROS, zero private Apple exports).
 */
#include "mali_g710_internal.h"

#define MALI_PT_CHUNK_SIZE  16384u /* 4 x 4 KiB LPAE tables per contiguous allocation */

static vm_offset_t g_pt_pool_kva;
static size_t      g_pt_pool_left;
static uint32_t    g_pt_table_count;

/*
 * Allocate a zeroed, cache-cleaned 4 KiB LPAE page table.
 * Caller must hold `g_mali.mmu_lock` (or be in single-threaded boot init).
 */
uint64_t *
mali_mmu_alloc_table(void)
{
	if (g_pt_pool_left < MALI_GPU_PAGE_SIZE) {
		vm_offset_t kva = 0u;
		kern_return_t kr = nami_kpi_alloc_contig(&kva, MALI_PT_CHUNK_SIZE,
		    MALI_GPU_PAGE_MASK, 0ULL, NAMI_CONTIG_ZERO | NAMI_CONTIG_DATA);
		if (kr != KERN_SUCCESS || kva == 0u) {
			return NULL;
		}
		nami_kpi_dcache_op((uint64_t)kva, MALI_PT_CHUNK_SIZE, NAMI_DCACHE_CLEAN);
		g_pt_pool_kva  = kva;
		g_pt_pool_left = MALI_PT_CHUNK_SIZE;
	}

	uint64_t *tbl = (uint64_t *)g_pt_pool_kva;
	g_pt_pool_kva  += MALI_GPU_PAGE_SIZE;
	g_pt_pool_left -= MALI_GPU_PAGE_SIZE;
	g_pt_table_count++;
	return tbl;
}

int
mali_mmu_init(void)
{
	nami_kpi_mtx_lock(g_mali.mmu_lock);

	if (g_mali.as0_root == NULL) {
		g_mali.as0_root = mali_mmu_alloc_table();
		if (g_mali.as0_root == NULL) {
			nami_kpi_mtx_unlock(g_mali.mmu_lock);
			return ENOMEM;
		}
		g_mali.as0_root_pa = nami_kpi_kvtophys((vm_offset_t)g_mali.as0_root);
	}

	if (g_mali.as1_root == NULL) {
		g_mali.as1_root = mali_mmu_alloc_table();
		if (g_mali.as1_root == NULL) {
			nami_kpi_mtx_unlock(g_mali.mmu_lock);
			return ENOMEM;
		}
		g_mali.as1_root_pa = nami_kpi_kvtophys((vm_offset_t)g_mali.as1_root);
	}

	nami_kpi_mtx_unlock(g_mali.mmu_lock);
	return 0;
}

/*
 * Map a single 4 KiB GPU page into a 4-level LPAE tree (`root`).
 * Cleans every newly created intermediate table and modified PTE cache line to PoC.
 * Caller must hold `g_mali.mmu_lock`.
 */
bool
mali_mmu_map_page(uint64_t *root, uint64_t va, uint64_t pa, uint64_t attrs)
{
	if (root == NULL) {
		return false;
	}
	uint64_t *table = root;

	for (int level = 0; level < 3; level++) {
		uint32_t idx = (uint32_t)((va >> (39 - 9 * level)) & 0x1FFu);
		uint64_t *entry = &table[idx];
		if ((*entry & 3ULL) == 0ULL) {
			uint64_t *next = mali_mmu_alloc_table();
			if (next == NULL) {
				return false;
			}
			uint64_t next_pa = nami_kpi_kvtophys((vm_offset_t)next);
			*entry = (next_pa & MALI_PTE_ADDR_MASK) | MALI_PTE_VALID_TABLE;
			nami_kpi_dcache_op((uint64_t)((uintptr_t)entry & ~(uintptr_t)63u),
			    64u, NAMI_DCACHE_CLEAN);
		}
		table = (uint64_t *)nami_kpi_phystokv(*entry & MALI_PTE_ADDR_MASK);
	}

	uint32_t l3_idx = (uint32_t)((va >> 12) & 0x1FFu);
	table[l3_idx] = (pa & MALI_PTE_ADDR_MASK) | attrs |
	    MALI_PTE_AF | MALI_PTE_VALID_TABLE;
	nami_kpi_dcache_op((uint64_t)((uintptr_t)&table[l3_idx] & ~(uintptr_t)63u),
	    64u, NAMI_DCACHE_CLEAN);
	return true;
}

/*
 * Unmap a single 4 KiB GPU page from a 4-level LPAE tree (`root`).
 * Caller must hold `g_mali.mmu_lock`.
 */
void
mali_mmu_unmap_page(uint64_t *root, uint64_t va)
{
	if (root == NULL) {
		return;
	}
	uint64_t *table = root;

	for (int level = 0; level < 3; level++) {
		uint32_t idx = (uint32_t)((va >> (39 - 9 * level)) & 0x1FFu);
		uint64_t entry = table[idx];
		if ((entry & 3ULL) == 0ULL) {
			return;
		}
		table = (uint64_t *)nami_kpi_phystokv(entry & MALI_PTE_ADDR_MASK);
	}

	uint32_t l3_idx = (uint32_t)((va >> 12) & 0x1FFu);
	if (table[l3_idx] != 0ULL) {
		table[l3_idx] = 0ULL;
		nami_kpi_dcache_op((uint64_t)((uintptr_t)&table[l3_idx] & ~(uintptr_t)63u),
		    64u, NAMI_DCACHE_CLEAN);
	}
}

/* Clean an entire 4-level page table tree to PoC (used before programming AS0 at MCU boot). */
void
mali_mmu_clean_tree(uint64_t *root)
{
	if (root == NULL) {
		return;
	}
	nami_kpi_dcache_op((uint64_t)(uintptr_t)root, MALI_GPU_PAGE_SIZE, NAMI_DCACHE_CLEAN);
	for (uint32_t i = 0u; i < 512u; i++) {
		if ((root[i] & 3ULL) == 0ULL) {
			continue;
		}
		uint64_t *l1 = (uint64_t *)nami_kpi_phystokv(root[i] & MALI_PTE_ADDR_MASK);
		nami_kpi_dcache_op((uint64_t)(uintptr_t)l1, MALI_GPU_PAGE_SIZE, NAMI_DCACHE_CLEAN);
		for (uint32_t j = 0u; j < 512u; j++) {
			if ((l1[j] & 3ULL) == 0ULL) {
				continue;
			}
			uint64_t *l2 = (uint64_t *)nami_kpi_phystokv(l1[j] & MALI_PTE_ADDR_MASK);
			nami_kpi_dcache_op((uint64_t)(uintptr_t)l2, MALI_GPU_PAGE_SIZE, NAMI_DCACHE_CLEAN);
			for (uint32_t k = 0u; k < 512u; k++) {
				if ((l2[k] & 3ULL) != 0ULL) {
					vm_offset_t l3 = nami_kpi_phystokv(l2[k] & MALI_PTE_ADDR_MASK);
					nami_kpi_dcache_op((uint64_t)l3, MALI_GPU_PAGE_SIZE, NAMI_DCACHE_CLEAN);
				}
			}
		}
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}

/*
 * Program an MMU Address Space (AS0 or AS1) with `root_pa` and drop cached
 * MMU walks via LOCK(48-bit) + FLUSH_CACHES + UNLOCK (proven sequence for GS201).
 * Caller must hold `g_mali.gpu_lock`.
 */
void
mali_mmu_as_program(uint32_t as, uint64_t root_pa)
{
	if (g_mali.gpu_va == 0u || root_pa == 0ULL || as >= 8u) {
		return;
	}
	uint32_t base = MALI_REG_AS(as);

	__asm__ volatile ("dsb sy" ::: "memory");
	mali_flush_gpu();
	(void)mali_wait_for(base + MALI_AS_STATUS, MALI_AS_STATUS_ACTIVE, 0u, 100000u);
	mali_wr64(base + MALI_AS_TRANSCFG_LO, MALI_TRANSCFG_VALUE);
	mali_wr64(base + MALI_AS_TRANSTAB_LO, root_pa & MALI_PTE_ADDR_MASK);
	mali_wr64(base + MALI_AS_MEMATTR_LO, MALI_MEMATTR_TABLE);
	mali_wr32(base + MALI_AS_COMMAND, MALI_AS_CMD_UPDATE);
	(void)mali_wait_for(base + MALI_AS_STATUS, MALI_AS_STATUS_ACTIVE, 0u, 100000u);

	/* Drop all MMU walk-cache entries across the full 48-bit address space. */
	mali_wr64(base + MALI_AS_LOCKADDR_LO, 47ULL);
	mali_wr32(base + MALI_AS_COMMAND, MALI_AS_CMD_LOCK);
	(void)mali_wait_for(base + MALI_AS_STATUS, MALI_AS_STATUS_ACTIVE, 0u, 100000u);
	mali_flush_gpu();
	mali_wr32(base + MALI_AS_COMMAND, MALI_AS_CMD_UNLOCK);
	(void)mali_wait_for(base + MALI_AS_STATUS, MALI_AS_STATUS_ACTIVE, 0u, 100000u);
}

/*
 * Disable an address space (switch to UNMAPPED) so stalled faulting transactions
 * receive a bus error and unblock CSG TERMINATE during fault recovery.
 * Caller must hold `g_mali.gpu_lock`.
 */
void
mali_mmu_as_disable(uint32_t as)
{
	if (g_mali.gpu_va == 0u || as >= 8u) {
		return;
	}
	uint32_t base = MALI_REG_AS(as);

	(void)mali_wait_for(base + MALI_AS_STATUS, MALI_AS_STATUS_ACTIVE, 0u, 100000u);
	mali_wr64(base + MALI_AS_LOCKADDR_LO, 47ULL);
	mali_wr32(base + MALI_AS_COMMAND, MALI_AS_CMD_LOCK);
	(void)mali_wait_for(base + MALI_AS_STATUS, MALI_AS_STATUS_ACTIVE, 0u, 100000u);
	mali_flush_gpu();
	mali_wr64(base + MALI_AS_TRANSTAB_LO, 0ULL);
	mali_wr64(base + MALI_AS_MEMATTR_LO, 0ULL);
	mali_wr64(base + MALI_AS_TRANSCFG_LO, MALI_TRANSCFG_UNMAPPED);
	mali_wr32(base + MALI_AS_COMMAND, MALI_AS_CMD_UPDATE);
	(void)mali_wait_for(base + MALI_AS_STATUS, MALI_AS_STATUS_ACTIVE, 0u, 100000u);
	mali_wr32(base + MALI_AS_COMMAND, MALI_AS_CMD_UNLOCK);
	(void)mali_wait_for(base + MALI_AS_STATUS, MALI_AS_STATUS_ACTIVE, 0u, 100000u);
}

/*
 * Flush page-table/TLB entries for [iova, iova + len) on address space `as`.
 * Caller must hold `g_mali.gpu_lock`.
 */
void
mali_mmu_as_flush_range(uint32_t as, uint64_t iova, uint64_t len)
{
	if (g_mali.gpu_va == 0u || as >= 8u || len == 0ULL) {
		return;
	}
	uint32_t base = MALI_REG_AS(as);
	uint64_t lockaddr = mali_g710_as_lockaddr(iova, len);

	__asm__ volatile ("dsb sy" ::: "memory");
	(void)mali_wait_for(base + MALI_AS_STATUS, MALI_AS_STATUS_ACTIVE, 0u, 100000u);
	mali_wr64(base + MALI_AS_LOCKADDR_LO, lockaddr);
	mali_wr32(base + MALI_AS_COMMAND, MALI_AS_CMD_LOCK);
	(void)mali_wait_for(base + MALI_AS_STATUS, MALI_AS_STATUS_ACTIVE, 0u, 100000u);
	mali_flush_gpu();
	mali_wr32(base + MALI_AS_COMMAND, MALI_AS_CMD_UNLOCK);
	(void)mali_wait_for(base + MALI_AS_STATUS, MALI_AS_STATUS_ACTIVE, 0u, 100000u);
}

/* ==========================================================================
 * Client 4 GiB VA Windows & NamiAccelerator v2 Mapping Ops (AS1)
 * ========================================================================== */

int
mali_window_alloc(uint64_t *base, uint64_t *size)
{
	if (base == NULL || size == NULL) {
		return EINVAL;
	}
	/*
	 * Wait briefly for the background firmware loader if it is still running so
	 * backboardd opening IOAcceleratorES right after rootfs mount never races MCU boot.
	 */
	(void)mali_ensure_ready(5000u);

	nami_kpi_mtx_lock(g_mali.mmu_lock);
	for (uint32_t n = 0u; n < MALI_USER_WIN_COUNT; n++) {
		if ((g_mali.win_used_mask & (1ULL << n)) == 0ULL) {
			g_mali.win_used_mask |= (1ULL << n);
			nami_kpi_mtx_unlock(g_mali.mmu_lock);
			*base = MALI_USER_WIN_START_VA + (uint64_t)n * MALI_USER_WIN_SIZE;
			*size = MALI_USER_WIN_SIZE;
			return 0;
		}
	}
	nami_kpi_mtx_unlock(g_mali.mmu_lock);
	return ENOSPC;
}

void
mali_window_free(uint64_t base)
{
	uint64_t win_end = MALI_USER_WIN_START_VA + (uint64_t)MALI_USER_WIN_COUNT * MALI_USER_WIN_SIZE;
	if (base < MALI_USER_WIN_START_VA || base >= win_end) {
		return;
	}
	uint64_t off = base - MALI_USER_WIN_START_VA;
	if ((off % MALI_USER_WIN_SIZE) != 0ULL) {
		return;
	}
	uint32_t idx = (uint32_t)(off / MALI_USER_WIN_SIZE);
	nami_kpi_mtx_lock(g_mali.mmu_lock);
	g_mali.win_used_mask &= ~(1ULL << idx);
	nami_kpi_mtx_unlock(g_mali.mmu_lock);
}

/*
 * Map `npages` 4 KiB physical pages at `iova` in AS1.
 * Writable when `permissions & 2`, read-only otherwise.
 * ALWAYS GPU-executable (no PTE_NX) so Valhall shader BOs execute cleanly.
 * Uses deferred AS1 flush (flushed once before the next submit_v2) to avoid
 * per-BO stall storms during CoreAnimation / Metal surface bursts.
 */
int
mali_map_at_prot(uint64_t iova, const uint64_t *pages, uint32_t npages, uint32_t permissions)
{
	if (pages == NULL || npages == 0u || (iova & MALI_GPU_PAGE_MASK) != 0ULL) {
		return EINVAL;
	}
	uint64_t win_end = MALI_USER_WIN_START_VA + (uint64_t)MALI_USER_WIN_COUNT * MALI_USER_WIN_SIZE;
	uint64_t bytes = (uint64_t)npages << MALI_GPU_PAGE_SHIFT;
	if (iova < MALI_USER_WIN_START_VA || iova >= win_end || bytes > win_end - iova) {
		return EINVAL;
	}

	uint64_t attrs = ((permissions & 2u) != 0u) ? MALI_PTE_RW : MALI_PTE_RO;
	/* Always executable (no MALI_PTE_NX) for Valhall shader BOs; cached outer-shareable. */
	attrs |= MALI_PTE_SH_OS | ((uint64_t)MALI_ATTR_CACHED << 2);
	/* Opt-in SLC PBHA tag (bits [62:59]) ONLY for user AS1 cached pages when malislc=1 enabled it. */
	attrs |= __atomic_load_n(&g_mali.slc_pbha_pte, __ATOMIC_ACQUIRE);

	nami_kpi_mtx_lock(g_mali.mmu_lock);
	if (g_mali.as1_root == NULL) {
		nami_kpi_mtx_unlock(g_mali.mmu_lock);
		return ENODEV;
	}
	for (uint32_t i = 0u; i < npages; i++) {
		uint64_t va = iova + ((uint64_t)i << MALI_GPU_PAGE_SHIFT);
		if (!mali_mmu_map_page(g_mali.as1_root, va, pages[i], attrs)) {
			for (uint32_t j = 0u; j < i; j++) {
				mali_mmu_unmap_page(g_mali.as1_root, iova + ((uint64_t)j << MALI_GPU_PAGE_SHIFT));
			}
			nami_kpi_mtx_unlock(g_mali.mmu_lock);
			return ENOMEM;
		}
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	g_mali.as1_flush_pending = true;
	nami_kpi_mtx_unlock(g_mali.mmu_lock);
	return 0;
}

void
mali_unmap_at(uint64_t iova, uint64_t len)
{
	if (len == 0ULL || (iova & MALI_GPU_PAGE_MASK) != 0ULL) {
		return;
	}
	uint64_t bytes = (len + MALI_GPU_PAGE_MASK) & ~MALI_GPU_PAGE_MASK;
	uint64_t npages = bytes >> MALI_GPU_PAGE_SHIFT;

	/* Lock order: gpu_lock -> mmu_lock */
	nami_kpi_mtx_lock(g_mali.gpu_lock);
	nami_kpi_mtx_lock(g_mali.mmu_lock);
	if (g_mali.as1_root != NULL) {
		for (uint64_t i = 0u; i < npages; i++) {
			mali_mmu_unmap_page(g_mali.as1_root, iova + (i << MALI_GPU_PAGE_SHIFT));
		}
		__asm__ volatile ("dsb sy" ::: "memory");
	}
	bool mcu_up = (__atomic_load_n(&g_mali.mcu_ready, __ATOMIC_ACQUIRE) != 0u);
	if (!mcu_up) {
		g_mali.as1_flush_pending = true;
	}
	nami_kpi_mtx_unlock(g_mali.mmu_lock);

	if (mcu_up) {
		mali_mmu_as_flush_range(1u, iova, bytes);
	}
	nami_kpi_mtx_unlock(g_mali.gpu_lock);
}
