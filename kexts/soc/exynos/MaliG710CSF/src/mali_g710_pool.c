/*
 * mali_g710_pool.c — Lazy slab-backed contiguous & scatter-gather GPU DMA
 * memory pool for ARM Mali-G710 CSF on Pixel 7 Pro / GS201 (SYS-78).
 *
 * Unlike Qualcomm SM7250 (which carves out dedicated HLOS RAM below 4 GiB),
 * GS201 (`cheetah`) hands XNU ~6.23 GiB of contiguous high DRAM. To avoid
 * starving XNU at boot while eliminating mid-swipe vm_page_find_contiguous()
 * stalls for `NamiAcceleratorUserClient::v2AllocBo()`, this pool pre-allocates
 * 512 MiB at early boot in 64 MiB contiguous slabs (fitting 18-36 MiB 1440x3120
 * render targets contiguously in one slab) and grows lazily up to a configurable
 * budget (default 768 MiB, boot-arg `namimali_pool_mb`, cap 512 MiB per non-
 * system client, 64 MiB compositor reserve) with adaptive runtime slab sizing so
 * fragmented RAM never repeats futile large contiguous scans. It manages 16 KiB
 * units via a sorted, coalescing best-fit free-run list with scatter-gather
 * fallback.
 *
 * Cache coherency:
 *   Every allocated span is zeroed through its kernel slab VA (or freshly
 *   obtained with NAMI_CONTIG_ZERO) and immediately cleaned+invalidated to PoC
 *   via `nami_kpi_dcache_op(..., NAMI_DCACHE_FLUSH)`, then returned with
 *   `*zeroed = 1` so userspace Write-Combined mappings (`clientMemoryForType`)
 *   and non-snooped Mali GPU DMA never collide with dirty CPU cache lines.
 *
 * 100% portable KPI ABI v2 pure C (zero FROM_MACROS, zero private Apple exports).
 */
#include "mali_g710_internal.h"

#define MALI_POOL_SHIFT          14u                  /* 16 KiB unit (XNU PAGE_SIZE) */
#define MALI_POOL_UNIT           (1ULL << MALI_POOL_SHIFT)
#define MALI_POOL_MAX_SLABS      MALI_G710_POOL_MAX_SLABS
#define MALI_POOL_MAX_RUNS       4096u
#define MALI_POOL_PREALLOC_SLAB  MALI_G710_POOL_PREALLOC_SLAB
#define MALI_POOL_SLAB_DEFAULT   MALI_G710_POOL_SLAB_DEFAULT
#define MALI_POOL_GROW_FLOOR     MALI_G710_POOL_GROW_FLOOR
#define MALI_POOL_DEFAULT_MB     MALI_G710_POOL_DEFAULT_MB
#define MALI_POOL_PREALLOC_MB    MALI_G710_POOL_PREALLOC_MB
#define MALI_POOL_MIN_MB         MALI_G710_POOL_MIN_MB
#define MALI_POOL_MAX_MB         MALI_G710_POOL_MAX_MB
#define MALI_POOL_CLIENT_CAP_MB  MALI_G710_POOL_CLIENT_CAP_MB
#define MALI_POOL_RESERVE_MB     MALI_G710_POOL_RESERVE_MB
#define MALI_POOL_SG_GROW_TRIES  MALI_G710_POOL_SG_GROW_TRIES
#define MALI_POOL_NIL            0xFFFFFFFFu

struct mali_pool_slab {
	uint64_t    pa;
	vm_offset_t kva;
	uint64_t    size;
	uint32_t    u0;      /* starting unit index */
	uint32_t    nu;      /* unit count */
	bool        virgin;  /* true while slab still has untouched NAMI_CONTIG_ZERO pages */
};

struct mali_pool_run {
	uint32_t u;
	uint32_t n;
};

static nami_kpi_mtx_t        g_pool_lock;
static struct mali_pool_slab g_slabs[MALI_POOL_MAX_SLABS];
static uint32_t              g_nslabs;
static uint32_t              g_total_units;
static struct mali_pool_run  g_runs[MALI_POOL_MAX_RUNS];
static uint32_t              g_nruns;
static uint64_t              g_pool_cap_bytes;
static uint64_t              g_slab_bytes;
static uint64_t              g_used_bytes;
static uint64_t              g_grow_max_bytes;
static uint32_t              g_client_cap_mb;
static uint32_t              g_reserve_mb;

static int
pool_slab_of_unit(uint32_t u)
{
	for (uint32_t s = 0u; s < g_nslabs; s++) {
		if (u >= g_slabs[s].u0 && u < g_slabs[s].u0 + g_slabs[s].nu) {
			return (int)s;
		}
	}
	return -1;
}

static uint64_t
pool_unit_pa(uint32_t u)
{
	int s = pool_slab_of_unit(u);
	if (s < 0) {
		return 0ULL;
	}
	return g_slabs[s].pa + ((uint64_t)(u - g_slabs[s].u0) << MALI_POOL_SHIFT);
}

static vm_offset_t
pool_unit_kva(uint32_t u)
{
	int s = pool_slab_of_unit(u);
	if (s < 0) {
		return 0u;
	}
	return g_slabs[s].kva + (vm_offset_t)((uint64_t)(u - g_slabs[s].u0) << MALI_POOL_SHIFT);
}

static bool
pool_pa_to_unit(uint64_t pa, uint32_t *u_out, int *slab_out)
{
	for (uint32_t s = 0u; s < g_nslabs; s++) {
		if (pa >= g_slabs[s].pa && pa < g_slabs[s].pa + g_slabs[s].size) {
			if (u_out != NULL) {
				*u_out = g_slabs[s].u0 + (uint32_t)((pa - g_slabs[s].pa) >> MALI_POOL_SHIFT);
			}
			if (slab_out != NULL) {
				*slab_out = (int)s;
			}
			return true;
		}
	}
	return false;
}

static uint32_t
pool_run_at(uint32_t u)
{
	uint32_t lo = 0u, hi = g_nruns;
	while (lo < hi) {
		uint32_t mid = lo + (hi - lo) / 2u;
		if (g_runs[mid].u < u) {
			lo = mid + 1u;
		} else {
			hi = mid;
		}
	}
	return lo;
}

static void
pool_release_locked(uint32_t u, uint32_t n)
{
	if (n == 0u) {
		return;
	}
	int s = pool_slab_of_unit(u);
	uint32_t i = pool_run_at(u);
	bool prev = (i > 0u) && (g_runs[i - 1u].u + g_runs[i - 1u].n == u) &&
	    (pool_slab_of_unit(g_runs[i - 1u].u) == s);
	bool next = (i < g_nruns) && (u + n == g_runs[i].u) &&
	    (pool_slab_of_unit(g_runs[i].u) == s);

	if (prev) {
		g_runs[i - 1u].n += n;
		if (next) {
			g_runs[i - 1u].n += g_runs[i].n;
			memmove(&g_runs[i], &g_runs[i + 1u],
			    (size_t)(g_nruns - i - 1u) * sizeof(g_runs[0]));
			g_nruns--;
		}
	} else if (next) {
		g_runs[i].u = u;
		g_runs[i].n += n;
	} else if (g_nruns < MALI_POOL_MAX_RUNS) {
		memmove(&g_runs[i + 1u], &g_runs[i],
		    (size_t)(g_nruns - i) * sizeof(g_runs[0]));
		g_runs[i].u = u;
		g_runs[i].n = n;
		g_nruns++;
	}
}

static void
pool_take_locked(uint32_t idx, uint32_t at, uint32_t n)
{
	uint32_t s = g_runs[idx].u;
	uint32_t e = s + g_runs[idx].n;
	memmove(&g_runs[idx], &g_runs[idx + 1u],
	    (size_t)(g_nruns - idx - 1u) * sizeof(g_runs[0]));
	g_nruns--;
	if (at > s) {
		pool_release_locked(s, at - s);
	}
	if (at + n < e) {
		pool_release_locked(at + n, e - (at + n));
	}
}

/* Prefer 2 MiB alignment for >= 2 MiB allocs and 64 KiB for >= 64 KiB allocs when the run allows. */
static uint32_t
pool_place_locked(uint32_t idx, uint32_t n)
{
	uint32_t s = g_runs[idx].u;
	uint32_t e = s + g_runs[idx].n;
	uint64_t align = (n >= 128u) ? (128ULL * MALI_POOL_UNIT) :
	    (n >= 4u) ? (4ULL * MALI_POOL_UNIT) : MALI_POOL_UNIT;
	uint64_t ps = pool_unit_pa(s);
	uint64_t pe = ps + ((uint64_t)(e - s) << MALI_POOL_SHIFT);
	if ((ps & (align - 1ULL)) == 0ULL) {
		return s;
	}
	uint64_t aligned = (ps + align - 1ULL) & ~(align - 1ULL);
	if (aligned + ((uint64_t)n << MALI_POOL_SHIFT) <= pe) {
		return s + (uint32_t)((aligned - ps) >> MALI_POOL_SHIFT);
	}
	return s;
}

/*
 * Allocate one new contiguous slab from XNU via `nami_kpi_alloc_contig()` (outside `g_pool_lock`)
 * and register it into the pool.
 *
 * Runtime growth (`is_prealloc == false`) tracks `g_grow_max_bytes` adaptively so once userland
 * fragments physical RAM below 16/8/4 MiB, subsequent calls skip futile large
 * `vm_page_find_contiguous()` scans in O(1) and immediately allocate at the working chunk size
 * (or hand off to scatter-gather).
 */
static bool
pool_grow_bounded(uint64_t min_bytes, uint64_t max_bytes, bool is_prealloc)
{
	nami_kpi_mtx_lock(g_pool_lock);
	if (g_nslabs >= MALI_POOL_MAX_SLABS || g_slab_bytes >= g_pool_cap_bytes) {
		nami_kpi_mtx_unlock(g_pool_lock);
		return false;
	}
	uint64_t budget = g_pool_cap_bytes - g_slab_bytes;
	uint64_t grow_cap = is_prealloc ? MALI_POOL_PREALLOC_SLAB : g_grow_max_bytes;
	nami_kpi_mtx_unlock(g_pool_lock);

	min_bytes = (min_bytes + MALI_POOL_UNIT - 1ULL) & ~(MALI_POOL_UNIT - 1ULL);
	if (min_bytes == 0ULL || min_bytes > budget || min_bytes > grow_cap) {
		return false;
	}

	uint64_t want = (max_bytes > min_bytes) ? max_bytes : min_bytes;
	if (want > grow_cap) {
		want = grow_cap;
	}
	if (want > budget) {
		want = budget;
	}
	want = (want + MALI_POOL_UNIT - 1ULL) & ~(MALI_POOL_UNIT - 1ULL);

	vm_offset_t kva = 0u;
	uint64_t got_sz = 0ULL;
	uint64_t try_sz = want;
	uint64_t lowest_failed = 0ULL;

	while (try_sz >= min_bytes && try_sz >= MALI_POOL_UNIT) {
		/*
		 * Prefer 2 MiB alignment during early-boot prealloc while RAM is unfragmented.
		 * At runtime, use 16 KiB alignment directly so a failed contiguous scan never
		 * runs vm_page_find_contiguous() twice back-to-back for the same chunk size.
		 */
		vm_offset_t align_mask = (is_prealloc && try_sz >= (2ULL << 20))
		    ? ((2ULL << 20) - 1ULL) : (MALI_POOL_UNIT - 1ULL);
		kern_return_t kr = nami_kpi_alloc_contig(&kva, (vm_size_t)try_sz, align_mask, 0ULL,
		    NAMI_CONTIG_ZERO | NAMI_CONTIG_DATA | NAMI_CONTIG_NOPAGEWAIT);
		if (kr != KERN_SUCCESS && is_prealloc && align_mask > (MALI_POOL_UNIT - 1ULL)) {
			kr = nami_kpi_alloc_contig(&kva, (vm_size_t)try_sz, MALI_POOL_UNIT - 1ULL, 0ULL,
			    NAMI_CONTIG_ZERO | NAMI_CONTIG_DATA | NAMI_CONTIG_NOPAGEWAIT);
		}
		if (kr == KERN_SUCCESS && kva != 0u) {
			got_sz = try_sz;
			break;
		}
		lowest_failed = try_sz;
		if (try_sz == min_bytes) {
			break;
		}
		try_sz >>= 1;
		try_sz &= ~(MALI_POOL_UNIT - 1ULL);
		if (try_sz < min_bytes) {
			try_sz = min_bytes;
		}
	}

	if (!is_prealloc && lowest_failed != 0ULL) {
		uint64_t new_cap = (got_sz != 0ULL) ? got_sz :
		    ((lowest_failed >> 1) & ~(MALI_POOL_UNIT - 1ULL));
		if (new_cap < MALI_POOL_GROW_FLOOR) {
			new_cap = MALI_POOL_GROW_FLOOR;
		}
		nami_kpi_mtx_lock(g_pool_lock);
		if (new_cap < g_grow_max_bytes) {
			g_grow_max_bytes = new_cap;
		}
		nami_kpi_mtx_unlock(g_pool_lock);
	}

	if (got_sz == 0ULL || kva == 0u) {
		return false;
	}

	/* Clean & invalidate fresh zeroed slab pages so WC userspace aliases start cache-clean. */
	nami_kpi_dcache_op((uint64_t)kva, (size_t)got_sz, NAMI_DCACHE_FLUSH);
	__asm__ volatile ("dsb sy" ::: "memory");

	uint64_t pa = nami_kpi_kvtophys(kva);
	uint32_t nu = (uint32_t)(got_sz >> MALI_POOL_SHIFT);

	nami_kpi_mtx_lock(g_pool_lock);
	if (g_nslabs >= MALI_POOL_MAX_SLABS || g_slab_bytes + got_sz > g_pool_cap_bytes) {
		nami_kpi_mtx_unlock(g_pool_lock);
		nami_kpi_kmem_free(kva, (vm_size_t)got_sz);
		return false;
	}
	uint32_t idx = g_nslabs++;
	g_slabs[idx].pa     = pa;
	g_slabs[idx].kva    = kva;
	g_slabs[idx].size   = got_sz;
	g_slabs[idx].u0     = g_total_units;
	g_slabs[idx].nu     = nu;
	g_slabs[idx].virgin = true;
	g_total_units += nu;
	g_slab_bytes  += got_sz;
	pool_release_locked(g_slabs[idx].u0, nu);
	nami_kpi_mtx_unlock(g_pool_lock);
	return true;
}

static bool
pool_grow(uint64_t min_bytes)
{
	uint64_t want = (min_bytes > MALI_POOL_SLAB_DEFAULT) ? min_bytes : MALI_POOL_SLAB_DEFAULT;
	return pool_grow_bounded(min_bytes, want, false);
}

static void
pool_zero_and_flush(vm_offset_t kva, uint64_t bytes)
{
	if (kva == 0u || bytes == 0ULL) {
		return;
	}
	bzero((void *)kva, (size_t)bytes);
	nami_kpi_dcache_op((uint64_t)kva, (size_t)bytes, NAMI_DCACHE_FLUSH);
	__asm__ volatile ("dsb sy" ::: "memory");
}

/* ==========================================================================
 * Public Pool API (called by NamiAccelerator v2 & nami_gpu_surface/pm ops)
 * ========================================================================== */

int
mali_pool_init(void)
{
	if (g_pool_lock == NULL) {
		g_pool_lock = nami_kpi_mtx_alloc("mali_g710_pool");
		if (g_pool_lock == NULL) {
			return ENOMEM;
		}
	}

	uint32_t pool_mb_req = MALI_POOL_DEFAULT_MB;
	(void)PE_parse_boot_argn("namimali_pool_mb", &pool_mb_req, sizeof(pool_mb_req));
	uint32_t prealloc_mb_req = MALI_POOL_PREALLOC_MB;
	(void)PE_parse_boot_argn("namimali_prealloc_mb", &prealloc_mb_req, sizeof(prealloc_mb_req));

	uint32_t pool_mb = 0u, prealloc_mb = 0u;
	mali_g710_pool_compute_limits(pool_mb_req, prealloc_mb_req,
	    &pool_mb, &prealloc_mb, &g_client_cap_mb, &g_reserve_mb);

	g_pool_cap_bytes = (uint64_t)pool_mb << 20;
	g_grow_max_bytes = MALI_POOL_SLAB_DEFAULT;

	/*
	 * Pre-allocate contiguous 64 MiB slabs at early boot while XNU's 6.23 GiB RAM
	 * is still unfragmented so large 18-36 MiB 1440x3120 render targets fit
	 * contiguously in one slab and never trigger runtime vm_page_find_contiguous()
	 * stalls once userland starts.
	 */
	uint64_t prealloc_target = (uint64_t)prealloc_mb << 20;
	while (g_slab_bytes < prealloc_target) {
		uint64_t rem = prealloc_target - g_slab_bytes;
		uint64_t want = (rem >= MALI_POOL_PREALLOC_SLAB) ? MALI_POOL_PREALLOC_SLAB : rem;
		uint64_t min_b = (want >= MALI_POOL_SLAB_DEFAULT) ? MALI_POOL_SLAB_DEFAULT : want;
		if (!pool_grow_bounded(min_b, want, true)) {
			break;
		}
	}
	printf("NAMI MALI-G710: GPU pool ready (preallocated %llu/%u MB in %u slabs, cap %u MB, reserve %u MB)\n",
	    (unsigned long long)(g_slab_bytes >> 20), pool_mb, g_nslabs, g_client_cap_mb, g_reserve_mb);
	return 0;
}

int
mali_pool_alloc_owned_quiet(uint64_t bytes, uint64_t *pa, __unused int owner, int *zeroed, bool quiet)
{
	if (bytes == 0ULL || pa == NULL || g_pool_lock == NULL) {
		return EINVAL;
	}
	if (zeroed != NULL) {
		*zeroed = 0;
	}
	uint64_t aligned = (bytes + MALI_POOL_UNIT - 1ULL) & ~(MALI_POOL_UNIT - 1ULL);
	uint32_t need = (uint32_t)(aligned >> MALI_POOL_SHIFT);
	if (need == 0u) {
		return EINVAL;
	}

	for (uint32_t attempt = 0u; attempt < 2u; attempt++) {
		nami_kpi_mtx_lock(g_pool_lock);
		uint32_t best = MALI_POOL_NIL;
		for (uint32_t i = 0u; i < g_nruns; i++) {
			if (g_runs[i].n >= need && (best == MALI_POOL_NIL || g_runs[i].n < g_runs[best].n)) {
				best = i;
				if (g_runs[i].n == need) {
					break;
				}
			}
		}
		if (best != MALI_POOL_NIL) {
			uint32_t at = pool_place_locked(best, need);
			int s = pool_slab_of_unit(at);
			bool was_virgin = (s >= 0) && g_slabs[s].virgin;
			vm_offset_t kva = pool_unit_kva(at);
			uint64_t out_pa = pool_unit_pa(at);
			pool_take_locked(best, at, need);
			g_used_bytes += aligned;
			nami_kpi_mtx_unlock(g_pool_lock);

			if (!was_virgin) {
				pool_zero_and_flush(kva, aligned);
			}
			*pa = out_pa;
			if (zeroed != NULL) {
				*zeroed = 1;
			}
			return 0;
		}
		nami_kpi_mtx_unlock(g_pool_lock);

		if (attempt == 0u && !pool_grow(aligned)) {
			break;
		}
	}

	if (!quiet) {
		printf("NAMI MALI-G710: pool alloc failed (%llu KB, used %llu/%llu MB)\n",
		    (unsigned long long)(aligned >> 10),
		    (unsigned long long)(g_used_bytes >> 20),
		    (unsigned long long)(g_pool_cap_bytes >> 20));
	}
	return ENOMEM;
}

int
mali_pool_alloc(uint64_t bytes, uint64_t *pa)
{
	return mali_pool_alloc_owned_quiet(bytes, pa, -2, NULL, false);
}

void
mali_pool_free(uint64_t pa, uint64_t bytes)
{
	if (pa == 0ULL || bytes == 0ULL || g_pool_lock == NULL) {
		return;
	}
	uint64_t aligned = (bytes + MALI_POOL_UNIT - 1ULL) & ~(MALI_POOL_UNIT - 1ULL);
	uint32_t n = (uint32_t)(aligned >> MALI_POOL_SHIFT);

	nami_kpi_mtx_lock(g_pool_lock);
	uint32_t u = 0u;
	int s = -1;
	if (pool_pa_to_unit(pa, &u, &s)) {
		if (s >= 0) {
			g_slabs[s].virgin = false;
		}
		pool_release_locked(u, n);
		if (g_used_bytes >= aligned) {
			g_used_bytes -= aligned;
		} else {
			g_used_bytes = 0ULL;
		}
	}
	nami_kpi_mtx_unlock(g_pool_lock);
}

int
mali_pool_alloc_sg(uint64_t bytes, uint64_t *pas, uint64_t *lens, uint32_t max_segs,
    uint32_t *nseg_out, __unused int owner, int *zeroed)
{
	if (bytes == 0ULL || pas == NULL || lens == NULL || max_segs == 0u || g_pool_lock == NULL) {
		return EINVAL;
	}
	if (zeroed != NULL) {
		*zeroed = 0;
	}
	if (nseg_out != NULL) {
		*nseg_out = 0u;
	}

	uint64_t aligned = (bytes + MALI_POOL_UNIT - 1ULL) & ~(MALI_POOL_UNIT - 1ULL);
	uint32_t need = (uint32_t)(aligned >> MALI_POOL_SHIFT);
	if (max_segs > 64u) {
		max_segs = 64u;
	}

	/* Grow lazily in adaptive chunks if existing free runs do not cover `aligned`. */
	for (uint32_t tries = 0u; tries < MALI_POOL_SG_GROW_TRIES; tries++) {
		nami_kpi_mtx_lock(g_pool_lock);
		uint64_t free_u = 0ULL;
		for (uint32_t i = 0u; i < g_nruns; i++) {
			free_u += g_runs[i].n;
		}
		nami_kpi_mtx_unlock(g_pool_lock);
		if (free_u >= need) {
			break;
		}
		uint64_t missing = (uint64_t)(need - (uint32_t)free_u) << MALI_POOL_SHIFT;
		uint64_t min_chunk = (missing > (1ULL << 20)) ? (1ULL << 20) : missing;
		if (!pool_grow(min_chunk)) {
			uint64_t fallback = (missing > MALI_POOL_GROW_FLOOR) ? MALI_POOL_GROW_FLOOR : missing;
			if (fallback >= min_chunk || !pool_grow(fallback)) {
				break;
			}
		}
	}

	uint32_t taken_u[64];
	uint32_t taken_n[64];
	vm_offset_t taken_kva[64];
	bool taken_virgin[64];
	uint32_t nseg = 0u;
	uint32_t rem = need;

	nami_kpi_mtx_lock(g_pool_lock);
	while (rem > 0u && nseg < max_segs && g_nruns > 0u) {
		uint32_t pick = MALI_POOL_NIL;
		for (uint32_t i = 0u; i < g_nruns; i++) {
			if (g_runs[i].n >= rem && (pick == MALI_POOL_NIL || g_runs[i].n < g_runs[pick].n)) {
				pick = i;
				if (g_runs[i].n == rem) {
					break;
				}
			}
		}
		if (pick == MALI_POOL_NIL) {
			for (uint32_t i = 0u; i < g_nruns; i++) {
				if (pick == MALI_POOL_NIL || g_runs[i].n > g_runs[pick].n) {
					pick = i;
				}
			}
		}
		if (pick == MALI_POOL_NIL) {
			break;
		}
		uint32_t take = (g_runs[pick].n < rem) ? g_runs[pick].n : rem;
		uint32_t at   = g_runs[pick].u;
		int s         = pool_slab_of_unit(at);
		taken_u[nseg]      = at;
		taken_n[nseg]      = take;
		taken_kva[nseg]    = pool_unit_kva(at);
		taken_virgin[nseg] = (s >= 0) && g_slabs[s].virgin;
		pas[nseg]          = pool_unit_pa(at);
		lens[nseg]         = (uint64_t)take << MALI_POOL_SHIFT;
		pool_take_locked(pick, at, take);
		nseg++;
		rem -= take;
	}

	if (rem != 0u) {
		for (uint32_t i = 0u; i < nseg; i++) {
			pool_release_locked(taken_u[i], taken_n[i]);
		}
		nami_kpi_mtx_unlock(g_pool_lock);
		return ENOMEM;
	}
	g_used_bytes += aligned;
	nami_kpi_mtx_unlock(g_pool_lock);

	for (uint32_t i = 0u; i < nseg; i++) {
		if (!taken_virgin[i]) {
			pool_zero_and_flush(taken_kva[i], lens[i]);
		}
	}
	if (nseg_out != NULL) {
		*nseg_out = nseg;
	}
	if (zeroed != NULL) {
		*zeroed = 1;
	}
	return 0;
}

void
mali_pool_free_sg(const uint64_t *pas, const uint64_t *lens, uint32_t nseg)
{
	if (pas == NULL || lens == NULL) {
		return;
	}
	for (uint32_t i = 0u; i < nseg; i++) {
		mali_pool_free(pas[i], lens[i]);
	}
}

uint64_t
mali_pool_avail(void)
{
	if (g_pool_lock == NULL) {
		return 0ULL;
	}
	nami_kpi_mtx_lock(g_pool_lock);
	uint64_t avail = (g_pool_cap_bytes > g_used_bytes) ? (g_pool_cap_bytes - g_used_bytes) : 0ULL;
	nami_kpi_mtx_unlock(g_pool_lock);
	return avail;
}

uint64_t
mali_pool_largest(void)
{
	if (g_pool_lock == NULL) {
		return 0ULL;
	}
	nami_kpi_mtx_lock(g_pool_lock);
	uint64_t largest = 0ULL;
	for (uint32_t i = 0u; i < g_nruns; i++) {
		uint64_t len = (uint64_t)g_runs[i].n << MALI_POOL_SHIFT;
		if (len > largest) {
			largest = len;
		}
	}
	if (largest == 0ULL && g_pool_cap_bytes > g_slab_bytes) {
		uint64_t grow_budget = g_pool_cap_bytes - g_slab_bytes;
		uint64_t cap = (g_grow_max_bytes != 0ULL && g_grow_max_bytes < MALI_POOL_SLAB_DEFAULT)
		    ? g_grow_max_bytes : MALI_POOL_SLAB_DEFAULT;
		largest = (grow_budget > cap) ? cap : grow_budget;
	}
	nami_kpi_mtx_unlock(g_pool_lock);
	return largest;
}

void
mali_pool_limits(uint32_t *cap_mb, uint32_t *reserve_mb)
{
	if (cap_mb != NULL) {
		*cap_mb = g_client_cap_mb;
	}
	if (reserve_mb != NULL) {
		*reserve_mb = g_reserve_mb;
	}
}

uint32_t
mali_pool_flags(void)
{
	return NAMI_GPU_POOL_FLAG_DRAINALL;
}

void
mali_pool_usage_mb(uint64_t *used_mb, uint64_t *cap_mb)
{
	if (g_pool_lock == NULL) {
		if (used_mb != NULL) {
			*used_mb = 0ULL;
		}
		if (cap_mb != NULL) {
			*cap_mb = 0ULL;
		}
		return;
	}
	nami_kpi_mtx_lock(g_pool_lock);
	if (used_mb != NULL) {
		*used_mb = g_used_bytes >> 20;
	}
	if (cap_mb != NULL) {
		*cap_mb = g_pool_cap_bytes >> 20;
	}
	nami_kpi_mtx_unlock(g_pool_lock);
}
