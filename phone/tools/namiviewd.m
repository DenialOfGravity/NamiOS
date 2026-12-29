/*
 * namiviewd.m — On-demand, zero-idle-cost screen capture helper for NamiView (AGT-16).
 *
 * Renders the current LCD composition via CARenderServerRenderDisplay into a linear BGRA
 * IOSurface, computes a fast ~128 KB sampled 64-bit FNV-1a hash to skip unchanged frames
 * with zero JPEG encode CPU or bytes transferred, and otherwise downscales + JPEG-encodes
 * in memory using ImageIO.
 *
 * Build (phone/tools/build.sh):
 *   build namiviewd namiviewd.m -fobjc-arc -framework Foundation -framework CoreGraphics \
 *       -framework IOSurface -framework ImageIO -framework QuartzCore
 *
 * Modes:
 *   namiviewd --once  [--width 540] [--quality 65] [--prev-hash HEX]
 *     Writes either:
 *       UNCHANGED <16-hex-hash>\n
 *     or:
 *       FRAME <16-hex-hash> <width> <height> <byte_len>\n<raw JPEG bytes>
 *
 *   namiviewd --stdio [--width 540] [--quality 65]
 *     Persistent line-driven loop on stdin/stdout (single SSH pipe, zero background daemon):
 *       stdin:  SNAP [prev_hash]\n   -> UNCHANGED <hash>\n  or  FRAME <hash> <w> <h> <len>\n<bytes>
 *       stdin:  QUIT\n               -> exits 0 cleanly
 */
#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <IOSurface/IOSurfaceRef.h>
#import <ImageIO/ImageIO.h>
#include <dlfcn.h>
#include <errno.h>
#include <mach/mach.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef void (*ca_render_display_fn)(mach_port_t, CFStringRef, IOSurfaceRef, int, int);

/* Dynamic IOKit typedefs for live canvas detection without extra link flags. */
typedef mach_port_t io_object_t_dyn;
typedef io_object_t_dyn io_service_t_dyn;
typedef io_object_t_dyn io_connect_t_dyn;
typedef io_object_t_dyn io_registry_entry_t_dyn;
typedef CFMutableDictionaryRef (*io_service_matching_fn)(const char *);
typedef io_service_t_dyn (*io_service_get_matching_fn)(mach_port_t, CFDictionaryRef);
typedef CFTypeRef (*io_reg_search_prop_fn)(io_registry_entry_t_dyn, const char *, CFStringRef, CFAllocatorRef, uint32_t);
typedef kern_return_t (*io_service_open_fn)(io_service_t_dyn, task_port_t, uint32_t, io_connect_t_dyn *);
typedef kern_return_t (*io_service_close_fn)(io_connect_t_dyn);
typedef kern_return_t (*io_object_release_fn)(io_object_t_dyn);
typedef kern_return_t (*io_connect_call_scalar_fn)(io_connect_t_dyn, uint32_t, const uint64_t *, uint32_t, uint64_t *, uint32_t *);

static BOOL reg_u32_dyn(io_reg_search_prop_fn search_fn, io_registry_entry_t_dyn entry, CFStringRef key, uint32_t *out) {
    CFTypeRef prop = search_fn(entry, "IOService", key, kCFAllocatorDefault, 3);
    if (!prop) return NO;
    BOOL ok = NO;
    if (CFGetTypeID(prop) == CFDataGetTypeID() && CFDataGetLength((CFDataRef)prop) >= 4) {
        uint32_t v = 0;
        memcpy(&v, CFDataGetBytePtr((CFDataRef)prop), sizeof(v));
        if (v > 0) {
            *out = v;
            ok = YES;
        }
    } else if (CFGetTypeID(prop) == CFNumberGetTypeID()) {
        int32_t v = 0;
        if (CFNumberGetValue((CFNumberRef)prop, kCFNumberSInt32Type, &v) && v > 0) {
            *out = (uint32_t)v;
            ok = YES;
        }
    }
    CFRelease(prop);
    return ok;
}

static void detect_canvas_pixels(size_t *out_w, size_t *out_h) {
    *out_w = 1125;
    *out_h = 2436;
    void *iok = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY);
    if (!iok) return;

    io_service_matching_fn matching_fn = (io_service_matching_fn)dlsym(iok, "IOServiceMatching");
    io_service_get_matching_fn get_svc_fn = (io_service_get_matching_fn)dlsym(iok, "IOServiceGetMatchingService");
    io_reg_search_prop_fn search_fn = (io_reg_search_prop_fn)dlsym(iok, "IORegistryEntrySearchCFProperty");
    io_service_open_fn open_fn = (io_service_open_fn)dlsym(iok, "IOServiceOpen");
    io_service_close_fn close_fn = (io_service_close_fn)dlsym(iok, "IOServiceClose");
    io_object_release_fn release_fn = (io_object_release_fn)dlsym(iok, "IOObjectRelease");
    io_connect_call_scalar_fn scalar_fn = (io_connect_call_scalar_fn)dlsym(iok, "IOConnectCallScalarMethod");
    if (!matching_fn || !get_svc_fn || !release_fn) return;

    io_service_t_dyn fb = get_svc_fn(MACH_PORT_NULL, matching_fn("IOMobileFramebuffer"));
    if (!fb) return;

    uint32_t cw = 0, ch = 0;
    if (search_fn &&
        reg_u32_dyn(search_fn, fb, CFSTR("canvas-width"), &cw) &&
        reg_u32_dyn(search_fn, fb, CFSTR("canvas-height"), &ch) &&
        cw >= 320 && cw <= 4096 && ch >= 320 && ch <= 4096) {
        *out_w = (size_t)cw;
        *out_h = (size_t)ch;
        release_fn(fb);
        return;
    }

    if (open_fn && close_fn && scalar_fn) {
        io_connect_t_dyn conn = 0;
        if (open_fn(fb, mach_task_self(), 0, &conn) == KERN_SUCCESS) {
            uint64_t out[2] = { 0, 0 };
            uint32_t cnt = 2;
            if (scalar_fn(conn, 8, NULL, 0, out, &cnt) == KERN_SUCCESS &&
                out[0] >= 320 && out[0] <= 4096 && out[1] >= 320 && out[1] <= 4096) {
                *out_w = (size_t)out[0];
                *out_h = (size_t)out[1];
            }
            close_fn(conn);
        }
    }
    release_fn(fb);
}

static int write_all_fd(int fd, const void *buf, size_t n) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t off = 0;
    while (off < n) {
        ssize_t w = write(fd, p + off, n - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (w == 0) return -1;
        off += (size_t)w;
    }
    return 0;
}

/* Sample ~128 KB evenly across rows and compute 64-bit FNV-1a (<0.3 ms on arm64). */
static uint64_t hash_surface_sampled(const uint8_t *base, size_t src_w, size_t src_h, size_t src_row) {
    uint64_t h = 14695981039346656037ULL;
    const uint64_t prime = 1099511628211ULL;

    /* Mix dimensions so a canvas change always invalidates prev_hash. */
    h = (h ^ (uint64_t)src_w) * prime;
    h = (h ^ (uint64_t)src_h) * prime;

    size_t row_bytes = src_w * 4;
    if (row_bytes == 0 || src_h == 0) return h;

    const size_t target_bytes = 128 * 1024;
    size_t num_rows = target_bytes / row_bytes;
    if (num_rows < 16) num_rows = 16;
    if (num_rows > src_h) num_rows = src_h;

    for (size_t i = 0; i < num_rows; i++) {
        size_t y = (num_rows > 1) ? (i * (src_h - 1)) / (num_rows - 1) : 0;
        const uint8_t *row = base + y * src_row;
        for (size_t x = 0; x < row_bytes; x++) {
            h ^= (uint64_t)row[x];
            h *= prime;
        }
    }
    return h;
}

typedef struct {
    ca_render_display_fn render;
    IOSurfaceRef surf;
    size_t src_w, src_h, src_row;
    size_t out_w, out_h;
    int quality;
    CGColorSpaceRef cs;
    CGContextRef dst_ctx;
} CaptureCtx;

static int capture_ctx_init(CaptureCtx *ctx, size_t req_width, int quality) {
    memset(ctx, 0, sizeof(*ctx));
    void *qc = dlopen("/System/Library/Frameworks/QuartzCore.framework/QuartzCore", RTLD_NOW);
    if (!qc) {
        fprintf(stderr, "namiviewd: dlopen QuartzCore failed: %s\n", dlerror());
        return -1;
    }
    ctx->render = (ca_render_display_fn)dlsym(qc, "CARenderServerRenderDisplay");
    if (!ctx->render) {
        fprintf(stderr, "namiviewd: CARenderServerRenderDisplay not found\n");
        return -1;
    }

    detect_canvas_pixels(&ctx->src_w, &ctx->src_h);
    ctx->src_row = (ctx->src_w * 4 + 63) & ~63ul;

    size_t ow = req_width;
    if (ow < 64) ow = 64;
    if (ow > ctx->src_w) ow = ctx->src_w;
    size_t oh = (ctx->src_h * ow + ctx->src_w / 2) / ctx->src_w;
    if (oh < 64) oh = 64;
    if (oh & 1) oh++;
    ctx->out_w = ow;
    ctx->out_h = oh;
    ctx->quality = quality < 10 ? 10 : (quality > 100 ? 100 : quality);

    NSDictionary *props = @{
        @"IOSurfaceWidth": @(ctx->src_w),
        @"IOSurfaceHeight": @(ctx->src_h),
        @"IOSurfaceBytesPerElement": @4,
        @"IOSurfaceBytesPerRow": @(ctx->src_row),
        @"IOSurfaceAllocSize": @(ctx->src_row * ctx->src_h),
        @"IOSurfacePixelFormat": @(0x42475241), /* 'BGRA' */
    };
    ctx->surf = IOSurfaceCreate((__bridge CFDictionaryRef)props);
    if (!ctx->surf) {
        fprintf(stderr, "namiviewd: IOSurfaceCreate failed\n");
        return -1;
    }

    ctx->cs = CGColorSpaceCreateDeviceRGB();
    if (!ctx->cs) {
        fprintf(stderr, "namiviewd: CGColorSpaceCreateDeviceRGB failed\n");
        CFRelease(ctx->surf);
        ctx->surf = NULL;
        return -1;
    }

    if (ctx->out_w != ctx->src_w || ctx->out_h != ctx->src_h) {
        size_t dst_row = (ctx->out_w * 4 + 63) & ~63ul;
        CGBitmapInfo bi = (CGBitmapInfo)(kCGBitmapByteOrder32Little | kCGImageAlphaNoneSkipFirst);
        ctx->dst_ctx = CGBitmapContextCreate(NULL, ctx->out_w, ctx->out_h, 8, dst_row, ctx->cs, bi);
        if (!ctx->dst_ctx) {
            fprintf(stderr, "namiviewd: CGBitmapContextCreate failed\n");
            CGColorSpaceRelease(ctx->cs);
            CFRelease(ctx->surf);
            ctx->cs = NULL;
            ctx->surf = NULL;
            return -1;
        }
        CGContextSetInterpolationQuality(ctx->dst_ctx, kCGInterpolationLow);
    }
    return 0;
}

static void capture_ctx_destroy(CaptureCtx *ctx) {
    if (ctx->dst_ctx) { CGContextRelease(ctx->dst_ctx); ctx->dst_ctx = NULL; }
    if (ctx->cs) { CGColorSpaceRelease(ctx->cs); ctx->cs = NULL; }
    if (ctx->surf) { CFRelease(ctx->surf); ctx->surf = NULL; }
}

static int capture_and_emit(CaptureCtx *ctx, const char *prev_hash) {
    @autoreleasepool {
        ctx->render(0, CFSTR("LCD"), ctx->surf, 0, 0);

        if (IOSurfaceLock(ctx->surf, kIOSurfaceLockReadOnly, NULL) != KERN_SUCCESS) {
            const char *err = "ERR lock failed\n";
            (void)write_all_fd(STDOUT_FILENO, err, strlen(err));
            return -1;
        }

        const uint8_t *base = (const uint8_t *)IOSurfaceGetBaseAddress(ctx->surf);
        if (!base) {
            IOSurfaceUnlock(ctx->surf, kIOSurfaceLockReadOnly, NULL);
            const char *err = "ERR null surface base\n";
            (void)write_all_fd(STDOUT_FILENO, err, strlen(err));
            return -1;
        }

        uint64_t h = hash_surface_sampled(base, ctx->src_w, ctx->src_h, ctx->src_row);
        char hstr[20];
        snprintf(hstr, sizeof(hstr), "%016llx", (unsigned long long)h);

        if (prev_hash && prev_hash[0] != '\0' && strcasecmp(prev_hash, hstr) == 0) {
            IOSurfaceUnlock(ctx->surf, kIOSurfaceLockReadOnly, NULL);
            char line[64];
            int n = snprintf(line, sizeof(line), "UNCHANGED %s\n", hstr);
            return write_all_fd(STDOUT_FILENO, line, (size_t)n);
        }

        CGBitmapInfo bi = (CGBitmapInfo)(kCGBitmapByteOrder32Little | kCGImageAlphaNoneSkipFirst);
        CGDataProviderRef prov = CGDataProviderCreateWithData(NULL, base, ctx->src_row * ctx->src_h, NULL);
        CGImageRef src_img = prov ? CGImageCreate(ctx->src_w, ctx->src_h, 8, 32, ctx->src_row,
                                                  ctx->cs, bi, prov, NULL, false, kCGRenderingIntentDefault) : NULL;

        CGImageRef enc_img = NULL;
        if (src_img) {
            if (ctx->dst_ctx) {
                CGContextDrawImage(ctx->dst_ctx, CGRectMake(0, 0, (CGFloat)ctx->out_w, (CGFloat)ctx->out_h), src_img);
                enc_img = CGBitmapContextCreateImage(ctx->dst_ctx);
                CGImageRelease(src_img);
                src_img = NULL;
                if (prov) { CGDataProviderRelease(prov); prov = NULL; }
                /* Done reading IOSurface once drawn into dst_ctx. */
                IOSurfaceUnlock(ctx->surf, kIOSurfaceLockReadOnly, NULL);
            } else {
                enc_img = src_img;
                src_img = NULL;
            }
        } else {
            if (prov) { CGDataProviderRelease(prov); prov = NULL; }
            IOSurfaceUnlock(ctx->surf, kIOSurfaceLockReadOnly, NULL);
            const char *err = "ERR cgimage create failed\n";
            (void)write_all_fd(STDOUT_FILENO, err, strlen(err));
            return -1;
        }

        NSMutableData *jpeg = [NSMutableData dataWithCapacity:65536];
        BOOL enc_ok = NO;
        if (enc_img) {
            CGImageDestinationRef dest = CGImageDestinationCreateWithData(
                (__bridge CFMutableDataRef)jpeg, CFSTR("public.jpeg"), 1, NULL);
            if (dest) {
                NSDictionary *opts = @{
                    (__bridge NSString *)kCGImageDestinationLossyCompressionQuality: @((double)ctx->quality / 100.0)
                };
                CGImageDestinationAddImage(dest, enc_img, (__bridge CFDictionaryRef)opts);
                enc_ok = CGImageDestinationFinalize(dest);
                CFRelease(dest);
            }
            CGImageRelease(enc_img);
        }
        if (!ctx->dst_ctx) {
            if (prov) CGDataProviderRelease(prov);
            IOSurfaceUnlock(ctx->surf, kIOSurfaceLockReadOnly, NULL);
        }

        if (!enc_ok || [jpeg length] == 0) {
            const char *err = "ERR jpeg encode failed\n";
            (void)write_all_fd(STDOUT_FILENO, err, strlen(err));
            return -1;
        }

        char hdr[128];
        int hn = snprintf(hdr, sizeof(hdr), "FRAME %s %zu %zu %lu\n",
                          hstr, ctx->out_w, ctx->out_h, (unsigned long)[jpeg length]);
        if (write_all_fd(STDOUT_FILENO, hdr, (size_t)hn) != 0) return -1;
        if (write_all_fd(STDOUT_FILENO, [jpeg bytes], [jpeg length]) != 0) return -1;
        return 0;
    }
}

static void usage(void) {
    fprintf(stderr,
        "usage: namiviewd [--once | --stdio] [--width 540] [--quality 65] [--prev-hash HEX]\n");
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    BOOL mode_stdio = NO;
    size_t req_width = 540;
    int quality = 65;
    const char *prev_hash = NULL;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--once")) {
            mode_stdio = NO;
        } else if (!strcmp(argv[i], "--stdio")) {
            mode_stdio = YES;
        } else if (!strcmp(argv[i], "--width") && i + 1 < argc) {
            long w = strtol(argv[++i], NULL, 10);
            if (w >= 64 && w <= 4096) req_width = (size_t)w;
        } else if (!strcmp(argv[i], "--quality") && i + 1 < argc) {
            quality = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--prev-hash") && i + 1 < argc) {
            prev_hash = argv[++i];
        } else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            usage();
            return 0;
        } else {
            fprintf(stderr, "namiviewd: unknown arg: %s\n", argv[i]);
            usage();
            return 2;
        }
    }

    CaptureCtx ctx;
    if (capture_ctx_init(&ctx, req_width, quality) != 0) {
        return 1;
    }

    int rc = 0;
    if (!mode_stdio) {
        rc = capture_and_emit(&ctx, prev_hash) == 0 ? 0 : 1;
    } else {
        char line[256];
        while (fgets(line, sizeof(line), stdin) != NULL) {
            size_t len = strlen(line);
            while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
                line[--len] = '\0';
            }
            if (len == 0) continue;
            if (!strcmp(line, "QUIT") || !strcmp(line, "quit")) {
                break;
            }
            if (!strcmp(line, "SNAP") || !strncmp(line, "SNAP ", 5)) {
                const char *ph = (len > 5) ? line + 5 : NULL;
                while (ph && *ph == ' ') ph++;
                if (capture_and_emit(&ctx, ph) != 0) {
                    rc = 1;
                    break;
                }
            } else {
                const char *err = "ERR unknown command\n";
                if (write_all_fd(STDOUT_FILENO, err, strlen(err)) != 0) {
                    rc = 1;
                    break;
                }
            }
        }
    }

    capture_ctx_destroy(&ctx);
    return rc;
}
