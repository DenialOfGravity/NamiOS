/*
 * Built-in IOSurface for SWEET (see SweetSurface.cpp).
 *
 * Shared with SweetFramebuffer.cpp: the framebuffer looks surfaces up by
 * id when a swap names them and publishes the panel memory itself as the
 * default framebuffer surface.
 */
#ifndef _SWEET_SURFACE_H
#define _SWEET_SURFACE_H

#include <pexpert/arm64/board_config.h>

#if defined(SWEET)
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <libkern/c++/OSObject.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <mach/mach_types.h>

#define SWEET_SURFACE_MAX_PLANES        20
/* GPU-54: 4 hardware GPU priority rings; 2-bit ring index in fence bits 30..31, 30-bit seq in bits 0..29 */
#define NAMI_SURF_MAX_RINGS             4u
#define NAMI_SURF_FENCE_RING_SHIFT      30u
#define NAMI_SURF_FENCE_RING_MASK       3u
#define NAMI_SURF_FENCE_SEQ_SHIFT       2u

struct sweet_surface_plane {
	uint32_t width, height, bytesPerRow, offset, size;
	uint16_t bytesPerElement;
	uint8_t  elementWidth, elementHeight;
};

class NamiSurface : public OSObject {
	OSDeclareDefaultStructors(NamiSurface);

public:
	uint32_t id;
	uint64_t evictToken;            /* GPU-43: its last emptying, for the GPU mappings to restore */
	uint32_t width, height, bytesPerRow, offset, pixelFormat, allocSize;
	uint16_t bytesPerElement;
	uint8_t  elementWidth, elementHeight;
	uint32_t cacheMode, planeCount, parentID;
	struct sweet_surface_plane planes[SWEET_SURFACE_MAX_PLANES];

	IOMemoryDescriptor       *memory;       /* pixels (buffer or physical) */
	IOOptionBits              mapCache;     /* cache mode for user mappings */
	IOBufferMemoryDescriptor *state;        /* shared state page, read-only for users */
	IOMemoryMap              *kernelMap;    /* lazily created for kernel copies */
	uint32_t                  scanSlot;     /* 0975: 1 + its scanout slot (sweetscanout), 0 = ordinary memory */
	uint64_t                  scanPA;       /* 0975: the slot's physical address (contiguous, below 4 GB) */
	volatile SInt32           displayUse;   /* 0976: frames of it the display holds (queued, flipping, shown) */
	volatile SInt32           clientUse;    /* 0976: IOSurfaceIncrementUseCount - Decrement from userland */
	volatile SInt32           clientUse1;   /* 0983: ... category 1 */
	volatile SInt32           portUse;      /* SYS-04: mach ports that name it (SweetSurfaceSendRight) */
	/*
	 * 1111 / SYS-55: vendor-neutral compressed/tiled display surface modifier layout
	 * computed by the active display driver's nami_surface_mod_ops callback (e.g. UBWC,
	 * AFBC, AFRC, DCC). Pixels stay linear until a GPU client activates the modifier via
	 * nami_surface_activate_mod(), setting modLive = 1. Anonymous unions preserve thin
	 * ubwc* field aliases for QcomDisplayMDSS / QcomCameraVenus without vendor math here.
	 */
	uint32_t                  modModifier;    /* active NAMI_DISP_MOD_* (0 = linear) */
	uint32_t                  modVersion;     /* vendor modifier version */
	uint32_t                  modVendorParam; /* opaque vendor param (e.g. HBB / superblock) */
	union { uint32_t modMeta;      uint32_t ubwcMeta; };
	union { uint32_t modMetaPitch; uint32_t ubwcMetaPitch; };
	union { uint32_t modMetaSize;  uint32_t ubwcMetaSize; };
	union { uint32_t modData;      uint32_t ubwcData; };
	union { uint32_t modDataPitch; uint32_t ubwcDataPitch; };
	union { uint8_t  modReady;     uint8_t  ubwcReady; };
	union { volatile uint8_t modLive; volatile uint8_t ubwcLive; };
	uint8_t                   appModEligible; /* GPU-52 G1.7: non-scanout app surface pre-sized for native UBWC */
	volatile uint8_t          linearUsed;     /* GPU-52 G1.7: CPU-locked, M2Scaler, or linear-GPU used (never flip to UBWC) */
	/* 1258 (kern.sweet_surf_inuse, SweetSurface.cpp sweet_inuse_*): GPU holds */
	uint64_t                  pa0;          /* physical address of byte 0 (GPU imports are matched by it) */
	volatile SInt32           gpuHold;      /* 1 while a GPU job that uses it has not landed */
	uint32_t                  gpuPending;   /* 1258: submissions between PENDING and fence/CANCEL (sweet_inuse_lock) */
	uint32_t                  gpuWritePending; /* 1258: write submissions between PENDING and fence/CANCEL */
	uint32_t                  gpuPendingRing[NAMI_SURF_MAX_RINGS];      /* GPU-48 B8 / GPU-54: per-ring pending holds */
	uint32_t                  gpuWritePendingRing[NAMI_SURF_MAX_RINGS]; /* GPU-48 B8 / GPU-54: per-ring pending write holds */
	/* GPU-42 / GPU-54: per GPU ring (fence bits 30..31; ring sequences do not compare across rings). 0: none */
	uint32_t                  gpuFence[NAMI_SURF_MAX_RINGS];      /* newest job's fence per ring */
	uint32_t                  gpuWriteFence[NAMI_SURF_MAX_RINGS]; /* newest writing job's fence per ring */
	uint64_t                  gpuHoldAbs;   /* when the hold began or was last moved on */
	/* 1314 (kern.sweet_surf_coh, SweetSurfaceCoh.cpp): kernel-owned CPU cache coherency */
	volatile uint32_t         cohWriteFence[NAMI_SURF_MAX_RINGS]; /* GPU-19 / GPU-54: per-ring (0..3) fence from flagged GPU writes */
	volatile uint64_t         cohDirtyGen;  /* GPU-48 B3: bumped on CPU write unlock/purge/reback */
	volatile uint8_t          cohClean;     /* 1: no CPU write since the last clean (0 at creation: clean first) */
	volatile uint8_t          cohCleaning;  /* GPU-48 B3: 1 while a coh_flush clean is in flight (coh_lock) */
	volatile uint8_t          cohInvalBusy; /* GPU-48 B3: 1 while a coh_flush invalidate is in flight (coh_lock) */
	volatile uint8_t          cohHwCoherent;/* SYS-43: 1 when written by hardware-coherent GPU (skip PoC flush) */
	volatile uint8_t          cohDirtyTracked;/* GPU-51: 1 when user PTE modify bits track CPU writes since last clean */
	/* DSP-07 B.1 / DSP-09 B: CICP color metadata from create props / sel 0x1b SetBulkAttachments */
	volatile uint8_t          ycbcrMatrix;      /* 0=unset, 1=709, 5/6=601, 7=240M, 9=2020 */
	volatile uint8_t          colorPrimaries;   /* 0=unset, 1=709, 9=2020, 12=P3_D65 */
	volatile uint8_t          transferFunction; /* 0=unset, 1=709, 13=sRGB, 16=PQ, 18=HLG */
	volatile uint8_t          edrLayer;         /* GPU-23: 1 = CoreAnimation's HDR output ('CA Forward DM') or its scaler copy */
	/* IOSurface values dictionary (sel 9 SetValue, sel 10 CopyValue/SyncValues, sel 11 RemoveValue) */
	OSDictionary             *values;           /* key/value attachments (e.g. CVPixelBuffer ExtendedPixels) */
	OSData                   *valuesBin;        /* cached OSSerializeBinary of values */
	uint32_t                  valuesGen;        /* sharedState+0x20: odd counter bumped by (g + 2) | 1 */
	/* GPU-23: purgeable state, SMMU/CPU lock pins, and per-task ledger ownership */
	volatile SInt32           pinCount;         /* active sweet_vmmu_pin_surface holds (Venus/ICP/M2Scaler) */
	volatile SInt32           lockCount;        /* active trapLock holds */
	uint32_t                  purgeableState;   /* kIOSurfacePurgeableNonVolatile(0) / Volatile(1) / Empty(2) */
	task_t                    ownerTask;        /* task charged in task_ledgers (NULL if unbilled/disowned) */
	NamiSurface             *ownerPrev;        /* doubly-linked list under sweet_owner_lock */
	NamiSurface             *ownerNext;
	int                       ownerLedgerTag;   /* VM_LEDGER_TAG_DEFAULT..NEURAL (1..5) */
	uint8_t                   ownerNoFootprint; /* 1 if VM_LEDGER_FLAG_NO_FOOTPRINT */
	uint8_t                   ownerCharged;     /* 1 while allocSize is credited to ownerTask->ledger */
	uint8_t                   isBuffer;         /* 1 for buffer-backed ordinary surfaces */

	bool init() APPLE_KEXT_OVERRIDE { return OSObject::init(); }
	void free() APPLE_KEXT_OVERRIDE;

	/* Kernel address of the pixels (mapped on first use), or 0. */
	uintptr_t kernelAddress();
};

/* Retained surface for an id, or NULL. */
NamiSurface *sweet_surface_copy(uint32_t id);
IOMemoryDescriptor *sweet_surface_pin_memory(NamiSurface *s);
void sweet_surface_unpin_memory(NamiSurface *s, IOMemoryDescriptor *md);

/*
 * 0975: scanout slots (boot-arg sweetscanout, SweetSurface.cpp). The surface in slot n, retained, and the slot's
 * address (also when it is free: slots are never given back), or NULL.
 */
#define SWEET_SCAN_SLOTS                7
#define SWEET_SCAN_SLOT_LEN             0xab8000ULL     /* 4608 x 2436, 16 KB pages */
/*
 * 1111 / DSP-09 C: with boot-arg sweetubwc=1|2 the slots are made this long instead: fits up to 390 pt
 * (1170x2532 RGBA8 UBWC: meta 128x640 = 80 KB + colour 4864x2544 = 12084 KB = 0xbe1000, rounded to 0xc00000).
 * Slot 0 ends at 0xa2000000, still 2 MB below the backlight packet (0xa2200000).
 */
#define SWEET_SCAN_SLOT_LEN_UBWC        0xc00000ULL
uint64_t sweet_surface_scan_len(void);
#include "nami_display.h"
/* 1111: boot-arg sweetubwc (0 default: as 1110; 1 UBWC-sized slots, kern.sweet_ubwc_disp 0; 2 also kern.sweet_ubwc_disp 1) */
uint32_t sweet_surface_ubwc_boot(void);
extern "C" int sweet_ubwc_disp;       /* 1111: kern.sweet_ubwc_disp (bsd/dev/sweet_gpu.c) */
/*
 * 1111: the scanout-slot surface whose memory starts at physical address pa (retained), or NULL: NamiAccelerator's
 * GetMetadata finds the display surface behind an imported BO this way.
 */
NamiSurface *sweet_surface_scan_find_pa(uint64_t pa);
uint32_t sweet_surface_scan_mode(void);
NamiSurface *sweet_surface_scan_copy(uint32_t slot, uint64_t *pa);
/* 0979: the slots' memory made at boot (AppleCLCD::start, before userland fragments RAM); a slot's memory (retained) */
void sweet_surface_scan_reserve(void);
/*
 * 0983: a scanout-slot surface's use counts into its shared state page (+0x18: category 0 low, 1 high), as
 * IOSurfaceIsInUse reads them: category 0 = userland's + the frames the display holds. CA's swap chain then sees
 * the surface on screen as in use, as on an iPhone (IOMFB keeps a use count on what it scans out).
 */
void sweet_surface_publish_use(NamiSurface *s);
/*
 * 1258: kern.sweet_surf_inuse (boot-arg sweetsurfinuse, default 0 = 0983 exactly). Non-zero: every surface publishes
 * clientUse + displayUse + gpuHold at state page +0x18 (what IOSurfaceIsInUse reads); bit 1 (2) a 5 s klog line,
 * bit 2 (4) no GPU holds (use counts only), bit 3 (8) IOSurfaceLock waits for the GPU jobs that use the surface.
 * GPU imports (NamiAccelerator v2 BoImport) are matched to a surface by the physical address of their first byte.
 */
extern "C" int sweet_surface_inuse_mode(void);
uint32_t sweet_surface_find_pa(uint64_t pa);    /* id of the surface whose byte 0 is at pa, else 0 */
#define SWEET_SURF_FENCE_PENDING        0u              /* hold before the submission: its fence is not known yet */
#define SWEET_SURF_FENCE_CANCEL         0xffffffffu     /* the submission failed: pending holds go */
/*
 * Each surface (by id, if its byte 0 is still at pas[i]) is in use until fence lands; writes[i]: the job writes it.
 * Called with SWEET_SURF_FENCE_PENDING before the submission and with its fence (or CANCEL) after it.
 */
void sweet_surface_gpu_hold(const uint32_t *ids, const uint64_t *pas, const uint8_t *writes, uint32_t n, uint32_t fence,
    uint8_t *pend);
void sweet_surface_xring_sample(NamiSurface *s, uint32_t other, bool wait_pending, uint64_t dl_abs,
    uint32_t *write_fence_out, uint32_t *use_fence_out); /* GPU-48 B8 */
void sweet_surface_import_stat(bool matched);
void sweet_surface_submit_stat(bool listed, uint32_t named, uint32_t held, bool overflow);
IOMemoryDescriptor *sweet_surface_scan_md(uint32_t slot, uint64_t *pa);
/*
 * 1314: kern.sweet_surf_coh (SweetSurfaceCoh.cpp). Before a flagged submission (NativeAdrenoAbiSubmitKernelCoherent):
 * the surfaces a CPU wrote since their last clean are cleaned + invalidated; after it: the written ones are marked
 * with the fence (the next IOSurfaceLock waits for it and invalidates). trapLock/trapUnlock call the lock hooks.
 */
extern "C" int sweet_surf_coh_get(void);    /* 1318: kern.sweet_surf_coh, start value from boot-arg sweetui90 bit 0 */
void sweet_surface_coh_before(const uint32_t *ids, const uint64_t *pas, uint32_t n);
void sweet_surface_xring_wait(const uint32_t *ids, const uint64_t *pas, const uint8_t *writes, uint32_t n); /* GPU-42 */
void sweet_surface_coh_after(const uint32_t *ids, const uint64_t *pas, const uint8_t *writes, uint32_t n, uint32_t fence);
void sweet_surface_coh_lock(NamiSurface *s, uint32_t options);   /* IOSurfaceLock's options */
void sweet_surface_coh_unlock(NamiSurface *s, bool readOnly);
void sweet_surface_coh_unlock_kernel(NamiSurface *s, bool readOnly); /* GPU-51: kernel KVA write clears cohDirtyTracked */

/* SYS-43 / GPU-51: internal backend entry points wired into core/nami_surface.h nami_surface_ops */
extern "C" {
void nami_surface_coh_before_impl(const uint32_t *ids, const uint64_t *pas, uint32_t n, uint32_t coh_flags);
void nami_surface_coh_after_impl(const uint32_t *ids, const uint64_t *pas, const uint8_t *writes,
    uint32_t n, uint32_t queue_id, uint64_t fence, uint32_t coh_flags);
void nami_surface_xqueue_wait_impl(const uint32_t *ids, const uint64_t *pas, const uint8_t *writes,
    uint32_t n, uint32_t queue_id);
void nami_surface_coh_before_handles_impl(void *const *handles, uint32_t n, uint32_t coh_flags);
void nami_surface_coh_after_handles_impl(void *const *handles, const uint8_t *writes,
    uint32_t n, uint32_t queue_id, uint64_t fence, uint32_t coh_flags);
void nami_surface_xqueue_wait_handles_impl(void *const *handles, const uint8_t *writes,
    uint32_t n, uint32_t queue_id);
}

/*
 * Publish physical memory (the panel framebuffer) as a surface. Returns a
 * retained surface that stays in the id table until released by the caller
 * and every user.
 */
NamiSurface *sweet_surface_create_physical(uint64_t phys, uint32_t width,
    uint32_t height, uint32_t bytesPerRow, uint32_t pixelFormat);

/* Send right for the surface in task (IOSurfaceLookupFromMachPort). */
mach_port_name_t sweet_surface_port_in_task(NamiSurface *surface, task_t task);

/* GPU-23: purgeable eviction, task exit disown, and stats hooks */
extern "C" uint64_t sweet_surface_purge_pressure(int pressure_level);
extern "C" void sweet_surface_task_disown(task_t task);
extern "C" int sweet_surf_stats(char *buf, size_t len);
extern "C" uint64_t sweet_surf_purged_count(void);

/* GPU-52 G1.7: native UBWC on eligible >=500x500 BGRA/RGBA app IOSurfaces */
extern "C" int nami_gpu_app_ubwc_get(void);
extern "C" void nami_app_ubwc_note_skip(uint32_t kind);
extern "C" void nami_app_ubwc_note_live(void);
extern "C" int nami_app_ubwc_stats(char *buf, size_t len);

/* GPU-54 G1.4: kernel-internal NamiSharedEvent KPI for cross-process GPU ring sync */
extern "C" {
void    *nami_shared_event_lookup_port(void *task, uint32_t port_name);
void     nami_shared_event_retain(void *ev);
void     nami_shared_event_release(void *ev);
uint64_t nami_shared_event_value(void *ev);
void     nami_shared_event_signal(void *ev, uint64_t value);
int      nami_shared_event_wait(void *ev, uint64_t value, uint64_t timeout_ns); /* 0, ETIMEDOUT, EINTR, EINVAL */
}

#endif /* SWEET */
#endif /* _SWEET_SURFACE_H */
