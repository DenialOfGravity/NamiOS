// The fake NativeAdreno service and the IOKit / IOSurface shim functions: see fake_native_adreno.hpp.
#include "fake_native_adreno.hpp"

#include <IOKit/IOKitLib.h>
#include <IOSurface/IOSurfaceRef.h>

#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>

#include "NativeAdrenoABI.h"
#include "native_adreno_transport.hpp"

using namespace hakios::metal;

struct FakeIOSurface {
    fakena::Surface s;
    int refs = 0;
    uint32_t seed = 0;       // setSurfaceSeed's
    bool fixedSeed = false;  // else IOSurfaceGetSeed answers a new value every call (a CPU writer the test does not say)
};

namespace fakena {
namespace {

constexpr uint32_t kTunnel = 0x4e544e4cu;
constexpr uint64_t kWinBase = 0x1000000000ull, kWinSize = 0x100000000ull;   // xnu 0115: 4 GB windows from 64 GB up
constexpr io_service_t kService = 0x51;

struct Bo {
    uint32_t fakeHandle;      // the FakeGpu buffer: the GPU's memory
    uint64_t bytes;
    uint64_t iova = 0;
    uint32_t permissions = 0;           // (GPU-48 B6) 1=RO, 3=RW
    bool imported = false;
    uint8_t* importAddress = nullptr;   // the CPU's pages
    uint32_t kcohSurface = 0;           // (xnu 1314) BoMap answered kernel-coherent for this IOSurface
    bool kcohWritten = false;           // a flagged job wrote it: the surface's next lock invalidates
    uint32_t kcohWriteFence[NativeAdrenoMaxRings] = {}; // (GPU-48 B7 / GPU-54) per-ring fence of kcoh jobs that wrote it
    bool volatileState = false;         // (GPU-54 G4.2) marked Volatile via BoPurgeable
    bool purged = false;                // (GPU-54 G4.2) backing pages reclaimed -> Empty
    bool cpuMapped = false;             // (GPU-54 G4.2) CPU mapping active via IOConnectMapMemory64
    uint32_t lastFence[NativeAdrenoMaxRings] = {};      // (GPU-54 G4.2) newest fence per ring referencing this BO
};

struct FakeSharedEvent {
    uint64_t value = 0;
};

struct Service {
    FakeGpu* gpu = nullptr;
    bool open = false;
    std::map<uint64_t, Bo> bos;   // our handles (the kernel's slot + 1)
    std::map<uint64_t, uint32_t> queues;   // (GPU-54) open kernel queue id -> priority (0..4)
    uint64_t nextHandle = 1;
    uint64_t nextQueue = 1;
    uint32_t ringSeq[NativeAdrenoMaxRings] = {};   // (GPU-54) per-ring 30-bit seq counter
    uint32_t lastFence[NativeAdrenoMaxRings] = {}; // (GPU-54 G4.2) newest submitted fence per ring for this client
    std::map<uint32_t, uint32_t> taggedToFakeFence; // (GPU-54) ring-tagged fence -> FakeGpu internal fence
    std::vector<std::thread> eventWorkers;          // (GPU-54 G1.4) pending fence->event signal workers
    uint32_t hangLimit = 0;                         // (GPU-54 G4.3) 0 = disabled / track-only
    uint32_t hangs = 0;
    uint32_t r0Hangs = 0;
    bool throttled = false;
    Counts counts;
};

std::recursive_mutex gLock;
std::mutex gEventsLock;
std::condition_variable gEventsCv;
std::map<uint32_t, std::shared_ptr<FakeSharedEvent>> gSharedEvents;
uint32_t gNextEventPort = 1;
bool gFlagsAccepted = false;   // (redfin hm-int5) setSubmitFlagsAccepted
bool gKcoh = false;            // (redfin xnu 1314) setKernelCoherent
bool gKcohLockSkipsWhileBusy = false;   // (GPU-48 B7) simulate nami.gpu.surf_coh=1 skip-while-busy
bool gFastAbi = true;                   // (GPU-51 Perf #9) advertise BoAllocMap + WaitFence inline status
bool gQueuePriorityAbi = true;          // (GPU-54) advertise NativeAdrenoParamsQueuePriority
bool gSharedEventAbi = true;            // (GPU-54 G1.4) advertise NativeAdrenoParamsSharedEvent
bool gBoPurgeableAbi = true;            // (GPU-54 G4.2) advertise NativeAdrenoParamsBoPurgeable
bool gSubmitBatchAbi = true;            // (GPU-55 G4.6a) advertise NativeAdrenoParamsSubmitBatch
bool gFenceRingTagging = false;         // (GPU-54) encode 2-bit ring tag in Submit fences
// one service per installed FakeGpu (tests make several rigs at once); the newest is what IOServiceOpen opens, and a
// connection is the service's index + 0x4147 << 8
std::vector<std::unique_ptr<Service>> gServices;
Service* gOpening = nullptr;
Service* gLast = nullptr;   // counts(), gpuViewOfImport: the newest
Service* serviceOf(io_connect_t c) {
    const uint32_t i = c - (0x4147u << 8);
    return i < gServices.size() && gServices[i] && gServices[i]->open ? gServices[i].get() : nullptr;
}
std::map<uint32_t, std::unique_ptr<FakeIOSurface>> gSurfaces;

IOReturn kr(int e) {
    switch (e) {
    case 0: return kIOReturnSuccess;
    case ENOMEM: return kIOReturnNoMemory;
    case ETIMEDOUT: return kIOReturnTimeout;
    case ENOENT: return kIOReturnNotFound;
    case EBUSY: return kIOReturnBusy;
    default: return kIOReturnBadArgument;
    }
}

Bo* importAt(const void* address, size_t bytes, Service** in = nullptr) {
    for (auto& sv : gServices) {
        if (!sv) continue;
        for (auto& [h, b] : sv->bos) {
            if (b.imported && b.importAddress <= address && static_cast<const uint8_t*>(address) + bytes <= b.importAddress + b.bytes) {
                if (in) *in = sv.get();
                return &b;
            }
        }
    }
    return nullptr;
}

// the transport's dc civac: before a submission a clean (CPU -> memory, the GPU's copy), after a fence an invalidate
// (memory -> CPU)
void cacheHook(const void* address, size_t bytes, bool before) {
    std::lock_guard<std::recursive_mutex> g(gLock);
    Service* sv = nullptr;
    Bo* b = importAt(address, bytes, &sv);
    if (b == nullptr) return;
    auto* gpuView = static_cast<uint8_t*>(sv->gpu->map(b->fakeHandle, b->bytes));
    const size_t at = static_cast<const uint8_t*>(address) - b->importAddress;
    if (before) {
        memcpy(gpuView + at, address, bytes);
        sv->counts.cleans++;
    } else {
        memcpy(const_cast<void*>(address), gpuView + at, bytes);
        sv->counts.invalidates++;
    }
}

#define IN(T)                                                     \
    if (in == nullptr || inSize != sizeof(T)) return kIOReturnBadArgument; \
    const T* rq = static_cast<const T*>(in)
#define OUT(T)                                                         \
    if (out == nullptr || *outSize < sizeof(T)) return kIOReturnBadArgument; \
    T* rp = static_cast<T*>(out);                                     \
    memset(rp, 0, sizeof(T));                                         \
    *outSize = sizeof(T)

IOReturn method(Service& s, uint32_t m, const void* in, size_t inSize, void* out, size_t* outSize) {
    FakeGpu& gpu = *s.gpu;
    switch (m) {
    case NativeAdrenoMethodQuery: {
        OUT(NativeAdrenoAbiParams);
        rp->abi_version = NativeAdrenoAbiVersion;
        rp->input_bits = 39;
        rp->output_bits = 36;
        rp->flags = NativeAdrenoParamsHostImport |
                    (gFastAbi ? (NativeAdrenoParamsWaitFenceStatus | NativeAdrenoParamsBoAllocMap) : 0u) |
                    (gQueuePriorityAbi ? uint32_t(NativeAdrenoParamsQueuePriority) : 0u) |
                    (gSharedEventAbi ? uint32_t(NativeAdrenoParamsSharedEvent) : 0u) |
                    (gBoPurgeableAbi ? uint32_t(NativeAdrenoParamsBoPurgeable) : 0u) |
                    (gSubmitBatchAbi ? uint32_t(NativeAdrenoParamsSubmitBatch) : 0u);
        rp->max_bo_bytes = 1ull << NativeAdrenoAbiMaxBoBytesShift;
        return kIOReturnSuccess;
    }
    case NativeAdrenoMethodGetDeviceInfo: {
        OUT(NativeAdrenoAbiDeviceInfo);
        // the chip the FakeGpu is; the rest as xnu 0904 answers for redfin, the UBWC words as the FakeGpu's params
        MsmParam p{};
        rp->chip_id = gpu.chip().chipId;
        rp->gmem_bytes = gpu.chip().gmemBytes;
        rp->gmem_base = 0x100000;
        rp->uche_trap_base = 0x1fffffffff000ull;
        rp->va_start = kWinBase;
        rp->va_size = kWinSize;
        p.param = kParamHighestBankBit;
        gpu.call(kGetParam, &p, sizeof(p));
        rp->highest_bank_bit = uint32_t(p.value);
        p.param = kParamUbwcSwizzle;
        gpu.call(kGetParam, &p, sizeof(p));
        rp->ubwc_swizzle = uint32_t(p.value);
        p.param = kParamMacrotileMode;
        gpu.call(kGetParam, &p, sizeof(p));
        rp->macrotile_mode = uint32_t(p.value);
        rp->ubwc_version = 3;
        rp->flags = NativeAdrenoDeviceClientIova;
        return kIOReturnSuccess;
    }
    case NativeAdrenoMethodBoAlloc: {
        IN(NativeAdrenoAbiBoAlloc);
        OUT(NativeAdrenoAbiBoAllocReply);
        if (rq->bytes == 0 || (rq->bytes & 4095) || rq->bytes > (1ull << NativeAdrenoAbiMaxBoBytesShift) || rq->align_log2 < 12 ||
            rq->align_log2 > 24 || rq->contiguous > 1) {
            return kIOReturnBadArgument;
        }
        MsmGemNew n{rq->bytes, 0, 0};
        if (int e = gpu.call(kGemNew, &n, sizeof(n))) return kr(e);
        const uint64_t h = s.nextHandle++;
        s.bos[h] = Bo{n.handle, rq->bytes};
        s.counts.allocs++;
        rp->handle = h;
        return kIOReturnSuccess;
    }
    case NativeAdrenoMethodBoAllocMap: {
        if (!gFastAbi) { s.counts.unsupported++; return kIOReturnUnsupported; }
        IN(NativeAdrenoAbiBoAllocMap);
        OUT(NativeAdrenoAbiBoAllocMapReply);
        if (rq->bytes == 0 || (rq->bytes & 4095) || rq->bytes > (1ull << NativeAdrenoAbiMaxBoBytesShift) || rq->align_log2 < 12 ||
            rq->align_log2 > 24 || rq->contiguous > 1 || !(rq->permissions & 1) || (rq->permissions & ~3u) || (rq->iova & 4095) ||
            rq->reserved || rq->writeback > 1 || (rq->shareability != 2 && rq->shareability != 3) ||
            rq->iova < kWinBase || rq->bytes > kWinSize || rq->iova - kWinBase > kWinSize - rq->bytes) {
            return kIOReturnBadArgument;
        }
        MsmGemNew n{rq->bytes, 0, 0};
        if (int e = gpu.call(kGemNew, &n, sizeof(n))) return kr(e);
        if (!gpu.placeAt(n.handle, rq->iova)) {
            DrmGemClose c{n.handle, 0};
            gpu.call(kGemClose, &c, sizeof(c));
            return kIOReturnNoResources;
        }
        const uint64_t h = s.nextHandle++;
        Bo bo{n.handle, rq->bytes};
        bo.iova = rq->iova;
        bo.permissions = rq->permissions;
        s.bos[h] = bo;
        s.counts.allocMaps++;
        s.counts.lastMapPermissions = rq->permissions;
        rp->handle = h;
        rp->iova = rq->iova;
        rp->cpu_token = uint32_t(h);
        rp->cpu_bytes = rq->bytes;
        return kIOReturnSuccess;
    }
    case NativeAdrenoMethodBoImport: {
        IN(NativeAdrenoAbiBoImport);
        OUT(NativeAdrenoAbiBoAllocReply);
        if (rq->address == 0 || ((rq->address | rq->bytes) & 4095) || rq->bytes == 0 || rq->bytes > (1ull << NativeAdrenoAbiMaxBoBytesShift)) {
            return kIOReturnBadArgument;
        }
        // the GPU's copy starts as the pages are in memory now (the import pins them; nothing cleaned yet)
        MsmGemNew n{rq->bytes, 0, 0};
        if (int e = gpu.call(kGemNew, &n, sizeof(n))) return kr(e);
        const uint64_t h = s.nextHandle++;
        Bo b{n.handle, rq->bytes};
        b.imported = true;
        b.importAddress = reinterpret_cast<uint8_t*>(uintptr_t(rq->address));
        s.bos[h] = b;
        s.counts.imports++;
        rp->handle = h;
        return kIOReturnSuccess;
    }
    case NativeAdrenoMethodBoMap: {
        IN(NativeAdrenoAbiBoMap);
        const size_t cap = *outSize;
        OUT(NativeAdrenoAbiBoMapReply);
        if (!(rq->permissions & 1) || (rq->permissions & ~3u) || (rq->iova & 4095) || rq->reserved || rq->writeback > 1 ||
            (rq->shareability != 2 && rq->shareability != 3)) {
            return kIOReturnBadArgument;
        }
        auto b = s.bos.find(rq->handle);
        if (b == s.bos.end()) return kIOReturnBadArgument;
        if (b->second.purged) return kIOReturnNotReady;
        if (b->second.iova != 0) return kIOReturnBusy;
        if (rq->iova < kWinBase || b->second.bytes > kWinSize || rq->iova - kWinBase > kWinSize - b->second.bytes) return kIOReturnBadArgument;
        if (!gpu.placeAt(b->second.fakeHandle, rq->iova)) return kIOReturnNoResources;   // overlaps a live mapping
        b->second.iova = rq->iova;
        b->second.permissions = rq->permissions;
        rp->iova = rq->iova;
        s.counts.maps++;
        s.counts.lastMapPermissions = rq->permissions;
        if (gKcoh && cap >= sizeof(NativeAdrenoAbiBoMapReply2) && b->second.imported) {
            // (xnu 1314) NativeAdrenoAbiBoMapReply2: an import at byte 0 of a surface is kernel-coherent
            for (const auto& [id, sf] : gSurfaces) {
                if (sf->s.base != b->second.importAddress) continue;
                b->second.kcohSurface = id;
                NativeAdrenoAbiBoMapReply2 r2{rp->iova, id, NativeAdrenoAbiMapKernelCoherent};
                memcpy(out, &r2, sizeof(r2));
                *outSize = sizeof(r2);
            }
        }
        return kIOReturnSuccess;
    }
    case NativeAdrenoMethodBoFree: {
        IN(NativeAdrenoAbiBoFree);
        auto b = s.bos.find(rq->handle);
        if (b == s.bos.end()) return kIOReturnBadArgument;
        if (!b->second.purged) {
            DrmGemClose c{b->second.fakeHandle, 0};
            gpu.call(kGemClose, &c, sizeof(c));
        }
        s.bos.erase(b);
        s.counts.frees++;
        return kIOReturnSuccess;
    }
    case NativeAdrenoMethodBoPurgeable: {
        if (!gBoPurgeableAbi) { s.counts.unsupported++; return kIOReturnUnsupported; }
        IN(NativeAdrenoAbiBoPurgeable);
        OUT(NativeAdrenoAbiBoPurgeableReply);
        if (rq->flags != 0 || rq->state > NativeAdrenoPurgeableVolatile) return kIOReturnBadArgument;
        auto b = s.bos.find(rq->handle);
        if (b == s.bos.end() || b->second.imported) return kIOReturnBadArgument;
        s.counts.purgeableCalls++;
        if (b->second.purged) {
            rp->state = NativeAdrenoPurgeableEmpty;
            return kIOReturnSuccess;
        }
        if (rq->state == NativeAdrenoPurgeableKeepCurrent) {
            rp->state = b->second.volatileState ? NativeAdrenoPurgeableVolatile : NativeAdrenoPurgeableNonVolatile;
        } else if (rq->state == NativeAdrenoPurgeableNonVolatile) {
            b->second.volatileState = false;
            rp->state = NativeAdrenoPurgeableNonVolatile;
        } else {
            b->second.volatileState = true;
            for (uint32_t ri = 0; ri < NativeAdrenoMaxRings; ri++) {
                if (s.lastFence[ri] != 0) b->second.lastFence[ri] = s.lastFence[ri];
            }
            rp->state = NativeAdrenoPurgeableVolatile;
        }
        return kIOReturnSuccess;
    }
    case NativeAdrenoMethodBoCpuMap: {
        IN(NativeAdrenoAbiBoCpuMap);
        OUT(NativeAdrenoAbiBoCpuMapReply);
        auto b = s.bos.find(rq->handle);
        if (b == s.bos.end() || b->second.imported) return kIOReturnBadArgument;   // an import has no token (the ABI)
        if (b->second.purged) return kIOReturnNotReady;
        rp->token = uint32_t(rq->handle);   // slot + 1, as the kernel's
        rp->bytes = b->second.bytes;
        s.counts.cpuMaps++;
        return kIOReturnSuccess;
    }
    case NativeAdrenoMethodBoCpuUnmap: return kIOReturnSuccess;
    case NativeAdrenoMethodSubmit: {
        if (in == nullptr || inSize < sizeof(NativeAdrenoAbiSubmit)) return kIOReturnBadArgument;
        const NativeAdrenoAbiSubmit* rq = static_cast<const NativeAdrenoAbiSubmit*>(in);
        size_t pos = sizeof(NativeAdrenoAbiSubmit);
        uint32_t lflags = 0;
        std::vector<Bo*> kcohWrittenBos;
        if ((rq->flags & NativeAdrenoAbiSubmitBoListFlag) != 0) {
            if (!gKcoh || inSize < pos + sizeof(NativeAdrenoAbiSubmitBoList)) return kIOReturnBadArgument;
            const auto* l = reinterpret_cast<const NativeAdrenoAbiSubmitBoList*>(static_cast<const uint8_t*>(in) + pos);
            const auto* lb = reinterpret_cast<const NativeAdrenoAbiSubmitBo*>(l + 1);
            if (l->reserved != 0 || l->count > (inSize - pos - sizeof(*l)) / sizeof(*lb) ||
                (rq->flags & NativeAdrenoAbiSubmitKernelCoherent) == 0) return kIOReturnBadArgument;
            pos += sizeof(*l) + l->count * sizeof(*lb);
            lflags |= rq->flags & (NativeAdrenoAbiSubmitBoListFlag | NativeAdrenoAbiSubmitKernelCoherent);
            s.counts.kcohSubmits++;
            for (uint32_t i = 0; i < l->count; i++) {
                auto b = s.bos.find(lb[i].handle);
                if (b == s.bos.end() || b->second.kcohSurface == 0) continue;
                // the kernel's clean (always here: the real one only after a CPU write)
                auto* gpuView = static_cast<uint8_t*>(gpu.map(b->second.fakeHandle, b->second.bytes));
                memcpy(gpuView, b->second.importAddress, b->second.bytes);
                s.counts.kernelCleans++;
                if (lb[i].flags & NativeAdrenoAbiSubmitBoWrite) {
                    b->second.kcohWritten = true;
                    kcohWrittenBos.push_back(&b->second);
                }
            }
        }
        // (GPU-54 G1.4) Optional cross-process shared event wait/signal list follows optional BoList.
        struct PendingEvWait { std::shared_ptr<FakeSharedEvent> ev; uint64_t val; uint64_t tmoNs; };
        struct PendingEvSig  { std::shared_ptr<FakeSharedEvent> ev; uint64_t val; };
        std::vector<PendingEvWait> evWaits;
        std::vector<PendingEvSig> evSigs;
        if ((rq->flags & NativeAdrenoAbiSubmitEventListFlag) != 0) {
            if (!gSharedEventAbi || inSize < pos + sizeof(NativeAdrenoAbiSubmitEventList)) return kIOReturnBadArgument;
            const auto* el = reinterpret_cast<const NativeAdrenoAbiSubmitEventList*>(static_cast<const uint8_t*>(in) + pos);
            const auto* evs = reinterpret_cast<const NativeAdrenoAbiSubmitEvent*>(el + 1);
            if (el->reserved != 0 || el->count == 0 || el->count > NativeAdrenoAbiMaxSubmitEvents ||
                el->count > (inSize - pos - sizeof(*el)) / sizeof(*evs)) return kIOReturnBadArgument;
            pos += sizeof(*el) + el->count * sizeof(*evs);
            lflags |= NativeAdrenoAbiSubmitEventListFlag;
            std::lock_guard<std::mutex> eg(gEventsLock);
            for (uint32_t i = 0; i < el->count; i++) {
                if (evs[i].port == 0 ||
                    (evs[i].flags != NativeAdrenoSubmitEventWait && evs[i].flags != NativeAdrenoSubmitEventSignal)) {
                    return kIOReturnBadArgument;
                }
                auto eit = gSharedEvents.find(evs[i].port);
                if (eit == gSharedEvents.end()) return kIOReturnBadArgument;
                if (evs[i].flags == NativeAdrenoSubmitEventWait) {
                    evWaits.push_back(PendingEvWait{eit->second, evs[i].value, evs[i].timeout_ns});
                } else {
                    evSigs.push_back(PendingEvSig{eit->second, evs[i].value});
                }
            }
            s.counts.eventSubmits++;
        }
        if (inSize != pos) return kIOReturnBadArgument;
        OUT(NativeAdrenoAbiSubmitReply);
        // (redfin hm-int5) flags: refused as every kernel so far does, unless setSubmitFlagsAccepted (HM_GATE_FLAG's kernel)
        // (ws-hm-int6) as redfin xnu 1105 (ws-int-k2): bit 0, and the surface id in bits 8-31; bits 1-2 = bolist/kcoh
        // (GPU-54) bits 3..5 = optional per-submit priority when gQueuePriorityAbi is on; bit 6 = event list
        const uint32_t prioMask = gQueuePriorityAbi ? NativeAdrenoAbiSubmitPriorityMask : 0u;
        const uint32_t allowedExtra = lflags | prioMask;
        if (rq->buffer_count == 0 || rq->buffer_count > NativeAdrenoAbiMaxBuffers ||
            ((rq->reserved & ~allowedExtra) && !gFlagsAccepted) ||
            (rq->reserved & 0xfeu & ~allowedExtra)) return kIOReturnBadArgument;
        uint32_t effPrio = (rq->flags & prioMask) >> NativeAdrenoAbiSubmitPriorityShift;
        if (effPrio > NativeAdrenoPriorityCompositor) return kIOReturnBadArgument;
        if (effPrio == NativeAdrenoPriorityDefault && rq->queue != 0) {
            auto qit = s.queues.find(rq->queue);
            if (qit != s.queues.end()) effPrio = qit->second;
        }
        // (GPU-54 G4.3) Throttle repeat non-Ring-0 offenders; Ring 0 (compositor) is never throttled.
        uint32_t targetRing = 2u;
        if ((rq->flags & NativeAdrenoAbiSubmitWritesDisplay) != 0 || effPrio == NativeAdrenoPriorityCompositor) targetRing = 0u;
        else if (effPrio == NativeAdrenoPriorityHigh) targetRing = 1u;
        else if (effPrio == NativeAdrenoPriorityLow) targetRing = 3u;
        if (targetRing != 0u && s.throttled) {
            s.counts.throttledSubmits++;
            return kIOReturnNotPermitted;
        }
        // (GPU-54 G1.4) Wait phase: release gLock so other clients/queues can submit & signal without deadlocking!
        if (!evWaits.empty()) {
            for (const auto& w : evWaits) {
                s.counts.eventWaits++;
                const uint64_t tmoNs = w.tmoNs != 0 ? w.tmoNs : 5000000000ULL;
                gLock.unlock();
                bool reached = false;
                {
                    std::unique_lock<std::mutex> eg(gEventsLock);
                    reached = gEventsCv.wait_for(eg, std::chrono::nanoseconds(tmoNs),
                                                 [&] { return w.ev->value >= w.val; });
                }
                gLock.lock();
                if (!reached) {
                    s.counts.eventWaitTimeouts++;
                    return kIOReturnTimeout;
                }
            }
        }
        if (rq->reserved & 1u) s.counts.flaggedSubmits++;
        s.counts.lastSubmitFlags = rq->reserved;
        s.counts.lastSubmitQueue = rq->queue;
        s.counts.lastSubmitPriority = effPrio;
        std::vector<MsmSubmitBo> bos;
        std::vector<Bo*> usedBos;
        std::vector<MsmSubmitCmd> cmds(rq->buffer_count);
        for (uint32_t i = 0; i < rq->buffer_count; i++) {
            const NativeAdrenoAbiSubmitBuffer& ib = rq->buffers[i];
            if ((ib.iova & 3) || (ib.bytes & 3) || ib.bytes == 0 || ib.iova < kWinBase || ib.bytes > kWinSize ||
                ib.iova - kWinBase > kWinSize - ib.bytes) return kIOReturnBadArgument;
            if (ib.handle != 0) {
                auto hit = s.bos.find(ib.handle);
                if (hit != s.bos.end() && hit->second.purged) return kIOReturnNotReady;
            }
            Bo* holder = nullptr;
            for (auto& [h, b] : s.bos) {
                if (b.iova != 0 && ib.iova >= b.iova && ib.bytes <= b.bytes && ib.iova - b.iova <= b.bytes - ib.bytes) {
                    if (b.purged) return kIOReturnNotReady;
                    holder = &b;
                }
            }
            if (holder == nullptr) return kIOReturnBadArgument;
            usedBos.push_back(holder);
            uint32_t idx = 0;
            for (; idx < bos.size(); idx++) if (bos[idx].handle == holder->fakeHandle) break;
            if (idx == bos.size()) bos.push_back(MsmSubmitBo{kSubmitBoRead, holder->fakeHandle, holder->iova});
            cmds[i].type = kSubmitCmdBuf;
            cmds[i].submit_idx = idx;
            cmds[i].submit_offset = uint32_t(ib.iova - holder->iova);
            cmds[i].size = uint32_t(ib.bytes);
        }
        const NativeAdrenoAbiSubmitBuffer& ib = rq->buffers[0];
        MsmGemSubmit sub{};
        sub.flags = kPipe3D;
        sub.nr_bos = uint32_t(bos.size());
        sub.nr_cmds = rq->buffer_count;
        sub.bos = uint64_t(uintptr_t(bos.data()));
        sub.cmds = uint64_t(uintptr_t(cmds.data()));
        sub.fence_fd = -1;
        if (int e = gpu.call(kGemSubmit, &sub, sizeof(sub))) return kr(e);
        uint32_t retFence = sub.fence;
        if (gFenceRingTagging) {
            uint32_t ring = 2u;   // Normal / Default
            if ((rq->flags & NativeAdrenoAbiSubmitWritesDisplay) != 0 || effPrio == NativeAdrenoPriorityCompositor) ring = 0u;
            else if (effPrio == NativeAdrenoPriorityHigh) ring = 1u;
            else if (effPrio == NativeAdrenoPriorityLow) ring = 3u;
            uint32_t seq = (s.ringSeq[ring] + 1u) & NativeAdrenoFenceSeqMask;
            if (seq == 0 || seq == NativeAdrenoFenceSeqMask) seq = 1u;
            s.ringSeq[ring] = seq;
            retFence = (ring << NativeAdrenoFenceRingShift) | seq;
            s.taggedToFakeFence[retFence] = sub.fence;
        }
        const uint32_t fRing = (retFence >> NativeAdrenoFenceRingShift) & (NativeAdrenoMaxRings - 1u);
        s.lastFence[fRing] = retFence;
        for (Bo* ub : usedBos) ub->lastFence[fRing] = retFence;
        for (Bo* wb : kcohWrittenBos) wb->kcohWriteFence[fRing] = retFence;
        s.counts.submits++;
        s.counts.lastSubmitIova = ib.iova;
        s.counts.lastSubmitBytes = ib.bytes;
        s.counts.lastSubmitFence = retFence;
        rp->fence = retFence;
        // (GPU-54 G1.4) Fire signal events when sub.fence completes on FakeGpu (async worker simulates gpu_irq -> gpu_event_worker).
        if (!evSigs.empty()) {
            MsmWaitFence poll{};
            poll.fence = sub.fence;
            poll.timeout = MsmTimespec{0, 0};
            if (gpu.call(kWaitFence, &poll, sizeof(poll)) == 0) {
                std::lock_guard<std::mutex> eg(gEventsLock);
                for (const auto& sg : evSigs) {
                    if (sg.val > sg.ev->value) sg.ev->value = sg.val;
                    s.counts.eventSignals++;
                }
                gEventsCv.notify_all();
            } else {
                FakeGpu* gpuPtr = &gpu;
                Service* svPtr = &s;
                const uint32_t waitFenceId = sub.fence;
                s.eventWorkers.emplace_back([gpuPtr, svPtr, waitFenceId, evSigs = std::move(evSigs)]() {
                    const int64_t at = gpuPtr->nowNs() + 5000000000LL;
                    MsmWaitFence w{};
                    w.fence = waitFenceId;
                    w.timeout = MsmTimespec{at / 1000000000, at % 1000000000};
                    (void)gpuPtr->call(kWaitFence, &w, sizeof(w));
                    {
                        std::lock_guard<std::mutex> eg(gEventsLock);
                        for (const auto& sg : evSigs) {
                            if (sg.val > sg.ev->value) sg.ev->value = sg.val;
                        }
                        gEventsCv.notify_all();
                    }
                    std::lock_guard<std::recursive_mutex> lg(gLock);
                    svPtr->counts.eventSignals += uint32_t(evSigs.size());
                });
            }
        }
        return kIOReturnSuccess;
    }
    case NativeAdrenoMethodSubmitBatch: {
        if (!gSubmitBatchAbi) { s.counts.unsupported++; return kIOReturnUnsupported; }
        IN(NativeAdrenoAbiSubmitBatch);
        OUT(NativeAdrenoAbiSubmitBatchReply);
        if (rq->count == 0 || rq->count > NativeAdrenoAbiMaxBatchSubmits ||
            (rq->flags & ~NativeAdrenoBatchContinueOnError) != 0) {
            return kIOReturnBadArgument;
        }
        const bool contOnErr = (rq->flags & NativeAdrenoBatchContinueOnError) != 0;
        const uint32_t prioMask = gQueuePriorityAbi ? NativeAdrenoAbiSubmitPriorityMask : 0u;
        const uint32_t disallowedFlags = NativeAdrenoAbiSubmitBoListFlag |
                                         NativeAdrenoAbiSubmitKernelCoherent |
                                         NativeAdrenoAbiSubmitEventListFlag;
        s.counts.batchSubmits++;
        for (uint32_t idx = 0; idx < rq->count; idx++) {
            const NativeAdrenoAbiSubmit& item = rq->items[idx];
            IOReturn ir = kIOReturnSuccess;
            uint32_t retFence = 0;
            if (item.buffer_count == 0 || item.buffer_count > NativeAdrenoAbiMaxBuffers ||
                (item.flags & disallowedFlags) != 0 ||
                ((item.reserved & ~prioMask) && !gFlagsAccepted) ||
                (item.reserved & 0xfeu & ~prioMask)) {
                ir = kIOReturnBadArgument;
            } else {
                uint32_t effPrio = (item.flags & prioMask) >> NativeAdrenoAbiSubmitPriorityShift;
                if (effPrio > NativeAdrenoPriorityCompositor) {
                    ir = kIOReturnBadArgument;
                } else {
                    if (effPrio == NativeAdrenoPriorityDefault && item.queue != 0) {
                        auto qit = s.queues.find(item.queue);
                        if (qit != s.queues.end()) effPrio = qit->second;
                    }
                    uint32_t targetRing = 2u;
                    if ((item.flags & NativeAdrenoAbiSubmitWritesDisplay) != 0 || effPrio == NativeAdrenoPriorityCompositor) targetRing = 0u;
                    else if (effPrio == NativeAdrenoPriorityHigh) targetRing = 1u;
                    else if (effPrio == NativeAdrenoPriorityLow) targetRing = 3u;
                    if (targetRing != 0u && s.throttled) {
                        s.counts.throttledSubmits++;
                        ir = kIOReturnNotPermitted;
                    } else {
                        std::vector<MsmSubmitBo> bos;
                        std::vector<Bo*> usedBos;
                        std::vector<MsmSubmitCmd> cmds(item.buffer_count);
                        for (uint32_t i = 0; i < item.buffer_count && ir == kIOReturnSuccess; i++) {
                            const NativeAdrenoAbiSubmitBuffer& ib = item.buffers[i];
                            if ((ib.iova & 3) || (ib.bytes & 3) || ib.bytes == 0 || ib.iova < kWinBase ||
                                ib.bytes > kWinSize || ib.iova - kWinBase > kWinSize - ib.bytes) {
                                ir = kIOReturnBadArgument;
                                break;
                            }
                            if (ib.handle != 0) {
                                auto hit = s.bos.find(ib.handle);
                                if (hit != s.bos.end() && hit->second.purged) {
                                    ir = kIOReturnNotReady;
                                    break;
                                }
                            }
                            Bo* holder = nullptr;
                            for (auto& [h, b] : s.bos) {
                                if (b.iova != 0 && ib.iova >= b.iova && ib.bytes <= b.bytes && ib.iova - b.iova <= b.bytes - ib.bytes) {
                                    if (b.purged) {
                                        ir = kIOReturnNotReady;
                                        break;
                                    }
                                    holder = &b;
                                }
                            }
                            if (ir != kIOReturnSuccess) break;
                            if (holder == nullptr) {
                                ir = kIOReturnBadArgument;
                                break;
                            }
                            usedBos.push_back(holder);
                            uint32_t bi = 0;
                            for (; bi < bos.size(); bi++) if (bos[bi].handle == holder->fakeHandle) break;
                            if (bi == bos.size()) bos.push_back(MsmSubmitBo{kSubmitBoRead, holder->fakeHandle, holder->iova});
                            cmds[i].type = kSubmitCmdBuf;
                            cmds[i].submit_idx = bi;
                            cmds[i].submit_offset = uint32_t(ib.iova - holder->iova);
                            cmds[i].size = uint32_t(ib.bytes);
                        }
                        if (ir == kIOReturnSuccess) {
                            MsmGemSubmit sub{};
                            sub.flags = kPipe3D;
                            sub.nr_bos = uint32_t(bos.size());
                            sub.nr_cmds = item.buffer_count;
                            sub.bos = uint64_t(uintptr_t(bos.data()));
                            sub.cmds = uint64_t(uintptr_t(cmds.data()));
                            sub.fence_fd = -1;
                            if (int e = gpu.call(kGemSubmit, &sub, sizeof(sub))) {
                                ir = kr(e);
                            } else {
                                retFence = sub.fence;
                                if (gFenceRingTagging) {
                                    uint32_t seq = (s.ringSeq[targetRing] + 1u) & NativeAdrenoFenceSeqMask;
                                    if (seq == 0 || seq == NativeAdrenoFenceSeqMask) seq = 1u;
                                    s.ringSeq[targetRing] = seq;
                                    retFence = (targetRing << NativeAdrenoFenceRingShift) | seq;
                                    s.taggedToFakeFence[retFence] = sub.fence;
                                }
                                const uint32_t fRing = (retFence >> NativeAdrenoFenceRingShift) & (NativeAdrenoMaxRings - 1u);
                                s.lastFence[fRing] = retFence;
                                for (Bo* ub : usedBos) ub->lastFence[fRing] = retFence;
                                if (item.reserved & 1u) s.counts.flaggedSubmits++;
                                s.counts.lastSubmitFlags = item.reserved;
                                s.counts.lastSubmitQueue = item.queue;
                                s.counts.lastSubmitPriority = effPrio;
                                s.counts.lastSubmitIova = item.buffers[0].iova;
                                s.counts.lastSubmitBytes = item.buffers[0].bytes;
                                s.counts.lastSubmitFence = retFence;
                                s.counts.batchItemsSubmitted++;
                            }
                        }
                    }
                }
            }
            rp->items[idx].status = int32_t(ir);
            if (ir == kIOReturnSuccess) {
                rp->items[idx].fence = retFence;
                rp->submitted++;
            } else {
                rp->items[idx].fence = 0;
                if (!contOnErr) {
                    for (uint32_t j = idx + 1; j < rq->count; j++) {
                        rp->items[j].fence = 0;
                        rp->items[j].status = int32_t(kIOReturnAborted);
                    }
                    break;
                }
            }
        }
        MsmParam fp{};
        fp.param = kParamFaults;
        gpu.call(kGetParam, &fp, sizeof(fp));
        rp->faults = fp.value;
        rp->suspends = 0;
        return kIOReturnSuccess;
    }
    case NativeAdrenoMethodWaitFence: {
        IN(NativeAdrenoAbiWaitFence);
        const int64_t at = gpu.nowNs() + int64_t(rq->timeout_ns);
        uint32_t waitF = uint32_t(rq->fence);
        if (auto it = s.taggedToFakeFence.find(waitF); it != s.taggedToFakeFence.end()) {
            waitF = it->second;
        }
        MsmWaitFence w{};
        w.fence = waitF;
        w.timeout = MsmTimespec{at / 1000000000, at % 1000000000};
        s.counts.waits++;
        // (the fake's wait blocks on its own lock: ours is let go meanwhile, as the kernel's ioctl does not hold the
        // client's)
        gLock.unlock();
        const int e = gpu.call(kWaitFence, &w, sizeof(w));
        gLock.lock();
        if (e == 0 && gFastAbi && out != nullptr && outSize != nullptr && *outSize >= sizeof(NativeAdrenoAbiWaitFenceReply)) {
            MsmParam p{};
            p.param = kParamFaults;
            gpu.call(kGetParam, &p, sizeof(p));
            auto* wr = static_cast<NativeAdrenoAbiWaitFenceReply*>(out);
            wr->faults = p.value;
            wr->suspends = 0;
            *outSize = sizeof(NativeAdrenoAbiWaitFenceReply);
        }
        return kr(e);
    }
    case NativeAdrenoMethodGetTimestamp: {
        OUT(NativeAdrenoAbiTimestamp);
        rp->ticks = uint64_t(gpu.nowNs() / 52);   // ~19.2 MHz
        return kIOReturnSuccess;
    }
    case NativeAdrenoMethodGetStatus: {
        OUT(NativeAdrenoAbiStatus);
        s.counts.statusCalls++;
        MsmParam p{};
        p.param = kParamFaults;
        gpu.call(kGetParam, &p, sizeof(p));
        rp->faults = p.value;
        return kIOReturnSuccess;
    }
    case NativeAdrenoMethodCreateQueue: {
        uint32_t prio = NativeAdrenoPriorityDefault;
        if (in != nullptr && inSize == sizeof(NativeAdrenoAbiQueueCreate)) {
            if (!gQueuePriorityAbi) return kIOReturnBadArgument;
            const auto* qc = static_cast<const NativeAdrenoAbiQueueCreate*>(in);
            if (qc->queue != 0 || qc->flags != 0 || qc->priority > NativeAdrenoPriorityCompositor) return kIOReturnBadArgument;
            prio = qc->priority;
        } else if (in != nullptr && inSize == sizeof(NativeAdrenoAbiQueue)) {
            const auto* q = static_cast<const NativeAdrenoAbiQueue*>(in);
            if (q->queue != 0) return kIOReturnBadArgument;
        } else if (inSize != 0) {
            return kIOReturnBadArgument;
        }
        OUT(NativeAdrenoAbiQueueReply);
        if (gQueuePriorityAbi) {
            const uint64_t qid = s.nextQueue++;
            s.queues[qid] = prio;
            rp->queue = qid;
        } else {
            rp->queue = 1;   // legacy one-ring kernel
        }
        s.counts.queuesMade++;
        s.counts.lastCreateQueuePriority = prio;
        return kIOReturnSuccess;
    }
    case NativeAdrenoMethodCloseQueue: {
        if (in != nullptr && inSize == sizeof(NativeAdrenoAbiQueue)) {
            const auto* q = static_cast<const NativeAdrenoAbiQueue*>(in);
            s.queues.erase(q->queue);
        }
        s.counts.queuesClosed++;
        return kIOReturnSuccess;
    }
    default: s.counts.unsupported++; return kIOReturnUnsupported;
    }
}

}  // namespace

void install(FakeGpu* fake) {
    std::lock_guard<std::recursive_mutex> g(gLock);
    auto sv = std::make_unique<Service>();
    sv->gpu = fake;
    gOpening = gLast = sv.get();
    gServices.push_back(std::move(sv));
    nativeadreno::gCacheHook = cacheHook;
}

void uninstall(FakeGpu* fake) {
    std::vector<std::thread> toJoin;
    {
        std::lock_guard<std::recursive_mutex> g(gLock);
        for (auto& sv : gServices) {
            if (sv && (fake == nullptr || sv->gpu == fake)) {
                for (auto& th : sv->eventWorkers) {
                    if (th.joinable()) toJoin.push_back(std::move(th));
                }
                sv->eventWorkers.clear();
            }
        }
    }
    for (auto& th : toJoin) th.join();
    std::lock_guard<std::recursive_mutex> g(gLock);
    for (auto& sv : gServices) {
        if (sv && (fake == nullptr || sv->gpu == fake)) {
            if (gOpening == sv.get()) gOpening = nullptr;
            if (gLast == sv.get()) gLast = nullptr;
            sv.reset();
        }
    }
}

Counts counts() {
    std::lock_guard<std::recursive_mutex> g(gLock);
    return gLast != nullptr ? gLast->counts : Counts{};
}
uint64_t windowStart() { return kWinBase; }
uint64_t windowSize() { return kWinSize; }

uint8_t* addSurface(uint32_t id, uint32_t width, uint32_t height, uint32_t rowBytes, uint32_t pixelFormat) {
    std::lock_guard<std::recursive_mutex> g(gLock);
    auto f = std::make_unique<FakeIOSurface>();
    const size_t bytes = (size_t(rowBytes) * height + 16383) & ~size_t(16383);
    auto* storage = new std::vector<uint8_t>(bytes + 16384);
    uint8_t* base = reinterpret_cast<uint8_t*>((uintptr_t(storage->data()) + 16383) & ~uintptr_t(16383));
    f->s = Surface{id, width, height, rowBytes, pixelFormat, storage, base, bytes};
    uint8_t* b = f->s.base;
    gSurfaces[id] = std::move(f);
    return b;
}

void setSubmitFlagsAccepted(bool on) { gFlagsAccepted = on; }
void setKernelCoherent(bool on) { gKcoh = on; }
void setKcohLockSkipsWhileBusy(bool on) { gKcohLockSkipsWhileBusy = on; }
void setFastAbi(bool on) { gFastAbi = on; }
void setQueuePriorityAbi(bool on) { gQueuePriorityAbi = on; }
void setFenceRingTagging(bool on) { gFenceRingTagging = on; }
void setRingSeq(uint32_t ring, uint32_t seq) {
    std::lock_guard<std::recursive_mutex> g(gLock);
    if (gLast != nullptr && ring < NativeAdrenoMaxRings) {
        gLast->ringSeq[ring] = seq & NativeAdrenoFenceSeqMask;
    }
}

void setSharedEventAbi(bool on) { gSharedEventAbi = on; }
void setBoPurgeableAbi(bool on) { gBoPurgeableAbi = on; }
void setSubmitBatchAbi(bool on) { gSubmitBatchAbi = on; }

uint32_t reclaimIdleBos() {
    std::lock_guard<std::recursive_mutex> g(gLock);
    uint32_t reclaimed = 0;
    for (auto& sv : gServices) {
        if (!sv || sv->gpu == nullptr) continue;
        for (auto& [h, b] : sv->bos) {
            if (b.imported || !b.volatileState || b.purged) continue;
            bool inFlight = false;
            for (uint32_t r = 0; r < NativeAdrenoMaxRings; r++) {
                if (b.lastFence[r] == 0) continue;
                uint32_t wf = b.lastFence[r];
                if (auto it = sv->taggedToFakeFence.find(wf); it != sv->taggedToFakeFence.end()) wf = it->second;
                MsmWaitFence w{};
                w.fence = wf;
                w.timeout = MsmTimespec{0, 0};
                if (sv->gpu->call(kWaitFence, &w, sizeof(w)) != 0) {
                    inFlight = true;
                    break;
                }
            }
            if (inFlight) {
                sv->counts.reclaimSkippedBusy++;
                continue;
            }
            if (b.cpuMapped) {
                sv->counts.reclaimSkippedMapped++;
                continue;
            }
            DrmGemClose c{b.fakeHandle, 0};
            sv->gpu->call(kGemClose, &c, sizeof(c));
            b.fakeHandle = 0;
            b.volatileState = false;
            b.purged = true;
            for (uint32_t r = 0; r < NativeAdrenoMaxRings; r++) b.lastFence[r] = 0;
            sv->counts.reclaimedBos++;
            sv->counts.reclaimedBytes += b.bytes;
            reclaimed++;
        }
    }
    return reclaimed;
}

void setHangLimit(uint32_t limit) {
    std::lock_guard<std::recursive_mutex> g(gLock);
    if (gLast == nullptr) return;
    gLast->hangLimit = limit;
    if (limit == 0) gLast->throttled = false;
}

void recordSimulatedHang(uint32_t ring) {
    std::lock_guard<std::recursive_mutex> g(gLock);
    if (gLast == nullptr) return;
    if (ring == 0) {
        gLast->r0Hangs++;
        return;   // Ring 0 is never throttled
    }
    gLast->hangs++;
    if (gLast->hangLimit > 0 && gLast->hangs >= gLast->hangLimit) {
        gLast->throttled = true;
    }
}

void resetHangState() {
    std::lock_guard<std::recursive_mutex> g(gLock);
    if (gLast == nullptr) return;
    gLast->hangs = 0;
    gLast->r0Hangs = 0;
    gLast->throttled = false;
}

uint32_t createSharedEvent(uint64_t initialValue) {
    std::lock_guard<std::mutex> eg(gEventsLock);
    const uint32_t port = gNextEventPort++;
    auto ev = std::make_shared<FakeSharedEvent>();
    ev->value = initialValue;
    gSharedEvents[port] = std::move(ev);
    return port;
}

void destroySharedEvents() {
    std::lock_guard<std::mutex> eg(gEventsLock);
    gSharedEvents.clear();
    gEventsCv.notify_all();
}

uint64_t sharedEventValue(uint32_t port) {
    std::lock_guard<std::mutex> eg(gEventsLock);
    auto it = gSharedEvents.find(port);
    return it != gSharedEvents.end() ? it->second->value : 0;
}

void signalSharedEvent(uint32_t port, uint64_t value) {
    std::lock_guard<std::mutex> eg(gEventsLock);
    auto it = gSharedEvents.find(port);
    if (it != gSharedEvents.end() && value > it->second->value) {
        it->second->value = value;
        gEventsCv.notify_all();
    }
}

bool waitSharedEvent(uint32_t port, uint64_t value, uint64_t timeoutMs) {
    std::unique_lock<std::mutex> eg(gEventsLock);
    auto it = gSharedEvents.find(port);
    if (it == gSharedEvents.end()) return false;
    auto ev = it->second;
    return gEventsCv.wait_for(eg, std::chrono::milliseconds(timeoutMs),
                              [&] { return ev->value >= value; });
}

void setSurfaceSeed(uint32_t id, uint32_t seed) {
    std::lock_guard<std::recursive_mutex> g(gLock);
    auto it = gSurfaces.find(id);
    if (it == gSurfaces.end()) return;
    it->second->seed = seed;
    it->second->fixedSeed = true;
}

void removeSurfaces() {
    std::lock_guard<std::recursive_mutex> g(gLock);
    for (auto& [id, s] : gSurfaces) delete s->s.storage;
    gSurfaces.clear();
}

int surfaceRefs(uint32_t id) {
    std::lock_guard<std::recursive_mutex> g(gLock);
    auto it = gSurfaces.find(id);
    return it == gSurfaces.end() ? -1 : it->second->refs;
}

std::vector<uint8_t> gpuViewOfImport(const void* address, size_t bytes) {
    std::lock_guard<std::recursive_mutex> g(gLock);
    Bo* b = importAt(address, bytes);
    if (b == nullptr) return {};
    Service* sv = nullptr;
    importAt(address, bytes, &sv);
    const auto* v = static_cast<const uint8_t*>(sv->gpu->map(b->fakeHandle, b->bytes));
    const size_t at = static_cast<const uint8_t*>(address) - b->importAddress;
    return std::vector<uint8_t>(v + at, v + at + bytes);
}

}  // namespace fakena

// --- the shim's functions --------------------------------------------------------------------------------------------

CFMutableDictionaryRef IOServiceMatching(const char* name) { return const_cast<char*>(name); }

io_service_t IOServiceGetMatchingService(mach_port_t, CFMutableDictionaryRef matching) {
    std::lock_guard<std::recursive_mutex> g(fakena::gLock);
    return fakena::gOpening != nullptr && strcmp(static_cast<const char*>(matching), "IOAcceleratorES") == 0 ? fakena::kService : 0;
}

kern_return_t IOServiceOpen(io_service_t service, task_port_t, uint32_t type, io_connect_t* connect) {
    std::lock_guard<std::recursive_mutex> g(fakena::gLock);
    if (service != fakena::kService || (type != 0x4147 && type != 2) || fakena::gOpening == nullptr) return kIOReturnBadArgument;
    for (size_t i = 0; i < fakena::gServices.size(); i++) {
        if (fakena::gServices[i].get() == fakena::gOpening) {
            fakena::gOpening->open = true;
            *connect = io_connect_t((0x4147u << 8) + i);
            fakena::gOpening = nullptr;   // one connection per installed fake
            return KERN_SUCCESS;
        }
    }
    return kIOReturnBadArgument;
}

kern_return_t IOServiceClose(io_connect_t connect) {
    std::lock_guard<std::recursive_mutex> g(fakena::gLock);
    fakena::Service* sv = fakena::serviceOf(connect);
    if (sv == nullptr) return kIOReturnBadArgument;
    sv->open = false;
    return KERN_SUCCESS;
}

kern_return_t IOObjectRelease(io_object_t) { return KERN_SUCCESS; }

kern_return_t IOConnectCallStructMethod(io_connect_t connection, uint32_t selector, const void* input, size_t inputSize, void* output,
                                        size_t* outputSize) {
    std::lock_guard<std::recursive_mutex> g(fakena::gLock);
    fakena::Service* sv = fakena::serviceOf(connection);
    if (sv == nullptr) return kIOReturnBadArgument;
    const auto* w = static_cast<const uint32_t*>(input);
    size_t none = 0;
    size_t* osz = outputSize != nullptr ? outputSize : &none;
    if (inputSize >= 8 && w[0] == fakena::kTunnel) {
        return fakena::method(*sv, w[1], inputSize > 8 ? w + 2 : nullptr, inputSize - 8, output, osz);
    }
    return fakena::method(*sv, selector, inputSize ? input : nullptr, inputSize, output, osz);
}

kern_return_t IOConnectMapMemory64(io_connect_t connect, uint32_t type, task_port_t, mach_vm_address_t* atAddress, mach_vm_size_t* ofSize,
                                   uint32_t options) {
    std::lock_guard<std::recursive_mutex> g(fakena::gLock);
    fakena::Service* sv = fakena::serviceOf(connect);
    if (sv == nullptr || !(options & kIOMapAnywhere)) return kIOReturnBadArgument;
    auto b = sv->bos.find(type);
    if (b == sv->bos.end() || b->second.imported) return kIOReturnBadArgument;
    if (b->second.purged) return kIOReturnNotReady;
    void* p = sv->gpu->map(b->second.fakeHandle, b->second.bytes);
    if (p == nullptr) return kIOReturnNoMemory;
    b->second.cpuMapped = true;
    *atAddress = mach_vm_address_t(uintptr_t(p));
    *ofSize = b->second.bytes;
    return KERN_SUCCESS;
}

kern_return_t IOConnectUnmapMemory64(io_connect_t connect, uint32_t type, task_port_t, mach_vm_address_t) {
    std::lock_guard<std::recursive_mutex> g(fakena::gLock);
    fakena::Service* sv = fakena::serviceOf(connect);
    if (sv != nullptr) {
        auto b = sv->bos.find(type);
        if (b != sv->bos.end()) b->second.cpuMapped = false;
    }
    return KERN_SUCCESS;
}

IOSurfaceRef IOSurfaceLookup(IOSurfaceID id) {
    std::lock_guard<std::recursive_mutex> g(fakena::gLock);
    auto it = fakena::gSurfaces.find(id);
    if (it == fakena::gSurfaces.end()) return nullptr;
    it->second->refs++;
    return it->second.get();
}
void CFRelease(CFTypeRef ref) {
    std::lock_guard<std::recursive_mutex> g(fakena::gLock);
    auto* s = static_cast<FakeIOSurface*>(const_cast<void*>(ref));
    s->refs--;
}
IOSurfaceID IOSurfaceGetID(IOSurfaceRef s) { return s->s.id; }
void* IOSurfaceGetBaseAddress(IOSurfaceRef s) { return s->s.base; }
size_t IOSurfaceGetAllocSize(IOSurfaceRef s) { return s->s.allocSize; }
size_t IOSurfaceGetWidth(IOSurfaceRef s) { return s->s.width; }
size_t IOSurfaceGetHeight(IOSurfaceRef s) { return s->s.height; }
size_t IOSurfaceGetBytesPerRow(IOSurfaceRef s) { return s->s.rowBytes; }
uint32_t IOSurfaceGetPixelFormat(IOSurfaceRef s) { return s->s.pixelFormat; }
size_t IOSurfaceGetPlaneCount(IOSurfaceRef) { return 0; }   // IOSurface's answer for a surface without planes
void* IOSurfaceGetBaseAddressOfPlane(IOSurfaceRef s, size_t) { return s->s.base; }
size_t IOSurfaceGetBytesPerRowOfPlane(IOSurfaceRef s, size_t) { return s->s.rowBytes; }
int sysctlbyname(const char* name, void* oldp, size_t* oldlenp, void*, size_t) {
    if (!fakena::gKcoh || strcmp(name, "nami.gpu.surf_coh") != 0 || oldp == nullptr || oldlenp == nullptr || *oldlenp < sizeof(int)) {
        errno = ENOENT;
        return -1;
    }
    *static_cast<int*>(oldp) = 1;
    *oldlenp = sizeof(int);
    return 0;
}
// (xnu 1314) the kernel's IOSurfaceLock: what a flagged job wrote is invalidated (GPU -> CPU) once
int IOSurfaceLock(IOSurfaceRef s, uint32_t, uint32_t*) {
    std::lock_guard<std::recursive_mutex> g(fakena::gLock);
    for (auto& sv : fakena::gServices) {
        if (!sv) continue;
        for (auto& [h, b] : sv->bos) {
            if (b.kcohSurface != s->s.id || !b.kcohWritten) continue;
            if (fakena::gKcohLockSkipsWhileBusy) {
                bool anyBusy = false;
                for (uint32_t r = 0; r < NativeAdrenoMaxRings; r++) {
                    if (b.kcohWriteFence[r] == 0) continue;
                    uint32_t wf = b.kcohWriteFence[r];
                    if (auto it = sv->taggedToFakeFence.find(wf); it != sv->taggedToFakeFence.end()) wf = it->second;
                    MsmWaitFence w{};
                    w.fence = wf;
                    w.timeout = MsmTimespec{0, 0};
                    if (sv->gpu->call(kWaitFence, &w, sizeof(w)) != 0) {
                        anyBusy = true;
                        break;
                    }
                }
                if (anyBusy) continue;   // nami.gpu.surf_coh=1: job still running -> skip invalidate, return 0
            }
            b.kcohWritten = false;
            for (uint32_t r = 0; r < NativeAdrenoMaxRings; r++) b.kcohWriteFence[r] = 0;
            const auto* gpuView = static_cast<const uint8_t*>(sv->gpu->map(b.fakeHandle, b.bytes));
            memcpy(b.importAddress, gpuView, b.bytes);
            sv->counts.kernelInvalidates++;
        }
    }
    return 0;
}
int IOSurfaceUnlock(IOSurfaceRef s, uint32_t options, uint32_t*) {
    std::lock_guard<std::recursive_mutex> g(fakena::gLock);
    if (!(options & kIOSurfaceLockReadOnly) && !s->fixedSeed) s->seed++;
    return 0;
}
void CFRetain(CFTypeRef ref) {
    std::lock_guard<std::recursive_mutex> g(fakena::gLock);
    static_cast<FakeIOSurface*>(const_cast<void*>(ref))->refs++;
}
uint32_t IOSurfaceGetSeed(IOSurfaceRef s) {
    std::lock_guard<std::recursive_mutex> g(fakena::gLock);
    return s->fixedSeed ? s->seed : ++s->seed;
}

// --- upstream's tests through the transport ---------------------------------------------------------------------------

namespace {
// the transport, and the FakeGpu it reaches through the fake service, kept together: the fake outlives the transport
class Owning : public Transport {
public:
    Owning(std::unique_ptr<FakeGpu> fake, std::unique_ptr<Transport> t) : fake_(std::move(fake)), t_(std::move(t)) {}
    ~Owning() override {
        t_.reset();
        fakena::uninstall(fake_.get());
    }
    int call(uint32_t r, void* d, size_t s) override { return t_->call(r, d, s); }
    void* map(uint32_t h, uint64_t s) override { return t_->map(h, s); }
    void unmap(uint32_t h, void* a) override { t_->unmap(h, a); }
    int64_t nowNs() override { return t_->nowNs(); }
    bool supportsSharedEvent() const override { return t_->supportsSharedEvent(); }
    int submitWithEvents(MsmGemSubmit& submit, const SharedEventOp* events, uint32_t eventCount) override {
        return t_->submitWithEvents(submit, events, eventCount);
    }
    // (redfin ui90) HM_HEAP: the slab's blocks to the FakeGpu (the transport's handles are the fake service's, its own)
    void noteBlock(uint32_t h, uint64_t o, uint64_t s, bool live) override { fake_->noteBlock(h, o, s, live); }

private:
    std::unique_ptr<FakeGpu> fake_;
    std::unique_ptr<Transport> t_;
};
}  // namespace

std::unique_ptr<Transport> hmetalViaNativeAdreno(std::unique_ptr<FakeGpu> fake) {
    fakena::install(fake.get());
    std::string why;
    std::unique_ptr<Transport> t = openNativeAdrenoGpu(&why);
    if (t == nullptr) {
        fprintf(stderr, "hmetalViaNativeAdreno: %s\n", why.c_str());
        abort();
    }
    return std::unique_ptr<Transport>(new Owning(std::move(fake), std::move(t)));
}
