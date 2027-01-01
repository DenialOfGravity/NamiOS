/*
 * NamiOS GPU surface coherency & pool hot-path interface (SYS-12 step 6).
 *
 * Used by general iokit/SweetSurface{,Coh}.cpp; registered once at boot by
 * qcom/sweet_gpu.c. Single acquire pointer read, no locks or lookups.
 */
#ifndef _NAMI_GPU_H_
#define _NAMI_GPU_H_

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <sys/errno.h>
#include "nami_abi.h"

#ifdef __cplusplus
typedef class IOMemoryDescriptor nami_gpu_iomd_t;
extern "C" {
#else
typedef struct IOMemoryDescriptor nami_gpu_iomd_t;
#endif

#define NAMI_GPU_SURFACE_OPS_ABI_VERSION 1u
#define NAMI_GPU_SURFACE_MEM_OPS_ABI_VERSION 1u
#define NAMI_GPU_PM_OPS_ABI_VERSION      1u
#define NAMI_GPU_CAPS_ABI_VERSION        1u
#define NAMI_GPU_ACCEL_OPS_ABI_VERSION   1u

struct nami_gpu_surface_ops {
	NAMI_ABI_HEADER;
	bool     (*fence_done)(uint32_t fence);
	int      (*wait_fence_ns)(uint32_t fence, uint64_t timeout_ns);
	unsigned (*submit_ring)(void);
	int      (*pool_alloc)(uint64_t bytes, uint64_t *pa);
	void     (*prewake)(int why);
};

extern const struct nami_gpu_surface_ops *nami_gpu_surf_ops_ptr;

int nami_gpu_surface_register(const struct nami_gpu_surface_ops *ops);

/*
 * For a caller that found no pool yet (nami_gpu_pool_alloc: ENODEV, which is not out of memory). fn(ctx) runs once,
 * in thread context with no lock held: at once when a pool is there, else from the registration of the driver that
 * brings it. Never, without such a driver. Asking again with the same fn and ctx adds nothing. 0 or ENOSPC.
 */
int nami_gpu_pool_on_ready(void (*fn)(void *), void *ctx);

/*
 * GPU imports of an IOSurface whose purgeable backing is emptied and refilled (GPU-23, GPU-43; SYS-58).
 * A table of its own since SYS-58, when a new member in nami_gpu_surface_ops would have had every released GPU
 * kext's table refused (tables may grow since SYS-62).
 */
struct nami_gpu_surface_mem_ops {
	NAMI_ABI_HEADER;
	/* Unmap the GPU imports of surf_pa before its pages go. Returns how many. */
	uint32_t (*evict)(uint32_t surf_id, uint64_t surf_pa, uint64_t token);
	/* Map the imports evicted under token to mem, at their old GPU addresses. Returns how many. */
	uint32_t (*reback)(uint32_t surf_id, nami_gpu_iomd_t *mem, uint64_t surf_pa, uint64_t token);
};

int      nami_gpu_surface_mem_register(const struct nami_gpu_surface_mem_ops *ops);
uint32_t nami_gpu_surface_evict(uint32_t surf_id, uint64_t surf_pa, uint64_t token);
uint32_t nami_gpu_surface_reback(uint32_t surf_id, nami_gpu_iomd_t *mem, uint64_t surf_pa, uint64_t token);

/* Optional GPU power-management / thermal cap / DMA-pool free ops (SYS-34). */
struct nami_gpu_pm_ops {
	NAMI_ABI_HEADER;
	void (*bus_pm_tick)(void);
	void (*dcvs_boost)(int why);
	int  (*level_cap)(unsigned max_lvl);
	void (*pool_free)(uint64_t pa, uint64_t bytes);
};

int  nami_gpu_pm_register(const struct nami_gpu_pm_ops *ops);
void nami_gpu_bus_pm_tick(void);
void nami_gpu_dcvs_boost(int why);
int  nami_gpu_level_cap(unsigned max_lvl);
void nami_gpu_pool_free(uint64_t pa, uint64_t bytes);

/*
 * Vendor-neutral hardware GPU capabilities (SYS-18).
 *
 * Populated by the active GPU driver (e.g. qcom/sweet_a6xx.c from the A6xx
 * catalog) via nami_gpu_caps_register(), published on IOAcceleratorES by the
 * accelerator service via nami_gpu_caps_set_observer(), and exposed read-only
 * via the `nami.gpu.caps` sysctl. Keeps layer calls strictly one-way.
 */
#define NAMI_GPU_CAP_UBWC               (1u << 0)  /* Qualcomm hardware UBWC compression */
#define NAMI_GPU_CAP_XR10               (1u << 1)  /* extended-range 10-bit formats */
#define NAMI_GPU_CAP_ASTC               (1u << 2)  /* hardware ASTC texture decompression */
#define NAMI_GPU_CAP_NONUNIFORM_TG      (1u << 3)  /* non-uniform compute threadgroups */
#define NAMI_GPU_CAP_3D                 (1u << 4)  /* 3D caps (swizzle, cube array, MSAA depth/stencil resolve, layered, multi-viewport) */
#define NAMI_GPU_CAP_AFBC               (1u << 5)  /* ARM Frame Buffer Compression (Mali / Immortalis) */
#define NAMI_GPU_CAP_AFRC               (1u << 6)  /* ARM Fixed-Rate Compression */
#define NAMI_GPU_CAP_DCC                (1u << 7)  /* AMD Delta Color Compression (Exynos Xclipse / RDNA) */
#define NAMI_GPU_CAP_COHERENT_DMA       (1u << 8)  /* Hardware-coherent GPU DMA (ACE-Lite / CCI / CMN) */

#define NAMI_GPU_NAME_MAX               64

struct nami_gpu_caps {
	NAMI_ABI_HEADER;
	uint32_t valid;                         /* non-zero once populated by an active GPU driver */
	uint32_t chip_id;                       /* vendor chip ID (e.g. 0x06020000 for Adreno 620) */
	char     gpu_name[NAMI_GPU_NAME_MAX];   /* human-readable GPU model name */
	uint32_t max_threads_per_threadgroup;   /* compute threads per threadgroup */
	uint32_t max_threadgroup_memory;        /* threadgroup/shared memory bytes */
	uint32_t min_linear_texture_alignment;  /* minimum linear texture alignment bytes */
	uint32_t sample_count_mask;             /* bit N set => N-sample MSAA supported (e.g. (1<<1)|(1<<2)|(1<<4)) */
	uint64_t max_buffer_length;             /* maximum single buffer allocation bytes */
	uint32_t hw_feature_flags;              /* NAMI_GPU_CAP_* bitmask */
	uint32_t gmem_bytes;                    /* on-chip tile memory bytes */
	uint32_t max_viewport_count;            /* hardware viewport/scissor array count */
	uint32_t reserved0;                     /* explicit pad matching pre-SYS-67 120-byte layout */
	/* SYS-67: optional tail-appended hardware geometry & surface modifier metadata (0 = absent/default) */
	uint64_t gmem_base;                     /* on-chip tile memory GPU base address (e.g. 0x100000) */
	uint64_t uche_trap_base;                /* UCHE trap base GPU address (e.g. 0x1fffffffff000ULL) */
	uint32_t highest_bank_bit;              /* DDR bank bit for tiling/UBWC (e.g. 14 on A620/A618, 15 on A640) */
	uint32_t ubwc_swizzle;                  /* UBWC swizzle mask (e.g. 0x6 for level 2+3) */
	uint32_t macrotile_mode;                /* 0 = 4-channel, 1 = 8-channel */
	uint32_t ubwc_version;                  /* UBWC encoder version (e.g. 2 or 3) */
	uint32_t surface_mod;                   /* preferred compressed scanout NAMI_DISP_MOD_* (0 = none) */
	uint32_t surface_mod_fourcc;            /* 4-byte vendor metadata tag (e.g. 'UBWC' = 0x43574255u) */
};

extern uint32_t nami_gpu_hw_flags;

static inline bool
nami_gpu_is_coherent_dma(void)
{
	return (__atomic_load_n(&nami_gpu_hw_flags, __ATOMIC_ACQUIRE) & NAMI_GPU_CAP_COHERENT_DMA) != 0u;
}

typedef void (*nami_gpu_caps_observer_t)(const struct nami_gpu_caps *caps);

int  nami_gpu_caps_register(const struct nami_gpu_caps *caps);
bool nami_gpu_caps_get(struct nami_gpu_caps *out);
void nami_gpu_caps_set_observer(nami_gpu_caps_observer_t fn);
void nami_gpu_caps_format(const struct nami_gpu_caps *caps, char *buf, size_t len);

/*
 * Vendor-neutral GPU device-info & accelerator backend interface (SYS-67).
 *
 * Consumed by generic iokit/Kernel/arm/nami/NamiAccelerator.cpp and registered
 * once at boot by the active GPU driver kext (e.g. QcomAdrenoA6xx) via
 * nami_gpu_accel_register(). Keeps layer calls strictly one-way and lets any
 * GPU kext advertise GetDeviceInfo geometry, surface-modifier metadata, and
 * coherent-DMA capabilities without editing generic IOKit code.
 */
#define NAMI_GPU_POOL_FLAG_DRAINALL      (1u << 0) /* drain other clients' reuse caches before OOM */
#define NAMI_GPU_POOL_FLAG_LOG           (1u << 1) /* verbose 32 MB pool boundary logging */

struct nami_gpu_device_info {
	uint32_t chip_id;
	uint32_t gmem_bytes;
	uint64_t gmem_base;
	uint64_t uche_trap_base;
	uint32_t highest_bank_bit;
	uint32_t ubwc_swizzle;
	uint32_t macrotile_mode;
	uint32_t ubwc_version;
	uint32_t device_flags;          /* NativeAdrenoDevice* flags (0 => ClientIova default) */
	uint32_t surface_mod;           /* preferred compressed scanout NAMI_DISP_MOD_* (0 = linear only) */
	uint32_t surface_mod_fourcc;    /* 4-byte vendor metadata tag (e.g. 'UBWC', 'AFBC') */
	uint32_t reserved;
};

struct nami_gpu_accel_ops {
	NAMI_ABI_HEADER;
	int      (*window_alloc)(uint64_t *base, uint64_t *size);
	void     (*window_free)(uint64_t base);
	int      (*map_at_prot)(uint64_t iova, const uint64_t *pages, uint32_t npages, uint32_t permissions);
	void     (*unmap_at)(uint64_t iova, uint64_t len);
	uint32_t (*submit_v2)(const uint64_t *iova, const uint32_t *dwords, unsigned n, uint32_t flags, bool *busy);
	unsigned (*submit_ring_for)(uint32_t submit_flags);
	bool     (*check_throttled)(int pid, unsigned ring);
	unsigned (*ibmax)(void);
	void     (*event_signal_on_fence)(void *ev, uint64_t value, uint32_t fence);
	void     (*event_drain_done)(void);
	bool     (*lost)(uint64_t *epoch, uint32_t last_fence);
	bool     (*lost_spare)(uint64_t *epoch, uint32_t last_fence, int self_pid, uint32_t *spared);
	uint64_t (*recoveries)(void);
	uint64_t (*suspends)(void);
	uint64_t (*timestamp)(void);
	int      (*pool_alloc_owned_quiet)(uint64_t bytes, uint64_t *pa, int owner, int *zeroed, bool quiet);
	int      (*pool_alloc_sg)(uint64_t bytes, uint64_t *pas, uint64_t *lens, uint32_t max_segs,
	             uint32_t *nseg_out, int owner, int *zeroed);
	void     (*pool_free_sg)(const uint64_t *pas, const uint64_t *lens, uint32_t nseg);
	uint64_t (*pool_avail)(void);
	uint64_t (*pool_largest)(void);
	void     (*pool_limits)(uint32_t *cap_mb, uint32_t *reserve_mb);
	uint32_t (*pool_flags)(void);
	bool     (*get_device_info)(struct nami_gpu_device_info *out);
};

extern const struct nami_gpu_accel_ops *nami_gpu_accel_ops_ptr;

int nami_gpu_accel_register(const struct nami_gpu_accel_ops *ops);

static inline const struct nami_gpu_accel_ops *
nami_gpu_accel(void)
{
	return __atomic_load_n(&nami_gpu_accel_ops_ptr, __ATOMIC_ACQUIRE);
}

/* Generic IOAcceleratorES client hooks called by GPU driver kexts (SYS-67). */
void     nami_gpu_accel_clients_log(void);
uint64_t nami_gpu_accel_reuse_drain_all(void);
uint64_t nami_gpu_accel_reclaim_idle(uint64_t target_bytes, bool force_all, bool include_system, bool manual);
void     nami_gpu_accel_reclaim_stats(char *buf, size_t len);
void     nami_gpu_accel_gpustats(int on, uint32_t dev, uint32_t ren, uint32_t til,
             uint64_t inuse, uint64_t alloc, uint64_t rec);

#ifndef KERNEL
void nami_gpu_reset_for_test(void);
#endif

/*
 * Scanout services of the GPU driver, used by the display driver (SYS-62).
 *
 * The GPU driver draws the display's frames (scale, fit, composite) into panel buffers it owns and chooses which
 * one is scanned out; the display driver does the register writes of a flip (nami_display_gpu_ops in
 * nami_display.h). Registered once at boot and never replaced. A member that is NULL, or no table at all, means
 * "no GPU": the caller keeps its CPU path.
 *
 * All members are called from thread context. The GPU driver takes its own lock; a caller may hold its own
 * (display-side) locks only around surface_find, last_fence, wait_fence_soft, frame_shown, front_address,
 * is_scanout_address and flip_count, which never call back into the display driver.
 * Pointers are used before the call returns, never kept.
 */
#define NAMI_GPU_SCANOUT_OPS_ABI_VERSION 1u

/* surface_import(): the caller cycles through several frames of several layers, so keep more of them mapped */
#define NAMI_GPU_IMPORT_LAYERED         (1u << 0)

/* composite() flags */
#define NAMI_GPU_COMPOSITE_PREMUL       (1u << 0)  /* layers above the first are premultiplied */
#define NAMI_GPU_COMPOSITE_TRIPLE       (1u << 1)  /* a third panel buffer may be used */

/* frame_stats() groups */
#define NAMI_GPU_STATS_LATENCY          (1u << 0)  /* present -> drawn and SwapEnd -> drawn */
#define NAMI_GPU_STATS_COMPOSITE        (1u << 1)

/* One imported surface drawn scaled to fit the panel. Pixels, bytes and panel pixels. */
struct nami_gpu_frame {
	int       surface;          /* from surface_find()/surface_import() */
	uintptr_t kva;              /* clean the CPU cache through it first (0: no clean) */
	uint32_t  offset, width, height, pitch;
	uint32_t  panel_pitch;
	uint32_t  corner_radius;    /* 0: square corners */
	uint64_t  swap_abs;         /* when the frame was handed over (statistics), 0: unknown */
};

/* Where present() put the frame, panel pixels. */
struct nami_gpu_rect {
	uint32_t x, y, width, height;
};

/* One layer of a composite. */
struct nami_gpu_layer {
	int       surface;
	uintptr_t kva;                  /* clean through it first (0: no clean) */
	uint32_t  offset, width, height, pitch;
	uint32_t  sx, sy, sw, sh;       /* source rectangle, surface pixels */
	uint32_t  dx, dy, dw, dh;       /* destination rectangle, panel pixels */
	uint32_t  blend;                /* 0 copy, 1 source-over */
	uint32_t  compressed;           /* the surface is in the display's compressed layout: */
	uint32_t  meta_offset, meta_pitch;
	uint32_t  data_offset, data_pitch;
};

/* One frame of several layers, layer 0 first and covering the panel. */
struct nami_gpu_composite {
	const struct nami_gpu_layer *layers;
	uint32_t nlayers;
	uint32_t panel_pitch;
	uint32_t corner_radius;         /* 0: square corners */
	uint32_t flags;                 /* NAMI_GPU_COMPOSITE_* */
	uint64_t swap_abs;              /* as nami_gpu_frame.swap_abs */
};

/* Counters since the last call of their group. All zero when the GPU is busy. */
struct nami_gpu_scanout_stats {
	uint64_t latency_abs, latency_n;        /* present queued -> drawn */
	uint64_t visible_abs, visible_n;        /* swap_abs -> drawn */
	uint32_t comp_landed, comp_gpu_us, comp_land_us;
	uint32_t comp_flip_wait, comp_slot_busy, comp_third_buffer;
};

struct nami_gpu_scanout_ops {
	NAMI_ABI_HEADER;
	bool     (*ready)(void);
	/* The display's surfaces mapped for the GPU, by a key the caller chooses. find/import: a handle, or -1. */
	int      (*surface_find)(uint64_t key);
	int      (*surface_import)(uint64_t key, const uint64_t *pages, uint32_t npages, uint32_t page_size,
	    uint32_t flags);
	void     (*surface_drop)(uint64_t key);
	/* 0 queued, 1 busy (try again at the next tick), -1 not possible */
	int      (*present)(const struct nami_gpu_frame *frame, struct nami_gpu_rect *placed);
	int      (*composite)(const struct nami_gpu_composite *frame);
	/* Neither blocks (both skip when the GPU is locked). flip_ready: show a finished back buffer now.
	 * poll: note landed frames; true while one is still out. */
	void     (*flip_ready)(void);
	bool     (*poll)(void);
	bool     (*busy)(void);                                 /* a frame still on its way, no lock */
	void     (*frame_stats)(struct nami_gpu_scanout_stats *out, uint32_t groups);
	uint32_t (*last_fence)(int pid);                        /* a process's last fence; pid < 0: anyone's */
	int      (*wait_fence_soft)(uint32_t fence, unsigned ms);       /* 0 done, -1 not yet; never resets */
	void     (*frame_shown)(uint32_t seq);                  /* number of the frame now on screen */
	uint64_t (*front_address)(void);                        /* physical address of the scanned panel buffer */
	bool     (*is_scanout_address)(uint64_t pa);            /* one of the GPU's panel buffers */
	uint64_t (*flip_count)(void);
	/* Back to the first panel buffer for the CPU path. blanked: only forget the state, the panel is off. */
	void     (*show_front)(bool blanked);
	int      (*cpu_target)(uint64_t *pa);                   /* panel buffer for a CPU copy; 1: none yet */
	void     (*cpu_show)(void);                             /* show what cpu_target() named */
	void     (*stats_publish)(void);                        /* publish GPU statistics now */
};

extern const struct nami_gpu_scanout_ops *nami_gpu_scanout_ops_ptr;

int nami_gpu_scanout_register(const struct nami_gpu_scanout_ops *ops);

static inline const struct nami_gpu_scanout_ops *
nami_gpu_scanout(void)
{
	return __atomic_load_n(&nami_gpu_scanout_ops_ptr, __ATOMIC_ACQUIRE);
}

static inline bool
nami_gpu_fence_done(uint32_t fence)
{
	const struct nami_gpu_surface_ops *ops = __atomic_load_n(&nami_gpu_surf_ops_ptr, __ATOMIC_ACQUIRE);
	return (ops != NULL && ops->fence_done != NULL) ? ops->fence_done(fence) : true;
}

static inline int
nami_gpu_wait_fence_ns(uint32_t fence, uint64_t timeout_ns)
{
	const struct nami_gpu_surface_ops *ops = __atomic_load_n(&nami_gpu_surf_ops_ptr, __ATOMIC_ACQUIRE);
	return (ops != NULL && ops->wait_fence_ns != NULL) ? ops->wait_fence_ns(fence, timeout_ns) : 0;
}

static inline unsigned
nami_gpu_submit_ring(void)
{
	const struct nami_gpu_surface_ops *ops = __atomic_load_n(&nami_gpu_surf_ops_ptr, __ATOMIC_ACQUIRE);
	return (ops != NULL && ops->submit_ring != NULL) ? ops->submit_ring() : 0;
}

static inline int
nami_gpu_pool_alloc(uint64_t bytes, uint64_t *pa)
{
	const struct nami_gpu_surface_ops *ops = __atomic_load_n(&nami_gpu_surf_ops_ptr, __ATOMIC_ACQUIRE);
	if (ops == NULL || ops->pool_alloc == NULL) {
		if (pa != NULL) {
			*pa = 0;
		}
		return ENODEV;
	}
	return ops->pool_alloc(bytes, pa);
}

static inline void
nami_gpu_prewake(int why)
{
	const struct nami_gpu_surface_ops *ops = __atomic_load_n(&nami_gpu_surf_ops_ptr, __ATOMIC_ACQUIRE);
	if (ops != NULL && ops->prewake != NULL) {
		ops->prewake(why);
	}
}

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_GPU_H_ */
