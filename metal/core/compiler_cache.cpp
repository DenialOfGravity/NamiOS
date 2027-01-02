// Stage disk cache, async writer, in-memory memo, and manifest (split from compiler.cpp, GPU-38).
// SPDX-License-Identifier: MIT
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

#include "compiler_internal.hpp"
#include "hakios-metal/a6xx.hpp"

#ifndef HAKIOS_METAL_CACHE_FORMAT
#define HAKIOS_METAL_CACHE_FORMAT 12  // 2: hm-int3; 3: hm-int4; 4: GPU-18 (dense UBO compaction); 5: DSP-14 (KernelTexture::lutBuffer + GammaLUTs TP R16Uint lowering); 6: GPU-21 (FS varyingNames for by-name [[user(...)]]/generated(...) linkage); 7: GPU-26 (native in-place YCbCr format 500 + P010 NIR lowering); 8: GPU-03 (A620 reg_size_vec4=64 + Kernel::hasBarrier); 9: GPU-33 (Resource::reads + attributeReaches); 10: GPU-50 (checksum, AIR front end, fine derivatives, padded colour outputs) + GPU-47 (HM_SCALAR_ALU by default); 11: GPU-55 Stage 2a (Kernel::threadgroupBasesUbo, numThreadgroupArgs, image/FP32 atomics, simd rotate/fill); 12: GPU-55 Stage 2b (Kernel::bindlessTex/Samp/bindlessArrays, dual TEX+IBO)
#endif
#ifndef HAKIOS_METAL_MESA_ID
#define HAKIOS_METAL_MESA_ID "unknown-mesa"
#endif
#define HM_STR2(x) #x
#define HM_STR(x) HM_STR2(x)

// Outside the Mesa guard: it needs no compiler, and tests/compiler_test.cpp links against it without MESA=1 (SYS-48).
namespace hakios::metal::comp {
// (GPU-50 B32, davinci be608ee6) A cache file ends in a checksum of all before it. The files are written without fsync, so
// a panic can leave one of the right size with other bytes in it, and one whose tables still parse would run as a wrong
// shader. Checked by whatever parses a blob; a wrong one is a miss, compiled again and written over.
uint64_t cacheChecksum(const char* p, size_t n) {
    uint64_t h = 0x9e3779b97f4a7c15ull ^ n;
    while (n >= 8) {
        uint64_t v;
        memcpy(&v, p, 8);
        h = (h ^ v) * 0xff51afd7ed558ccdull;
        h ^= h >> 32;
        p += 8, n -= 8;
    }
    uint64_t v = 0;
    if (n != 0) memcpy(&v, p, n);
    h = (h ^ v) * 0xc4ceb9fe1a85ec53ull;
    return h ^ (h >> 29);
}
std::string cacheSealed(std::string blob) {
    const uint64_t sum = cacheChecksum(blob.data(), blob.size());
    blob.append(reinterpret_cast<const char*>(&sum), sizeof(sum));
    return blob;
}
size_t cacheSealedSize(const char* data, size_t size) {
    uint64_t sum = 0;
    if (data == nullptr || size < sizeof(sum)) return 0;
    const size_t n = size - sizeof(sum);
    memcpy(&sum, data + n, sizeof(sum));
    return sum == cacheChecksum(data, n) ? n : 0;
}
size_t cacheSealedSize(const std::string& blob) {
    return cacheSealedSize(blob.data(), blob.size());
}

// What the compiler is, for the cache's key (shared across MESA=1 and non-Mesa builds).
const char* const kCacheFormat = "hm-stage-format " HM_STR(HAKIOS_METAL_CACHE_FORMAT) " mesa " HAKIOS_METAL_MESA_ID;
#ifdef HAKIOS_METAL_CACHE_BUILD
const char* const kCacheBuild = HAKIOS_METAL_CACHE_BUILD;
#else
const char* const kCacheBuild = __DATE__ " " __TIME__;
#endif
const char* cacheKeyText() {
    static const char* key = [] {
        const char* e = getenv("HM_CACHE_KEY");
        return e != nullptr && strcmp(e, "build") == 0 ? kCacheBuild : kCacheFormat;
    }();
    return key;
}

// Mixes Stage/Kernel sizes, iboBase, chipId, codegenFlags, and (for A7xx) explicit (chipGen, gen)
// into a stage/kernel cache key hash. Preserves A6xx (chipGen == 6, including Pixel 5 A620) hashes
// 100% bit-for-bit while guaranteeing A6xx and A7xx binaries never collide in shared caches.
void mixChipIntoStageKey(Hash128& h, uint32_t iboBase, uint32_t flags, const a6xx::ChipInfo& c) {
    const uint32_t layout[5] = {uint32_t(sizeof(Stage)), uint32_t(sizeof(Kernel)), iboBase, c.chipId, flags};
    h.mix(layout, sizeof(layout));
    if (a6xx::isA7xx(c)) {
        static const char kA7GenTag[5] = {'a', '7', 'g', 'e', 'n'};
        const uint32_t genPair[2] = {c.chipGen, c.gen};
        h.mix(kA7GenTag, sizeof(kA7GenTag));
        h.mix(genPair, sizeof(genPair));
    }
}

// --- (GPU-55) Davinci stitched-library disk cache & thin MTLB builder (outside MESA guard) ---------------
namespace {

constexpr uint32_t kStitchCacheMagic = 0x4c534d48u;  // "HMSL"
constexpr uint32_t kStitchCacheVersion = 1u;
const char* const kStitchCacheSalt = "hm-stitch-v1 fmt " HM_STR(HAKIOS_METAL_CACHE_FORMAT) " mesa " HAKIOS_METAL_MESA_ID;

struct StitchHash128 {
    uint64_t h[2] = {0xcbf29ce484222325ull, 0x84222325cbf29ce4ull};
    void mix(const void* p, size_t n) {
        const auto* b = static_cast<const uint8_t*>(p);
        for (size_t i = 0; i < n; i++) {
            h[0] = (h[0] ^ b[i]) * 0x100000001b3ull;
            h[1] = (h[1] ^ b[i]) * 0x1000193ull + (h[1] >> 29);
        }
    }
    std::string hex() const {
        char t[40];
        snprintf(t, sizeof(t), "%016llx%016llx", (unsigned long long)h[0], (unsigned long long)h[1]);
        return t;
    }
};

static bool stitchEnvOn(const char* name, bool fallback) {
    const char* e = getenv(name);
    return e == nullptr || e[0] == '\0' ? fallback : atoi(e) != 0;
}

static bool stitchShardOn() {
#ifdef HAKIOS_METAL_NATIVE_ADRENO
    return stitchEnvOn("HM_CACHE_SHARD", true);
#else
    return stitchEnvOn("HM_CACHE_SHARD", false);
#endif
}

static void stitchMkdirSticky(const std::string& p) {
    if (mkdir(p.c_str(), 01777) == 0) {
        (void)chmod(p.c_str(), 01777);
    }
}

static std::string stitchWritableDir() {
    if (!stitchEnvOn("HM_STITCH_CACHE", true)) return {};
    const char* dir = getenv("HAKIOS_METAL_CACHE");
    if (dir != nullptr && dir[0] != '\0') return std::string(dir) + "/stitch";
#ifdef HAKIOS_METAL_NATIVE_ADRENO
    return "/var/local/hmetal/cache/stitch";
#else
    return {};
#endif
}

static std::string stitchKeyHex(const void* keyData, size_t keyLen) {
    StitchHash128 h;
    h.mix(kStitchCacheSalt, strlen(kStitchCacheSalt));
    const uint64_t len64 = uint64_t(keyLen);
    h.mix(&len64, sizeof(len64));
    h.mix(keyData, keyLen);
    return h.hex();
}

static bool stitchPayloadMagicOk(const uint8_t* p, size_t n) {
    if (p == nullptr || n < 4) return false;
    if (memcmp(p, "MTLB", 4) == 0) return true;
    // Universal metallib (big-endian 0xCAFEBABE)
    if (p[0] == 0xca && p[1] == 0xfe && p[2] == 0xba && p[3] == 0xbe) return true;
    return false;
}

struct StitchCacheState {
    std::mutex lock;
    std::unordered_map<std::string, std::string> memo;
    std::deque<std::string> order;
    size_t memoBytes = 0;
    std::atomic<uint64_t> totals[4]{};  // [0] memo hits, [1] disk hits, [2] misses, [3] corrupted
};

static StitchCacheState& stitchState() {
    static auto* s = new StitchCacheState;
    return *s;
}

static size_t stitchMemoLimit() {
    if (const char* e = getenv("HM_STITCH_MEMO_MB"); e != nullptr && e[0] != '\0') {
        return size_t(std::max(0, atoi(e))) << 20;
    }
    return (stitchEnvOn("HM_LOW_MEM", false) ? size_t(1) : size_t(8)) << 20;
}

static void stitchMemoPut(const std::string& hex, const std::string& payload) {
    const size_t limit = stitchMemoLimit();
    if (payload.empty() || payload.size() > limit) return;
    StitchCacheState& s = stitchState();
    std::lock_guard<std::mutex> g(s.lock);
    auto existing = s.memo.find(hex);
    if (existing != s.memo.end()) {
        s.memoBytes -= existing->second.size();
        existing->second = payload;
        s.memoBytes += existing->second.size();
    } else {
        s.memoBytes += payload.size();
        s.memo.emplace(hex, payload);
        s.order.push_back(hex);
    }
    while (s.memoBytes > limit && !s.order.empty()) {
        auto it = s.memo.find(s.order.front());
        if (it != s.memo.end()) {
            s.memoBytes -= it->second.size();
            s.memo.erase(it);
        }
        s.order.pop_front();
    }
}

static bool stitchWriteAtomic(const std::string& path, const std::string& data) {
    static std::atomic<uint64_t> seq{0};
    const size_t slash = path.rfind('/');
    if (slash != std::string::npos) {
        const std::string parent = path.substr(0, slash);
        struct stat pst;
        if (stat(parent.c_str(), &pst) != 0) stitchMkdirSticky(parent);
    }
    const std::string tmp = path + ".tmp." + std::to_string(getpid()) + "." + std::to_string(seq.fetch_add(1, std::memory_order_relaxed));
    FILE* f = fopen(tmp.c_str(), "wb");
    if (f == nullptr) return false;
    (void)fchmod(fileno(f), 0644);
    const bool ok = fwrite(data.data(), 1, data.size(), f) == data.size();
    fclose(f);
    if (!ok || rename(tmp.c_str(), path.c_str()) != 0) {
        remove(tmp.c_str());
        return false;
    }
    return true;
}

static bool stitchReadSealedFile(const std::string& path, std::string* outPayload, bool* wasCorrupt) {
    FILE* f = fopen(path.c_str(), "rb");
    if (f == nullptr) return false;
    struct stat st;
    if (fstat(fileno(f), &st) != 0 || !S_ISREG(st.st_mode)) {
        fclose(f);
        return false;
    }
    std::string raw;
    char chunk[65536];
    for (size_t n; (n = fread(chunk, 1, sizeof(chunk), f)) > 0;) raw.append(chunk, n);
    fclose(f);
    const size_t bodySize = cacheSealedSize(raw);
    if (bodySize < 16) {
        if (wasCorrupt != nullptr) *wasCorrupt = true;
        return false;
    }
    uint32_t hdr[4] = {};
    memcpy(hdr, raw.data(), sizeof(hdr));
    if (hdr[0] != kStitchCacheMagic || hdr[1] != kStitchCacheVersion || hdr[2] == 0 ||
        size_t(hdr[2]) != bodySize - 16 || !stitchPayloadMagicOk(reinterpret_cast<const uint8_t*>(raw.data() + 16), hdr[2])) {
        if (wasCorrupt != nullptr) *wasCorrupt = true;
        return false;
    }
    outPayload->assign(raw.data() + 16, hdr[2]);
    return true;
}

static bool stitchLoadFromDir(const std::string& dir, const std::string& hex, std::string* outPayload, bool* wasCorrupt) {
    if (dir.empty() || hex.size() < 4) return false;
    const std::string file = hex + ".stitch";
    const std::string sharded = dir + "/" + hex.substr(0, 2) + "/" + file;
    const std::string flat = dir + "/" + file;
    if (stitchShardOn()) {
        if (stitchReadSealedFile(sharded, outPayload, wasCorrupt)) return true;
        return stitchReadSealedFile(flat, outPayload, wasCorrupt);
    }
    if (stitchReadSealedFile(flat, outPayload, wasCorrupt)) return true;
    return stitchReadSealedFile(sharded, outPayload, wasCorrupt);
}

// Standard FIPS 180-4 SHA-256 for genuine MTLB HASH tags (no external crypto dependency).
static void stitchSha256(const uint8_t* data, size_t len, uint8_t out[32]) {
    static constexpr uint32_t K[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
    };
    auto rotr = [](uint32_t x, unsigned n) -> uint32_t { return (x >> n) | (x << (32 - n)); };
    uint32_t h[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
    };
    auto process = [&](const uint8_t block[64]) {
        uint32_t w[64];
        for (int i = 0; i < 16; i++) {
            w[i] = (uint32_t(block[4 * i]) << 24) | (uint32_t(block[4 * i + 1]) << 16) |
                   (uint32_t(block[4 * i + 2]) << 8) | uint32_t(block[4 * i + 3]);
        }
        for (int i = 16; i < 64; i++) {
            const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; i++) {
            const uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            const uint32_t ch = (e & f) ^ ((~e) & g);
            const uint32_t t1 = hh + S1 + ch + K[i] + w[i];
            const uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t t2 = S0 + maj;
            hh = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    };
    size_t off = 0;
    while (len - off >= 64) {
        process(data + off);
        off += 64;
    }
    uint8_t tail[128] = {};
    const size_t rem = len - off;
    if (rem > 0) memcpy(tail, data + off, rem);
    tail[rem] = 0x80;
    const size_t padLen = rem < 56 ? 64 : 128;
    const uint64_t bits = uint64_t(len) * 8ull;
    for (int i = 0; i < 8; i++) tail[padLen - 1 - i] = uint8_t(bits >> (8 * i));
    process(tail);
    if (padLen == 128) process(tail + 64);
    for (int i = 0; i < 8; i++) {
        out[4 * i] = uint8_t(h[i] >> 24);
        out[4 * i + 1] = uint8_t(h[i] >> 16);
        out[4 * i + 2] = uint8_t(h[i] >> 8);
        out[4 * i + 3] = uint8_t(h[i]);
    }
}

static void appendLe16(std::string& s, uint16_t v) {
    const uint8_t b[2] = {uint8_t(v), uint8_t(v >> 8)};
    s.append(reinterpret_cast<const char*>(b), 2);
}
static void appendLe32(std::string& s, uint32_t v) {
    const uint8_t b[4] = {uint8_t(v), uint8_t(v >> 8), uint8_t(v >> 16), uint8_t(v >> 24)};
    s.append(reinterpret_cast<const char*>(b), 4);
}
static void appendLe64(std::string& s, uint64_t v) {
    appendLe32(s, uint32_t(v));
    appendLe32(s, uint32_t(v >> 32));
}
static void appendTag(std::string& s, const char fourcc[4], const void* data, uint16_t len) {
    s.append(fourcc, 4);
    appendLe16(s, len);
    s.append(static_cast<const char*>(data), len);
}

}  // namespace
}  // namespace hakios::metal::comp

extern "C" {

struct hakios_metal_stitch_fn {
    const char* name;
    uint8_t mtlb_type;
    const void* bitcode;
    size_t bitcode_size;
};

size_t hakios_metal_stitch_cache_load(const void* key_data, size_t key_len, void** out_data) {
    using namespace hakios::metal::comp;
    if (out_data != nullptr) *out_data = nullptr;
    if (key_data == nullptr || key_len == 0 || !stitchEnvOn("HM_STITCH_CACHE", true)) return 0;
    const std::string hex = stitchKeyHex(key_data, key_len);
    StitchCacheState& s = stitchState();
    {
        std::lock_guard<std::mutex> g(s.lock);
        auto it = s.memo.find(hex);
        if (it != s.memo.end()) {
            const size_t n = it->second.size();
            if (out_data != nullptr) {
                void* buf = malloc(n);
                if (buf == nullptr) return 0;
                memcpy(buf, it->second.data(), n);
                *out_data = buf;
            }
            s.totals[0].fetch_add(1, std::memory_order_relaxed);
            return n;
        }
    }
    std::string payload;
    bool corrupt = false;
    const std::string wdir = stitchWritableDir();
    bool hit = stitchLoadFromDir(wdir, hex, &payload, &corrupt);
    if (!hit) {
        const char* seed = getenv("HAKIOS_METAL_CACHE_SEED");
        for (const char* p = seed; !hit && p != nullptr && *p != '\0';) {
            const char* colon = strchr(p, ':');
            const std::string sd(p, colon != nullptr ? size_t(colon - p) : strlen(p));
            p = colon != nullptr ? colon + 1 : nullptr;
            if (!sd.empty()) hit = stitchLoadFromDir(sd + "/stitch", hex, &payload, &corrupt);
        }
    }
    if (corrupt) s.totals[3].fetch_add(1, std::memory_order_relaxed);
    if (!hit) {
        s.totals[2].fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    stitchMemoPut(hex, payload);
    const size_t n = payload.size();
    if (out_data != nullptr) {
        void* buf = malloc(n);
        if (buf == nullptr) return 0;
        memcpy(buf, payload.data(), n);
        *out_data = buf;
    }
    s.totals[1].fetch_add(1, std::memory_order_relaxed);
    return n;
}

int hakios_metal_stitch_cache_save(const void* key_data, size_t key_len, const void* metallib_data, size_t metallib_len) {
    using namespace hakios::metal::comp;
    if (key_data == nullptr || key_len == 0 || metallib_data == nullptr || metallib_len == 0 || metallib_len > 0x7fffffffu) {
        return -1;
    }
    if (!stitchEnvOn("HM_STITCH_CACHE", true)) return -1;
    if (!stitchPayloadMagicOk(static_cast<const uint8_t*>(metallib_data), metallib_len)) return -1;
    const std::string hex = stitchKeyHex(key_data, key_len);
    const std::string payload(static_cast<const char*>(metallib_data), metallib_len);
    stitchMemoPut(hex, payload);
    const std::string wdir = stitchWritableDir();
    if (wdir.empty()) return 0;
    stitchMkdirSticky(wdir);
    const std::string file = hex + ".stitch";
    const std::string path = stitchShardOn() ? (wdir + "/" + hex.substr(0, 2) + "/" + file) : (wdir + "/" + file);
    if (stitchShardOn()) stitchMkdirSticky(wdir + "/" + hex.substr(0, 2));
    std::string body;
    body.reserve(16 + metallib_len + 8);
    appendLe32(body, kStitchCacheMagic);
    appendLe32(body, kStitchCacheVersion);
    appendLe32(body, uint32_t(metallib_len));
    appendLe32(body, 0u);
    body.append(payload);
    const std::string sealed = cacheSealed(std::move(body));
    return stitchWriteAtomic(path, sealed) ? 0 : -1;
}

void hakios_metal_stitch_cache_totals(unsigned long long out[4]) {
    using namespace hakios::metal::comp;
    if (out == nullptr) return;
    StitchCacheState& s = stitchState();
    for (int i = 0; i < 4; i++) out[i] = (unsigned long long)s.totals[i].load(std::memory_order_relaxed);
}

void hakios_metal_stitch_cache_clear_memo(void) {
    using namespace hakios::metal::comp;
    StitchCacheState& s = stitchState();
    std::lock_guard<std::mutex> g(s.lock);
    s.memo.clear();
    s.order.clear();
    s.memoBytes = 0;
}

size_t hakios_metal_stitch_build_mtlb(const struct hakios_metal_stitch_fn* fns, size_t count, void** out_mtlb) {
    using namespace hakios::metal::comp;
    if (out_mtlb != nullptr) *out_mtlb = nullptr;
    if (fns == nullptr || count == 0 || out_mtlb == nullptr) return 0;

    std::string pubMeta, prvMeta, bitcode, entries;
    std::string emptyMeta;
    appendLe32(emptyMeta, 4u);
    emptyMeta.append("ENDT", 4);

    for (size_t i = 0; i < count; i++) {
        if (fns[i].name == nullptr || fns[i].name[0] == '\0' || fns[i].bitcode == nullptr || fns[i].bitcode_size < 4) {
            return 0;
        }
        const size_t nameLen = strlen(fns[i].name);
        if (nameLen + 1 > 0xffffu) return 0;

        const auto* raw = static_cast<const uint8_t*>(fns[i].bitcode);
        const size_t rawLen = fns[i].bitcode_size;
        std::string wrapped;
        if (raw[0] == 0xde && raw[1] == 0xc0 && raw[2] == 0x17 && raw[3] == 0x0b) {
            wrapped.assign(reinterpret_cast<const char*>(raw), rawLen);
        } else if (raw[0] == 'B' && raw[1] == 'C' && raw[2] == 0xc0 && raw[3] == 0xde) {
            wrapped.reserve(20 + rawLen);
            appendLe32(wrapped, 0x0b17c0deu);
            appendLe32(wrapped, 0u);
            appendLe32(wrapped, 0x14u);
            appendLe32(wrapped, uint32_t(rawLen));
            appendLe32(wrapped, 0xffffffffu);
            wrapped.append(reinterpret_cast<const char*>(raw), rawLen);
        } else {
            return 0;
        }

        const uint64_t pubOff = pubMeta.size();
        const uint64_t prvOff = prvMeta.size();
        const uint64_t bcOff = bitcode.size();
        pubMeta.append(emptyMeta);
        prvMeta.append(emptyMeta);
        bitcode.append(wrapped);

        uint8_t sha[32];
        stitchSha256(reinterpret_cast<const uint8_t*>(wrapped.data()), wrapped.size(), sha);

        std::string body;
        appendTag(body, "NAME", fns[i].name, uint16_t(nameLen + 1));
        appendTag(body, "TYPE", &fns[i].mtlb_type, 1);
        appendTag(body, "HASH", sha, 32);
        std::string mdsz;
        appendLe64(mdsz, uint64_t(wrapped.size()));
        appendTag(body, "MDSZ", mdsz.data(), 8);
        std::string offt;
        appendLe64(offt, pubOff);
        appendLe64(offt, prvOff);
        appendLe64(offt, bcOff);
        appendTag(body, "OFFT", offt.data(), 24);
        static const uint8_t vers[8] = {2, 0, 5, 0, 3, 0, 0, 0};
        appendTag(body, "VERS", vers, 8);
        body.append("ENDT", 4);

        appendLe32(entries, uint32_t(4 + body.size()));
        entries.append(body);
    }

    const uint64_t listOff = 0x58u;
    const uint64_t listLen = entries.size();
    const uint64_t pubOff = listOff + 4 + listLen + 4;
    const uint64_t prvOff = pubOff + pubMeta.size();
    const uint64_t bcOff = prvOff + prvMeta.size();
    const uint64_t total = bcOff + bitcode.size();

    std::string out;
    out.reserve(size_t(total));
    out.append("MTLB", 4);
    appendLe16(out, 0x0001u);  // platform (iOS)
    appendLe16(out, 2u);       // container major
    appendLe16(out, 7u);       // container minor
    out.push_back(0);          // file type: executable
    out.push_back(char(0x82)); // OS: iOS
    appendLe16(out, 16u);      // OS major
    appendLe16(out, 0u);       // OS minor
    appendLe64(out, total);
    appendLe64(out, listOff);
    appendLe64(out, listLen);
    appendLe64(out, pubOff);
    appendLe64(out, pubMeta.size());
    appendLe64(out, prvOff);
    appendLe64(out, prvMeta.size());
    appendLe64(out, bcOff);
    appendLe64(out, bitcode.size());
    appendLe32(out, uint32_t(count));
    out.append(entries);
    out.append("ENDT", 4);
    out.append(pubMeta);
    out.append(prvMeta);
    out.append(bitcode);

    void* buf = malloc(out.size());
    if (buf == nullptr) return 0;
    memcpy(buf, out.data(), out.size());
    *out_mtlb = buf;
    return out.size();
}

}  // extern "C"

namespace hakios::metal {
std::string stageCacheBaseKeyForChip(const a6xx::ChipInfo& chip, const void* bitcode, size_t size,
                                     uint32_t iboBase, uint32_t codegenFlags) {
    comp::Hash128 h;
    const char* key = comp::cacheKeyText();
    h.mix(key, strlen(key));
    comp::mixChipIntoStageKey(h, iboBase, codegenFlags, chip);
    if (bitcode != nullptr && size > 0) h.mix(bitcode, size);
    return "/" + h.hex() + ".stage";
}
}  // namespace hakios::metal

#ifdef HAKIOS_METAL_MESA

#include <condition_variable>
#include <dirent.h>
#include <fcntl.h>
#include <map>
#include <optional>
#include <sys/mman.h>
#include <thread>

#include "hakios-metal/trace.hpp"

namespace hakios::metal {

namespace comp {
constexpr uint32_t kCacheMagic = 0x53434d48;   // "HMCS"

// The 128-bit hash the cache names files by (unconditional key helper used by both disk cache and BinaryArchive)

std::string stageCacheKey(const void* bitcode, size_t size, const FunctionConstants& constants, uint32_t iboBase, const KnownBuffer* known, uint8_t rotation, const YcbcrLowering* ycbcr, bool msaaFbRead) {
    Hash128 h;
    // (redfin hm-cache) and the chip: the host's hm-seed compiles for the phone's (--chip), the tests for two
    const char* key = cacheKeyText();
    h.mix(key, strlen(key));
    mixChipIntoStageKey(h, iboBase, stageCodegenFlags(), a6xx::chip());
    h.mix(bitcode, size);
    for (const FunctionConstant& c : constants) {
        h.mix(&c.index, sizeof(c.index));
        h.mix(&c.bits, sizeof(c.bits));
        if (c.more[0] != 0 || c.more[1] != 0 || c.more[2] != 0) h.mix(c.more, sizeof(c.more));
    }
    const auto& linked = currentLinkedFunctions();
    if (!linked.empty()) {
        static const char kLnkTag[] = "lnk1";
        h.mix(kLnkTag, sizeof(kLnkTag));
        for (const LinkedFunction& l : linked) {
            const uint32_t nl = uint32_t(l.name.size()), bl = uint32_t(l.bitcode.size());
            h.mix(&nl, sizeof(nl));
            h.mix(l.name.data(), l.name.size());
            h.mix(&bl, sizeof(bl));
            h.mix(l.bitcode.data(), l.bitcode.size());
        }
    }
    if (known != nullptr) {
        h.mix(&known->binding, sizeof(known->binding));
        if (known->fold.empty()) {
            h.mix(known->bytes.data(), known->bytes.size());
        } else {
            static const char kFoldTag[] = "fold";
            h.mix(kFoldTag, sizeof(kFoldTag));
            h.mix(known->fold.data(), known->fold.size());
            for (size_t i = 0; i < known->bytes.size(); i++) {
                const uint8_t b = i < known->fold.size() && known->fold[i] != 0 ? known->bytes[i] : 0;
                h.mix(&b, 1);
            }
        }
    }
    if (rotation != 0) {
        static const char kRotTag[] = "rot2";
        h.mix(kRotTag, sizeof(kRotTag));
        h.mix(&rotation, 1);
    }
    if (ycbcr != nullptr && ycbcr->any()) {
        static const char kYcTag[] = "yc2";
        h.mix(kYcTag, sizeof(kYcTag));
        h.mix(ycbcr->slots, sizeof(ycbcr->slots));
        h.mix(&ycbcr->unnormSamplers, sizeof(ycbcr->unnormSamplers));
    }
    if (fbReadSinkEligible(bitcode, size)) {
        static const char kFbSinkTag[] = "fbsink1";
        h.mix(kFbSinkTag, sizeof(kFbSinkTag));
    }
    if (msaaFbRead) {
        static const char kMsaaFbTag[] = "msfb1";
        h.mix(kMsaaFbTag, sizeof(kMsaaFbTag));
    }
    return "/" + h.hex() + ".stage";
}

std::string stageCacheName(const void* bitcode, size_t size, const FunctionConstants& constants, uint32_t iboBase, const KnownBuffer* known, uint8_t rotation, const YcbcrLowering* ycbcr, bool msaaFbRead) {
    const char* dir = getenv("HAKIOS_METAL_CACHE");
    const char* seed = getenv("HAKIOS_METAL_CACHE_SEED");
    if ((dir == nullptr || dir[0] == 0) && (seed == nullptr || seed[0] == 0)) return {};
    return stageCacheKey(bitcode, size, constants, iboBase, known, rotation, ycbcr, msaaFbRead);
}

// (GPU-56) Sharded writable cache: <dir>/<ab>/<hash>.stage so APFS directories stay <= ~60 entries instead of 15,000+.
// Default on for iOS native builds (HAKIOS_METAL_NATIVE_ADRENO), opt-in via HM_CACHE_SHARD=1 on host so existing flat-layout
// host tests stay unchanged while sharding is verified explicitly. Readers always check both sharded and flat paths.
bool cacheShardOn() {
#ifdef HAKIOS_METAL_NATIVE_ADRENO
    return envOn("HM_CACHE_SHARD", true);
#else
    return envOn("HM_CACHE_SHARD", false);
#endif
}

static void mkdirSticky(const std::string& p) {
    if (mkdir(p.c_str(), 01777) == 0) {
        (void)chmod(p.c_str(), 01777);
    }
}

static int hexNibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool parseHex128(const char* s, uint64_t* h0, uint64_t* h1) {
    uint64_t v[2] = {0, 0};
    for (int w = 0; w < 2; w++) {
        for (int i = 0; i < 16; i++) {
            const int n = hexNibble(s[w * 16 + i]);
            if (n < 0) return false;
            v[w] = (v[w] << 4) | uint64_t(n);
        }
    }
    *h0 = v[0];
    *h1 = v[1];
    return true;
}

std::string shardSubdirPath(const std::string& baseDir, const std::string& fileName, bool createDir) {
    if (fileName.size() < 3) return baseDir + "/" + fileName;
    const int n0 = hexNibble(fileName[0]), n1 = hexNibble(fileName[1]);
    if (n0 < 0 || n1 < 0) return baseDir + "/" + fileName;
    const std::string shard = baseDir + "/" + fileName.substr(0, 2);
    if (createDir) mkdirSticky(shard);
    return shard + "/" + fileName;
}

// the writable cache's path for NAME, "" when there is none
std::string stageCacheWritable(const std::string& name) {
    const char* dir = getenv("HAKIOS_METAL_CACHE");
    if (dir == nullptr || dir[0] == 0 || name.empty()) return {};
    if (cacheShardOn() && name.size() > 3 && name[0] == '/') {
        return shardSubdirPath(dir, name.substr(1), false);
    }
    return std::string(dir) + name;
}

// (redfin hm-int5) HM_CACHE_WRITE_ASYNC=1 (default): a specialisation's new stage (and its manifest, which hashes the
// whole bitcode) is written to the disk cache by one writer thread after the compile has returned, so the thread that
// waited for the stage does not also wait for the disk. (GPU-56) Readers check pendingBlobs for their own key in O(1)
// instead of calling global cacheWritesDrain() and stalling behind unrelated queued disk writes.
namespace {
// (never destroyed: the writer thread waits on these for the life of the process, and a condition variable destroyed at
// exit with a thread waiting on it hangs the exit)
struct PendingBlob {
    uint64_t seq = 0;
    std::string blob;
};
struct CacheWrites {
    std::mutex lock;
    std::condition_variable more, done;
    std::deque<std::function<void()>> q;
    std::unordered_map<std::string, PendingBlob> pendingBlobs;
    uint64_t nextSeq = 1;
    int busy = 0;
    std::atomic<int> pending{0};
};
CacheWrites& cacheWrites() {
    static CacheWrites* w = new CacheWrites;
    return *w;
}
void cacheWriterRun() {
    CacheWrites& w = cacheWrites();
    std::unique_lock<std::mutex> g(w.lock);
    for (;;) {
        w.more.wait(g, [&w] { return !w.q.empty(); });
        std::function<void()> f = std::move(w.q.front());
        w.q.pop_front();
        w.busy++;
        g.unlock();
        f();
        g.lock();
        w.busy--;
        w.pending--;
        w.done.notify_all();
    }
}
}  // namespace
bool cacheWriteAsyncOn() { return envOn("HM_CACHE_WRITE_ASYNC", true); }
void cacheWriteLater(std::function<void()> f) {
    CacheWrites& w = cacheWrites();
    static std::once_flag once;
    std::call_once(once, [] { std::thread(cacheWriterRun).detach(); });
    {
        std::lock_guard<std::mutex> g(w.lock);
        w.pending++;
        w.q.push_back(std::move(f));
    }
    w.more.notify_one();
}
void cacheWriteLater(const std::string& path, std::string blob, std::function<void()> f) {
    CacheWrites& w = cacheWrites();
    static std::once_flag once;
    std::call_once(once, [] { std::thread(cacheWriterRun).detach(); });
    uint64_t seq = 0;
    {
        std::lock_guard<std::mutex> g(w.lock);
        seq = w.nextSeq++;
        w.pendingBlobs[path] = PendingBlob{seq, std::move(blob)};
        w.pending++;
        w.q.push_back([path, seq, fn = std::move(f)] {
            fn();
            CacheWrites& cw = cacheWrites();
            std::lock_guard<std::mutex> lg(cw.lock);
            auto it = cw.pendingBlobs.find(path);
            if (it != cw.pendingBlobs.end() && it->second.seq == seq) cw.pendingBlobs.erase(it);
        });
    }
    w.more.notify_one();
}
bool cachePendingFind(const std::string& path, std::string* blob) {
    CacheWrites& w = cacheWrites();
    if (w.pending.load(std::memory_order_relaxed) == 0) return false;
    std::lock_guard<std::mutex> g(w.lock);
    auto it = w.pendingBlobs.find(path);
    if (it == w.pendingBlobs.end()) return false;
    if (blob != nullptr) *blob = it->second.blob;
    return true;
}
void cacheWritesDrain() {
    CacheWrites& w = cacheWrites();
    if (w.pending.load() == 0) return;
    std::unique_lock<std::mutex> g(w.lock);
    w.done.wait(g, [&w] { return w.q.empty() && w.busy == 0; });
}

// ---- (GPU-56) Packed mmap read-only seed archive (cache-seed.pack: HMPK v1) ----
namespace {
constexpr uint32_t kPackMagic = 0x4b504d48;   // "HMPK"
constexpr uint32_t kPackVersion = 1;
struct PackHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t entryCount;
    uint32_t flags;
    uint32_t reserved[4];
};
struct PackEntry {
    uint64_t h0;
    uint64_t h1;
    uint64_t offset;
    uint32_t size;
    uint32_t kind;   // 0 = .stage (render/compute), 1 = mask/*.mask, 2 = fn/*.fn
};
static_assert(sizeof(PackHeader) == 32 && sizeof(PackEntry) == 32, "HMPK wire layout");

bool packKeyLess(uint32_t ak, uint64_t ah0, uint64_t ah1, uint32_t bk, uint64_t bh0, uint64_t bh1) {
    if (ak != bk) return ak < bk;
    if (ah0 != bh0) return ah0 < bh0;
    return ah1 < bh1;
}

bool extractNameHash(uint32_t kind, const std::string& name, uint64_t* h0, uint64_t* h1) {
    if (kind == 0) {
        if (name.size() == 39 && name[0] == '/' && name.compare(33, 6, ".stage") == 0) return parseHex128(name.c_str() + 1, h0, h1);
        if (name.size() == 38 && name.compare(32, 6, ".stage") == 0) return parseHex128(name.c_str(), h0, h1);
    } else if (kind == 1) {
        if (name.size() == 43 && name.compare(0, 6, "/mask/") == 0 && name.compare(38, 5, ".mask") == 0) return parseHex128(name.c_str() + 6, h0, h1);
        if (name.size() == 37 && name.compare(32, 5, ".mask") == 0) return parseHex128(name.c_str(), h0, h1);
    } else if (kind == 2) {
        if (name.size() == 32) return parseHex128(name.c_str(), h0, h1);
        if (name.size() == 35 && name.compare(32, 3, ".fn") == 0) return parseHex128(name.c_str(), h0, h1);
    }
    return false;
}

struct MappedPack {
    const uint8_t* base = nullptr;
    size_t fileSize = 0;
    uint32_t entryCount = 0;
    const PackEntry* entries = nullptr;
    dev_t dev = 0;
    ino_t ino = 0;
    ~MappedPack() {
        if (base != nullptr) munmap(const_cast<uint8_t*>(base), fileSize);
    }
};

std::mutex& packMutex() {
    static auto* m = new std::mutex;
    return *m;
}
std::unordered_map<std::string, std::shared_ptr<MappedPack>>& packRegistry() {
    static auto* r = new std::unordered_map<std::string, std::shared_ptr<MappedPack>>;
    return *r;
}

std::shared_ptr<MappedPack> openSeedPack(const std::string& seedDir) {
    if (seedDir.empty() || !envOn("HM_SEED_PACK", true)) return nullptr;
    {
        std::lock_guard<std::mutex> g(packMutex());
        auto it = packRegistry().find(seedDir);
        if (it != packRegistry().end()) return it->second;
    }
    const std::string packPath = seedDir + "/cache-seed.pack";
    const int fd = open(packPath.c_str(), O_RDONLY);
    if (fd < 0) return nullptr;   // (do not cache negative: allows tests/tools to create pack later)
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < off_t(sizeof(PackHeader))) {
        close(fd);
        return nullptr;
    }
    const size_t fileSize = size_t(st.st_size);
    void* mem = mmap(nullptr, fileSize, PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (mem == MAP_FAILED) return nullptr;
    (void)madvise(mem, fileSize, MADV_RANDOM);
    const auto* hdr = static_cast<const PackHeader*>(mem);
    const uint64_t tableBytes = uint64_t(hdr->entryCount) * sizeof(PackEntry);
    if (hdr->magic != kPackMagic || hdr->version != kPackVersion || uint64_t(sizeof(PackHeader)) + tableBytes > fileSize) {
        munmap(mem, fileSize);
        return nullptr;
    }
    auto p = std::make_shared<MappedPack>();
    p->base = static_cast<const uint8_t*>(mem);
    p->fileSize = fileSize;
    p->entryCount = hdr->entryCount;
    p->entries = reinterpret_cast<const PackEntry*>(p->base + sizeof(PackHeader));
    p->dev = st.st_dev;
    p->ino = st.st_ino;
    std::lock_guard<std::mutex> g(packMutex());
    auto& slot = packRegistry()[seedDir];
    if (slot == nullptr) slot = p;
    return slot;
}

const PackEntry* lookupPackEntry(const MappedPack& p, uint32_t kind, uint64_t h0, uint64_t h1) {
    uint32_t lo = 0, hi = p.entryCount;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2;
        const PackEntry& e = p.entries[mid];
        if (e.kind == kind && e.h0 == h0 && e.h1 == h1) {
            if (e.offset <= p.fileSize && e.size <= p.fileSize - e.offset) return &e;
            return nullptr;
        }
        if (packKeyLess(e.kind, e.h0, e.h1, kind, h0, h1)) lo = mid + 1;
        else hi = mid;
    }
    return nullptr;
}
}  // namespace

bool seedPackView(const std::string& seedDir, uint32_t kind, const std::string& name, const uint8_t** outData, size_t* outSize) {
    uint64_t h0 = 0, h1 = 0;
    if (!extractNameHash(kind, name, &h0, &h1)) return false;
    std::shared_ptr<MappedPack> p = openSeedPack(seedDir);
    if (p == nullptr) return false;
    const PackEntry* e = lookupPackEntry(*p, kind, h0, h1);
    if (e == nullptr) return false;
    if (outData != nullptr) *outData = p->base + e->offset;
    if (outSize != nullptr) *outSize = e->size;
    return true;
}

bool seedPackFind(const std::string& seedDir, uint32_t kind, const std::string& name, std::string* outBlob) {
    const uint8_t* ptr = nullptr;
    size_t sz = 0;
    if (!seedPackView(seedDir, kind, name, &ptr, &sz)) return false;
    if (outBlob != nullptr) outBlob->assign(reinterpret_cast<const char*>(ptr), sz);
    return true;
}

bool seedPackContains(const std::string& seedDir, uint32_t kind, const std::string& name) {
    return seedPackView(seedDir, kind, name, nullptr, nullptr);
}

bool writeFileAtomically(const std::string& path, const std::string& data) {
    static std::atomic<uint64_t> seq{0};
    const size_t slash = path.rfind('/');
    if (slash != std::string::npos) {
        const std::string parent = path.substr(0, slash);
        struct stat pst;
        if (stat(parent.c_str(), &pst) != 0) mkdirSticky(parent);
    }
    const std::string tmp = path + ".tmp." + std::to_string(getpid()) + "." + std::to_string(seq.fetch_add(1, std::memory_order_relaxed));
    FILE* f = fopen(tmp.c_str(), "wb");
    if (f == nullptr) return false;
    (void)fchmod(fileno(f), 0644);   // (GPU-36) clear S_IWGRP/S_IWOTH regardless of process umask (e.g. systemd 0002)
    const bool written = fwrite(data.data(), 1, data.size(), f) == data.size();
    fclose(f);
    if (!written || rename(tmp.c_str(), path.c_str()) != 0) {
        remove(tmp.c_str());
        return false;
    }
    return true;
}

bool readFile(const std::string& path, std::string* data) {
    FILE* f = fopen(path.c_str(), "rb");
    if (f == nullptr) return false;
    data->clear();
    char chunk[65536];
    for (size_t n; (n = fread(chunk, 1, sizeof(chunk), f)) > 0;) data->append(chunk, n);
    fclose(f);
    return true;
}

// the stage as the cache file holds it
std::string stageCacheBlob(const CompiledStage& s) {
    CacheWriter w;
    w.u32(kCacheMagic);
    w.raw(&s.stage, sizeof(s.stage));
    w.u32(uint32_t(s.words.size()));
    w.raw(s.words.data(), s.words.size() * 4);
    w.u32(uint32_t(s.immediates.size()));
    w.raw(s.immediates.data(), s.immediates.size() * 4);
    w.u32(uint32_t(s.resources.size()));
    for (const Resource& r : s.resources) {
        w.u32(uint32_t(r.kind));
        w.u32(r.index);
        w.u32(r.sizeBytes);
        const uint8_t flags[8] = {r.read, r.write, r.irWrite, r.textureDim, r.textureArray, r.element, r.nullTexture, r.inlineSampler};
        w.raw(flags, sizeof(flags));
        w.str(r.typeName);
        w.u32(r.argbufSet);
        w.u32(r.argbufOffset);
        w.u32(r.argbufDepth);
        for (uint8_t d = 0; d < r.argbufDepth && d < Resource::kMaxArgbufDepth; d++) w.u32(r.argbufChain[d]);
        w.u32(r.readEnd);
    }
    w.u32(uint32_t(s.varyingNames.size()));
    for (const std::string& v : s.varyingNames) w.str(v);
    w.u32(uint32_t(s.inlineSamplers.size()));
    for (const auto& is : s.inlineSamplers) {
        w.u32(is.first);
        w.raw(&is.second, sizeof(is.second));
    }
    for (const Resource& r : s.resources) w.raw(r.reads, sizeof r.reads);
    w.u32(uint32_t(s.attributeReaches.size()));
    w.raw(s.attributeReaches.data(), s.attributeReaches.size() * 8);
    w.u32(s.iboBase);
    w.u32(s.writesMemory ? 1 : 0);
    w.str(s.name);
    w.str(s.listing);
    return cacheSealed(std::move(w.out));
}

// What HM_CACHE_VERIFY compares: the code and the tables a draw reads, not the Stage's bytes as they lie in memory
// (its pointers differ between any two compiles) nor the listing
std::string stageCacheDigest(const CompiledStage& s) {
    CacheWriter w;
    w.u32(uint32_t(s.words.size()));
    w.raw(s.words.data(), s.words.size() * 4);
    w.u32(uint32_t(s.immediates.size()));
    w.raw(s.immediates.data(), s.immediates.size() * 4);
    for (const Resource& r : s.resources) {
        w.u32(uint32_t(r.kind));
        w.u32(r.index);
        w.u32(r.sizeBytes);
        w.u32(r.readEnd);
        w.raw(r.reads, sizeof r.reads);
    }
    w.raw(s.attributeReaches.data(), s.attributeReaches.size() * 8);
    w.u32(uint32_t(s.varyingNames.size()));
    for (const std::string& v : s.varyingNames) w.str(v);
    const Kernel& k = s.stage.k;
    const uint32_t shape[6] = {k.numWords, k.numImmediates, k.pvtmemSize, k.numSsbos, k.numTextureSlots, uint32_t(s.stage.kind)};
    w.raw(shape, sizeof(shape));
    return w.out;
}

// (upstream d7170b7fa) validate a cached stage against the compiler's own limits before trusting its table counts
bool stageWithinLimits(const CompiledStage& c) {
    const Stage& s = c.stage;
    const Kernel& k = s.k;
    const uint64_t bytes = 4ull * c.words.size();
    return s.kind <= kStageFragment && s.numInputs <= kMaxStageInputs && s.numOutputs <= kMaxStageOutputs &&
           s.numColorOutputs <= kMaxColorOutputs && s.numSamplerPrefetch <= kMaxSamplerPrefetch && k.numUboRanges <= kMaxUboRanges &&
           k.numTextureSlots <= kMaxTextureSlots && k.numBufs <= kMaxBufs && k.numBindlessArrays <= kMaxBindlessSets &&
           128ull * k.instrlen <= bytes &&
           k.constantDataOffset % 4 == 0 && uint64_t(k.constantDataOffset) + k.constantDataSize <= bytes;
}

std::unique_ptr<CompiledStage> stageCacheParseView(const uint8_t* data, size_t size) {
    CacheReader r{data, data + cacheSealedSize(reinterpret_cast<const char*>(data), size)};
    auto s = std::make_unique<CompiledStage>();
    if (r.u32() != kCacheMagic || !r.raw(&s->stage, sizeof(s->stage))) return nullptr;
    s->words.resize(r.count(4));
    r.raw(s->words.data(), s->words.size() * 4);
    s->immediates.resize(r.count(4));
    r.raw(s->immediates.data(), s->immediates.size() * 4);
    s->resources.resize(r.count(4 * 3 + 8 + 4 + 4 * 4));
    for (Resource& res : s->resources) {
        res.kind = Resource::Kind(r.u32());
        res.index = r.u32();
        res.sizeBytes = r.u32();
        uint8_t flags[8] = {};
        r.raw(flags, sizeof(flags));
        res.read = flags[0], res.write = flags[1], res.irWrite = flags[2], res.textureDim = flags[3];
        res.textureArray = flags[4], res.element = flags[5], res.nullTexture = flags[6], res.inlineSampler = flags[7];
        res.typeName = r.str();
        res.argbufSet = r.u32();
        res.argbufOffset = r.u32();
        const uint32_t depth = r.u32();
        if (depth > Resource::kMaxArgbufDepth) return nullptr;
        res.argbufDepth = uint8_t(depth);
        for (uint32_t d = 0; d < depth; d++) res.argbufChain[d] = r.u32();
        res.readEnd = r.u32();
    }
    s->varyingNames.resize(r.count(4));
    for (std::string& v : s->varyingNames) v = r.str();
    s->inlineSamplers.resize(r.count(4 + sizeof(Sampler)));
    for (auto& is : s->inlineSamplers) {
        is.first = r.u32();
        r.raw(&is.second, sizeof(is.second));
    }
    for (Resource& res : s->resources) r.raw(res.reads, sizeof res.reads);
    s->attributeReaches.resize(r.count(8));
    r.raw(s->attributeReaches.data(), s->attributeReaches.size() * 8);
    s->iboBase = r.u32();
    s->writesMemory = r.u32() != 0;
    s->name = r.str();
    s->listing = r.str();
    if (!r.ok || r.p != r.end) return nullptr;
    s->stage.k.words = s->words.data();
    s->stage.k.numWords = uint32_t(s->words.size());
    s->stage.k.immediates = s->immediates.empty() ? nullptr : s->immediates.data();
    s->stage.k.numImmediates = uint32_t(s->immediates.size());
    s->stage.k.name = s->name.c_str();
    s->stage.k.source = "";
    if (!stageWithinLimits(*s)) return nullptr;
    return s;
}

std::unique_ptr<CompiledStage> stageCacheParse(const std::string& data) {
    return stageCacheParseView(reinterpret_cast<const uint8_t*>(data.data()), data.size());
}

std::unique_ptr<CompiledStage> stageCacheLoad(const std::string& path, std::string* blob, bool trusted) {
    std::string data;
    if (!cachePendingFind(path, &data)) {
        FILE* f = fopen(path.c_str(), "rb");
        if (f == nullptr) return nullptr;
        struct stat st;
        if (!trusted && (fstat(fileno(f), &st) != 0 || !S_ISREG(st.st_mode) || (st.st_uid != geteuid() && st.st_uid != 0) ||
                         (st.st_mode & (S_IWGRP | S_IWOTH)) != 0)) {
            fclose(f);
            return nullptr;
        }
        char chunk[65536];
        for (size_t n; (n = fread(chunk, 1, sizeof(chunk), f)) > 0;) data.append(chunk, n);
        fclose(f);
    }
    std::unique_ptr<CompiledStage> s = stageCacheParse(data);
    if (s != nullptr && blob != nullptr) *blob = std::move(data);
    return s;
}

std::unique_ptr<CompiledStage> stageCacheLoadWritable(const std::string& dir, const std::string& name, std::string* blob) {
    if (dir.empty() || name.empty()) return nullptr;
    const std::string flat = dir + name;
    const std::string sharded = (name.size() > 3 && name[0] == '/') ? shardSubdirPath(dir, name.substr(1), false) : flat;
    if (cacheShardOn() && sharded != flat) {
        if (auto s = stageCacheLoad(sharded, blob, false)) return s;
        return stageCacheLoad(flat, blob, false);
    }
    if (auto s = stageCacheLoad(flat, blob, false)) return s;
    return sharded != flat ? stageCacheLoad(sharded, blob, false) : nullptr;
}

// (redfin hm-cache) HM_STAGE_MEMO=1 (default): the stages this process has compiled or read, kept as their cache
// bytes (at most HM_STAGE_MEMO_MB, default 48 MB, the oldest let go first), so that a stage asked for again -- a
// specialisation of a pipeline CoreAnimation made anew after the display slept, the same configuration on another
// pipeline object -- is neither compiled nor read from the disk again. Kept without a cache directory too.
std::mutex gMemoLock;
std::map<std::string, std::shared_ptr<const std::string>> gMemo;
std::deque<std::string> gMemoOrder;
size_t gMemoBytes = 0;
bool memoOn() { return envOn("HM_STAGE_MEMO", true); }   // (read each time: the host tests turn it off and on)
size_t memoLimit() {
    if (const char* e = getenv("HM_STAGE_MEMO_MB"); e != nullptr && e[0] != 0) return size_t(std::max(0, atoi(e))) << 20;
    return (envOn("HM_LOW_MEM", false) ? size_t(2) : size_t(48)) << 20;   // (GPU-54 G1.3) tight 2 MiB cap under HM_LOW_MEM=1
}
size_t memoClear() {
    std::lock_guard<std::mutex> g(gMemoLock);
    const size_t freed = gMemoBytes;
    gMemo.clear();
    gMemoOrder.clear();
    gMemoBytes = 0;
    return freed;
}
std::shared_ptr<const std::string> memoBlobFind(const std::string& key) {
    if (!memoOn() || key.empty()) return nullptr;
    std::lock_guard<std::mutex> g(gMemoLock);
    auto it = gMemo.find(key);
    return it != gMemo.end() ? it->second : nullptr;
}
std::unique_ptr<CompiledStage> memoFind(const std::string& key) {
    if (!memoOn() || key.empty()) return nullptr;
    std::shared_ptr<const std::string> blob;
    {
        std::lock_guard<std::mutex> g(gMemoLock);
        auto it = gMemo.find(key);
        if (it == gMemo.end()) return nullptr;
        blob = it->second;
    }
    return stageCacheParse(*blob);
}
void memoKeep(const std::string& key, std::string blob) {
    const size_t limit = memoLimit();
    if (!memoOn() || key.empty() || blob.size() > limit) return;
    std::lock_guard<std::mutex> g(gMemoLock);
    if (gMemo.count(key) != 0) return;
    gMemoBytes += blob.size();
    gMemo.emplace(key, std::make_shared<const std::string>(std::move(blob)));
    gMemoOrder.push_back(key);
    while (gMemoBytes > limit && !gMemoOrder.empty()) {
        auto it = gMemo.find(gMemoOrder.front());
        if (it != gMemo.end()) {
            gMemoBytes -= it->second->size();
            gMemo.erase(it);
        }
        gMemoOrder.pop_front();
    }
}

// (redfin hm-trace) the process's cache counts (cacheTotals) and the trace's events for each
std::atomic<uint64_t> gTotals[13];   // [12] (GPU-09) manifests backfilled at a disk hit
void totalsAdd(int i, uint64_t n) { gTotals[i].fetch_add(n, std::memory_order_relaxed); }
std::string traceStageName(const std::string& name) { return name.size() > 1 ? name.substr(1, 12) : std::string("(no cache)"); }

// (redfin hm-cache) HM_CACHE_MANIFEST=1 (default): beside each stage compiled into the writable cache, what made it --
// DIR/src/NAME.src (the constants, IBO_BASE, the known buffer, the bitcode's name) and the bitcode once,
// DIR/bc/HASH.bc -- so that a host (bench/hm-seed) can compile the same stages again into a cache-seed directory after
// HAKIOS_METAL_CACHE_FORMAT changes, without the phone drawing every screen again. The bitcode is the phone's own
// (Apple's QuartzCore functions among it): it stays on the phone and in the PC's project folder, never in git.
bool manifestOn() { return envOn("HM_CACHE_MANIFEST", true); }
void stageManifestSave(const std::string& name, const void* bitcode, size_t size, const FunctionConstants& constants, uint32_t iboBase,
                       const KnownBuffer* known, const std::vector<LinkedFunction>* linked) {
    const char* dir = getenv("HAKIOS_METAL_CACHE");
    if (!manifestOn() || dir == nullptr || dir[0] == 0 || name.size() < 2) return;
    Hash128 bh;
    bh.mix(bitcode, size);
    const std::string bcName = bh.hex() + ".bc";
    const std::string d(dir);
    mkdir((d + "/src").c_str(), 0755);
    mkdir((d + "/bc").c_str(), 0755);
    const std::string bcPath = d + "/bc/" + bcName;
    if (access(bcPath.c_str(), F_OK) != 0) writeFileAtomically(bcPath, std::string(static_cast<const char*>(bitcode), size));
    CacheWriter w;
    w.u32(kManifestMagic);
    w.str(cacheKeyText());
    w.str(name.substr(1));   // (the stage's file name, for a host's check that it hashes the same)
    w.str(bcName);
    w.u32(uint32_t(size));
    w.u32(iboBase);
    w.u32(uint32_t(constants.size()));
    for (const FunctionConstant& c : constants) {
        w.u32(c.index);
        w.raw(&c.bits, sizeof(c.bits));
    }
    w.u32(known != nullptr ? 1 : 0);
    if (known != nullptr) {
        w.u32(known->binding);
        w.str(std::string(known->bytes.begin(), known->bytes.end()));
        // (GPU-09) the fold mask: a stage specialised with one (hakios_metal_program_specialize's control/read mask) is
        // named by the folded bytes alone (stageCacheName), so without it a host or the pre-warm files it under a name
        // the phone never looks up. Readers before GPU-09 refuse a manifest with it (they check the end).
        if (!known->fold.empty()) {
            w.u32(kManifestFoldTag);
            w.str(std::string(known->fold.begin(), known->fold.end()));
        }
    }
    // (GPU-09) the linked visible functions (stageCacheName hashes them) and wide constants' upper bits: without them a
    // host or the pre-warm compiles another stage than the phone did, under a name the phone never looks up
    const std::vector<LinkedFunction>& lk = linked != nullptr ? *linked : currentLinkedFunctions();
    if (!lk.empty()) {
        w.u32(kManifestLinkTag);
        w.u32(uint32_t(lk.size()));
        for (const LinkedFunction& l : lk) {
            Hash128 lh;
            lh.mix(l.bitcode.data(), l.bitcode.size());
            const std::string ln = lh.hex() + ".bc";
            const std::string lp = d + "/bc/" + ln;
            if (access(lp.c_str(), F_OK) != 0) writeFileAtomically(lp, std::string(l.bitcode.begin(), l.bitcode.end()));
            w.str(l.name);
            w.str(ln);
            w.u32(uint32_t(l.bitcode.size()));
        }
    }
    uint32_t wide = 0;
    for (const FunctionConstant& c : constants) wide += (c.more[0] | c.more[1] | c.more[2]) != 0;
    if (wide != 0) {
        w.u32(kManifestMoreTag);
        w.u32(wide);
        for (size_t i = 0; i < constants.size(); i++) {
            const FunctionConstant& c = constants[i];
            if ((c.more[0] | c.more[1] | c.more[2]) == 0) continue;
            w.u32(uint32_t(i));
            w.raw(c.more, sizeof(c.more));
        }
    }
    writeFileAtomically(d + "/src" + name.substr(0, name.size() - 6) + ".src", w.out);
}


// (GPU-09) HM_CACHE_MANIFEST_BACKFILL=1 (default): a stage or kernel read from the writable cache without its src/
// manifest (filed by a build before HM_CACHE_MANIFEST, or unpacked from a stage tarball) gets one at that hit, so that a
// host (bench/hm-seed) can rebuild it for the next HAKIOS_METAL_CACHE_FORMAT / codegen key. On rtr-0007 only 41 of the
// 421 stages the compositor read from disk in a warm trace had one: a key change would have compiled the other 380 on the
// phone, in the draw. One access() per disk hit (a disk hit happens once per stage and process: the memo answers after).
bool manifestBackfillOn() { return envOn("HM_CACHE_MANIFEST_BACKFILL", true); }
static size_t wideConstantCount(const FunctionConstants& constants) {
    size_t n = 0;
    for (const FunctionConstant& c : constants) n += (c.more[0] | c.more[1] | c.more[2]) != 0;
    return n;
}
bool stageManifestPresent(const std::string& name, const KnownBuffer* known, size_t linkedCount, size_t wideCount) {
    const char* dir = getenv("HAKIOS_METAL_CACHE");
    if (dir == nullptr || dir[0] == 0 || name.size() < 7) return true;   // (nowhere to write one: as if present)
    const std::string path = std::string(dir) + "/src" + name.substr(0, name.size() - 6) + ".src";
    if ((known == nullptr || known->fold.empty()) && linkedCount == 0 && wideCount == 0) return access(path.c_str(), F_OK) == 0;
    // a fold mask, linked functions or wide constants: present only with them in it (manifests before GPU-09 lack all three)
    std::string data;
    if (!readFile(path, &data)) return false;
    StageManifest m;
    return stageManifestParse(data, &m) && (known == nullptr || m.known.fold == known->fold) &&
           m.linkedBitcodeNames.size() == linkedCount && wideConstantCount(m.constants) == wideCount;
}
void stageManifestBackfill(const std::string& name, const void* bitcode, size_t size, const FunctionConstants& constants,
                           uint32_t iboBase, const KnownBuffer* known) {
    const std::vector<LinkedFunction>& lk = currentLinkedFunctions();
    if (!manifestOn() || !manifestBackfillOn() || stageManifestPresent(name, known, lk.size(), wideConstantCount(constants))) return;
    totalsAdd(12, 1);
    if (!cacheWriteAsyncOn()) {
        stageManifestSave(name, bitcode, size, constants, iboBase, known, &lk);
        return;
    }
    auto bc = std::make_shared<std::string>(static_cast<const char*>(bitcode), size);
    std::shared_ptr<KnownBuffer> kb = known != nullptr ? std::make_shared<KnownBuffer>(*known) : nullptr;
    auto lkc = std::make_shared<const std::vector<LinkedFunction>>(lk);   // (the writer thread has no LinkedScope)
    cacheWriteLater([name, bc, constants, iboBase, kb, lkc] {
        if (!stageManifestPresent(name, kb.get(), lkc->size(), wideConstantCount(constants))) stageManifestSave(name, bc->data(), bc->size(), constants, iboBase, kb.get(), lkc.get());
    });
}

}  // namespace comp

using namespace comp;

// (redfin hm-cache) for bench/hm-seed: the name a stage is filed under, "" without a cache configured
std::string stageCacheFileName(const void* bitcode, size_t size, const FunctionConstants& constants, uint32_t iboBase, const KnownBuffer* known, uint8_t rotation, const YcbcrLowering* ycbcr, bool msaaFbRead) {
    cacheWritesDrain();   // (redfin hm-int5) HM_CACHE_WRITE_ASYNC
    return stageCacheName(bitcode, size, constants, iboBase, known, rotation, ycbcr, msaaFbRead);
}
const char* stageCacheKeyText() { return cacheKeyText(); }

// ---- (GPU-56) buildSeedPack + specialized MTLFunction AIR cache ----
namespace {
void collectPackFiles(const std::string& dir, uint32_t kind, const char* suffix,
                      std::vector<std::tuple<uint32_t, uint64_t, uint64_t, std::string>>& items, uint32_t* skipped) {
    DIR* dd = opendir(dir.c_str());
    if (dd == nullptr) return;
    const size_t slen = strlen(suffix);
    for (dirent* e; (e = readdir(dd)) != nullptr;) {
        const std::string n = e->d_name;
        if (n == "." || n == "..") continue;
        const std::string full = dir + "/" + n;
        // recurse into 2-hex-char shard subdirs
        if (n.size() == 2 && hexNibble(n[0]) >= 0 && hexNibble(n[1]) >= 0) {
            struct stat st;
            if (stat(full.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
                collectPackFiles(full, kind, suffix, items, skipped);
                continue;
            }
        }
        if (n.size() != 32 + slen || n.compare(32, slen, suffix) != 0) continue;
        uint64_t h0 = 0, h1 = 0;
        if (!parseHex128(n.c_str(), &h0, &h1)) {
            if (skipped != nullptr) (*skipped)++;
            continue;
        }
        items.emplace_back(kind, h0, h1, full);
    }
    closedir(dd);
}

struct FnCacheState {
    std::mutex lock;
    std::unordered_map<std::string, std::string> memo;
    std::deque<std::string> order;
    size_t memoBytes = 0;
    std::atomic<uint64_t> totals[4]{};   // [0] memo hits, [1] disk/seed hits, [2] misses, [3] hit ns
};
FnCacheState& fnCacheState() {
    static auto* s = new FnCacheState;
    return *s;
}
size_t fnMemoLimit() {
    if (const char* e = getenv("HM_FN_MEMO_MB"); e != nullptr && e[0] != 0) return size_t(std::max(0, atoi(e))) << 20;
    return (envOn("HM_LOW_MEM", false) ? size_t(1) : size_t(16)) << 20;   // (GPU-54 G1.3) tight 1 MiB cap under HM_LOW_MEM=1
}
void fnMemoPut(const std::string& hex, const std::string& blob) {
    const size_t limit = fnMemoLimit();
    if (blob.size() > limit) return;
    FnCacheState& s = fnCacheState();
    std::lock_guard<std::mutex> g(s.lock);
    if (s.memo.count(hex) != 0) return;
    s.memoBytes += blob.size();
    s.memo.emplace(hex, blob);
    s.order.push_back(hex);
    while (s.memoBytes > limit && !s.order.empty()) {
        auto it = s.memo.find(s.order.front());
        if (it != s.memo.end()) {
            s.memoBytes -= it->second.size();
            s.memo.erase(it);
        }
        s.order.pop_front();
    }
}
size_t fnMemoClear() {
    FnCacheState& s = fnCacheState();
    std::lock_guard<std::mutex> g(s.lock);
    const size_t freed = s.memoBytes;
    s.memo.clear();
    s.order.clear();
    s.memoBytes = 0;
    return freed;
}
}  // namespace

bool buildSeedPack(const std::string& seedDir, const std::string& outPath, SeedPackCounts* out, const std::string& extraFnDir) {
    SeedPackCounts c;
    std::vector<std::tuple<uint32_t, uint64_t, uint64_t, std::string>> items;
    collectPackFiles(seedDir, 0, ".stage", items, &c.skipped);
    collectPackFiles(seedDir + "/mask", 1, ".mask", items, &c.skipped);
    collectPackFiles(seedDir + "/fn", 2, ".fn", items, &c.skipped);
    if (!extraFnDir.empty()) collectPackFiles(extraFnDir, 2, ".fn", items, &c.skipped);
    std::sort(items.begin(), items.end(), [](const auto& a, const auto& b) {
        return packKeyLess(std::get<0>(a), std::get<1>(a), std::get<2>(a), std::get<0>(b), std::get<1>(b), std::get<2>(b));
    });
    // deduplicate identical (kind, h0, h1)
    std::vector<std::tuple<uint32_t, uint64_t, uint64_t, std::string>> uniq;
    uniq.reserve(items.size());
    for (auto& it : items) {
        if (!uniq.empty() && std::get<0>(uniq.back()) == std::get<0>(it) && std::get<1>(uniq.back()) == std::get<1>(it) &&
            std::get<2>(uniq.back()) == std::get<2>(it)) {
            continue;
        }
        uniq.push_back(std::move(it));
    }
    std::vector<PackEntry> index;
    std::string payloads;
    index.reserve(uniq.size());
    for (const auto& it : uniq) {
        std::string data;
        if (!readFile(std::get<3>(it), &data) || data.empty() || data.size() > 0x7fffffffu) {
            c.skipped++;
            continue;
        }
        while ((payloads.size() & 7u) != 0) payloads.push_back('\0');
        PackEntry e{};
        e.h0 = std::get<1>(it);
        e.h1 = std::get<2>(it);
        e.offset = payloads.size();   // adjusted below once header+index size is known
        e.size = uint32_t(data.size());
        e.kind = std::get<0>(it);
        index.push_back(e);
        payloads.append(data);
        if (e.kind == 0) c.stages++;
        else if (e.kind == 1) c.masks++;
        else if (e.kind == 2) c.fns++;
    }
    const uint64_t baseOff = sizeof(PackHeader) + uint64_t(index.size()) * sizeof(PackEntry);
    for (PackEntry& e : index) e.offset += baseOff;
    PackHeader hdr{};
    hdr.magic = kPackMagic;
    hdr.version = kPackVersion;
    hdr.entryCount = uint32_t(index.size());
    std::string outData;
    outData.reserve(size_t(baseOff) + payloads.size());
    outData.append(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
    if (!index.empty()) outData.append(reinterpret_cast<const char*>(index.data()), index.size() * sizeof(PackEntry));
    outData.append(payloads);
    c.bytes = outData.size();
    if (out != nullptr) *out = c;
    return writeFileAtomically(outPath, outData);
}

bool fnCacheLoad(const void* key, size_t keyLen, std::string* outBlob) {
    if (key == nullptr || keyLen == 0) return false;
    Hash128 h;
    h.mix(key, keyLen);
    const std::string hex = h.hex();
    FnCacheState& s = fnCacheState();
    {
        std::lock_guard<std::mutex> g(s.lock);
        auto it = s.memo.find(hex);
        if (it != s.memo.end()) {
            if (outBlob != nullptr) *outBlob = it->second;
            s.totals[0].fetch_add(1, std::memory_order_relaxed);
            return true;
        }
    }
    const int64_t t0 = hakios::trace::nowNs();
    std::string blob;
    // 1. mmap'd packed seed (kind=2): zero-syscall RAM binary search (zero-copy view; under HM_LOW_MEM=1 avoid duplicating clean mmap pages into dirty heap memo)
    const char* seed = getenv("HAKIOS_METAL_CACHE_SEED");
    const bool lowMem = envOn("HM_LOW_MEM", false);
    for (const char* p = seed; p != nullptr && *p != 0;) {
        const char* colon = strchr(p, ':');
        const std::string sd(p, colon != nullptr ? size_t(colon - p) : strlen(p));
        p = colon != nullptr ? colon + 1 : nullptr;
        if (sd.empty()) continue;
        const uint8_t* ptr = nullptr;
        size_t sz = 0;
        if (seedPackView(sd, 2, hex, &ptr, &sz)) {
            const int64_t dur = hakios::trace::nowNs() - t0;
            s.totals[1].fetch_add(1, std::memory_order_relaxed);
            s.totals[3].fetch_add(uint64_t(dur), std::memory_order_relaxed);
            if (!lowMem) {
                std::string copy(reinterpret_cast<const char*>(ptr), sz);
                fnMemoPut(hex, copy);
                if (outBlob != nullptr) *outBlob = std::move(copy);
            } else if (outBlob != nullptr) {
                outBlob->assign(reinterpret_cast<const char*>(ptr), sz);
            }
            return true;
        }
    }
    // 2. writable cache (pending async write -> sharded -> flat)
    if (const char* dir = getenv("HAKIOS_METAL_CACHE"); dir != nullptr && dir[0] != 0) {
        const std::string fnDir = std::string(dir) + "/fn";
        const std::string file = hex + ".fn";
        const std::string sharded = shardSubdirPath(fnDir, file, false);
        const std::string flat = fnDir + "/" + file;
        if (cachePendingFind(sharded, &blob) || cachePendingFind(flat, &blob) || readFile(sharded, &blob) || readFile(flat, &blob)) {
            const int64_t dur = hakios::trace::nowNs() - t0;
            s.totals[1].fetch_add(1, std::memory_order_relaxed);
            s.totals[3].fetch_add(uint64_t(dur), std::memory_order_relaxed);
            fnMemoPut(hex, blob);
            if (outBlob != nullptr) *outBlob = std::move(blob);
            return true;
        }
    }
    // 3. loose seed fn/
    for (const char* p = seed; p != nullptr && *p != 0;) {
        const char* colon = strchr(p, ':');
        const std::string sd(p, colon != nullptr ? size_t(colon - p) : strlen(p));
        p = colon != nullptr ? colon + 1 : nullptr;
        if (sd.empty()) continue;
        if (readFile(sd + "/fn/" + hex + ".fn", &blob)) {
            const int64_t dur = hakios::trace::nowNs() - t0;
            s.totals[1].fetch_add(1, std::memory_order_relaxed);
            s.totals[3].fetch_add(uint64_t(dur), std::memory_order_relaxed);
            fnMemoPut(hex, blob);
            if (outBlob != nullptr) *outBlob = std::move(blob);
            return true;
        }
    }
    s.totals[2].fetch_add(1, std::memory_order_relaxed);
    return false;
}

void fnCacheSave(const void* key, size_t keyLen, const void* blob, size_t blobLen) {
    if (key == nullptr || keyLen == 0 || blob == nullptr || blobLen == 0) return;
    Hash128 h;
    h.mix(key, keyLen);
    const std::string hex = h.hex();
    std::string data(static_cast<const char*>(blob), blobLen);
    fnMemoPut(hex, data);
    const char* dir = getenv("HAKIOS_METAL_CACHE");
    if (dir == nullptr || dir[0] == 0) return;
    const std::string fnDir = std::string(dir) + "/fn";
    const std::string file = hex + ".fn";
    const std::string path = shardSubdirPath(fnDir, file, false);
    if (cacheWriteAsyncOn()) {
        cacheWriteLater(path, data, [fnDir, path, data] {
            mkdirSticky(fnDir);
            writeFileAtomically(path, data);
        });
    } else {
        mkdirSticky(fnDir);
        writeFileAtomically(path, data);
    }
}

void fnCacheTotals(uint64_t out[4]) {
    FnCacheState& s = fnCacheState();
    for (int i = 0; i < 4; i++) out[i] = s.totals[i].load(std::memory_order_relaxed);
}

size_t trimCompilerCaches() {
    return comp::memoClear() + fnMemoClear();
}

// --- (GPU-55 G1.6) MTLBinaryArchive serialized container & lookup store ---------------------------------
namespace comp {
namespace {
struct BinaryArchiveStore {
    std::mutex lock;
    std::unordered_map<std::string, std::string> blobs;
    std::atomic<uint32_t> count{0};
};
BinaryArchiveStore& archiveStore() {
    static BinaryArchiveStore* s = new BinaryArchiveStore;
    return *s;
}
}  // namespace

bool binaryArchiveHasEntries() {
    return archiveStore().count.load(std::memory_order_relaxed) != 0;
}

bool binaryArchiveFind(const std::string& key, std::string* outBlob) {
    BinaryArchiveStore& s = archiveStore();
    if (s.count.load(std::memory_order_relaxed) == 0 || key.empty()) return false;
    std::lock_guard<std::mutex> g(s.lock);
    auto it = s.blobs.find(key);
    if (it == s.blobs.end()) return false;
    if (outBlob != nullptr) *outBlob = it->second;
    return true;
}

void binaryArchiveRegister(const std::string& key, std::string blob) {
    if (key.empty() || blob.empty()) return;
    BinaryArchiveStore& s = archiveStore();
    std::lock_guard<std::mutex> g(s.lock);
    if (s.blobs.size() > 8192 && s.blobs.find(key) == s.blobs.end()) return;
    s.blobs[key] = std::move(blob);
    s.count.store(uint32_t(s.blobs.size()), std::memory_order_relaxed);
}

void binaryArchiveClear() {
    BinaryArchiveStore& s = archiveStore();
    std::lock_guard<std::mutex> g(s.lock);
    s.blobs.clear();
    s.count.store(0, std::memory_order_relaxed);
}
}  // namespace comp

namespace {
constexpr uint32_t kBinaryArchiveMagic = 0x41424d4eu;   // "NMBA"
constexpr uint32_t kBinaryArchiveVersion = 1u;
}  // namespace

bool BinaryArchive::addKernel(const void* bitcode, size_t size, const FunctionConstants& constants,
                              const std::vector<LinkedFunction>& linked, std::string* why) {
    if (bitcode == nullptr || size == 0) {
        if (why != nullptr) *why = "binary archive: empty compute bitcode";
        return false;
    }
    std::optional<LinkedScope> scope;
    if (!linked.empty()) scope.emplace(linked);
    std::unique_ptr<CompiledKernel> ck = compileAir(bitcode, size, why, constants, kKernelPlain);
    if (ck == nullptr) return false;
    const std::string key = comp::stageCacheKey(bitcode, size, constants, kKernelCacheTag, nullptr, 0, nullptr);
    std::string blob = comp::kernelCacheBlob(*ck);
    for (Entry& e : entries_) {
        if (e.kind == kEntryKernel && e.key == key) {
            e.blob = std::move(blob);
            return true;
        }
    }
    entries_.push_back(Entry{kEntryKernel, key, std::move(blob)});
    return true;
}

bool BinaryArchive::addRenderStages(const void* vsBc, size_t vsSize, const FunctionConstants& vsConst,
                                    const void* fsBc, size_t fsSize, const FunctionConstants& fsConst,
                                    const std::vector<LinkedFunction>& linked, PixelFormat color0, std::string* why) {
    if (vsBc == nullptr || vsSize == 0) {
        if (why != nullptr) *why = "binary archive: empty vertex bitcode";
        return false;
    }
    std::optional<LinkedScope> scope;
    if (!linked.empty()) scope.emplace(linked);
    std::shared_ptr<CompiledStage> vs = compileStage(vsBc, vsSize, why, vsConst, 0);
    if (vs == nullptr) return false;
    const uint32_t iboBase = vs->stage.k.numSsbos;
    std::shared_ptr<CompiledStage> fs;
    if (fsBc != nullptr && fsSize != 0) {
        fs = compileStage(fsBc, fsSize, why, fsConst, iboBase);
        if (fs == nullptr) return false;
        // Validate linkage when a colour format is provided
        if (uint32_t(color0) != 0) {
            std::unique_ptr<CompiledProgram> prog = linkProgram(vs, fs, color0, why);
            if (prog == nullptr) return false;
        }
    }
    auto upsert = [&](uint32_t kind, const std::string& key, std::string blob) {
        for (Entry& e : entries_) {
            if (e.kind == kind && e.key == key) {
                e.blob = std::move(blob);
                return;
            }
        }
        entries_.push_back(Entry{kind, key, std::move(blob)});
    };
    upsert(kEntryStage, comp::stageCacheKey(vsBc, vsSize, vsConst, 0, nullptr, 0, nullptr), comp::stageCacheBlob(*vs));
    if (fs != nullptr) {
        upsert(kEntryStage, comp::stageCacheKey(fsBc, fsSize, fsConst, iboBase, nullptr, 0, nullptr), comp::stageCacheBlob(*fs));
    }
    return true;
}

void BinaryArchive::addFunctionAir(const std::string& name, const void* bitcode, size_t size) {
    if (name.empty() || bitcode == nullptr || size == 0) return;
    const std::string key = "fn:" + name;
    std::string blob(static_cast<const char*>(bitcode), size);
    for (Entry& e : entries_) {
        if (e.kind == kEntryFunctionAir && e.key == key) {
            e.blob = std::move(blob);
            return;
        }
    }
    entries_.push_back(Entry{kEntryFunctionAir, key, std::move(blob)});
}

bool BinaryArchive::serialize(std::string* out) const {
    if (out == nullptr) return false;
    comp::CacheWriter w;
    w.u32(kBinaryArchiveMagic);
    w.u32(kBinaryArchiveVersion);
    w.str(comp::cacheKeyText());
    w.u32(uint32_t(entries_.size()));
    for (const Entry& e : entries_) {
        w.u32(e.kind);
        w.str(e.key);
        w.str(e.blob);
    }
    *out = comp::cacheSealed(std::move(w.out));
    return true;
}

bool BinaryArchive::deserialize(const void* data, size_t size, std::string* why) {
    if (data == nullptr || size < 16) {
        if (why != nullptr) *why = "binary archive file is too small or empty";
        return false;
    }
    std::string raw(static_cast<const char*>(data), size);
    const size_t bodySize = comp::cacheSealedSize(raw);
    if (bodySize == 0) {
        if (why != nullptr) *why = "binary archive checksum mismatch (corrupt or truncated file)";
        return false;
    }
    comp::CacheReader r{reinterpret_cast<const uint8_t*>(raw.data()), reinterpret_cast<const uint8_t*>(raw.data()) + bodySize};
    if (r.u32() != kBinaryArchiveMagic || r.u32() != kBinaryArchiveVersion) {
        if (why != nullptr) *why = "binary archive header magic or version mismatch";
        return false;
    }
    const std::string fmtKey = r.str();
    const uint32_t n = r.count(12);
    if (!r.ok) {
        if (why != nullptr) *why = "binary archive truncated header";
        return false;
    }
    const bool compatible = (fmtKey == comp::cacheKeyText());
    std::vector<Entry> parsed;
    parsed.reserve(n);
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t kind = r.u32();
        std::string key = r.str();
        std::string blob = r.str();
        if (!r.ok) {
            if (why != nullptr) *why = "binary archive truncated entry";
            return false;
        }
        if (kind == kEntryFunctionAir) {
            parsed.push_back(Entry{kind, std::move(key), std::move(blob)});
            continue;
        }
        if (!compatible) continue;   // outdated driver/Mesa format: skip compiled blobs cleanly per Metal spec
        if (kind == kEntryKernel) {
            if (comp::kernelCacheParse(blob) == nullptr) continue;
        } else if (kind == kEntryStage) {
            if (comp::stageCacheParse(blob) == nullptr) continue;
        } else {
            continue;
        }
        parsed.push_back(Entry{kind, std::move(key), std::move(blob)});
    }
    if (r.p != r.end) {
        if (why != nullptr) *why = "binary archive trailing garbage";
        return false;
    }
    entries_ = std::move(parsed);
    return true;
}

void BinaryArchive::seedCache() const {
    for (const Entry& e : entries_) {
        if (e.kind == kEntryKernel || e.kind == kEntryStage) {
            comp::binaryArchiveRegister(e.key, e.blob);
        }
    }
}

bool BinaryArchive::findFunctionAir(const std::string& name, std::string* outBitcode) const {
    const std::string key = "fn:" + name;
    for (const Entry& e : entries_) {
        if (e.kind == kEntryFunctionAir && e.key == key) {
            if (outBitcode != nullptr) *outBitcode = e.blob;
            return true;
        }
    }
    return false;
}

void BinaryArchive::clearGlobalCache() { comp::binaryArchiveClear(); }

}  // namespace hakios::metal
#else
#include "hakios-metal/compiler.hpp"
namespace hakios::metal {
bool BinaryArchive::addKernel(const void*, size_t, const FunctionConstants&, const std::vector<LinkedFunction>&, std::string* why) {
    if (why != nullptr) *why = "built without Mesa compiler";
    return false;
}
bool BinaryArchive::addRenderStages(const void*, size_t, const FunctionConstants&, const void*, size_t, const FunctionConstants&,
                                    const std::vector<LinkedFunction>&, PixelFormat, std::string* why) {
    if (why != nullptr) *why = "built without Mesa compiler";
    return false;
}
void BinaryArchive::addFunctionAir(const std::string& name, const void* bitcode, size_t size) {
    if (name.empty() || bitcode == nullptr || size == 0) return;
    entries_.push_back(Entry{kEntryFunctionAir, "fn:" + name, std::string(static_cast<const char*>(bitcode), size)});
}
bool BinaryArchive::serialize(std::string* out) const {
    if (out == nullptr) return false;
    out->clear();
    return true;
}
bool BinaryArchive::deserialize(const void*, size_t, std::string* why) {
    if (why != nullptr) *why = "built without Mesa compiler";
    return false;
}
void BinaryArchive::seedCache() const {}
bool BinaryArchive::findFunctionAir(const std::string& name, std::string* outBitcode) const {
    const std::string key = "fn:" + name;
    for (const Entry& e : entries_) {
        if (e.kind == kEntryFunctionAir && e.key == key) {
            if (outBitcode != nullptr) *outBitcode = e.blob;
            return true;
        }
    }
    return false;
}
void BinaryArchive::clearGlobalCache() {}
}  // namespace hakios::metal
#endif  // HAKIOS_METAL_MESA
