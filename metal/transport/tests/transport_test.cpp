// native_adreno_transport.cpp against the in-process NativeAdreno service (fake_native_adreno.cpp), on Linux through
// the IOKit shim: the msm requests upstream's core sends, each answered through our ABI.
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>
#include <unistd.h>
#include <cstdio>
#include <string>
#include <cstdlib>

#include <IOKit/IOKitLib.h>
#include "NativeAdrenoABI.h"
#include "fake_native_adreno.hpp"
#include "hakios-metal/a6xx.hpp"
#include "hakios-metal/command.hpp"
#include "hakios-metal/fake_gpu.hpp"
#include "hakios-metal/pm4.hpp"
#include "native_adreno_transport.hpp"
#include "test.hpp"

using namespace hakios::metal;

namespace {

struct Rig {
    Rig() {
        fake = std::make_unique<FakeGpu>(*FakeGpu::defaultChip(), true);
        fakena::install(fake.get());
        std::string why;
        auto t = openNativeAdrenoGpu(&why);
        CHECK(t != nullptr);
        if (t == nullptr) std::printf("       %s\n", why.c_str());
        gpu = std::make_unique<Gpu>(std::move(t));
    }
    ~Rig() {
        gpu.reset();
        fakena::removeSurfaces();
        fakena::uninstall();
    }
    std::unique_ptr<FakeGpu> fake;
    std::unique_ptr<Gpu> gpu;
};

// a CP_MEM_WRITE of WORDS at DST: the smallest stream the fake runs and that writes memory
std::vector<uint32_t> memWrite(uint64_t dst, std::initializer_list<uint32_t> words) {
    pm4::Stream s;
    std::vector<uint32_t> w{uint32_t(dst), uint32_t(dst >> 32)};
    w.insert(w.end(), words);
    s.packet(pm4::kMemWrite, w.data(), uint32_t(w.size()));
    return s.words();
}

int run(Rig& r, Bo& ib, const std::vector<uint32_t>& words, const std::vector<BoUse>& uses, uint32_t* fence) {
    memcpy(ib.cpu(), words.data(), 4 * words.size());
    return r.gpu->submit(0, ib, 0, uint32_t(words.size()), uses, fence);
}

}  // namespace

TEST(transport_opens_and_answers_the_chip) {
    Rig r;
    CHECK_EQ(r.gpu->chipId(), FakeGpu::defaultChip()->chipId);
    CHECK(&a6xx::chip() == FakeGpu::defaultChip());   // Gpu's constructor selected the row from what the transport said
    uint64_t v = 0;
    CHECK_EQ(r.gpu->param(kParamGmemSize, &v), 0);
    CHECK_EQ(v, uint64_t(FakeGpu::defaultChip()->gmemBytes));
    CHECK_EQ(r.gpu->param(kParamMaxFreq, &v), 0);
    CHECK_EQ(v, 625000000ull);
    CHECK_EQ(r.gpu->param(kParamFaults, &v), 0);
    CHECK_EQ(v, 0ull);
    CHECK_EQ(r.gpu->param(kParamGpuId, &v), 0);
    CHECK_EQ(v, 0ull);
    CHECK_EQ(r.gpu->param(kParamHighestBankBit, &v), 0);
    CHECK_EQ(v, 14ull);
    CHECK(r.gpu->ubwc().fromDriver && r.gpu->ubwc().highestBankBit == 14);   // (redfin) DeviceInfo's, through the transport
    CHECK_EQ(r.gpu->ubwc().macrotileMode, FakeGpu::defaultChip()->macrotileMode);
    CHECK_EQ(r.gpu->param(0x55, &v), EINVAL);   // an unknown param: EINVAL as hakios's kernel
}

TEST(transport_alloc_map_info_iova_inside_the_window) {
    Rig r;
    int e = 0;
    auto a = r.gpu->newBo(5000, 0, &e);   // 5000 -> 16384 (the core's 16 KiB page), 4 KiB aligned
    auto b = r.gpu->newBo(4096, 0, &e);
    CHECK(a != nullptr && b != nullptr);
    CHECK(a->gpuAddress() >= fakena::windowStart() && a->gpuAddress() + a->size() <= fakena::windowStart() + fakena::windowSize());
    CHECK_EQ(a->gpuAddress() % 4096, 0ull);
    CHECK(b->gpuAddress() >= a->gpuAddress() + a->size());   // no overlap
    CHECK(a->cpu() != nullptr);
    // the CPU's mapping and the GPU's memory are the same bytes (the BoCpuMap token's)
    static_cast<uint32_t*>(a->cpu())[3] = 0x12345678;
    auto m = r.fake->memory(a->gpuAddress() + 12, 4);
    CHECK(m.size() == 4 && m[0] == 0x78 && m[3] == 0x12);
    const auto c = fakena::counts();
    CHECK_EQ(c.allocMaps, 2u);
    CHECK_EQ(c.allocs, 0u);
    CHECK_EQ(c.maps, 0u);
    CHECK_EQ(c.cpuMaps, 0u);
    // freed: its address is free again, and the next of its size takes it
    const uint64_t at = b->gpuAddress();
    b.reset();
    CHECK_EQ(fakena::counts().frees, 1u);
    auto d = r.gpu->newBo(4096, 0, &e);
    CHECK(d != nullptr && d->gpuAddress() == at);
    // too big for the ABI (max_bo_bytes 256 MiB): refused before the kernel sees it
    auto big = r.gpu->newBo((256ull << 20) + 1, 0, &e);
    CHECK(big == nullptr && e == EINVAL);
}

TEST(transport_submit_and_wait) {
    Rig r;
    int e = 0;
    auto ib = r.gpu->newBo(4096, 0, &e);
    auto dst = r.gpu->newBo(4096, 0, &e);
    uint32_t fence = 0;
    CHECK_EQ(run(r, *ib, memWrite(dst->gpuAddress() + 8, {0xcafe0001, 0xcafe0002}), {{dst.get(), true}}, &fence), 0);
    CHECK(fence != 0);
    CHECK_EQ(r.gpu->wait(0, fence, 1000000000), 0);
    CHECK_EQ(static_cast<uint32_t*>(dst->cpu())[2], 0xcafe0001u);
    CHECK_EQ(static_cast<uint32_t*>(dst->cpu())[3], 0xcafe0002u);
    // the IB went to the kernel at its own address and length (one IB, the BO list not sent)
    const auto c = fakena::counts();
    CHECK_EQ(c.submits, 1u);
    CHECK_EQ(c.lastSubmitIova, ib->gpuAddress());
    CHECK_EQ(c.lastSubmitBytes, 5ull * 4);   // header, address (2), two words
    CHECK_EQ(r.fake->stats().faults, 0u);
    // a queue of its own: the ids are the transport's, the kernel's ring is one
    uint32_t q = 0;
    CHECK_EQ(r.gpu->newQueue(0, &q), 0);
    CHECK(q != 0);
    CHECK_EQ(run(r, *ib, memWrite(dst->gpuAddress(), {7}), {}, &fence), 0);
    CHECK_EQ(r.gpu->wait(q, fence, 1000000000), 0);
    CHECK_EQ(r.gpu->wait(q + 5, fence, 1000000000), EINVAL);   // a queue never made
    r.gpu->closeQueue(q);
}

TEST(transport_wait_times_out_on_a_paused_gpu) {
    Rig r;
    int e = 0;
    auto ib = r.gpu->newBo(4096, 0, &e);
    auto dst = r.gpu->newBo(4096, 0, &e);
    r.fake->pause();
    uint32_t fence = 0;
    CHECK_EQ(run(r, *ib, memWrite(dst->gpuAddress(), {1}), {}, &fence), 0);
    const int64_t before = r.gpu->transport().nowNs();
    CHECK_EQ(r.gpu->wait(0, fence, 20000000), ETIMEDOUT);
    CHECK(r.gpu->transport().nowNs() - before >= 15000000);
    r.fake->resume();
    CHECK_EQ(r.gpu->wait(0, fence, 1000000000), 0);
}

TEST(transport_cpu_prep_waits_for_the_bos_last_fence) {
    Rig r;
    int e = 0;
    auto ib = r.gpu->newBo(4096, 0, &e);
    auto dst = r.gpu->newBo(4096, 0, &e);
    auto other = r.gpu->newBo(4096, 0, &e);
    CHECK_EQ(r.gpu->cpuPrep(*dst, 1, 0), 0);   // never submitted: nothing to wait for
    r.fake->pause();
    uint32_t fence = 0;
    CHECK_EQ(run(r, *ib, memWrite(dst->gpuAddress(), {0xabcd}), {{dst.get(), true}}, &fence), 0);
    CHECK_EQ(r.gpu->cpuPrep(*other, 1, 1000000), 0);          // not named by the submission: no wait
    CHECK_EQ(r.gpu->cpuPrep(*dst, 1, 10000000), ETIMEDOUT);   // named: waits for its fence
    std::thread later([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        r.fake->resume();
    });
    CHECK_EQ(r.gpu->cpuPrep(*dst, 1, 2000000000), 0);
    later.join();
    CHECK_EQ(static_cast<uint32_t*>(dst->cpu())[0], 0xabcdu);
    r.gpu->cpuFini(*dst);
}

// (ws-hm-perf) The clean before a submission is skipped while the surface's seed is the one of this client's last clean or
// invalidate of it (phone/metal2 flushSurfaces' rule); a new seed (a CPU write unlock) cleans again. HM_FLUSH=all: always.
TEST(transport_surface_clean_skipped_by_seed) {
    if (getenv("HM_FLUSH") != nullptr) return;
    Rig r;
    const uint32_t id = 78, rowBytes = 256, w = 64, h = 16;
    uint8_t* pixels = fakena::addSurface(id, w, h, rowBytes, 0x42475241);
    fakena::setSurfaceSeed(id, 5);
    memset(pixels, 0x22, rowBytes * h);
    SurfaceInfo info;
    int e = 0;
    auto bo = r.gpu->surfaceBo(id, &info, &e);
    CHECK(bo != nullptr);
    if (bo == nullptr) return;
    auto ib = r.gpu->newBo(4096, 0, &e);
    uint32_t fence = 0;
    const auto c0 = fakena::counts();
    CHECK_EQ(run(r, *ib, memWrite(ib->gpuAddress() + 2048, {1}), {{bo.get(), false}}, &fence), 0);
    CHECK_EQ(fakena::counts().cleans, c0.cleans + 1);   // never cleaned here: cleaned
    CHECK(fakena::gpuViewOfImport(pixels, 4)[0] == 0x22);
    CHECK_EQ(r.gpu->wait(0, fence, 1000000000), 0);
    CHECK_EQ(run(r, *ib, memWrite(ib->gpuAddress() + 2048, {2}), {{bo.get(), false}}, &fence), 0);
    CHECK_EQ(fakena::counts().cleans, c0.cleans + 1);   // the same seed: skipped
    CHECK_EQ(r.gpu->wait(0, fence, 1000000000), 0);
    // the CPU writes and unlocks: a new seed, cleaned again
    memset(pixels, 0x33, 4);
    fakena::setSurfaceSeed(id, 6);
    CHECK_EQ(run(r, *ib, memWrite(ib->gpuAddress() + 2048, {3}), {{bo.get(), false}}, &fence), 0);
    CHECK_EQ(fakena::counts().cleans, c0.cleans + 2);
    CHECK(fakena::gpuViewOfImport(pixels, 4)[0] == 0x33);
    CHECK_EQ(r.gpu->wait(0, fence, 1000000000), 0);
    // the GPU writes it: invalidated after the fence (the CPU sees it), and the next submission at that seed skips
    CHECK_EQ(run(r, *ib, memWrite(bo->gpuAddress() + 64, {0xfeedf00d}), {{bo.get(), true}}, &fence), 0);
    CHECK_EQ(fakena::counts().cleans, c0.cleans + 2);
    CHECK_EQ(r.gpu->wait(0, fence, 1000000000), 0);
    CHECK_EQ(fakena::counts().invalidates, c0.invalidates + 1);
    uint32_t got = 0;
    memcpy(&got, pixels + 64, 4);
    CHECK_EQ(got, 0xfeedf00du);
    CHECK_EQ(run(r, *ib, memWrite(ib->gpuAddress() + 2048, {4}), {{bo.get(), false}}, &fence), 0);
    CHECK_EQ(fakena::counts().cleans, c0.cleans + 2);
    CHECK_EQ(r.gpu->wait(0, fence, 1000000000), 0);
    bo.reset();
}

// An IOSurface's pages: imported, mapped, described; the GPU sees what the CPU wrote only after the clean, and the
// CPU sees what the GPU wrote only after the invalidate at the fence
// (redfin hm-int5) HM_GATE_FLAG=1: a submission that writes a surface of the display's size (HM_GATE_FLAG_SURF) carries
// the flag, one that only reads it or writes another surface does not; a kernel that refuses the flag (the fake's
// default, as every kernel so far) gets the submission again bare and the flag is off for the process from then on
TEST(transport_flags_the_submission_that_writes_the_display_surface) {
    setenv("HM_GATE_FLAG", "1", 1);
    setenv("HM_GATE_FLAG_SURF", "64x16", 1);
    struct Back { ~Back() { unsetenv("HM_GATE_FLAG"); unsetenv("HM_GATE_FLAG_SURF"); fakena::setSubmitFlagsAccepted(false); } } back;
    fakena::setSubmitFlagsAccepted(true);
    Rig r;
    uint8_t* display = fakena::addSurface(81, 64, 16, 256, 0x42475241);
    fakena::addSurface(82, 32, 16, 128, 0x42475241);
    (void)display;
    SurfaceInfo info;
    int e = 0;
    auto disp = r.gpu->surfaceBo(81, &info, &e);
    auto other = r.gpu->surfaceBo(82, &info, &e);
    auto ib = r.gpu->newBo(4096, 0, &e);
    CHECK(disp != nullptr && other != nullptr && ib != nullptr);
    if (disp == nullptr || other == nullptr || ib == nullptr) return;
    uint32_t fence = 0;
    const auto c0 = fakena::counts();
    CHECK_EQ(run(r, *ib, memWrite(disp->gpuAddress() + 64, {1}), {{disp.get(), true}}, &fence), 0);
    CHECK_EQ(r.gpu->wait(0, fence, 1000000000), 0);
    CHECK_EQ(fakena::counts().flaggedSubmits, c0.flaggedSubmits + 1);
    // (ws-hm-int6) gate mode 3's surface id: bit 0 | id << 8 (NativeAdrenoAbiSubmitSurfaceShift), bits 1-7 zero
    CHECK_EQ(fakena::counts().lastSubmitFlags, 1u | (81u << 8));
    CHECK_EQ(run(r, *ib, memWrite(ib->gpuAddress() + 2048, {2}), {{disp.get(), false}}, &fence), 0);   // read only
    CHECK_EQ(fakena::counts().lastSubmitFlags, 0u);
    CHECK_EQ(run(r, *ib, memWrite(other->gpuAddress() + 64, {3}), {{other.get(), true}}, &fence), 0);   // another size
    CHECK_EQ(r.gpu->wait(0, fence, 1000000000), 0);
    CHECK_EQ(fakena::counts().flaggedSubmits, c0.flaggedSubmits + 1);
    CHECK_EQ(fakena::counts().submits, c0.submits + 3);
    {
        // (ws-hm-int6) an id past 24 bits: bit 0 alone (gate 1|2 still holds it; gate 3 cannot name it)
        const uint32_t big = (1u << 24) + 5;
        fakena::addSurface(big, 64, 16, 256, 0x42475241);
        auto wide = r.gpu->surfaceBo(big, &info, &e);
        CHECK(wide != nullptr);
        if (wide != nullptr) {
            CHECK_EQ(run(r, *ib, memWrite(wide->gpuAddress() + 64, {6}), {{wide.get(), true}}, &fence), 0);
            CHECK_EQ(r.gpu->wait(0, fence, 1000000000), 0);
            CHECK_EQ(fakena::counts().lastSubmitFlags, 1u);
            CHECK_EQ(fakena::counts().flaggedSubmits, c0.flaggedSubmits + 2);
        }
        wide.reset();
    }
    const auto c1 = fakena::counts();
    // a kernel without the flag: refused once, sent again bare, and not flagged again
    fakena::setSubmitFlagsAccepted(false);
    CHECK_EQ(run(r, *ib, memWrite(disp->gpuAddress() + 64, {4}), {{disp.get(), true}}, &fence), 0);
    CHECK_EQ(run(r, *ib, memWrite(disp->gpuAddress() + 64, {5}), {{disp.get(), true}}, &fence), 0);
    CHECK_EQ(r.gpu->wait(0, fence, 1000000000), 0);
    CHECK_EQ(fakena::counts().submits, c1.submits + 2);
    CHECK_EQ(fakena::counts().flaggedSubmits, c1.flaggedSubmits);
    CHECK_EQ(fakena::counts().lastSubmitFlags, 0u);
    disp.reset();
    other.reset();
}

TEST(transport_surface_import_cleans_and_invalidates) {
    Rig r;
    const uint32_t id = 77, rowBytes = 256, w = 64, h = 16;
    uint8_t* pixels = fakena::addSurface(id, w, h, rowBytes, 0x42475241 /* 'BGRA' */);
    memset(pixels, 0x11, rowBytes * h);
    SurfaceInfo info;
    int e = 0;
    auto bo = r.gpu->surfaceBo(id, &info, &e);
    CHECK(bo != nullptr);
    if (bo == nullptr) return;
    CHECK_EQ(info.rowBytes, rowBytes);
    CHECK_EQ(info.width, w);
    CHECK_EQ(info.height, h);
    CHECK_EQ(info.pixelFormat, 0x42475241u);
    CHECK_EQ(info.planes, 1u);
    CHECK_EQ(info.offset, 0u);
    CHECK_EQ(info.size, 16384ull);
    CHECK(bo->cpu() == pixels);   // the caller's own mapping
    CHECK_EQ(fakena::counts().imports, 1u);
    CHECK_EQ(fakena::surfaceRefs(id), 1);   // held while the buffer lives
    // the same surface again: the same handle (the core disowns the second)
    SurfaceInfo again;
    auto bo2 = r.gpu->surfaceBo(id, &again, &e);
    CHECK(bo2 != nullptr && bo2->handle() == bo->handle());
    CHECK_EQ(fakena::counts().imports, 1u);
    r.gpu->disown(std::move(bo2));
    // the CPU wrote 0x11s; nothing cleaned yet: the GPU's view is still the pinned zeros
    CHECK(fakena::gpuViewOfImport(pixels, 4)[0] == 0x00);
    auto ib = r.gpu->newBo(4096, 0, &e);
    uint32_t fence = 0;
    CHECK_EQ(run(r, *ib, memWrite(bo->gpuAddress() + 64, {0xdeadbeef}), {{bo.get(), true}}, &fence), 0);
    CHECK(fakena::counts().cleans >= 1);
    CHECK(fakena::gpuViewOfImport(pixels, 4)[0] == 0x11);   // cleaned before the submission
    CHECK_EQ(r.gpu->wait(0, fence, 1000000000), 0);
    CHECK(fakena::counts().invalidates >= 1);
    uint32_t got = 0;
    memcpy(&got, pixels + 64, 4);
    CHECK_EQ(got, 0xdeadbeefu);   // invalidated after the fence: the CPU sees the GPU's write
    CHECK_EQ(pixels[0], 0x11);    // and the rest is what the CPU wrote
    // a submission that only reads it: cleaned, not invalidated
    const auto before = fakena::counts();
    CHECK_EQ(run(r, *ib, memWrite(ib->gpuAddress() + 2048, {1}), {{bo.get(), false}}, &fence), 0);
    CHECK_EQ(r.gpu->wait(0, fence, 1000000000), 0);
    CHECK_EQ(fakena::counts().cleans, before.cleans + 1);
    CHECK_EQ(fakena::counts().invalidates, before.invalidates);
    // no such surface
    auto none = r.gpu->surfaceBo(999, &again, &e);
    CHECK(none == nullptr && e == ENOENT);
    bo.reset();
    CHECK_EQ(fakena::surfaceRefs(id), 0);   // released with its buffer
}

// (redfin xnu 1314) nami.gpu.surf_coh = 1: a surface import is kernel-coherent. The transport sends the BO list with
// the kernel-coherent flag and does no dc civac of its own for it (no clean before, no invalidate after the fence); a
// CPU access (cpuAccess) is an IOSurfaceLock, whose kernel invalidates what the job wrote. HM_KCOH=0: as before.
TEST(transport_kernel_coherent_surface_leaves_maintenance_to_the_kernel) {
    fakena::setKernelCoherent(true);
    struct Back { ~Back() { fakena::setKernelCoherent(false); } } back;
    Rig r;
    const uint32_t id = 78, rowBytes = 256, w = 64, h = 16;
    uint8_t* pixels = fakena::addSurface(id, w, h, rowBytes, 0x42475241);
    memset(pixels, 0x22, rowBytes * h);
    SurfaceInfo info;
    int e = 0;
    auto bo = r.gpu->surfaceBo(id, &info, &e);
    CHECK(bo != nullptr);
    if (bo == nullptr) return;
    auto ib = r.gpu->newBo(4096, 0, &e);
    const auto c0 = fakena::counts();
    uint32_t fence = 0;
    CHECK_EQ(run(r, *ib, memWrite(bo->gpuAddress() + 64, {0xfeedf00d}), {{bo.get(), true}}, &fence), 0);
    CHECK_EQ(fakena::counts().kcohSubmits, c0.kcohSubmits + 1);
    CHECK_EQ(fakena::counts().cleans, c0.cleans);               // not ours
    CHECK_EQ(fakena::counts().kernelCleans, c0.kernelCleans + 1);
    CHECK(fakena::gpuViewOfImport(pixels, 4)[0] == 0x22);
    CHECK_EQ(r.gpu->wait(0, fence, 1000000000), 0);
    CHECK_EQ(fakena::counts().invalidates, c0.invalidates);     // no invalidate after the fence
    uint32_t got = 0;
    memcpy(&got, pixels + 64, 4);
    CHECK_EQ(got, 0x22222222u);                                 // not yet: nobody locked it
    r.gpu->cpuAccess(0, id);
    CHECK_EQ(fakena::counts().kernelInvalidates, c0.kernelInvalidates + 1);
    memcpy(&got, pixels + 64, 4);
    CHECK_EQ(got, 0xfeedf00du);                                 // the kernel's invalidate at the lock
    r.gpu->cpuAccess(0, id);                                    // nothing pending: no second lock work
    CHECK_EQ(fakena::counts().kernelInvalidates, c0.kernelInvalidates + 1);
    CHECK_EQ(fakena::counts().invalidates, c0.invalidates);
}

// (redfin xnu 1316) HM_VA_ALIGN (default): >= 2 MiB BOs at 2 MiB-aligned GPU addresses, >= 64 KiB at 64 KiB
TEST(transport_big_bos_get_aligned_gpu_addresses) {
    Rig r;
    int e = 0;
    auto small = r.gpu->newBo(4096, 0, &e);
    auto mid = r.gpu->newBo(96 << 10, 0, &e);
    auto big = r.gpu->newBo(3 << 20, 0, &e);
    CHECK(small != nullptr && mid != nullptr && big != nullptr);
    if (small == nullptr || mid == nullptr || big == nullptr) return;
    CHECK_EQ(mid->gpuAddress() & 0xffffull, 0ull);
    CHECK_EQ(big->gpuAddress() & 0x1fffffull, 0ull);
    auto small2 = r.gpu->newBo(4096, 0, &e);   // the gap in front of an aligned one is used
    CHECK(small2 != nullptr && small2->gpuAddress() < big->gpuAddress());
}

TEST(transport_userptr_is_an_import) {
    Rig r;
    alignas(16384) static uint8_t mine[16384];
    nativeadreno::UserMemory u{uint64_t(uintptr_t(mine)), sizeof(mine), 0, 0};
    CHECK_EQ(r.gpu->transport().call(nativeadreno::kUserMemory, &u, sizeof(u)), 0);
    CHECK(u.handle != 0);
    MsmGemInfo i{u.handle, kInfoGetIova, 0, 0, 0};
    CHECK_EQ(r.gpu->transport().call(kGemInfo, &i, sizeof(i)), 0);
    CHECK(i.value >= fakena::windowStart());
    CHECK(r.gpu->transport().map(u.handle, sizeof(mine)) == mine);
    nativeadreno::UserMemory odd{uint64_t(uintptr_t(mine)) + 8, 4096, 0, 0};
    CHECK_EQ(r.gpu->transport().call(nativeadreno::kUserMemory, &odd, sizeof(odd)), EINVAL);   // not page aligned
    DrmGemClose c{u.handle, 0};
    CHECK_EQ(r.gpu->transport().call(kGemClose, &c, sizeof(c)), 0);
    CHECK_EQ(r.gpu->transport().call(kGemClose, &c, sizeof(c)), ENOENT);
}

TEST(transport_unknown_request_is_enosys) {
    Rig r;
    uint32_t junk[4] = {};
    CHECK_EQ(r.gpu->transport().call(0x7f, junk, sizeof(junk)), ENOSYS);   // hakios's "show": not ours
    CHECK_EQ(r.gpu->transport().call(0x48, junk, sizeof(junk)), ENOSYS);   // MSM_GEM_MADVISE
    CHECK_EQ(r.gpu->transport().call(kGemNew, junk, 3), EINVAL);            // a known request with the wrong size
}

// upstream's own objects, end to end: a blit and a fill through CommandQueue on the transport
TEST(transport_runs_the_cores_blits) {
    Rig r;
    std::string why;
    auto queue = CommandQueue::make(*r.gpu, &why);
    CHECK(queue != nullptr);
    auto a = newBuffer(*r.gpu, 65536, &why);
    auto b = newBuffer(*r.gpu, 65536, &why);
    for (uint32_t i = 0; i < 16384; i++) static_cast<uint32_t*>(a->contents())[i] = 0x10000000 + i;
    auto cb = queue->commandBuffer();
    CHECK(cb->fill(*b, 0, 65536, 0xee));
    CHECK(cb->copy(*a, 4096, *b, 8192, 20000));
    cb->commit();
    cb->waitUntilCompleted();
    CHECK(cb->status() == CommandBuffer::kCompleted);
    if (cb->status() != CommandBuffer::kCompleted) std::printf("       %s | %s\n", cb->error().c_str(), r.fake->stats().lastFault.c_str());
    const auto* got = static_cast<const uint8_t*>(b->contents());
    CHECK(got[0] == 0xee && got[8191] == 0xee && got[8192 + 20000] == 0xee);
    CHECK(memcmp(got + 8192, static_cast<const uint8_t*>(a->contents()) + 4096, 20000) == 0);
    CHECK_EQ(r.fake->stats().faults, 0u);
}

// (ws-hm-int6) HM_FLUSH_AFTER=lazy: a display-size surface (HM_FLUSH_AFTER_SURF) the GPU wrote is not invalidated at
// the fence -- the CPU still sees what it cached -- but at the CPU's access (kHakiosCpuAccess by buffer or by surface,
// as Texture::read / replace / the XR write-back and hakios_metal_surface_cpu_access ask it) or at the buffer's close
// (a CPU write's dc civac before the next submission also clears it; the fake models a clean as a copy, so that is
// not asked here); any other surface is invalidated at the fence as before. Unset
// (always, the default): every one at the fence.
// (DSP-05) Without HM_GATE_FLAG_SURF, the gate matches the system display canvas size (both 360 pt 1080x2340 and
// 375 pt 1125x2436), falls back to 1125x2436 when the query fails, and honours HM_GATE_FLAG_SURF as an override.
TEST(transport_gate_flag_follows_system_display_size_without_env) {
    static uint32_t fakeW = 0, fakeH = 0;
    static bool fakeOk = true;
    auto hook = [](uint32_t* w, uint32_t* h) -> bool {
        if (!fakeOk) return false;
        *w = fakeW;
        *h = fakeH;
        return true;
    };
    setenv("HM_GATE_FLAG", "1", 1);
    unsetenv("HM_GATE_FLAG_SURF");
    nativeadreno::gDisplaySizeHook = hook;
    struct Back {
        ~Back() {
            nativeadreno::gDisplaySizeHook = nullptr;
            unsetenv("HM_GATE_FLAG");
            unsetenv("HM_GATE_FLAG_SURF");
            fakena::setSubmitFlagsAccepted(false);
        }
    } back;
    fakena::setSubmitFlagsAccepted(true);

    // 1) 360 pt native (1080x2340) without env
    fakeOk = true;
    fakeW = 1080;
    fakeH = 2340;
    {
        Rig r;
        fakena::addSurface(181, 1080, 2340, 4352, 0x42475241);
        fakena::addSurface(182, 1125, 2436, 4608, 0x42475241);
        SurfaceInfo info;
        int e = 0;
        auto s360 = r.gpu->surfaceBo(181, &info, &e);
        auto s375 = r.gpu->surfaceBo(182, &info, &e);
        auto ib = r.gpu->newBo(4096, 0, &e);
        CHECK(s360 != nullptr && s375 != nullptr && ib != nullptr);
        if (s360 && s375 && ib) {
            uint32_t fence = 0;
            CHECK_EQ(run(r, *ib, memWrite(s360->gpuAddress() + 64, {1}), {{s360.get(), true}}, &fence), 0);
            CHECK_EQ(r.gpu->wait(0, fence, 1000000000), 0);
            CHECK_EQ(fakena::counts().lastSubmitFlags, 1u | (181u << 8));
            CHECK_EQ(run(r, *ib, memWrite(s375->gpuAddress() + 64, {2}), {{s375.get(), true}}, &fence), 0);
            CHECK_EQ(r.gpu->wait(0, fence, 1000000000), 0);
            CHECK_EQ(fakena::counts().lastSubmitFlags, 0u);
            // env overrides system display size
            setenv("HM_GATE_FLAG_SURF", "1125x2436", 1);
            CHECK_EQ(run(r, *ib, memWrite(s375->gpuAddress() + 64, {3}), {{s375.get(), true}}, &fence), 0);
            CHECK_EQ(r.gpu->wait(0, fence, 1000000000), 0);
            CHECK_EQ(fakena::counts().lastSubmitFlags, 1u | (182u << 8));
            unsetenv("HM_GATE_FLAG_SURF");
        }
    }

    // 2) 375 pt DS (1125x2436) without env
    fakeOk = true;
    fakeW = 1125;
    fakeH = 2436;
    {
        Rig r;
        fakena::addSurface(181, 1080, 2340, 4352, 0x42475241);
        fakena::addSurface(182, 1125, 2436, 4608, 0x42475241);
        SurfaceInfo info;
        int e = 0;
        auto s360 = r.gpu->surfaceBo(181, &info, &e);
        auto s375 = r.gpu->surfaceBo(182, &info, &e);
        auto ib = r.gpu->newBo(4096, 0, &e);
        CHECK(s360 != nullptr && s375 != nullptr && ib != nullptr);
        if (s360 && s375 && ib) {
            uint32_t fence = 0;
            CHECK_EQ(run(r, *ib, memWrite(s375->gpuAddress() + 64, {4}), {{s375.get(), true}}, &fence), 0);
            CHECK_EQ(r.gpu->wait(0, fence, 1000000000), 0);
            CHECK_EQ(fakena::counts().lastSubmitFlags, 1u | (182u << 8));
            CHECK_EQ(run(r, *ib, memWrite(s360->gpuAddress() + 64, {5}), {{s360.get(), true}}, &fence), 0);
            CHECK_EQ(r.gpu->wait(0, fence, 1000000000), 0);
            CHECK_EQ(fakena::counts().lastSubmitFlags, 0u);
        }
    }

    // 3) query failure falls back to 1125x2436
    fakeOk = false;
    {
        Rig r;
        fakena::addSurface(182, 1125, 2436, 4608, 0x42475241);
        SurfaceInfo info;
        int e = 0;
        auto s375 = r.gpu->surfaceBo(182, &info, &e);
        auto ib = r.gpu->newBo(4096, 0, &e);
        CHECK(s375 != nullptr && ib != nullptr);
        if (s375 && ib) {
            uint32_t fence = 0;
            CHECK_EQ(run(r, *ib, memWrite(s375->gpuAddress() + 64, {6}), {{s375.get(), true}}, &fence), 0);
            CHECK_EQ(r.gpu->wait(0, fence, 1000000000), 0);
            CHECK_EQ(fakena::counts().lastSubmitFlags, 1u | (182u << 8));
        }
    }
}

TEST(transport_flush_after_lazy_leaves_the_display_surfaces_invalidate_for_the_cpu) {
    setenv("HM_FLUSH_AFTER_SURF", "64x16", 1);
    struct Back { ~Back() { unsetenv("HM_FLUSH_AFTER"); unsetenv("HM_FLUSH_AFTER_SURF"); } } back;
    Rig r;
    uint8_t* disp = fakena::addSurface(91, 64, 16, 256, 0x42475241);
    uint8_t* other = fakena::addSurface(92, 32, 16, 128, 0x42475241);
    memset(disp, 0x11, 256 * 16);
    memset(other, 0x22, 128 * 16);
    fakena::setSurfaceSeed(91, 5);   // no CPU writer: one clean, at the first submission
    fakena::setSurfaceSeed(92, 5);
    SurfaceInfo info;
    int e = 0;
    auto d = r.gpu->surfaceBo(91, &info, &e);
    auto o = r.gpu->surfaceBo(92, &info, &e);
    auto ib = r.gpu->newBo(4096, 0, &e);
    CHECK(d != nullptr && o != nullptr && ib != nullptr);
    if (d == nullptr || o == nullptr || ib == nullptr) return;
    uint32_t fence = 0;
    auto word = [](const uint8_t* p) { uint32_t v = 0; memcpy(&v, p, 4); return v; };
    // always (unset): both invalidated at the fence
    CHECK_EQ(run(r, *ib, memWrite(d->gpuAddress() + 64, {0xa1}), {{d.get(), true}}, &fence), 0);
    CHECK_EQ(r.gpu->wait(0, fence, 1000000000), 0);
    CHECK_EQ(word(disp + 64), 0xa1u);
    // lazy
    setenv("HM_FLUSH_AFTER", "lazy", 1);
    auto c0 = fakena::counts();
    CHECK_EQ(run(r, *ib, memWrite(d->gpuAddress() + 128, {0xb2}), {{d.get(), true}}, &fence), 0);
    CHECK_EQ(r.gpu->wait(0, fence, 1000000000), 0);   // (one command buffer, ib, rewritten by the next run)
    CHECK_EQ(fakena::counts().invalidates, c0.invalidates);
    CHECK_EQ(run(r, *ib, memWrite(o->gpuAddress() + 64, {0xc3}), {{o.get(), true}}, &fence), 0);
    CHECK_EQ(r.gpu->wait(0, fence, 1000000000), 0);
    CHECK_EQ(fakena::counts().invalidates, c0.invalidates + 1);   // the other surface's alone
    CHECK_EQ(word(other + 64), 0xc3u);
    CHECK(word(disp + 128) != 0xb2u);   // the display surface's CPU view: not invalidated yet
    // on demand, by buffer
    CHECK_EQ(r.gpu->cpuAccess(d->handle(), 0), 0);
    CHECK_EQ(fakena::counts().invalidates, c0.invalidates + 2);
    CHECK_EQ(word(disp + 128), 0xb2u);
    CHECK_EQ(r.gpu->cpuAccess(d->handle(), 0), 0);                // nothing pending: nothing done
    CHECK_EQ(fakena::counts().invalidates, c0.invalidates + 2);
    // on demand, by surface id (hakios_metal_surface_cpu_access)
    CHECK_EQ(run(r, *ib, memWrite(d->gpuAddress() + 192, {0xd4}), {{d.get(), true}}, &fence), 0);
    CHECK_EQ(r.gpu->wait(0, fence, 1000000000), 0);
    CHECK(word(disp + 192) != 0xd4u);
    CHECK_EQ(r.gpu->cpuAccess(0, 91), 0);
    CHECK_EQ(word(disp + 192), 0xd4u);
    CHECK_EQ(r.gpu->cpuAccess(0, 4242), ENOENT);
    // pending at the buffer's close: done then
    CHECK_EQ(run(r, *ib, memWrite(d->gpuAddress() + 320, {0xf6}), {{d.get(), true}}, &fence), 0);
    CHECK_EQ(r.gpu->wait(0, fence, 1000000000), 0);
    CHECK(word(disp + 320) != 0xf6u);
    d.reset();
    CHECK_EQ(word(disp + 320), 0xf6u);
    o.reset();
}

// (ws-hm-csdiff) HM_RD_DUMP: off by default (no file, no trigger); on, the trigger arms N submissions and each becomes a
// Mesa .rd file: RD_CMD, RD_GPU_ID, the named BOs (GPUADDR + contents), the IB's CMDSTREAM_ADDR
namespace {
std::vector<std::pair<uint32_t, std::vector<uint8_t>>> readRd(const std::string& path) {
    std::vector<std::pair<uint32_t, std::vector<uint8_t>>> out;
    FILE* f = fopen(path.c_str(), "rb");
    if (f == nullptr) return out;
    uint32_t h[2];
    while (fread(h, 4, 2, f) == 2) {
        std::vector<uint8_t> d(h[1]);
        if (h[1] != 0 && fread(d.data(), 1, h[1], f) != h[1]) break;
        out.emplace_back(h[0], std::move(d));
    }
    fclose(f);
    return out;
}
std::string rdDir() {
    char t[] = "/tmp/hm-rd-XXXXXX";
    const char* d = mkdtemp(t);
    return d != nullptr ? d : "";
}
}  // namespace

TEST(transport_rd_dump_is_off_by_default) {
    unsetenv("HM_RD_DUMP");
    Rig r;
    int e = 0;
    auto ib = r.gpu->newBo(4096, 0, &e);
    auto dst = r.gpu->newBo(4096, 0, &e);
    uint32_t fence = 0;
    CHECK_EQ(run(r, *ib, memWrite(dst->gpuAddress(), {1}), {{dst.get(), true}}, &fence), 0);
    CHECK_EQ(r.gpu->wait(0, fence, 1000000000), 0);
}

TEST(transport_rd_dump_trigger_writes_rd_files) {
    const std::string dir = rdDir();
    CHECK(!dir.empty());
    setenv("HM_RD_DUMP", dir.c_str(), 1);
    setenv("HM_RD_DUMP_START", "0", 1);
    {
        Rig r;
        int e = 0;
        auto ib = r.gpu->newBo(4096, 0, &e);
        auto dst = r.gpu->newBo(8192, 0, &e);
        uint32_t fence = 0;
        // not armed yet: nothing written, the trigger file made
        CHECK_EQ(run(r, *ib, memWrite(dst->gpuAddress(), {1}), {{dst.get(), true}}, &fence), 0);
        const std::string trig = dir + "/hm_" + program_invocation_short_name + "_" + std::to_string(getpid()) + ".trigger";
        CHECK(access(trig.c_str(), W_OK) == 0);
        const std::string first = dir + "/hm_" + program_invocation_short_name + "_" + std::to_string(getpid()) + "_submit00000.rd";
        CHECK(access(first.c_str(), F_OK) != 0);
        // armed for 1: the next submission dumped, the one after not
        FILE* t = fopen(trig.c_str(), "w");
        CHECK(t != nullptr);
        fputs("1\n", t);
        fclose(t);
        CHECK_EQ(run(r, *ib, memWrite(dst->gpuAddress() + 8, {0xcafe0001, 0xcafe0002}), {{dst.get(), true}}, &fence), 0);
        CHECK_EQ(run(r, *ib, memWrite(dst->gpuAddress(), {3}), {{dst.get(), true}}, &fence), 0);
        CHECK_EQ(r.gpu->wait(0, fence, 1000000000), 0);
        const std::string second = dir + "/hm_" + program_invocation_short_name + "_" + std::to_string(getpid()) + "_submit00001.rd";
        CHECK(access(second.c_str(), F_OK) != 0);
        auto s = readRd(first);
        CHECK(s.size() >= 5);
        if (s.size() >= 5) {
            CHECK_EQ(s[0].first, 2u);   // RD_CMD
            CHECK_EQ(s[1].first, 13u);  // RD_GPU_ID
            uint32_t id = 0;
            memcpy(&id, s[1].second.data(), 4);
            const uint32_t c = r.gpu->chipId();
            CHECK_EQ(id, ((c >> 24) & 0xff) * 100 + ((c >> 16) & 0xff) * 10 + ((c >> 8) & 0xff));
            // the IB's BO and dst: GPUADDR then contents for each; the IB words are the stream that was sent
            bool sawIb = false, sawDst = false;
            for (size_t i = 2; i + 1 < s.size(); i++) {
                if (s[i].first != 3u || s[i + 1].first != 12u) continue;
                uint32_t a[3];
                memcpy(a, s[i].second.data(), 12);
                const uint64_t iova = a[0] | uint64_t(a[2]) << 32;
                if (iova == ib->gpuAddress()) {
                    sawIb = true;
                    auto w = memWrite(dst->gpuAddress() + 8, {0xcafe0001, 0xcafe0002});
                    CHECK(s[i + 1].second.size() == ib->size() && memcmp(s[i + 1].second.data(), w.data(), 4 * w.size()) == 0);
                }
                if (iova == dst->gpuAddress()) sawDst = a[1] == dst->size();
            }
            CHECK(sawIb && sawDst);
            CHECK_EQ(s.back().first, 6u);   // RD_CMDSTREAM_ADDR: the IB, 5 dwords
            uint32_t a[3];
            memcpy(a, s.back().second.data(), 12);
            CHECK_EQ(a[0] | uint64_t(a[2]) << 32, ib->gpuAddress());
            CHECK_EQ(a[1], 5u);
        }
    }
    unsetenv("HM_RD_DUMP");
    unsetenv("HM_RD_DUMP_START");
}

TEST(transport_userptr_readonly_skips_civac) {
    Rig r;
    alignas(16384) static uint8_t ro[16384];
    alignas(16384) static uint8_t rw[16384];
    static int roFlushes, rwFlushes;
    roFlushes = rwFlushes = 0;
    static void (*sPrev)(const void*, size_t, bool);
    sPrev = nativeadreno::gCacheHook;
    nativeadreno::gCacheHook = [](const void* addr, size_t len, bool before) {
        if (addr == ro) roFlushes++;
        if (addr == rw) rwFlushes++;
        if (sPrev) sPrev(addr, len, before);
    };
    int e1 = 0, e2 = 0;
    auto boRo = r.gpu->userMemoryBo(ro, sizeof(ro), nativeadreno::kUserMemoryReadOnly, &e1);
    auto boRw = r.gpu->userMemoryBo(rw, sizeof(rw), 0, &e2);
    CHECK_EQ(e1, 0);
    CHECK_EQ(e2, 0);
    CHECK(boRo != nullptr && boRw != nullptr);
    CHECK(boRo->cpu() == ro && boRw->cpu() == rw);
    auto ib = r.gpu->newBo(4096, 0, &e1);
    CHECK(ib != nullptr);
    uint32_t fence = 0;
    CHECK_EQ(run(r, *ib, memWrite(boRw->gpuAddress(), {0x12345678u}),
                 {BoUse{boRo.get(), false}, BoUse{boRw.get(), true}}, &fence), 0);
    CHECK_EQ(r.gpu->wait(0, fence, 1000), 0);
    CHECK_EQ(roFlushes, 0);      // GPU-25: read-only userptr skips per-submit & post-fence dc civac
    CHECK_EQ(rwFlushes, 2);      // writable userptr flushed before submit AND after write fence
    uint32_t got = 0;
    memcpy(&got, rw, sizeof(got));
    CHECK_EQ(got, 0x12345678u);
    nativeadreno::gCacheHook = sPrev;
}

// (GPU-48 B4) Concurrent waitFence(), cpuPrep(), and cpuAccess() must NOT return while another thread's
// unlocked post-fence dcacheFlush() is still in flight.
TEST(transport_wait_fence_and_cpu_access_wait_for_inflight_flush) {
    Rig r;
    const uint32_t id = 201, rowBytes = 256, w = 64, h = 16;
    uint8_t* pixels = fakena::addSurface(id, w, h, rowBytes, 0x42475241);
    memset(pixels, 0x11, rowBytes * h);
    SurfaceInfo info;
    int e = 0;
    auto bo = r.gpu->surfaceBo(id, &info, &e);
    auto ib = r.gpu->newBo(4096, 0, &e);
    CHECK(bo != nullptr && ib != nullptr);
    if (bo == nullptr || ib == nullptr) return;

    uint32_t fence = 0;
    CHECK_EQ(run(r, *ib, memWrite(bo->gpuAddress() + 64, {0xfeedb4b4u}), {{bo.get(), true}}, &fence), 0);

    static std::mutex m;
    static std::condition_variable cv;
    static bool entered = false;
    static bool release = false;
    static void (*prevHook)(const void*, size_t, bool) = nullptr;
    entered = false;
    release = false;
    prevHook = nativeadreno::gCacheHook;
    nativeadreno::gCacheHook = [](const void* addr, size_t len, bool before) {
        if (!before) {
            std::unique_lock<std::mutex> lk(m);
            entered = true;
            cv.notify_all();
            cv.wait(lk, [] { return release; });
        }
        if (prevHook) prevHook(addr, len, before);
    };
    struct Restore { ~Restore() { nativeadreno::gCacheHook = prevHook; } } restore;

    std::atomic<bool> t1Done{false}, t2Done{false}, t3Done{false}, t4Done{false};
    int rc1 = -1, rc2 = -1, rc3 = -1, rc4 = -1;
    uint32_t seen2 = 0, seen3 = 0, seen4 = 0;

    std::thread t1([&] {
        rc1 = r.gpu->wait(0, fence, 2000000000);
        t1Done.store(true, std::memory_order_release);
    });

    {
        std::unique_lock<std::mutex> lk(m);
        cv.wait(lk, [] { return entered; });
    }

    // t1 is now paused mid-dcacheFlush (writeFence already cleared, lock_ unlocked).
    // Launch concurrent waitFence, cpuPrep, and cpuAccess; none may return before t1 finishes flushing!
    std::thread t2([&] {
        rc2 = r.gpu->wait(0, fence, 2000000000);
        memcpy(&seen2, pixels + 64, 4);
        t2Done.store(true, std::memory_order_release);
    });
    std::thread t3([&] {
        rc3 = r.gpu->cpuPrep(*bo, 1, 2000000000);
        memcpy(&seen3, pixels + 64, 4);
        t3Done.store(true, std::memory_order_release);
    });
    std::thread t4([&] {
        rc4 = r.gpu->cpuAccess(bo->handle(), 0);
        memcpy(&seen4, pixels + 64, 4);
        t4Done.store(true, std::memory_order_release);
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    CHECK(!t1Done.load(std::memory_order_acquire));
    CHECK(!t2Done.load(std::memory_order_acquire));
    CHECK(!t3Done.load(std::memory_order_acquire));
    CHECK(!t4Done.load(std::memory_order_acquire));

    {
        std::lock_guard<std::mutex> lk(m);
        release = true;
    }
    cv.notify_all();

    t1.join();
    t2.join();
    t3.join();
    t4.join();
    CHECK_EQ(rc1, 0);
    CHECK_EQ(rc2, 0);
    CHECK_EQ(rc3, 0);
    CHECK_EQ(rc4, 0);
    CHECK_EQ(seen2, 0xfeedb4b4u);
    CHECK_EQ(seen3, 0xfeedb4b4u);
    CHECK_EQ(seen4, 0xfeedb4b4u);
    bo.reset();
}

// (GPU-48 B7a) A bo.kcoh==true IOSurface written by a non-kcoh submit (e.g. HM_SUBMIT_BOLIST=0) under
// HM_FLUSH_AFTER=lazy must still run userland dcacheFlush() on cpuAccess() and closeBo(), never skipping it.
TEST(transport_kcoh_non_kcoh_submit_still_invalidates) {
    fakena::setKernelCoherent(true);
    setenv("HM_SUBMIT_BOLIST", "0", 1);
    setenv("HM_FLUSH_AFTER", "lazy", 1);
    setenv("HM_FLUSH_AFTER_SURF", "64x16", 1);
    struct Back {
        ~Back() {
            unsetenv("HM_SUBMIT_BOLIST");
            unsetenv("HM_FLUSH_AFTER");
            unsetenv("HM_FLUSH_AFTER_SURF");
            fakena::setKernelCoherent(false);
        }
    } back;
    Rig r;
    const uint32_t id = 202, rowBytes = 256, w = 64, h = 16;
    uint8_t* pixels = fakena::addSurface(id, w, h, rowBytes, 0x42475241);
    memset(pixels, 0x22, rowBytes * h);
    fakena::setSurfaceSeed(id, 9);
    SurfaceInfo info;
    int e = 0;
    auto bo = r.gpu->surfaceBo(id, &info, &e);
    auto ib = r.gpu->newBo(4096, 0, &e);
    CHECK(bo != nullptr && ib != nullptr);
    if (bo == nullptr || ib == nullptr) return;
    auto word = [](const uint8_t* p) { uint32_t v = 0; memcpy(&v, p, 4); return v; };

    const auto c0 = fakena::counts();
    uint32_t fence = 0;
    CHECK_EQ(run(r, *ib, memWrite(bo->gpuAddress() + 64, {0xfeedb7a1u}), {{bo.get(), true}}, &fence), 0);
    CHECK_EQ(fakena::counts().kcohSubmits, c0.kcohSubmits);    // non-kcoh submit (HM_SUBMIT_BOLIST=0)
    CHECK_EQ(r.gpu->wait(0, fence, 1000000000), 0);
    CHECK_EQ(fakena::counts().invalidates, c0.invalidates);    // deferred by HM_FLUSH_AFTER=lazy
    CHECK(word(pixels + 64) != 0xfeedb7a1u);

    // cpuAccess must run userland dcacheFlush even though BoMap marked bo.kcoh=true!
    CHECK_EQ(r.gpu->cpuAccess(bo->handle(), 0), 0);
    CHECK_EQ(fakena::counts().invalidates, c0.invalidates + 1);
    CHECK_EQ(fakena::counts().kernelInvalidates, c0.kernelInvalidates);
    CHECK_EQ(word(pixels + 64), 0xfeedb7a1u);

    // Second non-kcoh write deferred, then closed without cpuAccess: closeBo must run userland dcacheFlush!
    CHECK_EQ(run(r, *ib, memWrite(bo->gpuAddress() + 128, {0xfeedb7a2u}), {{bo.get(), true}}, &fence), 0);
    CHECK_EQ(r.gpu->wait(0, fence, 1000000000), 0);
    CHECK(word(pixels + 128) != 0xfeedb7a2u);
    bo.reset();
    CHECK_EQ(fakena::counts().invalidates, c0.invalidates + 2);
    CHECK_EQ(word(pixels + 128), 0xfeedb7a2u);
}

// (GPU-48 B7b) Under nami.gpu.surf_coh=1, sweet_surface_coh_lock skips invalidating while a GPU job is still
// running and returns 0. cpuAccess() must wait for the BO's kcoh write fence BEFORE IOSurfaceLock.
TEST(transport_kcoh_cpu_access_waits_for_running_job_under_mode1) {
    fakena::setKernelCoherent(true);
    fakena::setKcohLockSkipsWhileBusy(true);
    struct Back {
        ~Back() {
            fakena::setKcohLockSkipsWhileBusy(false);
            fakena::setKernelCoherent(false);
        }
    } back;
    Rig r;
    const uint32_t id = 203, rowBytes = 256, w = 64, h = 16;
    uint8_t* pixels = fakena::addSurface(id, w, h, rowBytes, 0x42475241);
    memset(pixels, 0x33, rowBytes * h);
    SurfaceInfo info;
    int e = 0;
    auto bo = r.gpu->surfaceBo(id, &info, &e);
    auto ib = r.gpu->newBo(4096, 0, &e);
    CHECK(bo != nullptr && ib != nullptr);
    if (bo == nullptr || ib == nullptr) return;

    const auto c0 = fakena::counts();
    r.fake->pause();
    uint32_t fence = 0;
    CHECK_EQ(run(r, *ib, memWrite(bo->gpuAddress() + 64, {0xfeedb7b7u}), {{bo.get(), true}}, &fence), 0);
    CHECK_EQ(fakena::counts().kcohSubmits, c0.kcohSubmits + 1);

    // Resume the GPU after 25 ms while cpuAccess() is already called without a prior waitFence().
    std::thread resumer([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
        r.fake->resume();
    });
    CHECK_EQ(r.gpu->cpuAccess(0, id), 0);
    resumer.join();

    CHECK_EQ(fakena::counts().kernelInvalidates, c0.kernelInvalidates + 1);
    uint32_t got = 0;
    memcpy(&got, pixels + 64, 4);
    CHECK_EQ(got, 0xfeedb7b7u);
    bo.reset();
}

// (GPU-48 B5/B6) Verify BoMap permissions (RO=1 vs RW=3) and rejection of 64-bit IOVA+bytes wraparound in Submit.
TEST(transport_b5_b6_abi_permissions_and_wraparound) {
    Rig r;
    alignas(16384) static uint8_t ro[16384];
    alignas(16384) static uint8_t rw[16384];
    int e = 0;
    auto boRo = r.gpu->userMemoryBo(ro, sizeof(ro), nativeadreno::kUserMemoryReadOnly, &e);
    CHECK_EQ(e, 0);
    CHECK(boRo != nullptr);
    CHECK_EQ(fakena::counts().lastMapPermissions, 1u);   // B6: RO userptr mapped with permissions=1 (RO)
    auto boRw = r.gpu->userMemoryBo(rw, sizeof(rw), 0, &e);
    CHECK_EQ(e, 0);
    CHECK(boRw != nullptr);
    CHECK_EQ(fakena::counts().lastMapPermissions, 3u);   // B6: writable userptr mapped with permissions=3 (RW)

    // Direct ABI check against fake NativeAdreno service for B5 64-bit IOVA wraparound:
    auto fake2 = std::make_unique<FakeGpu>(*FakeGpu::defaultChip(), true);
    fakena::install(fake2.get());
    io_service_t svc = IOServiceGetMatchingService(0, IOServiceMatching("IOAcceleratorES"));
    CHECK(svc != 0);
    io_connect_t conn = 0;
    CHECK_EQ(IOServiceOpen(svc, 0, 0x4147, &conn), KERN_SUCCESS);
    NativeAdrenoAbiSubmit sub{};
    sub.buffer_count = 1;
    sub.buffers[0].handle = 1;
    sub.buffers[0].iova = UINT64_MAX - 7ull;   // iova >= kWinBase, iova + 16 wraps to 8 <= kWinBase + kWinSize!
    sub.buffers[0].bytes = 16;
    NativeAdrenoAbiSubmitReply rep{};
    size_t rsz = sizeof(rep);
    CHECK_EQ(IOConnectCallStructMethod(conn, NativeAdrenoMethodSubmit, &sub, sizeof(sub), &rep, &rsz), kIOReturnBadArgument);
    IOServiceClose(conn);
    fakena::uninstall(fake2.get());
}

// (GPU-51 Perf #9) Verify BoAllocMap + WaitFence inline fault status (0 GetStatus calls on normal CB completions)
// AND clean backward-compatible fallback when talking to an older kernel without those capability bits.
TEST(transport_gpu51_fast_abi_and_fallback) {
    // 1. Fast ABI (default): BoAllocMap skips BoMap/BoCpuMap; WaitFence inline status skips GetStatus on completions.
    {
        Rig r;
        std::string why;
        auto q = CommandQueue::make(*r.gpu, &why);
        CHECK(q != nullptr);
        auto a = newBuffer(*r.gpu, 4096, &why);
        auto b = newBuffer(*r.gpu, 4096, &why);
        CHECK(a != nullptr && b != nullptr);
        memset(a->contents(), 0x42, 4096);

        // First CB queries faultsAtCommit once; subsequent CBs must add 0 GetStatus calls!
        auto cb1 = q->commandBuffer();
        CHECK(cb1->copy(*a, 0, *b, 0, 4096));
        cb1->commit();
        cb1->waitUntilCompleted();
        CHECK(cb1->status() == CommandBuffer::kCompleted);

        const uint32_t stAfter1 = fakena::counts().statusCalls;
        for (int i = 0; i < 4; i++) {
            auto cb = q->commandBuffer();
            CHECK(cb->copy(*a, 0, *b, 0, 4096));
            cb->commit();
            cb->waitUntilCompleted();
            CHECK(cb->status() == CommandBuffer::kCompleted);
        }
        CHECK_EQ(fakena::counts().statusCalls, stAfter1);   // 0 per-CB GetStatus calls!
        CHECK_EQ(fakena::counts().maps, 0u);
        CHECK_EQ(fakena::counts().cpuMaps, 0u);
        CHECK(fakena::counts().allocMaps >= 2u);
    }

    // 2. Old-kernel fallback (setFastAbi(false)): falls back to BoAlloc + BoMap + BoCpuMap and per-CB GetStatus.
    {
        fakena::setFastAbi(false);
        struct Restore { ~Restore() { fakena::setFastAbi(true); } } restore;
        Rig r;
        int e = 0;
        auto bo = r.gpu->newBo(4096, 0, &e);
        CHECK_EQ(e, 0);
        CHECK(bo != nullptr && bo->cpu() != nullptr);
        const auto c = fakena::counts();
        CHECK_EQ(c.allocMaps, 0u);
        CHECK_EQ(c.allocs, 1u);
        CHECK_EQ(c.maps, 1u);
        CHECK_EQ(c.cpuMaps, 1u);
        uint64_t faults = 99;
        bool hasFaults = true;
        auto ib = r.gpu->newBo(4096, 0, &e);
        uint32_t fence = 0;
        CHECK_EQ(run(r, *ib, memWrite(bo->gpuAddress(), {0x12345678u}), {{bo.get(), true}}, &fence), 0);
        CHECK_EQ(r.gpu->wait(0, fence, 1000000000ll, &faults, &hasFaults), 0);
        CHECK(!hasFaults);
    }
}

// (GPU-54 Step 1) Verify 4-ring per-queue priority ABI (kParamPriorities == 4, CreateQueue with initial priority,
// dynamic setQueuePriority / CommandQueue::setPriority on Submit flags, CloseQueue, invalid priority rejection,
// AND backward-compatible fallback on older kernels without NativeAdrenoParamsQueuePriority).
TEST(transport_gpu54_queue_priority_abi_and_fallback) {
    // 1. New kernel advertising NativeAdrenoParamsQueuePriority:
    {
        Rig r;
        uint64_t prios = 0;
        CHECK_EQ(r.gpu->param(kParamPriorities, &prios), 0);
        CHECK_EQ(prios, uint64_t(NativeAdrenoMaxRings));

        int e = 0;
        auto ib = r.gpu->newBo(4096, 0, &e);
        auto dst = r.gpu->newBo(4096, 0, &e);
        CHECK(ib != nullptr && dst != nullptr);
        auto w = memWrite(dst->gpuAddress(), {0x54010001u});
        memcpy(ib->cpu(), w.data(), 4 * w.size());

        // Create queues at High (1), Normal (2), and Low (3) priorities:
        uint32_t qHi = 0, qNorm = 0, qLo = 0;
        CHECK_EQ(r.gpu->newQueue(NativeAdrenoPriorityHigh, &qHi), 0);
        CHECK_EQ(fakena::counts().lastCreateQueuePriority, uint32_t(NativeAdrenoPriorityHigh));
        CHECK_EQ(r.gpu->newQueue(NativeAdrenoPriorityNormal, &qNorm), 0);
        CHECK_EQ(fakena::counts().lastCreateQueuePriority, uint32_t(NativeAdrenoPriorityNormal));
        CHECK_EQ(r.gpu->newQueue(NativeAdrenoPriorityLow, &qLo), 0);
        CHECK_EQ(fakena::counts().lastCreateQueuePriority, uint32_t(NativeAdrenoPriorityLow));
        CHECK(qHi != qNorm && qNorm != qLo && qHi != qLo);

        uint32_t fence = 0;
        CHECK_EQ(r.gpu->submit(qHi, *ib, 0, uint32_t(w.size()), {{dst.get(), true}}, &fence), 0);
        CHECK_EQ(r.gpu->wait(qHi, fence, 1000000000), 0);
        CHECK_EQ(fakena::counts().lastSubmitPriority, uint32_t(NativeAdrenoPriorityHigh));
        CHECK_EQ((fakena::counts().lastSubmitFlags & NativeAdrenoAbiSubmitPriorityMask) >> NativeAdrenoAbiSubmitPriorityShift,
                 uint32_t(NativeAdrenoPriorityHigh));
        CHECK(fakena::counts().lastSubmitQueue != 0ull);

        CHECK_EQ(r.gpu->submit(qLo, *ib, 0, uint32_t(w.size()), {{dst.get(), true}}, &fence), 0);
        CHECK_EQ(r.gpu->wait(qLo, fence, 1000000000), 0);
        CHECK_EQ(fakena::counts().lastSubmitPriority, uint32_t(NativeAdrenoPriorityLow));

        // Dynamic priority change on an existing queue (like RenderBox setGPUPriority:):
        r.gpu->setQueuePriority(qNorm, NativeAdrenoPriorityHigh);
        CHECK_EQ(r.gpu->submit(qNorm, *ib, 0, uint32_t(w.size()), {{dst.get(), true}}, &fence), 0);
        CHECK_EQ(r.gpu->wait(qNorm, fence, 1000000000), 0);
        CHECK_EQ(fakena::counts().lastSubmitPriority, uint32_t(NativeAdrenoPriorityHigh));
        r.gpu->setQueuePriority(qNorm, NativeAdrenoPriorityLow);
        CHECK_EQ(r.gpu->submit(qNorm, *ib, 0, uint32_t(w.size()), {{dst.get(), true}}, &fence), 0);
        CHECK_EQ(r.gpu->wait(qNorm, fence, 1000000000), 0);
        CHECK_EQ(fakena::counts().lastSubmitPriority, uint32_t(NativeAdrenoPriorityLow));

        // CommandQueue::setPriority flows through to kernel Submit:
        std::string why;
        auto cq = CommandQueue::make(*r.gpu, &why);
        CHECK(cq != nullptr);
        cq->setPriority(NativeAdrenoPriorityLow);
        CHECK_EQ(cq->priority(), uint32_t(NativeAdrenoPriorityLow));
        auto a = newBuffer(*r.gpu, 4096, &why);
        auto b = newBuffer(*r.gpu, 4096, &why);
        auto cb = cq->commandBuffer();
        CHECK(cb->copy(*a, 0, *b, 0, 4096));
        cb->commit();
        cb->waitUntilCompleted();
        CHECK(cb->status() == CommandBuffer::kCompleted);
        CHECK_EQ(fakena::counts().lastSubmitPriority, uint32_t(NativeAdrenoPriorityLow));

        const uint32_t closedBefore = fakena::counts().queuesClosed;
        r.gpu->closeQueue(qHi);
        r.gpu->closeQueue(qNorm);
        r.gpu->closeQueue(qLo);
        CHECK_EQ(fakena::counts().queuesClosed, closedBefore + 3u);
    }

    // 2. Old-kernel fallback (NativeAdrenoParamsQueuePriority absent):
    {
        fakena::setQueuePriorityAbi(false);
        struct Restore { ~Restore() { fakena::setQueuePriorityAbi(true); } } restore;
        Rig r;
        uint64_t prios = 0;
        CHECK_EQ(r.gpu->param(kParamPriorities, &prios), 0);
        CHECK_EQ(prios, 1ull);

        int e = 0;
        auto ib = r.gpu->newBo(4096, 0, &e);
        auto dst = r.gpu->newBo(4096, 0, &e);
        auto w = memWrite(dst->gpuAddress(), {0x54020002u});
        memcpy(ib->cpu(), w.data(), 4 * w.size());

        uint32_t q = 0;
        CHECK_EQ(r.gpu->newQueue(NativeAdrenoPriorityLow, &q), 0);
        r.gpu->setQueuePriority(q, NativeAdrenoPriorityHigh);
        uint32_t fence = 0;
        CHECK_EQ(r.gpu->submit(q, *ib, 0, uint32_t(w.size()), {{dst.get(), true}}, &fence), 0);
        CHECK_EQ(r.gpu->wait(q, fence, 1000000000), 0);
        CHECK_EQ(fakena::counts().lastSubmitQueue, 0ull);
        CHECK_EQ(fakena::counts().lastSubmitFlags & NativeAdrenoAbiSubmitPriorityMask, 0u);
        r.gpu->closeQueue(q);
    }
}

// (GPU-54 Step 1) Verify 4-ring fence bit encoding (bits 30..31 = ring 0..3, bits 0..29 = 30-bit seq),
// 30-bit wraparound (0x3ffffffe -> 1 without ever hitting 0 or 0xffffffff), and per-ring passedFence_[4]
// isolation (completing a fence on Ring 0 must NOT prematurely invalidate a BO written on Ring 3, and vice versa).
TEST(transport_gpu54_four_ring_fences_wrap_and_isolation) {
    fakena::setFenceRingTagging(true);
    struct Restore { ~Restore() { fakena::setFenceRingTagging(false); } } restore;
    Rig r;
    const uint32_t id = 254, rowBytes = 256, w = 64, h = 16;
    uint8_t* pixels = fakena::addSurface(id, w, h, rowBytes, 0x42475241);
    memset(pixels, 0x11, rowBytes * h);
    fakena::setSurfaceSeed(id, 1);
    SurfaceInfo info;
    int e = 0;
    auto surf = r.gpu->surfaceBo(id, &info, &e);
    auto ib = r.gpu->newBo(4096, 0, &e);
    auto scratch = r.gpu->newBo(4096, 0, &e);
    CHECK(surf != nullptr && ib != nullptr && scratch != nullptr);
    if (surf == nullptr || ib == nullptr || scratch == nullptr) return;

    uint32_t q0 = 0, q1 = 0, q2 = 0, q3 = 0;
    CHECK_EQ(r.gpu->newQueue(NativeAdrenoPriorityCompositor, &q0), 0);
    CHECK_EQ(r.gpu->newQueue(NativeAdrenoPriorityHigh, &q1), 0);
    CHECK_EQ(r.gpu->newQueue(NativeAdrenoPriorityNormal, &q2), 0);
    CHECK_EQ(r.gpu->newQueue(NativeAdrenoPriorityLow, &q3), 0);

    // 1. Submit one job per ring and verify ring bits 30..31 match 0, 1, 2, 3:
    auto w0 = memWrite(scratch->gpuAddress(), {0x100});
    memcpy(ib->cpu(), w0.data(), 4 * w0.size());
    uint32_t f0 = 0, f1 = 0, f2 = 0, f3 = 0;
    CHECK_EQ(r.gpu->submit(q0, *ib, 0, uint32_t(w0.size()), {}, &f0), 0);
    CHECK_EQ(r.gpu->submit(q1, *ib, 0, uint32_t(w0.size()), {}, &f1), 0);
    CHECK_EQ(r.gpu->submit(q2, *ib, 0, uint32_t(w0.size()), {}, &f2), 0);
    CHECK_EQ(r.gpu->submit(q3, *ib, 0, uint32_t(w0.size()), {}, &f3), 0);
    CHECK_EQ((f0 >> NativeAdrenoFenceRingShift) & 3u, 0u);
    CHECK_EQ((f1 >> NativeAdrenoFenceRingShift) & 3u, 1u);
    CHECK_EQ((f2 >> NativeAdrenoFenceRingShift) & 3u, 2u);
    CHECK_EQ((f3 >> NativeAdrenoFenceRingShift) & 3u, 3u);
    CHECK_EQ(r.gpu->wait(q0, f0, 1000000000), 0);
    CHECK_EQ(r.gpu->wait(q1, f1, 1000000000), 0);
    CHECK_EQ(r.gpu->wait(q2, f2, 1000000000), 0);
    CHECK_EQ(r.gpu->wait(q3, f3, 1000000000), 0);

    // 2. Cross-ring writeFence isolation: Ring 3 writes surf (f3_w), then Ring 0 submits a higher-seq job (f0_hi).
    // Waiting on Ring 0's fence MUST NOT clear or invalidate Ring 3's writeFence!
    const auto c0 = fakena::counts();
    auto wSurf = memWrite(surf->gpuAddress() + 64, {0x54333333u});
    memcpy(ib->cpu(), wSurf.data(), 4 * wSurf.size());
    uint32_t f3w = 0;
    CHECK_EQ(r.gpu->submit(q3, *ib, 0, uint32_t(wSurf.size()), {{surf.get(), true}}, &f3w), 0);
    CHECK_EQ((f3w >> NativeAdrenoFenceRingShift) & 3u, 3u);

    // Advance Ring 0 seq ahead of Ring 3 seq and wait on Ring 0 only:
    fakena::setRingSeq(0u, 100u);
    auto ib2 = r.gpu->newBo(4096, 0, &e);
    memcpy(ib2->cpu(), w0.data(), 4 * w0.size());
    uint32_t f0hi = 0;
    CHECK_EQ(r.gpu->submit(q0, *ib2, 0, uint32_t(w0.size()), {}, &f0hi), 0);
    CHECK_EQ(r.gpu->wait(q0, f0hi, 1000000000), 0);
    CHECK_EQ(fakena::counts().invalidates, c0.invalidates);   // Ring 3 writeFence NOT invalidated by Ring 0 wait!

    // Now wait on Ring 3's fence: surf is invalidated and CPU sees 0x54333333.
    CHECK_EQ(r.gpu->wait(q3, f3w, 1000000000), 0);
    CHECK_EQ(fakena::counts().invalidates, c0.invalidates + 1u);
    uint32_t got = 0;
    memcpy(&got, pixels + 64, 4);
    CHECK_EQ(got, 0x54333333u);

    // 3. 30-bit wraparound at 0x3ffffffe -> 1 on Ring 3 (verifies 0xffffffff sentinel is never emitted!):
    fakena::setRingSeq(3u, NativeAdrenoFenceSeqMask - 2u);   // 0x3ffffffd -> next is 0x3ffffffe, then wraps to 1
    uint32_t fWrap1 = 0, fWrap2 = 0;
    CHECK_EQ(r.gpu->submit(q3, *ib, 0, uint32_t(wSurf.size()), {{surf.get(), true}}, &fWrap1), 0);
    CHECK_EQ(fWrap1, (3u << NativeAdrenoFenceRingShift) | (NativeAdrenoFenceSeqMask - 1u));
    CHECK(fWrap1 != 0u && fWrap1 != 0xffffffffu);
    CHECK_EQ(r.gpu->wait(q3, fWrap1, 1000000000), 0);

    auto wSurf2 = memWrite(surf->gpuAddress() + 128, {0x54ffffffu});
    memcpy(ib->cpu(), wSurf2.data(), 4 * wSurf2.size());
    CHECK_EQ(r.gpu->submit(q3, *ib, 0, uint32_t(wSurf2.size()), {{surf.get(), true}}, &fWrap2), 0);
    CHECK_EQ(fWrap2, (3u << NativeAdrenoFenceRingShift) | 1u);   // wrapped cleanly past 0x3fffffff & 0!
    CHECK(fWrap2 != 0u && fWrap2 != 0xffffffffu);
    const auto c1 = fakena::counts();
    CHECK_EQ(r.gpu->wait(q3, fWrap2, 1000000000), 0);
    CHECK_EQ(fakena::counts().invalidates, c1.invalidates + 1u);   // wrap-safe fencePassed recognized fWrap2 > fWrap1!
    memcpy(&got, pixels + 128, 4);
    CHECK_EQ(got, 0x54ffffffu);

    r.gpu->closeQueue(q0);
    r.gpu->closeQueue(q1);
    r.gpu->closeQueue(q2);
    r.gpu->closeQueue(q3);
    surf.reset();
}

// (GPU-54 Step 1) Verify kcohWriteFence[4] tracks all 4 rings independently and cpuAccess() waits on
// running jobs across Ring 1/2/3 before calling IOSurfaceLock under nami.gpu.surf_coh=1.
TEST(transport_gpu54_kcoh_four_ring_cpu_access_waits_all_rings) {
    fakena::setKernelCoherent(true);
    fakena::setKcohLockSkipsWhileBusy(true);
    fakena::setFenceRingTagging(true);
    struct Restore {
        ~Restore() {
            fakena::setFenceRingTagging(false);
            fakena::setKcohLockSkipsWhileBusy(false);
            fakena::setKernelCoherent(false);
        }
    } restore;
    Rig r;
    const uint32_t id = 255, rowBytes = 256, w = 64, h = 16;
    uint8_t* pixels = fakena::addSurface(id, w, h, rowBytes, 0x42475241);
    memset(pixels, 0x44, rowBytes * h);
    SurfaceInfo info;
    int e = 0;
    auto surf = r.gpu->surfaceBo(id, &info, &e);
    auto ib1 = r.gpu->newBo(4096, 0, &e);
    auto ib2 = r.gpu->newBo(4096, 0, &e);
    CHECK(surf != nullptr && ib1 != nullptr && ib2 != nullptr);
    if (surf == nullptr || ib1 == nullptr || ib2 == nullptr) return;

    uint32_t q2 = 0, q3 = 0;
    CHECK_EQ(r.gpu->newQueue(NativeAdrenoPriorityNormal, &q2), 0);
    CHECK_EQ(r.gpu->newQueue(NativeAdrenoPriorityLow, &q3), 0);

    const auto c0 = fakena::counts();
    r.fake->pause();
    auto w2 = memWrite(surf->gpuAddress() + 64, {0x54222222u});
    auto w3 = memWrite(surf->gpuAddress() + 128, {0x54333333u});
    memcpy(ib1->cpu(), w2.data(), 4 * w2.size());
    memcpy(ib2->cpu(), w3.data(), 4 * w3.size());
    uint32_t f2 = 0, f3 = 0;
    CHECK_EQ(r.gpu->submit(q2, *ib1, 0, uint32_t(w2.size()), {{surf.get(), true}}, &f2), 0);
    CHECK_EQ(r.gpu->submit(q3, *ib2, 0, uint32_t(w3.size()), {{surf.get(), true}}, &f3), 0);
    CHECK_EQ((f2 >> NativeAdrenoFenceRingShift) & 3u, 2u);
    CHECK_EQ((f3 >> NativeAdrenoFenceRingShift) & 3u, 3u);

    std::thread resumer([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
        r.fake->resume();
    });
    CHECK_EQ(r.gpu->cpuAccess(0, id), 0);
    resumer.join();

    CHECK_EQ(fakena::counts().kernelInvalidates, c0.kernelInvalidates + 1u);
    uint32_t g2 = 0, g3 = 0;
    memcpy(&g2, pixels + 64, 4);
    memcpy(&g3, pixels + 128, 4);
    CHECK_EQ(g2, 0x54222222u);
    CHECK_EQ(g3, 0x54333333u);

    r.gpu->closeQueue(q2);
    r.gpu->closeQueue(q3);
    surf.reset();
}

// GPU-54 G1.4: cross-client shared event wait/signal ordering across GPU rings.
// Client A encodes signal on Ring 2 while paused; Client B encodes wait on Ring 1 (separate connection/process).
// Resuming Client A fires its Ring 2 fence -> signals shared event automatically -> unblocks Client B on Ring 1.
TEST(transport_gpu54_shared_event_cross_client_ring_order) {
    fakena::setFenceRingTagging(true);
    struct Restore {
        ~Restore() {
            fakena::setFenceRingTagging(false);
            fakena::destroySharedEvents();
        }
    } restore;

    Rig clientA;
    Rig clientB;
    CHECK(clientA.gpu->supportsSharedEvent());
    CHECK(clientB.gpu->supportsSharedEvent());

    const uint32_t evAtoB = fakena::createSharedEvent(0);
    const uint32_t evBdone = fakena::createSharedEvent(0);

    std::string why;
    auto qA = CommandQueue::make(*clientA.gpu, &why);
    auto qB = CommandQueue::make(*clientB.gpu, &why);
    CHECK(qA != nullptr && qB != nullptr);
    if (qA == nullptr || qB == nullptr) return;
    qA->setPriority(NativeAdrenoPriorityNormal);   // Ring 2
    qB->setPriority(NativeAdrenoPriorityHigh);     // Ring 1

    auto dstA = newBuffer(*clientA.gpu, 64, &why);
    auto dstB = newBuffer(*clientB.gpu, 64, &why);
    CHECK(dstA != nullptr && dstB != nullptr);
    if (dstA == nullptr || dstB == nullptr) return;
    memset(dstA->contents(), 0, 64);
    memset(dstB->contents(), 0, 64);

    // Pause Client A so its Ring 2 submission stays in flight while Client B submits a Ring 1 wait.
    clientA.fake->pause();
    auto cbA = qA->commandBuffer();
    CHECK(cbA->fill(*dstA, 0, 4, 0xAA));
    cbA->signalSharedEvent(evAtoB, 1);
    cbA->commit();   // fire-and-forget: Client A does NOT waitUntilCompleted before Client B starts waiting

    std::atomic<bool> bDone{false};
    auto cbB = qB->commandBuffer();
    CHECK(cbB->fill(*dstB, 0, 4, 0xBB));
    cbB->waitSharedEvent(evAtoB, 1, 2000000000ULL);
    cbB->signalSharedEvent(evBdone, 1);
    std::thread bSubmit([&] {
        cbB->commit();
        cbB->waitUntilCompleted();
        bDone.store(true);
    });

    // While Client A's GPU work has not landed, Client B must remain blocked and events must stay 0.
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    CHECK_EQ(fakena::sharedEventValue(evAtoB), 0ull);
    CHECK_EQ(fakena::sharedEventValue(evBdone), 0ull);
    CHECK(!bDone.load());

    // Resume Client A -> Ring 2 fence lands -> kernel signals evAtoB=1 -> Client B Ring 1 unblocks and signals evBdone=1.
    clientA.fake->resume();
    CHECK(fakena::waitSharedEvent(evBdone, 1, 2000));
    bSubmit.join();
    cbA->waitUntilCompleted();

    CHECK_EQ(cbA->status(), CommandBuffer::kCompleted);
    CHECK_EQ(cbB->status(), CommandBuffer::kCompleted);
    CHECK_EQ(fakena::sharedEventValue(evAtoB), 1ull);
    CHECK_EQ(fakena::sharedEventValue(evBdone), 1ull);
    CHECK_EQ(static_cast<uint8_t*>(dstA->contents())[0], 0xAAu);
    CHECK_EQ(static_cast<uint8_t*>(dstB->contents())[0], 0xBBu);
    CHECK(fakena::counts().eventWaits >= 1u);
    CHECK(fakena::counts().eventSignals >= 1u);
}

// GPU-54 G1.4: two queues sharing one NativeAdreno transport must never deadlock when Queue 1 blocks on an event
// that Queue 2 signals (NativeAdreno::lock_ must be released around blocking Submit event waits).
TEST(transport_gpu54_shared_event_same_client_two_queues_no_deadlock) {
    struct Restore {
        ~Restore() { fakena::destroySharedEvents(); }
    } restore;

    Rig r;
    const uint32_t evPort = fakena::createSharedEvent(0);
    std::string why;
    auto qWait = CommandQueue::make(*r.gpu, &why);
    auto qSig = CommandQueue::make(*r.gpu, &why);
    CHECK(qWait != nullptr && qSig != nullptr);
    if (qWait == nullptr || qSig == nullptr) return;
    qWait->setPriority(NativeAdrenoPriorityHigh);
    qSig->setPriority(NativeAdrenoPriorityNormal);

    auto cbWait = qWait->commandBuffer();
    cbWait->waitSharedEvent(evPort, 7, 2000000000ULL);
    std::thread waiter([&] {
        cbWait->commit();
        cbWait->waitUntilCompleted();
    });

    // Give qWait time to enter NativeAdrenoMethodSubmit and block on evPort == 7.
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    CHECK_EQ(fakena::sharedEventValue(evPort), 0ull);

    // Event-only signal CB on qSig (zero draws/blits): must NOT be skipped by emptySkipOn() and must not deadlock.
    auto cbSig = qSig->commandBuffer();
    cbSig->signalSharedEvent(evPort, 7);
    cbSig->commit();
    cbSig->waitUntilCompleted();

    waiter.join();
    CHECK_EQ(cbSig->status(), CommandBuffer::kCompleted);
    CHECK_EQ(cbWait->status(), CommandBuffer::kCompleted);
    CHECK_EQ(fakena::sharedEventValue(evPort), 7ull);
}

// GPU-54 G1.4: timeout when an event is never signaled, and recovery when a GPU reset forces a signaling fence.
TEST(transport_gpu54_shared_event_timeout_and_recovery) {
    struct Restore {
        ~Restore() { fakena::destroySharedEvents(); }
    } restore;

    Rig r;
    std::string why;
    auto q = CommandQueue::make(*r.gpu, &why);
    CHECK(q != nullptr);
    if (q == nullptr) return;

    // Part 1: unsignaled event times out cleanly, failing the CB without firing its downstream signal.
    const uint32_t evNever = fakena::createSharedEvent(0);
    const uint32_t evDownstream = fakena::createSharedEvent(0);
    auto cbTimeout = q->commandBuffer();
    cbTimeout->waitSharedEvent(evNever, 99, 40000000ULL);   // 40 ms
    cbTimeout->signalSharedEvent(evDownstream, 1);
    cbTimeout->commit();
    cbTimeout->waitUntilCompleted();

    CHECK_EQ(cbTimeout->status(), CommandBuffer::kError);
    CHECK_EQ(fakena::sharedEventValue(evDownstream), 0ull);
    CHECK(fakena::counts().eventWaitTimeouts >= 1u);

    // Part 2: GPU fault/recovery forces the signaling fence so waiters on that event unblock cleanly instead of hanging.
    const uint32_t evRecover = fakena::createSharedEvent(0);
    int err = 0;
    auto badIb = r.gpu->newBo(4096, 0, &err);
    CHECK(badIb != nullptr);
    if (badIb == nullptr) return;
    auto badWords = memWrite(0xdeadbeef0000ULL, {0x1u});   // unmapped GPU VA -> triggers FakeGpu fault + recovery
    memcpy(badIb->cpu(), badWords.data(), 4 * badWords.size());

    r.fake->pause();
    const SharedEventOp sigOp{evRecover, true, 5, 0};
    uint32_t faultFence = 0;
    CHECK_EQ(r.gpu->submit(0, *badIb, 0, uint32_t(badWords.size()), {}, &faultFence, &sigOp, 1), 0);

    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK_EQ(fakena::sharedEventValue(evRecover), 0ull);
    r.fake->resume();

    CHECK(fakena::waitSharedEvent(evRecover, 5, 2000));
    CHECK_EQ(r.gpu->wait(0, faultFence, 2000000000LL), ETIMEDOUT);
    CHECK_EQ(fakena::sharedEventValue(evRecover), 5ull);
    CHECK(r.gpu->faults() >= 1ull);
}

// GPU-54 G1.4: backward compatibility when kernel does not advertise NativeAdrenoParamsSharedEvent.
TEST(transport_gpu54_shared_event_backward_compat) {
    fakena::setSharedEventAbi(false);
    struct Restore {
        ~Restore() {
            fakena::setSharedEventAbi(true);
            fakena::destroySharedEvents();
        }
    } restore;

    Rig r;
    CHECK(!r.gpu->supportsSharedEvent());

    int e = 0;
    auto ib = r.gpu->newBo(4096, 0, &e);
    auto dst = r.gpu->newBo(4096, 0, &e);
    CHECK(ib != nullptr && dst != nullptr);
    if (ib == nullptr || dst == nullptr) return;
    auto w = memWrite(dst->gpuAddress(), {0x12345678u});
    memcpy(ib->cpu(), w.data(), 4 * w.size());

    const uint32_t evPort = fakena::createSharedEvent(0);
    const SharedEventOp evOp{evPort, true, 1, 0};
    uint32_t fence = 0;
    CHECK_EQ(r.gpu->submit(0, *ib, 0, uint32_t(w.size()), {{dst.get(), true}}, &fence, &evOp, 1), ENOSYS);

    // Normal submissions without shared events continue working cleanly.
    CHECK_EQ(r.gpu->submit(0, *ib, 0, uint32_t(w.size()), {{dst.get(), true}}, &fence), 0);
    CHECK_EQ(r.gpu->wait(0, fence, 1000000000LL), 0);
    uint32_t got = 0;
    memcpy(&got, dst->cpu(), 4);
    CHECK_EQ(got, 0x12345678u);
}

// GPU-54 G4.2: NativeAdrenoMethodBoPurgeable full lifecycle (NonVolatile -> Volatile -> NonVolatile,
// refusing reclaim while in-flight on GPU, reclaiming once idle -> Empty, safe Empty query/map/submit/free).
TEST(transport_gpu54_bo_purgeable_reclaim_lifecycle) {
    Rig r;
    int e = 0;
    auto ib = r.gpu->newBo(4096, 0, &e);
    auto bo = r.gpu->newBo(16384, 0, &e);
    CHECK(ib != nullptr && bo != nullptr);
    if (ib == nullptr || bo == nullptr) return;

    // 1. Fresh BO starts NonVolatile.
    nativeadreno::BoPurgeable req{bo->handle(), nativeadreno::kBoPurgeableKeepCurrent};
    CHECK_EQ(r.gpu->transport().call(nativeadreno::kBoPurgeable, &req, sizeof(req)), 0);
    CHECK_EQ(req.state, nativeadreno::kBoPurgeableNonVolatile);

    // 2. NonVolatile -> Volatile -> NonVolatile before any reclaim keeps contents intact and usable.
    req = {bo->handle(), nativeadreno::kBoPurgeableVolatile};
    CHECK_EQ(r.gpu->transport().call(nativeadreno::kBoPurgeable, &req, sizeof(req)), 0);
    CHECK_EQ(req.state, nativeadreno::kBoPurgeableVolatile);
    req = {bo->handle(), nativeadreno::kBoPurgeableNonVolatile};
    CHECK_EQ(r.gpu->transport().call(nativeadreno::kBoPurgeable, &req, sizeof(req)), 0);
    CHECK_EQ(req.state, nativeadreno::kBoPurgeableNonVolatile);
    void* mapped = r.gpu->transport().map(bo->handle(), bo->size());
    CHECK(mapped != nullptr);

    // 3. Submit GPU work while paused, mark BO Volatile -> reclaim MUST refuse while GPU fence is in flight!
    r.fake->pause();
    uint32_t fence = 0;
    CHECK_EQ(run(r, *ib, memWrite(bo->gpuAddress(), {0x54420001u}), {{bo.get(), true}}, &fence), 0);
    req = {bo->handle(), nativeadreno::kBoPurgeableVolatile};
    CHECK_EQ(r.gpu->transport().call(nativeadreno::kBoPurgeable, &req, sizeof(req)), 0);
    CHECK_EQ(req.state, nativeadreno::kBoPurgeableVolatile);

    const auto cBefore = fakena::counts();
    CHECK_EQ(fakena::reclaimIdleBos(), 0u);
    CHECK(fakena::counts().reclaimSkippedBusy >= cBefore.reclaimSkippedBusy + 1u);
    req = {bo->handle(), nativeadreno::kBoPurgeableKeepCurrent};
    CHECK_EQ(r.gpu->transport().call(nativeadreno::kBoPurgeable, &req, sizeof(req)), 0);
    CHECK_EQ(req.state, nativeadreno::kBoPurgeableVolatile);

    // 4. Resume GPU and wait for fence -> reclaim now unmaps, frees pages, and transitions BO to Empty!
    r.fake->resume();
    CHECK_EQ(r.gpu->wait(0, fence, 1000000000LL), 0);
    CHECK_EQ(fakena::reclaimIdleBos(), 1u);
    CHECK_EQ(fakena::counts().reclaimedBos, cBefore.reclaimedBos + 1u);
    CHECK_EQ(fakena::counts().reclaimedBytes, cBefore.reclaimedBytes + bo->size());

    // 5. Querying KeepCurrent or requesting NonVolatile on an Empty BO returns Empty.
    req = {bo->handle(), nativeadreno::kBoPurgeableKeepCurrent};
    CHECK_EQ(r.gpu->transport().call(nativeadreno::kBoPurgeable, &req, sizeof(req)), 0);
    CHECK_EQ(req.state, nativeadreno::kBoPurgeableEmpty);
    req = {bo->handle(), nativeadreno::kBoPurgeableNonVolatile};
    CHECK_EQ(r.gpu->transport().call(nativeadreno::kBoPurgeable, &req, sizeof(req)), 0);
    CHECK_EQ(req.state, nativeadreno::kBoPurgeableEmpty);

    // 6. Attempting to CPU-map or submit an Empty BO fails cleanly with zero FakeGpu faults.
    CHECK(r.gpu->transport().map(bo->handle(), bo->size()) == nullptr);
    uint32_t badFence = 0;
    CHECK_EQ(r.gpu->submit(0, *bo, 0, 4, {}, &badFence), EAGAIN);
    CHECK_EQ(r.fake->stats().faults, 0u);

    // 7. BoFree on an Empty BO frees cleanly and recycles its VA range.
    const uint64_t oldIova = bo->gpuAddress();
    const uint32_t freesBefore = fakena::counts().frees;
    bo.reset();
    CHECK_EQ(fakena::counts().frees, freesBefore + 1u);
    auto reused = r.gpu->newBo(16384, 0, &e);
    CHECK(reused != nullptr && reused->gpuAddress() == oldIova);
}

// GPU-54 G4.2: in-flight fence protection checks ALL 4 hardware rings (e.g. Ring 3 background work
// prevents reclaim even when Rings 0..2 are idle).
TEST(transport_gpu54_bo_purgeable_all_four_rings_inflight_guard) {
    fakena::setFenceRingTagging(true);
    struct Restore { ~Restore() { fakena::setFenceRingTagging(false); } } restore;
    Rig r;
    int e = 0;
    auto ib = r.gpu->newBo(4096, 0, &e);
    auto bo = r.gpu->newBo(8192, 0, &e);
    CHECK(ib != nullptr && bo != nullptr);
    if (ib == nullptr || bo == nullptr) return;

    uint32_t qBg = 0;
    CHECK_EQ(r.gpu->newQueue(NativeAdrenoPriorityLow, &qBg), 0);

    r.fake->pause();
    auto w = memWrite(bo->gpuAddress(), {0x54330001u});
    memcpy(ib->cpu(), w.data(), 4 * w.size());
    uint32_t f3 = 0;
    CHECK_EQ(r.gpu->submit(qBg, *ib, 0, uint32_t(w.size()), {{bo.get(), true}}, &f3), 0);
    CHECK_EQ((f3 >> NativeAdrenoFenceRingShift) & 3u, 3u);

    nativeadreno::BoPurgeable req{bo->handle(), nativeadreno::kBoPurgeableVolatile};
    CHECK_EQ(r.gpu->transport().call(nativeadreno::kBoPurgeable, &req, sizeof(req)), 0);
    CHECK_EQ(req.state, nativeadreno::kBoPurgeableVolatile);

    // Still busy on Ring 3 -> reclaim must refuse.
    CHECK_EQ(fakena::reclaimIdleBos(), 0u);

    r.fake->resume();
    CHECK_EQ(r.gpu->wait(qBg, f3, 1000000000LL), 0);
    CHECK_EQ(fakena::reclaimIdleBos(), 1u);

    req = {bo->handle(), nativeadreno::kBoPurgeableKeepCurrent};
    CHECK_EQ(r.gpu->transport().call(nativeadreno::kBoPurgeable, &req, sizeof(req)), 0);
    CHECK_EQ(req.state, nativeadreno::kBoPurgeableEmpty);

    r.gpu->closeQueue(qBg);
    bo.reset();
}

// GPU-54 G4.2: backward compatibility when NativeAdrenoParamsBoPurgeable is unset, plus input validation.
TEST(transport_gpu54_bo_purgeable_backward_compat_and_validation) {
    // 1. Old kernel without NativeAdrenoParamsBoPurgeable -> ENOSYS, normal ops unaffected.
    {
        fakena::setBoPurgeableAbi(false);
        struct Restore { ~Restore() { fakena::setBoPurgeableAbi(true); } } restore;
        Rig r;
        int e = 0;
        auto bo = r.gpu->newBo(4096, 0, &e);
        auto ib = r.gpu->newBo(4096, 0, &e);
        CHECK(bo != nullptr && ib != nullptr);
        if (bo == nullptr || ib == nullptr) return;
        nativeadreno::BoPurgeable req{bo->handle(), nativeadreno::kBoPurgeableVolatile};
        CHECK_EQ(r.gpu->transport().call(nativeadreno::kBoPurgeable, &req, sizeof(req)), ENOSYS);
        uint32_t fence = 0;
        CHECK_EQ(run(r, *ib, memWrite(bo->gpuAddress(), {0x99u}), {{bo.get(), true}}, &fence), 0);
        CHECK_EQ(r.gpu->wait(0, fence, 1000000000LL), 0);
        CHECK_EQ(static_cast<uint32_t*>(bo->cpu())[0], 0x99u);
    }

    // 2. Invalid input state (Empty as input) and imported IOSurface BO both rejected with EINVAL.
    {
        Rig r;
        int e = 0;
        auto bo = r.gpu->newBo(4096, 0, &e);
        fakena::addSurface(542, 64, 16, 256, 0x42475241);
        SurfaceInfo info;
        auto surf = r.gpu->surfaceBo(542, &info, &e);
        CHECK(bo != nullptr && surf != nullptr);
        if (bo == nullptr || surf == nullptr) return;
        nativeadreno::BoPurgeable badState{bo->handle(), nativeadreno::kBoPurgeableEmpty};
        CHECK_EQ(r.gpu->transport().call(nativeadreno::kBoPurgeable, &badState, sizeof(badState)), EINVAL);
        nativeadreno::BoPurgeable onImport{surf->handle(), nativeadreno::kBoPurgeableVolatile};
        CHECK_EQ(r.gpu->transport().call(nativeadreno::kBoPurgeable, &onImport, sizeof(onImport)), EINVAL);
        nativeadreno::BoPurgeable badHandle{99999u, nativeadreno::kBoPurgeableKeepCurrent};
        CHECK_EQ(r.gpu->transport().call(nativeadreno::kBoPurgeable, &badHandle, sizeof(badHandle)), ENOENT);
        surf.reset();
    }
}

// GPU-54 G4.3: per-PID non-Ring-0 hang throttling returns EPERM (kIOReturnNotPermitted), never throttles
// Ring 0 (compositor), and recovers cleanly once unthrottled / window expires.
TEST(transport_gpu54_per_pid_hang_throttling_and_ring0_isolation) {
    fakena::setFenceRingTagging(true);
    struct Restore { ~Restore() { fakena::setFenceRingTagging(false); } } restore;
    Rig r;
    int e = 0;
    auto ib = r.gpu->newBo(4096, 0, &e);
    auto dst = r.gpu->newBo(4096, 0, &e);
    CHECK(ib != nullptr && dst != nullptr);
    if (ib == nullptr || dst == nullptr) return;
    auto w = memWrite(dst->gpuAddress(), {0x54430001u});
    memcpy(ib->cpu(), w.data(), 4 * w.size());

    uint32_t q0 = 0, q1 = 0, q2 = 0, q3 = 0;
    CHECK_EQ(r.gpu->newQueue(NativeAdrenoPriorityCompositor, &q0), 0);
    CHECK_EQ(r.gpu->newQueue(NativeAdrenoPriorityHigh, &q1), 0);
    CHECK_EQ(r.gpu->newQueue(NativeAdrenoPriorityNormal, &q2), 0);
    CHECK_EQ(r.gpu->newQueue(NativeAdrenoPriorityLow, &q3), 0);

    fakena::setHangLimit(3);

    // 1. Ring 0 hangs NEVER trigger throttling even above hang_limit.
    for (int i = 0; i < 5; i++) fakena::recordSimulatedHang(0);
    uint32_t fence = 0;
    CHECK_EQ(r.gpu->submit(q2, *ib, 0, uint32_t(w.size()), {{dst.get(), true}}, &fence), 0);
    CHECK_EQ(r.gpu->wait(q2, fence, 1000000000LL), 0);

    // 2. Two non-Ring-0 hangs (below limit 3): Ring 2 submit still succeeds.
    fakena::recordSimulatedHang(2);
    fakena::recordSimulatedHang(3);
    CHECK_EQ(r.gpu->submit(q2, *ib, 0, uint32_t(w.size()), {{dst.get(), true}}, &fence), 0);
    CHECK_EQ(r.gpu->wait(q2, fence, 1000000000LL), 0);

    // 3. Third non-Ring-0 hang hits limit 3 -> Ring 1/2/3 submits refused with EPERM!
    fakena::recordSimulatedHang(2);
    const auto cBefore = fakena::counts();
    CHECK_EQ(r.gpu->submit(q1, *ib, 0, uint32_t(w.size()), {{dst.get(), true}}, &fence), EPERM);
    CHECK_EQ(r.gpu->submit(q2, *ib, 0, uint32_t(w.size()), {{dst.get(), true}}, &fence), EPERM);
    CHECK_EQ(r.gpu->submit(q3, *ib, 0, uint32_t(w.size()), {{dst.get(), true}}, &fence), EPERM);
    CHECK_EQ(fakena::counts().throttledSubmits, cBefore.throttledSubmits + 3u);
    CHECK_EQ(fakena::counts().submits, cBefore.submits);

    // 4. Ring 0 (compositor) submit STILL SUCCEEDS even while the client is throttled!
    auto w0 = memWrite(dst->gpuAddress() + 4, {0x54430000u});
    memcpy(ib->cpu(), w0.data(), 4 * w0.size());
    CHECK_EQ(r.gpu->submit(q0, *ib, 0, uint32_t(w0.size()), {{dst.get(), true}}, &fence), 0);
    CHECK_EQ(r.gpu->wait(q0, fence, 1000000000LL), 0);
    CHECK_EQ((fence >> NativeAdrenoFenceRingShift) & 3u, 0u);
    CHECK_EQ(static_cast<uint32_t*>(dst->cpu())[1], 0x54430000u);

    // 5. After hang window expires / state resets, non-Ring-0 submits recover cleanly!
    fakena::resetHangState();
    auto wOk = memWrite(dst->gpuAddress() + 8, {0x54430002u});
    memcpy(ib->cpu(), wOk.data(), 4 * wOk.size());
    CHECK_EQ(r.gpu->submit(q2, *ib, 0, uint32_t(wOk.size()), {{dst.get(), true}}, &fence), 0);
    CHECK_EQ(r.gpu->wait(q2, fence, 1000000000LL), 0);
    CHECK_EQ(static_cast<uint32_t*>(dst->cpu())[2], 0x54430002u);

    r.gpu->closeQueue(q0);
    r.gpu->closeQueue(q1);
    r.gpu->closeQueue(q2);
    r.gpu->closeQueue(q3);
}

// Helper for GPU-55 G4.6a batch submit tests: builds an MsmGemSubmit referencing an IB BO and optional dst BO.
static MsmGemSubmit makeBatchItem(uint32_t queueId, const Bo& ib, uint32_t ibOffset, uint32_t words,
                                  MsmSubmitBo bos[2], MsmSubmitCmd& cmd, const Bo* dst = nullptr, bool dstWrite = true) {
    bos[0] = MsmSubmitBo{kSubmitBoRead, ib.handle(), ib.gpuAddress()};
    uint32_t nbos = 1;
    if (dst != nullptr) {
        bos[1] = MsmSubmitBo{dstWrite ? kSubmitBoWrite : kSubmitBoRead, dst->handle(), dst->gpuAddress()};
        nbos = 2;
    }
    cmd = MsmSubmitCmd{kSubmitCmdBuf, 0, ibOffset, words * 4u, 0, 0, 0};
    MsmGemSubmit s{};
    s.flags = kPipe3D;
    s.nr_bos = nbos;
    s.nr_cmds = 1;
    s.bos = uint64_t(uintptr_t(bos));
    s.cmds = uint64_t(uintptr_t(&cmd));
    s.fence_fd = -1;
    s.queueid = queueId;
    return s;
}

// GPU-55 G4.6a: multi-CB batch submission across all 4 priority rings in one IOKit round-trip,
// plus max-8 batching and input validation.
TEST(transport_gpu55_submit_batch_multi_ring) {
    fakena::setFenceRingTagging(true);
    struct Restore { ~Restore() { fakena::setFenceRingTagging(false); } } restore;
    Rig r;
    int e = 0;
    auto ib = r.gpu->newBo(8192, 0, &e);
    auto dst = r.gpu->newBo(4096, 0, &e);
    CHECK(ib != nullptr && dst != nullptr);
    if (ib == nullptr || dst == nullptr) return;

    uint32_t q[4] = {};
    CHECK_EQ(r.gpu->newQueue(NativeAdrenoPriorityCompositor, &q[0]), 0);
    CHECK_EQ(r.gpu->newQueue(NativeAdrenoPriorityHigh, &q[1]), 0);
    CHECK_EQ(r.gpu->newQueue(NativeAdrenoPriorityNormal, &q[2]), 0);
    CHECK_EQ(r.gpu->newQueue(NativeAdrenoPriorityLow, &q[3]), 0);

    // 1. Submit 4 CBs across rings 0..3 in a single NativeAdrenoMethodSubmitBatch call.
    MsmSubmitBo bos[4][2];
    MsmSubmitCmd cmds[4];
    MsmGemSubmit items[4];
    int32_t errs[4] = {-1, -1, -1, -1};
    for (uint32_t i = 0; i < 4; i++) {
        auto w = memWrite(dst->gpuAddress() + i * 4u, {0x55460000u + i});
        const uint32_t off = i * 256u;
        memcpy(static_cast<uint8_t*>(ib->cpu()) + off, w.data(), 4 * w.size());
        items[i] = makeBatchItem(q[i], *ib, off, uint32_t(w.size()), bos[i], cmds[i], dst.get());
    }

    const auto cBefore = fakena::counts();
    nativeadreno::SubmitBatch batch{};
    batch.items = items;
    batch.errors = errs;
    batch.count = 4;
    CHECK_EQ(nativeadreno::submitBatch(r.gpu->transport(), batch), 0);
    CHECK_EQ(batch.usedKernelBatch, 1u);
    CHECK_EQ(batch.submitted, 4u);
    CHECK_EQ(batch.faults, 0ull);
    CHECK_EQ(fakena::counts().batchSubmits, cBefore.batchSubmits + 1u);
    CHECK_EQ(fakena::counts().batchItemsSubmitted, cBefore.batchItemsSubmitted + 4u);
    CHECK_EQ(fakena::counts().submits, cBefore.submits);   // zero single-Submit round-trips

    for (uint32_t i = 0; i < 4; i++) {
        CHECK_EQ(errs[i], 0);
        CHECK(items[i].fence != 0u);
        CHECK_EQ((items[i].fence >> NativeAdrenoFenceRingShift) & 3u, i);
        CHECK_EQ(r.gpu->wait(q[i], items[i].fence, 1000000000LL), 0);
    }
    const auto* out = static_cast<const uint32_t*>(dst->cpu());
    for (uint32_t i = 0; i < 4; i++) CHECK_EQ(out[i], 0x55460000u + i);

    // 2. Full 8-CB max batch in a single round-trip.
    MsmSubmitBo bos8[8][2];
    MsmSubmitCmd cmds8[8];
    MsmGemSubmit items8[8];
    int32_t errs8[8];
    for (uint32_t i = 0; i < 8; i++) {
        auto w = memWrite(dst->gpuAddress() + (16u + i) * 4u, {0x55460800u + i});
        const uint32_t off = i * 256u;
        memcpy(static_cast<uint8_t*>(ib->cpu()) + off, w.data(), 4 * w.size());
        items8[i] = makeBatchItem(q[i & 3u], *ib, off, uint32_t(w.size()), bos8[i], cmds8[i], dst.get());
    }
    nativeadreno::SubmitBatch b8{};
    b8.items = items8;
    b8.errors = errs8;
    b8.count = 8;
    CHECK_EQ(nativeadreno::submitBatch(r.gpu->transport(), b8), 0);
    CHECK_EQ(b8.usedKernelBatch, 1u);
    CHECK_EQ(b8.submitted, 8u);
    for (uint32_t i = 0; i < 8; i++) {
        CHECK_EQ(errs8[i], 0);
        CHECK_EQ(r.gpu->wait(q[i & 3u], items8[i].fence, 1000000000LL), 0);
        CHECK_EQ(out[16u + i], 0x55460800u + i);
    }

    // 3. Invalid batch sizes/flags rejected with EINVAL.
    nativeadreno::SubmitBatch bad{};
    CHECK_EQ(nativeadreno::submitBatch(r.gpu->transport(), bad), EINVAL);
    bad.items = items8;
    bad.count = nativeadreno::kMaxBatchSubmits + 1u;
    CHECK_EQ(nativeadreno::submitBatch(r.gpu->transport(), bad), EINVAL);
    bad.count = 1;
    bad.flags = 0x80u;
    CHECK_EQ(nativeadreno::submitBatch(r.gpu->transport(), bad), EINVAL);

    for (uint32_t i = 0; i < 4; i++) r.gpu->closeQueue(q[i]);
}

// GPU-55 G4.6a: partial failure, hang-throttling (stop-on-error vs continue-on-error), and purged-BO guards in SubmitBatch.
TEST(transport_gpu55_submit_batch_partial_failure_and_throttle) {
    fakena::setFenceRingTagging(true);
    struct Restore { ~Restore() { fakena::setFenceRingTagging(false); } } restore;
    Rig r;
    int e = 0;
    auto ib = r.gpu->newBo(4096, 0, &e);
    auto dst = r.gpu->newBo(4096, 0, &e);
    auto purgedBo = r.gpu->newBo(4096, 0, &e);
    CHECK(ib != nullptr && dst != nullptr && purgedBo != nullptr);
    if (ib == nullptr || dst == nullptr || purgedBo == nullptr) return;

    uint32_t q0 = 0, q2 = 0;
    CHECK_EQ(r.gpu->newQueue(NativeAdrenoPriorityCompositor, &q0), 0);
    CHECK_EQ(r.gpu->newQueue(NativeAdrenoPriorityNormal, &q2), 0);

    fakena::setHangLimit(2);
    fakena::recordSimulatedHang(2);
    fakena::recordSimulatedHang(2);   // Ring 2 now throttled; Ring 0 stays unthrottled.

    MsmSubmitBo bos[3][2];
    MsmSubmitCmd cmds[3];
    MsmGemSubmit items[3];
    int32_t errs[3];
    auto w0 = memWrite(dst->gpuAddress() + 0, {0x11110001u});
    auto w1 = memWrite(dst->gpuAddress() + 4, {0x11110002u});
    auto w2 = memWrite(dst->gpuAddress() + 8, {0x11110003u});
    memcpy(static_cast<uint8_t*>(ib->cpu()) + 0, w0.data(), 4 * w0.size());
    memcpy(static_cast<uint8_t*>(ib->cpu()) + 256, w1.data(), 4 * w1.size());
    memcpy(static_cast<uint8_t*>(ib->cpu()) + 512, w2.data(), 4 * w2.size());

    // 1. Default stop-on-error: [Ring 0 (ok), Ring 2 (EPERM), Ring 0 (ECANCELED)].
    items[0] = makeBatchItem(q0, *ib, 0, uint32_t(w0.size()), bos[0], cmds[0], dst.get());
    items[1] = makeBatchItem(q2, *ib, 256, uint32_t(w1.size()), bos[1], cmds[1], dst.get());
    items[2] = makeBatchItem(q0, *ib, 512, uint32_t(w2.size()), bos[2], cmds[2], dst.get());
    nativeadreno::SubmitBatch bStop{};
    bStop.items = items;
    bStop.errors = errs;
    bStop.count = 3;
    CHECK_EQ(nativeadreno::submitBatch(r.gpu->transport(), bStop), EPERM);
    CHECK_EQ(bStop.usedKernelBatch, 1u);
    CHECK_EQ(bStop.submitted, 1u);
    CHECK_EQ(errs[0], 0);
    CHECK_EQ(errs[1], EPERM);
    CHECK_EQ(errs[2], ECANCELED);
    CHECK(items[0].fence != 0u);
    CHECK_EQ(items[1].fence, 0u);
    CHECK_EQ(items[2].fence, 0u);
    CHECK_EQ(r.gpu->wait(q0, items[0].fence, 1000000000LL), 0);
    const auto* out = static_cast<const uint32_t*>(dst->cpu());
    CHECK_EQ(out[0], 0x11110001u);
    CHECK_EQ(out[1], 0u);
    CHECK_EQ(out[2], 0u);

    // 2. Continue-on-error: [Ring 0 (ok), Ring 2 (EPERM), Ring 0 (ok)] -> items 0 and 2 both execute!
    nativeadreno::SubmitBatch bCont{};
    bCont.items = items;
    bCont.errors = errs;
    bCont.count = 3;
    bCont.flags = nativeadreno::kSubmitBatchContinueOnError;
    CHECK_EQ(nativeadreno::submitBatch(r.gpu->transport(), bCont), EPERM);
    CHECK_EQ(bCont.usedKernelBatch, 1u);
    CHECK_EQ(bCont.submitted, 2u);
    CHECK_EQ(errs[0], 0);
    CHECK_EQ(errs[1], EPERM);
    CHECK_EQ(errs[2], 0);
    CHECK(items[0].fence != 0u);
    CHECK_EQ(items[1].fence, 0u);
    CHECK(items[2].fence != 0u);
    CHECK_EQ(r.gpu->wait(q0, items[2].fence, 1000000000LL), 0);
    CHECK_EQ(out[1], 0u);
    CHECK_EQ(out[2], 0x11110003u);

    // 3. Purged (Empty) BO in batch item 1 fails cleanly with EAGAIN (0 FakeGpu faults).
    fakena::resetHangState();
    nativeadreno::BoPurgeable pReq{purgedBo->handle(), nativeadreno::kBoPurgeableVolatile};
    CHECK_EQ(r.gpu->transport().call(nativeadreno::kBoPurgeable, &pReq, sizeof(pReq)), 0);
    CHECK_EQ(fakena::reclaimIdleBos(), 1u);
    items[0] = makeBatchItem(q2, *ib, 0, uint32_t(w0.size()), bos[0], cmds[0], dst.get());
    items[1] = makeBatchItem(q2, *purgedBo, 0, 4, bos[1], cmds[1]);
    items[2] = makeBatchItem(q2, *ib, 256, uint32_t(w1.size()), bos[2], cmds[2], dst.get());
    nativeadreno::SubmitBatch bPurge{};
    bPurge.items = items;
    bPurge.errors = errs;
    bPurge.count = 3;
    CHECK_EQ(nativeadreno::submitBatch(r.gpu->transport(), bPurge), EAGAIN);
    CHECK_EQ(bPurge.submitted, 1u);
    CHECK_EQ(errs[0], 0);
    CHECK_EQ(errs[1], EAGAIN);
    CHECK_EQ(errs[2], ECANCELED);
    CHECK_EQ(r.fake->stats().faults, 0u);
    CHECK_EQ(r.gpu->wait(q2, items[0].fence, 1000000000LL), 0);

    r.gpu->closeQueue(q0);
    r.gpu->closeQueue(q2);
}

// GPU-55 G4.6a: backward compatibility when kernel lacks NativeAdrenoParamsSubmitBatch (seamless
// sequential fallback) plus imported IOSurface cache coherency across both kernel-batch & fallback modes.
TEST(transport_gpu55_submit_batch_backward_compat_and_surface) {
    // 1. Old kernel without NativeAdrenoParamsSubmitBatch -> seamless sequential fallback.
    {
        fakena::setSubmitBatchAbi(false);
        struct Restore {
            ~Restore() {
                fakena::setSubmitBatchAbi(true);
                fakena::removeSurfaces();
            }
        } restore;
        Rig r;
        int e = 0;
        auto ib = r.gpu->newBo(4096, 0, &e);
        auto dst = r.gpu->newBo(4096, 0, &e);
        uint8_t* surfMem = fakena::addSurface(5546, 64, 16, 256, 0x42475241);
        SurfaceInfo sinfo;
        auto surf = r.gpu->surfaceBo(5546, &sinfo, &e);
        CHECK(ib != nullptr && dst != nullptr && surf != nullptr);
        if (ib == nullptr || dst == nullptr || surf == nullptr) return;

        auto w0 = memWrite(dst->gpuAddress() + 0, {0x5546f001u});
        auto w1 = memWrite(surf->gpuAddress() + 0, {0x5546f002u});
        auto w2 = memWrite(dst->gpuAddress() + 4, {0x5546f003u});
        memcpy(static_cast<uint8_t*>(ib->cpu()) + 0, w0.data(), 4 * w0.size());
        memcpy(static_cast<uint8_t*>(ib->cpu()) + 256, w1.data(), 4 * w1.size());
        memcpy(static_cast<uint8_t*>(ib->cpu()) + 512, w2.data(), 4 * w2.size());

        MsmSubmitBo bos[3][2];
        MsmSubmitCmd cmds[3];
        MsmGemSubmit items[3];
        int32_t errs[3];
        items[0] = makeBatchItem(0, *ib, 0, uint32_t(w0.size()), bos[0], cmds[0], dst.get());
        items[1] = makeBatchItem(0, *ib, 256, uint32_t(w1.size()), bos[1], cmds[1], surf.get());
        items[2] = makeBatchItem(0, *ib, 512, uint32_t(w2.size()), bos[2], cmds[2], dst.get());

        const auto cBefore = fakena::counts();
        nativeadreno::SubmitBatch b{};
        b.items = items;
        b.errors = errs;
        b.count = 3;
        CHECK_EQ(nativeadreno::submitBatch(r.gpu->transport(), b), 0);
        CHECK_EQ(b.usedKernelBatch, 0u);
        CHECK_EQ(b.submitted, 3u);
        CHECK_EQ(fakena::counts().batchSubmits, cBefore.batchSubmits);
        CHECK_EQ(fakena::counts().submits, cBefore.submits + 3u);

        for (uint32_t i = 0; i < 3; i++) {
            CHECK_EQ(errs[i], 0);
            CHECK_EQ(r.gpu->wait(0, items[i].fence, 1000000000LL), 0);
        }
        CHECK_EQ(static_cast<const uint32_t*>(dst->cpu())[0], 0x5546f001u);
        uint32_t surfVal = 0;
        memcpy(&surfVal, surfMem, 4);
        CHECK_EQ(surfVal, 0x5546f002u);
        CHECK_EQ(static_cast<const uint32_t*>(dst->cpu())[1], 0x5546f003u);
        surf.reset();
    }

    // 2. Kernel batch mode with imported IOSurface read/write cache clean + post-wait invalidate.
    {
        struct Cleanup { ~Cleanup() { fakena::removeSurfaces(); } } cleanup;
        Rig r;
        int e = 0;
        auto ib = r.gpu->newBo(4096, 0, &e);
        uint8_t* surfMem = fakena::addSurface(5547, 64, 16, 256, 0x42475241);
        memset(surfMem, 0x22, 64);
        SurfaceInfo sinfo;
        auto surf = r.gpu->surfaceBo(5547, &sinfo, &e);
        CHECK(ib != nullptr && surf != nullptr);
        if (ib == nullptr || surf == nullptr) return;

        auto w0 = memWrite(surf->gpuAddress() + 0, {0x5547b001u});
        auto w1 = memWrite(surf->gpuAddress() + 4, {0x5547b002u});
        memcpy(static_cast<uint8_t*>(ib->cpu()) + 0, w0.data(), 4 * w0.size());
        memcpy(static_cast<uint8_t*>(ib->cpu()) + 256, w1.data(), 4 * w1.size());

        MsmSubmitBo bos[2][2];
        MsmSubmitCmd cmds[2];
        MsmGemSubmit items[2];
        items[0] = makeBatchItem(0, *ib, 0, uint32_t(w0.size()), bos[0], cmds[0], surf.get());
        items[1] = makeBatchItem(0, *ib, 256, uint32_t(w1.size()), bos[1], cmds[1], surf.get());

        nativeadreno::SubmitBatch b{};
        b.items = items;
        b.count = 2;
        CHECK_EQ(nativeadreno::submitBatch(r.gpu->transport(), b), 0);
        CHECK_EQ(b.usedKernelBatch, 1u);
        CHECK_EQ(b.submitted, 2u);
        CHECK_EQ(r.gpu->wait(0, items[1].fence, 1000000000LL), 0);
        uint32_t got[2] = {};
        memcpy(got, surfMem, 8);
        CHECK_EQ(got[0], 0x5547b001u);
        CHECK_EQ(got[1], 0x5547b002u);
        surf.reset();
    }
}
