/*
 * mali_compat.cpp — NamiOS Metal plugin (HMPlugin*.m) <-> Mali-G710 Valhall v10
 * backend (c_api_mali.cpp) compatibility adapter & safe stubs.
 *
 * Keeps Pixel 5 Adreno (metal/core/, metal/include/, metal/plugin/) 100% untouched:
 *  1. Adapts the 3 C API signature deltas between NamiOS hakios_metal.h and
 *     hackios-cheetah-27.2's c_api_mali.cpp.
 *  2. Implements lightweight portable behavior for core plugin hooks (cb_post,
 *     buffer_read, memoryless textures, known_control_mask, CPU YCbCr convert,
 *     monotonic trace clock, device purge).
 *  3. Provides safe no-op / refusal stubs for Adreno-specific features (UBWC,
 *     GMEM telemetry, hardware tessellation, deferred recording, framecap,
 *     binary archives, Davinci stitch cache).
 */
#include "hakios-metal/hakios_metal.h"

#include <mach/mach_time.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "compile_mali.h"
#include "mali_lowmem.h"

/* Internal Mali entry points exported by c_api_mali.cpp */
extern "C" {
void mali_set_error(const char *msg);
int hakios_metal_cb_dispatch_threads2(hakios_metal_cb *cb, hakios_metal_kernel *k,
    const unsigned grid[3], const unsigned threads[3],
    hakios_metal_buffer *const *buffers, const uint64_t *offsets, unsigned count,
    hakios_metal_texture *const *textures, unsigned texture_count,
    hakios_metal_sampler *const *samplers, unsigned sampler_count);
hakios_metal_program *mali_program_specialize_cached_9(hakios_metal_program *base,
    const void *fs_bitcode, size_t fs_size,
    const hakios_metal_constant *fs_constants, unsigned fs_count,
    unsigned binding, const void *bytes, const uint8_t *fold, size_t length);
hakios_metal_texture *mali_texture_new_iosurface_plane_11(hakios_metal_device *d,
    unsigned surface_id, unsigned pixel_format, unsigned width, unsigned height,
    unsigned usage, uint64_t plane_delta, unsigned row_bytes,
    unsigned plane_width, unsigned plane_height, unsigned element_bytes);
int hakios_metal_function_control_bytes(const void *fs_bitcode, size_t fs_size,
    const hakios_metal_constant *fs_constants, unsigned fs_count,
    unsigned binding, size_t length, uint8_t *mask);
int hakios_metal_cb_blit_layer(hakios_metal_cb *cb,
    hakios_metal_texture *from, unsigned from_level, unsigned from_layer,
    unsigned sx, unsigned sy, unsigned sw, unsigned sh,
    hakios_metal_texture *to, unsigned to_level, unsigned to_layer,
    unsigned dx, unsigned dy);
}

/* Stitch cache struct declared in metal/plugin/HMPluginInternal.h */
struct hakios_metal_stitch_fn {
    const char *name;
    uint8_t mtlb_type;
    const void *bitcode;
    size_t bitcode_size;
};

namespace {

std::atomic<mali_compiler_trim_fn> gCompilerTrimFn{nullptr};

int64_t
monotonicNowNs()
{
    static mach_timebase_info_data_t tb = [] {
        mach_timebase_info_data_t t = { 1, 1 };
        mach_timebase_info(&t);
        return t;
    }();
    return (int64_t)((__uint128_t)mach_absolute_time() * tb.numer / tb.denom);
}

void
ycbcrCoefficients(int matrix, bool full, int32_t k[6])
{
    const double kr = matrix == 3 ? 0.2627 : matrix == 2 ? 0.2126 : 0.299;
    const double kb = matrix == 3 ? 0.0593 : matrix == 2 ? 0.0722 : 0.114;
    const double kg = 1.0 - kr - kb;
    const double ys = full ? 1.0 : 255.0 / 219.0;
    const double cs = full ? 1.0 : 255.0 / 224.0;
    k[0] = (int32_t)std::lround(65536.0 * ys);
    k[1] = (int32_t)std::lround(65536.0 * 2.0 * (1.0 - kr) * cs);
    k[2] = (int32_t)std::lround(65536.0 * 2.0 * (1.0 - kb) * kb / kg * cs);
    k[3] = (int32_t)std::lround(65536.0 * 2.0 * (1.0 - kr) * kr / kg * cs);
    k[4] = (int32_t)std::lround(65536.0 * 2.0 * (1.0 - kb) * cs);
    k[5] = full ? 0 : 16;
}

}  // namespace

extern "C" {

/* ==========================================================================
 * 1. The 3 C API Signature Delta Adapters
 * ========================================================================== */

int
hakios_metal_cb_dispatch_threads(hakios_metal_cb *cb, hakios_metal_kernel *kernel,
    const unsigned grid_threads[3], const unsigned threads[3],
    hakios_metal_buffer *const *buffers, const uint64_t *offsets, unsigned count,
    hakios_metal_texture *const *textures, unsigned texture_count,
    hakios_metal_sampler *const *samplers, unsigned sampler_count)
{
    return hakios_metal_cb_dispatch_threads2(cb, kernel, grid_threads, threads,
        buffers, offsets, count, textures, texture_count, samplers, sampler_count);
}

hakios_metal_program *
hakios_metal_program_specialize_cached(hakios_metal_program *base,
    const void *fs_bitcode, size_t fs_size,
    const hakios_metal_constant *fs_constants, unsigned fs_count,
    unsigned binding, const void *bytes, size_t length)
{
    return mali_program_specialize_cached_9(base, fs_bitcode, fs_size,
        fs_constants, fs_count, binding, bytes, nullptr, length);
}

hakios_metal_texture *
hakios_metal_texture_new_iosurface_plane(hakios_metal_device *device,
    unsigned surface_id, unsigned plane, unsigned pixel_format,
    unsigned width, unsigned height, unsigned usage,
    uint64_t plane_offset, unsigned plane_row_bytes,
    unsigned plane_width, unsigned plane_height, unsigned plane_element_bytes)
{
    (void)plane;
    return mali_texture_new_iosurface_plane_11(device, surface_id, pixel_format,
        width, height, usage, plane_offset, plane_row_bytes,
        plane_width, plane_height, plane_element_bytes);
}

/* ==========================================================================
 * 2. Core Functional Adapters for HMPlugin*.m
 * ========================================================================== */

bool
hakios_metal_chip_known(uint32_t chip)
{
    /* Mali-G710 (0xa862xxxx) and Valhall v10 arch_major == 10 */
    return (chip >> 28) == 0xau || (chip >> 16) == 0xa862u;
}

int
hakios_metal_depth16_on(void)
{
    return 1;
}

int
hakios_metal_nouc(void)
{
    return 0;
}

const void *
hakios_metal_buffer_read(hakios_metal_buffer *buffer, uint64_t offset, uint64_t length, void *scratch)
{
    if (buffer == nullptr) return nullptr;
    const uint64_t total = hakios_metal_buffer_length(buffer);
    if (offset > total || length > total - offset) return nullptr;
    const uint8_t *base = (const uint8_t *)hakios_metal_buffer_contents(buffer);
    if (base == nullptr) return nullptr;
    if (scratch != nullptr && length > 0) {
        memcpy(scratch, base + offset, (size_t)length);
        return scratch;
    }
    return base + offset;
}

int
hakios_metal_buffer_set_shadow(hakios_metal_buffer *buffer, const void *bytes, uint64_t length)
{
    (void)buffer; (void)bytes; (void)length;
    return 0;
}

int
hakios_metal_buffer_set_shadow_at(hakios_metal_buffer *buffer, uint64_t offset, const void *bytes, uint64_t length)
{
    (void)buffer; (void)offset; (void)bytes; (void)length;
    return 0;
}

void
hakios_metal_uc_stats(uint64_t out[6])
{
    if (out != nullptr) memset(out, 0, 6 * sizeof(uint64_t));
}

hakios_metal_buffer *
hakios_metal_buffer_new_user_memory(hakios_metal_device *device, void *bytes, uint64_t length,
    unsigned flags, void (*on_free)(void *), void *ctx)
{
    (void)device; (void)bytes; (void)length; (void)flags; (void)on_free; (void)ctx;
    mali_set_error("user-memory zero-copy buffers not enabled on Mali (plugin falls back to copy buffer)");
    return nullptr;
}

unsigned
hakios_metal_buffer_set_purgeable(hakios_metal_buffer *buffer, unsigned state)
{
    (void)buffer; (void)state;
    return 2u; /* MTLPurgeableStateNonVolatile */
}

unsigned
hakios_metal_texture_set_purgeable(hakios_metal_texture *texture, unsigned state)
{
    (void)texture; (void)state;
    return 2u; /* MTLPurgeableStateNonVolatile */
}

void
mali_lowmem_register_compiler_trim(mali_compiler_trim_fn fn)
{
    gCompilerTrimFn.store(fn, std::memory_order_release);
}

size_t
mali_lowmem_trim_compiler(void)
{
    mali_compiler_trim_fn fn = gCompilerTrimFn.load(std::memory_order_acquire);
    return fn != nullptr ? fn() : 0;
}

uint64_t
hakios_metal_device_purge(hakios_metal_device *device, unsigned *purged_count, uint64_t *trimmed_bytes)
{
    const uint64_t trimmed = hakios_metal_device_trim(device);
    const size_t comp_freed = mali_lowmem_trim_compiler();
    mali_release_heap_pages();
    if (purged_count != nullptr) *purged_count = (unsigned)comp_freed;
    if (trimmed_bytes != nullptr) *trimmed_bytes = trimmed;
    return 0;
}

hakios_metal_texture *
hakios_metal_texture_new_memoryless(hakios_metal_device *d, unsigned type, unsigned pixelFormat,
    unsigned width, unsigned height, unsigned mipLevels, unsigned samples, unsigned usage, int compressed)
{
    (void)compressed;
    hakios_metal_texture *t = nullptr;
    if (samples > 1) {
        t = hakios_metal_texture_new_multisample(d, pixelFormat, width, height, samples, usage);
    } else if (mipLevels > 1) {
        t = hakios_metal_texture_new_levels(d, type, pixelFormat, width, height, mipLevels, usage);
    } else {
        t = hakios_metal_texture_new(d, type, pixelFormat, width, height, usage);
    }
    if (t != nullptr) {
        hakios_metal_texture_set_memoryless(t, 1);
    }
    return t;
}

hakios_metal_texture *
hakios_metal_texture_new_in_heap(hakios_metal_buffer *heap, uint64_t offset, unsigned type,
    unsigned pixel_format, unsigned width, unsigned height, unsigned layers, unsigned usage, uint64_t *bytes)
{
    (void)heap; (void)offset; (void)type; (void)pixel_format; (void)width; (void)height;
    (void)layers; (void)usage; (void)bytes;
    mali_set_error("aliased heap textures fall back to standalone allocation on Mali");
    return nullptr;
}

hakios_metal_texture *
hakios_metal_texture_new_in_heap_full(hakios_metal_buffer *heap, uint64_t offset, unsigned type,
    unsigned pixel_format, unsigned width, unsigned height, unsigned depth, unsigned levels,
    unsigned samples, unsigned usage, uint64_t *bytes)
{
    (void)heap; (void)offset; (void)type; (void)pixel_format; (void)width; (void)height;
    (void)depth; (void)levels; (void)samples; (void)usage; (void)bytes;
    mali_set_error("aliased heap textures fall back to standalone allocation on Mali");
    return nullptr;
}

hakios_metal_texture *
hakios_metal_texture_new_multisample_array(hakios_metal_device *device, unsigned pixel_format,
    unsigned width, unsigned height, unsigned layers, unsigned samples, unsigned usage)
{
    if (layers == 1) {
        return hakios_metal_texture_new_multisample(device, pixel_format, width, height, samples, usage);
    }
    mali_set_error("multisample texture arrays not supported on Mali yet");
    return nullptr;
}

hakios_metal_texture *
hakios_metal_texture_new_iosurface2(hakios_metal_device *device, unsigned surface_id, unsigned plane,
    unsigned pixel_format, unsigned width, unsigned height, unsigned usage,
    uint64_t chroma_offset, unsigned chroma_row_bytes)
{
    (void)device; (void)surface_id; (void)plane; (void)pixel_format; (void)width; (void)height;
    (void)usage; (void)chroma_offset; (void)chroma_row_bytes;
    mali_set_error("native two-plane YCbCr IOSurface textures use CPU YCbCr path on Mali");
    return nullptr;
}

hakios_metal_texture *
hakios_metal_texture_new_ycbcr(hakios_metal_device *device, unsigned surface_id, unsigned width, unsigned height,
    uint64_t luma_offset, unsigned luma_row_bytes, uint64_t chroma_offset, unsigned chroma_row_bytes,
    unsigned matrix, int full, int planes)
{
    (void)device; (void)surface_id; (void)width; (void)height;
    (void)luma_offset; (void)luma_row_bytes; (void)chroma_offset; (void)chroma_row_bytes;
    (void)matrix; (void)full; (void)planes;
    mali_set_error("native GPU YCbCr decode disabled on Mali (uses CPU YCbCr path)");
    return nullptr;
}

int
hakios_metal_ycbcr_mode(void)
{
    return 0; /* CPU YCbCr conversion in plugin via hakios_metal_ycbcr_convert */
}

void
hakios_metal_ycbcr_convert(const void *luma_p, uint64_t luma_row_bytes,
    const void *chroma_p, uint64_t chroma_row_bytes,
    unsigned width, unsigned height, unsigned matrix, int full, int planes,
    void *out_p, uint64_t out_row_bytes)
{
    if (luma_p == nullptr || chroma_p == nullptr || out_p == nullptr || width == 0 || height == 0) {
        return;
    }
    const auto *luma = (const uint8_t *)luma_p;
    const auto *chroma = (const uint8_t *)chroma_p;
    auto *out = (uint8_t *)out_p;
    int32_t k[6];
    ycbcrCoefficients((int)matrix, full != 0, k);
    auto c8 = [](int32_t v) -> uint32_t { return (uint32_t)(v < 0 ? 0 : v > 255 ? 255 : v); };
    for (unsigned y = 0; y < height; y++) {
        const uint8_t *l = luma + (uint64_t)y * luma_row_bytes;
        const uint8_t *c = chroma + (uint64_t)(y / 2) * chroma_row_bytes;
        auto *o = (uint32_t *)(out + (uint64_t)y * out_row_bytes);
        for (unsigned x = 0; x < width; x++) {
            const int32_t yv = l[x], cb = c[x & ~1u], cr = c[(x & ~1u) + 1];
            uint32_t v;
            if (planes != 0) {
                v = (uint32_t)cr | ((uint32_t)yv << 8) | ((uint32_t)cb << 16);
            } else {
                const int32_t yy = k[0] * (yv - k[5]) + 32768;
                const int32_t r = (yy + k[1] * (cr - 128)) >> 16;
                const int32_t g = (yy - k[2] * (cb - 128) - k[3] * (cr - 128)) >> 16;
                const int32_t b = (yy + k[4] * (cb - 128)) >> 16;
                v = c8(r) | (c8(g) << 8) | (c8(b) << 16);
            }
            o[x] = v | 0xff000000u;
        }
    }
}

void hakios_metal_texture_ycbcr_touch(hakios_metal_texture *texture, uint64_t gen) { (void)texture; (void)gen; }
void hakios_metal_texture_xr_touch(hakios_metal_texture *texture, uint64_t seed) { (void)texture; (void)seed; }
int hakios_metal_xr_reuse_mode(void) { return 0; }
void hakios_metal_xr_reuse_stats(unsigned long long out[6]) { if (out) memset(out, 0, 6 * sizeof(*out)); }
void hakios_metal_xr_stats(unsigned long long out[10]) { if (out) memset(out, 0, 10 * sizeof(*out)); }
void hakios_metal_xr_gpu_stats(unsigned long long out[6]) { if (out) memset(out, 0, 6 * sizeof(*out)); }
void hakios_metal_ycbcr_stats(unsigned long long out[8]) { if (out) memset(out, 0, 8 * sizeof(*out)); }

/* --- Specialization & Control-Byte Analysis --- */

int
hakios_metal_known_control_mask(const void *fs_bitcode, size_t fs_size,
    const hakios_metal_constant *fs_constants, unsigned fs_count,
    unsigned binding, unsigned char *mask, size_t length)
{
    if (mask == nullptr || length == 0) return -1;
    int r = hakios_metal_function_control_bytes(fs_bitcode, fs_size, fs_constants, fs_count,
        binding, length, (uint8_t *)mask);
    if (mali_low_mem_active()) {
        mali_release_heap_pages();
    }
    if (r < 0) return -1;
    int count = 0;
    for (size_t i = 0; i < length; i++) {
        if (mask[i] != 0) count++;
    }
    return count;
}

int
hakios_metal_known_control_mask_cached(const void *fs_bitcode, size_t fs_size,
    const hakios_metal_constant *fs_constants, unsigned fs_count,
    unsigned binding, unsigned char *mask, size_t length)
{
    (void)fs_bitcode; (void)fs_size; (void)fs_constants; (void)fs_count;
    (void)binding; (void)mask; (void)length;
    return -2; /* cache miss -> caller invokes hakios_metal_known_control_mask */
}

int
hakios_metal_known_read_mask(const void *fs_bitcode, size_t fs_size,
    const hakios_metal_constant *fs_constants, unsigned fs_count,
    unsigned binding, unsigned char *mask, size_t length)
{
    return hakios_metal_known_control_mask(fs_bitcode, fs_size, fs_constants, fs_count,
        binding, mask, length);
}

int
hakios_metal_known_read_mask_cached(const void *fs_bitcode, size_t fs_size,
    const hakios_metal_constant *fs_constants, unsigned fs_count,
    unsigned binding, unsigned char *mask, size_t length)
{
    (void)fs_bitcode; (void)fs_size; (void)fs_constants; (void)fs_count;
    (void)binding; (void)mask; (void)length;
    return -2;
}

hakios_metal_program *
hakios_metal_program_specialize_vs(hakios_metal_program *base, const void *fs_bitcode, size_t fs_size,
    const hakios_metal_constant *fs_constants, unsigned fs_count, unsigned binding,
    const void *bytes, size_t length, int specialize_vs, const void *vs_bytes, size_t vs_length)
{
    (void)specialize_vs; (void)vs_bytes; (void)vs_length;
    return hakios_metal_program_specialize(base, fs_bitcode, fs_size, fs_constants, fs_count,
        binding, bytes, length);
}

hakios_metal_program *
hakios_metal_program_specialize_vs_cached(hakios_metal_program *base, const void *fs_bitcode, size_t fs_size,
    const hakios_metal_constant *fs_constants, unsigned fs_count, unsigned binding,
    const void *bytes, size_t length, int specialize_vs, const void *vs_bytes, size_t vs_length)
{
    (void)specialize_vs; (void)vs_bytes; (void)vs_length;
    return hakios_metal_program_specialize_cached(base, fs_bitcode, fs_size, fs_constants, fs_count,
        binding, bytes, length);
}

/* --- Command Buffer & Queue Recording Helpers --- */

void
hakios_metal_cb_post(hakios_metal_cb *cb, void (*fn)(void *context), void *context)
{
    (void)cb;
    if (fn != nullptr) {
        fn(context);
    }
}

int hakios_metal_queue_deferred(hakios_metal_queue *queue) { (void)queue; return 0; }
void hakios_metal_queue_set_deferred2(hakios_metal_queue *queue, int on, const char *name) { (void)queue; (void)on; (void)name; }
int hakios_metal_queue_defer_thread(hakios_metal_queue *queue, char *name, unsigned long size,
    int *policy, int *priority, int *qos, int *applied)
{
    (void)queue; (void)name; (void)size; (void)policy; (void)priority; (void)qos; (void)applied;
    return -1;
}
void hakios_metal_queue_set_priority(hakios_metal_queue *queue, unsigned priority) { (void)queue; (void)priority; }

int hakios_metal_cb_deferred(hakios_metal_cb *cb) { (void)cb; return 0; }
int hakios_metal_cb_pending(hakios_metal_cb *cb) { (void)cb; return 0; }
int hakios_metal_cb_defer_thread(hakios_metal_cb *cb, char *name, unsigned long size,
    int *policy, int *priority, int *qos, int *applied)
{
    (void)cb; (void)name; (void)size; (void)policy; (void)priority; (void)qos; (void)applied;
    return -1;
}
int hakios_metal_cb_defer_stats(hakios_metal_cb *cb, int64_t *work_ns, unsigned *jobs, unsigned *depth_at_commit)
{
    (void)cb;
    if (work_ns) *work_ns = 0;
    if (jobs) *jobs = 0;
    if (depth_at_commit) *depth_at_commit = 0;
    return -1;
}
void hakios_metal_defer_counts(unsigned long long out[6]) { if (out) memset(out, 0, 6 * sizeof(*out)); }

int
hakios_metal_cb_blit_slice(hakios_metal_cb *cb,
    hakios_metal_texture *from, unsigned from_level, unsigned from_slice,
    unsigned sx, unsigned sy, unsigned sw, unsigned sh,
    hakios_metal_texture *to, unsigned to_level, unsigned to_slice,
    unsigned dx, unsigned dy, unsigned dw, unsigned dh, int linear)
{
    if (sw == dw && sh == dh) {
        return hakios_metal_cb_blit_layer(cb, from, from_level, from_slice, sx, sy, sw, sh,
            to, to_level, to_slice, dx, dy);
    }
    if (from_slice == 0 && to_slice == 0) {
        return hakios_metal_cb_blit(cb, from, from_level, sx, sy, sw, sh,
            to, to_level, dx, dy, dw, dh, linear);
    }
    mali_set_error("scaled slice-to-slice blit not supported on Mali yet");
    return -1;
}

int
hakios_metal_cb_resolve_stencil(hakios_metal_cb *cb, hakios_metal_texture *from, hakios_metal_texture *to)
{
    (void)cb; (void)from; (void)to;
    mali_set_error("MSAA stencil resolve not supported on Mali yet");
    return -1;
}

void hakios_metal_cb_encoder_end(hakios_metal_cb *cb) { (void)cb; }
void hakios_metal_cb_memory_barrier(hakios_metal_cb *cb) { (void)cb; }
void hakios_metal_cb_compute_barrier(hakios_metal_cb *cb) { (void)cb; }
void hakios_metal_cb_use_buffer(hakios_metal_cb *cb, hakios_metal_buffer *b, int write) { (void)cb; (void)b; (void)write; }
void hakios_metal_cb_use_texture(hakios_metal_cb *cb, hakios_metal_texture *t, int write) { (void)cb; (void)t; (void)write; }
void hakios_metal_cb_set_viewports(hakios_metal_cb *cb, const struct hakios_metal_viewport *viewports,
    unsigned count, const struct hakios_metal_scissor *scissors, unsigned scissor_count)
{
    (void)cb; (void)viewports; (void)count; (void)scissors; (void)scissor_count;
}
void hakios_metal_cb_set_vertex_strides(hakios_metal_cb *cb, const uint32_t *strides, uint32_t mask)
{
    (void)cb; (void)strides; (void)mask;
}
void hakios_metal_cb_set_vertex_amplification(hakios_metal_cb *cb, unsigned count,
    const uint32_t *viewport_offsets, const uint32_t *rt_array_offsets)
{
    (void)cb; (void)count; (void)viewport_offsets; (void)rt_array_offsets;
}

int
hakios_metal_cb_copy_buffer_to_block_texture(hakios_metal_cb *cb, hakios_metal_buffer *from, uint64_t src_offset,
    uint64_t src_bytes_per_row, uint64_t src_bytes_per_image, hakios_metal_texture *to, unsigned dst_level,
    unsigned dst_slice, unsigned dst_x, unsigned dst_y, unsigned dst_z, unsigned w, unsigned h, unsigned d)
{
    (void)cb;
    if (from == nullptr || to == nullptr) { mali_set_error("null buffer or texture"); return -1; }
    const void *src = hakios_metal_buffer_contents(from);
    if (src == nullptr) { mali_set_error("unmapped source buffer"); return -1; }
    const unsigned z = dst_slice ? dst_slice : dst_z;
    return hakios_metal_texture_replace_3d(to, dst_level, dst_x, dst_y, z, w, h, d ? d : 1,
        (const uint8_t *)src + src_offset, src_bytes_per_row, src_bytes_per_image);
}

int
hakios_metal_cb_copy_block_texture_to_buffer(hakios_metal_cb *cb, hakios_metal_texture *from, unsigned src_level,
    unsigned src_slice, unsigned src_x, unsigned src_y, unsigned src_z, unsigned w, unsigned h, unsigned d,
    hakios_metal_buffer *to, uint64_t dst_offset, uint64_t dst_bytes_per_row, uint64_t dst_bytes_per_image)
{
    (void)cb;
    if (from == nullptr || to == nullptr) { mali_set_error("null buffer or texture"); return -1; }
    void *dst = hakios_metal_buffer_contents(to);
    if (dst == nullptr) { mali_set_error("unmapped destination buffer"); return -1; }
    const unsigned z = src_slice ? src_slice : src_z;
    return hakios_metal_texture_read_3d(from, src_level, src_x, src_y, z, w, h, d ? d : 1,
        (uint8_t *)dst + dst_offset, dst_bytes_per_row, dst_bytes_per_image);
}

int
hakios_metal_cb_copy_depth_stencil_to_buffer(hakios_metal_cb *cb, hakios_metal_texture *from, unsigned src_level,
    unsigned src_slice, unsigned src_x, unsigned src_y, unsigned w, unsigned h, hakios_metal_buffer *to,
    uint64_t dst_offset, uint64_t dst_bytes_per_row, unsigned blit_option)
{
    (void)cb; (void)from; (void)src_level; (void)src_slice; (void)src_x; (void)src_y;
    (void)w; (void)h; (void)to; (void)dst_offset; (void)dst_bytes_per_row; (void)blit_option;
    mali_set_error("depth/stencil plane copy to buffer not supported on Mali yet");
    return -1;
}

int
hakios_metal_cb_copy_buffer_to_depth_stencil(hakios_metal_cb *cb, hakios_metal_buffer *from, uint64_t src_offset,
    uint64_t src_bytes_per_row, hakios_metal_texture *to, unsigned dst_level, unsigned dst_slice,
    unsigned dst_x, unsigned dst_y, unsigned w, unsigned h, unsigned blit_option)
{
    (void)cb; (void)from; (void)src_offset; (void)src_bytes_per_row; (void)to;
    (void)dst_level; (void)dst_slice; (void)dst_x; (void)dst_y; (void)w; (void)h; (void)blit_option;
    mali_set_error("buffer copy to depth/stencil plane not supported on Mali yet");
    return -1;
}

/* --- Cross-Process Shared Events (Plugin Falls Back Cleanly to Userspace NamiMetalEvent) --- */

int hakios_metal_device_supports_shared_event(hakios_metal_device *dev) { (void)dev; return 0; }
void hakios_metal_cb_wait_shared_event(hakios_metal_cb *cb, uint32_t mach_port, uint64_t value, uint64_t timeout_ns)
{
    (void)cb; (void)mach_port; (void)value; (void)timeout_ns;
}
void hakios_metal_cb_signal_shared_event(hakios_metal_cb *cb, uint32_t mach_port, uint64_t value)
{
    (void)cb; (void)mach_port; (void)value;
}

/* --- Timestamps, Telemetry, Trace, UBWC, GMEM, Tessellation, Framecap --- */

int64_t hakios_metal_trace_now_ns(void) { return monotonicNowNs(); }
void hakios_metal_trace_set_sink(hakios_metal_trace_sink sink, void *ctx) { (void)sink; (void)ctx; }
void hakios_metal_set_notice(void (*fn)(const char *text)) { (void)fn; }

int
hakios_metal_device_sample_timestamps(hakios_metal_device *dev, uint64_t *cpu_ns, uint64_t *gpu_ns)
{
    (void)dev;
    const uint64_t now = (uint64_t)monotonicNowNs();
    if (cpu_ns != nullptr) *cpu_ns = now;
    if (gpu_ns != nullptr) *gpu_ns = now;
    return 0;
}

int
hakios_metal_cb_sample_timestamp(hakios_metal_cb *cb, hakios_metal_buffer *buf, uint32_t sample_index, int barrier)
{
    (void)cb; (void)barrier;
    if (buf == nullptr) return -1;
    uint64_t *slots = (uint64_t *)hakios_metal_buffer_contents(buf);
    const uint64_t len = hakios_metal_buffer_length(buf);
    if (slots == nullptr || ((uint64_t)sample_index + 1ULL) * sizeof(uint64_t) > len) return -1;
    slots[sample_index] = (uint64_t)monotonicNowNs();
    return 0;
}

uint64_t
hakios_metal_resolve_timestamp_ticks(uint64_t raw_ticks)
{
    return raw_ticks == 0 ? UINT64_MAX : raw_ticks;
}

int hakios_metal_ubwc(hakios_metal_device *device, unsigned *highest_bank_bit, unsigned *swizzle_levels, unsigned *macrotile_mode)
{
    (void)device;
    if (highest_bank_bit) *highest_bank_bit = 0;
    if (swizzle_levels) *swizzle_levels = 0;
    if (macrotile_mode) *macrotile_mode = 0;
    return 0;
}
void hakios_metal_ubwc_counts(unsigned long long out[3]) { if (out) memset(out, 0, 3 * sizeof(*out)); }
int hakios_metal_ubwc_rt_ok(unsigned width, unsigned height, unsigned usage) { (void)width; (void)height; (void)usage; return 0; }
void hakios_metal_fetch_counts(unsigned long long out[3]) { if (out) memset(out, 0, 3 * sizeof(*out)); }
void hakios_metal_pass_splits(unsigned long long out[4]) { if (out) memset(out, 0, 4 * sizeof(*out)); }
unsigned long long hakios_metal_fills_dropped(void) { return 0; }
void hakios_metal_cull_stats(unsigned long long out[8]) { if (out) memset(out, 0, 8 * sizeof(*out)); }

void hakios_metal_compile_stats(double *wait_ms, double *compile_ms, unsigned *hits, unsigned *misses)
{
    if (wait_ms) *wait_ms = 0.0;
    if (compile_ms) *compile_ms = 0.0;
    if (hits) *hits = 0;
    if (misses) *misses = 0;
}
void hakios_metal_compile_background(int on) { (void)on; }
unsigned hakios_metal_compile_stats_more(double *out, unsigned count)
{
    if (out != nullptr && count > 0) memset(out, 0, count * sizeof(double));
    return count > 7 ? 7 : count;
}
void hakios_metal_cache_totals(unsigned long long out[12]) { if (out) memset(out, 0, 12 * sizeof(*out)); }
const char *hakios_metal_cache_key(void) { return "mali-v10"; }
void hakios_metal_cache_rewarm(int (*busy)(void *), void *ctx, unsigned out[5])
{
    (void)busy; (void)ctx;
    if (out != nullptr) memset(out, 0, 5 * sizeof(*out));
}

size_t hakios_metal_fn_cache_load(const void *key, size_t key_len, void **out_blob)
{
    (void)key; (void)key_len;
    if (out_blob) *out_blob = nullptr;
    return 0;
}
void hakios_metal_fn_cache_save(const void *key, size_t key_len, const void *blob, size_t blob_len)
{
    (void)key; (void)key_len; (void)blob; (void)blob_len;
}
void hakios_metal_fn_cache_totals(unsigned long long out[4]) { if (out) memset(out, 0, 4 * sizeof(*out)); }

void hakios_metal_pool_stats(unsigned long long out[8]) { if (out) memset(out, 0, 8 * sizeof(*out)); }
unsigned long long
hakios_metal_pool_trim(int force)
{
    if (force != 0) {
        (void)mali_lowmem_trim_compiler();
        mali_release_heap_pages();
    }
    return 0;
}
void hakios_metal_rt_cache_stats(unsigned long long out[12]) { if (out) memset(out, 0, 12 * sizeof(*out)); }
void hakios_metal_rt_cache_set(hakios_metal_device *device, unsigned long long limit_bytes, unsigned slack_pct, unsigned long long zero_bytes)
{
    (void)device; (void)limit_bytes; (void)slack_pct; (void)zero_bytes;
}
void hakios_metal_heap_set(hakios_metal_device *device, int on, unsigned max_kb) { (void)device; (void)on; (void)max_kb; }
void hakios_metal_heap_stats(hakios_metal_device *device, unsigned long long out[10])
{
    (void)device;
    if (out) memset(out, 0, 10 * sizeof(*out));
}

unsigned hakios_metal_program_hangs(hakios_metal_program *program) { (void)program; return 0; }
void hakios_metal_program_set_raster(hakios_metal_program *program, int alpha_to_coverage, int alpha_to_one, int rasterize)
{
    (void)program; (void)alpha_to_coverage; (void)alpha_to_one; (void)rasterize;
}

int hakios_metal_program_set_tessellation(hakios_metal_program *program, unsigned partition_mode,
    unsigned max_tessellation_factor, int factor_scale_enabled, unsigned factor_format,
    unsigned cp_index_type, unsigned factor_step_function, unsigned output_winding)
{
    (void)program; (void)partition_mode; (void)max_tessellation_factor; (void)factor_scale_enabled;
    (void)factor_format; (void)cp_index_type; (void)factor_step_function; (void)output_winding;
    mali_set_error("hardware tessellation not supported on Mali yet");
    return -1;
}
int hakios_metal_program_is_tessellation(hakios_metal_program *program) { (void)program; return 0; }
void hakios_metal_cb_set_tessellation_factor_buffer(hakios_metal_cb *cb, hakios_metal_buffer *buffer,
    uint64_t offset, unsigned instance_stride)
{
    (void)cb; (void)buffer; (void)offset; (void)instance_stride;
}
void hakios_metal_cb_set_tessellation_factor_scale(hakios_metal_cb *cb, float scale) { (void)cb; (void)scale; }
int hakios_metal_cb_draw_patches(hakios_metal_cb *cb, hakios_metal_program *program,
    const struct hakios_metal_render_pass *pass, const struct hakios_metal_viewport *viewport,
    const struct hakios_metal_scissor *scissor,
    unsigned cp_count, unsigned patch_start, unsigned patch_count,
    hakios_metal_buffer *patch_index_buffer, uint64_t patch_index_offset,
    unsigned instance_count, unsigned base_instance,
    hakios_metal_buffer *const *vs_buffers, const uint64_t *vs_offsets, unsigned vs_count,
    hakios_metal_buffer *const *fs_buffers, const uint64_t *fs_offsets, unsigned fs_count,
    hakios_metal_texture *const *fs_textures, unsigned fs_texture_count,
    hakios_metal_sampler *const *fs_samplers, unsigned fs_sampler_count)
{
    (void)cb; (void)program; (void)pass; (void)viewport; (void)scissor;
    (void)cp_count; (void)patch_start; (void)patch_count; (void)patch_index_buffer; (void)patch_index_offset;
    (void)instance_count; (void)base_instance;
    (void)vs_buffers; (void)vs_offsets; (void)vs_count;
    (void)fs_buffers; (void)fs_offsets; (void)fs_count;
    (void)fs_textures; (void)fs_texture_count; (void)fs_samplers; (void)fs_sampler_count;
    mali_set_error("tessellation patch draw not supported on Mali yet");
    return -1;
}
int hakios_metal_cb_draw_indexed_patches(hakios_metal_cb *cb, hakios_metal_program *program,
    const struct hakios_metal_render_pass *pass, const struct hakios_metal_viewport *viewport,
    const struct hakios_metal_scissor *scissor,
    unsigned cp_count, unsigned patch_start, unsigned patch_count,
    hakios_metal_buffer *patch_index_buffer, uint64_t patch_index_offset,
    hakios_metal_buffer *cp_index_buffer, uint64_t cp_index_offset,
    unsigned instance_count, unsigned base_instance,
    hakios_metal_buffer *const *vs_buffers, const uint64_t *vs_offsets, unsigned vs_count,
    hakios_metal_buffer *const *fs_buffers, const uint64_t *fs_offsets, unsigned fs_count,
    hakios_metal_texture *const *fs_textures, unsigned fs_texture_count,
    hakios_metal_sampler *const *fs_samplers, unsigned fs_sampler_count)
{
    (void)cb; (void)program; (void)pass; (void)viewport; (void)scissor;
    (void)cp_count; (void)patch_start; (void)patch_count; (void)patch_index_buffer; (void)patch_index_offset;
    (void)cp_index_buffer; (void)cp_index_offset; (void)instance_count; (void)base_instance;
    (void)vs_buffers; (void)vs_offsets; (void)vs_count;
    (void)fs_buffers; (void)fs_offsets; (void)fs_count;
    (void)fs_textures; (void)fs_texture_count; (void)fs_samplers; (void)fs_sampler_count;
    mali_set_error("indexed tessellation patch draw not supported on Mali yet");
    return -1;
}

void hakios_metal_cb_set_gmem_auto(hakios_metal_cb *cb, int on) { (void)cb; (void)on; }
void hakios_metal_cb_set_gmem_max_tiles(hakios_metal_cb *cb, unsigned tiles) { (void)cb; (void)tiles; }
void hakios_metal_cb_set_gpu_stamps(hakios_metal_cb *cb, int on) { (void)cb; (void)on; }
void hakios_metal_cb_set_trace_draws(hakios_metal_cb *cb, int mode) { (void)cb; (void)mode; }
int hakios_metal_cb_trace_draw(hakios_metal_cb *cb, unsigned i, const char **name, unsigned *fs_words,
    unsigned *pass, unsigned area[4], int *gmem, double *gpu_us, double *cpu_us)
{
    (void)cb; (void)i; (void)name; (void)fs_words; (void)pass; (void)area; (void)gmem; (void)gpu_us; (void)cpu_us;
    return -1;
}
void hakios_metal_cb_trace_draw_cpu(hakios_metal_cb *cb, double us) { (void)cb; (void)us; }
int hakios_metal_cb_pass_info(hakios_metal_cb *cb, unsigned i, unsigned *format, unsigned *tiling,
    unsigned long long *cleared, unsigned long long *loaded, unsigned long long *stored)
{
    (void)cb; (void)i; (void)format; (void)tiling; (void)cleared; (void)loaded; (void)stored;
    return -1;
}
int hakios_metal_cb_pass_actions(hakios_metal_cb *cb, unsigned i, unsigned *load, unsigned *store)
{
    (void)cb; (void)i; (void)load; (void)store;
    return -1;
}
void hakios_metal_cb_gpu_split(hakios_metal_cb *cb, int64_t *queued, int64_t *running)
{
    if (queued) *queued = 0;
    if (running) *running = hakios_metal_cb_gpu_nanoseconds(cb);
}
int hakios_metal_cb_gpu_times(hakios_metal_cb *cb, int64_t *start_ns, int64_t *end_ns)
{
    (void)cb; (void)start_ns; (void)end_ns;
    return -1;
}
unsigned hakios_metal_perf(void) { return 0; }
void hakios_metal_cb_perf_begin(hakios_metal_cb *cb, unsigned kind) { (void)cb; (void)kind; }
void hakios_metal_cb_perf_end(hakios_metal_cb *cb, const char *label) { (void)cb; (void)label; }
int hakios_metal_cb_submit_times(hakios_metal_cb *cb, int64_t *committed_ns, int64_t *kernel_in_ns, int64_t *kernel_out_ns)
{
    (void)cb; (void)committed_ns; (void)kernel_in_ns; (void)kernel_out_ns;
    return -1;
}
int hakios_metal_cb_sync_counts(hakios_metal_cb *cb, unsigned long long *out, int n)
{
    (void)cb;
    if (out != nullptr && n > 0) memset(out, 0, (size_t)n * sizeof(*out));
    return 0;
}

int hakios_metal_framecap_active(void) { return 0; }
void hakios_metal_framecap_frame_end(const char *source) { (void)source; }
void hakios_metal_framecap_cb_event(hakios_metal_cb *cb, unsigned kind, unsigned stage, uint64_t pipeline_id,
    uint32_t lower_flags, uint64_t cpu_dur_ns, const uint32_t args[6], const char *name, const char *detail,
    const void *const_bytes, unsigned const_len)
{
    (void)cb; (void)kind; (void)stage; (void)pipeline_id; (void)lower_flags; (void)cpu_dur_ns;
    (void)args; (void)name; (void)detail; (void)const_bytes; (void)const_len;
}
void hakios_metal_framecap_cb_pipeline(hakios_metal_cb *cb, uint64_t pipeline_id, unsigned flags,
    const char *label, hakios_metal_program *program, hakios_metal_kernel *kernel, unsigned emulated_flags)
{
    (void)cb; (void)pipeline_id; (void)flags; (void)label; (void)program; (void)kernel; (void)emulated_flags;
}

/* --- Binary Archive & Stitch Cache Stubs --- */

struct hakios_metal_binary_archive {
    unsigned dummy;
};

hakios_metal_binary_archive *hakios_metal_binary_archive_new(void) { return new hakios_metal_binary_archive{0}; }
hakios_metal_binary_archive *hakios_metal_binary_archive_from_bytes(const void *data, size_t size)
{
    (void)data; (void)size;
    return new hakios_metal_binary_archive{0};
}
void hakios_metal_binary_archive_free(hakios_metal_binary_archive *ar) { delete ar; }
int hakios_metal_binary_archive_add_kernel(hakios_metal_binary_archive *ar, const void *bitcode, size_t size,
    const hakios_metal_constant *constants, unsigned count, const hakios_metal_linked *linked, unsigned linked_count)
{
    (void)ar; (void)bitcode; (void)size; (void)constants; (void)count; (void)linked; (void)linked_count;
    return 0;
}
int hakios_metal_binary_archive_add_render(hakios_metal_binary_archive *ar,
    const void *vs_bitcode, size_t vs_size, const hakios_metal_constant *vs_constants, unsigned vs_count,
    const void *fs_bitcode, size_t fs_size, const hakios_metal_constant *fs_constants, unsigned fs_count,
    const hakios_metal_linked *linked, unsigned linked_count, unsigned color_format)
{
    (void)ar; (void)vs_bitcode; (void)vs_size; (void)vs_constants; (void)vs_count;
    (void)fs_bitcode; (void)fs_size; (void)fs_constants; (void)fs_count;
    (void)linked; (void)linked_count; (void)color_format;
    return 0;
}
void hakios_metal_binary_archive_add_function(hakios_metal_binary_archive *ar, const char *name, const void *bitcode, size_t size)
{
    (void)ar; (void)name; (void)bitcode; (void)size;
}
int hakios_metal_binary_archive_serialize(hakios_metal_binary_archive *ar, void **out_data, size_t *out_size)
{
    (void)ar;
    if (out_data) *out_data = nullptr;
    if (out_size) *out_size = 0;
    return -1;
}
void hakios_metal_binary_archive_seed_cache(hakios_metal_binary_archive *ar) { (void)ar; }
unsigned hakios_metal_binary_archive_count(hakios_metal_binary_archive *ar) { (void)ar; return 0; }

size_t hakios_metal_stitch_cache_load(const void *key_data, size_t key_len, void **out_data)
{
    (void)key_data; (void)key_len;
    if (out_data) *out_data = nullptr;
    return 0;
}
int hakios_metal_stitch_cache_save(const void *key_data, size_t key_len, const void *metallib_data, size_t metallib_len)
{
    (void)key_data; (void)key_len; (void)metallib_data; (void)metallib_len;
    return 0;
}
void hakios_metal_stitch_cache_totals(unsigned long long out[4]) { if (out) memset(out, 0, 4 * sizeof(*out)); }
void hakios_metal_stitch_cache_clear_memo(void) {}
size_t hakios_metal_stitch_build_mtlb(const struct hakios_metal_stitch_fn *fns, size_t count, void **out_mtlb)
{
    (void)fns; (void)count;
    if (out_mtlb) *out_mtlb = nullptr;
    return 0;
}

}  // extern "C"
