// An in-process stand-in for our kernel's NativeAdreno v2 user client (xnu/patches/0115 + 0904 + 1038, the v2Method
// rules: struct sizes, 4 KiB alignment, the client's window, BoMap busy, imports without a CPU token), behind the IOKit
// shim of tests/shim. The GPU behind it is upstream's FakeGpu (its packet interpreter), with each BO placed at the
// address the client chose (FakeGpu::placeAt).
//
// Imported pages are modelled as the A620 sees them: the GPU reads and writes its own copy (a FakeGpu buffer), the
// CPU its cacheable pages, and the two meet only through the transport's cache maintenance (nativeadreno::gCacheHook:
// a clean copies CPU -> GPU, an invalidate after the fence GPU -> CPU). A transport that forgot either gets stale data.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "hakios-metal/fake_gpu.hpp"

namespace fakena {

struct Counts {
    uint32_t allocs = 0, allocMaps = 0, imports = 0, maps = 0, frees = 0, submits = 0, waits = 0, cpuMaps = 0, statusCalls = 0, queuesMade = 0, queuesClosed = 0;
    uint32_t cleans = 0, invalidates = 0, unsupported = 0;
    uint32_t kcohSubmits = 0, kernelCleans = 0, kernelInvalidates = 0;   // (redfin xnu 1314) setKernelCoherent
    uint32_t flaggedSubmits = 0;   // (redfin hm-int5) submissions with NativeAdrenoAbiSubmit.reserved bit 0 (HM_GATE_FLAG)
    uint32_t lastSubmitFlags = 0;  // (ws-hm-int6) the last accepted submission's flags word (bit 0, surface id in bits 8-31)
    uint32_t lastMapPermissions = 0;   // (GPU-48 B6) permissions word passed to the last accepted BoMap
    uint64_t lastSubmitIova = 0, lastSubmitBytes = 0;
    uint64_t lastSubmitQueue = 0;          // (GPU-54) queue handle passed to the last accepted Submit
    uint32_t lastSubmitPriority = 0;       // (GPU-54) resolved priority (0..4) of the last accepted Submit
    uint32_t lastCreateQueuePriority = 0;  // (GPU-54) priority passed to the last CreateQueue
    uint32_t lastSubmitFence = 0;          // (GPU-54) fence returned by the last Submit
    uint32_t eventSubmits = 0;             // (GPU-54 G1.4) submits carrying NativeAdrenoAbiSubmitEventList
    uint32_t eventWaits = 0;               // (GPU-54 G1.4) shared event waits executed
    uint32_t eventSignals = 0;             // (GPU-54 G1.4) shared event signals fired on fence completion
    uint32_t eventWaitTimeouts = 0;        // (GPU-54 G1.4) shared event waits that timed out
    uint32_t purgeableCalls = 0;           // (GPU-54 G4.2) NativeAdrenoMethodBoPurgeable calls
    uint32_t reclaimedBos = 0;             // (GPU-54 G4.2) Volatile BOs reclaimed to Empty
    uint64_t reclaimedBytes = 0;           // (GPU-54 G4.2) bytes reclaimed back to pool
    uint32_t reclaimSkippedBusy = 0;       // (GPU-54 G4.2) Volatile BOs skipped due to in-flight GPU fence
    uint32_t reclaimSkippedMapped = 0;     // (GPU-54 G4.2) Volatile BOs skipped due to active CPU mapping
    uint32_t throttledSubmits = 0;         // (GPU-54 G4.3) non-Ring-0 submits refused with kIOReturnNotPermitted
    uint32_t batchSubmits = 0;             // (GPU-55 G4.6a) NativeAdrenoMethodSubmitBatch calls executed
    uint32_t batchItemsSubmitted = 0;      // (GPU-55 G4.6a) total items succeeded inside SubmitBatch calls
};

// Install a service (IOAcceleratorES) over FAKE: the next IOServiceOpen connects to it (several may live at once, one
// connection each); uninstall(FAKE) removes it, uninstall() all. counts() are the newest service's.
void install(hakios::metal::FakeGpu* fake);
void uninstall(hakios::metal::FakeGpu* fake = nullptr);
Counts counts();
uint64_t windowStart();
uint64_t windowSize();

// A fake IOSurface for IOSurfaceLookup: page-aligned memory of the caller's (the CPU's view)
struct Surface {
    uint32_t id, width, height, rowBytes, pixelFormat;
    std::vector<uint8_t>* storage;
    uint8_t* base;
    size_t allocSize;
};
uint8_t* addSurface(uint32_t id, uint32_t width, uint32_t height, uint32_t rowBytes, uint32_t pixelFormat);
void removeSurfaces();
// IOSurfaceGetSeed's answer for ID from now on (a surface no CPU writes keeps one seed; a lock/unlock moves it on)
void setSurfaceSeed(uint32_t id, uint32_t seed);
// (redfin hm-int5) the submit flag HM_GATE_FLAG sets (reserved bit 0) accepted from now on (false: refused, as every kernel so far)
void setSubmitFlagsAccepted(bool on);
// (redfin xnu 1314) a kernel with nami.gpu.surf_coh = 1: the BO list + kernel-coherent flag accepted, BoMap's 16-byte
// reply for surface imports, the kernel's clean at submission and invalidate at IOSurfaceLock (counted apart)
void setKernelCoherent(bool on);
// (GPU-48 B7) Simulate nami.gpu.surf_coh=1 where IOSurfaceLock returns 0 without invalidating while a job still runs
void setKcohLockSkipsWhileBusy(bool on);
// (GPU-51 Perf #9) Toggle NativeAdrenoParamsWaitFenceStatus + NativeAdrenoParamsBoAllocMap (default true; false simulates older kernel)
void setFastAbi(bool on);
// (GPU-54) Toggle NativeAdrenoParamsQueuePriority (default true; false simulates older kernel without 4-ring priority ABI)
void setQueuePriorityAbi(bool on);
// (GPU-54) When true, Submit encodes 2-bit ring tag (bits 30..31) + per-ring 30-bit seq (1..0x3ffffffe) in returned fences
void setFenceRingTagging(bool on);
// (GPU-54) Seed a ring's next 30-bit sequence counter (for testing 0x3ffffffe -> 1 wraparound)
void setRingSeq(uint32_t ring, uint32_t seq);
// (GPU-54 G1.4) Toggle NativeAdrenoParamsSharedEvent (default true; false simulates older kernel)
void setSharedEventAbi(bool on);
// (GPU-54 G4.2) Toggle NativeAdrenoParamsBoPurgeable (default true; false simulates older kernel)
void setBoPurgeableAbi(bool on);
// (GPU-55 G4.6a) Toggle NativeAdrenoParamsSubmitBatch (default true; false simulates older kernel)
void setSubmitBatchAbi(bool on);
// (GPU-54 G4.2) Run a kernel-side idle Volatile BO reclaim sweep; returns number of BOs transitioned to Empty.
uint32_t reclaimIdleBos();
// (GPU-54 G4.3) Configure per-PID hang throttle limit (0 = tracking only), inject hangs on a ring, or reset.
void setHangLimit(uint32_t limit);
void recordSimulatedHang(uint32_t ring);
void resetHangState();
// (GPU-54 G1.4) Cross-client shared event registry (simulates kernel NamiSharedEvent Mach ports)
uint32_t createSharedEvent(uint64_t initialValue = 0);
void destroySharedEvents();
uint64_t sharedEventValue(uint32_t port);
void signalSharedEvent(uint32_t port, uint64_t value);
bool waitSharedEvent(uint32_t port, uint64_t value, uint64_t timeoutMs);
int surfaceRefs(uint32_t id);   // references the transport holds (lookups not yet released)

// What the GPU's copy of an import holds now (its FakeGpu buffer), for a test to tell a clean from none
std::vector<uint8_t> gpuViewOfImport(const void* address, size_t bytes);

}  // namespace fakena

// For upstream's tests built with -DHMETAL_TEST_TRANSPORT=hmetalViaNativeAdreno: the FakeGpu behind our transport
std::unique_ptr<hakios::metal::Transport> hmetalViaNativeAdreno(std::unique_ptr<hakios::metal::FakeGpu> fake);
