// hakios-metal's Transport (the msm DRM requests of hakios's HakiosGPU) on top of our kernel's GPU user client: the
// NativeAdreno ABI v1 (metal/transport/NativeAdrenoABI.h) that NamiAccelerator's v2 client speaks (xnu/src
// bsd/dev/nami/qcom/sweet_gpu.c + iokit/Kernel/arm/nami/SweetAccelerator.cpp). It lets the vendored hakios-metal core
// (metal/core) run on redfin's kernel without a HakiosGPU service.
//
// Conventions copied from phone/turnip/v2test.cpp and the darwin backend: the service is IOAcceleratorES, opened with
// type 0x4147; every method is tunnelled through selector 0 as {'NTNL', method, payload}; buffers are BoAlloc'd 4 KiB
// aligned (align_log2 12, not contiguous) and BoMap'd at an address this client chooses inside its own window
// (DeviceInfo va_start/va_size) with permissions read|write, writeback 0, shareability 2; the CPU sees a buffer
// through BoCpuMap's token and IOConnectMapMemory64(kIOMapAnywhere | kIOMapWriteCombineCache).
//
// Cache maintenance (A620 does not snoop the CPU): driver-made buffers are write-combined for the CPU and need none.
// Imported pages (IOSurfaces, caller userptr) keep the caller's cacheable mapping while the GPU maps them
// non-cacheable:
// - When nami.gpu.surf_coh >= 1 (default, HM_KCOH != 0), IOSurface imports negotiated via NativeAdrenoAbiBoMapReply2
//   (NativeAdrenoAbiMapKernelCoherent) delegate clean/invalidate to the kernel (NativeAdrenoAbiSubmitKernelCoherent),
//   and CPU readback runs an IOSurfaceLock/Unlock round trip.
// - Otherwise (userptr, unmatched imports, or HM_KCOH=0), the transport performs dc civac on the CPU: skipping
//   unchanged IOSurfaces via IOSurfaceGetSeed (unless HM_FLUSH_ALL=1), deferring post-GPU invalidation until CPU
//   access under HM_FLUSH_AFTER=lazy, and cleaning read-only userptr (kUserMemoryReadOnly) once at import.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include "hakios-metal/gpu.hpp"

namespace hakios::metal {

// The GPU through our kernel (IOAcceleratorES, NativeAdreno ABI v1). nullptr with *why when there is no such service,
// it will not open, or it answers another ABI version.
std::unique_ptr<Transport> openNativeAdrenoGpu(std::string* why);

// The same over a connection already open (tests: an in-process fake service through the IOKit shim). The transport
// owns the connection and closes it.
std::unique_ptr<Transport> nativeAdrenoTransportOn(unsigned int connection, std::string* why);

namespace nativeadreno {
// The request upstream sends for a userptr buffer (hakios.gpu.cpp kHakiosUserMemory): the caller's own whole pages.
constexpr uint32_t kUserMemory = 0x7d;
constexpr uint32_t kUserMemoryReadOnly = 1u;   // GPU-25: read-only caller pages (e.g. mmap weights): dc cvac once at import, no per-submit dc civac
struct UserMemory { uint64_t address, size; uint32_t handle, flags; };
static_assert(sizeof(UserMemory) == 24, "hakios.gpu.cpp struct hakios_user_memory");

// (GPU-54 G4.2) Kernel-side purgeable BO state request via Transport::call() -> NativeAdrenoMethodBoPurgeable.
// Returns ENOSYS when talking to an older kernel that does not advertise NativeAdrenoParamsBoPurgeable.
constexpr uint32_t kBoPurgeable = 0x7a;
constexpr uint32_t kBoPurgeableKeepCurrent = 0u;
constexpr uint32_t kBoPurgeableNonVolatile = 1u;
constexpr uint32_t kBoPurgeableVolatile    = 2u;
constexpr uint32_t kBoPurgeableEmpty       = 3u;
struct BoPurgeable {
    uint32_t handle;   // transport BO handle (Bo::handle())
    uint32_t state;    // in: KeepCurrent/NonVolatile/Volatile; out: NonVolatile/Volatile/Empty
};
static_assert(sizeof(BoPurgeable) == 8, "BoPurgeable transport request layout");

// (GPU-55 G4.6a) Multi-CB batch submission via Transport::call() -> NativeAdrenoMethodSubmitBatch.
// When the kernel does not advertise NativeAdrenoParamsSubmitBatch, NativeAdreno falls back seamlessly
// to sequential NativeAdrenoMethodSubmit calls while preserving per-item fences, errors, and fault status.
constexpr uint32_t kSubmitBatch = 0x79;
constexpr uint32_t kMaxBatchSubmits = 8u;   // NativeAdrenoAbiMaxBatchSubmits
constexpr uint32_t kSubmitBatchContinueOnError = 1u;
struct SubmitBatch {
    MsmGemSubmit* items = nullptr;      // in/out: count submissions (items[i].fence populated on success)
    int32_t*      errors = nullptr;     // optional out: per-item errno (0 on success, EPERM/EAGAIN/ECANCELED/...)
    uint32_t      count = 0;            // in: 1..kMaxBatchSubmits
    uint32_t      flags = 0;            // in: 0 (stop on first error) or kSubmitBatchContinueOnError
    uint32_t      submitted = 0;        // out: number of items that succeeded
    uint32_t      usedKernelBatch = 0;  // out: 1 if NativeAdrenoMethodSubmitBatch ran, 0 if sequential fallback
    uint64_t      faults = 0;           // out: monotonic fault count from kernel batch reply (or status)
    uint64_t      suspends = 0;         // out: monotonic suspend count from kernel batch reply (or status)
};
inline int submitBatch(Transport& transport, SubmitBatch& batch) {
    return transport.call(kSubmitBatch, &batch, sizeof(batch));
}

// Fixed SM7250 / Adreno 620 top OPP programmed by redfin's kernel HFI (275/400/500/625 MHz) for GET_PARAM MAX_FREQ.
// NativeAdreno ABI v1 exposes no max-frequency query, so this cap is compile-time fixed for Pixel 5.
constexpr uint64_t kMaxFrequencyHz = 625000000;

// Test hook: called with every range the transport cleans/invalidates (BEFORE: before a submission; else after a
// fence). On arm64 the dc civac is done as well; elsewhere only the hook runs.
extern void (*gCacheHook)(const void* address, size_t bytes, bool beforeSubmit);

// Test hook: overrides the system display canvas query (IOMobileFramebuffer / disp0 canvas-width/height).
extern bool (*gDisplaySizeHook)(uint32_t* w, uint32_t* h);
}  // namespace nativeadreno

}  // namespace hakios::metal
