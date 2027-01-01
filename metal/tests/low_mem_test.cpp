// (GPU-54 G1.3) Focused host tests for lazy ir3_compiler initialization, zero-copy cache-seed.pack hits,
// HM_LOW_MEM BO/slab/RT-cache/memo trimming, and kernel BoPurgeable Volatile/Empty reclaim handling.
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "hakios-metal/command.hpp"
#include "hakios-metal/compiler.hpp"
#include "hakios-metal/fake_gpu.hpp"
#include "hakios-metal/gpu.hpp"
#include "hakios-metal/hakios_metal.h"
#include "hakios-metal/texture.hpp"
#include "fixtures/fill_id_bc.hpp"
#include "fixtures/p010_rb_fs_bc.hpp"
#include "fixtures/p010_rb_vs_bc.hpp"
#include "test.hpp"

using namespace hakios::metal;

namespace {

struct ScopedEnv {
    std::string key;
    bool had = false;
    std::string prev;
    ScopedEnv(const char* k, const char* val) : key(k) {
        if (const char* cur = getenv(k); cur != nullptr) {
            had = true;
            prev = cur;
        }
        if (val != nullptr) setenv(k, val, 1);
        else unsetenv(k);
    }
    ~ScopedEnv() {
        if (had) setenv(key.c_str(), prev.c_str(), 1);
        else unsetenv(key.c_str());
    }
};

// FakeGpu wrapper that implements kHakiosBoPurgeable (0x7a) just like NativeAdrenoTransport + NamiAccelerator,
// tracking Volatile transitions, NonVolatile restores, and simulated kernel Empty reclamation.
class PurgeableTransport : public Transport {
public:
    explicit PurgeableTransport(std::unique_ptr<FakeGpu> f) : f_(std::move(f)) {}

    int call(uint32_t request, void* data, size_t size) override {
        if (request == kHakiosBoPurgeable) {
            if (size != sizeof(HakiosBoPurgeable)) return EINVAL;
            auto* req = static_cast<HakiosBoPurgeable*>(data);
            if (req->state > kBoPurgeVolatile) return EINVAL;
            auto& st = state_[req->handle];
            if (st == 0) st = kBoPurgeNonVolatile;
            if (req->state == kBoPurgeVolatile) {
                if (st != kBoPurgeEmpty) {
                    st = kBoPurgeVolatile;
                    volatileCalls++;
                    // Mirror NativeAdrenoTransport: unmap CPU mapping on transition to Volatile.
                    if (auto it = mapped_.find(req->handle); it != mapped_.end()) {
                        f_->unmap(req->handle, it->second);
                        mapped_.erase(it);
                    }
                }
                req->state = st;
                return 0;
            }
            if (req->state == kBoPurgeNonVolatile) {
                restoreCalls++;
                if (st == kBoPurgeEmpty) {
                    emptyRestores++;
                    req->state = kBoPurgeEmpty;
                    return 0;
                }
                st = kBoPurgeNonVolatile;
                req->state = kBoPurgeNonVolatile;
                return 0;
            }
            req->state = st;
            return 0;
        }
        if (request == kGemClose) {
            auto* c = static_cast<DrmGemClose*>(data);
            state_.erase(c->handle);
            mapped_.erase(c->handle);
        }
        return f_->call(request, data, size);
    }

    void* map(uint32_t handle, uint64_t size) override {
        auto it = state_.find(handle);
        if (it != state_.end() && it->second == kBoPurgeEmpty) return nullptr;
        void* p = f_->map(handle, size);
        if (p != nullptr) mapped_[handle] = p;
        return p;
    }

    void unmap(uint32_t handle, void* address) override {
        mapped_.erase(handle);
        f_->unmap(handle, address);
    }

    int64_t nowNs() override { return f_->nowNs(); }
    void noteBlock(uint32_t h, uint64_t o, uint64_t s, bool live) override { f_->noteBlock(h, o, s, live); }

    // Simulate kernel idle BO reclaim: every currently Volatile BO becomes Empty.
    uint32_t reclaimAllVolatile() {
        uint32_t n = 0;
        for (auto& [h, st] : state_) {
            if (st == kBoPurgeVolatile) {
                st = kBoPurgeEmpty;
                n++;
            }
        }
        return n;
    }

    uint32_t volatileCount() const {
        uint32_t n = 0;
        for (const auto& [h, st] : state_) {
            if (st == kBoPurgeVolatile) n++;
        }
        return n;
    }

    uint32_t liveBuffers() const { return f_->liveBuffers(); }

    uint32_t volatileCalls = 0;
    uint32_t restoreCalls = 0;
    uint32_t emptyRestores = 0;

private:
    std::unique_ptr<FakeGpu> f_;
    std::map<uint32_t, uint32_t> state_;
    std::map<uint32_t, void*> mapped_;
};

}  // namespace

// (GPU-54 G1.3) Opening a device, querying hasCompiler(), and loading shaders from cache-seed.pack MUST NOT
// instantiate Mesa's ir3_compiler; only an actual shader cache miss lazily creates ir3_compiler on that thread.
TEST(gpu54_lazy_compiler_init_skips_ir3_on_device_open_and_cache_hit) {
    // Part 1: Device init + hasCompiler() on a fresh thread never calls ir3_compiler_create().
    uint64_t createsOnInit = 999;
    bool hasCompOnThread = false;
    std::thread([&] {
        const uint64_t before = compilerCreateCount();
        hakios_metal_device* d = hakios_metal_open_fake();
        CHECK(d != nullptr);
        hasCompOnThread = (hakios_metal_has_compiler() != 0);
        CHECK_EQ(hasCompOnThread, hasCompiler());
        hakios_metal_close(d);
        createsOnInit = compilerCreateCount() - before;
    }).join();
    CHECK_EQ(createsOnInit, 0ull);

    if (!hasCompiler()) return;

    // Part 2: Build a real cache-seed.pack containing VS, FS, and compute kernel on a seeding thread.
    char tpl[] = "/tmp/hm-lazy-seed-XXXXXX";
    char* tmpRoot = mkdtemp(tpl);
    CHECK(tmpRoot != nullptr);
    if (tmpRoot == nullptr) return;
    const std::string root(tmpRoot);
    const std::string seedDir = root + "/seed";
    CHECK_EQ(mkdir(seedDir.c_str(), 0755), 0);

    {
        ScopedEnv eCache("HAKIOS_METAL_CACHE", seedDir.c_str());
        ScopedEnv eSeed("HAKIOS_METAL_CACHE_SEED", nullptr);
        ScopedEnv eShard("HM_CACHE_SHARD", "0");
        ScopedEnv eAsync("HM_CACHE_WRITE_ASYNC", "0");
        ScopedEnv eMemo("HM_STAGE_MEMO", "0");
        ScopedEnv eLow("HM_LOW_MEM", "0");

        std::string why;
        auto vs = compileStage(kernels::p010_rb_vs_bc, sizeof(kernels::p010_rb_vs_bc), &why);
        CHECK(vs != nullptr);
        auto fs = compileStage(kernels::p010_rb_fs_bc, sizeof(kernels::p010_rb_fs_bc), &why, {}, vs ? vs->stage.k.numSsbos : 0);
        CHECK(fs != nullptr);
        auto kn = compileAir(kernels::fill_id_bc, sizeof(kernels::fill_id_bc), &why);
        CHECK(kn != nullptr);

        SeedPackCounts pc{};
        CHECK(buildSeedPack(seedDir, seedDir + "/cache-seed.pack", &pc));
        CHECK(pc.stages >= 3u);
    }

    // Evict any process-wide stage/fn memos so the fresh thread genuinely reads from mmap'd cache-seed.pack.
    (void)trimCompilerCaches();

    // Part 3: On a fresh thread under HM_LOW_MEM=1, hit cache-seed.pack for VS, FS, kernel, and linkProgram()
    // with ZERO ir3_compiler_create() calls, then verify a true cache miss lazily creates ir3_compiler once.
    uint64_t createsOnSeedHit = 999;
    uint64_t createsOnMiss = 999;
    uint32_t seedHitsDelta = 0;
    bool seedOk = false;
    bool missOk = false;
    std::thread([&] {
        ScopedEnv eCache("HAKIOS_METAL_CACHE", "");
        ScopedEnv eSeed("HAKIOS_METAL_CACHE_SEED", seedDir.c_str());
        ScopedEnv eLow("HM_LOW_MEM", "1");
        ScopedEnv eMemo("HM_STAGE_MEMO", "1");

        const uint64_t before = compilerCreateCount();
        const CompileStats s0 = compileStats();

        CHECK(hasCompiler());
        std::string why;
        std::shared_ptr<CompiledStage> vs = compileStage(kernels::p010_rb_vs_bc, sizeof(kernels::p010_rb_vs_bc), &why);
        std::shared_ptr<CompiledStage> fs = compileStage(kernels::p010_rb_fs_bc, sizeof(kernels::p010_rb_fs_bc), &why, {},
                                                         vs ? vs->stage.k.numSsbos : 0);
        std::unique_ptr<CompiledKernel> kn = compileAir(kernels::fill_id_bc, sizeof(kernels::fill_id_bc), &why);
        std::unique_ptr<CompiledProgram> prog = (vs && fs) ? linkProgram(vs, fs, PixelFormat::kBGRA8Unorm, &why) : nullptr;
        seedOk = (vs != nullptr && fs != nullptr && kn != nullptr && prog != nullptr);

        const CompileStats s1 = compileStats();
        seedHitsDelta = s1.seedHits - s0.seedHits;
        createsOnSeedHit = compilerCreateCount() - before;

        // Now force a genuine cache miss (no seed, no writable cache, memo off) -> lazily instantiates ir3_compiler once.
        ScopedEnv eNoSeed("HAKIOS_METAL_CACHE_SEED", nullptr);
        ScopedEnv eNoMemo("HM_STAGE_MEMO", "0");
        const uint64_t beforeMiss = compilerCreateCount();
        auto knMiss = compileAir(kernels::fill_id_bc, sizeof(kernels::fill_id_bc), &why);
        missOk = (knMiss != nullptr);
        createsOnMiss = compilerCreateCount() - beforeMiss;
    }).join();

    CHECK(seedOk);
    CHECK_EQ(seedHitsDelta, 3u);
    CHECK_EQ(createsOnSeedHit, 0ull);
    CHECK(missOk);
    CHECK_EQ(createsOnMiss, 1ull);

    std::string rmCmd = "rm -rf " + root;
    (void)!system(rmCmd.c_str());
}

// (GPU-54 G1.3) HM_LOW_MEM=1 forces poolKeepBytes=0, disables RT cache, closes empty slabs immediately (0 kept)
// or marks 1 kept slab Volatile for kernel reclaim, bounds CommandQueue slab/stream retention, and recovers cleanly
// when the kernel reclaims a Volatile BO to Empty.
TEST(gpu54_low_mem_trims_bo_slab_retention_and_volatile_reclaim) {
    ScopedEnv eLow("HM_LOW_MEM", "1");
    ScopedEnv eKeep("HM_POOL_KEEP_MB", "64");
    ScopedEnv eRt("HM_RT_CACHE", "64");
    ScopedEnv eHeapKeep("HM_HEAP_KEEP", nullptr);

    // 1. poolKeepBytes() is forced to 0 under HM_LOW_MEM=1 even when HM_POOL_KEEP_MB=64.
    CHECK_EQ(poolKeepBytes(), 0ull);

    // 2. Gpu in low-mem mode disables RT cache and uses 512 KiB slabs with keepEmpty=0 (empty slabs close immediately).
    {
        auto pt = std::make_unique<PurgeableTransport>(std::make_unique<FakeGpu>(true));
        PurgeableTransport* rawT = pt.get();
        Gpu gpu(std::move(pt));
        CHECK(gpu.lowMem());
        CHECK_EQ(gpu.boCache().limitBytes, 0ull);
        CHECK_EQ(gpu.heap().keepEmpty, 0u);
        CHECK_EQ(gpu.heap().slabBytes, 512ull << 10);
        CHECK_EQ(gpu.heap().maxBlock, 256ull << 10);

        std::string why;
        {
            auto b1 = newBuffer(gpu, 64ull << 10, &why);
            CHECK(b1 != nullptr && b1->heaped());
            CHECK_EQ(gpu.heapStats().slabs, 1ull);
        }
        // Empty slab closed immediately on last block release (0 idle slabs retained).
        CHECK_EQ(gpu.heapStats().slabs, 0ull);
        CHECK_EQ(rawT->liveBuffers(), 0u);
    }

    // 3. With HM_HEAP_KEEP=1 under HM_LOW_MEM=1, 1 empty slab is kept AND marked Volatile; restoring NonVolatile
    // reuses it, and simulated kernel Empty reclaim causes heapTake() to retire it and allocate a fresh slab cleanly.
    {
        ScopedEnv eKeep1("HM_HEAP_KEEP", "1");
        auto pt = std::make_unique<PurgeableTransport>(std::make_unique<FakeGpu>(true));
        PurgeableTransport* rawT = pt.get();
        Gpu gpu(std::move(pt));
        CHECK_EQ(gpu.heap().keepEmpty, 1u);

        std::string why;
        uint32_t firstHandle = 0;
        {
            auto b1 = newBuffer(gpu, 64ull << 10, &why);
            CHECK(b1 != nullptr && b1->heaped());
            firstHandle = b1->bo().handle();
        }
        CHECK_EQ(gpu.heapStats().slabs, 1ull);
        CHECK(rawT->volatileCalls >= 1u);
        CHECK_EQ(rawT->volatileCount(), 1u);

        // Reuse while still backed (NonVolatile restore succeeds and hands back the same slab).
        {
            auto b2 = newBuffer(gpu, 64ull << 10, &why);
            CHECK(b2 != nullptr && b2->heaped());
            CHECK_EQ(b2->bo().handle(), firstHandle);
            CHECK(b2->contents() != nullptr);
            CHECK(rawT->restoreCalls >= 1u);
        }
        CHECK_EQ(rawT->volatileCount(), 1u);

        // Simulate kernel idle BO reclaim (Volatile -> Empty); next allocation discards the purged slab cleanly.
        CHECK_EQ(rawT->reclaimAllVolatile(), 1u);
        {
            auto b3 = newBuffer(gpu, 64ull << 10, &why);
            CHECK(b3 != nullptr && b3->heaped());
            CHECK(b3->contents() != nullptr);
            CHECK(rawT->emptyRestores >= 1u);
        }
        CHECK_EQ(gpu.heapTrim(true), 512ull << 10);
        CHECK_EQ(gpu.heapStats().slabs, 0ull);
    }

    // 4. CommandQueue under HM_LOW_MEM=1 caps freeBuffers_ at 1 slab (256 KiB), marks idle slab/stream BOs Volatile,
    // recovers cleanly from kernel reclaim, and drops all idle stream BOs on trim(true).
    {
        auto pt = std::make_unique<PurgeableTransport>(std::make_unique<FakeGpu>(true));
        PurgeableTransport* rawT = pt.get();
        Gpu gpu(std::move(pt));
        std::string why;
        auto q = CommandQueue::make(gpu, &why);
        CHECK(q != nullptr);

        // Return 3 x 256 KiB slabs: HM_LOW_MEM caps retention to 1 slab (256 KiB) and marks it Volatile.
        std::vector<std::shared_ptr<Buffer>> slabs;
        for (int i = 0; i < 3; i++) {
            auto s = newBuffer(gpu, 256ull << 10, &why, kPoolPieces);
            CHECK(s != nullptr && !s->heaped());
            slabs.push_back(std::move(s));
        }
        q->giveSlabs(&slabs);
        CHECK(q->freeBytes() <= (256ull << 10));
        CHECK_EQ(q->freeBytes(), 256ull << 10);
        CHECK(rawT->volatileCount() >= 1u);

        // Reclaim the Volatile idle slab in kernel; takeSlab() must discard it and allocate a valid fresh slab.
        CHECK(rawT->reclaimAllVolatile() >= 1u);
        auto freshSlab = q->takeSlab(256ull << 10, &why, true);
        CHECK(freshSlab != nullptr && freshSlab->contents() != nullptr);
        freshSlab.reset();

        // Submit 4 command buffers and verify trim(false) bounds idle_ to <= 1 Volatile stream BO and trim(true) to 0.
        auto src = newBuffer(gpu, 4096, &why);
        auto dst = newBuffer(gpu, 4096, &why);
        for (int i = 0; i < 4; i++) {
            auto cb = q->commandBuffer();
            CHECK(cb->copy(*src, 0, *dst, 0, 4096));
            cb->commit();
            cb->waitUntilCompleted();
            CHECK(cb->status() == CommandBuffer::kCompleted);
        }
        (void)q->trim(false);
        CHECK(q->idleCommandBuffers() <= 1u);
        if (q->idleCommandBuffers() == 1u) {
            CHECK(rawT->volatileCount() >= 1u);
            // Reclaim idle command BO -> next commit must still succeed cleanly!
            (void)rawT->reclaimAllVolatile();
            auto cb = q->commandBuffer();
            CHECK(cb->copy(*src, 0, *dst, 0, 4096));
            cb->commit();
            cb->waitUntilCompleted();
            CHECK(cb->status() == CommandBuffer::kCompleted);
        }
        (void)q->trim(true);
        CHECK_EQ(q->idleCommandBuffers(), 0u);
        CHECK_EQ(q->freeBytes(), 0ull);
    }
}
