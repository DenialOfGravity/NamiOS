/*
 * The GPU as Metal sees it. Metal.framework (MTLRegisterDevices) iterates
 * IOServiceMatching("IOAcceleratorES"), loads
 * /System/Library/Extensions/<MetalPluginName>.bundle, takes the class named
 * MetalPluginClassName (a subclass of Metal's _MTLDevice) and calls
 * -initWithAcceleratorPort: with the service. NamiAccelerator publishes
 * itself under that class name with the properties that point Metal at
 * SweetMetal.bundle (phone/metal), whose device drives the Adreno 640
 * through bsd/dev/sweet_gpu.c.
 *
 * Boot-arg sweetmtl=1 publishes it; without it Metal finds no device and
 * Core Animation keeps its software renderer.
 *
 * User client (IOServiceOpen type 0), scalar in/out:
 *   0 info            -> [gpu_id, chip_id, ready]
 *   1 buffer alloc    [size] -> [handle, gpu_va, size]  zeroed, wired, cleaned; map it into the task
 *                     with IOConnectMapMemory64(type = handle): cacheable, so userland does the cache
 *                     maintenance (the GPU does not snoop)
 *   2 buffer free     [handle]                          (GPU VA and handle are reused)
 *   3 surface import  [IOSurface id] -> [handle, gpu_va, size]  the surface's pages, wired
 *   4 submit          [ib_gpu_va, dwords, timeout_ms] -> [fence]  runs the IB and waits for it
 *   6 submit async    [ib_gpu_va, dwords] -> [fence]      queued, not waited for (fence 0: GPU not usable)
 *   7 wait fence      [fence, timeout_ms]               0, or timeout (the GPU is recovered)
 *   5 cache flush     [handle, offset, length]  clean+invalidate through the kernel mapping: before
 *                     a submit for what the CPU wrote, after it for what the CPU will read
 *                     (sys_dcache_flush does nothing on iOS: Apple GPUs are coherent)
 * Buffers belong to the client and go with it.
 *
 * v2 (IOServiceOpen type 0x4147 or 2): the NativeAdreno ABI v1 (SweetGPUABI.h) that Turnip's darwin
 * backend speaks (work/turnip, tu_knl_darwin.cc): struct methods, either selector = method or tunnelled
 * as {'NTNL', method, payload} through any selector. The client picks GPU addresses inside its own
 * 4 GB window; buffers are write-combined for the CPU (pageable IOBufferMemoryDescriptors with the WC
 * cache mode: their own VM object, so every alias of the pages agrees), non-cacheable for the GPU;
 * imports pin the client's own pages (IOSurfaces), whose CPU caches the client maintains itself
 * (EL0 dc civac: SCTLR_EL1.UCI is set). Submits take up to 16 IBs (msm's a6xx_submit wrapping).
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <pexpert/arm64/nami_board.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMultiMemoryDescriptor.h>
#include <pexpert/pexpert.h>
#include "NamiSurface.h"
#include "NamiGPUABI.h"
#include "NamiTrace.h"     /* 0994 */
#include "nami_gpu.h"
#include "nami_display.h"
#include <sys/errno.h>
#define SWEET_V2_SUBMIT_FLAGS   (NativeAdrenoAbiSubmitWritesDisplay | NativeAdrenoAbiSubmitSurfaceMask | \
                                 NativeAdrenoAbiSubmitBoListFlag | NativeAdrenoAbiSubmitKernelCoherent | \
                                 NativeAdrenoAbiSubmitPriorityMask | NativeAdrenoAbiSubmitEventListFlag)  /* 1104; 1105; 1258; 1314; GPU-54: + priority + shared events */
#define SWEET_V2_HOLD_MAX       128     /* 1258: surfaces held per submission (more: counted, not held) */
#define SWEET_V2_IB_HW          128     /* 1038: = A6_SUBMIT_MAX_HW (bsd/dev/sweet_a6xx.h) */
#define SWEET_V2_MAX_QUEUES     128     /* GPU-54: per-client tracked priority queues (IDs 1..128) */

extern "C" {
void proc_selfname(char *buf, int size);
int proc_selfpid(void);
void flush_dcache64(addr64_t addr, unsigned count, int phys);
}

/* SYS-67: generic wrappers over core/nami_gpu.h nami_gpu_accel_ops (zero direct qcom/ calls). */
static inline int
accel_window_alloc(uint64_t *base, uint64_t *size)
{
	const struct nami_gpu_accel_ops *ops = nami_gpu_accel();
	return (ops != NULL && ops->window_alloc != NULL) ? ops->window_alloc(base, size) : ENODEV;
}

static inline void
accel_window_free(uint64_t base)
{
	const struct nami_gpu_accel_ops *ops = nami_gpu_accel();
	if (ops != NULL && ops->window_free != NULL) {
		ops->window_free(base);
	}
}

static inline int
accel_map_at_prot(uint64_t iova, const uint64_t *pages, uint32_t npages, uint32_t permissions)
{
	const struct nami_gpu_accel_ops *ops = nami_gpu_accel();
	return (ops != NULL && ops->map_at_prot != NULL) ? ops->map_at_prot(iova, pages, npages, permissions) : ENODEV;
}

static inline void
accel_unmap_at(uint64_t iova, uint64_t len)
{
	const struct nami_gpu_accel_ops *ops = nami_gpu_accel();
	if (ops != NULL && ops->unmap_at != NULL) {
		ops->unmap_at(iova, len);
	}
}

static inline uint32_t
accel_submit_v2(const uint64_t *iova, const uint32_t *dwords, unsigned n, uint32_t flags, bool *busy)
{
	const struct nami_gpu_accel_ops *ops = nami_gpu_accel();
	return (ops != NULL && ops->submit_v2 != NULL) ? ops->submit_v2(iova, dwords, n, flags, busy) : 0u;
}

static inline unsigned
accel_submit_ring_for(uint32_t submit_flags)
{
	const struct nami_gpu_accel_ops *ops = nami_gpu_accel();
	return (ops != NULL && ops->submit_ring_for != NULL) ? ops->submit_ring_for(submit_flags) : 0u;
}

static inline bool
accel_check_throttled(int pid, unsigned ring)
{
	const struct nami_gpu_accel_ops *ops = nami_gpu_accel();
	return (ops != NULL && ops->check_throttled != NULL) ? ops->check_throttled(pid, ring) : false;
}

static inline unsigned
accel_ibmax(void)
{
	const struct nami_gpu_accel_ops *ops = nami_gpu_accel();
	return (ops != NULL && ops->ibmax != NULL) ? ops->ibmax() : NativeAdrenoAbiMaxBuffers;
}

static inline void
accel_event_signal_on_fence(void *ev, uint64_t value, uint32_t fence)
{
	const struct nami_gpu_accel_ops *ops = nami_gpu_accel();
	if (ops != NULL && ops->event_signal_on_fence != NULL) {
		ops->event_signal_on_fence(ev, value, fence);
	} else if (ev != NULL) {
		nami_shared_event_release(ev);
	}
}

static inline void
accel_event_drain_done(void)
{
	const struct nami_gpu_accel_ops *ops = nami_gpu_accel();
	if (ops != NULL && ops->event_drain_done != NULL) {
		ops->event_drain_done();
	}
}

static inline bool
accel_lost(uint64_t *epoch, uint32_t last_fence)
{
	const struct nami_gpu_accel_ops *ops = nami_gpu_accel();
	return (ops != NULL && ops->lost != NULL) ? ops->lost(epoch, last_fence) : false;
}

static inline bool
accel_lost_spare(uint64_t *epoch, uint32_t last_fence, int self_pid, uint32_t *spared)
{
	const struct nami_gpu_accel_ops *ops = nami_gpu_accel();
	return (ops != NULL && ops->lost_spare != NULL) ? ops->lost_spare(epoch, last_fence, self_pid, spared) : false;
}

static inline uint64_t
accel_recoveries(void)
{
	const struct nami_gpu_accel_ops *ops = nami_gpu_accel();
	return (ops != NULL && ops->recoveries != NULL) ? ops->recoveries() : 0ULL;
}

static inline uint64_t
accel_suspends(void)
{
	const struct nami_gpu_accel_ops *ops = nami_gpu_accel();
	return (ops != NULL && ops->suspends != NULL) ? ops->suspends() : 0ULL;
}

static inline uint64_t
accel_timestamp(void)
{
	const struct nami_gpu_accel_ops *ops = nami_gpu_accel();
	return (ops != NULL && ops->timestamp != NULL) ? ops->timestamp() : 0ULL;
}

static inline int
accel_pool_alloc_owned_quiet(uint64_t bytes, uint64_t *pa, int owner, int *zeroed, bool quiet)
{
	const struct nami_gpu_accel_ops *ops = nami_gpu_accel();
	return (ops != NULL && ops->pool_alloc_owned_quiet != NULL)
	    ? ops->pool_alloc_owned_quiet(bytes, pa, owner, zeroed, quiet) : ENODEV;
}

static inline int
accel_pool_alloc_sg(uint64_t bytes, uint64_t *pas, uint64_t *lens, uint32_t max_segs, uint32_t *nseg_out, int owner, int *zeroed)
{
	const struct nami_gpu_accel_ops *ops = nami_gpu_accel();
	return (ops != NULL && ops->pool_alloc_sg != NULL)
	    ? ops->pool_alloc_sg(bytes, pas, lens, max_segs, nseg_out, owner, zeroed) : ENODEV;
}

static inline void
accel_pool_free_sg(const uint64_t *pas, const uint64_t *lens, uint32_t nseg)
{
	const struct nami_gpu_accel_ops *ops = nami_gpu_accel();
	if (ops != NULL && ops->pool_free_sg != NULL) {
		ops->pool_free_sg(pas, lens, nseg);
	}
}

static inline uint64_t
accel_pool_avail(void)
{
	const struct nami_gpu_accel_ops *ops = nami_gpu_accel();
	return (ops != NULL && ops->pool_avail != NULL) ? ops->pool_avail() : 0ULL;
}

static inline uint64_t
accel_pool_largest(void)
{
	const struct nami_gpu_accel_ops *ops = nami_gpu_accel();
	return (ops != NULL && ops->pool_largest != NULL) ? ops->pool_largest() : 0ULL;
}

static inline void
accel_pool_limits(uint32_t *cap_mb, uint32_t *reserve_mb)
{
	const struct nami_gpu_accel_ops *ops = nami_gpu_accel();
	if (ops != NULL && ops->pool_limits != NULL) {
		ops->pool_limits(cap_mb, reserve_mb);
	} else {
		if (cap_mb != NULL) {
			*cap_mb = 0;
		}
		if (reserve_mb != NULL) {
			*reserve_mb = 0;
		}
	}
}

static inline uint32_t
accel_pool_flags(void)
{
	const struct nami_gpu_accel_ops *ops = nami_gpu_accel();
	return (ops != NULL && ops->pool_flags != NULL) ? ops->pool_flags() : 0u;
}

#define SWEET_V2_OPEN_TYPE      0x4147  /* the darwin backend's default ('AG', as the AGX plugin's) */
#define SWEET_V2_OPEN_DIRECT    2
#define SWEET_V2_TUNNEL         0x4e544e4cu     /* 'NTNL' */
#define SWEET_V2_MAX_BOS        65536
#define SWEET_V2_PAGEBUF        1024            /* 4K pages per sweet_gpu_map_at call */

/* One v2 buffer object (slot + 1 = handle = CPU-map token) */
#define SWEET_V2_SG_MAX         64              /* GPU-16: max physical chunks per SG pool BO */

/* One v2 buffer object (slot + 1 = handle = CPU-map token) */
struct SweetV2BO {
	IOMemoryDescriptor *md;         /* NULL: free slot */
	uint64_t bytes;                 /* 4K multiple, as asked */
	uint64_t iova;                  /* GPU address while mapped, else 0 */
	uint64_t pool_pa;               /* allocated (contiguous): its memory in the GPU pool */
	IOAddressRange *sg_ranges;      /* GPU-16: non-NULL when allocated via SG (sg_count chunks) */
	uint32_t sg_count;              /* GPU-16: 0 = contiguous pool_pa, >0 = sg_ranges[sg_count] */
	uint32_t permissions;           /* GPU-48 B6: mapped permissions (1=RO, 3=RW) */
	uint32_t align_log2;            /* GPU-48 B6: requested alignment log2 (12..24) */
	bool imported;                  /* the client's own pages (no CPU-map token) */
	bool readOnly;                  /* GPU-48 B6: imported pages could only be pinned read-only */
	bool evicted;                   /* GPU-23: imported volatile IOSurface emptied while handle live; iova, bytes and
	                                 * evictToken stay (GPU-43: sweet_mtl_reback_surface maps the new pages there) */
	uint64_t evictToken;            /* which emptying took the pages (surface ids are reused) */
	bool surfChecked;               /* 1258: looked up among the IOSurfaces (kern.sweet_surf_inuse != 0) */
	uint32_t surfId;                /* 1258: the IOSurface whose byte 0 the import starts at (0: none) ... */
	uint64_t surfPA;                /* ... and that byte's physical address (ids are reused: checked at each hold) */
	bool volatileState;             /* GPU-54 G4.2: marked Volatile via BoPurgeable (eligible for idle reclaim) */
	bool purged;                    /* GPU-54 G4.2: backing pages reclaimed & SMMU unmapped (state = Empty) */
	uint64_t volatileAbs;           /* GPU-54 G4.2: mach_absolute_time() when marked Volatile */
	uint32_t lastFence[NAMI_SURF_MAX_RINGS]; /* GPU-54 G4.2: newest GPU fence per ring that referenced this BO */
};

class IOAcceleratorES : public IOService {
	OSDeclareDefaultStructors(IOAcceleratorES);
};

OSDefineMetaClassAndStructors(IOAcceleratorES, IOService);

class NamiAccelerator : public IOAcceleratorES {
	OSDeclareDefaultStructors(NamiAccelerator);

public:
	IOService *probe(IOService *provider, SInt32 *score) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(NamiAccelerator, IOAcceleratorES);

static NamiAccelerator *sweet_mtl_service;     /* 1098: the published service, never released */

static void
sweet_accel_set_num(OSDictionary *d, const char *key, uint64_t v, unsigned bits)
{
	OSNumber *n = OSNumber::withNumber(v, bits);
	if (n != NULL) {
		d->setObject(key, n);
		n->release();
	}
}

/* SYS-18: publish vendor-neutral GPU hardware capabilities on IOAcceleratorES as `NamiGPUCaps`. */
static void
sweet_accel_publish_caps(const struct nami_gpu_caps *caps)
{
	if (sweet_mtl_service == NULL || caps == NULL || caps->valid == 0) {
		return;
	}
	OSDictionary *d = OSDictionary::withCapacity(12);
	if (d == NULL) {
		return;
	}
	sweet_accel_set_num(d, "chip-id", caps->chip_id, 32);
	if (caps->gpu_name[0] != '\0') {
		OSString *s = OSString::withCString(caps->gpu_name);
		if (s != NULL) {
			d->setObject("gpu-name", s);
			s->release();
		}
		sweet_mtl_service->setProperty("model", caps->gpu_name);
	}
	sweet_accel_set_num(d, "max-threads-per-threadgroup", caps->max_threads_per_threadgroup, 32);
	sweet_accel_set_num(d, "max-threadgroup-memory", caps->max_threadgroup_memory, 32);
	sweet_accel_set_num(d, "min-linear-texture-alignment", caps->min_linear_texture_alignment, 32);
	sweet_accel_set_num(d, "sample-count-mask", caps->sample_count_mask, 32);
	sweet_accel_set_num(d, "max-buffer-length", caps->max_buffer_length, 64);
	sweet_accel_set_num(d, "hw-feature-flags", caps->hw_feature_flags, 32);
	sweet_accel_set_num(d, "gmem-bytes", caps->gmem_bytes, 32);
	sweet_accel_set_num(d, "max-viewport-count", caps->max_viewport_count, 32);
	sweet_mtl_service->setProperty("NamiGPUCaps", d);
	d->release();
	IOLog("NAMI MTL: published NamiGPUCaps (%s chip 0x%08x flags 0x%x tg %u shmem %u align %u msaa 0x%x buf %lluMB vp %u)\n",
	    caps->gpu_name[0] ? caps->gpu_name : "Adreno",
	    caps->chip_id,
	    caps->hw_feature_flags,
	    caps->max_threads_per_threadgroup,
	    caps->max_threadgroup_memory,
	    caps->min_linear_texture_alignment,
	    caps->sample_count_mask,
	    (unsigned long long)(caps->max_buffer_length >> 20),
	    caps->max_viewport_count);
}

static void sweet_mtl_surface_mem_register(void);       /* with the functions it registers, below */

IOService *
NamiAccelerator::probe(IOService *provider, SInt32 *score)
{
	uint32_t on = 0;
	PE_parse_boot_argn("sweetmtl", &on, sizeof(on));
	return on ? IOService::probe(provider, score) : NULL;
}

bool
NamiAccelerator::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	/* SYS-67: read Metal plugin bundle & class from /chosen/nami-board, falling back to NamiMetal/NamiMetalDevice. */
	char metal_bundle[64];
	char metal_class[64];
	if (!nami_board_prop_str("metal-bundle", metal_bundle, sizeof(metal_bundle)) || metal_bundle[0] == '\0') {
		strlcpy(metal_bundle, "NamiMetal", sizeof(metal_bundle));
	} else {
		size_t blen = strlen(metal_bundle);
		if (blen > 7u && strcmp(metal_bundle + blen - 7u, ".bundle") == 0) {
			metal_bundle[blen - 7u] = '\0';
		}
		if (metal_bundle[0] == '\0') {
			strlcpy(metal_bundle, "NamiMetal", sizeof(metal_bundle));
		}
	}
	if (!nami_board_prop_str("metal-class", metal_class, sizeof(metal_class)) || metal_class[0] == '\0') {
		strlcpy(metal_class, "NamiMetalDevice", sizeof(metal_class));
	}
	const char *gpu_model = nami_board_gpu_model();
	setProperty("model", (gpu_model != NULL && gpu_model[0] != '\0') ? gpu_model : "NamiGPU");
	setProperty(kIOUserClientClassKey, "NamiAcceleratorUserClient");
	setProperty("MetalPluginName", metal_bundle);
	setProperty("MetalPluginClassName", metal_class);
	setProperty("IOGLBundleName", metal_bundle);
	sweet_mtl_service = this;
	nami_gpu_caps_set_observer(sweet_accel_publish_caps);
	sweet_mtl_surface_mem_register();               /* before registerService(): no client can exist yet */
	registerService();
	IOLog("NAMI MTL: IOAcceleratorES published (MetalPluginName %s, MetalPluginClassName %s)\n",
	    metal_bundle, metal_class);
	return true;
}

/* ---- user client ---- */

static uint32_t sweet_mtl_evict_surface(uint32_t surf_id, uint64_t surf_pa, uint64_t token);
static uint32_t sweet_mtl_reback_surface(uint32_t surf_id, IOMemoryDescriptor *mem, uint64_t surf_pa, uint64_t token);

class NamiAcceleratorUserClient : public IOUserClient {
	OSDeclareDefaultStructors(NamiAcceleratorUserClient);

	task_t   fTask;
	IOLock  *fLock;
	uint32_t fLastFence[NAMI_SURF_MAX_RINGS]; /* GPU-54: per-ring newest fence: waited for before memory is unmapped */
	uint32_t fLastAnyFence;                   /* most recent fence on any ring (for trace) */

	/* v2 */
	bool fV2;
	uint64_t fWinBase, fWinSize;    /* this connection's GPU addresses */
	SweetV2BO *fBO;
	uint32_t fBOCap;
	uint64_t *fPageBuf;
	uint64_t fEpoch[NAMI_SURF_MAX_RINGS]; /* GPU-54: per-ring GPU reset epochs seen */
	uint64_t fFaults;                     /* GPU resets that lost this client's work */
	uint64_t fQueueUsed[2];               /* GPU-54: bitmap for open queues 1..SWEET_V2_MAX_QUEUES (fLock) */
	uint8_t  fQueuePrio[SWEET_V2_MAX_QUEUES]; /* GPU-54: NativeAdrenoPriority* per open queue (fLock) */
	uint64_t fPoolBytes, fPoolPeak; /* GPU pool memory this client holds */
	uint64_t fImportBytes;          /* GPU-36: wired bytes pinned via BoImport */
	uint32_t fAllocs, fFrees, fImports, fImportFrees;	/* 0154: census for the holds line */
	uint32_t fV2Errors;                     /* 0928: refused v2 calls (the first 40 logged) */
	uint32_t fSpared, fImportRetries;       /* 0941: resets not reported (another's job), imports pinned on a retry */
	int fPid;
	char fName[32];
	bool fSystem;                   /* backboardd / SpringBoard: no pool cap, and the reserve is theirs */
	bool fCapLogged;
	uint32_t fRefused;              /* 1097: v2 allocations refused (cap, reserve or no pool block) */
	uint32_t fVolatileCount;        /* GPU-54 G4.2: live Volatile pool BOs owned by this client (fLock) */
	uint32_t fPurgedCount;          /* GPU-54 G4.2: Empty (reclaimed) pool BOs awaiting BoFree (fLock) */
	uint32_t fSubmitsInFlight;      /* GPU-54 G4.2: submits between submit_v2 and fLastFence update (atomic) */
	bool v2PoolAllowed(uint64_t len);
	friend void nami_gpu_accel_clients_log(void);
	friend uint64_t nami_gpu_accel_reuse_drain_all(void);
	friend uint64_t nami_gpu_accel_reclaim_idle(uint64_t target_bytes, bool force_all, bool include_system, bool manual);
	friend void nami_gpu_accel_reclaim_stats(char *buf, size_t len);
	friend uint32_t sweet_mtl_evict_surface(uint32_t surf_id, uint64_t surf_pa, uint64_t token);
	friend uint32_t sweet_mtl_reback_surface(uint32_t surf_id, IOMemoryDescriptor *mem, uint64_t surf_pa, uint64_t token);

	IOReturn v2Method(uint32_t method, const void *in, uint32_t inSize, void *out, uint32_t *outSize);
	IOReturn v2AllocBo(uint64_t bytes, uint32_t align_log2, uint32_t contiguous, uint64_t *handle_out, uint64_t *len_out);
	void v2QueryStatus(uint64_t *faults_out, uint64_t *suspends_out);
	SweetV2BO *v2Find(uint64_t handle);
	SweetV2BO *v2FindAny(uint64_t handle);
	uint64_t v2ReclaimOwnLocked(uint64_t target_bytes, bool force_all);
	IOReturn v2NewSlot(IOMemoryDescriptor *md, uint64_t bytes, bool imported, uint64_t *handle);
	void v2Release(SweetV2BO *bo);
	IOReturn v2MapPages(SweetV2BO *bo, uint64_t iova, uint32_t permissions); /* GPU-43/GPU-48 B6 */
	bool v2BoSurface(SweetV2BO *bo);         /* 1258 */
	uint32_t v2CollectSurfaces(const NativeAdrenoAbiSubmitBo *list, uint32_t count, bool listed, uint32_t *ids,
	    uint64_t *pas, uint8_t *writes);     /* 1258 */
	struct SweetV2HeldSurfaces {
		uint32_t ids[SWEET_V2_HOLD_MAX];
		uint64_t pas[SWEET_V2_HOLD_MAX];
		uint8_t  wr[SWEET_V2_HOLD_MAX];
		void    *surfs[SWEET_V2_HOLD_MAX];
		uint32_t n;
	};
	IOReturn v2SubmitOne(const NativeAdrenoAbiSubmit *rq, uint32_t nbuf,
	    const NativeAdrenoAbiSubmitBoList *bl, const NativeAdrenoAbiSubmitBo *bos,
	    const NativeAdrenoAbiSubmitEventList *el, const NativeAdrenoAbiSubmitEvent *evs,
	    SweetV2HeldSurfaces *held, bool preRetained, uint64_t *fence_out);
	/* 0156: freed pool buffers >= 1 MB kept for this client's next allocation of the same size (no new pool
	 * range, no 10 MB bzero per CoreAnimation intermediate); never shared across clients */
	struct { IOMemoryDescriptor *md; uint64_t pa, len; uint32_t seq; } fReuse[16];
	uint64_t fReuseBytes;
	uint32_t fReuseHits;
	uint32_t fReuseSeq;
	uint32_t fSgAllocs;
	void v2ReuseDrain(void);

public:
	bool initWithTask(task_t owningTask, void *securityID, UInt32 type) APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
	IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(NamiAcceleratorUserClient, IOUserClient);
#include "nami_surface.h"
#include "nami_gpu.h"

/*
 * redfin 1097: the open v2 clients (at most one per GPU window), for the pool dump (kern.sweet_gpu_pool_dump: who holds
 * what) and for taking every client's reuse cache back (0156 keeps up to 64 MB of freed >= 1 MB buffers per client,
 * counted as used by the pool) when an allocation finds no block. Lock order: sweet_mtl_reg_lock, then a client's fLock.
 */
#define SWEET_MTL_REG_MAX       64
static NamiAcceleratorUserClient *sweet_mtl_reg[SWEET_MTL_REG_MAX];
static IOLock *sweet_mtl_reg_lock;

/* GPU-54 G4.2: idle Volatile BO reclaim counters (read by nami.gpu.reclaim_stats). */
static uint64_t sweet_reclaim_sweeps;
static uint64_t sweet_reclaim_pressure_sweeps;
static uint64_t sweet_reclaim_manual_sweeps;
static uint64_t sweet_reclaim_bos;
static uint64_t sweet_reclaim_bytes;
static uint64_t sweet_reclaim_skipped_busy;
static uint64_t sweet_reclaim_skipped_mapped;

static bool
sweet_mtl_reg_ready(void)
{
	if (sweet_mtl_reg_lock == NULL) {
		IOLock *lock = IOLockAlloc();
		if (lock != NULL && !OSCompareAndSwapPtr(NULL, lock, (void * volatile *)&sweet_mtl_reg_lock)) {
			IOLockFree(lock);
		}
	}
	return sweet_mtl_reg_lock != NULL;
}

static void
sweet_mtl_registry_add(NamiAcceleratorUserClient *c)
{
	if (!sweet_mtl_reg_ready()) {
		return;
	}
	IOLockLock(sweet_mtl_reg_lock);
	for (unsigned i = 0; i < SWEET_MTL_REG_MAX; i++) {
		if (sweet_mtl_reg[i] == NULL) {
			sweet_mtl_reg[i] = c;
			break;
		}
	}
	IOLockUnlock(sweet_mtl_reg_lock);
}

static void
sweet_mtl_registry_remove(NamiAcceleratorUserClient *c)
{
	if (sweet_mtl_reg_lock == NULL) {
		return;
	}
	IOLockLock(sweet_mtl_reg_lock);
	for (unsigned i = 0; i < SWEET_MTL_REG_MAX; i++) {
		if (sweet_mtl_reg[i] == c) {
			sweet_mtl_reg[i] = NULL;
		}
	}
	IOLockUnlock(sweet_mtl_reg_lock);
}

/* One klog line per open v2 client (the end of sweet_gpu_pool_dump). Counters read without the client's lock. */
extern "C" void
nami_gpu_accel_clients_log(void)
{
	uint32_t cap, reserve, n = 0;
	accel_pool_limits(&cap, &reserve);
	if (sweet_mtl_reg_lock == NULL) {
		IOLog("SWEET MTL: pool clients: none yet (cap %u MB, reserve %u MB)\n", cap, reserve);
		return;
	}
	IOLockLock(sweet_mtl_reg_lock);
	for (unsigned i = 0; i < SWEET_MTL_REG_MAX; i++) {
		NamiAcceleratorUserClient *c = sweet_mtl_reg[i];
		if (c == NULL) {
			continue;
		}
		n++;
		IOLog("SWEET MTL: pool client %s[%d]%s: holds %llu MB (peak %llu), reuse cache %llu MB, allocs %u frees %u imports %u/%u, volatile %u purged %u, refused %u\n",
		    c->fName, c->fPid, c->fSystem ? " (system)" : "", c->fPoolBytes >> 20, c->fPoolPeak >> 20, c->fReuseBytes >> 20,
		    c->fAllocs, c->fFrees, c->fImports, c->fImportFrees, c->fVolatileCount, c->fPurgedCount, c->fRefused);
	}
	IOLockUnlock(sweet_mtl_reg_lock);
	IOLog("SWEET MTL: pool clients: %u open; cap %u MB per client%s, reserve %u MB\n", n, cap, cap == 0 ? " (none)" : "", reserve);
}

/* Every client's reuse cache back to the pool: the bytes given back. Callers hold no client lock. */
extern "C" uint64_t
nami_gpu_accel_reuse_drain_all(void)
{
	uint64_t got = 0;
	if (sweet_mtl_reg_lock == NULL) {
		return 0;
	}
	IOLockLock(sweet_mtl_reg_lock);
	for (unsigned i = 0; i < SWEET_MTL_REG_MAX; i++) {
		NamiAcceleratorUserClient *c = sweet_mtl_reg[i];
		if (c == NULL || c->fLock == NULL) {
			continue;
		}
		IOLockLock(c->fLock);
		got += c->fReuseBytes;
		c->v2ReuseDrain();
		IOLockUnlock(c->fLock);
	}
	IOLockUnlock(sweet_mtl_reg_lock);
	return got;
}

/* GPU-23: unmap and unwire any GPU BO imports backed by an IOSurface whose volatile backing is being emptied. */
static uint32_t
sweet_mtl_evict_surface(uint32_t surf_id, uint64_t surf_pa, uint64_t token)
{
	if (surf_id == 0 || sweet_mtl_reg_lock == NULL) {
		return 0;
	}
	uint32_t evicted = 0;
	IOLockLock(sweet_mtl_reg_lock);
	for (unsigned i = 0; i < SWEET_MTL_REG_MAX; i++) {
		NamiAcceleratorUserClient *c = sweet_mtl_reg[i];
		if (c == NULL || c->fLock == NULL) {
			continue;
		}
		IOLockLock(c->fLock);
		for (uint32_t j = 0; j < c->fBOCap; j++) {
			SweetV2BO *bo = &c->fBO[j];
			if (bo->md == NULL || !bo->imported) {
				continue;
			}
			if (!bo->surfChecked && surf_pa != 0) {
				IOByteCount seg = 0;
				uint64_t pa = bo->md->getPhysicalSegment(0, &seg, kIOMemoryMapperNone);
				if (pa == surf_pa) {
					bo->surfPA = pa;
					bo->surfId = surf_id;
					bo->surfChecked = true;
				}
			}
			if ((bo->surfId == surf_id && (surf_pa == 0 || bo->surfPA == surf_pa)) ||
			    (surf_pa != 0 && bo->surfPA == surf_pa)) {
				const uint64_t iova = bo->iova, bytes = bo->bytes;
				const uint32_t perms = bo->permissions, align = bo->align_log2;
				const bool ro = bo->readOnly;
				c->v2Release(bo);
				bo->evicted = true;
				bo->iova = iova;
				bo->bytes = bytes;
				bo->permissions = perms;
				bo->align_log2 = align;
				bo->readOnly = ro;
				bo->evictToken = token;
				evicted++;
			}
		}
		IOLockUnlock(c->fLock);
	}
	IOLockUnlock(sweet_mtl_reg_lock);
	return evicted;
}

/*
 * GPU-43: an emptied IOSurface has new pages (non-volatile again): the imports sweet_mtl_evict_surface took get them at
 * the GPU addresses they had. The client never closed those buffers and still names them: Core Image empties its scratch
 * surface after a render and refills it for the next, and that render faulted on the hole. The caller has written mem's
 * zeroes out of the CPU caches (the client may believe its lines clean).
 */
static uint32_t
sweet_mtl_reback_surface(uint32_t surf_id, IOMemoryDescriptor *mem, uint64_t surf_pa, uint64_t token)
{
	if (surf_id == 0 || mem == NULL || sweet_mtl_reg_lock == NULL) {
		return 0;
	}
	uint32_t mapped = 0;
	IOLockLock(sweet_mtl_reg_lock);
	for (unsigned i = 0; i < SWEET_MTL_REG_MAX; i++) {
		NamiAcceleratorUserClient *c = sweet_mtl_reg[i];
		if (c == NULL || c->fLock == NULL) {
			continue;
		}
		IOLockLock(c->fLock);
		for (uint32_t j = 0; j < c->fBOCap; j++) {
			SweetV2BO *bo = &c->fBO[j];
			if (!bo->evicted || bo->evictToken != token || bo->bytes > mem->getLength() ||
			    mem->prepare() != kIOReturnSuccess) {
				continue;
			}
			const uint64_t iova = bo->iova;
			const uint32_t perms = bo->readOnly ? 1u : (bo->permissions != 0 ? bo->permissions : 3u);
			mem->retain();
			bo->md = mem;
			bo->iova = 0;
			if (iova != 0 && c->v2MapPages(bo, iova, perms) != kIOReturnSuccess) {
				bo->md = NULL;
				bo->iova = iova;
				mem->complete();
				mem->release();
				IOLog("SWEET MTL: v2 %s: refilled surface %u not mapped again at 0x%llx\n", c->fName, surf_id, iova);
				continue;
			}
			bo->evicted = false;
			bo->imported = true;
			bo->surfId = surf_id;
			bo->surfPA = surf_pa;
			bo->surfChecked = true;
			c->fImports++;
			c->fImportBytes += bo->bytes;
			mapped++;
		}
		IOLockUnlock(c->fLock);
	}
	IOLockUnlock(sweet_mtl_reg_lock);
	return mapped;
}

static void
sweet_mtl_surface_mem_register(void)
{
	static const struct nami_gpu_surface_mem_ops ops = {
		NAMI_OPS_INIT(NAMI_GPU_SURFACE_MEM_OPS_ABI_VERSION, struct nami_gpu_surface_mem_ops),
		.evict = sweet_mtl_evict_surface,
		.reback = sweet_mtl_reback_surface,
	};
	(void)nami_gpu_surface_mem_register(&ops);
}

bool
NamiAcceleratorUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type)) {
		return false;
	}
	fTask = owningTask;
	fLock = IOLockAlloc();
	if (fLock == NULL) {
		return false;
	}
	if (type != SWEET_V2_OPEN_TYPE && type != SWEET_V2_OPEN_DIRECT) {
		return false;
	}
	fBOCap = 256;
	fBO = IONewZero(SweetV2BO, fBOCap);
	fPageBuf = IONew(uint64_t, SWEET_V2_PAGEBUF);
	if (fBO == NULL || fPageBuf == NULL || accel_window_alloc(&fWinBase, &fWinSize)) {
		IOLog("SWEET MTL: v2 client: no GPU window\n");
		return false;
	}
	uint64_t ep = accel_recoveries();
	for (uint32_t r = 0; r < NAMI_SURF_MAX_RINGS; r++) {
		fEpoch[r] = ep;
		fLastFence[r] = 0;
	}
	fLastAnyFence = 0;
	fQueueUsed[0] = fQueueUsed[1] = 0;
	bzero(fQueuePrio, sizeof(fQueuePrio));
	proc_selfname(fName, sizeof(fName));
	fSystem = !strcmp(fName, "backboardd") || !strcmp(fName, "SpringBoard");
	fPid = proc_selfpid();
	fV2 = true;
	sweet_mtl_registry_add(this);   /* 1097 */
	return true;
}

/*
 * The GPU pool is shared by every process (944 MB): one app must not take what the compositor needs. Others
 * hold at most sweetgpucap MB each (default 256) and never take the last sweetgpureserve MB (default 160),
 * which stay for backboardd and SpringBoard. A refused buffer is VK_ERROR_OUT_OF_DEVICE_MEMORY in Turnip.
 * GPU-45: a small buffer may go further into the reserve, to a quarter of it under 1 MB and to half of it up to 4 MB.
 * Its owner drops a draw or keeps a still picture when refused, and it takes little from the compositor.
 */
bool
NamiAcceleratorUserClient::v2PoolAllowed(uint64_t len)
{
	/* 1097: cap and reserve are kern.sweet_gpu_cap_mb / kern.sweet_gpu_reserve_mb (live; boot-args give the start values) */
	uint32_t cap_mb, reserve_mb;
	accel_pool_limits(&cap_mb, &reserve_mb);
	if (fSystem) {
		return true;
	}
	const uint64_t cap = (uint64_t)cap_mb << 20;
	const uint64_t reserve = ((uint64_t)reserve_mb << 20) / (len < (1ULL << 20) ? 4 : len <= (4ULL << 20) ? 2 : 1);
	const char *why = NULL;

	/* GPU-48 B1: protect fPoolBytes, fReuseBytes, and v2ReuseDrain() with fLock, then unlock BEFORE
	 * calling nami_gpu_accel_reuse_drain_all() to preserve strict lock order sweet_mtl_reg_lock -> c->fLock. */
	IOLockLock(fLock);
	if (cap_mb != 0 && fPoolBytes + fReuseBytes + len > cap) {
		/* GPU-36: charge fReuseBytes against cap_mb; drain own reuse cache first before refusing */
		if (fReuseBytes != 0 && fPoolBytes + len <= cap) {
			v2ReuseDrain();
		}
		/* GPU-54 G4.2: reclaim own idle Volatile BOs before hitting per-client cap */
		if (fPoolBytes + fReuseBytes + len > cap && fVolatileCount != 0) {
			__atomic_fetch_add(&sweet_reclaim_sweeps, 1ULL, __ATOMIC_RELAXED);
			__atomic_fetch_add(&sweet_reclaim_pressure_sweeps, 1ULL, __ATOMIC_RELAXED);
			(void)v2ReclaimOwnLocked((fPoolBytes + fReuseBytes + len) - cap, false);
		}
	}
	if (cap_mb != 0 && fPoolBytes + fReuseBytes + len > cap) {
		why = "its cap (nami.gpu.cap_mb)";
	}
	IOLockUnlock(fLock);

	if (why == NULL && accel_pool_avail() < len + reserve) {
		/* 1097: other clients' reuse caches count as used; give them back before refusing */
		if ((accel_pool_flags() & NAMI_GPU_POOL_FLAG_DRAINALL) != 0 &&
		    nami_gpu_accel_reuse_drain_all() != 0 &&
		    accel_pool_avail() >= len + reserve) {
			return true;
		}
		/* GPU-54 G4.2: sweep idle Volatile BOs from non-system clients before hitting compositor reserve */
		uint64_t avail_now = accel_pool_avail();
		if (avail_now < len + reserve &&
		    nami_gpu_accel_reclaim_idle((len + reserve) - avail_now, false, false, false) != 0 &&
		    accel_pool_avail() >= len + reserve) {
			return true;
		}
		why = "the compositor's reserve (kern.sweet_gpu_reserve_mb)";
	}
	if (why != NULL) {
		uint32_t refused = 0;
		uint64_t pool_bytes = 0;
		bool log_it = false;
		IOLockLock(fLock);
		fRefused++;
		refused = fRefused;
		pool_bytes = fPoolBytes;
		/* GPU-16: first 4, powers of 2 up to 4096, then every 65536th (prevents klog floods) */
		if (!fCapLogged || refused <= 4 || (refused <= 4096 && (refused & (refused - 1)) == 0) || (refused % 65536) == 0) {
			fCapLogged = true;
			log_it = true;
		}
		IOLockUnlock(fLock);
		if (log_it) {
			IOLog("SWEET MTL: v2 %s: %llu MB buffer refused #%u (holds %llu MB, %llu MB of the pool free, largest block %llu KB): %s\n",
			    fName, len >> 20, refused, pool_bytes >> 20, accel_pool_avail() >> 20, accel_pool_largest() >> 10, why);
		}
	}
	return why == NULL;
}

IOReturn
NamiAcceleratorUserClient::clientClose(void)
{
	terminate();
	return kIOReturnSuccess;
}

void
NamiAcceleratorUserClient::free(void)
{
	/*
	 * Submits are asynchronous: a client that exits (or crashes) may leave work queued. Unmapping its
	 * memory under the GPU would fault, or hand the VAs and pages to someone else while the GPU still
	 * writes them: wait for its last fence first.
	 */
	for (uint32_t r = 0; r < NAMI_SURF_MAX_RINGS; r++) {
		if (fLastFence[r] != 0 && nami_gpu_wait_fence_ns(fLastFence[r], 2000000000ULL)) {
			IOLog("SWEET MTL: client freed with ring %u fence 0x%x still pending\n", r, fLastFence[r]);
		}
	}
	accel_event_drain_done();       /* GPU-54 G1.4: fire completed shared-event signals before client teardown */
	nami_surface_gpu_kick();        /* 1258: its jobs have landed (or were reset): their surface holds go now */
	if (fV2) {
		sweet_mtl_registry_remove(this);        /* 1097: before anything it holds goes */
	}
	if (fBO != NULL) {
		IOLog("SWEET MTL: v2 %s closed (GPU pool: %llu MB held, peak %llu MB)\n", fName, fPoolBytes >> 20, fPoolPeak >> 20);
		for (uint32_t i = 0; i < fBOCap; i++) {
			v2Release(&fBO[i]);
		}
		v2ReuseDrain();
		IODelete(fBO, SweetV2BO, fBOCap);
		fBO = NULL;
	}
	if (fPageBuf != NULL) {
		IODelete(fPageBuf, uint64_t, SWEET_V2_PAGEBUF);
		fPageBuf = NULL;
	}
	if (fWinSize != 0) {
		accel_window_free(fWinBase);
		fWinSize = 0;
	}
	if (fLock != NULL) {
		IOLockFree(fLock);
		fLock = NULL;
	}
	IOUserClient::free();
}

IOReturn
NamiAcceleratorUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory)
{
	/* token = slot + 1; write-combined, as the buffer was made (imports keep the client's own mapping) */
	IOLockLock(fLock);
	IOMemoryDescriptor *md = type >= 1 && type <= fBOCap && !fBO[type - 1].imported ? fBO[type - 1].md : NULL;
	if (md != NULL) {
		md->retain();
	}
	IOLockUnlock(fLock);
	if (md == NULL) {
		return kIOReturnBadArgument;
	}
	*options = (*options & ~kIOMapCacheMask) | kIOMapWriteCombineCache;
	*memory = md;
	return kIOReturnSuccess;
}

IOReturn
NamiAcceleratorUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    __unused IOExternalMethodDispatch *dispatch, __unused OSObject *target, __unused void *reference)
{
	/* struct methods: tunnelled {'NTNL', method, payload} through any selector, or selector = method */
	const uint32_t *w = (const uint32_t *)args->structureInput;
	uint32_t isz = args->structureInput != NULL ? args->structureInputSize : 0;
	void *o = args->structureOutputDescriptor == NULL ? args->structureOutput : NULL;
	uint32_t osz = o != NULL ? args->structureOutputSize : 0;
	IOReturn r;
	uint32_t m = isz >= 8 && w[0] == SWEET_V2_TUNNEL ? w[1] : selector;      /* 0994 */
	SWEET_TRACE_START(SWT_ACCEL_SEL, m, fPid, 0, 0);
	if (isz >= 8 && w[0] == SWEET_V2_TUNNEL) {
		r = w[1] == 0xffffffffu ? kIOReturnSuccess : v2Method(w[1], w + 2, isz - 8, o, &osz);
	} else {
		r = v2Method(selector, isz ? args->structureInput : NULL, isz, o, &osz);
	}
	SWEET_TRACE_END(SWT_ACCEL_SEL, m, r, __atomic_load_n(&fLastAnyFence, __ATOMIC_RELAXED), 0);
	/* 0928: every refused v2 call, the first 40 of each client (Turnip loses its device over most of them) */
	if (r != kIOReturnSuccess) {
		uint32_t errn = __atomic_fetch_add(&fV2Errors, 1, __ATOMIC_RELAXED);
		if (errn < 40) {
			IOLog("SWEET MTL: v2 %s: method %u refused: 0x%x (#%u)\n", fName,
			    isz >= 8 && w[0] == SWEET_V2_TUNNEL ? w[1] : selector, r, errn + 1);
		}
	}
	if (o != NULL) {
		args->structureOutputSize = r == kIOReturnSuccess ? osz : 0;
	}
	return r;
}

/* ---- v2: the NativeAdreno ABI (SweetGPUABI.h) ---- */

SweetV2BO *
NamiAcceleratorUserClient::v2Find(uint64_t handle)
{
	return handle >= 1 && handle <= fBOCap && fBO[handle - 1].md != NULL ? &fBO[handle - 1] : NULL;
}

SweetV2BO *
NamiAcceleratorUserClient::v2FindAny(uint64_t handle)
{
	if (handle < 1 || handle > fBOCap) {
		return NULL;
	}
	SweetV2BO *bo = &fBO[handle - 1];
	return (bo->md != NULL || bo->evicted || bo->purged) ? bo : NULL;
}

/* With fLock held: the first free slot (the table doubles when full) */
IOReturn
NamiAcceleratorUserClient::v2NewSlot(IOMemoryDescriptor *md, uint64_t bytes, bool imported, uint64_t *handle)
{
	uint32_t i = 0;
	while (i < fBOCap && (fBO[i].md != NULL || fBO[i].evicted || fBO[i].purged)) {
		i++;
	}
	if (i == fBOCap) {
		if (fBOCap >= SWEET_V2_MAX_BOS) {
			return kIOReturnNoResources;
		}
		SweetV2BO *n = IONewZero(SweetV2BO, fBOCap * 2);
		if (n == NULL) {
			return kIOReturnNoMemory;
		}
		memcpy(n, fBO, sizeof(*n) * fBOCap);
		IODelete(fBO, SweetV2BO, fBOCap);
		fBO = n;
		fBOCap *= 2;
	}
	fBO[i].md = md;
	fBO[i].bytes = bytes;
	fBO[i].iova = 0;
	fBO[i].permissions = 0;
	fBO[i].align_log2 = 12;
	fBO[i].imported = imported;
	fBO[i].readOnly = false;
	*handle = i + 1;
	return kIOReturnSuccess;
}

/*
 * Pool memory still mapped into some task (a client that freed a buffer before unmapping it, or one
 * that died): its descriptor waits here until IOKit has dropped every mapping (retain count back to
 * ours), then the memory goes back to the pool. Swept on every v2 allocation.
 */
static IOLock *sweet_zombie_lock;
static OSArray *sweet_zombies;          /* OSData {IOMemoryDescriptor *, pa} */

struct sweet_zombie {
	IOMemoryDescriptor *md;
	uint64_t pa;
	IOAddressRange *sg_ranges;
	uint32_t sg_count;
};

static void
sweet_pool_free_backing(uint64_t pa, uint64_t len, IOAddressRange *sg_ranges, uint32_t sg_count)
{
	if (sg_count > 0 && sg_ranges != NULL) {
		uint64_t pas[SWEET_V2_SG_MAX], lens[SWEET_V2_SG_MAX];
		uint32_t n = sg_count > SWEET_V2_SG_MAX ? SWEET_V2_SG_MAX : sg_count;
		for (uint32_t i = 0; i < n; i++) {
			pas[i] = sg_ranges[i].address;
			lens[i] = sg_ranges[i].length;
		}
		accel_pool_free_sg(pas, lens, n);
		IODelete(sg_ranges, IOAddressRange, sg_count);
	} else {
		nami_gpu_pool_free(pa, len);
	}
}

static void
sweet_zombie_sweep(void)
{
	if (sweet_zombie_lock == NULL) {
		return;
	}
	IOLockLock(sweet_zombie_lock);
	for (unsigned i = 0; sweet_zombies != NULL && i < sweet_zombies->getCount();) {
		OSData *d = OSDynamicCast(OSData, sweet_zombies->getObject(i));
		const struct sweet_zombie *z = d != NULL ? (const struct sweet_zombie *)d->getBytesNoCopy() : NULL;
		if (z != NULL && z->md->getRetainCount() <= 1) {
			uint64_t len = z->md->getLength(), pa = z->pa;
			IOAddressRange *sg = z->sg_ranges;
			uint32_t sgc = z->sg_count;
			z->md->release();
			sweet_pool_free_backing(pa, len, sg, sgc);
			sweet_zombies->removeObject(i);
			continue;
		}
		i++;
	}
	IOLockUnlock(sweet_zombie_lock);
}

/*
 * GPU-54 G4.2: kernel-side idle GPU memory unwiring & purgeable BO reclaim.
 * Reclaims pool-allocated BOs marked Volatile that have no in-flight GPU fences across any of the 4 hardware rings
 * and no active CPU task mapping (retain count <= 1). Unmaps SMMU pages cleanly via sweet_gpu_unmap_at() (which
 * issues TLBIVA/TLBIALL + TLBSYNC), returns physical backing pages directly to gpool, and transitions the BO to
 * Empty (purged = true, md = NULL) until BoFree or client teardown.
 */
uint64_t
NamiAcceleratorUserClient::v2ReclaimOwnLocked(uint64_t target_bytes, bool force_all)
{
	if (fVolatileCount == 0 || fBO == NULL) {
		return 0;
	}
	if (__atomic_load_n(&fSubmitsInFlight, __ATOMIC_ACQUIRE) != 0) {
		__atomic_fetch_add(&sweet_reclaim_skipped_busy, 1ULL, __ATOMIC_RELAXED);
		return 0;
	}
	uint64_t got = 0;
	for (uint32_t j = 0; j < fBOCap; j++) {
		SweetV2BO *bo = &fBO[j];
		if (bo->md == NULL || bo->imported || !bo->volatileState || bo->purged) {
			continue;
		}
		bool in_flight = false;
		for (uint32_t r = 0; r < NAMI_SURF_MAX_RINGS; r++) {
			if (bo->lastFence[r] != 0 && !nami_gpu_fence_done(bo->lastFence[r])) {
				in_flight = true;
				break;
			}
		}
		if (in_flight) {
			__atomic_fetch_add(&sweet_reclaim_skipped_busy, 1ULL, __ATOMIC_RELAXED);
			continue;
		}
		/* Never free backing pages while a task still holds a CPU mapping to them. */
		if (bo->md->getRetainCount() > 1) {
			__atomic_fetch_add(&sweet_reclaim_skipped_mapped, 1ULL, __ATOMIC_RELAXED);
			continue;
		}
		uint64_t len = bo->md->getLength();
		uint64_t pa = bo->pool_pa;
		IOAddressRange *sg = bo->sg_ranges;
		uint32_t sgc = bo->sg_count;
		if (bo->iova != 0) {
			accel_unmap_at(bo->iova, bo->bytes);
		}
		bo->md->release();
		sweet_pool_free_backing(pa, len, sg, sgc);
		if (fPoolBytes >= len) {
			fPoolBytes -= len;
		} else {
			fPoolBytes = 0;
		}
		if (fVolatileCount > 0) {
			fVolatileCount--;
		}
		fPurgedCount++;
		bo->md = NULL;
		bo->pool_pa = 0;
		bo->sg_ranges = NULL;
		bo->sg_count = 0;
		bo->volatileState = false;
		bo->volatileAbs = 0;
		bo->purged = true;
		bzero(bo->lastFence, sizeof(bo->lastFence));
		__atomic_fetch_add(&sweet_reclaim_bos, 1ULL, __ATOMIC_RELAXED);
		__atomic_fetch_add(&sweet_reclaim_bytes, len, __ATOMIC_RELAXED);
		got += len;
		if (!force_all && target_bytes != 0 && got >= target_bytes) {
			break;
		}
	}
	return got;
}

extern "C" uint64_t
nami_gpu_accel_reclaim_idle(uint64_t target_bytes, bool force_all, bool include_system, bool manual)
{
	sweet_zombie_sweep();
	__atomic_fetch_add(&sweet_reclaim_sweeps, 1ULL, __ATOMIC_RELAXED);
	if (manual) {
		__atomic_fetch_add(&sweet_reclaim_manual_sweeps, 1ULL, __ATOMIC_RELAXED);
	} else {
		__atomic_fetch_add(&sweet_reclaim_pressure_sweeps, 1ULL, __ATOMIC_RELAXED);
	}
	if (sweet_mtl_reg_lock == NULL) {
		return 0;
	}
	uint64_t got = 0;
	IOLockLock(sweet_mtl_reg_lock);
	for (int pass = 0; pass < (include_system ? 2 : 1); pass++) {
		bool want_sys = (pass == 1);
		for (unsigned i = 0; i < SWEET_MTL_REG_MAX; i++) {
			NamiAcceleratorUserClient *c = sweet_mtl_reg[i];
			if (c == NULL || c->fLock == NULL || c->fSystem != want_sys) {
				continue;
			}
			uint64_t remain = (!force_all && target_bytes > got) ? (target_bytes - got) : 0;
			IOLockLock(c->fLock);
			got += c->v2ReclaimOwnLocked(remain, force_all);
			IOLockUnlock(c->fLock);
			if (!force_all && target_bytes != 0 && got >= target_bytes) {
				break;
			}
		}
		if (!force_all && target_bytes != 0 && got >= target_bytes) {
			break;
		}
	}
	IOLockUnlock(sweet_mtl_reg_lock);
	return got;
}

extern "C" void
nami_gpu_accel_reclaim_stats(char *buf, size_t len)
{
	uint32_t live_vol_bos = 0, purged_bos = 0;
	uint64_t live_vol_bytes = 0;
	if (sweet_mtl_reg_lock != NULL) {
		IOLockLock(sweet_mtl_reg_lock);
		for (unsigned i = 0; i < SWEET_MTL_REG_MAX; i++) {
			NamiAcceleratorUserClient *c = sweet_mtl_reg[i];
			if (c == NULL || c->fLock == NULL) {
				continue;
			}
			IOLockLock(c->fLock);
			purged_bos += c->fPurgedCount;
			if (c->fVolatileCount != 0 && c->fBO != NULL) {
				for (uint32_t j = 0; j < c->fBOCap; j++) {
					SweetV2BO *bo = &c->fBO[j];
					if (bo->md != NULL && !bo->imported && bo->volatileState && !bo->purged) {
						live_vol_bos++;
						live_vol_bytes += bo->md->getLength();
					}
				}
			}
			IOLockUnlock(c->fLock);
		}
		IOLockUnlock(sweet_mtl_reg_lock);
	}
	snprintf(buf, len,
	    "sweeps=%llu bos=%llu bytes_kb=%llu live_volatile_bos=%u live_volatile_kb=%llu purged_bos=%u "
	    "skipped_busy=%llu skipped_mapped=%llu pressure=%llu manual=%llu",
	    (unsigned long long)__atomic_load_n(&sweet_reclaim_sweeps, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&sweet_reclaim_bos, __ATOMIC_RELAXED),
	    (unsigned long long)(__atomic_load_n(&sweet_reclaim_bytes, __ATOMIC_RELAXED) >> 10),
	    live_vol_bos,
	    (unsigned long long)(live_vol_bytes >> 10),
	    purged_bos,
	    (unsigned long long)__atomic_load_n(&sweet_reclaim_skipped_busy, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&sweet_reclaim_skipped_mapped, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&sweet_reclaim_pressure_sweeps, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&sweet_reclaim_manual_sweeps, __ATOMIC_RELAXED));
}

static void
sweet_pool_release(IOMemoryDescriptor *md, uint64_t pa, IOAddressRange *sg_ranges = NULL, uint32_t sg_count = 0)
{
	if (md->getRetainCount() <= 1) {
		uint64_t len = md->getLength();
		md->release();
		sweet_pool_free_backing(pa, len, sg_ranges, sg_count);
		return;
	}
	if (sweet_zombie_lock == NULL) {
		IOLock *l = IOLockAlloc();
		if (!OSCompareAndSwapPtr(NULL, l, &sweet_zombie_lock)) {
			IOLockFree(l);
		}
	}
	IOLockLock(sweet_zombie_lock);
	if (sweet_zombies == NULL) {
		sweet_zombies = OSArray::withCapacity(16);
	}
	struct sweet_zombie z = { md, pa, sg_ranges, sg_count };
	OSData *d = OSData::withBytes(&z, sizeof(z));
	if (sweet_zombies != NULL && d != NULL) {
		sweet_zombies->setObject(d);
	}
	OSSafeReleaseNULL(d);
	IOLockUnlock(sweet_zombie_lock);
}

/* Unmap from the GPU, unwire, drop (pool memory: once no task maps it any more) */
void
NamiAcceleratorUserClient::v2ReuseDrain(void)
{
	for (unsigned i = 0; i < 16; i++) {
		if (fReuse[i].md != NULL) {
			sweet_pool_release(fReuse[i].md, fReuse[i].pa);
			fReuse[i].md = NULL;
		}
	}
	fReuseBytes = 0;
}

void
NamiAcceleratorUserClient::v2Release(SweetV2BO *bo)
{
	if (bo->md == NULL) {
		return;
	}
	if (bo->volatileState && fVolatileCount > 0) {
		fVolatileCount--;
	}
	if (bo->iova != 0) {
		accel_unmap_at(bo->iova, bo->bytes);
	}
	if (bo->imported) {
		fImportFrees++;
		if (fImportBytes >= bo->bytes) { fImportBytes -= bo->bytes; } else { fImportBytes = 0; }
		bo->md->complete();
		bo->md->release();
	} else {
		fFrees++;
		uint64_t len = bo->md->getLength();
		fPoolBytes -= len;
		unsigned slot = 16;
		/* GPU-16: only cache contiguous BOs <= 32 MB; FIFO-evict oldest entries when > 64 MB so 16 MB buffers still hit cache */
		if (bo->sg_count == 0 && len >= (1u << 20) && len <= (32ULL << 20) && bo->md->getRetainCount() <= 1) {
			while (fReuseBytes + len > (64ULL << 20)) {
				unsigned oldest = 16;
				for (unsigned i = 0; i < 16; i++) {
					if (fReuse[i].md != NULL && (oldest == 16 || (int32_t)(fReuse[i].seq - fReuse[oldest].seq) < 0)) {
						oldest = i;
					}
				}
				if (oldest == 16) {
					break;
				}
				fReuseBytes -= fReuse[oldest].len;
				sweet_pool_release(fReuse[oldest].md, fReuse[oldest].pa);
				fReuse[oldest].md = NULL;
			}
			if (fReuseBytes + len <= (64ULL << 20)) {
				for (unsigned i = 0; i < 16; i++) {
					if (fReuse[i].md == NULL) {
						slot = i;
						break;
					}
				}
				if (slot == 16) {
					unsigned oldest = 0;
					for (unsigned i = 1; i < 16; i++) {
						if ((int32_t)(fReuse[i].seq - fReuse[oldest].seq) < 0) {
							oldest = i;
						}
					}
					fReuseBytes -= fReuse[oldest].len;
					sweet_pool_release(fReuse[oldest].md, fReuse[oldest].pa);
					fReuse[oldest].md = NULL;
					slot = oldest;
				}
			}
		}
		if (slot < 16) {
			fReuse[slot].md = bo->md;
			fReuse[slot].pa = bo->pool_pa;
			fReuse[slot].len = len;
			fReuse[slot].seq = ++fReuseSeq;
			fReuseBytes += len;
		} else {
			sweet_pool_release(bo->md, bo->pool_pa, bo->sg_ranges, bo->sg_count);
		}
	}
	bzero(bo, sizeof(*bo));
}

/* With fLock held: BO's pages at IOVA, in 4K steps (16K VM pages, any 4K-aligned import), mapped in pieces; all or none */
IOReturn
NamiAcceleratorUserClient::v2MapPages(SweetV2BO *bo, uint64_t iova, uint32_t permissions)
{
	IOReturn r = kIOReturnSuccess;
	for (uint64_t off = 0; r == kIOReturnSuccess && off < bo->bytes;) {
		uint32_t n = 0;
		uint64_t start = off;
		/* GPU-26: walk each contiguous physical segment once instead of 1 virtual call per 4K page */
		while (n < SWEET_V2_PAGEBUF && off < bo->bytes) {
			IOByteCount seg = 0;
			addr64_t pa = bo->md->getPhysicalSegment(off, &seg, kIOMemoryMapperNone);
			if (pa == 0 || (pa & 4095) || seg < 4096) {
				r = kIOReturnVMError;
				break;
			}
			for (; seg >= 4096 && n < SWEET_V2_PAGEBUF && off < bo->bytes; n++, off += 4096, pa += 4096, seg -= 4096) {
				fPageBuf[n] = pa;
			}
		}
		if (r == kIOReturnSuccess && accel_map_at_prot(iova + start, fPageBuf, n, permissions)) {
			r = kIOReturnNoResources;
		}
	}
	if (r == kIOReturnSuccess) {
		bo->iova = iova;
		bo->permissions = permissions;
	} else {
		accel_unmap_at(iova, bo->bytes);
	}
	return r;
}

/* 1258: the IOSurface an imported, GPU-mapped BO is (matched once per import by its first byte's address) */
bool
NamiAcceleratorUserClient::v2BoSurface(SweetV2BO *bo)
{
	if (bo == NULL || bo->md == NULL || !bo->imported || bo->iova == 0) {
		return false;
	}
	if (!bo->surfChecked) {
		bo->surfChecked = true;
		IOByteCount seg = 0;
		bo->surfPA = bo->md->getPhysicalSegment(0, &seg, kIOMemoryMapperNone);
		bo->surfId = nami_surface_find_id_by_pa(bo->surfPA);
		nami_surface_import_stat(bo->surfId != 0);
	}
	return bo->surfId != 0;
}

/*
 * 1258 (kern.sweet_surf_inuse != 0): the IOSurfaces a submission's job uses, to hold (IOSurfaceIsInUse true) until its
 * fence lands. listed (NativeAdrenoAbiSubmitBoListFlag): exactly the surfaces behind the BOs the submission names (a
 * write flag each); else (userland that does not name them) every surface this client has imported and mapped (an
 * over-estimate: an import of a surface it no longer draws is held too). At most SWEET_V2_HOLD_MAX; returns the count.
 */
uint32_t
NamiAcceleratorUserClient::v2CollectSurfaces(const NativeAdrenoAbiSubmitBo *list, uint32_t count, bool listed,
    uint32_t *ids, uint64_t *pas, uint8_t *writes)
{
	uint32_t n = 0;
	bool overflow = false;
	IOLockLock(fLock);
	uint32_t total = listed ? count : fBOCap;
	for (uint32_t i = 0; i < total; i++) {
		SweetV2BO *bo = listed ? v2Find(list[i].handle) : &fBO[i];
		if (!v2BoSurface(bo)) {
			continue;
		}
		uint8_t w = listed ? (list[i].flags & NativeAdrenoAbiSubmitBoWrite) != 0 : 0;
		uint32_t k = 0;
		while (k < n && ids[k] != bo->surfId) {
			k++;        /* the same surface named twice (two imports): once, written if either writes */
		}
		if (k < n) {
			writes[k] |= w;
			continue;
		}
		if (n == SWEET_V2_HOLD_MAX) {
			overflow = true;
			break;
		}
		ids[n] = bo->surfId;
		pas[n] = bo->surfPA;
		writes[n++] = w;
	}
	IOLockUnlock(fLock);
	nami_surface_submit_stat(listed, listed ? count : 0, n, overflow);
	return n;
}

/* GPU-51: shared helper for BoAlloc and BoAllocMap. */
IOReturn
NamiAcceleratorUserClient::v2AllocBo(uint64_t bytes, uint32_t align_log2, uint32_t contiguous,
    uint64_t *handle_out, uint64_t *len_out)
{
	if (bytes == 0 || (bytes & 4095) || bytes > (1ULL << NativeAdrenoAbiMaxBoBytesShift) ||
	    align_log2 < 12 || align_log2 > 24 || contiguous > 1) {
		return kIOReturnBadArgument;
	}
	/* memory XNU does not manage (sweet_gpu.c: no cacheable alias), zeroed through a WC kernel view */
	sweet_zombie_sweep();
	uint64_t len = round_page_64(bytes), pa = 0;
	const uint64_t align_mask = (1ULL << align_log2) - 1;
	if (!v2PoolAllowed(len)) {
		return kIOReturnNoMemory;
	}
	IOMemoryDescriptor *md = NULL;
	IOLockLock(fLock);
	for (unsigned i = 0; len >= (1u << 20) && i < 16; i++) {
		if (fReuse[i].md != NULL && fReuse[i].len == len &&
		    (contiguous == 0 || (fReuse[i].pa & align_mask) == 0)) {
			md = fReuse[i].md;
			pa = fReuse[i].pa;
			fReuse[i].md = NULL;
			fReuseBytes -= len;
			fReuseHits++;
			break;
		}
	}
	IOLockUnlock(fLock);
	IOAddressRange *sg_ranges = NULL;
	uint32_t sg_count = 0;
	if (md == NULL) {
		int zeroed = 0;         /* 1315: the buddy pool zeroed it (or it holds only this process's old bytes) */
		bool allow_sg = (contiguous == 0);
		if (accel_pool_alloc_owned_quiet(len, &pa, fPid, &zeroed, true)) {
			IOLockLock(fLock);
			v2ReuseDrain();		/* give the cache back and try once more */
			IOLockUnlock(fLock);
			if (accel_pool_alloc_owned_quiet(len, &pa, fPid, &zeroed, true)) {
				/* 1097: then every other client's cache (kern.sweet_gpu_pool_drainall), once more */
				uint64_t back = (accel_pool_flags() & NAMI_GPU_POOL_FLAG_DRAINALL) != 0 ? nami_gpu_accel_reuse_drain_all() : 0;
				bool alloc_ok = (back != 0 && accel_pool_alloc_owned_quiet(len, &pa, fPid, &zeroed, true) == 0);
				if (!alloc_ok) {
					/* GPU-54 G4.2: sweep idle Volatile BOs across all clients before SG fallback / OOM */
					uint64_t reclaimed = nami_gpu_accel_reclaim_idle(len, false, true, false);
					back += reclaimed;
					alloc_ok = (reclaimed != 0 && accel_pool_alloc_owned_quiet(len, &pa, fPid, &zeroed, allow_sg) == 0);
				}
				if (!alloc_ok) {
					/* GPU-16: fall back to non-contiguous scatter-gather chunks mapped via SMMU + IOAddressRange */
					uint64_t pas[SWEET_V2_SG_MAX], lens[SWEET_V2_SG_MAX];
					uint32_t nseg = 0;
					if (!allow_sg || accel_pool_alloc_sg(len, pas, lens, SWEET_V2_SG_MAX, &nseg, fPid, &zeroed) != 0 || nseg == 0) {
						IOLockLock(fLock);
						fRefused++;
						uint32_t refused = fRefused;
						uint64_t pool_bytes = fPoolBytes;
						IOLockUnlock(fLock);
						if (refused <= 4 || (refused <= 4096 && (refused & (refused - 1)) == 0) || (refused % 65536) == 0) {
							IOLog("SWEET MTL: v2 %s: no pool block of %llu bytes #%u (holds %llu MB, %llu MB of the pool free, "
							    "largest block %llu KB, %llu MB of caches given back)\n", fName, len, refused, pool_bytes >> 20,
							    accel_pool_avail() >> 20, accel_pool_largest() >> 10, back >> 20);
						}
						return kIOReturnNoMemory;
					}
					if (nseg == 1) {
						pa = pas[0];
					} else {
						sg_ranges = IONew(IOAddressRange, nseg);
						if (sg_ranges == NULL) {
							accel_pool_free_sg(pas, lens, nseg);
							return kIOReturnNoMemory;
						}
						for (uint32_t i = 0; i < nseg; i++) {
							sg_ranges[i].address = pas[i];
							sg_ranges[i].length = lens[i];
						}
						sg_count = nseg;
						uint32_t sga = __atomic_fetch_add(&fSgAllocs, 1, __ATOMIC_RELAXED) + 1;
						if (sga <= 8 || (sga & 63) == 0) {
							IOLog("SWEET MTL: v2 %s: SG alloc %llu KB in %u chunks #%u (%llu MB free)\n",
							    fName, len >> 10, nseg, sga, accel_pool_avail() >> 20);
						}
					}
				}
			}
		}
		/* GPU-48 B6: enforce requested contiguous physical alignment (> 16 KB pool granule) rather than silently ignoring it. */
		if (contiguous != 0 && sg_count == 0 && (pa & align_mask) != 0) {
			nami_gpu_pool_free(pa, len);
			return kIOReturnNoMemory;
		}
		if (sg_count > 0) {
			IOMemoryDescriptor *subs[SWEET_V2_SG_MAX];
			uint32_t built = 0;
			for (uint32_t i = 0; i < sg_count; i++) {
				subs[i] = IOMemoryDescriptor::withPhysicalAddress(sg_ranges[i].address, sg_ranges[i].length, kIODirectionInOut);
				if (subs[i] == NULL) {
					break;
				}
				built++;
			}
			if (built == sg_count) {
				md = IOMultiMemoryDescriptor::withDescriptors(subs, sg_count, kIODirectionInOut, false);
			}
			for (uint32_t i = 0; i < built; i++) {
				subs[i]->release();
			}
		} else {
			md = IOMemoryDescriptor::withPhysicalAddress(pa, len, kIODirectionInOut);
		}
		IOMemoryMap *km = md != NULL && !zeroed ? md->map(kIOMapWriteCombineCache) : NULL;
		if (md == NULL || (km == NULL && !zeroed)) {
			OSSafeReleaseNULL(md);
			sweet_pool_free_backing(pa, len, sg_ranges, sg_count);
			return kIOReturnNoMemory;
		}
		if (km != NULL) {
			bzero((void *)km->getVirtualAddress(), len);
			__asm__ volatile ("dsb sy" ::: "memory");
			km->release();
		}
	}
	IOLockLock(fLock);
	uint64_t h = 0;
	IOReturn r = v2NewSlot(md, bytes, false, &h);
	if (r == kIOReturnSuccess) {
		fBO[h - 1].pool_pa = pa;
		fBO[h - 1].sg_ranges = sg_ranges;
		fBO[h - 1].sg_count = sg_count;
		fBO[h - 1].align_log2 = align_log2;
		fPoolBytes += len;
		if (fPoolBytes > fPoolPeak) {
			fPoolPeak = fPoolBytes;
		}
		fAllocs++;
		if ((accel_pool_flags() & NAMI_GPU_POOL_FLAG_LOG) != 0 && ((fPoolBytes >> 25) != ((fPoolBytes - len) >> 25) || fAllocs % 500 == 0)) {
			uint32_t n[5] = { 0 };
			uint64_t mb[5] = { 0 };
			for (uint32_t i = 0; i < fBOCap; i++) {
				if (fBO[i].md == NULL || fBO[i].imported) {
					continue;
				}
				uint64_t b = fBO[i].md->getLength();
				unsigned k = b < (256u << 10) ? 0 : b < (1u << 20) ? 1 : b < (8u << 20) ? 2 : b == (8u << 20) ? 3 : 4;
				n[k]++;
				mb[k] += b;
			}
			IOLog("SWEET MTL: v2 %s holds %llu MB of GPU pool (%llu MB buffer); allocs %u frees %u imports %u/%u; "
			    "live <256K %u/%lluM <1M %u/%lluM <8M %u/%lluM 8M %u/%lluM >8M %u/%lluM; reuse %u hits %lluM kept\n", fName, fPoolBytes >> 20,
			    len >> 20, fAllocs, fFrees, fImports, fImportFrees, n[0], mb[0] >> 20, n[1], mb[1] >> 20, n[2], mb[2] >> 20,
			    n[3], mb[3] >> 20, n[4], mb[4] >> 20, fReuseHits, fReuseBytes >> 20);
		}
	}
	IOLockUnlock(fLock);
	if (r != kIOReturnSuccess) {
		md->release();
		sweet_pool_free_backing(pa, len, sg_ranges, sg_count);
		return r;
	}
	*handle_out = h;
	*len_out = len;
	return kIOReturnSuccess;
}

/* GPU-51 / GPU-48 B8: guard fEpoch, fFaults, fSpared, fLastFence under fLock (order: fLock -> sweet_gpu_lock). */
void
NamiAcceleratorUserClient::v2QueryStatus(uint64_t *faults_out, uint64_t *suspends_out)
{
	bool lost = false;
	IOLockLock(fLock);
	for (uint32_t r = 0; r < NAMI_SURF_MAX_RINGS; r++) {
		if (fSystem ? accel_lost_spare(&fEpoch[r], fLastFence[r], fPid, &fSpared)
		            : accel_lost(&fEpoch[r], fLastFence[r])) {
			lost = true;
		}
	}
	if (lost) {
		fFaults++;
	}
	*faults_out = fFaults;
	*suspends_out = accel_suspends();
	IOLockUnlock(fLock);
	if (lost) {
		static uint32_t v2_status_errs;
		uint32_t e_ = ++v2_status_errs;
		if (e_ <= 20 || e_ % 1000 == 0) {
			IOLog("SWEET MTL: v2 %s: status work lost in a GPU reset: device lost for this client (#%u)\n", fName, e_);
		}
	}
}

/* 0153: a v2 error back to a client (Turnip turns most into device lost): logged with the client, the first
 * 20 per client, then every 1000th */
#define v2_err_log(what, why) do { \
		static uint32_t v2_errs_##__LINE__; \
		uint32_t e_ = ++v2_errs_##__LINE__; \
		if (e_ <= 20 || e_ % 1000 == 0) \
			IOLog("SWEET MTL: v2 %s: %s %s (#%u)\n", fName, what, why, e_); \
	} while (0)

/* GPU-55 G4.6: shared submit core used by both NativeAdrenoMethodSubmit and NativeAdrenoMethodSubmitBatch
 * so IB validation, priority resolution, hang throttling, BoPurgeable Empty guards, surface coherency/holds,
 * and per-ring/per-BO fence bookkeeping stay identical on both paths. */
IOReturn
NamiAcceleratorUserClient::v2SubmitOne(const NativeAdrenoAbiSubmit *rq, uint32_t nbuf,
    const NativeAdrenoAbiSubmitBoList *bl, const NativeAdrenoAbiSubmitBo *bos,
    const NativeAdrenoAbiSubmitEventList *el, const NativeAdrenoAbiSubmitEvent *evs,
    SweetV2HeldSurfaces *held, bool preRetained, uint64_t *fence_out)
{
	uint32_t submit_prio = (rq->flags & NativeAdrenoAbiSubmitPriorityMask) >> NativeAdrenoAbiSubmitPriorityShift;
	if (submit_prio > NativeAdrenoPriorityCompositor) {
		return kIOReturnBadArgument;
	}
	if (submit_prio == NativeAdrenoPriorityDefault && rq->queue >= 1 && rq->queue <= SWEET_V2_MAX_QUEUES) {
		uint32_t qi = (uint32_t)(rq->queue - 1);
		IOLockLock(fLock);
		if ((fQueueUsed[qi >> 6] & (1ULL << (qi & 63))) != 0) {
			submit_prio = fQueuePrio[qi];
		}
		IOLockUnlock(fLock);
	}
	uint32_t gpu_flags = (rq->flags & ~(NativeAdrenoAbiSubmitBoListFlag | NativeAdrenoAbiSubmitKernelCoherent |
	    NativeAdrenoAbiSubmitEventListFlag | NativeAdrenoAbiSubmitPriorityMask)) |
	    ((submit_prio << NativeAdrenoAbiSubmitPriorityShift) & NativeAdrenoAbiSubmitPriorityMask);
	const bool coh = (rq->flags & NativeAdrenoAbiSubmitKernelCoherent) != 0;      /* 1314 */
	uint64_t iova[SWEET_V2_IB_HW];
	uint32_t dw[SWEET_V2_IB_HW];
	for (uint32_t i = 0; i < nbuf; i++) {
		const NativeAdrenoAbiSubmitBuffer *b = &rq->buffers[0] + i;    /* 1038: past [15] = the appended ones */
		/* GPU-48 B5: overflow-safe window bounds check (prevents 64-bit iova + bytes wraparound) + 4-byte IB align. */
		if ((b->iova & 3) || (b->bytes & 3) || b->bytes == 0 || b->bytes / 4 > 0xfffff ||
		    b->iova < fWinBase || b->bytes > fWinSize || b->iova - fWinBase > fWinSize - b->bytes) {
			return kIOReturnBadArgument;
		}
		iova[i] = b->iova;
		dw[i] = (uint32_t)(b->bytes / 4);
	}
	/* GPU-54 G1.4: resolve all NamiSharedEvent Mach ports upfront (no GPU locks held). */
	void *waitEvs[NativeAdrenoAbiMaxSubmitEvents];
	uint64_t waitVals[NativeAdrenoAbiMaxSubmitEvents];
	uint64_t waitTmos[NativeAdrenoAbiMaxSubmitEvents];
	uint32_t nWaitEv = 0;
	void *sigEvs[NativeAdrenoAbiMaxSubmitEvents];
	uint64_t sigVals[NativeAdrenoAbiMaxSubmitEvents];
	uint32_t nSigEv = 0;
	if (el != NULL) {
		for (uint32_t i = 0; i < el->count; i++) {
			const uint32_t ef = evs[i].flags;
			if (evs[i].port == 0 || (ef != NativeAdrenoSubmitEventWait && ef != NativeAdrenoSubmitEventSignal)) {
				for (uint32_t j = 0; j < nWaitEv; j++) { nami_shared_event_release(waitEvs[j]); }
				for (uint32_t j = 0; j < nSigEv; j++) { nami_shared_event_release(sigEvs[j]); }
				return kIOReturnBadArgument;
			}
			void *ev = nami_shared_event_lookup_port(fTask, evs[i].port);
			if (ev == NULL) {
				for (uint32_t j = 0; j < nWaitEv; j++) { nami_shared_event_release(waitEvs[j]); }
				for (uint32_t j = 0; j < nSigEv; j++) { nami_shared_event_release(sigEvs[j]); }
				v2_err_log("submit", "unknown shared event port");
				return kIOReturnBadArgument;
			}
			if (ef == NativeAdrenoSubmitEventWait) {
				waitEvs[nWaitEv] = ev;
				waitVals[nWaitEv] = evs[i].value;
				waitTmos[nWaitEv] = evs[i].timeout_ns;
				nWaitEv++;
			} else {
				sigEvs[nSigEv] = ev;
				sigVals[nSigEv] = evs[i].value;
				nSigEv++;
			}
		}
		/* Wait phase: runs BEFORE holding surfaces and with ZERO GPU locks held -> deadlock-free across rings. */
		for (uint32_t i = 0; i < nWaitEv; i++) {
			uint64_t tmo = waitTmos[i] != 0 ? waitTmos[i] : 5000000000ULL;
			int wrc = nami_shared_event_wait(waitEvs[i], waitVals[i], tmo);
			if (wrc != 0) {
				for (uint32_t j = 0; j < nWaitEv; j++) { nami_shared_event_release(waitEvs[j]); }
				for (uint32_t j = 0; j < nSigEv; j++) { nami_shared_event_release(sigEvs[j]); }
				v2_err_log("submit", wrc == ETIMEDOUT ? "shared event wait timeout" : "shared event wait aborted");
				return wrc == ETIMEDOUT ? kIOReturnTimeout : kIOReturnAborted;
			}
		}
		for (uint32_t j = 0; j < nWaitEv; j++) {
			nami_shared_event_release(waitEvs[j]);
		}
		nWaitEv = 0;
	}
	if (rq->wait_fence != 0 && nami_gpu_wait_fence_ns((uint32_t)rq->wait_fence, rq->wait_timeout_ns)) {
		for (uint32_t j = 0; j < nSigEv; j++) { nami_shared_event_release(sigEvs[j]); }
		v2_err_log("submit", "wait_fence timeout");
		return kIOReturnTimeout;
	}
	const bool inuse = nami_surface_inuse_mode() != 0;
	const uint32_t submit_ring = accel_submit_ring_for(gpu_flags);
	/* GPU-54 G4.3: throttle repeat non-Ring-0 hang offenders cleanly before touching GPU rings/surfaces. */
	if (submit_ring != 0 && accel_check_throttled(fPid, submit_ring)) {
		for (uint32_t j = 0; j < nSigEv; j++) { nami_shared_event_release(sigEvs[j]); }
		v2_err_log("submit", "pid throttled after repeated GPU hangs");
		return kIOReturnNotPermitted;
	}
	/* GPU-54 G4.2: cleanly refuse submissions referencing a purged (Empty) BO before hitting the SMMU. */
	if (__improbable(__atomic_load_n(&fPurgedCount, __ATOMIC_RELAXED) != 0)) {
		bool hit_purged = false;
		IOLockLock(fLock);
		if (fPurgedCount != 0) {
			for (uint32_t i = 0; i < nbuf && !hit_purged; i++) {
				const NativeAdrenoAbiSubmitBuffer *sb = &rq->buffers[0] + i;
				SweetV2BO *any = sb->handle != 0 ? v2FindAny(sb->handle) : NULL;
				if (any != NULL && any->purged) {
					hit_purged = true;
					break;
				}
				for (uint32_t j = 0; j < fBOCap; j++) {
					if (fBO[j].purged && fBO[j].iova != 0 &&
					    sb->iova < fBO[j].iova + fBO[j].bytes &&
					    fBO[j].iova < sb->iova + sb->bytes) {
						hit_purged = true;
						break;
					}
				}
			}
			for (uint32_t i = 0; bl != NULL && i < bl->count && !hit_purged; i++) {
				SweetV2BO *any = v2FindAny(bos[i].handle);
				if (any != NULL && any->purged) {
					hit_purged = true;
				}
			}
		}
		IOLockUnlock(fLock);
		if (hit_purged) {
			for (uint32_t j = 0; j < nSigEv; j++) { nami_shared_event_release(sigEvs[j]); }
			v2_err_log("submit", "buffer was purged (Empty)");
			return kIOReturnNotReady;
		}
	}
	uint8_t hpend[SWEET_V2_HOLD_MAX];
	bzero(hpend, sizeof(hpend));
	if (!preRetained) {
		held->n = 0;
		if (inuse || coh) {
			held->n = v2CollectSurfaces(bos, bl != NULL ? bl->count : 0, bl != NULL,
			    held->ids, held->pas, held->wr);
		}
		/* GPU-51 Perf #10: retain each referenced NamiSurface* ONCE under sweet_surface_lock for all submit phases. */
		if (held->n > 0) {
			(void)nami_surface_retain_batch(held->ids, held->pas, held->n, held->surfs);
		}
	}
	const uint32_t coh_flags = nami_gpu_is_coherent_dma() ? NAMI_SURF_COH_HW_COHERENT : NAMI_SURF_COH_NONE;
	const uint32_t nhold = held->n;
	/* GPU-52 G1.7: any GPU submission touching an app surface before UBWC activation pins it linear forever. */
	for (uint32_t i = 0; i < nhold; i++) {
		NamiSurface *hs = (NamiSurface *)held->surfs[i];
		if (hs != NULL && hs->appModEligible && __atomic_load_n(&hs->modLive, __ATOMIC_ACQUIRE) == 0) {
			__atomic_store_n(&hs->linearUsed, 1, __ATOMIC_RELEASE);
		}
	}
	if (inuse && nhold > 0) {
		nami_surface_gpu_hold_handles(held->surfs, held->wr, nhold, submit_ring, NAMI_SURF_FENCE_PENDING, hpend);
	}
	if (coh && nhold > 0) {
		nami_surface_coh_before_handles(held->surfs, nhold, coh_flags); /* 1314 / SYS-67: respect NAMI_GPU_CAP_COHERENT_DMA */
	}
	if (nhold > 0) {
		const struct nami_display_gpu_ops *disp = nami_display_gpu();
		if (disp != NULL && disp->surfaces_wait != NULL) {
			disp->surfaces_wait(held->ids, held->wr, nhold);  /* gate writes to live detached scanout layers (e.g. Photos DMA0) */
		}
	}
	if (nhold > 0) {
		nami_surface_xqueue_wait_handles(held->surfs, held->wr, nhold, submit_ring); /* GPU-42 / GPU-54: other rings still write one */
	}
	bool busy = false;
	__atomic_fetch_add(&fSubmitsInFlight, 1u, __ATOMIC_ACQ_REL);
	uint32_t fence = accel_submit_v2(iova, dw, nbuf, gpu_flags, &busy);
	if (fence == 0) {
		__atomic_fetch_sub(&fSubmitsInFlight, 1u, __ATOMIC_RELEASE);
		for (uint32_t j = 0; j < nSigEv; j++) { nami_shared_event_release(sigEvs[j]); }
		if (nhold > 0) {
			nami_surface_gpu_hold_handles(held->surfs, held->wr, nhold, submit_ring, NAMI_SURF_FENCE_CANCEL, hpend);
			if (!preRetained) {
				nami_surface_release_batch(held->surfs, nhold);
			}
		}
		v2_err_log("submit", busy ? "busy (ring full)" : "not ready (GPU down)");
		return busy ? kIOReturnBusy : kIOReturnNotReady;
	}
	/* GPU-54 G1.4: hand off retained NamiSharedEvent refs to fire on GPU fence completion (any of 4 rings). */
	for (uint32_t j = 0; j < nSigEv; j++) {
		accel_event_signal_on_fence(sigEvs[j], sigVals[j], fence);
	}
	uint32_t fence_ring = (fence >> NAMI_SURF_FENCE_RING_SHIFT) & NAMI_SURF_FENCE_RING_MASK;
	/* GPU-48 B8 / GPU-54: protect per-ring fLastFence[] and per-BO lastFence[] with fLock (monotonic max). */
	IOLockLock(fLock);
	uint32_t prev_f = fLastFence[fence_ring];
	if (prev_f == 0 || (int32_t)((fence - prev_f) << NAMI_SURF_FENCE_SEQ_SHIFT) > 0) {
		fLastFence[fence_ring] = fence;
	}
	for (uint32_t i = 0; i < nbuf; i++) {
		const NativeAdrenoAbiSubmitBuffer *sb = &rq->buffers[0] + i;
		SweetV2BO *bo = sb->handle != 0 ? v2Find(sb->handle) : NULL;
		if (bo != NULL) {
			uint32_t bf = bo->lastFence[fence_ring];
			if (bf == 0 || (int32_t)((fence - bf) << NAMI_SURF_FENCE_SEQ_SHIFT) > 0) {
				bo->lastFence[fence_ring] = fence;
			}
		}
	}
	for (uint32_t i = 0; bl != NULL && i < bl->count; i++) {
		SweetV2BO *bo = v2Find(bos[i].handle);
		if (bo != NULL) {
			uint32_t bf = bo->lastFence[fence_ring];
			if (bf == 0 || (int32_t)((fence - bf) << NAMI_SURF_FENCE_SEQ_SHIFT) > 0) {
				bo->lastFence[fence_ring] = fence;
			}
		}
	}
	__atomic_store_n(&fLastAnyFence, fence, __ATOMIC_RELAXED);
	__atomic_fetch_sub(&fSubmitsInFlight, 1u, __ATOMIC_RELEASE);
	IOLockUnlock(fLock);
	*fence_out = fence;
	if (nhold > 0) {
		if (coh) {
			nami_surface_coh_after_handles(held->surfs, held->wr, nhold, fence_ring, (uint64_t)fence, coh_flags);
		}
		nami_surface_gpu_hold_handles(held->surfs, held->wr, nhold, fence_ring, (uint64_t)fence, hpend);
		if (!preRetained) {
			nami_surface_release_batch(held->surfs, nhold);
		}
	}
	if (fSystem && fName[0] == 'b') {
		const struct nami_display_gpu_ops *disp = nami_display_gpu();
		if (disp != NULL && disp->swap_trace != NULL) {
			disp->swap_trace('S', fence);   /* 0987: the framebuffer's p swapdone trace */
		}
	}
	return kIOReturnSuccess;
}

IOReturn
NamiAcceleratorUserClient::v2Method(uint32_t method, const void *in, uint32_t inSize, void *out, uint32_t *outSize)
{
	static uint32_t logged;
#define V2_IN(T)        if (in == NULL || inSize != sizeof(T)) return kIOReturnBadArgument; const T *rq = (const T *)in
#define V2_OUT(T)       if (out == NULL || *outSize < sizeof(T)) return kIOReturnBadArgument; T *rp = (T *)out; \
	                bzero(rp, sizeof(T)); *outSize = sizeof(T)
	if (!(logged & (1u << (method & 31)))) {
		logged |= 1u << (method & 31);
		IOLog("SWEET MTL: v2 method %u first used (in %u)\n", method, inSize);
	}
	switch (method) {
	case NativeAdrenoMethodQuery: {
		V2_OUT(NativeAdrenoAbiParams);
		rp->abi_version = NativeAdrenoAbiVersion;
		rp->input_bits = 39;
		rp->output_bits = 36;
		rp->flags = NativeAdrenoParamsHostImport | NativeAdrenoParamsWaitFenceStatus |
		    NativeAdrenoParamsBoAllocMap | NativeAdrenoParamsQueuePriority |
		    NativeAdrenoParamsSharedEvent | NativeAdrenoParamsBoPurgeable |
		    NativeAdrenoParamsSubmitBatch;
		rp->max_bo_bytes = 1ULL << NativeAdrenoAbiMaxBoBytesShift;
		return kIOReturnSuccess;
	}
	case NativeAdrenoMethodGetDeviceInfo: {
		V2_OUT(NativeAdrenoAbiDeviceInfo);
		/* SYS-67: vendor-neutral GetDeviceInfo populated from active GPU kext accel_ops / caps. */
		struct nami_gpu_device_info dinfo;
		bzero(&dinfo, sizeof(dinfo));
		const struct nami_gpu_accel_ops *aops = nami_gpu_accel();
		bool has_dinfo = (aops != NULL && aops->get_device_info != NULL && aops->get_device_info(&dinfo));
		struct nami_gpu_caps caps;
		bool has_caps = nami_gpu_caps_get(&caps);
		rp->chip_id          = (has_dinfo && dinfo.chip_id != 0)          ? dinfo.chip_id          : (has_caps ? caps.chip_id : 0u);
		rp->gmem_bytes       = (has_dinfo && dinfo.gmem_bytes != 0)       ? dinfo.gmem_bytes       : (has_caps ? caps.gmem_bytes : 0u);
		rp->gmem_base        = (has_dinfo && dinfo.gmem_base != 0)        ? dinfo.gmem_base        : (has_caps ? caps.gmem_base : 0u);
		rp->uche_trap_base   = (has_dinfo && dinfo.uche_trap_base != 0)   ? dinfo.uche_trap_base   : (has_caps ? caps.uche_trap_base : 0u);
		rp->va_start         = fWinBase;
		rp->va_size          = fWinSize;
		rp->highest_bank_bit = (has_dinfo && dinfo.highest_bank_bit != 0) ? dinfo.highest_bank_bit : (has_caps ? caps.highest_bank_bit : 0u);
		rp->ubwc_swizzle     = has_dinfo ? dinfo.ubwc_swizzle             : (has_caps ? caps.ubwc_swizzle : 0u);
		rp->macrotile_mode   = has_dinfo ? dinfo.macrotile_mode           : (has_caps ? caps.macrotile_mode : 0u);
		rp->ubwc_version     = has_dinfo ? dinfo.ubwc_version             : (has_caps ? caps.ubwc_version : 0u);
		rp->flags            = (has_dinfo && dinfo.device_flags != 0)     ? dinfo.device_flags     : NativeAdrenoDeviceClientIova;
		if (nami_gpu_is_coherent_dma()) {
			rp->flags |= NativeAdrenoDeviceCachedCoherent;
		}
		return kIOReturnSuccess;
	}
	case NativeAdrenoMethodBoAlloc: {
		V2_IN(NativeAdrenoAbiBoAlloc);
		V2_OUT(NativeAdrenoAbiBoAllocReply);
		uint64_t h = 0, alloc_len = 0;
		IOReturn r = v2AllocBo(rq->bytes, rq->align_log2, rq->contiguous, &h, &alloc_len);
		if (r != kIOReturnSuccess) {
			return r;
		}
		rp->handle = h;
		return kIOReturnSuccess;
	}
	case NativeAdrenoMethodBoAllocMap: {
		/* GPU-51 Perf #9: combined BoAlloc + BoMap + BoCpuMap token in a single IOKit round-trip. */
		V2_IN(NativeAdrenoAbiBoAllocMap);
		V2_OUT(NativeAdrenoAbiBoAllocMapReply);
		if (!(rq->permissions & 1) || (rq->permissions & ~3u) || (rq->iova & 4095) || rq->reserved ||
		    rq->align_log2 < 12 || rq->align_log2 > 24 ||
		    rq->iova < fWinBase || rq->bytes > fWinSize || rq->iova - fWinBase > fWinSize - rq->bytes ||
		    (rq->align_log2 > 12 && (rq->iova & ((1ULL << rq->align_log2) - 1)) != 0)) {
			return kIOReturnBadArgument;
		}
		uint64_t h = 0, alloc_len = 0;
		IOReturn r = v2AllocBo(rq->bytes, rq->align_log2, rq->contiguous, &h, &alloc_len);
		if (r != kIOReturnSuccess) {
			return r;
		}
		IOLockLock(fLock);
		SweetV2BO *bo = v2Find(h);
		if (bo == NULL) {
			r = kIOReturnBadArgument;
		} else {
			r = v2MapPages(bo, rq->iova, rq->permissions);
			if (r != kIOReturnSuccess) {
				v2Release(bo);
			}
		}
		IOLockUnlock(fLock);
		if (r != kIOReturnSuccess) {
			IOLog("SWEET MTL: v2 %s: alloc-map of %llu KB at 0x%llx refused: 0x%x\n",
			    fName, rq->bytes >> 10, rq->iova, r);
			return r;
		}
		rp->handle = h;
		rp->iova = rq->iova;
		rp->cpu_token = (uint32_t)h;
		rp->cpu_bytes = alloc_len;
		return kIOReturnSuccess;
	}
	case NativeAdrenoMethodBoImport: {
		V2_IN(NativeAdrenoAbiBoImport);
		V2_OUT(NativeAdrenoAbiBoAllocReply);
		if (rq->address == 0 || ((rq->address | rq->bytes) & 4095) || rq->bytes == 0 ||
		    rq->bytes > (1ULL << NativeAdrenoAbiMaxBoBytesShift)) {
			return kIOReturnBadArgument;
		}
		if (!fSystem) {
			IOLockLock(fLock);
			bool over = fImportBytes + rq->bytes > (512ULL << 20);
			IOLockUnlock(fLock);
			if (over) {
				v2_err_log("import", "client wired-import cap (512 MB) reached");
				return kIOReturnNoMemory;
			}
		}
		/*
		 * 0941: the render server's imports (CA's surfaces, the camera's pictures) are tried again, up to 4 times
		 * 2-8 ms apart, before they are refused: a pin that fails while the pages are busy (being faulted in,
		 * wired by another import) succeeds a moment later, and a refused import of backboardd's is a missing
		 * layer. The prepare() results are logged with the refusal.
		 */
		IOMemoryDescriptor *md = NULL;
		bool pinned_ro = false;
		IOReturn pin_rw = kIOReturnSuccess, pin_ro = kIOReturnSuccess;
		for (uint32_t attempt = 0; md == NULL && attempt < (fSystem ? 4u : 1u); attempt++) {
			if (attempt) {
				IOSleep(2u << attempt);
			}
			pinned_ro = false;
			md = IOMemoryDescriptor::withAddressRange(rq->address, rq->bytes, kIODirectionInOut, fTask);
			if (md != NULL && (pin_rw = md->prepare()) != kIOReturnSuccess) {
				md->release();  /* read-only pages: pinned for reading */
				md = IOMemoryDescriptor::withAddressRange(rq->address, rq->bytes, kIODirectionOut, fTask);
				if (md != NULL && (pin_ro = md->prepare()) != kIOReturnSuccess) {
					md->release();
					md = NULL;
				} else if (md != NULL) {
					pinned_ro = true;
				}
			}
			if (md != NULL && attempt) {
				uint32_t retries = __atomic_fetch_add(&fImportRetries, 1, __ATOMIC_RELAXED) + 1;
				IOLog("SWEET MTL: v2 %s: import of %llu KB pinned on try %u (%u so far)\n", fName, rq->bytes >> 10,
				    attempt + 1, retries);
			}
		}
		if (md == NULL) {
			v2_err_log("import", "the pages could not be pinned");
			IOLog("SWEET MTL: v2 %s: import of %llu KB at 0x%llx refused (live imports %u, pin 0x%x/0x%x)\n", fName,
			    rq->bytes >> 10, rq->address, fImports - fImportFrees, pin_rw, pin_ro);
			return kIOReturnBadArgument;
		}
		IOLockLock(fLock);
		uint64_t h = 0;
		IOReturn r = (!fSystem && fImportBytes + rq->bytes > (512ULL << 20)) ? kIOReturnNoMemory :
		    v2NewSlot(md, rq->bytes, true, &h);
		if (r == kIOReturnSuccess) {
			fBO[h - 1].readOnly = pinned_ro;
			fImports++;
			fImportBytes += rq->bytes;
		}
		IOLockUnlock(fLock);
		if (r != kIOReturnSuccess) {
			md->complete();
			md->release();
			return r;
		}
		rp->handle = h;
		return kIOReturnSuccess;
	}
	case NativeAdrenoMethodBoMap: {
		V2_IN(NativeAdrenoAbiBoMap);
		const uint32_t outCap = (out != NULL && outSize != NULL) ? *outSize : 0;     /* 1314: room for the reply2 */
		V2_OUT(NativeAdrenoAbiBoMapReply);
		if (!(rq->permissions & 1) || (rq->permissions & ~3u) || (rq->iova & 4095) || rq->reserved) {
			return kIOReturnBadArgument;
		}
		IOLockLock(fLock);
		SweetV2BO *bo = v2Find(rq->handle);
		IOReturn r = kIOReturnSuccess;
		if (bo == NULL) {
			SweetV2BO *any = v2FindAny(rq->handle);
			r = (any != NULL && any->purged) ? kIOReturnNotReady : kIOReturnBadArgument;
		} else if (bo->iova != 0) {
			r = kIOReturnBusy;
		} else if (rq->iova < fWinBase || bo->bytes > fWinSize || rq->iova - fWinBase > fWinSize - bo->bytes ||
		    (bo->align_log2 > 12 && (rq->iova & ((1ULL << bo->align_log2) - 1)) != 0)) {
			r = kIOReturnBadArgument;
		}
		if (r == kIOReturnSuccess) {
			/* GPU-48 B6: honor rq->permissions (1 = RO -> SMMU AP=11) and enforce RO if pages were pinned RO. */
			uint32_t perms = bo->readOnly ? 1u : rq->permissions;
			r = v2MapPages(bo, rq->iova, perms);
		}
		if (r == kIOReturnSuccess) {
			rp->iova = rq->iova;
			if (outCap >= sizeof(NativeAdrenoAbiBoMapReply2)) {
				/* 1314: an import that is an IOSurface: the kernel owns its cache maintenance in flagged submissions */
				NativeAdrenoAbiBoMapReply2 *r2 = (NativeAdrenoAbiBoMapReply2 *)out;
				r2->surface_id = 0;
				r2->flags = 0;
				if (bo->imported && nami_surface_coh_mode() != 0 && v2BoSurface(bo)) {
					r2->surface_id = bo->surfId;
					r2->flags = NativeAdrenoAbiMapKernelCoherent;
				}
				*outSize = sizeof(NativeAdrenoAbiBoMapReply2);
			}
		}
		IOLockUnlock(fLock);
		if (r != kIOReturnSuccess) {
			/* 0928: Turnip takes any error here for a lost device (backboardd's screen stopped with the camera) */
			IOLog("SWEET MTL: v2 %s: map of handle %llu at 0x%llx refused: 0x%x\n", fName, rq->handle, rq->iova, r);
		}
		return r;
	}
	case NativeAdrenoMethodBoFree: {
		V2_IN(NativeAdrenoAbiBoFree);
		IOLockLock(fLock);
		SweetV2BO *bo = v2Find(rq->handle);
		bool wasGone = false;
		if (bo != NULL) {
			v2Release(bo);
		} else if (rq->handle >= 1 && rq->handle <= fBOCap &&
		    (fBO[rq->handle - 1].evicted || fBO[rq->handle - 1].purged)) {
			if (fBO[rq->handle - 1].purged && fPurgedCount > 0) {
				fPurgedCount--;
			}
			bzero(&fBO[rq->handle - 1], sizeof(SweetV2BO));
			wasGone = true;
		}
		IOLockUnlock(fLock);
		return (bo != NULL || wasGone) ? kIOReturnSuccess : kIOReturnBadArgument;
	}
	case NativeAdrenoMethodBoPurgeable: {
		/* GPU-54 G4.2: query or transition a pool-allocated BO between NonVolatile and Volatile. */
		V2_IN(NativeAdrenoAbiBoPurgeable);
		V2_OUT(NativeAdrenoAbiBoPurgeableReply);
		if (rq->flags != 0 || rq->state > NativeAdrenoPurgeableVolatile) {
			return kIOReturnBadArgument;
		}
		IOLockLock(fLock);
		SweetV2BO *bo = v2FindAny(rq->handle);
		IOReturn r = kIOReturnSuccess;
		if (bo == NULL || bo->imported || bo->evicted) {
			r = kIOReturnBadArgument;
		} else if (bo->purged || bo->md == NULL) {
			/* Already reclaimed: stays Empty on KeepCurrent, NonVolatile, or Volatile. */
			rp->state = NativeAdrenoPurgeableEmpty;
		} else if (rq->state == NativeAdrenoPurgeableKeepCurrent) {
			rp->state = bo->volatileState ? NativeAdrenoPurgeableVolatile : NativeAdrenoPurgeableNonVolatile;
		} else if (rq->state == NativeAdrenoPurgeableNonVolatile) {
			if (bo->volatileState) {
				bo->volatileState = false;
				bo->volatileAbs = 0;
				if (fVolatileCount > 0) {
					fVolatileCount--;
				}
			}
			rp->state = NativeAdrenoPurgeableNonVolatile;
		} else {
			/* NativeAdrenoPurgeableVolatile: snapshot per-ring client fences so in-flight jobs protect it. */
			if (!bo->volatileState) {
				bo->volatileState = true;
				bo->volatileAbs = mach_absolute_time();
				fVolatileCount++;
			}
			for (uint32_t ri = 0; ri < NAMI_SURF_MAX_RINGS; ri++) {
				uint32_t cf = fLastFence[ri];
				uint32_t bf = bo->lastFence[ri];
				if (cf != 0 && (bf == 0 || (int32_t)((cf - bf) << NAMI_SURF_FENCE_SEQ_SHIFT) > 0)) {
					bo->lastFence[ri] = cf;
				}
			}
			rp->state = NativeAdrenoPurgeableVolatile;
		}
		IOLockUnlock(fLock);
		return r;
	}
	case NativeAdrenoMethodBoCpuMap: {
		V2_IN(NativeAdrenoAbiBoCpuMap);
		V2_OUT(NativeAdrenoAbiBoCpuMapReply);
		IOLockLock(fLock);
		SweetV2BO *bo = v2Find(rq->handle);
		SweetV2BO *any = bo == NULL ? v2FindAny(rq->handle) : NULL;
		IOReturn r = (any != NULL && any->purged) ? kIOReturnNotReady :
		    (bo == NULL || bo->imported ? kIOReturnBadArgument : kIOReturnSuccess);
		if (r == kIOReturnSuccess) {
			rp->token = (uint32_t)rq->handle;       /* clientMemoryForType type */
			rp->bytes = bo->md->getLength();
		}
		IOLockUnlock(fLock);
		return r;
	}
	case NativeAdrenoMethodBoCpuUnmap:
		return kIOReturnSuccess;        /* the mapping is the client's (IOConnectUnmapMemory64) */
	case NativeAdrenoMethodSubmit: {
		/*
		 * 1038: up to kern.sweet_gpu_ibmax buffers (default 16 = NativeAdrenoAbiMaxBuffers): past 16 the extra
		 * NativeAdrenoAbiSubmitBuffer entries follow the fixed array, the record grows by 24 bytes per entry.
		 */
		if (in == NULL || inSize < sizeof(NativeAdrenoAbiSubmit)) {
			return kIOReturnBadArgument;
		}
		const NativeAdrenoAbiSubmit *rq = (const NativeAdrenoAbiSubmit *)in;
		uint32_t nmax = accel_ibmax();
		if (nmax > SWEET_V2_IB_HW) {
			nmax = SWEET_V2_IB_HW;
		}
		uint32_t nbuf = rq->buffer_count;
		if (nbuf == 0 || nbuf > nmax || nbuf > SWEET_V2_IB_HW) {
			return kIOReturnBadArgument;
		}
		uint32_t extra = nbuf > NativeAdrenoAbiMaxBuffers ? nbuf - NativeAdrenoAbiMaxBuffers : 0;
		/* 1104: flags bit 0 (NativeAdrenoAbiSubmitWritesDisplay) accepted, any other bit refused as before */
		uint32_t base = (uint32_t)(sizeof(NativeAdrenoAbiSubmit) + extra * sizeof(NativeAdrenoAbiSubmitBuffer));
		const NativeAdrenoAbiSubmitBoList *bl = NULL;
		const NativeAdrenoAbiSubmitBo *bos = NULL;
		if ((rq->flags & NativeAdrenoAbiSubmitBoListFlag) != 0 &&
		    inSize >= base + sizeof(NativeAdrenoAbiSubmitBoList)) {
			/* 1258: the BOs the job uses follow the buffers */
			bl = (const NativeAdrenoAbiSubmitBoList *)((const uint8_t *)in + base);
			bos = (const NativeAdrenoAbiSubmitBo *)(bl + 1);
			if (bl->reserved != 0 || bl->count > (inSize - base - sizeof(NativeAdrenoAbiSubmitBoList)) / sizeof(NativeAdrenoAbiSubmitBo)) {
				return kIOReturnBadArgument;
			}
			base += (uint32_t)(sizeof(NativeAdrenoAbiSubmitBoList) + bl->count * sizeof(NativeAdrenoAbiSubmitBo));
		} else if ((rq->flags & NativeAdrenoAbiSubmitBoListFlag) != 0) {
			return kIOReturnBadArgument;
		}
		/* GPU-54 G1.4: optional cross-process shared event wait/signal list follows optional BoList */
		const NativeAdrenoAbiSubmitEventList *el = NULL;
		const NativeAdrenoAbiSubmitEvent *evs = NULL;
		if ((rq->flags & NativeAdrenoAbiSubmitEventListFlag) != 0) {
			if (inSize < base + sizeof(NativeAdrenoAbiSubmitEventList)) {
				return kIOReturnBadArgument;
			}
			el = (const NativeAdrenoAbiSubmitEventList *)((const uint8_t *)in + base);
			evs = (const NativeAdrenoAbiSubmitEvent *)(el + 1);
			if (el->reserved != 0 || el->count == 0 || el->count > NativeAdrenoAbiMaxSubmitEvents ||
			    el->count > (inSize - base - sizeof(NativeAdrenoAbiSubmitEventList)) / sizeof(NativeAdrenoAbiSubmitEvent)) {
				return kIOReturnBadArgument;
			}
			base += (uint32_t)(sizeof(NativeAdrenoAbiSubmitEventList) + el->count * sizeof(NativeAdrenoAbiSubmitEvent));
		}
		if ((rq->flags & ~SWEET_V2_SUBMIT_FLAGS) ||
		    inSize != base || ((rq->flags & NativeAdrenoAbiSubmitKernelCoherent) != 0 && bl == NULL)) {
			return kIOReturnBadArgument;
		}
		V2_OUT(NativeAdrenoAbiSubmitReply);
		SweetV2HeldSurfaces held;
		uint64_t fence = 0;
		IOReturn r = v2SubmitOne(rq, nbuf, bl, bos, el, evs, &held, false, &fence);
		if (r == kIOReturnSuccess) {
			rp->fence = fence;
		}
		return r;
	}
	case NativeAdrenoMethodSubmitBatch: {
		/* GPU-55 G4.6: multi-CB batch submission in one IOKit round-trip, sharing client surface
		 * retention across the batch and running the exact v2SubmitOne path for every item. */
		V2_IN(NativeAdrenoAbiSubmitBatch);
		V2_OUT(NativeAdrenoAbiSubmitBatchReply);
		if (rq->count == 0 || rq->count > NativeAdrenoAbiMaxBatchSubmits ||
		    (rq->flags & ~NativeAdrenoBatchContinueOnError) != 0) {
			return kIOReturnBadArgument;
		}
		const bool contOnErr = (rq->flags & NativeAdrenoBatchContinueOnError) != 0;
		uint32_t nmax = accel_ibmax();
		if (nmax > NativeAdrenoAbiMaxBuffers) {
			nmax = NativeAdrenoAbiMaxBuffers;
		}
		const uint32_t disallowedItemFlags = NativeAdrenoAbiSubmitBoListFlag |
		    NativeAdrenoAbiSubmitKernelCoherent | NativeAdrenoAbiSubmitEventListFlag;
		SweetV2HeldSurfaces held;
		held.n = 0;
		if (nami_surface_inuse_mode() != 0) {
			held.n = v2CollectSurfaces(NULL, 0, false, held.ids, held.pas, held.wr);
			if (held.n > 0) {
				(void)nami_surface_retain_batch(held.ids, held.pas, held.n, held.surfs);
			}
		}
		for (uint32_t i = 0; i < rq->count; i++) {
			const NativeAdrenoAbiSubmit *item = &rq->items[i];
			IOReturn ir = kIOReturnSuccess;
			uint64_t fence = 0;
			if (item->buffer_count == 0 || item->buffer_count > nmax ||
			    (item->flags & ~SWEET_V2_SUBMIT_FLAGS) != 0 ||
			    (item->flags & disallowedItemFlags) != 0) {
				ir = kIOReturnBadArgument;
			} else {
				ir = v2SubmitOne(item, item->buffer_count, NULL, NULL, NULL, NULL, &held, true, &fence);
			}
			rp->items[i].status = (int32_t)ir;
			if (ir == kIOReturnSuccess) {
				rp->items[i].fence = fence;
				rp->submitted++;
			} else {
				rp->items[i].fence = 0;
				if (!contOnErr) {
					for (uint32_t j = i + 1; j < rq->count; j++) {
						rp->items[j].fence = 0;
						rp->items[j].status = (int32_t)kIOReturnAborted;
					}
					break;
				}
			}
		}
		if (held.n > 0) {
			nami_surface_release_batch(held.surfs, held.n);
		}
		v2QueryStatus(&rp->faults, &rp->suspends);
		return kIOReturnSuccess;
	}
	case NativeAdrenoMethodWaitFence: {
		V2_IN(NativeAdrenoAbiWaitFence);
		if (nami_gpu_wait_fence_ns((uint32_t)rq->fence, rq->timeout_ns)) {
			if (rq->timeout_ns >= 1000000000ULL) {	/* Turnip waits in 100 ms slices: only long waits are news */
				v2_err_log("wait fence", "timeout");
			}
			return kIOReturnTimeout;
		}
		/* GPU-54 G1.4: ensure any shared-event signals bound to completed fences are visible before returning. */
		accel_event_drain_done();
		/* GPU-51 Perf #9: optional inline status reply avoids per-CB GetStatus round-trip. */
		if (out != NULL && outSize != NULL && *outSize >= sizeof(NativeAdrenoAbiWaitFenceReply)) {
			NativeAdrenoAbiWaitFenceReply *wr = (NativeAdrenoAbiWaitFenceReply *)out;
			uint64_t faults = 0, suspends = 0;
			v2QueryStatus(&faults, &suspends);
			wr->faults = faults;
			wr->suspends = suspends;
			*outSize = sizeof(NativeAdrenoAbiWaitFenceReply);
		}
		return kIOReturnSuccess;
	}
	case NativeAdrenoMethodGetTimestamp: {
		V2_OUT(NativeAdrenoAbiTimestamp);
		rp->ticks = accel_timestamp();
		return kIOReturnSuccess;
	}
	case NativeAdrenoMethodGetStatus: {
		V2_OUT(NativeAdrenoAbiStatus);
		v2QueryStatus(&rp->faults, &rp->suspends);
		return kIOReturnSuccess;
	}
	case NativeAdrenoMethodSetMetadata:
		return kIOReturnSuccess;        /* only for dma-buf exports, which Darwin has not */
	case NativeAdrenoMethodGetMetadata: {
		V2_OUT(NativeAdrenoAbiMetadata);
		/*
		 * 1111 / SYS-67: an imported BO backed by a compressed-ready display scanout surface returns its
		 * vendor-tagged modifier layout (fourcc tag from the active GPU kext, e.g. 'UBWC' or 'AFBC',
		 * followed by version, meta offset/pitch/size, data offset/pitch, vendor param) when both the
		 * GPU and display advertise and enable that modifier. Asking activates compressed scanout on
		 * the surface. Every other BO, or when the modifier is disabled, returns bytes = 0 (linear).
		 */
		const NativeAdrenoAbiMetadata *rq = in != NULL && inSize == sizeof(NativeAdrenoAbiMetadata) ?
		    (const NativeAdrenoAbiMetadata *)in : NULL;
		uint32_t gpu_mod = 0, gpu_fourcc = 0;
		struct nami_gpu_device_info dinfo;
		bzero(&dinfo, sizeof(dinfo));
		const struct nami_gpu_accel_ops *aops = nami_gpu_accel();
		if (aops != NULL && aops->get_device_info != NULL && aops->get_device_info(&dinfo)) {
			gpu_mod = dinfo.surface_mod;
			gpu_fourcc = dinfo.surface_mod_fourcc;
		} else {
			struct nami_gpu_caps caps;
			if (nami_gpu_caps_get(&caps)) {
				gpu_mod = caps.surface_mod;
				gpu_fourcc = caps.surface_mod_fourcc;
			}
		}
		if (rq == NULL || gpu_mod == 0 || gpu_fourcc == 0 ||
		    !nami_display_mod_enabled(gpu_mod) || nami_surface_scan_mod_boot() == 0) {
			return kIOReturnSuccess;        /* bytes 0 */
		}
		uint64_t pa = 0;
		IOByteCount len = 0;
		IOLockLock(fLock);
		SweetV2BO *bo = v2Find(rq->handle);
		if (bo != NULL && bo->imported) {
			pa = bo->md->getPhysicalSegment(0, &len, kIOMemoryMapperNone);
			len = bo->md->getLength();
		}
		IOLockUnlock(fLock);
		NamiSurface *s = pa != 0 ? (NamiSurface *)nami_surface_scan_find_pa(pa) : NULL;
		bool appSurf = false;
		if (s == NULL && pa != 0 && nami_gpu_app_ubwc_get() != 0) {
			uint32_t sid = nami_surface_find_id_by_pa(pa);
			NamiSurface *cand = sid != 0 ? (NamiSurface *)nami_surface_retain_by_id(sid) : NULL;
			if (cand != NULL && cand->pa0 == pa && cand->scanSlot == 0 && cand->appModEligible != 0) {
				bool live = __atomic_load_n(&cand->modLive, __ATOMIC_ACQUIRE) != 0;
				if (!live) {
					if (__atomic_load_n(&cand->linearUsed, __ATOMIC_ACQUIRE) != 0) {
						nami_app_ubwc_note_skip(0);
						cand->release();
						cand = NULL;
					} else if (cand->ownerTask != current_task()) {
						nami_app_ubwc_note_skip(1);
						cand->release();
						cand = NULL;
					}
				}
				if (cand != NULL) {
					s = cand;
					appSurf = true;
				}
			} else {
				OSSafeReleaseNULL(cand);
			}
		}
		struct nami_surface_mod_layout ml;
		if (s == NULL || !nami_surface_get_mod_layout(s, &ml) ||
		    ml.modifier != gpu_mod || !ml.ready ||
		    len < (uint64_t)ml.data_offset + (uint64_t)ml.data_pitch * ((s->height + 15) & ~15u)) {
			OSSafeReleaseNULL(s);
			return kIOReturnSuccess;
		}
		uint32_t w[8] = { gpu_fourcc, ml.version, ml.meta_offset, ml.meta_pitch, ml.meta_size,
			          ml.data_offset, ml.data_pitch, ml.vendor_param };
		if (rq->bytes >= sizeof(w)) {
			memcpy(rp->text, w, sizeof(w));
			rp->bytes = sizeof(w);
			rp->handle = rq->handle;
			if (nami_surface_activate_mod(s, gpu_mod)) {
				if (appSurf) {
					static uint32_t app_ubwc_logged;
					nami_app_ubwc_note_live();
					if (__atomic_fetch_add(&app_ubwc_logged, 1u, __ATOMIC_RELAXED) < 32u) {
						IOLog("NAMI GPU: v2 %s: app mod 0x%x: surface %u (%ux%u, PA %#llx) compressed (meta %#x/%u, colour %#x/%u)\n",
						    fName, gpu_mod, s->id, s->width, s->height, (unsigned long long)s->pa0,
						    ml.meta_offset, ml.meta_pitch, ml.data_offset, ml.data_pitch);
					}
				} else {
					IOLog("SWEET MTL: v2 %s: mod 0x%x: surface %u (slot %u, PA %#llx) compressed from now on (meta %#x/%u, colour %#x/%u)\n",
					    fName, gpu_mod, s->id, s->scanSlot - 1, s->scanPA, ml.meta_offset, ml.meta_pitch, ml.data_offset, ml.data_pitch);
				}
			}
		}
		s->release();
		return kIOReturnSuccess;
	}
	case NativeAdrenoMethodCreateQueue: {
		uint32_t prio = NativeAdrenoPriorityDefault;
		if (in != NULL && inSize == sizeof(NativeAdrenoAbiQueueCreate)) {
			const NativeAdrenoAbiQueueCreate *qc = (const NativeAdrenoAbiQueueCreate *)in;
			if (qc->queue != 0 || qc->flags != 0 || qc->priority > NativeAdrenoPriorityCompositor) {
				return kIOReturnBadArgument;
			}
			prio = qc->priority;
		} else if (in != NULL && inSize == sizeof(NativeAdrenoAbiQueue)) {
			const NativeAdrenoAbiQueue *q = (const NativeAdrenoAbiQueue *)in;
			if (q->queue != 0) {
				return kIOReturnBadArgument;
			}
		} else if (inSize != 0) {
			return kIOReturnBadArgument;
		}
		V2_OUT(NativeAdrenoAbiQueueReply);
		uint64_t qid = 0;
		IOLockLock(fLock);
		for (uint32_t i = 0; i < SWEET_V2_MAX_QUEUES; i++) {
			if ((fQueueUsed[i >> 6] & (1ULL << (i & 63))) == 0) {
				fQueueUsed[i >> 6] |= (1ULL << (i & 63));
				fQueuePrio[i] = (uint8_t)prio;
				qid = (uint64_t)(i + 1);
				break;
			}
		}
		IOLockUnlock(fLock);
		rp->queue = qid != 0 ? qid : (uint64_t)(SWEET_V2_MAX_QUEUES + 1);
		return kIOReturnSuccess;
	}
	case NativeAdrenoMethodCloseQueue: {
		if (in != NULL && inSize == sizeof(NativeAdrenoAbiQueue)) {
			const NativeAdrenoAbiQueue *q = (const NativeAdrenoAbiQueue *)in;
			if (q->queue >= 1 && q->queue <= SWEET_V2_MAX_QUEUES) {
				uint32_t qi = (uint32_t)(q->queue - 1);
				IOLockLock(fLock);
				fQueueUsed[qi >> 6] &= ~(1ULL << (qi & 63));
				fQueuePrio[qi] = NativeAdrenoPriorityDefault;
				IOLockUnlock(fLock);
			}
		}
		return kIOReturnSuccess;
	}
	default:
		return kIOReturnUnsupported;
	}
#undef V2_IN
#undef V2_OUT
}

/*
 * 1159: kern.sweet_gpustats (bsd/dev/sweet_gpu.c, its thread, once a second): Apple's IOAccelerator
 * "PerformanceStatistics" on the published service; on = 0 removes it.
 */
static void
sweet_gpustats_num(OSDictionary *d, const char *key, uint64_t v, unsigned bits)
{
	OSNumber *n = OSNumber::withNumber(v, bits);
	if (n) {
		d->setObject(key, n);
		n->release();
	}
}

extern "C" void
nami_gpu_accel_gpustats(int on, uint32_t dev, uint32_t ren, uint32_t til, uint64_t inuse, uint64_t alloc, uint64_t rec)
{
	if (sweet_mtl_service == NULL) {
		return;
	}
	if (!on) {
		sweet_mtl_service->removeProperty("PerformanceStatistics");
		return;
	}
	OSDictionary *d = OSDictionary::withCapacity(8);
	if (d == NULL) {
		return;
	}
	sweet_gpustats_num(d, "Device Utilization %", dev, 32);
	sweet_gpustats_num(d, "Renderer Utilization %", ren, 32);
	sweet_gpustats_num(d, "Tiler Utilization %", til, 32);
	sweet_gpustats_num(d, "In use system memory", inuse, 64);
	sweet_gpustats_num(d, "Alloc system memory", alloc, 64);
	sweet_gpustats_num(d, "recoveryCount", rec, 64);
	sweet_mtl_service->setProperty("PerformanceStatistics", d);
	d->release();
}
#endif /* ARM64_BOARD_CONFIG_NAMI */
