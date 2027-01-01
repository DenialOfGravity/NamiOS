// Focused host unit tests for GPU-55 Stage 3b:
//   1. Davinci stitched-library disk cache (round-trip save/load, memo vs disk hit, changed-key miss,
//      sharded + flat layout, seed fallback, and checksum/magic/truncation corruption rejection) + MTLB builder.
//   2. Indirect Command Buffer (G3.4) GPU-buffer slot reset/copy via FakeGpu and execution-range clamping.
// SPDX-License-Identifier: MIT
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include "hakios-metal/hakios_metal.h"
#include "hakios-metal/metallib.hpp"
#include "test.hpp"

extern "C" {
struct hakios_metal_stitch_fn {
    const char* name;
    uint8_t mtlb_type;
    const void* bitcode;
    size_t bitcode_size;
};
size_t hakios_metal_stitch_cache_load(const void* key_data, size_t key_len, void** out_data);
int    hakios_metal_stitch_cache_save(const void* key_data, size_t key_len, const void* metallib_data, size_t metallib_len);
void   hakios_metal_stitch_cache_totals(unsigned long long out[4]);
void   hakios_metal_stitch_cache_clear_memo(void);
size_t hakios_metal_stitch_build_mtlb(const struct hakios_metal_stitch_fn* fns, size_t count, void** out_mtlb);
}

namespace hakios::metal::comp {
std::string cacheSealed(std::string blob);
}

namespace {

struct ScopedEnv {
    const char* name;
    bool had = false;
    std::string prev;
    ScopedEnv(const char* n, const char* val) : name(n) {
        if (const char* e = getenv(name)) {
            had = true;
            prev = e;
        }
        if (val != nullptr) setenv(name, val, 1);
        else unsetenv(name);
    }
    ~ScopedEnv() {
        if (had) setenv(name, prev.c_str(), 1);
        else unsetenv(name);
    }
};

void rmTree(const std::string& path) {
    struct stat st;
    if (lstat(path.c_str(), &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        DIR* d = opendir(path.c_str());
        if (d != nullptr) {
            for (dirent* e; (e = readdir(d)) != nullptr;) {
                if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
                rmTree(path + "/" + e->d_name);
            }
            closedir(d);
        }
        rmdir(path.c_str());
    } else {
        unlink(path.c_str());
    }
}

std::string findFirstFileWithSuffix(const std::string& dir, const std::string& suffix) {
    DIR* d = opendir(dir.c_str());
    if (d == nullptr) return {};
    std::string found;
    for (dirent* e; (e = readdir(d)) != nullptr;) {
        const std::string n = e->d_name;
        if (n == "." || n == "..") continue;
        const std::string full = dir + "/" + n;
        struct stat st;
        if (stat(full.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
            found = findFirstFileWithSuffix(full, suffix);
            if (!found.empty()) break;
        } else if (n.size() >= suffix.size() && n.compare(n.size() - suffix.size(), suffix.size(), suffix) == 0) {
            found = full;
            break;
        }
    }
    closedir(d);
    return found;
}

std::vector<uint8_t> makeRawBitcode(uint8_t tagByte, size_t extraBytes) {
    std::vector<uint8_t> bc(4 + extraBytes);
    bc[0] = 'B';
    bc[1] = 'C';
    bc[2] = 0xc0;
    bc[3] = 0xde;
    for (size_t i = 0; i < extraBytes; i++) bc[4 + i] = uint8_t(tagByte + i);
    return bc;
}

std::vector<uint8_t> makeWrappedBitcode(uint8_t tagByte, size_t extraBytes) {
    std::vector<uint8_t> raw = makeRawBitcode(tagByte, extraBytes);
    std::vector<uint8_t> out(20 + raw.size());
    const uint32_t hdr[5] = {0x0b17c0deu, 0u, 0x14u, uint32_t(raw.size()), 0xffffffffu};
    memcpy(out.data(), hdr, sizeof(hdr));
    memcpy(out.data() + 20, raw.data(), raw.size());
    return out;
}

}  // namespace

TEST(stitch_mtlb_build_and_parse) {
    const std::vector<uint8_t> bcVis = makeRawBitcode(0x11, 32);
    const std::vector<uint8_t> bcFrag = makeWrappedBitcode(0x42, 48);

    hakios_metal_stitch_fn fns[2] = {
        {"stitched_glass_fn", 4, bcVis.data(), bcVis.size()},
        {"stitched_frag_fn", 1, bcFrag.data(), bcFrag.size()},
    };
    void* mtlb = nullptr;
    const size_t len = hakios_metal_stitch_build_mtlb(fns, 2, &mtlb);
    CHECK(len > 0x58);
    CHECK(mtlb != nullptr);

    hakios::metal::MetalLibrary lib;
    CHECK(lib.parse(static_cast<const uint8_t*>(mtlb), len));
    CHECK_EQ(lib.functions().size(), 2u);

    const hakios::metal::MetalFunction* f0 = lib.find("stitched_glass_fn");
    CHECK(f0 != nullptr);
    if (f0 != nullptr) {
        CHECK_EQ(f0->type, hakios::metal::MetalFunction::kVisible);
        const uint8_t* bytes = nullptr;
        uint64_t blen = 0;
        CHECK(lib.bitcode(*f0, &bytes, &blen));
        CHECK_EQ(blen, bcVis.size());
        CHECK(memcmp(bytes, bcVis.data(), bcVis.size()) == 0);
    }

    const hakios::metal::MetalFunction* f1 = lib.find("stitched_frag_fn");
    CHECK(f1 != nullptr);
    if (f1 != nullptr) {
        CHECK_EQ(f1->type, hakios::metal::MetalFunction::kFragment);
        const uint8_t* bytes = nullptr;
        uint64_t blen = 0;
        CHECK(lib.bitcode(*f1, &bytes, &blen));
        CHECK_EQ(blen, bcFrag.size() - 20);
        CHECK(memcmp(bytes, bcFrag.data() + 20, bcFrag.size() - 20) == 0);
    }
    free(mtlb);

    // Invalid inputs refused cleanly
    const uint8_t badMagic[8] = {'N', 'O', 'P', 'E', 1, 2, 3, 4};
    hakios_metal_stitch_fn badFn = {"bad", 4, badMagic, sizeof(badMagic)};
    void* badOut = nullptr;
    CHECK_EQ(hakios_metal_stitch_build_mtlb(&badFn, 1, &badOut), 0u);
    CHECK(badOut == nullptr);
}

TEST(stitch_cache_round_trip_and_miss) {
    char tmpl[] = "/tmp/hm-stitch-test-XXXXXX";
    char* dir = mkdtemp(tmpl);
    CHECK(dir != nullptr);
    if (dir == nullptr) return;

    const std::vector<uint8_t> bc = makeRawBitcode(0x2a, 64);
    hakios_metal_stitch_fn fn = {"icon_glass_stitch", 4, bc.data(), bc.size()};
    void* mtlb = nullptr;
    const size_t mtlbLen = hakios_metal_stitch_build_mtlb(&fn, 1, &mtlb);
    CHECK(mtlb != nullptr && mtlbLen > 0x58);

    const std::string keyA = "HMST1:graph=icon_glass:attr=AlwaysInline:node0=tint(I0):out=0";
    const std::string keyB = "HMST1:graph=icon_glass:attr=AlwaysInline:node0=blur(I0):out=0";

    for (int sharded = 0; sharded <= 1; sharded++) {
        const std::string sub = std::string(dir) + (sharded ? "/sharded" : "/flat");
        mkdir(sub.c_str(), 0755);
        ScopedEnv envCache("HAKIOS_METAL_CACHE", sub.c_str());
        ScopedEnv envSeed("HAKIOS_METAL_CACHE_SEED", nullptr);
        ScopedEnv envShard("HM_CACHE_SHARD", sharded ? "1" : "0");
        ScopedEnv envOn("HM_STITCH_CACHE", "1");
        hakios_metal_stitch_cache_clear_memo();

        unsigned long long t0[4] = {}, t1[4] = {};
        hakios_metal_stitch_cache_totals(t0);

        // Cold miss
        void* loaded = nullptr;
        CHECK_EQ(hakios_metal_stitch_cache_load(keyA.data(), keyA.size(), &loaded), 0u);
        CHECK(loaded == nullptr);

        // Save
        CHECK_EQ(hakios_metal_stitch_cache_save(keyA.data(), keyA.size(), mtlb, mtlbLen), 0);

        // Warm RAM memo hit
        const size_t memoLen = hakios_metal_stitch_cache_load(keyA.data(), keyA.size(), &loaded);
        CHECK_EQ(memoLen, mtlbLen);
        CHECK(loaded != nullptr && memcmp(loaded, mtlb, mtlbLen) == 0);
        free(loaded);
        loaded = nullptr;

        // Clear RAM memo to simulate fresh process launch (e.g. iconservicesagent) -> disk hit
        hakios_metal_stitch_cache_clear_memo();
        const size_t diskLen = hakios_metal_stitch_cache_load(keyA.data(), keyA.size(), &loaded);
        CHECK_EQ(diskLen, mtlbLen);
        CHECK(loaded != nullptr && memcmp(loaded, mtlb, mtlbLen) == 0);
        if (loaded != nullptr) {
            hakios::metal::MetalLibrary parsed;
            CHECK(parsed.parse(static_cast<const uint8_t*>(loaded), diskLen));
            CHECK(parsed.find("icon_glass_stitch") != nullptr);
            free(loaded);
            loaded = nullptr;
        }

        // Changed graph key must miss
        CHECK_EQ(hakios_metal_stitch_cache_load(keyB.data(), keyB.size(), &loaded), 0u);
        CHECK(loaded == nullptr);

        hakios_metal_stitch_cache_totals(t1);
        CHECK(t1[0] >= t0[0] + 1);  // memo hit
        CHECK(t1[1] >= t0[1] + 1);  // disk hit
        CHECK(t1[2] >= t0[2] + 2);  // cold miss + changed-key miss
    }

    // HM_STITCH_CACHE=0 disables cache completely
    {
        const std::string sub = std::string(dir) + "/flat";
        ScopedEnv envCache("HAKIOS_METAL_CACHE", sub.c_str());
        ScopedEnv envOn("HM_STITCH_CACHE", "0");
        hakios_metal_stitch_cache_clear_memo();
        void* loaded = nullptr;
        CHECK_EQ(hakios_metal_stitch_cache_load(keyA.data(), keyA.size(), &loaded), 0u);
        CHECK_EQ(hakios_metal_stitch_cache_save(keyA.data(), keyA.size(), mtlb, mtlbLen), -1);
    }

    // Seed fallback when writable cache is empty
    {
        const std::string emptyW = std::string(dir) + "/empty_writable";
        const std::string seedDir = std::string(dir) + "/flat";
        mkdir(emptyW.c_str(), 0755);
        ScopedEnv envCache("HAKIOS_METAL_CACHE", emptyW.c_str());
        ScopedEnv envSeed("HAKIOS_METAL_CACHE_SEED", seedDir.c_str());
        ScopedEnv envOn("HM_STITCH_CACHE", "1");
        hakios_metal_stitch_cache_clear_memo();
        void* loaded = nullptr;
        const size_t seedLen = hakios_metal_stitch_cache_load(keyA.data(), keyA.size(), &loaded);
        CHECK_EQ(seedLen, mtlbLen);
        CHECK(loaded != nullptr && memcmp(loaded, mtlb, mtlbLen) == 0);
        free(loaded);
    }

    free(mtlb);
    rmTree(dir);
}

TEST(stitch_cache_corruption_rejection) {
    char tmpl[] = "/tmp/hm-stitch-corrupt-XXXXXX";
    char* dir = mkdtemp(tmpl);
    CHECK(dir != nullptr);
    if (dir == nullptr) return;

    ScopedEnv envCache("HAKIOS_METAL_CACHE", dir);
    ScopedEnv envSeed("HAKIOS_METAL_CACHE_SEED", nullptr);
    ScopedEnv envShard("HM_CACHE_SHARD", "0");
    ScopedEnv envOn("HM_STITCH_CACHE", "1");
    hakios_metal_stitch_cache_clear_memo();

    const std::vector<uint8_t> bc = makeRawBitcode(0x77, 40);
    hakios_metal_stitch_fn fn = {"corrupt_check_fn", 4, bc.data(), bc.size()};
    void* mtlb = nullptr;
    const size_t mtlbLen = hakios_metal_stitch_build_mtlb(&fn, 1, &mtlb);
    CHECK(mtlb != nullptr && mtlbLen > 0x58);

    const std::string key = "HMST1:corrupt_test_key";
    CHECK_EQ(hakios_metal_stitch_cache_save(key.data(), key.size(), mtlb, mtlbLen), 0);

    const std::string file = findFirstFileWithSuffix(std::string(dir) + "/stitch", ".stitch");
    CHECK(!file.empty());

    // 1. Flip 1 bit inside payload -> checksum mismatch rejected
    {
        FILE* f = fopen(file.c_str(), "r+b");
        CHECK(f != nullptr);
        if (f != nullptr) {
            fseek(f, 20, SEEK_SET);
            int ch = fgetc(f);
            fseek(f, 20, SEEK_SET);
            fputc(ch ^ 0x01, f);
            fclose(f);
        }
        hakios_metal_stitch_cache_clear_memo();
        unsigned long long before[4] = {}, after[4] = {};
        hakios_metal_stitch_cache_totals(before);
        void* loaded = nullptr;
        CHECK_EQ(hakios_metal_stitch_cache_load(key.data(), key.size(), &loaded), 0u);
        CHECK(loaded == nullptr);
        hakios_metal_stitch_cache_totals(after);
        CHECK(after[3] >= before[3] + 1);
    }

    // 2. Truncated file -> rejected
    {
        FILE* f = fopen(file.c_str(), "wb");
        CHECK(f != nullptr);
        if (f != nullptr) {
            const char tiny[8] = {'H', 'M', 'S', 'L', 1, 0, 0, 0};
            fwrite(tiny, 1, sizeof(tiny), f);
            fclose(f);
        }
        hakios_metal_stitch_cache_clear_memo();
        void* loaded = nullptr;
        CHECK_EQ(hakios_metal_stitch_cache_load(key.data(), key.size(), &loaded), 0u);
        CHECK(loaded == nullptr);
    }

    // 3. Valid outer checksum seal but non-MTLB payload magic -> rejected
    {
        std::string fake(16 + 32, '\0');
        const uint32_t hdr[4] = {0x4c534d48u, 1u, 32u, 0u};
        memcpy(fake.data(), hdr, sizeof(hdr));
        memcpy(fake.data() + 16, "JUNK", 4);
        const std::string sealed = hakios::metal::comp::cacheSealed(std::move(fake));
        FILE* f = fopen(file.c_str(), "wb");
        CHECK(f != nullptr);
        if (f != nullptr) {
            fwrite(sealed.data(), 1, sealed.size(), f);
            fclose(f);
        }
        hakios_metal_stitch_cache_clear_memo();
        void* loaded = nullptr;
        CHECK_EQ(hakios_metal_stitch_cache_load(key.data(), key.size(), &loaded), 0u);
        CHECK(loaded == nullptr);
    }

    // 4. Re-saving overwrites corrupted file atomically and restores clean hit
    CHECK_EQ(hakios_metal_stitch_cache_save(key.data(), key.size(), mtlb, mtlbLen), 0);
    hakios_metal_stitch_cache_clear_memo();
    void* recovered = nullptr;
    CHECK_EQ(hakios_metal_stitch_cache_load(key.data(), key.size(), &recovered), mtlbLen);
    CHECK(recovered != nullptr && memcmp(recovered, mtlb, mtlbLen) == 0);
    free(recovered);

    // 5. Reject saving non-MTLB garbage
    const char junk[16] = "NOT_A_METALLIB!";
    CHECK_EQ(hakios_metal_stitch_cache_save(key.data(), key.size(), junk, sizeof(junk)), -1);

    free(mtlb);
    rmTree(dir);
}

TEST(icb_gpu_buffer_reset_copy_and_indirect_range) {
    hakios_metal_device* dev = hakios_metal_open_fake();
    CHECK(dev != nullptr);
    if (dev == nullptr) return;
    hakios_metal_queue* q = hakios_metal_queue_new(dev);
    CHECK(q != nullptr);

    // Simulate a 4-slot ICB backing buffer (256 B per slot) and verify GPU blit copy + reset on FakeGpu
    constexpr size_t kSlotBytes = 256;
    constexpr size_t kSlots = 4;
    hakios_metal_buffer* srcIcb = hakios_metal_buffer_new(dev, kSlotBytes * kSlots);
    hakios_metal_buffer* dstIcb = hakios_metal_buffer_new(dev, kSlotBytes * kSlots);
    hakios_metal_buffer* rangeBuf = hakios_metal_buffer_new(dev, 64);
    CHECK(srcIcb != nullptr && dstIcb != nullptr && rangeBuf != nullptr);

    auto* srcBytes = static_cast<uint8_t*>(hakios_metal_buffer_contents(srcIcb));
    auto* dstBytes = static_cast<uint8_t*>(hakios_metal_buffer_contents(dstIcb));
    memset(srcBytes, 0, kSlotBytes * kSlots);
    memset(dstBytes, 0, kSlotBytes * kSlots);
    for (size_t s = 0; s < kSlots; s++) {
        uint32_t* w = reinterpret_cast<uint32_t*>(srcBytes + s * kSlotBytes);
        w[0] = (s == 0 || s == 2) ? 1u : 2u;  // draw vs drawIndexed command_kind
        w[1] = uint32_t(0x1000u + s);
        w[2] = uint32_t(3u * (s + 1));        // vertex/index count
    }

    // Write indirect execution range {location=1, length=10} at offset 16 (clamped to kSlots-1 = 3)
    struct ExecRange { uint32_t location; uint32_t length; };
    const ExecRange rIn{1u, 10u};
    memcpy(static_cast<uint8_t*>(hakios_metal_buffer_contents(rangeBuf)) + 16, &rIn, sizeof(rIn));

    // GPU copy slots [1..3) -> dst [2..4), then GPU reset src [1..3)
    hakios_metal_cb* cb = hakios_metal_cb_new(q);
    CHECK(cb != nullptr);
    CHECK_EQ(hakios_metal_cb_copy(cb, srcIcb, 1 * kSlotBytes, dstIcb, 2 * kSlotBytes, 2 * kSlotBytes), 0);
    CHECK_EQ(hakios_metal_cb_fill(cb, srcIcb, 1 * kSlotBytes, 2 * kSlotBytes, 0), 0);
    hakios_metal_cb_commit(cb, nullptr, nullptr);
    hakios_metal_cb_wait(cb);
    CHECK_EQ(hakios_metal_cb_status(cb), HAKIOS_METAL_COMPLETED);

    // Verify dst slots 2 & 3 received src slots 1 & 2 intact, and src slots 1 & 2 were zeroed
    const uint32_t* dst2 = reinterpret_cast<const uint32_t*>(dstBytes + 2 * kSlotBytes);
    const uint32_t* dst3 = reinterpret_cast<const uint32_t*>(dstBytes + 3 * kSlotBytes);
    CHECK_EQ(dst2[0], 2u);
    CHECK_EQ(dst2[1], 0x1001u);
    CHECK_EQ(dst2[2], 6u);
    CHECK_EQ(dst3[0], 1u);
    CHECK_EQ(dst3[1], 0x1002u);
    CHECK_EQ(dst3[2], 9u);

    const uint32_t* src0 = reinterpret_cast<const uint32_t*>(srcBytes + 0 * kSlotBytes);
    const uint32_t* src1 = reinterpret_cast<const uint32_t*>(srcBytes + 1 * kSlotBytes);
    const uint32_t* src2 = reinterpret_cast<const uint32_t*>(srcBytes + 2 * kSlotBytes);
    const uint32_t* src3 = reinterpret_cast<const uint32_t*>(srcBytes + 3 * kSlotBytes);
    CHECK_EQ(src0[1], 0x1000u);
    CHECK_EQ(src1[0], 0u);
    CHECK_EQ(src1[1], 0u);
    CHECK_EQ(src2[0], 0u);
    CHECK_EQ(src2[1], 0u);
    CHECK_EQ(src3[1], 0x1003u);

    // Verify indirect range buffer read + clamping math
    ExecRange rOut{0, 0};
    const void* ptr = hakios_metal_buffer_read(rangeBuf, 16, sizeof(rOut), &rOut);
    CHECK(ptr != nullptr);
    if (ptr != nullptr && ptr != &rOut) memcpy(&rOut, ptr, sizeof(rOut));
    CHECK_EQ(rOut.location, 1u);
    CHECK_EQ(rOut.length, 10u);
    const size_t clamped = rOut.location < kSlots ? std::min<size_t>(rOut.length, kSlots - rOut.location) : 0;
    CHECK_EQ(clamped, 3u);

    hakios_metal_cb_free(cb);
    hakios_metal_buffer_free(rangeBuf);
    hakios_metal_buffer_free(dstIcb);
    hakios_metal_buffer_free(srcIcb);
    hakios_metal_queue_free(q);
    hakios_metal_close(dev);
}
