/*
 * hm3dtest (GPU-44): the Metal features a 3D engine leans on, each drawn or copied offscreen and read back, on one plug-in
 * bundle loaded into this process alone. Nothing of the system is changed.
 *   hm3dtest [NAME,...]           the tests (all without a name); one line each, "ok" or "FAIL" with the numbers
 *   HM3D_BUNDLE=PATH              the bundle (default /System/Library/Extensions/NamiMetal.bundle); HM_* variables apply
 *   HM3D_OUT=DIR                  pictures there as raw pixels: SceneKit's (scene-WxH.rgba), the multisample cases' (ms-CASE.raw)
 *   HM3D_CASE=NAME                one of the multisample cases (bgra8, half, ...) alone
 *   HM3D_DUMP=DIR                 every pipeline's functions there as AIR bitcode (NAME-N.air), for air2nir on the build host
 * The shaders are Metal source below, compiled by the phone's own MTLCompilerService.
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <SceneKit/SceneKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurfaceRef.h>
#import <objc/message.h>
#import <objc/runtime.h>
#import <unistd.h>

static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;
static id<MTLLibrary> lib;
static int failed, ran;

static NSString *const kSource = @""
"#include <metal_stdlib>\nusing namespace metal;\n"
"struct V { float4 p [[position]]; float4 c; };\n"
"struct U { float4 rect; float4 color; float z; };\n"
"vertex V vquad(uint i [[vertex_id]], constant U &u [[buffer(0)]]) {\n"
"  float2 k = float2(i & 1, (i >> 1) & 1); V o; o.p = float4(mix(u.rect.xy, u.rect.zw, k), u.z, 1); o.c = u.color; return o; }\n"
"fragment float4 overit(V v [[stage_in]], float4 under [[color(0)]]) { return float4(mix(under.rgb, v.c.rgb, v.c.a), 1); }\n"
/* cell N of 82 x 82 over the rect's corner and size, two triangles, a little relief in its colour */
"vertex V vmesh(uint i [[vertex_id]], constant U &u [[buffer(0)]]) {\n"
"  const uint k[6] = { 0, 1, 2, 2, 1, 3 }; uint c = i / 6, v = k[i % 6]; float2 g = float2(c % 82 + (v & 1), c / 82 + (v >> 1)) / 82; V o;\n"
"  float h = sin(g.x * 20) * cos(g.y * 20); o.p = float4(u.rect.xy + g * u.rect.zw, u.z + h * 0.01, 1); o.c = float4(u.color.rgb + h * 0.1, 1); return o; }\n"
/* vertices of a grid 600 wide by their index alone: nothing but the position; the same with N rounds of arithmetic; and read from a buffer */
"vertex float4 vgrid(uint i [[vertex_id]], constant U &u [[buffer(0)]]) { return float4(u.rect.xy + float2(i % 600, i / 600) * u.rect.zw, u.z, 1); }\n"
"vertex float4 vwork(uint i [[vertex_id]], constant U &u [[buffer(0)]]) { float2 g = float2(i % 600, i / 600); float4 a = float4(g, u.z, 1);\n"
"  for (int k = 0; k < 40; k++) a = fma(a, u.color, a.yzwx); return float4(u.rect.xy + g * u.rect.zw + a.xy * 1e-30, u.z, 1); }\n"
"vertex float4 vread(uint i [[vertex_id]], constant U &u [[buffer(0)]], const device float2 *g [[buffer(1)]]) { return float4(u.rect.xy + g[i] * u.rect.zw, u.z, 1); }\n"
/* a matrix of its own an instance, as Maps' ground reads one; and a colour out of a 3D table a vertex */
"vertex float4 vinst(uint i [[vertex_id]], uint n [[instance_id]], constant U &u [[buffer(0)]], const device float4x4 *m [[buffer(1)]]) {\n"
"  return m[n] * float4(u.rect.xy + float2(i % 600, i / 600) * u.rect.zw, u.z, 1); }\n"
"vertex V vlut(uint i [[vertex_id]], constant U &u [[buffer(0)]], texture3d<half> t [[texture(0)]]) {\n"
"  constexpr sampler s(filter::linear); V o; float2 g = float2(i % 600, i / 600); o.p = float4(u.rect.xy + g * u.rect.zw, u.z, 1); o.c = float4(t.sample(s, float3(g / 600, 0.5), level(0))); return o; }\n"
"struct VV { float4 p [[position]]; float4 a, b, c, d; };\n"
"vertex VV vwide(uint i [[vertex_id]], constant U &u [[buffer(0)]]) { VV o; float2 g = float2(i % 600, i / 600); o.p = float4(u.rect.xy + g * u.rect.zw, u.z, 1); o.a = g.xyxy; o.b = g.yxyx; o.c = o.p; o.d = o.p.yxwz; return o; }\n"
"fragment float4 fwide(VV v [[stage_in]]) { return v.a + v.b + v.c + v.d; }\n"
"fragment float4 fone() { return float4(1); }\n"
"struct VL { float4 p [[position]]; float4 c; uint layer [[render_target_array_index]]; };\n"
/* instance N into layer N, or (vport) through viewport N; its red is (N + 1) / 8 */
"vertex VL vlayer(uint i [[vertex_id]], uint n [[instance_id]], constant U &u [[buffer(0)]]) {\n"
"  float2 k = float2(i & 1, (i >> 1) & 1); VL o; o.p = float4(mix(u.rect.xy, u.rect.zw, k), u.z + n * 0.05, 1); o.c = float4((n + 1) / 8.0, 0, 0, 1); o.layer = n; return o; }\n"
"struct VP { float4 p [[position]]; float4 c; ushort view [[viewport_array_index]]; };\n"
"vertex VP vview(uint i [[vertex_id]], uint n [[instance_id]], constant U &u [[buffer(0)]]) {\n"
"  float2 k = float2(i & 1, (i >> 1) & 1); VP o; o.p = float4(mix(u.rect.xy, u.rect.zw, k), u.z, 1); o.c = float4((n + 1) / 8.0, 0, 0, 1); o.view = n; return o; }\n"
"struct FL { float4 p [[position]]; float4 c; uint layer [[render_target_array_index]]; };\n"
"fragment float4 flayer(FL v [[stage_in]]) { return float4(v.c.r, (v.layer + 1) / 8.0, 0, 1); }\n"
"struct FP { float4 p [[position]]; float4 c; uint view [[viewport_array_index]]; };\n"
"fragment float4 fview(FP v [[stage_in]]) { return float4(v.c.r, (v.view + 1) / 8.0, 0, 1); }\n"
"fragment float4 stencilt(float4 p [[position]], texture2d<uint> t [[texture(0)]]) { return float4(t.read(uint2(p.xy)).r * 10 / 255.0); }\n"
"struct SI { float3 p [[attribute(0)]]; float4 c [[attribute(1)]]; };\n"
"kernel void deform(SI v [[stage_in]], uint i [[thread_position_in_grid]], device float4 *o [[buffer(0)]]) { o[2 * i] = float4(v.p, 1); o[2 * i + 1] = v.c; }\n"
"kernel void filllevel(texture2d<float, access::write> o [[texture(0)]], constant uint &l [[buffer(0)]], uint2 p [[thread_position_in_grid]]) {\n"
"  if (p.x < o.get_width(l) && p.y < o.get_height(l)) o.write(float4(l + 1, p.x, p.y, 1), p, l); }\n"
"kernel void downlevel(texture2d<float, access::read_write> t [[texture(0)]], constant uint &l [[buffer(0)]], uint2 p [[thread_position_in_grid]]) {\n"
"  t.write(t.read(p * 2, l - 1) + float4(100, 0, 0, 0), p, l); }\n"
"kernel void cubedepth(depthcube<float> d [[texture(0)]], device float *o [[buffer(0)]]) {\n"
"  constexpr sampler s(coord::normalized, filter::nearest);\n"
"  const float3 dir[6] = { {1,0,0}, {-1,0,0}, {0,1,0}, {0,-1,0}, {0,0,1}, {0,0,-1} };\n"
"  for (uint i = 0; i < 6; i++) o[i] = d.sample(s, dir[i], level(0)); }\n"
"struct VC { float4 p [[position]]; float4 c; float clip [[clip_distance]] [6]; };\n"
"vertex VC vclip(uint i [[vertex_id]], constant U &u [[buffer(0)]]) {\n"
"  float2 k = float2(i & 1, (i >> 1) & 1); VC o; o.p = float4(mix(u.rect.xy, u.rect.zw, k), u.z, 1); o.c = u.color;\n"
"  for (int n = 0; n < 6; n++) o.clip[n] = 1; o.clip[0] = o.p.x; o.clip[5] = 0.5 - o.p.y; return o; }\n"
"struct FC { float4 p [[position]]; float4 c; };\n"
"fragment float4 flatc(FC v [[stage_in]]) { return v.c; }\n"
"fragment float4 flat(V v [[stage_in]]) { return v.c; }\n"
/* a map's tile, as VectorKit names and places it (the driver knows it by this), and a costly background */
"namespace PolygonFill { struct In { float4 v [[attribute(0)]]; }; struct View { float4x4 m; float a; }; struct Fill { float4x4 m; float4 color; float s; float2 o, k; };\n"
"vertex V polygonFill_vertex(In i [[stage_in]], constant View &view [[buffer(1)]], constant Fill &f [[buffer(3)]]) {\n"
"  float2 q = i.v.xy * f.k + f.o; float4 t = f.m[0] * q.x + f.m[1] * q.y + f.m[3]; V o; o.p = view.m * float4(t.xy, i.v.z * 2 - 1, 1); o.c = f.color; return o; } }\n"
"fragment float4 costly(V v [[stage_in]]) { float4 a = v.p * 0.001; for (int k = 0; k < 40; k++) a = fma(a, v.c, a.yzwx * 0.5); return float4(fract(a.xyz), 1); }\n"
"fragment float4 tex(V v [[stage_in]], texture2d<float> t [[texture(0)]]) { return t.read(uint2(v.p.xy)); }\n"
"fragment half4 texh(V v [[stage_in]], texture2d<half> t [[texture(0)]]) { constexpr sampler s(filter::linear); return t.sample(s, v.p.xy / 64); }\n"
"fragment float4 lod(V v [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) { return t.sample(s, float2(0.5), level(8)); }\n"
"fragment float4 deptht(V v [[stage_in]], depth2d<float> t [[texture(0)]]) { return float4(t.read(uint2(v.p.xy)), 0, 0, 1); }\n"
"fragment float4 count(V v [[stage_in]], device atomic_uint *n [[buffer(1)]]) { atomic_fetch_add_explicit(n, 1, memory_order_relaxed); return v.c; }\n"
"[[early_fragment_tests]] fragment float4 countEarly(V v [[stage_in]], device atomic_uint *n [[buffer(1)]]) { atomic_fetch_add_explicit(n, 1, memory_order_relaxed); return v.c; }\n"
"fragment float4 store(V v [[stage_in]], device float4 *o [[buffer(1)]]) { o[uint(v.p.x) + 64 * uint(v.p.y)] = float4(v.p.xy, 1, 1) / 64; return v.c; }\n"
"fragment float4 load(V v [[stage_in]], const device float4 *o [[buffer(1)]]) { return o[uint(v.p.x) + 64 * uint(v.p.y)]; }\n"
"vertex void vstore(uint i [[vertex_id]], device uint *o [[buffer(1)]]) { o[i] = i * 3 + 7; }\n"
"kernel void args(device uint *a [[buffer(0)]]) { a[0] = 4; a[1] = 1; a[2] = 0; a[3] = 0; }\n"
"kernel void dargs(device uint *a [[buffer(0)]]) { a[0] = 5; a[1] = 3; a[2] = 2; }\n"
/* (GPU-50) one flat component between two smooth floats; the fine derivative of a checkerboard; the levels a lookup would take */
"struct VS { float4 p [[position]]; float a; float3 f [[flat]]; float b; };\n"
"vertex VS vsparse(uint i [[vertex_id]]) { float2 k = float2(i == 1 ? 2 : 0, i == 2 ? 2 : 0); VS o; o.p = float4(k * 2 - 1, 0.5, 1); o.a = k.x; o.b = k.y; o.f = float3(9, 9, 0.2 + 0.4 * i); return o; }\n"
"struct FS { float4 p [[position]]; float a; float3 f [[flat]]; float b; };\n"
"fragment float4 fsparse(FS v [[stage_in]]) { return float4(v.a, v.f.z, v.b, 1); }\n"
"fragment float4 fderiv(V v [[stage_in]]) { uint2 q = uint2(v.p.xy) & 1; float f = q.x & q.y; return float4(abs(dfdx(f)), abs(dfdy(f)), fwidth(f) * 0.5, 1); }\n"
"fragment float2 ftwo(V v [[stage_in]]) { return float2(0.2, 0.4); }\n"
"fragment float4 flods(V v [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]], constant float &k [[buffer(1)]]) {\n"
"  float2 uv = v.p.xy * k / 64; return float4(t.calculate_unclamped_lod(s, uv) + 4, t.calculate_clamped_lod(s, uv) + 4, 0, 16) / 16; }\n"
"fragment float4 foffs(V v [[stage_in]], texture2d<float> t [[texture(0)]]) { constexpr sampler s(filter::nearest);\n"
"  float2 uv = v.p.xy / 64; return float4(t.sample(s, uv, int2(-3, 2)).rg, t.gather(s, uv + 0.5 / 64, int2(-2, 1)).x, 1); }\n"
"fragment float4 fholes(V v [[stage_in]]) { if ((uint(v.p.x) ^ uint(v.p.y)) & 1) discard_fragment(); return v.c; }\n"
"struct Who { uint3 g, group, local, size, groups, grid; uint index; };\n"
"kernel void who(device Who *o [[buffer(0)]], device atomic_uint *n [[buffer(1)]], uint3 g [[thread_position_in_grid]], uint3 group [[threadgroup_position_in_grid]],\n"
"  uint3 local [[thread_position_in_threadgroup]], uint3 size [[threads_per_threadgroup]], uint3 groups [[threadgroups_per_grid]], uint3 grid [[threads_per_grid]],\n"
"  uint index [[thread_index_in_threadgroup]]) {\n"
"  uint i = g.x + grid.x * (g.y + grid.y * g.z); atomic_fetch_add_explicit(&n[i], 1, memory_order_relaxed);\n"
"  o[i].g = g; o[i].group = group; o[i].local = local; o[i].size = size; o[i].groups = groups; o[i].grid = grid; o[i].index = index; }\n"
"kernel void share(device uint2 *o [[buffer(0)]], threadgroup uint *a [[threadgroup(0)]], uint3 g [[thread_position_in_grid]], uint3 size [[threads_per_threadgroup]],\n"
"  uint3 grid [[threads_per_grid]], uint index [[thread_index_in_threadgroup]]) {\n"
"  threadgroup uint b[64]; uint i = g.x + grid.x * (g.y + grid.y * g.z), n = size.x * size.y * size.z; uint2 s = 0;\n"
"  a[index] = i + 1; b[n - 1 - index] = 3 * i; threadgroup_barrier(mem_flags::mem_threadgroup);\n"
"  for (uint k = 0; k < n; k++) { s.x += a[k]; s.y += b[k]; } o[i] = s; }\n"
/* (GPU-53) BC1-BC7, new formats, texture_buffer, 2d_ms_array, MSAA/PrimID/stencil-ref fragment wiring */
"fragment float4 ftexc(V v [[stage_in]], texture2d<float> t [[texture(0)]]) { constexpr sampler s(filter::nearest); return t.sample(s, float2(0.5)); }\n"
"fragment float4 ftexs(V v [[stage_in]], texture2d<float> t [[texture(0)]]) { constexpr sampler s(filter::nearest); return float4(t.sample(s, float2(0.5)).rg * 0.5 + 0.5, 0, 1); }\n"
"fragment uint4 fu10() { return uint4(1000, 500, 250, 3); }\n"
"fragment float4 fu10r(V v [[stage_in]], texture2d<uint> t [[texture(0)]]) { uint4 u = t.read(uint2(v.p.xy)); return float4(u.r / 1023.0, u.g / 1023.0, u.b / 1023.0, u.a / 3.0); }\n"
"kernel void kcopy(const device uint *src [[buffer(0)]], device uint *dst [[buffer(1)]], uint i [[thread_position_in_grid]]) { dst[i] = src[i] ^ 0x5a5a5a5au; }\n"
"kernel void ktexbuf(texture_buffer<float, access::read> src [[texture(0)]], texture_buffer<float, access::write> dst [[texture(1)]], device uint *meta [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n"
"  uint w = src.get_width(); if (i == 0) meta[0] = w; if (i < w) { float4 v = src.read(i); dst.write(v + float4(1, 2, 3, 4), i); } }\n"
"fragment float4 fmsarr(V v [[stage_in]], texture2d_ms_array<float, access::read> t [[texture(0)]], constant uint &sl [[buffer(0)]]) {\n"
"  float4 acc = 0; for (uint s = 0; s < 4; s++) acc += t.read(uint2(v.p.xy), sl, s); return acc * 0.25; }\n"
"vertex float4 v2tri(uint i [[vertex_id]]) {\n"
"  const float2 p[6] = { {-1,-1}, {0,-1}, {-1,1}, {0,-1}, {1,-1}, {1,1} }; return float4(p[i], 0.5, 1); }\n"
"fragment float4 fprimid(uint pid [[primitive_id]]) { return pid == 0 ? float4(1, 0, 0, 1) : float4(0, 1, 0, 1); }\n"
"struct SmOut { float4 c [[color(0)]]; uint mask [[sample_mask]]; };\n"
"fragment SmOut fsmout() { SmOut o; o.c = float4(1, 1, 1, 1); o.mask = 0x5u; return o; }\n"
"fragment float4 fsmin(uint sm [[sample_mask]]) { return float4((sm & 15) / 15.0, 1, 0, 1); }\n"
"fragment float4 fsampinfo(float4 p [[position]], uint sid [[sample_id]], device float4 *out [[buffer(0)]]) {\n"
"  if (uint(p.x) == 32 && uint(p.y) == 32) { float2 sp = get_sample_position(sid); out[sid] = float4(sp.x, sp.y, float(get_num_samples()), float(sid)); }\n"
"  return float4(float(sid) / 4.0, float(get_num_samples()) / 4.0, 0, 1); }\n"
"struct VMs { float4 p [[position]]; float2 uv_c; float2 uv_s; };\n"
"vertex VMs vms(uint i [[vertex_id]]) { float2 k = float2(i & 1, (i >> 1) & 1); VMs o; o.p = float4(k * 2 - 1, 0.5, 1); o.uv_c = k; o.uv_s = k; return o; }\n"
"struct FMs { float4 p [[position]]; float2 uv_c [[centroid_perspective]]; float2 uv_s [[sample_perspective]]; };\n"
"fragment float4 fmsbary(FMs in [[stage_in]]) { return float4(in.uv_c.x, in.uv_s.y, 0.5, 1); }\n"
"struct StOut { float4 c [[color(0)]]; uint s [[stencil]]; };\n"
"fragment StOut fstencilw(float4 p [[position]]) { StOut o; o.c = float4(0, 0, 1, 1); o.s = (uint(p.x) < 32) ? 0x5au : 0x22u; return o; }\n";

static void result(const char *name, BOOL ok, NSString *fmt, ...) NS_FORMAT_FUNCTION(3, 4);
static void result(const char *name, BOOL ok, NSString *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	printf("%-4s %-16s %s\n", ok ? "ok" : "FAIL", name, [[NSString alloc] initWithFormat:fmt arguments:ap].UTF8String);
	fflush(stdout);
	va_end(ap);
	ran++;
	failed += !ok;
}

struct U { float rect[4], color[4], z, pad[3]; };
static const struct U kFull = { { -1, -1, 1, 1 }, { 1, 0, 0, 1 }, 0.5f, { 0 } };

static id<MTLTexture> texture(MTLPixelFormat f, NSUInteger w, NSUInteger h, MTLTextureUsage usage, void (^more)(MTLTextureDescriptor *))
{
	MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:w height:h mipmapped:NO];

	d.usage = usage;
	d.storageMode = MTLStorageModeShared;
	if (more) more(d);
	return [dev newTextureWithDescriptor:d];
}
static id<MTLTexture> target(void) { return texture(MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, nil); }

static id<MTLRenderPipelineState> pipeline(NSString *vs, NSString *fs, MTLPixelFormat depth, void (^more)(MTLRenderPipelineDescriptor *))
{
	MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
	NSError *e = nil;

	d.vertexFunction = [lib newFunctionWithName:vs];
	d.fragmentFunction = fs ? [lib newFunctionWithName:fs] : nil;
	d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
	d.depthAttachmentPixelFormat = depth;
	if (more) more(d);
	id<MTLRenderPipelineState> p = [dev newRenderPipelineStateWithDescriptor:d error:&e];
	if (!p) printf("     pipeline %s+%s: %s\n", vs.UTF8String, fs.UTF8String ?: "nil", e.localizedDescription.UTF8String);
	return p;
}
static id<MTLDepthStencilState> depthState(MTLCompareFunction f, BOOL write)
{
	MTLDepthStencilDescriptor *d = [MTLDepthStencilDescriptor new];

	d.depthCompareFunction = f;
	d.depthWriteEnabled = write;
	return [dev newDepthStencilStateWithDescriptor:d];
}
static MTLRenderPassDescriptor *pass(id<MTLTexture> color, id<MTLTexture> depth)
{
	MTLRenderPassDescriptor *d = [MTLRenderPassDescriptor renderPassDescriptor];

	d.colorAttachments[0].texture = color;
	d.colorAttachments[0].loadAction = MTLLoadActionClear;
	d.colorAttachments[0].storeAction = MTLStoreActionStore;
	d.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
	d.depthAttachment.texture = depth;
	d.depthAttachment.loadAction = MTLLoadActionClear;
	d.depthAttachment.clearDepth = 1;
	d.depthAttachment.storeAction = MTLStoreActionStore;
	return d;
}
static void draw(id<MTLRenderCommandEncoder> e, id<MTLRenderPipelineState> p, struct U u)
{
	[e setRenderPipelineState:p];
	[e setVertexBytes:&u length:sizeof(u) atIndex:0];
	[e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
}
static NSString *finish(id<MTLCommandBuffer> cb)
{
	[cb commit];
	[cb waitUntilCompleted];
	return cb.error.localizedDescription;
}
static uint32_t pixel(id<MTLTexture> t, NSUInteger x, NSUInteger y, NSUInteger slice)
{
	uint32_t v = 0;

	[t getBytes:&v bytesPerRow:256 bytesPerImage:0 fromRegion:MTLRegionMake2D(x, y, 1, 1) mipmapLevel:0 slice:slice];
	return v;
}
/* how many of a 64x64 RGBA8 picture's pixels have a red over 127 */
static unsigned reds(id<MTLTexture> t)
{
	uint32_t p[64 * 64];
	unsigned n = 0;

	[t getBytes:p bytesPerRow:256 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
	for (unsigned i = 0; i < 64 * 64; i++) n += (p[i] & 0xff) > 127;
	return n;
}

static void t_caps(void)
{
	static const char *const q[] = { "supportsBaseVertexInstanceDrawing", "supportsTextureSwizzle", "supportsTextureCubeArray", "supportsMSAADepthResolve",
					 "supportsMSAAStencilResolve", "supportsUnalignedVertexFetch", "supportsDepthClipMode", "supportsLayeredRendering",
					 "supportsViewportAndScissorArray" };
	SEL views = sel_registerName("maxViewportCount");
	NSMutableString *s = [NSMutableString string];

	for (unsigned i = 0; i < sizeof(q) / sizeof(q[0]); i++) {
		SEL sel = sel_registerName(q[i]);
		[s appendFormat:@"%s=%d ", q[i] + 8, [dev respondsToSelector:sel] ? ((BOOL (*)(id, SEL))objc_msgSend)(dev, sel) : -1];
	}
	[s appendFormat:@"viewports=%lu", [dev respondsToSelector:views] ? (unsigned long)((NSUInteger (*)(id, SEL))objc_msgSend)(dev, views) : 0ul];
	result("caps", YES, @"%@", s);
}

static void t_lines(void)
{
	id<MTLTexture> t = target();
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass(t, nil)];
	struct U u = { { -0.8f, -0.8f, 0.8f, 0.8f }, { 1, 0, 0, 1 }, 0.5f, { 0 } };

	[e setTriangleFillMode:MTLTriangleFillModeLines];
	draw(e, pipeline(@"vquad", @"flat", MTLPixelFormatInvalid, nil), u);
	[e endEncoding];
	NSString *err = finish(cb);
	unsigned n = reds(t);

	result("fill-lines", !err && n > 150 && n < 400 && (pixel(t, 20, 24, 0) & 0xff) == 0, @"%u of 4096 pixels drawn (an outline and a diagonal), %@", n, err);
}

static void t_clamp(void)
{
	id<MTLTexture> t = target(), z = texture(MTLPixelFormatDepth32Float, 64, 64, MTLTextureUsageRenderTarget, nil);
	unsigned n[2];
	NSString *err = nil;

	for (int clamp = 0; clamp < 2; clamp++) {
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass(t, z)];
		struct U u = kFull;

		u.z = 1.5f;   /* past the far plane */
		[e setDepthStencilState:depthState(MTLCompareFunctionLessEqual, YES)];
		[e setDepthClipMode:clamp ? MTLDepthClipModeClamp : MTLDepthClipModeClip];
		draw(e, pipeline(@"vquad", @"flat", MTLPixelFormatDepth32Float, nil), u);
		[e endEncoding];
		err = finish(cb) ?: err;
		n[clamp] = reds(t);
	}
	result("depth-clamp", !err && n[0] == 0 && n[1] == 4096, @"clip draws %u, clamp %u pixels, %@", n[0], n[1], err);
}

static id<MTLTexture> samples(MTLPixelFormat f)
{
	return texture(f, 64, 64, MTLTextureUsageRenderTarget, ^(MTLTextureDescriptor *d) {
		d.textureType = MTLTextureType2DMultisample;
		d.sampleCount = 4;
		d.storageMode = MTLStorageModePrivate;
	});
}

static void t_msaa(void)
{
	/* alpha 0.5 to coverage: 2 of 4 samples; resolved into layer 2 of an array */
	id<MTLTexture> ms = samples(MTLPixelFormatRGBA8Unorm);
	id<MTLTexture> arr = texture(MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, ^(MTLTextureDescriptor *d) {
		d.textureType = MTLTextureType2DArray;
		d.arrayLength = 4;
	});
	MTLRenderPassDescriptor *d = pass(ms, nil);
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	struct U u = kFull;

	d.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
	d.colorAttachments[0].resolveTexture = arr;
	d.colorAttachments[0].resolveSlice = 2;
	u.color[3] = 0.5f;
	id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:d];
	draw(e, pipeline(@"vquad", @"flat", MTLPixelFormatInvalid, ^(MTLRenderPipelineDescriptor *p) {
		p.rasterSampleCount = 4;
		p.alphaToCoverageEnabled = YES;
	}), u);
	[e endEncoding];
	NSString *err = finish(cb);
	uint32_t in = pixel(arr, 30, 30, 2), out = pixel(arr, 30, 30, 1);

	result("a2c+slice", !err && (in & 0xff) > 90 && (in & 0xff) < 165, @"slice 2 has %08x (half red), slice 1 %08x, %@", in, out, err);
}

/* (GPU-46) 4-sample passes over many tiles: triangles with depth, resolved. Each case's picture is hashed, and written to
 * HM3D_OUT/ms-CASE.raw when that is set: HM_GMEM_MSAA=0 (samples in memory, the 2D engine's resolve) is the one to match */
static id<MTLTexture> sized(MTLPixelFormat f, NSUInteger w, NSUInteger h, NSUInteger n, BOOL memoryless)
{
	return texture(f, w, h, MTLTextureUsageRenderTarget | (n == 1 ? MTLTextureUsageShaderRead : 0), ^(MTLTextureDescriptor *d) {
		if (n > 1) {
			d.textureType = MTLTextureType2DMultisample;
			d.sampleCount = n;
			d.storageMode = memoryless ? MTLStorageModeMemoryless : MTLStorageModePrivate;
		} else if (memoryless) {
			d.storageMode = MTLStorageModeMemoryless;
		}
	});
}
static void triangles(id<MTLRenderCommandEncoder> e, id<MTLRenderPipelineState> p, unsigned seed, unsigned count, float size)
{
	srand(seed);
	[e setRenderPipelineState:p];
	[e setDepthStencilState:depthState(MTLCompareFunctionLess, YES)];
	for (unsigned i = 0; i < count; i++) {
		float r[8];
		for (unsigned k = 0; k < 8; k++) r[k] = (float)(rand() % 10000) / 10000;
		struct U u = { { r[0] * 2 - 1, r[1] * 2 - 1, r[0] * 2 - 1 + (r[2] - 0.5f) * size, r[1] * 2 - 1 + (r[3] - 0.5f) * size }, { r[4], r[5], r[6], 1 }, r[7], { 0 } };
		[e setVertexBytes:&u length:sizeof(u) atIndex:0];
		[e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:3];
	}
}
static void t_mstiles(void)
{
	static const struct { const char *name; MTLPixelFormat f; unsigned w, h, mode; } cases[] = {
		{ "rgba8", MTLPixelFormatRGBA8Unorm, 700, 444, 0 }, { "bgra8", MTLPixelFormatBGRA8Unorm, 1080, 1200, 0 }, { "odd-height", MTLPixelFormatBGRA8Unorm, 301, 203, 0 },
		{ "srgb", MTLPixelFormatBGRA8Unorm_sRGB, 700, 444, 0 }, { "half", MTLPixelFormatRGBA16Float, 700, 444, 0 },
		{ "two-passes", MTLPixelFormatBGRA8Unorm, 700, 444, 1 }, { "resolve-only", MTLPixelFormatBGRA8Unorm, 700, 444, 2 },
	};
	const char *dir = getenv("HM3D_OUT");

	for (unsigned c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
		if (getenv("HM3D_CASE") && strcmp(getenv("HM3D_CASE"), cases[c].name) != 0) continue;
		const unsigned w = cases[c].w, h = cases[c].h, mode = cases[c].mode;
		const MTLPixelFormat f = cases[c].f;
		const NSUInteger bpp = f == MTLPixelFormatRGBA16Float ? 8 : 4;
		id<MTLTexture> ms = sized(f, w, h, 4, mode == 0), z = sized(MTLPixelFormatDepth32Float_Stencil8, w, h, 4, mode == 0), out = sized(f, w, h, 1, NO);
		id<MTLRenderPipelineState> p = pipeline(@"vquad", @"flat", MTLPixelFormatDepth32Float_Stencil8, ^(MTLRenderPipelineDescriptor *d) {
			d.rasterSampleCount = 4;
			d.colorAttachments[0].pixelFormat = f;
			d.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
		});
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		MTLRenderPassDescriptor *d = pass(ms, z);
		d.stencilAttachment.texture = z;
		d.colorAttachments[0].clearColor = MTLClearColorMake(0.25, 0.5, 0.75, 1);
		if (mode != 0) {   /* the samples and depths kept by one pass and loaded by the next */
			id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:d];
			triangles(e, p, 1, 150, 1);
			[e endEncoding];
			d.colorAttachments[0].loadAction = d.depthAttachment.loadAction = MTLLoadActionLoad;
		}
		d.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
		d.colorAttachments[0].resolveTexture = out;
		d.depthAttachment.storeAction = d.stencilAttachment.storeAction = MTLStoreActionDontCare;
		id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:d];
		triangles(e, p, 2, mode == 2 ? 1 : 150, mode == 2 ? 0.1f : 1);
		[e endEncoding];
		NSString *err = finish(cb);
		NSMutableData *px = [NSMutableData dataWithLength:w * h * bpp];
		[out getBytes:px.mutableBytes bytesPerRow:w * bpp fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
		uint64_t k = 0xcbf29ce484222325ull;
		const uint8_t *b = px.bytes;
		unsigned colours = 0;
		for (NSUInteger i = 0; i < px.length; i++) k = (k ^ b[i]) * 0x100000001b3ull;
		for (NSUInteger i = bpp; i < px.length; i += bpp) colours += memcmp(b + i, b + i - bpp, bpp) != 0;
		if (dir) [px writeToFile:[NSString stringWithFormat:@"%s/ms-%s.raw", dir, cases[c].name] atomically:NO];
		result([NSString stringWithFormat:@"ms-%s", cases[c].name].UTF8String, !err && colours > w, @"%ux%u, %016llx, %u edges, %@", w, h, k, colours, err);
	}
}
/* (GPU-46) what a screen of 4 samples with depth and stencil costs the GPU, 300 small shapes and 20 large ones */
static void t_mscost(void)
{
	const unsigned w = 1080, h = 2340;
	id<MTLTexture> ms = sized(MTLPixelFormatBGRA8Unorm, w, h, 4, YES), z = sized(MTLPixelFormatDepth32Float_Stencil8, w, h, 4, YES), out = sized(MTLPixelFormatBGRA8Unorm, w, h, 1, NO);
	id<MTLRenderPipelineState> p = pipeline(@"vquad", @"flat", MTLPixelFormatDepth32Float_Stencil8, ^(MTLRenderPipelineDescriptor *d) {
		d.rasterSampleCount = 4;
		d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
		d.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
	});
	double best = 1e9, sum = 0;
	NSString *err = nil;

	for (unsigned n = 0; n < 60 && err == nil; n++) {
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		MTLRenderPassDescriptor *d = pass(ms, z);
		d.stencilAttachment.texture = z;
		d.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
		d.colorAttachments[0].resolveTexture = out;
		d.depthAttachment.storeAction = d.stencilAttachment.storeAction = MTLStoreActionDontCare;
		id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:d];
		triangles(e, p, 3, 300, 0.2f);
		triangles(e, p, 4, 20, 2);
		[e endEncoding];
		err = finish(cb) ?: err;
		const double t = (cb.GPUEndTime - cb.GPUStartTime) * 1e3;
		if (n >= 30) best = MIN(best, t), sum += t;
	}
	result("ms-cost", !err, @"%.2f ms GPU a frame at best, %.2f on average (30 frames), %@", best, sum / 30, err);
}

/* (GPU-46) a map's screen: one sample with depth and stencil, 8 full fills and N small shapes of their own constants, two
   pipelines in turn: what N adds in tiles is their state replayed a tile. The picture's hash is the same however it is drawn */
static void t_drawcost(void)
{
	const unsigned w = 1125, h = 2436, counts[] = { 0, 100, 400, 800, 800, 800, 160, 0 };
	/* HM3D_PRIVATE=1: a private colour target, which HM_UBWC_RT compresses; the hash is then of a copy */
	const BOOL private = getenv("HM3D_PRIVATE") != NULL;
	id<MTLTexture> shown = sized(MTLPixelFormatBGRA8Unorm, w, h, 1, NO), t = shown;
	if (private) {
		MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:w height:h mipmapped:NO];
		td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
		td.storageMode = MTLStorageModePrivate;
		t = [dev newTextureWithDescriptor:td];
	}
	id<MTLTexture> z = sized(MTLPixelFormatDepth32Float_Stencil8, w, h, 1, YES);
	void (^with)(MTLRenderPipelineDescriptor *) = ^(MTLRenderPipelineDescriptor *d) {
		d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
		d.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
	};
	id<MTLRenderPipelineState> p = pipeline(@"vquad", @"flat", MTLPixelFormatDepth32Float_Stencil8, with);
	id<MTLRenderPipelineState> q = pipeline(@"vquad", @"flat", MTLPixelFormatDepth32Float_Stencil8, ^(MTLRenderPipelineDescriptor *d) {
		with(d);
		d.colorAttachments[0].blendingEnabled = YES;
		d.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
		d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
	});
	id<MTLRenderPipelineState> depthOnly = pipeline(@"vquad", @"flat", MTLPixelFormatDepth32Float_Stencil8, ^(MTLRenderPipelineDescriptor *d) {
		with(d);
		d.colorAttachments[0].writeMask = MTLColorWriteMaskNone;
	});
	id<MTLRenderPipelineState> alphaOnly = pipeline(@"vquad", @"flat", MTLPixelFormatDepth32Float_Stencil8, ^(MTLRenderPipelineDescriptor *d) {
		with(d);
		d.colorAttachments[0].writeMask = MTLColorWriteMaskAlpha;
	});
	id<MTLRenderPipelineState> fetch = pipeline(@"vquad", @"overit", MTLPixelFormatDepth32Float_Stencil8, with);
	id<MTLRenderPipelineState> mesh = pipeline(@"vmesh", @"flat", MTLPixelFormatDepth32Float_Stencil8, with);
	const char *only = getenv("HM3D_CASE");   /* one case alone, for a frame capture */
	for (unsigned c = only != NULL ? atoi(only) : 0; c < (only != NULL ? atoi(only) + 1u : 8u); c++) {
		double best = 1e9, sum = 0;
		NSString *err = nil;
		for (unsigned n = 0; n < 40 && err == nil; n++) {
			id<MTLCommandBuffer> cb = [queue commandBuffer];
			MTLRenderPassDescriptor *d = pass(t, z);
			d.stencilAttachment.texture = z;
			d.depthAttachment.storeAction = d.stencilAttachment.storeAction = MTLStoreActionDontCare;
			id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:d];
			[e setDepthStencilState:depthState(MTLCompareFunctionAlways, YES)];
			for (unsigned i = 0; i < 8; i++) draw(e, p, (struct U){ { -1, -1, 1, 1 }, { i / 8.0f, 0.5f, 1 - i / 8.0f, 1 }, 0.5f, { 0 } });
			[e setDepthStencilState:depthState(MTLCompareFunctionLess, YES)];
			for (unsigned i = 0; i < counts[c]; i++) {
				const uint32_t r = (i + 1) * 2654435761u;
				const float x = (r >> 20) / 2048.0f - 1, y = ((r >> 8) & 0xfff) / 2048.0f - 1;
				/* (the fifth case: 40 small shapes that read the pixel under them, each after one that does not, as Maps' dashed roads) */
				draw(e, c == 5 && i % 20 == 7 ? fetch : (i / 8) & 1 ? q : p, (struct U){ { x, y, x + 0.12f, y + 0.05f }, { (r & 255) / 255.0f, (i & 63) / 63.0f, 0.3f, 0.6f }, 0.4f - (i & 255) / 1024.0f, { 0 } });
			}
			/* the seventh: the depth alone written over the whole screen 8 times, as Maps clears it between its layers, and shapes tested against it */
			for (unsigned i = 0; c == 6 && i < 8; i++) {
				[e setDepthStencilState:depthState(MTLCompareFunctionAlways, YES)];
				draw(e, depthOnly, (struct U){ { -1, -1, 1, 1 }, { 1, 0, 1, 1 }, 0.9f - i / 16.0f, { 0 } });
				[e setDepthStencilState:depthState(MTLCompareFunctionLess, YES)];
				for (unsigned k = 0; k < 20; k++) draw(e, q, (struct U){ { k / 10.0f - 1, i / 4.0f - 1, k / 10.0f - 0.8f, i / 4.0f - 0.7f }, { k / 20.0f, i / 8.0f, 1, 0.5f }, 0.3f + (k * 7 + i) % 20 / 32.0f, { 0 } });
			}
			/* the eighth: the alpha alone written over the whole screen 8 times, as Maps does once a frame */
			for (unsigned i = 0; c == 7 && i < 8; i++) draw(e, alphaOnly, (struct U){ { -1, -1, 1, 1 }, { 1, 0, 1, i / 8.0f }, 0.3f - i / 32.0f, { 0 } });
			/* the fifth: 14 meshes of 40000 vertices, as Maps' ground, and a few shapes over them */
			for (unsigned i = 0; c == 4 && i < 14; i++) {
				struct U u = { { (i % 4) * 0.5f - 1, (i / 4) * 0.5f - 1, 0.5f, 0.5f }, { 0.2f, i / 14.0f, 0.4f, 0.5f }, 0.1f, { 0 } };
				[e setRenderPipelineState:mesh];
				[e setVertexBytes:&u length:sizeof u atIndex:0];
				[e setFragmentBytes:&u length:sizeof u atIndex:0];
				[e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:40344];   /* 82 x 82 cells */
			}
			for (unsigned i = 0; c == 4 && i < 10; i++) draw(e, q, (struct U){ { i / 5.0f - 1, -0.5f, i / 5.0f - 0.9f, 0.5f }, { 1, 1, i / 10.0f, 0.5f }, 0.05f, { 0 } });
			[e endEncoding];
			err = finish(cb) ?: err;
			const double ms = (cb.GPUEndTime - cb.GPUStartTime) * 1e3;
			if (n >= 20) best = MIN(best, ms), sum += ms;
		}
		if (private) {   /* the copy is timed too: what a picture drawn apart and copied to a surface would add */
			double copy = 1e9;
			for (unsigned n = 0; n < 8; n++) {
				id<MTLCommandBuffer> cb = [queue commandBuffer];
				id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
				[b copyFromTexture:t toTexture:shown];
				[b endEncoding];
				err = finish(cb) ?: err;
				copy = MIN(copy, (cb.GPUEndTime - cb.GPUStartTime) * 1e3);
			}
			if (c == 0) fprintf(stderr, "copy to a shared texture: %.2f ms\n", copy);
		}
		uint64_t k = 14695981039346656037ull;
		NSMutableData *px = [NSMutableData dataWithLength:w * h * 4];
		[shown getBytes:px.mutableBytes bytesPerRow:w * 4 fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
		const uint32_t *v = px.bytes;
		for (unsigned i = 0; i < w * h; i++) k = (k ^ v[i]) * 1099511628211ull;
		result([NSString stringWithFormat:@"draw-cost-%u%s", counts[c], c == 4 ? "-mesh" : c == 5 ? "-fetch" : c == 6 ? "-zclear" : c == 7 ? "-alpha" : ""].UTF8String, !err, @"%.2f ms GPU a frame at best, %.2f on average, picture %016llx, %@", best, sum / 20, k, err);
	}
}

/* (GPU-46) a map: a costly background under four tiles that cover the screen in most frames and leave part of it in others, their
 * seams anywhere in a pixel, with depth and stencil. The hash over every frame is the same with HM_CULL=0 (nothing dropped) */
static void t_maptiles(void)
{
	const unsigned w = 1125, h = 2436;
	id<MTLTexture> t = sized(MTLPixelFormatBGRA8Unorm, w, h, 1, NO), z = sized(MTLPixelFormatDepth32Float_Stencil8, w, h, 1, YES);
	void (^with)(MTLRenderPipelineDescriptor *) = ^(MTLRenderPipelineDescriptor *d) {
		d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
		d.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
	};
	id<MTLRenderPipelineState> clear = pipeline(@"vquad", @"flat", MTLPixelFormatDepth32Float_Stencil8, with), grid = pipeline(@"vquad", @"costly", MTLPixelFormatDepth32Float_Stencil8, with);
	id<MTLRenderPipelineState> tile = pipeline(@"PolygonFill::polygonFill_vertex", @"flat", MTLPixelFormatDepth32Float_Stencil8, ^(MTLRenderPipelineDescriptor *d) {
		with(d);
		MTLVertexDescriptor *v = [MTLVertexDescriptor vertexDescriptor];
		v.attributes[0].format = MTLVertexFormatFloat4;
		v.layouts[0].stride = 16;
		d.vertexDescriptor = v;
	});
	MTLDepthStencilDescriptor *sd = [MTLDepthStencilDescriptor new];
	sd.depthCompareFunction = MTLCompareFunctionAlways;
	sd.depthWriteEnabled = YES;
	MTLStencilDescriptor *f = [MTLStencilDescriptor new];
	f.depthStencilPassOperation = f.stencilFailureOperation = f.depthFailureOperation = MTLStencilOperationReplace;
	sd.frontFaceStencil = sd.backFaceStencil = f;
	id<MTLDepthStencilState> mark = [dev newDepthStencilStateWithDescriptor:sd];
	sd.depthCompareFunction = MTLCompareFunctionLessEqual;
	sd.depthWriteEnabled = NO;
	f.depthStencilPassOperation = f.stencilFailureOperation = f.depthFailureOperation = MTLStencilOperationKeep;
	f.stencilCompareFunction = MTLCompareFunctionEqual;
	sd.frontFaceStencil = sd.backFaceStencil = f;
	id<MTLDepthStencilState> marked = [dev newDepthStencilStateWithDescriptor:sd];
	const float corner[6][4] = { { 0, 0, .5f, 1 }, { 1, 0, .5f, 1 }, { 1, 1, .5f, 1 }, { 0, 0, .5f, 1 }, { 1, 1, .5f, 1 }, { 0, 1, .5f, 1 } };
	NSMutableData *px = [NSMutableData dataWithLength:w * h * 4];
	uint64_t k = 14695981039346656037ull;
	double sum = 0;
	NSString *err = clear && grid && tile ? nil : @"no pipeline";

	srand(7);
	for (unsigned n = 0; n < 60 && err == nil; n++) {
		/* the tiles' size and where they meet, in pixels: every fifth frame they fall short, and in some the seam is on a pixel's centre */
		const double size = 1300 + rand() % 600 + (rand() % 1000) / 1000.0, sx = n % 5 == 4 ? 1200 + size - 1300 : 300 + rand() % 500 + (n % 3 ? (rand() % 1000) / 1000.0 : 0.5);
		const double sy = 1100 + rand() % 200 + (n % 4 ? (rand() % 1000) / 1000.0 : 0.5 + (rand() % 9 - 4) / 256.0);
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		MTLRenderPassDescriptor *d = pass(t, z);
		d.stencilAttachment.texture = z;
		d.depthAttachment.storeAction = d.stencilAttachment.storeAction = MTLStoreActionDontCare;
		id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:d];
		[e setStencilReferenceValue:0x80];
		[e setDepthStencilState:mark];
		draw(e, clear, (struct U){ { -1, -1, 1, 1 }, { .1f, .2f, .3f, 1 }, 1, { 0 } });
		[e setDepthStencilState:marked];
		draw(e, grid, (struct U){ { -1, -1, 1, 1 }, { .9f, .7f, .8f, .6f }, .5f, { 0 } });
		[e setDepthStencilState:depthState(MTLCompareFunctionAlways, NO)];
		[e setRenderPipelineState:tile];
		/* (every seventh frame's tiles face away: not drawn at all) */
		[e setCullMode:n % 2 ? MTLCullModeBack : n % 3 ? MTLCullModeFront : MTLCullModeNone];
		[e setFrontFacingWinding:(n % 2) != (n % 7 == 6) ? MTLWindingClockwise : MTLWindingCounterClockwise];
		for (unsigned i = 0; i < 4; i++) {
			const float W = 0.00385f, a = W * 2 * size / w, b = -W * 2 * size / h;
			struct { float m[16], a, pad[3]; } view = { { a, 0, 0, 0, 0, b, 0, 0, 0, 0, -.001f, -.000977f, 0, 0, .002f, W } };
			struct { float m[16], color[4], s, pad, o[2], k[2], end[2]; } fill = { { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 }, { i / 4.0f, .5f, 1 - i / 4.0f, 1 }, 1, 0, { 0, 0 }, { 1, 1 }, { 0, 0 } };
			view.m[12] = W * (2 * (sx - (i & 1 ? 0 : size)) / w - 1);
			view.m[13] = W * (1 - 2 * (sy - (i & 2 ? 0 : size)) / h);
			[e setVertexBytes:corner length:sizeof corner atIndex:0];
			[e setVertexBytes:&view length:sizeof view atIndex:1];
			[e setVertexBytes:&fill length:sizeof fill atIndex:3];
			[e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
		}
		[e setCullMode:MTLCullModeNone];
		for (unsigned i = 0; i < 12; i++) draw(e, clear, (struct U){ { i / 6.0f - 1, -.2f, i / 6.0f - .9f, .3f }, { 1, i / 12.0f, 0, 1 }, .4f, { 0 } });
		[e endEncoding];
		err = finish(cb);
		sum += (cb.GPUEndTime - cb.GPUStartTime) * 1e3;
		[t getBytes:px.mutableBytes bytesPerRow:w * 4 fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
		const uint32_t *v = px.bytes;
		uint64_t one = 14695981039346656037ull;
		for (unsigned i = 0; i < w * h; i++) one = (one ^ v[i]) * 1099511628211ull;
		k = (k ^ one) * 1099511628211ull;
		if (getenv("HM3D_EACH")) printf("frame %u size %.3f seam %.3f %.3f: %016llx\n", n, size, sx, sy, one);
	}
	result("map-tiles", !err, @"%.2f ms GPU a frame on average, pictures %016llx, %@", sum / 60, k, err);
}

/* (GPU-46) an app's screen: a surface drawn into by passes of many draws, which the plug-in draws compressed and copies
 * (HM_UBWC_STANDIN), and by what comes between: a pass that loads the picture, one of few draws, a store action set at the end or
 * not at all, the pixel under a shape read, the surface sampled. The hashes are the same with HM_UBWC_STANDIN=0, with 32,always and,
 * for HM3D_FRAMES=200, where the queue tries both ways */
static void t_surface(void)
{
	const unsigned w = 1125, h = 2436;
	const MTLPixelFormat formats[] = { MTLPixelFormatBGRA8Unorm, MTLPixelFormatBGRA8Unorm_sRGB, MTLPixelFormatBGRA8Unorm };
	for (unsigned c = 0; c < 3; c++) {
		const MTLPixelFormat format = formats[c];
		const unsigned W = c == 2 ? 700 : w, H = c == 2 ? 901 : h, row = (W * 4 + 63) & ~63u;
		IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)@{ (id)kIOSurfaceWidth: @(W), (id)kIOSurfaceHeight: @(H), (id)kIOSurfaceBytesPerElement: @4,
			(id)kIOSurfaceBytesPerRow: @(row), (id)kIOSurfacePixelFormat: @(0x42475241) });
		MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:W height:H mipmapped:NO];
		td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
		id<MTLTexture> t = surface ? [dev newTextureWithDescriptor:td iosurface:surface plane:0] : nil, z = sized(MTLPixelFormatDepth32Float, W, H, 1, YES);
		id<MTLTexture> seen = sized(MTLPixelFormatBGRA8Unorm, W, H, 1, NO);
		void (^with)(MTLRenderPipelineDescriptor *) = ^(MTLRenderPipelineDescriptor *d) {
			d.colorAttachments[0].pixelFormat = format;
			d.colorAttachments[0].blendingEnabled = YES;
			d.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
			d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
		};
		id<MTLRenderPipelineState> p = pipeline(@"vquad", @"flat", MTLPixelFormatDepth32Float, with);
		id<MTLRenderPipelineState> under = pipeline(@"vquad", @"overit", MTLPixelFormatDepth32Float, ^(MTLRenderPipelineDescriptor *d) { d.colorAttachments[0].pixelFormat = format; });
		id<MTLRenderPipelineState> look = pipeline(@"vquad", @"tex", MTLPixelFormatInvalid, ^(MTLRenderPipelineDescriptor *d) { d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm; });
		NSMutableData *px = [NSMutableData dataWithLength:W * H * 4];
		uint64_t k = 14695981039346656037ull;
		double ms = 0;
		NSString *err = t && z && p && under && look ? nil : @"not made";
		void (^shapes)(id<MTLRenderCommandEncoder>, unsigned, unsigned) = ^(id<MTLRenderCommandEncoder> e, unsigned n, unsigned seed) {
			[e setDepthStencilState:depthState(MTLCompareFunctionLessEqual, YES)];
			for (unsigned i = 0; i < n; i++) {
				const uint32_t q = (i + 1 + seed * 1000) * 2654435761u;
				const float x = (q >> 20) / 2048.0f - 1, y = ((q >> 8) & 0xfff) / 2048.0f - 1;
				draw(e, i % 29 == 9 ? under : p, (struct U){ { x, y, x + .3f, y + .15f }, { (q & 255) / 255.0f, (i & 63) / 63.0f, .3f, .6f }, .9f - i / 1024.0f, { 0 } });
			}
		};
		const unsigned frames = getenv("HM3D_FRAMES") ? atoi(getenv("HM3D_FRAMES")) : 12;
		for (unsigned n = 0; n < frames && err == nil; n++) {
			id<MTLCommandBuffer> cb = [queue commandBuffer];
			MTLRenderPassDescriptor *d = pass(t, z);
			d.colorAttachments[0].clearColor = MTLClearColorMake(n / 12.0, .5, .25, 1);
			if (n % 4 == 3) d.colorAttachments[0].storeAction = MTLStoreActionUnknown;
			if (n % 4 == 2) d.colorAttachments[0].loadAction = MTLLoadActionDontCare;
			id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:d];
			if (n % 4 == 2) {
				[e setDepthStencilState:depthState(MTLCompareFunctionAlways, YES)];
				draw(e, p, (struct U){ { -1, -1, 1, 1 }, { .2f, .1f, n / 12.0f, 1 }, .95f, { 0 } });
			}
			shapes(e, n == 7 ? 5 : 150, n);
			if (n % 4 == 3) [e setColorStoreAction:MTLStoreActionStore atIndex:0];
			[e endEncoding];
			if (n % 3 == 1) {   /* the same picture gone on with */
				d = pass(t, z);
				d.colorAttachments[0].loadAction = MTLLoadActionLoad;
				e = [cb renderCommandEncoderWithDescriptor:d];
				shapes(e, 80, n + 50);
				[e endEncoding];
			}
			if (n % 5 == 4) {   /* and drawn over anew by another pass of many */
				e = [cb renderCommandEncoderWithDescriptor:pass(t, z)];
				shapes(e, 90, n + 90);
				[e endEncoding];
			}
			e = [cb renderCommandEncoderWithDescriptor:pass(seen, nil)];
			[e setFragmentTexture:t atIndex:0];
			draw(e, look, kFull);
			[e endEncoding];
			err = finish(cb);
			ms += (cb.GPUEndTime - cb.GPUStartTime) * 1e3;
			if (n >= 12 && n % 7) continue;   /* hashing is the processor's time and heat; every seventh still meets every kind of frame */
			for (unsigned part = 0; part < 2; part++) {   /* what a later pass sampled, and what the processor reads in the surface */
				uint64_t one = 14695981039346656037ull;
				if (part == 0) [seen getBytes:px.mutableBytes bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
				else {
					IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL);
					for (unsigned y = 0; y < H; y++) memcpy((char *)px.mutableBytes + y * W * 4, (char *)IOSurfaceGetBaseAddress(surface) + y * row, W * 4);
					IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
				}
				const uint32_t *v = px.bytes;
				for (unsigned i = 0; i < W * H; i++) one = (one ^ v[i]) * 1099511628211ull;
				k = (k ^ one) * 1099511628211ull;
				if (getenv("HM3D_EACH")) printf("surface %u frame %u %s: %016llx\n", c, n, part ? "surface" : "sampled", one);
			}
		}
		result(c == 0 ? "surface-bgra8" : c == 1 ? "surface-srgb" : "surface-small", !err, @"%.2f ms GPU a frame on average, pictures %016llx, %@", ms / frames, k, err);
		if (surface) CFRelease(surface);
	}
}

/* what a vertex and a triangle cost: a grid of 600 x 300 vertices, 358202 triangles, indexed as a mesh, without colour: kept out of the
 * rasterizer, of no area, under a pixel, and with work, a buffer read or varyings a vertex */
static void t_vtxcost(void)
{
	id<MTLTexture> t = sized(MTLPixelFormatBGRA8Unorm, 1125, 2436, 1, NO);
	const unsigned W = 600, H = 300, n = (W - 1) * (H - 1) * 6;
	id<MTLBuffer> ix = [dev newBufferWithLength:n * 4 options:0], at = [dev newBufferWithLength:W * H * 8 options:0];
	uint32_t *p = ix.contents;
	float *g = at.contents;

	for (unsigned y = 0; y < H - 1; y++) for (unsigned x = 0; x < W - 1; x++) {
		const uint32_t a = y * W + x;
		const uint32_t q[6] = { a, a + 1, a + W, a + W, a + 1, a + W + 1 };
		memcpy(p, q, sizeof q), p += 6;
	}
	for (unsigned i = 0; i < W * H; i++) g[2 * i] = i % W, g[2 * i + 1] = i / W;
	const float one[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
	id<MTLBuffer> matrix = [dev newBufferWithBytes:one length:sizeof one options:0];
	id<MTLTexture> table = texture(MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderRead, ^(MTLTextureDescriptor *d) {
		d.textureType = MTLTextureType3D;
		d.depth = 32;
	});
	const struct { const char *name; NSString *vs, *fs; BOOL off; float size; } cases[] = {
		{ "vtx-off", @"vgrid", nil, YES, 1 }, { "vtx-off-work", @"vwork", nil, YES, 1 }, { "vtx-flat", @"vgrid", @"fone", NO, 0 }, { "vtx-small", @"vgrid", @"fone", NO, 1 },
		{ "vtx-small-work", @"vwork", @"fone", NO, 1 }, { "vtx-small-read", @"vread", @"fone", NO, 1 }, { "vtx-small-wide", @"vwide", @"fwide", NO, 1 },
		{ "vtx-large", @"vgrid", @"fone", NO, 3 }, { "vtx-small-matrix", @"vinst", @"fone", NO, 1 }, { "vtx-small-table", @"vlut", @"flat", NO, 1 },
	};
	for (unsigned c = 0; c < sizeof cases / sizeof *cases; c++) {
		const BOOL off = cases[c].off;
		id<MTLRenderPipelineState> s = pipeline(cases[c].vs, cases[c].fs, MTLPixelFormatInvalid, ^(MTLRenderPipelineDescriptor *d) {
			d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
			d.rasterizationEnabled = !off;
		});
		double best = 1e9;
		NSString *err = nil;
		for (unsigned k = 0; k < 12 && s != nil && err == nil; k++) {
			id<MTLCommandBuffer> cb = [queue commandBuffer];
			id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass(t, nil)];
			/* a cell SIZE pixels wide and high */
			struct U u = { { -0.9f, -0.9f, cases[c].size * 2 / 1125, cases[c].size * 2 / 2436 }, { 0.5f, 0.25f, 0.5f, 0.25f }, 0.5f, { 0 } };
			[e setRenderPipelineState:s];
			[e setVertexBytes:&u length:sizeof u atIndex:0];
			[e setVertexBuffer:[cases[c].vs isEqual:@"vinst"] ? matrix : at offset:0 atIndex:1];
			[e setVertexTexture:table atIndex:0];
			for (unsigned i = 0; i < 4; i++) [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:n indexType:MTLIndexTypeUInt32 indexBuffer:ix indexBufferOffset:0];
			[e endEncoding];
			err = finish(cb);
			best = MIN(best, (cb.GPUEndTime - cb.GPUStartTime) * 1e3);
		}
		result(cases[c].name, s != nil && !err, @"%.2f ms for 4 meshes: %.1f ns a vertex, %.1f ns a triangle, %@", best, best * 1e6 / (4.0 * W * H), best * 1e6 / (4.0 * n / 3), err);
	}
}

static void t_zresolve(void)
{
	id<MTLTexture> ms = samples(MTLPixelFormatRGBA8Unorm), mz = samples(MTLPixelFormatDepth32Float), t = target(), c1 = target();
	id<MTLTexture> z = texture(MTLPixelFormatDepth32Float, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, nil);
	MTLRenderPassDescriptor *d = pass(ms, mz);
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	struct U u = { { -1, -1, 0, 1 }, { 1, 0, 0, 1 }, 0.25f, { 0 } };

	d.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
	d.colorAttachments[0].resolveTexture = c1;
	d.depthAttachment.storeAction = MTLStoreActionMultisampleResolve;
	d.depthAttachment.resolveTexture = z;
	id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:d];
	[e setDepthStencilState:depthState(MTLCompareFunctionLess, YES)];
	draw(e, pipeline(@"vquad", @"flat", MTLPixelFormatDepth32Float, ^(MTLRenderPipelineDescriptor *p) { p.rasterSampleCount = 4; }), u);
	[e endEncoding];
	e = [cb renderCommandEncoderWithDescriptor:pass(t, nil)];
	[e setFragmentTexture:z atIndex:0];
	draw(e, pipeline(@"vquad", @"deptht", MTLPixelFormatInvalid, nil), kFull);
	[e endEncoding];
	NSString *err = finish(cb);
	uint32_t a = pixel(t, 10, 30, 0) & 0xff, b = pixel(t, 50, 30, 0) & 0xff;

	result("depth-resolve", !err && a >= 62 && a <= 66 && b == 255, @"depth %u/255 where drawn (64), %u where cleared (255), %@", a, b, err);
}

static void t_slices(void)
{
	/* a pattern a plane: buffer -> 3D texture -> 2D array -> buffer */
	const NSUInteger row = 256, image = row * 32;
	id<MTLBuffer> in = [dev newBufferWithLength:image * 4 options:0], out = [dev newBufferWithLength:image * 4 options:0];
	uint32_t *p = in.contents, *q = out.contents;
	id<MTLTexture> vol = texture(MTLPixelFormatRGBA8Unorm, 64, 32, MTLTextureUsageShaderRead, ^(MTLTextureDescriptor *d) {
		d.textureType = MTLTextureType3D;
		d.depth = 4;
	});
	id<MTLTexture> arr = texture(MTLPixelFormatRGBA8Unorm, 64, 32, MTLTextureUsageShaderRead, ^(MTLTextureDescriptor *d) {
		d.textureType = MTLTextureType2DArray;
		d.arrayLength = 5;
	});
	unsigned bad = 0;

	id<MTLCommandBuffer> cb = [queue commandBuffer];
	id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
	[b copyFromBuffer:in sourceOffset:0 sourceBytesPerRow:row sourceBytesPerImage:image sourceSize:MTLSizeMake(64, 32, 4) toTexture:vol
	 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
	for (NSUInteger z = 0; z < 4; z++) {
		[b copyFromTexture:vol sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, z) sourceSize:MTLSizeMake(64, 32, 1) toTexture:arr
		  destinationSlice:z + 1 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
		[b copyFromTexture:arr sourceSlice:z + 1 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(64, 32, 1) toBuffer:out
		 destinationOffset:z * image destinationBytesPerRow:row destinationBytesPerImage:image];
	}
	[b endEncoding];
	for (unsigned i = 0; i < 64 * 32 * 4; i++) p[i] = 0xff000000u | i * 2654435761u >> 8;   /* written after encoding, before commit */
	NSString *err = finish(cb);
	for (unsigned i = 0; i < 64 * 32 * 4; i++) bad += p[i] != q[i];
	result("slices", !err && bad == 0, @"%u of 8192 texels wrong through a 3D texture and an array, %@", bad, err);
}

static void t_swizzle(void)
{
	id<MTLTexture> t = target(), s = texture(MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderRead, ^(MTLTextureDescriptor *d) {
		d.swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleBlue, MTLTextureSwizzleOne, MTLTextureSwizzleRed, MTLTextureSwizzleAlpha);
	});
	NSMutableData *data = [NSMutableData dataWithLength:64 * 64 * 4];
	uint32_t *p = data.mutableBytes;

	for (unsigned i = 0; i < 64 * 64; i++) p[i] = 0xffc08040;   /* r 40 g 80 b c0 */
	[s replaceRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0 withBytes:p bytesPerRow:256];
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass(t, nil)];
	[e setFragmentTexture:s atIndex:0];
	draw(e, pipeline(@"vquad", @"tex", MTLPixelFormatInvalid, nil), kFull);
	[e endEncoding];
	NSString *err = finish(cb);
	uint32_t v = pixel(t, 9, 9, 0);

	result("swizzle", !err && s != nil && v == 0xff40ffc0, @"%08x (ff40ffc0), %@", v, err);
}

static void t_lod(void)
{
	id<MTLTexture> t = target(), s = texture(MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderRead, ^(MTLTextureDescriptor *d) { d.mipmapLevelCount = 7; });
	uint32_t got[2];
	NSString *err = nil;

	for (unsigned l = 0; l < 7; l++) {
		NSMutableData *data = [NSMutableData dataWithLength:64 * 64 * 4];
		uint32_t *p = data.mutableBytes;

		for (unsigned i = 0; i < 64 * 64; i++) p[i] = 0xff000000 | (l * 16);
		[s replaceRegion:MTLRegionMake2D(0, 0, 64 >> l, 64 >> l) mipmapLevel:l withBytes:p bytesPerRow:(64 >> l) * 4];
	}
	for (int clamped = 0; clamped < 2; clamped++) {
		MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass(t, nil)];

		sd.mipFilter = MTLSamplerMipFilterNearest;
		id<MTLSamplerState> ss = [dev newSamplerStateWithDescriptor:sd];
		[e setFragmentTexture:s atIndex:0];
		if (clamped) [e setFragmentSamplerState:ss lodMinClamp:0 lodMaxClamp:2 atIndex:0];
		else [e setFragmentSamplerState:ss atIndex:0];
		draw(e, pipeline(@"vquad", @"lod", MTLPixelFormatInvalid, nil), kFull);
		[e endEncoding];
		err = finish(cb) ?: err;
		got[clamped] = (pixel(t, 9, 9, 0) & 0xff) / 16;
	}
	result("lod-clamp", !err && got[0] == 6 && got[1] == 2, @"level %u unclamped (6), %u clamped (2), %@", got[0], got[1], err);
}

static void t_storage(void)
{
	/* what one pass's fragment stage stores a later pass reads; then the same with a barrier inside one pass */
	id<MTLBuffer> b = [dev newBufferWithLength:64 * 64 * 16 options:0], b2 = [dev newBufferWithLength:64 * 64 * 16 options:0];
	id<MTLTexture> t0 = target(), t = target(), t2 = target();
	id<MTLRenderPipelineState> store = pipeline(@"vquad", @"store", MTLPixelFormatInvalid, nil), load = pipeline(@"vquad", @"load", MTLPixelFormatInvalid, nil);
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass(t0, nil)];
	unsigned bad = 0, bad2 = 0;

	[e setFragmentBuffer:b offset:0 atIndex:1];
	draw(e, store, kFull);
	[e endEncoding];
	e = [cb renderCommandEncoderWithDescriptor:pass(t, nil)];
	[e setFragmentBuffer:b offset:0 atIndex:1];
	draw(e, load, kFull);
	[e endEncoding];
	e = [cb renderCommandEncoderWithDescriptor:pass(t2, nil)];
	[e setFragmentBuffer:b2 offset:0 atIndex:1];
	draw(e, store, kFull);
	[e memoryBarrierWithScope:MTLBarrierScopeBuffers afterStages:MTLRenderStageFragment beforeStages:MTLRenderStageVertex];
	draw(e, load, kFull);
	[e endEncoding];
	NSString *err = finish(cb);
	uint32_t p[2][64 * 64];
	[t getBytes:p[0] bytesPerRow:256 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
	[t2 getBytes:p[1] bytesPerRow:256 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
	for (int y = 0; y < 64; y++) {
		for (int x = 0; x < 64; x++) {
			const int want = (int)((x + 0.5f) / 64 * 255 + 0.5f);
			bad += abs((int)(p[0][y * 64 + x] & 0xff) - want) > 1;
			bad2 += abs((int)(p[1][y * 64 + x] & 0xff) - want) > 1;
		}
	}
	result("stage-writes", !err && bad == 0 && bad2 == 0, @"%u pixels stale in the next pass, %u after a barrier in one, %@", bad, bad2, err);
}

static void t_early(void)
{
	/* a fragment behind what is drawn: a stage that writes memory runs before the depth test unless it says early */
	uint32_t n[2];
	NSString *err = nil;

	for (int early = 0; early < 2; early++) {
		id<MTLBuffer> c = [dev newBufferWithLength:16 options:0];
		id<MTLTexture> t = target(), z = texture(MTLPixelFormatDepth32Float, 64, 64, MTLTextureUsageRenderTarget, nil);
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass(t, z)];
		struct U u = kFull;

		[e setDepthStencilState:depthState(MTLCompareFunctionLess, YES)];
		u.z = 0.2f;
		draw(e, pipeline(@"vquad", @"flat", MTLPixelFormatDepth32Float, nil), u);
		u.z = 0.7f;
		[e setFragmentBuffer:c offset:0 atIndex:1];
		draw(e, pipeline(@"vquad", early ? @"countEarly" : @"count", MTLPixelFormatDepth32Float, nil), u);
		[e endEncoding];
		err = finish(cb) ?: err;
		n[early] = *(uint32_t *)c.contents;
	}
	result("early-late-z", !err && n[0] >= 4096 && n[1] == 0, @"hidden fragments that ran: %u without early tests (4096), %u with (0), %@", n[0], n[1], err);
}

static void t_noraster(void)
{
	id<MTLBuffer> b = [dev newBufferWithLength:64 options:0];
	id<MTLTexture> t = target();
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass(t, nil)];
	id<MTLRenderPipelineState> p = pipeline(@"vstore", nil, MTLPixelFormatInvalid, ^(MTLRenderPipelineDescriptor *d) { d.rasterizationEnabled = NO; });

	if (p == nil) {
		[e endEncoding];
		result("raster-off", NO, @"no pipeline");
		return;
	}
	[e setRenderPipelineState:p];
	[e setVertexBuffer:b offset:0 atIndex:1];
	[e drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:8];
	[e endEncoding];
	NSString *err = finish(cb);
	const uint32_t *v = b.contents;
	unsigned bad = 0;
	for (unsigned i = 0; i < 8; i++) bad += v[i] != i * 3 + 7;
	result("raster-off", !err && bad == 0, @"%u of 8 vertices' stores missing, %@", bad, err);
}

/* a pass of 4 samples with depth and stencil that keeps nothing (VectorKit has them): its fragments run all the same */
static void t_discard(void)
{
	id<MTLBuffer> c = [dev newBufferWithLength:16 options:0];
	MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:NO];
	id<MTLTexture> t, z;

	d.textureType = MTLTextureType2DMultisample;
	d.sampleCount = 4;
	d.usage = MTLTextureUsageRenderTarget;
	d.storageMode = MTLStorageModeMemoryless;
	t = [dev newTextureWithDescriptor:d];
	d.pixelFormat = MTLPixelFormatDepth32Float_Stencil8;
	z = [dev newTextureWithDescriptor:d];
	MTLRenderPassDescriptor *r = pass(t, z);
	r.stencilAttachment.texture = z;
	r.colorAttachments[0].storeAction = r.depthAttachment.storeAction = r.stencilAttachment.storeAction = MTLStoreActionDontCare;
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:r];
	[e setFragmentBuffer:c offset:0 atIndex:1];
	draw(e, pipeline(@"vquad", @"count", MTLPixelFormatDepth32Float_Stencil8, ^(MTLRenderPipelineDescriptor *p) {
		p.rasterSampleCount = 4;
		p.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
	}), kFull);
	[e endEncoding];
	NSString *err = finish(cb);
	unsigned n = *(uint32_t *)c.contents;
	result("msaa-discard", !err && n >= 4096, @"%u fragments ran (4096 or more), %@", n, err);
}

/* [[clip_distance]] [6]: distance 0 cuts the left half, distance 5 the top quarter; 32 x 48 pixels are left */
static void t_clipdist(void)
{
	id<MTLTexture> t = target();
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass(t, nil)];
	id<MTLRenderPipelineState> p = pipeline(@"vclip", @"flatc", MTLPixelFormatInvalid, nil);

	if (p) draw(e, p, kFull);
	[e endEncoding];
	NSString *err = finish(cb);
	unsigned n = reds(t);
	BOOL right = (pixel(t, 40, 40, 0) & 0xff) == 0xff && (pixel(t, 20, 40, 0) & 0xff) == 0 && (pixel(t, 40, 8, 0) & 0xff) == 0;
	result("clip-distance", p && !err && n == 32 * 48 && right, @"%u pixels (1536), in the right place %d, %@", n, right, err);
}

/* one draw into the six faces of a cube and of a depth cube (renderTargetArrayLength): each face its own colour, the layer the
 * fragment stage reads and depth; the draw covers the left half, the right keeps the Clear, which is of every face; the depth
 * cube is then sampled. Then the same pipelines in a pass of one face alone: the layers go nowhere, all six land on it. */
static void t_layers(void)
{
	id<MTLTexture> c = texture(MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, ^(MTLTextureDescriptor *d) {
		d.textureType = MTLTextureTypeCube;
	});
	id<MTLTexture> z = texture(MTLPixelFormatDepth32Float, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, ^(MTLTextureDescriptor *d) {
		d.textureType = MTLTextureTypeCube;
		d.storageMode = MTLStorageModePrivate;
	});
	id<MTLBuffer> out = [dev newBufferWithLength:64 options:0];
	id<MTLRenderPipelineState> p = pipeline(@"vlayer", @"flayer", MTLPixelFormatDepth32Float, ^(MTLRenderPipelineDescriptor *d) {
		d.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
	});
	NSError *ne = nil;
	id<MTLComputePipelineState> k = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cubedepth"] error:&ne];
	struct U u = { { -1, -1, 0, 1 }, { 0 }, 0.5f, { 0 } };
	unsigned good = 0, depths = 0;

	for (int layered = 1; layered >= 0; layered--) {
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		MTLRenderPassDescriptor *r = pass(c, z);
		r.renderTargetArrayLength = layered ? 6 : 0;
		r.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 1, 1);
		id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:r];
		[e setRenderPipelineState:p];
		[e setDepthStencilState:depthState(layered ? MTLCompareFunctionLess : MTLCompareFunctionAlways, YES)];
		[e setVertexBytes:&u length:sizeof(u) atIndex:0];
		[e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:6];
		[e endEncoding];
		if (layered && k) {
			id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
			[ce setComputePipelineState:k];
			[ce setTexture:z atIndex:0];
			[ce setBuffer:out offset:0 atIndex:0];
			[ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
			[ce endEncoding];
		}
		NSString *err = finish(cb);
		if (!layered) {
			/* the pass of face 0: six draws of it, the last (red 6 / 8, layer 0 read) on top; face 1 as it was */
			uint32_t a = pixel(c, 10, 10, 0), b = pixel(c, 10, 10, 1);
			result("layers-one", p && !err && abs((int)(a & 0xff) - 191) < 3 && abs((int)(b & 0xff) - 64) < 3, @"face 0 %08x (red bf), face 1 %08x (red 40), %@", a, b, err);
			break;
		}
		for (unsigned i = 0; i < 6; i++) {
			uint32_t l = pixel(c, 10, 40, i), q = pixel(c, 50, 40, i);
			int want = (int)((i + 1) * 255 / 8);
			BOOL ok = abs((int)(l & 0xff) - want) < 3 && abs((int)(l >> 8 & 0xff) - want) < 3 && q == 0xffff0000;
			good += ok;
			if (!ok) printf("     face %u: left %08x (red and green %02x), right %08x (ffff0000)\n", i, l, want, q);
			/* the face's middle, texel 32: the right half, which the Clear made 1 -- so the draw below covers it all */
		}
		result("layers", p && !err && good == 6, @"%u of 6 faces right, %@", good, err);
	}
	/* depth: every face covered whole, face N at 0.5 + 0.05 N; no fragment function and no colour, as a
	 * point light's shadow pass has it (nothing but the vertex stage names the layer) */
	id<MTLRenderPipelineState> zp = pipeline(@"vlayer", nil, MTLPixelFormatDepth32Float, ^(MTLRenderPipelineDescriptor *d) {
		d.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
		d.colorAttachments[0].pixelFormat = MTLPixelFormatInvalid;
	});
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	MTLRenderPassDescriptor *r = pass(nil, z);
	r.renderTargetArrayLength = 6;
	id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:r];
	u = kFull;
	[e setRenderPipelineState:zp];
	[e setDepthStencilState:depthState(MTLCompareFunctionLess, YES)];
	[e setVertexBytes:&u length:sizeof(u) atIndex:0];
	[e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:6];
	[e endEncoding];
	id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
	if (k) {
		[ce setComputePipelineState:k];
		[ce setTexture:z atIndex:0];
		[ce setBuffer:out offset:0 atIndex:0];
		[ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
	}
	[ce endEncoding];
	NSString *err = finish(cb);
	float *f = out.contents;
	for (unsigned i = 0; i < 6; i++) depths += fabsf(f[i] - (0.5f + 0.05f * i)) < 0.001f;
	result("depth-cube", k && zp && !err && depths == 6, @"%.3f %.3f %.3f %.3f %.3f %.3f (0.500 to 0.750), %@ %@", f[0], f[1], f[2], f[3], f[4], f[5], err, ne.localizedDescription);
}

/* a kernel's [[stage_in]]: a float3 and a normalized uchar4 out of one buffer, 16 bytes a vertex from byte 16 on; in order, then by an
 * index buffer that turns the order round */
/* An image written at a mip level chosen at run time (bloom, mipmap generation), read back a level at a time. */
static void t_levels(void)
{
	enum { W = 64, H = 32, LEVELS = 7 };
	id<MTLTexture> t = texture(MTLPixelFormatRGBA32Float, W, H, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, ^(MTLTextureDescriptor *d) { d.mipmapLevelCount = LEVELS; });
	NSError *ne = nil;
	id<MTLComputePipelineState> fill = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"filllevel"] error:&ne];
	id<MTLComputePipelineState> down = fill ? [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"downlevel"] error:&ne] : nil;

	for (int pass = 0; pass < 2; pass++) {
		const char *name = pass ? "levels-down" : "levels-fill";
		if ((pass ? down : fill) == nil) { result(name, NO, @"no pipeline: %@", ne.localizedDescription); return; }
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
		[e setComputePipelineState:pass ? down : fill];
		[e setTexture:t atIndex:0];
		/* fill: every level, and two past the last, which must change nothing; down: each from the one above it */
		for (uint32_t l = pass; l < (pass ? 4 : LEVELS + 2); l++) {
			[e setBytes:&l length:4 atIndex:0];
			[e dispatchThreadgroups:MTLSizeMake(MAX(W >> l, 1), MAX(H >> l, 1), 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
		}
		[e endEncoding];
		NSString *err = finish(cb), *first = @"";
		unsigned right = 0, all = 0;
		for (unsigned l = 0; l < LEVELS; l++) {
			const unsigned w = MAX(W >> l, 1), h = MAX(H >> l, 1), up = pass && l < 4 ? l : 0;   /* down: level l holds level 0's texel at (x, y) << l */
			float *v = calloc((size_t)w * h, 16);
			[t getBytes:v bytesPerRow:w * 16 fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:l];
			for (unsigned i = 0; i < w * h; i++, all++) {
				const float want[3] = { up ? 1 + 100 * up : l + 1, (i % w) << up, (i / w) << up };
				const BOOL ok = v[4 * i] == want[0] && v[4 * i + 1] == want[1] && v[4 * i + 2] == want[2];
				right += ok;
				if (!ok && first.length == 0) first = [NSString stringWithFormat:@", first wrong level %u (%u,%u): %g %g %g for %g %g %g", l, i % w, i / w, v[4 * i], v[4 * i + 1], v[4 * i + 2], want[0], want[1], want[2]];
			}
			free(v);
		}
		result(name, !err && right == all, @"%u of %u texels right in %d levels%@, %@", right, all, LEVELS, first, err);
	}
}

static void t_stagein(void)
{
	enum { N = 256 };
	id<MTLBuffer> v = [dev newBufferWithLength:16 * (N + 1) options:0], ix = [dev newBufferWithLength:2 * N options:0], o = [dev newBufferWithLength:32 * N options:0];
	unsigned good[2] = { 0, 0 };
	NSString *err = nil;

	for (int i = 0; i < N; i++) {
		float *p = (float *)((char *)v.contents + 16 * (i + 1));
		p[0] = i, p[1] = 2 * i, p[2] = -i;
		((uint32_t *)p)[3] = 0xff000000u | (uint32_t)i << 8 | (uint32_t)(255 - i);
		((uint16_t *)ix.contents)[i] = (uint16_t)(N - 1 - i);
	}
	for (int indexed = 0; indexed < 2; indexed++) {
		MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new];
		MTLStageInputOutputDescriptor *si = [MTLStageInputOutputDescriptor stageInputOutputDescriptor];
		NSError *ne = nil;

		si.attributes[0].format = MTLAttributeFormatFloat3;
		si.attributes[0].bufferIndex = 3;
		si.attributes[1].format = MTLAttributeFormatUChar4Normalized;
		si.attributes[1].offset = 12;
		si.attributes[1].bufferIndex = 3;
		si.layouts[3].stride = 16;
		si.layouts[3].stepFunction = indexed ? MTLStepFunctionThreadPositionInGridXIndexed : MTLStepFunctionThreadPositionInGridX;
		si.indexType = MTLIndexTypeUInt16;
		si.indexBufferIndex = 5;
		d.computeFunction = [lib newFunctionWithName:@"deform"];
		d.stageInputDescriptor = si;
		id<MTLComputePipelineState> k = [dev newComputePipelineStateWithDescriptor:d options:0 reflection:nil error:&ne];
		if (!k) {
			err = ne.localizedDescription;
			break;
		}
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
		[e setComputePipelineState:k];
		[e setBuffer:v offset:16 atIndex:3];
		[e setBuffer:ix offset:0 atIndex:5];
		[e setBuffer:o offset:0 atIndex:0];
		[e setStageInRegion:MTLRegionMake1D(0, N)];
		[e dispatchThreads:MTLSizeMake(N, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
		[e endEncoding];
		err = finish(cb) ?: err;
		for (int i = 0; i < N; i++) {
			const float *r = (float *)((char *)o.contents + 32 * i);
			const int n = indexed ? N - 1 - i : i;
			good[indexed] += r[0] == n && r[1] == 2 * n && r[2] == -n && r[3] == 1 && fabsf(r[4] * 255 - (255 - n)) < 0.01f &&
					 fabsf(r[5] * 255 - n) < 0.01f && r[6] == 0 && r[7] == 1;
		}
	}
	result("stage-in", !err && good[0] == N && good[1] == N, @"%u and %u (indexed) of %d vertices right, %@", good[0], good[1], N, err);
}

/* small threadgroups, which the driver runs several to a wave (HM_CS_PACK): every thread runs once with the ids Metal
 * promises it, and sees its own group's threadgroup memory alone, whatever the shape */
static void t_groups(void)
{
	typedef struct { simd_uint3 g, group, local, size, groups, grid; uint32_t index; } Who;
	static const unsigned shapes[][6] = {	/* groups, threads of each */
		{ 90, 90, 2, 1, 1, 4 }, { 12, 12, 15, 1, 1, 2 }, { 12, 12, 8, 4, 4, 2 }, { 23, 6, 4, 1, 4, 4 }, { 90, 45, 1, 1, 1, 5 }, { 23, 4, 3, 1, 2, 14 },
		{ 1, 1, 45, 4, 4, 2 }, { 7, 11, 5, 3, 1, 2 }, { 500, 1, 1, 1, 1, 1 }, { 1, 300, 1, 2, 3, 1 }, { 33, 9, 1, 8, 8, 1 }, { 67, 1, 1, 16, 1, 1 },
	};
	const unsigned count = sizeof(shapes) / sizeof(shapes[0]);
	unsigned good = 0, ran_ = 0;
	NSMutableString *bad = [NSMutableString string];
	id<MTLComputePipelineState> who = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"who"] error:nil],
				    share = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"share"] error:nil];

	for (unsigned i = 0; who && share && i < 3 * count; i++) {
		const unsigned *s = shapes[i % count], mode = i / count;	/* 0: ids, 1: ids over an uneven grid, 2: shared memory */
		unsigned grid[3], wrong = 0;
		NSString *err;

		for (int a = 0; a < 3; a++) grid[a] = s[a] * s[3 + a] - (mode == 1 && s[3 + a] > 1 ? 1 : 0);
		const size_t n = (size_t)grid[0] * grid[1] * grid[2];
		id<MTLBuffer> o = [dev newBufferWithLength:n * sizeof(Who) options:0], c = [dev newBufferWithLength:n * 4 options:0];
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
		memset(o.contents, 0xa5, o.length);
		memset(c.contents, 0, c.length);
		[e setComputePipelineState:mode == 2 ? share : who];
		[e setBuffer:o offset:0 atIndex:0];
		[e setBuffer:c offset:0 atIndex:1];
		if (mode == 2) [e setThreadgroupMemoryLength:(s[3] * s[4] * s[5] * 4 + 15) & ~15u atIndex:0];
		if (mode == 1) [e dispatchThreads:MTLSizeMake(grid[0], grid[1], grid[2]) threadsPerThreadgroup:MTLSizeMake(s[3], s[4], s[5])];
		else [e dispatchThreadgroups:MTLSizeMake(s[0], s[1], s[2]) threadsPerThreadgroup:MTLSizeMake(s[3], s[4], s[5])];
		[e endEncoding];
		err = finish(cb);
		for (size_t t = 0; t < n; t++) {
			const unsigned g[3] = { (unsigned)(t % grid[0]), (unsigned)(t / grid[0] % grid[1]), (unsigned)(t / grid[0] / grid[1]) };
			if (mode == 2) {
				uint32_t a = 0, b = 0;
				for (unsigned z = 0; z < s[5]; z++) for (unsigned y = 0; y < s[4]; y++) for (unsigned x = 0; x < s[3]; x++) {
					const unsigned k = g[0] / s[3] * s[3] + x + grid[0] * (g[1] / s[4] * s[4] + y + grid[1] * (g[2] / s[5] * s[5] + z));
					a += k + 1;
					b += 3 * k;
				}
				wrong += ((uint32_t *)o.contents)[2 * t] != a || ((uint32_t *)o.contents)[2 * t + 1] != b;
				continue;
			}
			const Who *w = (const Who *)o.contents + t;
			BOOL ok = ((uint32_t *)c.contents)[t] == 1;
			for (int a = 0; a < 3; a++)
				ok = ok && w->g[a] == g[a] && w->group[a] == g[a] / s[3 + a] && w->local[a] == g[a] % s[3 + a] && w->groups[a] == s[a] && w->grid[a] == grid[a] &&
				     (mode == 1 || w->size[a] == s[3 + a]);
			ok = ok && (mode == 1 || w->index == w->local[0] + s[3] * (w->local[1] + s[4] * w->local[2]));
			wrong += !ok;
		}
		ran_++;
		good += !err && !wrong;
		if (err || wrong) [bad appendFormat:@" [%u %ux%ux%u of %ux%ux%u: %u of %zu wrong %@]", mode, s[0], s[1], s[2], s[3], s[4], s[5], wrong, n, err];
	}
	result("groups", ran_ == 3 * count && good == ran_, @"%u of %u dispatches right%@", good, 3 * count, bad);
}

/* SceneKit's deformers run as kernels: a square whose morph target is itself moved to the right must be drawn there */
static void t_morph(void)
{
	SCNVector3 a[4], b[4];
	const uint16_t tri[6] = { 0, 1, 2, 2, 1, 3 };
	int at[2] = { 0, 0 }, seen[2] = { 0, 0 };
	NSString *err = nil;

	for (int i = 0; i < 4; i++) {
		a[i] = SCNVector3Make(-1.5f + (i & 1), -0.5f + (i >> 1), 0);
		b[i] = SCNVector3Make(a[i].x + 2, a[i].y, 0);
	}
	for (int morphed = 0; morphed < 2; morphed++) {
		SCNGeometryElement *el = [SCNGeometryElement geometryElementWithData:[NSData dataWithBytes:tri length:sizeof(tri)]
								       primitiveType:SCNGeometryPrimitiveTypeTriangles primitiveCount:2 bytesPerIndex:2];
		SCNGeometry *g = [SCNGeometry geometryWithSources:@[ [SCNGeometrySource geometrySourceWithVertices:a count:4] ] elements:@[ el ]];
		SCNGeometry *m = [SCNGeometry geometryWithSources:@[ [SCNGeometrySource geometrySourceWithVertices:b count:4] ] elements:@[ el ]];
		SCNScene *scene = [SCNScene scene];
		SCNNode *n = [SCNNode nodeWithGeometry:g], *cam = [SCNNode node];
		CGFloat red[] = { 1, 0, 0, 1 };
		CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();

		g.firstMaterial = [SCNMaterial material];
		g.firstMaterial.diffuse.contents = (__bridge_transfer id)CGColorCreate(cs, red);
		g.firstMaterial.lightingModelName = SCNLightingModelConstant;
		g.firstMaterial.doubleSided = YES;
		n.morpher = [SCNMorpher new];
		n.morpher.targets = @[ m ];
		[n.morpher setWeight:morphed forTargetAtIndex:0];
		cam.camera = [SCNCamera camera];
		cam.position = SCNVector3Make(0, 0, 5);
		[scene.rootNode addChildNode:n];
		[scene.rootNode addChildNode:cam];
		SCNRenderer *r = [SCNRenderer rendererWithDevice:dev options:nil];
		r.scene = scene;
		r.pointOfView = cam;
		id<MTLTexture> t = target();
		for (int f = 0; f < 2; f++) {
			id<MTLCommandBuffer> cb = [queue commandBuffer];
			[r renderAtTime:f viewport:CGRectMake(0, 0, 64, 64) commandBuffer:cb passDescriptor:pass(t, nil)];
			err = finish(cb) ?: err;
		}
		for (int y = 0; y < 64; y++) {
			for (int x = 0; x < 64; x++) {
				if ((pixel(t, x, y, 0) & 0xff) > 128) seen[morphed]++, at[morphed] += x;
			}
		}
		if (seen[morphed]) at[morphed] /= seen[morphed];
	}
	result("scenekit-morph", !err && seen[0] > 40 && seen[1] > 40 && at[0] < 30 && at[1] > 34, @"%d pixels about x %d, morphed %d about x %d, %@", seen[0], at[0],
	       seen[1], at[1], err);
}

static id<MTLDepthStencilState> stencilState(MTLCompareFunction f, MTLStencilOperation op)
{
	MTLDepthStencilDescriptor *d = [MTLDepthStencilDescriptor new];
	MTLStencilDescriptor *s = [MTLStencilDescriptor new];

	s.stencilCompareFunction = f;
	s.depthStencilPassOperation = op;
	d.frontFaceStencil = d.backFaceStencil = s;
	return [dev newDepthStencilStateWithDescriptor:d];
}
static void useStencil(MTLRenderPassDescriptor *d, id<MTLTexture> s, MTLLoadAction load, uint32_t clear)
{
	d.stencilAttachment.texture = s;
	d.stencilAttachment.loadAction = load;
	d.stencilAttachment.clearStencil = clear;
	d.stencilAttachment.storeAction = MTLStoreActionStore;
}
/* the left half marked 5 in one pass, then green where the stencil is 5 and blue where it is not in another: with a Stencil8 texture
 * beside a depth one, with it alone, and with a multisample Depth32Float_Stencil8 resolved first; the last resolved plane sampled too */
static void t_stencil(void)
{
	static const char *const names[] = { "stencil8", "stencil-alone", "stencil-msaa" };

	for (int way = 0; way < 3; way++) {
		const BOOL ms = way == 2;
		const MTLPixelFormat zf = way == 0 ? MTLPixelFormatDepth32Float : ms ? MTLPixelFormatDepth32Float_Stencil8 : MTLPixelFormatInvalid;
		const MTLPixelFormat sf = ms ? MTLPixelFormatDepth32Float_Stencil8 : MTLPixelFormatStencil8;
		id<MTLTexture> t = target(), v = target(), one = texture(sf, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView, nil);
		id<MTLTexture> z = zf == MTLPixelFormatInvalid ? nil : ms ? samples(zf) : texture(zf, 64, 64, MTLTextureUsageRenderTarget, nil);
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		MTLRenderPassDescriptor *d = pass(ms ? samples(MTLPixelFormatRGBA8Unorm) : t, z);
		void (^more)(MTLRenderPipelineDescriptor *) = ^(MTLRenderPipelineDescriptor *p) { p.stencilAttachmentPixelFormat = sf; };
		struct U left = { { -1, -1, 0, 1 }, { 1, 0, 0, 1 }, 0.25f, { 0 } }, u = kFull;

		useStencil(d, ms ? z : one, MTLLoadActionClear, 3);
		if (ms) {
			d.depthAttachment.storeAction = MTLStoreActionDontCare;
			d.stencilAttachment.storeAction = MTLStoreActionMultisampleResolve;
			d.stencilAttachment.resolveTexture = one;
		}
		id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:d];
		[e setDepthStencilState:stencilState(MTLCompareFunctionAlways, MTLStencilOperationReplace)];
		[e setStencilReferenceValue:5];
		draw(e, pipeline(@"vquad", @"flat", zf, ^(MTLRenderPipelineDescriptor *p) { more(p); p.rasterSampleCount = ms ? 4 : 1; }), left);
		[e endEncoding];
		d = pass(t, ms ? one : z);
		useStencil(d, one, MTLLoadActionLoad, 0);
		e = [cb renderCommandEncoderWithDescriptor:d];
		id<MTLRenderPipelineState> p = pipeline(@"vquad", @"flat", zf, more);
		[e setDepthStencilState:stencilState(MTLCompareFunctionEqual, MTLStencilOperationKeep)];
		[e setStencilReferenceValue:5];
		u.color[0] = 0, u.color[1] = 1, u.color[2] = 0, u.color[3] = 1;
		draw(e, p, u);
		[e setStencilReferenceValue:3];
		u.color[1] = 0, u.color[2] = 1;
		draw(e, p, u);
		[e endEncoding];
		id<MTLTexture> plane = ms ? [one newTextureViewWithPixelFormat:MTLPixelFormatX32_Stencil8] : one;
		e = [cb renderCommandEncoderWithDescriptor:pass(v, nil)];
		[e setFragmentTexture:plane atIndex:0];
		draw(e, pipeline(@"vquad", @"stencilt", MTLPixelFormatInvalid, nil), kFull);
		[e endEncoding];
		NSString *err = finish(cb);
		unsigned good = 0, read = 0;
		for (int y = 0; y < 64; y++) {
			for (int x = 0; x < 64; x++) {
				good += pixel(t, x, y, 0) == (x < 32 ? 0xff00ff00 : 0xffff0000);
				read += (pixel(v, x, y, 0) & 0xff) == (x < 32 ? 50 : 30);
			}
		}
		result(names[way], !err && good == 4096 && read == 4096, @"%u of 4096 pixels by the test, %u sampled right, %@", good, read, err);
	}
}

/* four viewports, one a quarter each, with scissors for the first two: instance N goes through viewport N */
static void t_viewports(void)
{
	id<MTLTexture> t = target();
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass(t, nil)];
	id<MTLRenderPipelineState> p = pipeline(@"vview", @"fview", MTLPixelFormatInvalid, nil);
	MTLViewport v[4] = { { 0, 0, 32, 32, 0, 1 }, { 32, 0, 32, 32, 0, 1 }, { 0, 32, 32, 32, 0, 1 }, { 32, 32, 32, 32, 0, 1 } };
	MTLScissorRect s[4] = { { 0, 0, 64, 64 }, { 32, 0, 16, 32 }, { 0, 0, 64, 64 }, { 0, 0, 64, 64 } };
	struct U u = kFull;
	static const struct { int x, y, n; } at[] = { { 8, 8, 1 }, { 40, 8, 2 }, { 56, 8, 0 }, { 8, 40, 3 }, { 40, 40, 4 } };
	unsigned good = 0;

	[e setRenderPipelineState:p];
	[e setViewports:v count:4];
	[e setScissorRects:s count:4];
	[e setVertexBytes:&u length:sizeof(u) atIndex:0];
	[e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:4];
	[e endEncoding];
	NSString *err = finish(cb);
	for (unsigned i = 0; i < 5; i++) {
		uint32_t q = pixel(t, at[i].x, at[i].y, 0);
		int want = at[i].n * 255 / 8;
		BOOL ok = abs((int)(q & 0xff) - want) < 3 && abs((int)(q >> 8 & 0xff) - want) < 3;
		good += ok;
		if (!ok) printf("     (%d, %d): %08x, red and green %02x wanted\n", at[i].x, at[i].y, q, want);
	}
	result("viewports", p && !err && good == 5, @"%u of 5 places right, %@", good, err);
}

static void t_indirect(void)
{
	id<MTLBuffer> a = [dev newBufferWithLength:64 options:0];
	id<MTLTexture> t = target();
	NSError *ne = nil;
	id<MTLComputePipelineState> k = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"args"] error:&ne];
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder];
	struct U u = kFull;

	[c setComputePipelineState:k];
	[c setBuffer:a offset:0 atIndex:0];
	[c dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
	[c endEncoding];
	id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass(t, nil)];
	[e setRenderPipelineState:pipeline(@"vquad", @"flat", MTLPixelFormatInvalid, nil)];
	[e setVertexBytes:&u length:sizeof(u) atIndex:0];
	[e drawPrimitives:MTLPrimitiveTypeTriangleStrip indirectBuffer:a indirectBufferOffset:0];
	[e endEncoding];
	NSString *err = finish(cb);
	unsigned n = reds(t);
	result("indirect", !err && n == 4096, @"%u of 4096 pixels by arguments a kernel wrote, %@", n, err);
}

static void t_reflection(void)
{
	MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
	MTLRenderPipelineReflection *r = nil;
	NSError *e = nil;

	d.vertexFunction = [lib newFunctionWithName:@"vquad"];
	d.fragmentFunction = [lib newFunctionWithName:@"lod"];
	d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
	(void)[dev newRenderPipelineStateWithDescriptor:d options:MTLPipelineOptionArgumentInfo | MTLPipelineOptionBufferTypeInfo reflection:&r error:&e];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
	NSArray<MTLArgument *> *va = r.vertexArguments, *fa = r.fragmentArguments;
#pragma clang diagnostic pop
	NSMutableArray *names = [NSMutableArray array];
	for (MTLArgument *a in [va arrayByAddingObjectsFromArray:fa]) [names addObject:[NSString stringWithFormat:@"%@@%lu", a.name, (unsigned long)a.index]];
	NSUInteger members = va.count ? va[0].bufferStructType.members.count : 0;
	result("reflection", va.count == 1 && fa.count == 2 && members == 3, @"%@, U has %lu members (3), %@", [names componentsJoinedByString:@" "],
	       (unsigned long)members, e.localizedDescription);
}

/* a lit, shadowed scene through SCNRenderer: SceneKit's own shaders, depth, MSAA, reflection */
static unsigned scene_dark(SCNLightType type, BOOL shadows, const char *name, BOOL *good, NSString **text)
{
	SCNScene *scene = [SCNScene scene];
	const int w = 512, h = 512;

	SCNNode *ball = [SCNNode nodeWithGeometry:[SCNSphere sphereWithRadius:1]], *floor = [SCNNode nodeWithGeometry:[SCNBox boxWithWidth:8 height:0.2 length:8 chamferRadius:0]];
	SCNNode *box = [SCNNode nodeWithGeometry:[SCNBox boxWithWidth:1 height:1 length:1 chamferRadius:0.1]];
	CGFloat red[] = { 0.9, 0.1, 0.1, 1 }, blue[] = { 0.1, 0.3, 0.9, 1 }, grey[] = { 0.7, 0.7, 0.7, 1 };
	CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
	ball.geometry.firstMaterial.diffuse.contents = (__bridge_transfer id)CGColorCreate(cs, red);
	box.geometry.firstMaterial.diffuse.contents = (__bridge_transfer id)CGColorCreate(cs, blue);
	box.geometry.firstMaterial.lightingModelName = SCNLightingModelPhysicallyBased;
	floor.geometry.firstMaterial.diffuse.contents = (__bridge_transfer id)CGColorCreate(cs, grey);
	box.position = SCNVector3Make(1.9f, -0.4f, 0.6f);
	floor.position = SCNVector3Make(0, -1.1f, 0);
	SCNNode *cam = [SCNNode node], *sun = [SCNNode node], *amb = [SCNNode node];
	cam.camera = [SCNCamera camera];
	cam.position = SCNVector3Make(0, 1.5f, 6);
	cam.eulerAngles = SCNVector3Make(-0.25f, 0, 0);
	sun.light = [SCNLight light];
	sun.light.type = type;
	if (type == SCNLightTypeOmni) sun.position = SCNVector3Make(-2.5f, 3, 2.5f);
	sun.light.castsShadow = shadows;
	sun.eulerAngles = SCNVector3Make(-0.9f, 0.6f, 0);
	amb.light = [SCNLight light];
	amb.light.type = SCNLightTypeAmbient;
	amb.light.intensity = 200;
	for (SCNNode *n in @[ ball, box, floor, cam, sun, amb ]) [scene.rootNode addChildNode:n];

	SCNRenderer *r = [SCNRenderer rendererWithDevice:dev options:nil];
	r.scene = scene;
	r.pointOfView = cam;
	id<MTLTexture> t = texture(MTLPixelFormatRGBA8Unorm, w, h, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, nil);
	NSString *err = nil;
	for (int frame = 0; frame < 3; frame++) {
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		MTLRenderPassDescriptor *d = pass(t, nil);
		[r renderAtTime:frame / 60.0 viewport:CGRectMake(0, 0, w, h) commandBuffer:cb passDescriptor:d];
		err = finish(cb) ?: err;
	}
	NSMutableData *px = [NSMutableData dataWithLength:w * h * 4];
	[t getBytes:px.mutableBytes bytesPerRow:w * 4 fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
	const uint8_t *p = px.bytes;
	unsigned nr = 0, nb = 0, ng = 0, dark = 0;
	for (int i = 0; i < w * h; i++, p += 4) {
		nr += p[0] > 60 && p[0] > 2 * p[1] && p[0] > 2 * p[2];
		nb += p[2] > 60 && p[2] > 2 * p[0];
		ng += p[0] > 90 && abs(p[0] - p[1]) < 12 && abs(p[1] - p[2]) < 12;
		dark += p[0] > 10 && p[0] <= 60 && abs(p[0] - p[1]) < 12 && abs(p[1] - p[2]) < 12;
	}
	const char *out = getenv("HM3D_OUT");
	if (out) [px writeToFile:[NSString stringWithFormat:@"%s/%s-%dx%d.rgba", out, name, w, h] atomically:NO];
	*good = !err && nr > 5000 && nb > 1000 && ng > 10000;
	*text = [NSString stringWithFormat:@"red %u, blue %u, lit floor %u, %@", nr, nb, ng, err];
	return dark;
}

/* (GPU-49) events between the commands of one buffer, and between two queues: the time it took matters as much as the end */
static double settled(id<MTLCommandBuffer> cb, double seconds)
{
	const CFAbsoluteTime t0 = CFAbsoluteTimeGetCurrent();

	while (cb.status < MTLCommandBufferStatusCompleted && CFAbsoluteTimeGetCurrent() - t0 < seconds) usleep(2000);
	return CFAbsoluteTimeGetCurrent() - t0;
}

static void t_events(void)
{
	id<MTLEvent> own = [dev newEvent], a = [dev newEvent], b = [dev newEvent];
	id<MTLCommandQueue> other = [dev newCommandQueue];
	id<MTLCommandBuffer> cb = [queue commandBuffer], x, y;
	double t;

	/* a buffer that waits for what it signalled itself */
	[cb encodeSignalEvent:own value:3];
	[cb encodeWaitForEvent:own value:2];
	[cb commit];
	t = settled(cb, 3);
	result("events-own", cb.status == MTLCommandBufferStatusCompleted, @"status %ld after %.3f s", (long)cb.status, t);
	/* a wait that another queue's later buffer meets */
	x = [queue commandBuffer];
	[x encodeWaitForEvent:a value:1];
	[x commit];
	usleep(50000);
	BOOL held = x.status < MTLCommandBufferStatusCompleted;
	y = [other commandBuffer];
	[y encodeSignalEvent:a value:1];
	[y commit];
	t = settled(x, 3);
	result("events-order", held && x.status == MTLCommandBufferStatusCompleted, @"held %d, then status %ld after %.3f s", held, (long)x.status, t);
	/* each waits for the other's signal, encoded before its own wait: a buffer waits as a whole here, so this one may fail, but
	 * it has to end, and both queues have to go on */
	x = [queue commandBuffer];
	y = [other commandBuffer];
	[x encodeSignalEvent:a value:9]; [x encodeWaitForEvent:b value:9];
	[y encodeSignalEvent:b value:9]; [y encodeWaitForEvent:a value:9];
	[x commit]; [y commit];
	t = settled(x, 15); t += settled(y, 15);
	id<MTLCommandBuffer> after = [queue commandBuffer], after2 = [other commandBuffer];
	[after commit]; [after2 commit];
	settled(after, 3); settled(after2, 3);
	result("events-cross", x.status >= MTLCommandBufferStatusCompleted && y.status >= MTLCommandBufferStatusCompleted &&
	       after.status == MTLCommandBufferStatusCompleted && after2.status == MTLCommandBufferStatusCompleted,
	       @"status %ld and %ld after %.3f s, the queues then %ld and %ld", (long)x.status, (long)y.status, t, (long)after.status, (long)after2.status);
}

/* (GPU-49 B9/B10) a no-copy buffer at an address no page starts at: written by the GPU, by the processor, and by the GPU again
 * next to the processor's bytes */
static void t_nocopy(void)
{
	uint8_t *base = NULL;
	posix_memalign((void **)&base, 16384, 65536);
	memset(base, 0x11, 65536);
	uint8_t *mine = base + 64;
	id<MTLBuffer> buf = [dev newBufferWithBytesNoCopy:mine length:4096 options:MTLResourceStorageModeShared deallocator:nil];

	if (buf == nil) { result("nocopy", YES, @"a buffer off a page is refused"); free(base); return; }
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
	[e fillBuffer:buf range:NSMakeRange(0, 256) value:0x22];
	[e endEncoding];
	NSString *err = finish(cb);
	BOOL first = mine[0] == 0x22 && mine[255] == 0x22 && mine[256] == 0x11 && base[63] == 0x11;
	memset(mine + 256, 0x33, 256);
	id<MTLBuffer> out = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
	cb = [queue commandBuffer];
	e = [cb blitCommandEncoder];
	[e copyFromBuffer:buf sourceOffset:0 toBuffer:out destinationOffset:0 size:1024];
	[e fillBuffer:buf range:NSMakeRange(512, 256) value:0x44];
	[e endEncoding];
	err = finish(cb) ?: err;
	const uint8_t *o = out.contents;
	result("nocopy", err == nil && first && o[0] == 0x22 && o[256] == 0x33 && o[512] == 0x11 && mine[256] == 0x33 && mine[512] == 0x44 && mine[768] == 0x11,
	       @"%@ GPU to caller %d, caller to GPU %02x %02x %02x, both %02x %02x %02x", err, first, o[0], o[256], o[512], mine[256], mine[512], mine[768]);
	buf = nil;
	free(base);
}

/* (GPU-49 B22) dispatches one after another in one encoder, which HM_CS_BATCH sends without a flush between them: shared memory
 * of a different size each time by the same program, and a dispatch of as many groups as the one before it wrote */
static void t_batch(void)
{
	static const unsigned n[] = { 1, 40, 3, 64, 2, 24 };	/* groups of 8 threads, 1D */
	id<MTLComputePipelineState> share = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"share"] error:nil],
				    dargs = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"dargs"] error:nil];
	unsigned wrong = 0, wrongIndirect = 0;
	NSString *err = nil;

	for (int round = 0; round < 20; round++) {
		id<MTLBuffer> o[6], a = [dev newBufferWithLength:64 options:0], io = [dev newBufferWithLength:4096 options:0];
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
		[e setComputePipelineState:share];
		for (int i = 0; i < 6; i++) {
			const unsigned t = i & 1 ? 8 : 16;
			o[i] = [dev newBufferWithLength:n[i] * t * 8 options:0];
			[e setBuffer:o[i] offset:0 atIndex:0];
			[e setThreadgroupMemoryLength:t * 4 atIndex:0];
			[e dispatchThreadgroups:MTLSizeMake(n[i], 1, 1) threadsPerThreadgroup:MTLSizeMake(t, 1, 1)];
		}
		[e setComputePipelineState:dargs];
		[e setBuffer:a offset:0 atIndex:0];
		[e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
		[e setComputePipelineState:share];
		[e setBuffer:io offset:0 atIndex:0];
		[e setThreadgroupMemoryLength:32 atIndex:0];
		[e dispatchThreadgroupsWithIndirectBuffer:a indirectBufferOffset:0 threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
		[e endEncoding];
		err = finish(cb) ?: err;
		for (int i = 0; i < 6; i++) {
			const unsigned t = i & 1 ? 8 : 16;
			const uint32_t *v = o[i].contents;
			for (unsigned j = 0; j < n[i] * t; j++) {
				const unsigned g = j / t * t;
				wrong += v[2 * j] != t * g + t * (t + 1) / 2 || v[2 * j + 1] != 3 * (t * g + t * (t - 1) / 2);
			}
		}
		const uint32_t *v = io.contents;	/* 40 x 3 x 2 threads in groups of 8 x 1 x 1 */
		for (unsigned j = 0; j < 40 * 3 * 2; j++) {
			const unsigned g = j / 8 * 8;
			wrongIndirect += v[2 * j] != 8 * g + 36 || v[2 * j + 1] != 3 * (8 * g + 28);
		}
	}
	result("batch", share && dargs && !err && !wrong && !wrongIndirect, @"%u threads wrong, %u by a dispatch's own arguments, %@", wrong, wrongIndirect, err);
}

/* (GPU-50) a fragment function that reads the third component alone of a flat float3 between two smooth floats */
static void t_flatvary(void)
{
	id<MTLTexture> t = target();
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass(t, nil)];
	unsigned bad = 0;
	uint32_t p[64 * 64];

	[e setRenderPipelineState:pipeline(@"vsparse", @"fsparse", MTLPixelFormatInvalid, nil)];
	[e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
	[e endEncoding];
	NSString *err = finish(cb);
	[t getBytes:p bytesPerRow:256 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
	for (int y = 0; y < 64; y++) {
		for (int x = 0; x < 64; x++) {
			const uint32_t v = p[y * 64 + x];
			bad += abs((int)(v & 0xff) - (int)((x + 0.5f) / 64 * 255 + 0.5f)) > 1 || abs((int)(v >> 8 & 0xff) - 51) > 1 ||
			    abs((int)(v >> 16 & 0xff) - (int)((63.5f - y) / 64 * 255 + 0.5f)) > 1;
		}
	}
	result("flat-varying", !err && !bad, @"%u pixels wrong, the middle one %08x, %@", bad, p[32 * 64 + 32], err);
}

/* (GPU-50) derivatives a pixel pair each, not one a quad; and the components a colour output does not write */
static void t_deriv(void)
{
	id<MTLTexture> t = target(), t2 = target();
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass(t, nil)];
	unsigned bad = 0, badTwo = 0;
	uint32_t p[64 * 64], q[64 * 64];

	draw(e, pipeline(@"vquad", @"fderiv", MTLPixelFormatInvalid, nil), kFull);
	[e endEncoding];
	e = [cb renderCommandEncoderWithDescriptor:pass(t2, nil)];
	draw(e, pipeline(@"vquad", @"ftwo", MTLPixelFormatInvalid, nil), kFull);
	[e endEncoding];
	NSString *err = finish(cb);
	[t getBytes:p bytesPerRow:256 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
	[t2 getBytes:q bytesPerRow:256 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
	for (int y = 0; y < 64; y++) {
		for (int x = 0; x < 64; x++) {
			const uint32_t v = p[y * 64 + x], dx = y & 1 ? 255 : 0, dy = x & 1 ? 255 : 0;
			bad += (v & 0xff) != dx || (v >> 8 & 0xff) != dy || abs((int)(v >> 16 & 0xff) - (int)(dx + dy) / 2) > 1;
			badTwo += (q[y * 64 + x] & 0xffff) != 0x6633;	/* Metal leaves the others undefined; ours are (0, 1) */
		}
	}
	result("derivatives", !err && !bad, @"%u pixels not fine, %@", bad, err);
	result("two-components", !err && !badTwo, @"%u pixels wrong, one %08x (ff006633), %@", badTwo, q[0], err);
}

/* (GPU-50) calculate_(un)clamped_lod, and lookups with negative offsets */
static void t_lodquery(void)
{
	static const struct { float k; int unclamped, clamped; } c[] = { { 1, 0, 0 }, { 4, 2, 2 }, { 0.5f, -1, 0 }, { 64, 6, 3 } };
	id<MTLTexture> s = texture(MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderRead, ^(MTLTextureDescriptor *d) { d.mipmapLevelCount = 4; }), t = target();
	MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
	id<MTLRenderPipelineState> ps = pipeline(@"vquad", @"flods", MTLPixelFormatInvalid, nil);
	NSMutableString *text = [NSMutableString string];
	uint32_t texels[64 * 64], p[64 * 64];
	NSString *err = nil;
	BOOL ok = ps != nil;
	unsigned bad = 0;

	for (unsigned i = 0; i < 64 * 64; i++) texels[i] = 0xff000000 | (i % 64) | (i / 64) << 8;
	[s replaceRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0 withBytes:texels bytesPerRow:256];
	sd.mipFilter = MTLSamplerMipFilterNearest;
	sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear;
	sd.sAddressMode = sd.tAddressMode = MTLSamplerAddressModeRepeat;
	id<MTLSamplerState> ss = [dev newSamplerStateWithDescriptor:sd];
	for (int i = 0; i < 4 && ps; i++) {
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass(t, nil)];
		[e setFragmentTexture:s atIndex:0];
		[e setFragmentSamplerState:ss atIndex:0];
		[e setFragmentBytes:&c[i].k length:4 atIndex:1];
		draw(e, ps, kFull);
		[e endEncoding];
		err = finish(cb) ?: err;
		const uint32_t v = pixel(t, 21, 34, 0);
		const float u = (v & 0xff) * 16 / 255.0f - 4, l = (v >> 8 & 0xff) * 16 / 255.0f - 4;
		ok &= fabsf(u - c[i].unclamped) < 0.1f && fabsf(l - c[i].clamped) < 0.1f;
		[text appendFormat:@"%.2f/%.2f (%d/%d) ", u, l, c[i].unclamped, c[i].clamped];
	}
	result("lod-query", ok && !err, @"%@%@", text, err);

	id<MTLCommandBuffer> cb = [queue commandBuffer];
	id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass(t, nil)];
	[e setFragmentTexture:s atIndex:0];
	draw(e, pipeline(@"vquad", @"foffs", MTLPixelFormatInvalid, nil), kFull);
	[e endEncoding];
	err = finish(cb);
	[t getBytes:p bytesPerRow:256 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
	/* gather's x is the texel at (0, 1) of the 2 x 2 at the pixel's own corner: x of the pixel, less two */
	for (int y = 4; y < 60; y++) {
		for (int x = 4; x < 60; x++) {
			const uint32_t v = p[y * 64 + x];
			bad += (int)(v & 0xff) != x - 3 || (int)(v >> 8 & 0xff) != y + 2 || (int)(v >> 16 & 0xff) != x - 2;
		}
	}
	result("offsets", !err && !bad, @"%u pixels wrong, (20,20) %08x (ff121611), %@", bad, p[20 * 64 + 20], err);
}

/* (GPU-50) random rectangles, each pixel worked out here too: with depth (what LRZ may reject wrongly) and without (what the
 * cull of overdrawn draws and its scissors may drop wrongly). Every depth and colour is exact in its format. */
static void overdraw(const char *name, BOOL depth)
{
	enum { W = 512, H = 768 };
	static const MTLCompareFunction kFn[] = { MTLCompareFunctionLess, MTLCompareFunctionLessEqual, MTLCompareFunctionGreater, MTLCompareFunctionAlways, MTLCompareFunctionEqual };
	id<MTLRenderPipelineState> opaque = pipeline(@"vquad", @"flat", depth ? MTLPixelFormatDepth32Float : MTLPixelFormatInvalid, nil),
				   holes = pipeline(@"vquad", @"fholes", depth ? MTLPixelFormatDepth32Float : MTLPixelFormatInvalid, nil),
				   add = pipeline(@"vquad", @"flat", depth ? MTLPixelFormatDepth32Float : MTLPixelFormatInvalid, ^(MTLRenderPipelineDescriptor *d) {
		d.colorAttachments[0].blendingEnabled = YES;
		d.colorAttachments[0].sourceRGBBlendFactor = d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
		d.colorAttachments[0].sourceAlphaBlendFactor = d.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
	}), green = pipeline(@"vquad", @"flat", depth ? MTLPixelFormatDepth32Float : MTLPixelFormatInvalid, ^(MTLRenderPipelineDescriptor *d) {
		d.colorAttachments[0].writeMask = MTLColorWriteMaskGreen;
	}), unseen = pipeline(@"vquad", depth ? nil : @"flat", depth ? MTLPixelFormatDepth32Float : MTLPixelFormatInvalid, ^(MTLRenderPipelineDescriptor *d) {
		d.colorAttachments[0].writeMask = MTLColorWriteMaskNone;
	});
	id<MTLDepthStencilState> ds[5][2];
	uint32_t *want = malloc(W * H * 4), *got = malloc(W * H * 4), seed = 12345;
	float *z = malloc(W * H * 4);
	unsigned wrong = 0, wrongRounds = 0;
	NSString *err = nil, *first = nil;
	const double t0 = CFAbsoluteTimeGetCurrent();

	for (int f = 0; f < 5; f++) for (int w = 0; w < 2; w++) ds[f][w] = depthState(kFn[f], w);
#define RND(n) ((seed = seed * 1664525u + 1013904223u) >> 8) % (n)
	for (int round = 0; round < 40; round++) {
		id<MTLTexture> t = texture(MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, nil), zt = nil;
		if (depth) {
			zt = texture(MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, ^(MTLTextureDescriptor *d) {
				d.storageMode = round & 1 ? MTLStorageModeMemoryless : MTLStorageModePrivate; });
		}
		MTLRenderPassDescriptor *d = pass(t, zt);
		if (round & 1) d.depthAttachment.storeAction = MTLStoreActionDontCare;
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:d];
		const int phase = round % 4;	/* less alone; less and equal; the direction changes; anything */

		for (unsigned i = 0; i < W * H; i++) { want[i] = 0xff000000; z[i] = 1; }
		int sx = 0, sy = 0, sw = W, sh = H;
		for (int n = 0; n < 150; n++) {
			const int big = RND(4) == 0, w = big ? W : 1 + RND(W), h = big ? H : 1 + RND(H), x0 = big ? 0 : RND(W - w + 1), y0 = big ? 0 : RND(H - h + 1);
			const int fn = !depth ? 3 : phase == 0 ? 0 : phase == 1 ? RND(2) : phase == 2 ? (n / 50) % 3 : RND(5), write = depth && RND(4) != 0, any = RND(8);
			/* most rounds keep LRZ to the end: only what covers all writes depth */
			const int kind = round % 5 < 3 && write && any != 1 ? 4 : any;
			const float dz = (1 + RND(1022)) / 1024.0f;
			const uint32_t c = 0xff000000 | RND(1u << 24), small = c & 0xff0f0f0f;
			const uint32_t color = kind == 0 ? small : c;
			struct U u = { { 2.0f * x0 / W - 1, 1 - 2.0f * y0 / H, 2.0f * (x0 + w) / W - 1, 1 - 2.0f * (y0 + h) / H },
				{ (color & 0xff) / 255.0f, (color >> 8 & 0xff) / 255.0f, (color >> 16 & 0xff) / 255.0f, 1 }, dz, { 0 } };

			if (RND(3) == 0) {
				sx = RND(W - 1); sy = RND(H - 1); sw = 1 + RND(W - sx); sh = 1 + RND(H - sy);
				if (RND(3) == 0) { sx = sy = 0; sw = W; sh = H; }
				[e setScissorRect:(MTLScissorRect){ sx, sy, sw, sh }];
			}
			if (depth) [e setDepthStencilState:ds[fn][write]];
			draw(e, kind == 0 ? add : kind == 1 ? holes : kind == 2 ? green : kind == 3 ? unseen : opaque, u);
			for (int y = MAX(y0, sy); y < MIN(y0 + h, sy + sh); y++) {
				for (int x = MAX(x0, sx); x < MIN(x0 + w, sx + sw); x++) {
					const unsigned i = y * W + x;
					const BOOL in = fn == 0 ? dz < z[i] : fn == 1 ? dz <= z[i] : fn == 2 ? dz > z[i] : fn == 3 ? YES : dz == z[i];
					if (!in || (kind == 1 && ((x ^ y) & 1))) continue;
					if (write) z[i] = dz;
					if (kind == 3) continue;
					if (kind != 0) { want[i] = kind == 2 ? (want[i] & 0xffff00ff) | (color & 0xff00) : color; continue; }
					uint32_t o = 0xff000000;
					for (int k = 0; k < 24; k += 8) o |= MIN(255u, (want[i] >> k & 0xff) + (color >> k & 0xff)) << k;
					want[i] = o;
				}
			}
		}
		[e endEncoding];
		err = finish(cb) ?: err;
		[t getBytes:got bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
		unsigned bad = 0;
		for (unsigned i = 0; i < W * H; i++) {
			if (got[i] == want[i]) continue;
			if (!first) first = [NSString stringWithFormat:@"round %d (%u,%u) %08x wants %08x", round, i % W, i / W, got[i], want[i]];
			bad++;
		}
		wrong += bad;
		wrongRounds += bad != 0;
	}
#undef RND
	result(name, opaque && holes && add && green && unseen && !err && !wrong, @"%u pixels wrong in %u of 40 rounds of 150 draws, %.1f s, %@ %@", wrong, wrongRounds,
	    CFAbsoluteTimeGetCurrent() - t0, first, err);
	free(want); free(got); free(z);
}
static void t_lrz(void) { overdraw("lrz", YES); }
static void t_cull(void) { overdraw("scissor-cull", NO); }

/* (GPU-50) the integer functions by width, against the same worked out here */
static uint32_t rev(uint32_t v, int n) { uint32_t r = 0; for (int i = 0; i < n; i++) r |= (v >> i & 1) << (n - 1 - i); return r; }
static uint32_t lead(uint64_t v, int n) { int i = 0; while (i < n && !(v >> (n - 1 - i) & 1)) i++; return i; }
static uint32_t trail(uint64_t v, int n) { int i = 0; while (i < n && !(v >> i & 1)) i++; return i; }
static void t_bits(void)
{
	enum { N = 4096, K = 24 };
	static NSString *const src = @"#include <metal_stdlib>\nusing namespace metal;\n"
	"kernel void bits(const device uint2 *in [[buffer(0)]], device uint *out [[buffer(1)]], uint i [[thread_position_in_grid]]) {\n"
	"  uint a = in[i].x, b = in[i].y; device uint *r = out + 24 * i; uint o = b & 15, n = 1 + (b >> 4 & 15), so = b & 7, sn = 1 + (b >> 4 & 7);\n"
	"  r[0] = absdiff(int(a), int(b)); r[1] = absdiff(a, b); r[2] = ushort(absdiff(short(a), short(b))); r[3] = absdiff(ushort(a), ushort(b));\n"
	"  r[4] = uchar(absdiff(char(a), char(b))); r[5] = absdiff(uchar(a), uchar(b)); r[6] = ctz(a); r[7] = clz(a); r[8] = ctz(ushort(a)); r[9] = clz(ushort(a));\n"
	"  r[10] = ctz(uchar(a)); r[11] = clz(uchar(a)); r[12] = popcount(a); r[13] = popcount(ushort(a)); r[14] = reverse_bits(a); r[15] = reverse_bits(ushort(a));\n"
	"  r[16] = reverse_bits(uchar(a)); r[17] = extract_bits(a, o, n); r[18] = uint(extract_bits(int(a), o, n)); r[19] = extract_bits(ushort(a), so, sn);\n"
	"  r[20] = uint(int(extract_bits(short(a), so, sn))); r[21] = insert_bits(a, b, o, n); r[22] = insert_bits(ushort(a), ushort(b), so, sn); r[23] = uint(int(short(a)) >> (b & 15)); }\n";
	NSError *e = nil;
	id<MTLLibrary> l = [dev newLibraryWithSource:src options:nil error:&e];
	id<MTLComputePipelineState> ps = l ? [dev newComputePipelineStateWithFunction:[l newFunctionWithName:@"bits"] error:&e] : nil;

	if (!ps) { result("bits", NO, @"%@", e.localizedDescription); return; }
	id<MTLBuffer> in = [dev newBufferWithLength:N * 8 options:0], out = [dev newBufferWithLength:N * K * 4 options:0];
	uint32_t *v = in.contents, seed = 99;
	unsigned bad[K] = { 0 }, total = 0;

	for (int i = 0; i < N * 2; i++) {
		seed = seed * 1664525u + 1013904223u;
		const uint32_t r = seed ^ seed >> 16;
		v[i] = (i >> 1) % 8 == 0 ? r & 1 ? 0 : 0xffffffff : (i >> 1) % 8 == 1 ? 1u << (r & 31) : (i >> 1) % 8 == 2 ? 0x80000000u >> (r & 1 ? 0 : 16) : r;
	}
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder];
	[c setComputePipelineState:ps];
	[c setBuffer:in offset:0 atIndex:0];
	[c setBuffer:out offset:0 atIndex:1];
	[c dispatchThreads:MTLSizeMake(N, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
	[c endEncoding];
	NSString *err = finish(cb);
	const uint32_t *g = out.contents;
	NSMutableString *text = [NSMutableString string];
	for (int i = 0; i < N; i++) {
		const uint32_t a = v[2 * i], b = v[2 * i + 1], o = b & 15, n = 1 + (b >> 4 & 15), so = b & 7, sn = 1 + (b >> 4 & 7);
		const uint32_t m = (1u << n) - 1, sm = (1u << sn) - 1;
		const int32_t ia = a, ib = b;
		const int16_t ha = a, hb = b;
		const int8_t ca = a, cb8 = b;
		const uint32_t want[K] = {
			ia > ib ? a - b : b - a, a > b ? a - b : b - a, (uint16_t)abs(ha - hb), (uint16_t)abs((uint16_t)a - (uint16_t)b),
			(uint8_t)abs(ca - cb8), (uint8_t)abs((uint8_t)a - (uint8_t)b), trail(a, 32), lead(a, 32), trail((uint16_t)a, 16), lead((uint16_t)a, 16),
			trail((uint8_t)a, 8), lead((uint8_t)a, 8), __builtin_popcount(a), __builtin_popcount((uint16_t)a), rev(a, 32), rev((uint16_t)a, 16),
			rev((uint8_t)a, 8), a >> o & m, (uint32_t)((int32_t)(a << (32 - o - n)) >> (32 - n)), (uint16_t)a >> so & sm,
			(uint32_t)((int32_t)((uint32_t)(uint16_t)a << (32 - so - sn)) >> (32 - sn)), (a & ~(m << o)) | (b & m) << o,
			(uint16_t)((a & ~(sm << so)) | (b & sm) << so), (uint32_t)(ha >> (b & 15)) };
		for (int k = 0; k < K; k++) {
			if (g[i * K + k] == want[k]) continue;
			if (!bad[k]++) [text appendFormat:@"[%d] %08x,%08x: %08x wants %08x; ", k, a, b, g[i * K + k], want[k]];
			total++;
		}
	}
	result("bits", !err && !total, @"%u answers wrong %@ %@", total, text, err);
}

/* a scene whose shadow pass was refused still draws: only the floor's dark part tells, against the same scene without */
static void scene_with(SCNLightType type, const char *name)
{
	BOOL good[2];
	NSString *plain = nil, *text = nil;
	unsigned off = scene_dark(type, NO, [NSString stringWithFormat:@"%s-off", name].UTF8String, &good[0], &plain);
	unsigned on = scene_dark(type, YES, name, &good[1], &text);
	result(name, good[0] && good[1] && on > off + 1000, @"dark %u with shadows, %u without; %@", on, off, text);
}

static void t_scene(void) { scene_with(SCNLightTypeDirectional, "scenekit"); }
/* a point light's shadow is a depth cube, drawn in one layered pass when the device says it can */
static void t_omni(void) { scene_with(SCNLightTypeOmni, "scenekit-omni"); }

/* HM3D_DUMP */
typedef id (*MakePipeline)(id, SEL, MTLRenderPipelineDescriptor *, NSError **) NS_RETURNS_RETAINED;
static MakePipeline pipelineWas;
static id dumped(id self, SEL _cmd, MTLRenderPipelineDescriptor *d, NSError **e) NS_RETURNS_RETAINED;
static id dumped(id self, SEL _cmd, MTLRenderPipelineDescriptor *d, NSError **e)
{
	static int n;

	for (id<MTLFunction> f in [NSArray arrayWithObjects:d.vertexFunction, d.fragmentFunction, nil]) {
		NSData *air = ((NSData *(*)(id, SEL))objc_msgSend)(f, sel_registerName("bitcodeData"));
		[air writeToFile:[NSString stringWithFormat:@"%s/%@-%d.air", getenv("HM3D_DUMP"), f.name, n] atomically:NO];
	}
	n++;
	return pipelineWas(self, _cmd, d, e);
}

/* (GPU-50) a decoder's 10-bit picture ('x420', two planes) under Metal's private format 543, which reads as (Cr, Y, Cb): what
 * QuartzCore samples an HDR video through once something is drawn over it. As it is, and through descriptor swizzles. */
static void t_p010(void)
{
	enum { W = 64, H = 64, Row = 128 };
	static const uint16_t kY = 0x8000, kCb = 0x4000, kCr = 0xc000;
	static const struct { const char *name; uint8_t s[4]; uint32_t want; } c[] = {
		{ "p010-raw", { 2, 3, 4, 5 }, 0xff4080bf }, { "p010-ycbcr", { 3, 4, 2, 5 }, 0xffbf4080 }, { "p010-ycrcb", { 3, 2, 4, 1 }, 0xff40bf80 },
	};
	NSArray *planes = @[ @{ (id)kIOSurfacePlaneWidth: @(W), (id)kIOSurfacePlaneHeight: @(H), (id)kIOSurfacePlaneBytesPerRow: @(Row), (id)kIOSurfacePlaneBytesPerElement: @2,
				(id)kIOSurfacePlaneOffset: @0, (id)kIOSurfacePlaneSize: @(Row * H) },
			     @{ (id)kIOSurfacePlaneWidth: @(W / 2), (id)kIOSurfacePlaneHeight: @(H / 2), (id)kIOSurfacePlaneBytesPerRow: @(Row), (id)kIOSurfacePlaneBytesPerElement: @4,
				(id)kIOSurfacePlaneOffset: @(Row * H), (id)kIOSurfacePlaneSize: @(Row * H / 2) } ];
	IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)@{ (id)kIOSurfaceWidth: @(W), (id)kIOSurfaceHeight: @(H), (id)kIOSurfacePixelFormat: @(0x78343230),
		(id)kIOSurfaceAllocSize: @(Row * H * 3 / 2), (id)kIOSurfacePlaneInfo: planes });
	id<MTLRenderPipelineState> ps = pipeline(@"vquad", @"tex", MTLPixelFormatInvalid, nil), half = pipeline(@"vquad", @"texh", MTLPixelFormatInvalid, nil);

	if (!surface) {
		result("p010-raw", NO, @"no surface");
		return;
	}
	IOSurfaceLock(surface, 0, NULL);
	uint16_t *y = IOSurfaceGetBaseAddressOfPlane(surface, 0), *uv = IOSurfaceGetBaseAddressOfPlane(surface, 1);
	for (unsigned i = 0; i < W * H; i++) y[i] = kY;
	for (unsigned i = 0; i < W * H / 4; i++) uv[2 * i] = kCb, uv[2 * i + 1] = kCr;
	IOSurfaceUnlock(surface, 0, NULL);
	for (unsigned i = 0; i < sizeof c / sizeof *c; i++) {
		uint32_t got[2] = { 0, 0 };
		NSString *err = nil;
		MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(MTLPixelFormat)543 width:W height:H mipmapped:NO];
		d.usage = MTLTextureUsageShaderRead;
		d.swizzle = MTLTextureSwizzleChannelsMake(c[i].s[0], c[i].s[1], c[i].s[2], c[i].s[3]);
		id<MTLTexture> src = [dev newTextureWithDescriptor:d iosurface:surface plane:0];
		for (int h = 0; h < 2 && src; h++) {
			id<MTLTexture> t = target();
			id<MTLCommandBuffer> cb = [queue commandBuffer];
			id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass(t, nil)];
			[e setFragmentTexture:src atIndex:0];
			draw(e, h ? half : ps, kFull);
			[e endEncoding];
			err = finish(cb) ?: err;
			got[h] = pixel(t, 20, 20, 0);
		}
		BOOL ok = src != nil && !err;
		for (int h = 0; h < 2; h++)
			for (int b = 0; b < 32; b += 8) ok &= abs((int)(got[h] >> b & 0xff) - (int)(c[i].want >> b & 0xff)) <= 1;
		result(c[i].name, ok, @"%08x, as half %08x (%08x), %@", got[0], got[1], c[i].want, src ? err : @"no texture");
	}
	CFRelease(surface);
}

/* (GPU-53) Capability parity getters, 64 B linear/IOSurface alignment getters, and newBufferWithIOSurface: round-trip. */
static void t_gpu53caps(void)
{
	typedef BOOL (*BoolMsg)(id, SEL);
	typedef NSUInteger (*UIntMsg)(id, SEL);
	int (^getB)(const char *) = ^int(const char *name) {
		SEL s = sel_registerName(name);
		return [dev respondsToSelector:s] ? (int)((BoolMsg)objc_msgSend)(dev, s) : -1;
	};
	NSUInteger (^getU)(const char *) = ^NSUInteger(const char *name) {
		SEL s = sel_registerName(name);
		return [dev respondsToSelector:s] ? ((UIntMsg)objc_msgSend)(dev, s) : (NSUInteger)-1;
	};
	BOOL ok = YES;
	ok &= (getU("gpuCoreCount") == 2);
	ok &= (getB("supportsBCTextureCompression") == 1 && getB("isBCTextureCompressionSupported") == 1);
	ok &= (getB("supportsTexture2DMultisampleArray") == 1);
	ok &= (getB("supportsBufferWithIOSurface") == 1);
	ok &= (getB("supports32BitFloatFiltering") == 1 && getB("supportsSIMDReduction") == 1 && getB("supportsSIMDShufflesAndBroadcast") == 1);
	ok &= (getB("supportsQuadShufflesAndBroadcast") == 1 && getB("supportsQuadGroup") == 1 && getB("supportsSIMDGroup") == 1);
	ok &= (getB("supportsSIMDShuffleAndFill") == 1); /* enabled in GPU-55 Stage 2a (G2.2) */
	/* supportsProgrammableBlending stays at _MTLDevice Apple2 baseline (1 for framebuffer fetch) without raising maxFramebufferStorageBits (GPU-52) */
	ok &= (getB("supportsProgrammableBlending") == 1);
	ok &= (getB("supportsArrayOfTextures") == 1 && getB("supportsWritableArrayOfTextures") == 1);
	ok &= (getB("supportsReadWriteTextureArguments") == 1 && getB("supportsReadWriteTextureArgumentsTier2") == 1);
	ok &= (getU("readWriteTextureSupport") == MTLReadWriteTextureTier2);
	ok &= (getB("supportsMemorylessRenderTargets") == 1);
	ok &= (getU("linearTextureAlignmentBytes") == 64 && getU("deviceLinearTextureAlignmentBytes") == 64 &&
	       getU("deviceLinearReadOnlyTextureAlignmentBytes") == 64 && getU("iosurfaceTextureAlignmentBytes") == 64 &&
	       getU("iosurfaceReadOnlyTextureAlignmentBytes") == 64 && getU("linearTextureArrayAlignmentBytes") == 64 &&
	       getU("linearTextureArrayAlignmentSlice") == 4096 && getU("minBufferNoCopyAlignmentBytes") == 4096 &&
	       getU("minConstantBufferAlignmentBytes") == 64);

	/* newBufferWithIOSurface: round-trip through a compute kernel reading the IOSurface buffer */
	BOOL surfOk = NO;
	IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)@{
		(id)kIOSurfaceWidth: @64, (id)kIOSurfaceHeight: @16, (id)kIOSurfaceBytesPerElement: @4,
		(id)kIOSurfaceBytesPerRow: @256, (id)kIOSurfaceAllocSize: @4096,
	});
	if (surface) {
		IOSurfaceLock(surface, 0, NULL);
		uint32_t *p = (uint32_t *)IOSurfaceGetBaseAddress(surface);
		for (uint32_t i = 0; i < 64; i++) p[i] = 0x11220000u + i;
		IOSurfaceUnlock(surface, 0, NULL);
		SEL newSurfBuf = sel_registerName("newBufferWithIOSurface:");
		id<MTLBuffer> sb = [dev respondsToSelector:newSurfBuf]
			? ((id<MTLBuffer> (*)(id, SEL, IOSurfaceRef))objc_msgSend)(dev, newSurfBuf, surface)
			: nil;
		id<MTLBuffer> out = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
		NSError *ce = nil;
		id<MTLComputePipelineState> cp = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"kcopy"] error:&ce];
		if (sb && out && cp) {
			id<MTLCommandBuffer> cb = [queue commandBuffer];
			id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
			[enc setComputePipelineState:cp];
			[enc setBuffer:sb offset:0 atIndex:0];
			[enc setBuffer:out offset:0 atIndex:1];
			[enc dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
			[enc endEncoding];
			NSString *err = finish(cb);
			const uint32_t *g = (const uint32_t *)out.contents;
			surfOk = !err && g[0] == (0x11220000u ^ 0x5a5a5a5au) && g[63] == (0x1122003fu ^ 0x5a5a5a5au);
		}
		CFRelease(surface);
	}
	ok &= surfOk;
	result("gpu53caps", ok, @"cores=%lu bc=%d msarr=%d iosurfBuf=%d(rt=%d) align=%lu/%lu progBlend=%d simdFill=%d",
	       (unsigned long)getU("gpuCoreCount"), getB("supportsBCTextureCompression"), getB("supportsTexture2DMultisampleArray"),
	       getB("supportsBufferWithIOSurface"), surfOk, (unsigned long)getU("iosurfaceTextureAlignmentBytes"),
	       (unsigned long)getU("deviceLinearReadOnlyTextureAlignmentBytes"), getB("supportsProgrammableBlending"),
	       getB("supportsSIMDShuffleAndFill"));
}

/* (GPU-53) BC1-BC7 hardware sampling verification on Adreno 620 silicon (all 14 formats). */
static void t_bc(void)
{
	id<MTLRenderPipelineState> ps = pipeline(@"vquad", @"ftexc", MTLPixelFormatInvalid, nil);
	id<MTLRenderPipelineState> psSnorm = pipeline(@"vquad", @"ftexs", MTLPixelFormatInvalid, nil);

	uint32_t (^sampleOne)(MTLPixelFormat, const uint8_t *, NSUInteger, BOOL, NSString **) =
	    ^uint32_t(MTLPixelFormat fmt, const uint8_t *blk, NSUInteger blkBytes, BOOL snorm, NSString **errOut) {
		id<MTLTexture> src = texture(fmt, 4, 4, MTLTextureUsageShaderRead, nil);
		if (!src) { *errOut = @"no src"; return 0; }
		[src replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 withBytes:blk bytesPerRow:blkBytes];
		id<MTLTexture> t = target();
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass(t, nil)];
		[e setFragmentTexture:src atIndex:0];
		draw(e, snorm ? psSnorm : ps, kFull);
		[e endEncoding];
		*errOut = finish(cb);
		return pixel(t, 20, 20, 0);
	};
	BOOL (^near)(uint32_t, uint8_t, uint8_t, uint8_t, uint8_t, int) =
	    ^BOOL(uint32_t got, uint8_t wr, uint8_t wg, uint8_t wb, uint8_t wa, int tol) {
		int r = got & 0xff, g = (got >> 8) & 0xff, b = (got >> 16) & 0xff, a = (got >> 24) & 0xff;
		return abs(r - wr) <= tol && abs(g - wg) <= tol && abs(b - wb) <= tol && abs(a - wa) <= tol;
	};

	/* BC1 mid-gray c0=0x8410 (~132,130,132 linear; ~59,57,59 sRGB) + pure red c0=0xF800 */
	const uint8_t bc1Red[8] = { 0x00, 0xf8, 0x00, 0x00, 0, 0, 0, 0 };
	const uint8_t bc1Gray[8] = { 0x10, 0x84, 0x00, 0x00, 0, 0, 0, 0 };
	/* BC2: 4-bit alpha = 0x8 (136/255), green c0=0x07E0 */
	const uint8_t bc2Grn[16] = { 0x88,0x88,0x88,0x88,0x88,0x88,0x88,0x88, 0xe0,0x07,0x00,0x00, 0,0,0,0 };
	const uint8_t bc2Gray[16] = { 0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff, 0x10,0x84,0x00,0x00, 0,0,0,0 };
	/* BC3: interpolated alpha a0=128, a1=0, idx=0 -> alpha=128, blue c0=0x001F */
	const uint8_t bc3Blu[16] = { 0x80,0x00,0,0,0,0,0,0, 0x1f,0x00,0x00,0x00, 0,0,0,0 };
	const uint8_t bc3Gray[16] = { 0xff,0x00,0,0,0,0,0,0, 0x10,0x84,0x00,0x00, 0,0,0,0 };
	/* BC4: R=200 (unorm), R=-64 (snorm -> 0.5 + 0.5*(-64/127) ~= 0.248 -> 63) */
	const uint8_t bc4U[8] = { 200, 0, 0, 0, 0, 0, 0, 0 };
	const uint8_t bc4S[8] = { (uint8_t)(int8_t)-64, 0, 0, 0, 0, 0, 0, 0 };
	/* BC5: R=200, G=100 (unorm); R=+64, G=-64 (snorm -> R~=192, G~=63) */
	const uint8_t bc5U[16] = { 200,0,0,0,0,0,0,0, 100,0,0,0,0,0,0,0 };
	const uint8_t bc5S[16] = { 64,0,0,0,0,0,0,0, (uint8_t)(int8_t)-64,0,0,0,0,0,0,0 };
	/* BC6H Mode 3 (bits[4:0]=0x03): rw=10-bit @5, gw=10-bit @15, bw=10-bit @25, all indices=0.
	 * Unsigned: ((x<<6)+32)*31>>6 -> half: rw=0x1e0 -> 0x3a2f (0.7729 -> 197), gw=0x180 -> 0x2e8f (0.1025 -> 26), bw=0 -> 0.
	 * Signed:   ((x<<6)+32)*31>>5 -> half: rw=0x0f0 -> 0x3a3f (0.7808 -> 199), gw=0x0d0 -> 0x327f (0.2030 -> 52), bw=0 -> 0. */
	uint64_t bc6ULo = 0x03ull | (0x1e0ull << 5) | (0x180ull << 15) | (0x000ull << 25);
	uint8_t bc6UBlk[16] = { 0 };
	memcpy(bc6UBlk, &bc6ULo, 8);
	uint64_t bc6SLo = 0x03ull | (0x0f0ull << 5) | (0x0d0ull << 15) | (0x000ull << 25);
	uint8_t bc6SBlk[16] = { 0 };
	memcpy(bc6SBlk, &bc6SLo, 8);
	/* BC7 Mode 6 (bits[6:0]=0x40): R0=0x7f(7), G0=0x40(21), B0=0x00(35), A0=0x7f(49), P0=1(63), indices=0 -> (255, 129, 1, 255) linear, (255, 56, 0, 255) sRGB */
	uint64_t bc7Lo = 0x40ull | (0x7full << 7) | (0x40ull << 21) | (0x00ull << 35) | (0x7full << 49) | (1ull << 63);
	uint8_t bc7Blk[16] = { 0 };
	memcpy(bc7Blk, &bc7Lo, 8);

	struct { const char *n; MTLPixelFormat f; const uint8_t *b; NSUInteger sz; BOOL sn; uint8_t r, g, b2, a; int tol; } cases[] = {
		{ "BC1",      (MTLPixelFormat)130, bc1Red,  8,  NO, 255, 0,   0,   255, 2 },
		{ "BC1_sRGB", (MTLPixelFormat)131, bc1Gray, 8,  NO, 59,  57,  59,  255, 4 },
		{ "BC2",      (MTLPixelFormat)132, bc2Grn,  16, NO, 0,   255, 0,   136, 4 },
		{ "BC2_sRGB", (MTLPixelFormat)133, bc2Gray, 16, NO, 59,  57,  59,  255, 4 },
		{ "BC3",      (MTLPixelFormat)134, bc3Blu,  16, NO, 0,   0,   255, 128, 4 },
		{ "BC3_sRGB", (MTLPixelFormat)135, bc3Gray, 16, NO, 59,  57,  59,  255, 4 },
		{ "BC4_U",    (MTLPixelFormat)140, bc4U,    8,  NO, 200, 0,   0,   255, 2 },
		{ "BC4_S",    (MTLPixelFormat)141, bc4S,    8,  YES,63,  128, 0,   255, 4 },
		{ "BC5_U",    (MTLPixelFormat)142, bc5U,    16, NO, 200, 100, 0,   255, 2 },
		{ "BC5_S",    (MTLPixelFormat)143, bc5S,    16, YES,192, 63,  0,   255, 4 },
		{ "BC6H_UF",  (MTLPixelFormat)151, bc6UBlk, 16, NO, 197, 26,  0,   255, 4 },
		{ "BC6H_SF",  (MTLPixelFormat)150, bc6SBlk, 16, NO, 199, 52,  0,   255, 4 },
		{ "BC7",      (MTLPixelFormat)152, bc7Blk,  16, NO, 255, 129, 1,   255, 2 },
		{ "BC7_sRGB", (MTLPixelFormat)153, bc7Blk,  16, NO, 255, 56,  0,   255, 4 },
	};
	int bad = 0;
	NSMutableString *msg = [NSMutableString string];
	for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		NSString *err = nil;
		uint32_t g = sampleOne(cases[i].f, cases[i].b, cases[i].sz, cases[i].sn, &err);
		BOOL ok = !err && near(g, cases[i].r, cases[i].g, cases[i].b2, cases[i].a, cases[i].tol);
		if (!ok) {
			bad++;
			[msg appendFormat:@"%s=%08x(want %02x%02x%02x%02x,%@) ", cases[i].n, g, cases[i].a, cases[i].b2, cases[i].g, cases[i].r, err ?: @"ok"];
		}
	}
	result("bc1-7", bad == 0, @"14 formats, %d bad %@", bad, msg);
}

/* (GPU-53) RGB9E5Float, RGB10A2Uint, R8Unorm_sRGB, RG8Unorm_sRGB, ABGR4Unorm, A1BGR5Unorm on Adreno 620. */
static void t_newfmts(void)
{
	id<MTLRenderPipelineState> psSample = pipeline(@"vquad", @"ftexc", MTLPixelFormatInvalid, nil);
	BOOL ok = YES;
	NSMutableString *msg = [NSMutableString string];

	/* 1. RGB9E5Float (93): exp=15, R=511 (~1.0), G=256 (0.5), B=128 (0.25) */
	{
		id<MTLTexture> src = texture(MTLPixelFormatRGB9E5Float, 8, 8, MTLTextureUsageShaderRead, nil);
		uint32_t px[64];
		uint32_t v = (15u << 27) | (128u << 18) | (256u << 9) | 511u;
		for (int i = 0; i < 64; i++) px[i] = v;
		[src replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 withBytes:px bytesPerRow:32];
		id<MTLTexture> t = target();
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass(t, nil)];
		[e setFragmentTexture:src atIndex:0];
		draw(e, psSample, kFull);
		[e endEncoding];
		NSString *err = finish(cb);
		uint32_t g = pixel(t, 20, 20, 0);
		BOOL p = !err && abs((int)(g & 0xff) - 255) <= 2 && abs((int)((g >> 8) & 0xff) - 128) <= 2 && abs((int)((g >> 16) & 0xff) - 64) <= 2;
		ok &= p;
		[msg appendFormat:@"e5=%08x(%d) ", g, p];
	}

	/* 2. RGB10A2Uint (91): render uint4(1000,500,250,3) then read back via texture2d<uint> */
	{
		id<MTLTexture> rt = texture(MTLPixelFormatRGB10A2Uint, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, nil);
		id<MTLRenderPipelineState> pw = pipeline(@"vquad", @"fu10", MTLPixelFormatInvalid, ^(MTLRenderPipelineDescriptor *d) {
			d.colorAttachments[0].pixelFormat = MTLPixelFormatRGB10A2Uint;
		});
		id<MTLRenderPipelineState> pr = pipeline(@"vquad", @"fu10r", MTLPixelFormatInvalid, nil);
		id<MTLTexture> t = target();
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:pass(rt, nil)];
		draw(e1, pw, kFull);
		[e1 endEncoding];
		id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:pass(t, nil)];
		[e2 setFragmentTexture:rt atIndex:0];
		draw(e2, pr, kFull);
		[e2 endEncoding];
		NSString *err = finish(cb);
		uint32_t g = pixel(t, 20, 20, 0);
		/* 1000/1023=249, 500/1023=125, 250/1023=62, 3/3=255 */
		BOOL p = !err && abs((int)(g & 0xff) - 249) <= 2 && abs((int)((g >> 8) & 0xff) - 125) <= 2 &&
		         abs((int)((g >> 16) & 0xff) - 62) <= 2 && abs((int)((g >> 24) & 0xff) - 255) <= 2;
		ok &= p;
		[msg appendFormat:@"u10=%08x(%d) ", g, p];
	}

	/* 3. R8Unorm_sRGB (11) & RG8Unorm_sRGB (31): upload sRGB 188 (~0.50 linear), sample into linear RGBA8 */
	{
		id<MTLTexture> r8 = texture(MTLPixelFormatR8Unorm_sRGB, 8, 8, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget, nil);
		id<MTLTexture> rg8 = texture(MTLPixelFormatRG8Unorm_sRGB, 8, 8, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget, nil);
		uint8_t b1[64], b2[128];
		memset(b1, 188, sizeof(b1));
		for (int i = 0; i < 64; i++) { b2[2 * i] = 188; b2[2 * i + 1] = 128; }
		[r8 replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 withBytes:b1 bytesPerRow:8];
		[rg8 replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 withBytes:b2 bytesPerRow:16];
		id<MTLTexture> t1 = target(), t2 = target();
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:pass(t1, nil)];
		[e1 setFragmentTexture:r8 atIndex:0]; draw(e1, psSample, kFull); [e1 endEncoding];
		id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:pass(t2, nil)];
		[e2 setFragmentTexture:rg8 atIndex:0]; draw(e2, psSample, kFull); [e2 endEncoding];
		NSString *err = finish(cb);
		uint32_t g1 = pixel(t1, 20, 20, 0), g2 = pixel(t2, 20, 20, 0);
		/* sRGB 188 -> linear 128; sRGB 128 -> linear 55 */
		BOOL p = !err && abs((int)(g1 & 0xff) - 128) <= 3 && abs((int)(g2 & 0xff) - 128) <= 3 && abs((int)((g2 >> 8) & 0xff) - 55) <= 3;
		ok &= p;
		[msg appendFormat:@"r8s=%08x rg8s=%08x(%d) ", g1, g2, p];
	}

	/* 4. ABGR4Unorm (42) & A1BGR5Unorm (41): render float4(1.0, 0.5, 0.0, 1.0) into each, read raw 16-bit AND sample back */
	{
		MTLPixelFormat fmts[2] = { MTLPixelFormatABGR4Unorm, MTLPixelFormatA1BGR5Unorm };
		const char *names[2] = { "abgr4", "a1bgr5" };
		for (int k = 0; k < 2; k++) {
			MTLPixelFormat fmt = fmts[k];
			id<MTLTexture> rt = texture(fmt, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, nil);
			id<MTLRenderPipelineState> pw = pipeline(@"vquad", @"flat", MTLPixelFormatInvalid, ^(MTLRenderPipelineDescriptor *d) {
				d.colorAttachments[0].pixelFormat = fmt;
			});
			id<MTLTexture> t = target();
			struct U u = kFull;
			u.color[0] = 1.0f; u.color[1] = 0.5f; u.color[2] = 0.0f; u.color[3] = 1.0f;
			id<MTLCommandBuffer> cb = [queue commandBuffer];
			id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:pass(rt, nil)];
			draw(e1, pw, u); [e1 endEncoding];
			id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:pass(t, nil)];
			[e2 setFragmentTexture:rt atIndex:0]; draw(e2, psSample, kFull); [e2 endEncoding];
			NSString *err = finish(cb);
			uint32_t g = pixel(t, 20, 20, 0);
			uint16_t raw = 0;
			[rt getBytes:&raw bytesPerRow:128 fromRegion:MTLRegionMake2D(20, 20, 1, 1) mipmapLevel:0];
			/* ABGR4: A[3:0]=f, B[7:4]=0, G[11:8]=7..8, R[15:12]=f -> ~0xf80f; A1BGR5: A[0]=1, B[5:1]=0, G[10:6]=15..16, R[15:11]=31 -> ~0xfbe1/0xfc01 */
			BOOL p = !err && abs((int)(g & 0xff) - 255) <= 10 && abs((int)((g >> 8) & 0xff) - 128) <= 12 &&
			         (int)((g >> 16) & 0xff) <= 10 && abs((int)((g >> 24) & 0xff) - 255) <= 10;
			ok &= p;
			[msg appendFormat:@"%s=%08x(raw=%04x,%d) ", names[k], g, raw, p];
		}
	}
	result("newfmts", ok, @"%@", msg);
}

/* (GPU-53) MTLTextureTypeTextureBuffer read + write + get_width on Adreno 620. */
static void t_texbuf(void)
{
	const NSUInteger N = 256;
	id<MTLBuffer> bSrc = [dev newBufferWithLength:N * 16 options:MTLResourceStorageModeShared];
	id<MTLBuffer> bDst = [dev newBufferWithLength:N * 16 options:MTLResourceStorageModeShared];
	id<MTLBuffer> bMeta = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
	float *in = (float *)bSrc.contents;
	for (NSUInteger i = 0; i < N; i++) {
		in[4 * i + 0] = (float)i;
		in[4 * i + 1] = (float)i * 2.0f;
		in[4 * i + 2] = 0.5f;
		in[4 * i + 3] = 1.0f;
	}
	MTLTextureDescriptor *td = [MTLTextureDescriptor new];
	td.textureType = MTLTextureTypeTextureBuffer;
	td.pixelFormat = MTLPixelFormatRGBA32Float;
	td.width = N;
	td.height = 1;
	td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
	id<MTLTexture> tSrc = [bSrc newTextureWithDescriptor:td offset:0 bytesPerRow:N * 16];
	id<MTLTexture> tDst = [bDst newTextureWithDescriptor:td offset:0 bytesPerRow:N * 16];
	NSError *ce = nil;
	id<MTLComputePipelineState> cp = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"ktexbuf"] error:&ce];
	BOOL ok = (tSrc != nil && tDst != nil && cp != nil);
	NSString *err = nil;
	if (ok) {
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
		[enc setComputePipelineState:cp];
		[enc setTexture:tSrc atIndex:0];
		[enc setTexture:tDst atIndex:1];
		[enc setBuffer:bMeta offset:0 atIndex:0];
		[enc dispatchThreads:MTLSizeMake(N, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
		[enc endEncoding];
		err = finish(cb);
		const float *out = (const float *)bDst.contents;
		uint32_t w = *(const uint32_t *)bMeta.contents;
		ok = !err && w == N && fabsf(out[0] - 1.0f) < 1e-3f && fabsf(out[4 * 17 + 0] - 18.0f) < 1e-3f &&
		     fabsf(out[4 * 17 + 1] - 36.0f) < 1e-3f && fabsf(out[4 * 255 + 3] - 5.0f) < 1e-3f;
		result("texbuf", ok, @"width=%u out[17]=(%.1f,%.1f,%.1f,%.1f) %@", w, out[4*17], out[4*17+1], out[4*17+2], out[4*17+3], err ?: @"ok");
	} else {
		result("texbuf", NO, @"create failed (tSrc=%d tDst=%d cp=%d err=%@)", tSrc != nil, tDst != nil, cp != nil, ce.localizedDescription);
	}
}

/* (GPU-53) MTLTextureType2DMultisampleArray: render into 3 slices (4x MSAA), sample via texture2d_ms_array.read. */
static void t_msarray(void)
{
	id<MTLTexture> msArr = texture(MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, ^(MTLTextureDescriptor *d) {
		d.textureType = MTLTextureType2DMultisampleArray;
		d.sampleCount = 4;
		d.arrayLength = 3;
		d.storageMode = MTLStorageModePrivate;
	});
	id<MTLRenderPipelineState> pw = pipeline(@"vquad", @"flat", MTLPixelFormatInvalid, ^(MTLRenderPipelineDescriptor *p) {
		p.rasterSampleCount = 4;
	});
	id<MTLRenderPipelineState> pr = pipeline(@"vquad", @"fmsarr", MTLPixelFormatInvalid, nil);
	BOOL ok = (msArr != nil && pw != nil && pr != nil);
	uint32_t got[3] = { 0, 0, 0 };
	NSString *err = nil;
	if (ok) {
		const float cols[3][4] = { {1, 0, 0, 1}, {0, 1, 0, 1}, {0, 0, 1, 1} };
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		for (uint32_t sl = 0; sl < 3; sl++) {
			MTLRenderPassDescriptor *rp = pass(msArr, nil);
			rp.colorAttachments[0].slice = sl;
			struct U u = kFull;
			memcpy(u.color, cols[sl], sizeof(u.color));
			id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
			draw(e, pw, u);
			[e endEncoding];
		}
		id<MTLTexture> out[3] = { target(), target(), target() };
		for (uint32_t sl = 0; sl < 3; sl++) {
			id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass(out[sl], nil)];
			[e setFragmentTexture:msArr atIndex:0];
			[e setFragmentBytes:&sl length:sizeof(sl) atIndex:0];
			draw(e, pr, kFull);
			[e endEncoding];
		}
		err = finish(cb);
		for (uint32_t sl = 0; sl < 3; sl++) got[sl] = pixel(out[sl], 20, 20, 0);
		ok = !err && got[0] == 0xff0000ff && got[1] == 0xff00ff00 && got[2] == 0xffff0000;
	}
	result("msarray", ok, @"s0=%08x s1=%08x s2=%08x %@", got[0], got[1], got[2], err ?: @"ok");
}

/* (GPU-53) Fragment MSAA / PrimID / Stencil-ref wiring: [[primitive_id]], [[sample_id]] + get_sample_position +
 * get_num_samples (1x/2x/4x), [[sample_mask]] out & in, centroid/sample barycentrics, [[stencil]] output. */
static void t_msaa_frag(void)
{
	BOOL ok = YES;
	NSMutableString *msg = [NSMutableString string];

	/* 1. [[primitive_id]]: 2 triangles (left=prim 0 red, right=prim 1 green) */
	{
		id<MTLTexture> t = target();
		id<MTLRenderPipelineState> p = pipeline(@"v2tri", @"fprimid", MTLPixelFormatInvalid, nil);
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass(t, nil)];
		[e setRenderPipelineState:p];
		[e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
		[e endEncoding];
		NSString *err = finish(cb);
		uint32_t p0 = pixel(t, 10, 50, 0), p1 = pixel(t, 50, 50, 0);
		BOOL good = !err && p0 == 0xff0000ff && p1 == 0xff00ff00;
		ok &= good;
		[msg appendFormat:@"primid=(%08x,%08x,%d) ", p0, p1, good];
	}

	/* 2. [[sample_id]] + get_sample_position + get_num_samples across 1x, 2x, 4x passes */
	{
		NSUInteger counts[3] = { 1, 2, 4 };
		for (int ci = 0; ci < 3; ci++) {
			NSUInteger n = counts[ci];
			id<MTLTexture> rt = (n == 1) ? target() : texture(MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget, ^(MTLTextureDescriptor *d) {
				d.textureType = MTLTextureType2DMultisample;
				d.sampleCount = n;
				d.storageMode = MTLStorageModePrivate;
			});
			id<MTLTexture> res = (n > 1) ? target() : nil;
			id<MTLBuffer> buf = [dev newBufferWithLength:4 * 16 options:MTLResourceStorageModeShared];
			memset(buf.contents, 0, 64);
			id<MTLRenderPipelineState> p = pipeline(@"vquad", @"fsampinfo", MTLPixelFormatInvalid, ^(MTLRenderPipelineDescriptor *d) {
				d.rasterSampleCount = n;
			});
			MTLRenderPassDescriptor *rp = pass(rt, nil);
			if (n > 1) {
				rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
				rp.colorAttachments[0].resolveTexture = res;
			}
			id<MTLCommandBuffer> cb = [queue commandBuffer];
			id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
			[e setFragmentBuffer:buf offset:0 atIndex:0];
			draw(e, p, kFull);
			[e endEncoding];
			NSString *err = finish(cb);
			const float *f = (const float *)buf.contents;
			BOOL good = !err && p != nil;
			for (NSUInteger s = 0; s < n; s++) {
				good &= (fabsf(f[4 * s + 2] - (float)n) < 0.01f) && (fabsf(f[4 * s + 3] - (float)s) < 0.01f);
				good &= (f[4 * s + 0] >= 0.0f && f[4 * s + 0] <= 1.0f && f[4 * s + 1] >= 0.0f && f[4 * s + 1] <= 1.0f);
			}
			ok &= good;
			[msg appendFormat:@"ms%lux(n=%.0f p0=%.2f,%.2f ok=%d) ", (unsigned long)n, f[2], f[0], f[1], good];
		}
	}

	/* 3. [[sample_mask]] out (0x5 -> 2/4 samples -> ~128 gray) + [[sample_mask]] in (0xf -> R=255) */
	{
		id<MTLTexture> ms = samples(MTLPixelFormatRGBA8Unorm), res = target(), resIn = target();
		id<MTLRenderPipelineState> pOut = pipeline(@"vquad", @"fsmout", MTLPixelFormatInvalid, ^(MTLRenderPipelineDescriptor *d) { d.rasterSampleCount = 4; });
		id<MTLRenderPipelineState> pIn = pipeline(@"vquad", @"fsmin", MTLPixelFormatInvalid, ^(MTLRenderPipelineDescriptor *d) { d.rasterSampleCount = 4; });
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		MTLRenderPassDescriptor *rp1 = pass(ms, nil);
		rp1.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
		rp1.colorAttachments[0].resolveTexture = res;
		id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
		draw(e1, pOut, kFull); [e1 endEncoding];
		MTLRenderPassDescriptor *rp2 = pass(ms, nil);
		rp2.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
		rp2.colorAttachments[0].resolveTexture = resIn;
		id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
		draw(e2, pIn, kFull); [e2 endEncoding];
		NSString *err = finish(cb);
		uint32_t gOut = pixel(res, 16, 48, 0), gIn = pixel(resIn, 16, 48, 0), gDiag = pixel(resIn, 32, 32, 0);
		BOOL good = !err && abs((int)(gOut & 0xff) - 128) <= 8 && (gIn & 0xff) >= 250 && abs((int)(gDiag & 0xff) - 128) <= 8;
		ok &= good;
		[msg appendFormat:@"smask=(%08x,%08x,diag=%08x,%d) ", gOut, gIn, gDiag, good];
	}

	/* 4. [[centroid_perspective]] + [[sample_perspective]] barycentrics in 4x MSAA */
	{
		id<MTLTexture> ms = samples(MTLPixelFormatRGBA8Unorm), res = target();
		id<MTLRenderPipelineState> p = pipeline(@"vms", @"fmsbary", MTLPixelFormatInvalid, ^(MTLRenderPipelineDescriptor *d) { d.rasterSampleCount = 4; });
		MTLRenderPassDescriptor *rp = pass(ms, nil);
		rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
		rp.colorAttachments[0].resolveTexture = res;
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
		[e setRenderPipelineState:p];
		[e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
		[e endEncoding];
		NSString *err = finish(cb);
		uint32_t g = pixel(res, 32, 32, 0);
		BOOL good = !err && abs((int)(g & 0xff) - 128) <= 8 && abs((int)((g >> 8) & 0xff) - 128) <= 8;
		ok &= good;
		[msg appendFormat:@"bary=%08x(%d) ", g, good];
	}

	/* 5. [[stencil]] output from fragment shader: left writes 0x5a, right writes 0x22; pass 2 tests Equal(0x5a) -> left green, right black */
	{
		id<MTLTexture> st = texture(MTLPixelFormatStencil8, 64, 64, MTLTextureUsageRenderTarget, nil);
		id<MTLTexture> t1 = target(), t2 = target();
		id<MTLRenderPipelineState> pw = pipeline(@"vquad", @"fstencilw", MTLPixelFormatInvalid, ^(MTLRenderPipelineDescriptor *d) {
			d.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
		});
		id<MTLRenderPipelineState> pt = pipeline(@"vquad", @"flat", MTLPixelFormatInvalid, ^(MTLRenderPipelineDescriptor *d) {
			d.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
		});
		MTLDepthStencilDescriptor *ds1 = [MTLDepthStencilDescriptor new];
		ds1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
		ds1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
		ds1.backFaceStencil = ds1.frontFaceStencil;
		id<MTLDepthStencilState> sWrite = [dev newDepthStencilStateWithDescriptor:ds1];

		MTLDepthStencilDescriptor *ds2 = [MTLDepthStencilDescriptor new];
		ds2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
		ds2.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationKeep;
		ds2.backFaceStencil = ds2.frontFaceStencil;
		id<MTLDepthStencilState> sTest = [dev newDepthStencilStateWithDescriptor:ds2];

		id<MTLCommandBuffer> cb = [queue commandBuffer];
		MTLRenderPassDescriptor *rp1 = pass(t1, nil);
		rp1.stencilAttachment.texture = st;
		rp1.stencilAttachment.loadAction = MTLLoadActionClear;
		rp1.stencilAttachment.clearStencil = 0;
		rp1.stencilAttachment.storeAction = MTLStoreActionStore;
		id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
		[e1 setDepthStencilState:sWrite];
		[e1 setStencilReferenceValue:0x11]; /* shader [[stencil]] must override this! */
		draw(e1, pw, kFull);
		[e1 endEncoding];

		MTLRenderPassDescriptor *rp2 = pass(t2, nil);
		rp2.stencilAttachment.texture = st;
		rp2.stencilAttachment.loadAction = MTLLoadActionLoad;
		rp2.stencilAttachment.storeAction = MTLStoreActionDontCare;
		struct U u = kFull;
		u.color[0] = 0; u.color[1] = 1; u.color[2] = 0; u.color[3] = 1;
		id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
		[e2 setDepthStencilState:sTest];
		[e2 setStencilReferenceValue:0x5a];
		draw(e2, pt, u);
		[e2 endEncoding];
		NSString *err = finish(cb);
		uint32_t left = pixel(t2, 10, 32, 0), right = pixel(t2, 50, 32, 0);
		BOOL good = !err && left == 0xff00ff00 && right == 0xff000000;
		ok &= good;
		[msg appendFormat:@"stref=(%08x,%08x,%d)", left, right, good];
	}

	result("msaa_frag", ok, @"%@", msg);
}

/* ============================================================================================================
 * (GPU-55) Permanent on-device hardware verification cases for Stages 1-4 (G1.2..G5.1, G3.7 tessellation).
 * ============================================================================================================ */

static id<MTLLibrary> gpu55Library(NSString *src, MTLLanguageVersion ver, NSError **errOut)
{
	MTLCompileOptions *opts = nil;
	if (ver != 0) {
		opts = [MTLCompileOptions new];
		opts.languageVersion = ver;
	}
	return [dev newLibraryWithSource:src options:opts error:errOut];
}

/* 1. (GPU-55 Stage 1a / G1.2) MTLVisibleFunctionTable + MTLLinkedFunctions compute dispatch. */
static void t_gpu55_vft(void)
{
	static NSString *const src =
		@"#include <metal_stdlib>\n"
		"using namespace metal;\n"
		"[[visible]] uint vft_add(uint x) { return x + 100u; }\n"
		"[[visible]] uint vft_mul(uint x) { return x * 3u + 7u; }\n"
		"kernel void vft_dispatch(const device uint *in [[buffer(0)]],\n"
		"                         device uint *out [[buffer(1)]],\n"
		"                         visible_function_table<uint(uint)> tbl [[buffer(2)]],\n"
		"                         uint tid [[thread_position_in_grid]]) {\n"
		"    out[tid] = tbl[tid & 1u](in[tid]);\n"
		"}\n";
	NSError *e = nil;
	id<MTLLibrary> l = gpu55Library(src, MTLLanguageVersion2_4, &e);
	id<MTLFunction> fnK = l ? [l newFunctionWithName:@"vft_dispatch"] : nil;
	id<MTLFunction> fn0 = l ? [l newFunctionWithName:@"vft_add"] : nil;
	id<MTLFunction> fn1 = l ? [l newFunctionWithName:@"vft_mul"] : nil;
	if (!fnK || !fn0 || !fn1) {
		result("gpu55_vft", NO, @"compile failed: %@", e.localizedDescription);
		return;
	}
	MTLLinkedFunctions *lf = [MTLLinkedFunctions linkedFunctions];
	lf.functions = @[ fn0, fn1 ];
	MTLComputePipelineDescriptor *cpd = [MTLComputePipelineDescriptor new];
	cpd.computeFunction = fnK;
	cpd.linkedFunctions = lf;
	id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithDescriptor:cpd options:0 reflection:nil error:&e];
	if (!cps) {
		result("gpu55_vft", NO, @"pso failed: %@", e.localizedDescription);
		return;
	}
	MTLVisibleFunctionTableDescriptor *vtd = [MTLVisibleFunctionTableDescriptor visibleFunctionTableDescriptor];
	vtd.functionCount = 2;
	id<MTLVisibleFunctionTable> vft = [cps newVisibleFunctionTableWithDescriptor:vtd];
	id<MTLFunctionHandle> h0 = [cps functionHandleWithFunction:fn0];
	id<MTLFunctionHandle> h1 = [cps functionHandleWithFunction:fn1];
	if (!vft || !h0 || !h1) {
		result("gpu55_vft", NO, @"vft=%d h0=%d h1=%d", vft != nil, h0 != nil, h1 != nil);
		return;
	}
	[vft setFunction:h0 atIndex:0];
	[vft setFunction:h1 atIndex:1];

	enum { N = 64 };
	id<MTLBuffer> bIn = [dev newBufferWithLength:N * 4 options:MTLResourceStorageModeShared];
	id<MTLBuffer> bOut = [dev newBufferWithLength:N * 4 options:MTLResourceStorageModeShared];
	uint32_t *inP = (uint32_t *)bIn.contents;
	for (uint32_t i = 0; i < N; i++) inP[i] = i + 1u;
	memset(bOut.contents, 0, N * 4);

	id<MTLCommandBuffer> cb = [queue commandBuffer];
	id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
	[ce setComputePipelineState:cps];
	[ce setBuffer:bIn offset:0 atIndex:0];
	[ce setBuffer:bOut offset:0 atIndex:1];
	[ce setVisibleFunctionTable:vft atBufferIndex:2];
	[ce dispatchThreads:MTLSizeMake(N, 1, 1) threadsPerThreadgroup:MTLSizeMake(N, 1, 1)];
	[ce endEncoding];
	NSString *err = finish(cb);

	const uint32_t *outP = (const uint32_t *)bOut.contents;
	unsigned bad = 0;
	for (uint32_t i = 0; i < N; i++) {
		uint32_t want = (i & 1u) ? ((i + 1u) * 3u + 7u) : ((i + 1u) + 100u);
		bad += (outP[i] != want);
	}
	result("gpu55_vft", !err && bad == 0, @"%u/%u wrong (out[0]=%u out[1]=%u), %@", bad, (unsigned)N, outP[0], outP[1], err ?: @"ok");
}

/* 2. (GPU-55 Stage 2a / G1.6 + G1.9) MTLBinaryArchive serialize/reload + MTLResidencySet lifecycle. */
static void t_gpu55_archive_residency(void)
{
	static NSString *const src =
		@"#include <metal_stdlib>\n"
		"using namespace metal;\n"
		"kernel void k_arch_res(const device uint *in [[buffer(0)]], device uint *out [[buffer(1)]], uint i [[thread_position_in_grid]]) {\n"
		"    out[i] = in[i] * 5u + 13u;\n"
		"}\n";
	NSError *e = nil;
	id<MTLLibrary> l = gpu55Library(src, 0, &e);
	id<MTLFunction> fn = l ? [l newFunctionWithName:@"k_arch_res"] : nil;
	if (!fn) {
		result("gpu55_archive_residency", NO, @"compile failed: %@", e.localizedDescription);
		return;
	}

	NSString *path = [NSString stringWithFormat:@"/tmp/hm3dtest_gpu55_arch_%d.mtlarc", (int)getpid()];
	NSURL *url = [NSURL fileURLWithPath:path];
	[[NSFileManager defaultManager] removeItemAtURL:url error:nil];

	BOOL ok = YES;
	NSMutableString *msg = [NSMutableString string];
	@try {
		MTLBinaryArchiveDescriptor *ad = [MTLBinaryArchiveDescriptor new];
		id<MTLBinaryArchive> arch = [dev newBinaryArchiveWithDescriptor:ad error:&e];
		MTLComputePipelineDescriptor *cpd = [MTLComputePipelineDescriptor new];
		cpd.computeFunction = fn;
		BOOL added = arch && [arch addComputePipelineFunctionsWithDescriptor:cpd error:&e];
		BOOL saved = added && [arch serializeToURL:url error:&e];
		MTLBinaryArchiveDescriptor *ad2 = [MTLBinaryArchiveDescriptor new];
		ad2.url = url;
		id<MTLBinaryArchive> arch2 = saved ? [dev newBinaryArchiveWithDescriptor:ad2 error:&e] : nil;
		if (arch2) cpd.binaryArchives = @[ arch2 ];
		id<MTLComputePipelineState> cps = arch2 ? [dev newComputePipelineStateWithDescriptor:cpd options:0 reflection:nil error:&e] : nil;
		BOOL archOk = (arch != nil && added && saved && arch2 != nil && cps != nil);
		ok &= archOk;
		[msg appendFormat:@"arch(add=%d save=%d reload=%d pso=%d %@) ", added, saved, arch2 != nil, cps != nil, e.localizedDescription ?: @"ok"];

		enum { N = 64 };
		id<MTLBuffer> bIn = [dev newBufferWithLength:N * 4 options:MTLResourceStorageModeShared];
		id<MTLBuffer> bOut = [dev newBufferWithLength:N * 4 options:MTLResourceStorageModeShared];
		uint32_t *inP = (uint32_t *)bIn.contents;
		for (uint32_t i = 0; i < N; i++) inP[i] = i + 3u;
		memset(bOut.contents, 0, N * 4);

		MTLResidencySetDescriptor *rsd = [MTLResidencySetDescriptor new];
		rsd.initialCapacity = 4;
		rsd.label = @"hm3dtest_rs";
		NSError *re = nil;
		id<MTLResidencySet> rs = [dev newResidencySetWithDescriptor:rsd error:&re];
		BOOL rsOk = (rs != nil);
		NSUInteger allocCount = 0;
		uint64_t allocSize = 0;
		if (rs) {
			[rs addAllocation:bIn];
			[rs addAllocation:bOut];
			[rs commit];
			allocCount = [rs allocationCount];
			allocSize = [rs allocatedSize];
			rsOk &= (allocCount == 2 && [rs containsAllocation:bIn] && [rs containsAllocation:bOut] && allocSize >= (uint64_t)(N * 8));
			[rs requestResidency];
		}

		NSString *cbErr = nil;
		unsigned bad = N;
		if (cps && rs) {
			if ([queue respondsToSelector:@selector(addResidencySet:)]) [queue addResidencySet:rs];
			id<MTLCommandBuffer> cb = [queue commandBuffer];
			if ([cb respondsToSelector:@selector(useResidencySet:)]) [cb useResidencySet:rs];
			id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
			SEL useRsSel = sel_registerName("useResidencySet:");
			if ([ce respondsToSelector:useRsSel]) ((void (*)(id, SEL, id))objc_msgSend)(ce, useRsSel, rs);
			[ce setComputePipelineState:cps];
			[ce setBuffer:bIn offset:0 atIndex:0];
			[ce setBuffer:bOut offset:0 atIndex:1];
			[ce dispatchThreads:MTLSizeMake(N, 1, 1) threadsPerThreadgroup:MTLSizeMake(N, 1, 1)];
			[ce endEncoding];
			cbErr = finish(cb);
			if ([queue respondsToSelector:@selector(removeResidencySet:)]) [queue removeResidencySet:rs];
			[rs endResidency];

			const uint32_t *outP = (const uint32_t *)bOut.contents;
			bad = 0;
			for (uint32_t i = 0; i < N; i++) bad += (outP[i] != (i + 3u) * 5u + 13u);
		}
		ok &= rsOk && !cbErr && bad == 0;
		[msg appendFormat:@"rs(cnt=%lu sz=%llu ok=%d) bad=%u %@", (unsigned long)allocCount, (unsigned long long)allocSize, rsOk, bad, cbErr ?: @"ok"];
	} @finally {
		[[NSFileManager defaultManager] removeItemAtURL:url error:nil];
	}
	result("gpu55_archive_residency", ok, @"%@", msg);
}

/* 3. (GPU-55 Stage 2a / G2.2 + G2.3 + G2.4) simd_shuffle_rotate_down, R32Uint texture atomic_fetch_max,
 *    FP32 atomic<float> CAS add, and two dynamic threadgroup memory bindings (index 0 and index 1). */
static void t_gpu55_atomics_tg(void)
{
	static NSString *const src =
		@"#include <metal_stdlib>\n"
		"using namespace metal;\n"
		"kernel void k_atomics_tg(texture2d<uint, access::read_write> uimg [[texture(0)]],\n"
		"                         device atomic<float> *facc [[buffer(0)]],\n"
		"                         device uint *outRot [[buffer(1)]],\n"
		"                         device uint *outTg [[buffer(2)]],\n"
		"                         device uint *outMeta [[buffer(3)]],\n"
		"                         threadgroup uint *tg0 [[threadgroup(0)]],\n"
		"                         threadgroup uint *tg1 [[threadgroup(1)]],\n"
		"                         uint lid [[thread_index_in_threadgroup]],\n"
		"                         uint lane [[thread_index_in_simdgroup]],\n"
		"                         uint simdSize [[threads_per_simdgroup]]) {\n"
		"    if (lid == 0u) outMeta[0] = simdSize;\n"
		"    outRot[lid] = simd_shuffle_rotate_down(lane, 3);\n"
		"    (void)uimg.atomic_fetch_max(uint2(0, 0), uint4(lid * 7u + 11u, 0, 0, 0));\n"
		"    atomic_fetch_add_explicit(&facc[0], 0.25f, memory_order_relaxed);\n"
		"    tg0[lid] = lid + 10u;\n"
		"    tg1[lid] = lid * 3u + 1u;\n"
		"    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
		"    outTg[lid] = tg0[63u - lid] * 1000u + tg1[lid];\n"
		"}\n";
	NSError *e = nil;
	id<MTLLibrary> l = gpu55Library(src, MTLLanguageVersion3_1, &e);
	id<MTLFunction> fn = l ? [l newFunctionWithName:@"k_atomics_tg"] : nil;
	id<MTLComputePipelineState> cps = fn ? [dev newComputePipelineStateWithFunction:fn error:&e] : nil;
	if (!cps) {
		result("gpu55_atomics_tg", NO, @"compile/pso failed: %@", e.localizedDescription);
		return;
	}

	enum { N = 64 };
	id<MTLTexture> uimg = texture(MTLPixelFormatR32Uint, 4, 4, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, nil);
	uint32_t zeros[16] = { 0 };
	[uimg replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 withBytes:zeros bytesPerRow:16];

	id<MTLBuffer> bFacc = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
	id<MTLBuffer> bRot = [dev newBufferWithLength:N * 4 options:MTLResourceStorageModeShared];
	id<MTLBuffer> bTg = [dev newBufferWithLength:N * 4 options:MTLResourceStorageModeShared];
	id<MTLBuffer> bMeta = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
	*(float *)bFacc.contents = 0.0f;
	memset(bRot.contents, 0, N * 4);
	memset(bTg.contents, 0, N * 4);
	memset(bMeta.contents, 0, 16);

	id<MTLCommandBuffer> cb = [queue commandBuffer];
	id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
	[ce setComputePipelineState:cps];
	[ce setTexture:uimg atIndex:0];
	[ce setBuffer:bFacc offset:0 atIndex:0];
	[ce setBuffer:bRot offset:0 atIndex:1];
	[ce setBuffer:bTg offset:0 atIndex:2];
	[ce setBuffer:bMeta offset:0 atIndex:3];
	[ce setThreadgroupMemoryLength:N * 4 atIndex:0];
	[ce setThreadgroupMemoryLength:N * 4 atIndex:1];
	[ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(N, 1, 1)];
	[ce endEncoding];
	NSString *err = finish(cb);

	uint32_t imgMax = 0;
	[uimg getBytes:&imgMax bytesPerRow:16 fromRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0];
	const float fSum = *(const float *)bFacc.contents;
	const uint32_t simdSize = ((const uint32_t *)bMeta.contents)[0];
	const uint32_t *rotP = (const uint32_t *)bRot.contents;
	const uint32_t *tgP = (const uint32_t *)bTg.contents;
	unsigned badRot = 0, badTg = 0;
	BOOL simdOk = (simdSize >= 4 && (simdSize & (simdSize - 1)) == 0 && simdSize <= N);
	for (uint32_t i = 0; i < N; i++) {
		if (simdOk) {
			uint32_t lane = i % simdSize;
			uint32_t wantRot = (lane + 3u) % simdSize;
			badRot += (rotP[i] != wantRot);
		}
		uint32_t wantTg = (63u - i + 10u) * 1000u + (i * 3u + 1u);
		badTg += (tgP[i] != wantTg);
	}
	BOOL ok = !err && simdOk && badRot == 0 && imgMax == (63u * 7u + 11u) && fabsf(fSum - 16.0f) < 1e-4f && badTg == 0;
	result("gpu55_atomics_tg", ok, @"simd=%u rotBad=%u imgMax=%u(452) fSum=%.2f(16.00) tgBad=%u %@",
	       simdSize, badRot, imgMax, fSum, badTg, err ?: @"ok");
}

/* 4. (GPU-55 Stage 2b / G2.5 + G2.6) Placement heap buffer+RT aliasing, dual sampled+storage texture access,
 *    and 3D mipmapped texture sampling + mip1 slice blit. */
static void t_gpu55_heap_bindless(void)
{
	static NSString *const src =
		@"#include <metal_stdlib>\n"
		"using namespace metal;\n"
		"kernel void k_dual_tex(texture2d<float, access::sample> tSamp [[texture(0)]],\n"
		"                       texture2d<float, access::write> tStore [[texture(1)]],\n"
		"                       uint2 gid [[thread_position_in_grid]]) {\n"
		"    constexpr sampler s(coord::normalized, filter::nearest);\n"
		"    float2 uv = float2((float(gid.x) + 0.5f) / 16.0f, (float(gid.y) + 0.5f) / 8.0f);\n"
		"    float4 v = tSamp.sample(s, uv, level(0));\n"
		"    tStore.write(v * 2.0f + float4(0.0f, 0.0f, 1.0f, 0.0f), uint2(gid.x + 8u, gid.y));\n"
		"}\n"
		"kernel void k_3d_mips(texture3d<float, access::sample> t3 [[texture(0)]],\n"
		"                      device uint *out [[buffer(0)]],\n"
		"                      uint l [[thread_position_in_grid]]) {\n"
		"    constexpr sampler s(coord::normalized, filter::nearest, mip_filter::nearest);\n"
		"    float4 c = t3.sample(s, float3(0.5f, 0.5f, 0.5f), level(float(l)));\n"
		"    out[l] = uint(round(c.r * 255.0f));\n"
		"}\n";
	NSError *e = nil;
	id<MTLLibrary> l = gpu55Library(src, 0, &e);
	id<MTLComputePipelineState> cpDual = l ? [dev newComputePipelineStateWithFunction:[l newFunctionWithName:@"k_dual_tex"] error:&e] : nil;
	id<MTLComputePipelineState> cp3d = l ? [dev newComputePipelineStateWithFunction:[l newFunctionWithName:@"k_3d_mips"] error:&e] : nil;
	if (!cpDual || !cp3d) {
		result("gpu55_heap_bindless", NO, @"compile/pso failed: %@", e.localizedDescription);
		return;
	}

	BOOL ok = YES;
	NSMutableString *msg = [NSMutableString string];

	/* A. Placement heap buffer + RT aliasing (makeAliasable, doesAliasResource:) */
	{
		MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
		hd.type = MTLHeapTypePlacement;
		hd.storageMode = MTLStorageModeShared;
		hd.size = 256 * 1024;
		id<MTLHeap> heap = [dev newHeapWithDescriptor:hd];
		MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:NO];
		td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
		td.storageMode = MTLStorageModeShared;
		MTLSizeAndAlign sa = [dev heapTextureSizeAndAlignWithDescriptor:td];
		NSUInteger sepOff = (sa.size + 4095u) & ~4095ul;
		id<MTLBuffer> hbuf = heap ? [heap newBufferWithLength:64 * 64 * 4 options:MTLResourceStorageModeShared offset:0] : nil;
		id<MTLTexture> htex = heap ? [heap newTextureWithDescriptor:td offset:0] : nil;
		id<MTLBuffer> hbuf2 = heap ? [heap newBufferWithLength:4096 options:MTLResourceStorageModeShared offset:sepOff] : nil;

		BOOL aliasOk = NO;
		uint32_t pxTex = 0, pxBuf = 0;
		NSString *err = nil;
		if (hbuf && htex && hbuf2) {
			SEL aliasSel = sel_registerName("doesAliasResource:");
			typedef BOOL (*AliasMsg)(id, SEL, id);
			BOOL a1 = [hbuf respondsToSelector:aliasSel] && ((AliasMsg)objc_msgSend)(hbuf, aliasSel, htex);
			BOOL a2 = [htex respondsToSelector:aliasSel] && ((AliasMsg)objc_msgSend)(htex, aliasSel, hbuf);
			BOOL a3 = [hbuf respondsToSelector:aliasSel] && !((AliasMsg)objc_msgSend)(hbuf, aliasSel, hbuf2);
			memset(hbuf.contents, 0x11, 64 * 64 * 4);
			[hbuf makeAliasable];
			BOOL isAl = [hbuf isAliasable];

			struct U u = kFull;
			u.color[0] = 0.0f; u.color[1] = 1.0f; u.color[2] = 0.0f; u.color[3] = 1.0f;
			id<MTLCommandBuffer> cb = [queue commandBuffer];
			id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:pass(htex, nil)];
			draw(re, pipeline(@"vquad", @"flat", MTLPixelFormatInvalid, nil), u);
			[re endEncoding];
			err = finish(cb);
			pxTex = pixel(htex, 16, 16, 0);
			pxBuf = ((const uint32_t *)hbuf.contents)[0];
			aliasOk = !err && a1 && a2 && a3 && isAl && pxTex == 0xff00ff00u && pxBuf == 0xff00ff00u;
		}
		ok &= aliasOk;
		[msg appendFormat:@"heap(ok=%d tex=%08x buf=%08x %@) ", aliasOk, pxTex, pxBuf, err ?: @"ok"];
	}

	/* B. Dual sampled + storage texture access on the same texture in one kernel */
	{
		id<MTLTexture> texDual = texture(MTLPixelFormatRGBA32Float, 16, 8, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, nil);
		float initPx[16 * 8 * 4];
		memset(initPx, 0, sizeof(initPx));
		for (int y = 0; y < 8; y++) {
			for (int x = 0; x < 8; x++) {
				float *p = &initPx[(y * 16 + x) * 4];
				p[0] = (float)(x + 1); p[1] = (float)(y + 1); p[2] = 0.5f; p[3] = 1.0f;
			}
		}
		[texDual replaceRegion:MTLRegionMake2D(0, 0, 16, 8) mipmapLevel:0 withBytes:initPx bytesPerRow:16 * 16];
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
		[ce setComputePipelineState:cpDual];
		[ce setTexture:texDual atIndex:0];
		[ce setTexture:texDual atIndex:1];
		[ce dispatchThreads:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
		[ce endEncoding];
		NSString *err = finish(cb);

		float gotPx[16 * 8 * 4];
		[texDual getBytes:gotPx bytesPerRow:16 * 16 fromRegion:MTLRegionMake2D(0, 0, 16, 8) mipmapLevel:0];
		unsigned bad = 0;
		for (int y = 0; y < 8; y++) {
			for (int x = 0; x < 8; x++) {
				const float *p = &gotPx[(y * 16 + x + 8) * 4];
				bad += (fabsf(p[0] - 2.0f * (x + 1)) > 1e-3f || fabsf(p[1] - 2.0f * (y + 1)) > 1e-3f ||
				        fabsf(p[2] - 2.0f) > 1e-3f || fabsf(p[3] - 2.0f) > 1e-3f);
			}
		}
		BOOL dualOk = !err && bad == 0;
		ok &= dualOk;
		[msg appendFormat:@"dual(bad=%u %@) ", bad, err ?: @"ok"];
	}

	/* C. 3D mipmapped texture sampling (5 levels) + mip 1 slice blit to 2D */
	{
		enum { S = 16, MIPS = 5 };
		MTLTextureDescriptor *td3 = [MTLTextureDescriptor new];
		td3.textureType = MTLTextureType3D;
		td3.pixelFormat = MTLPixelFormatRGBA8Unorm;
		td3.width = S; td3.height = S; td3.depth = S;
		td3.mipmapLevelCount = MIPS;
		td3.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
		td3.storageMode = MTLStorageModeShared;
		id<MTLTexture> t3 = [dev newTextureWithDescriptor:td3];
		for (unsigned lv = 0; lv < MIPS; lv++) {
			unsigned d = S >> lv;
			uint32_t col = 0xff000000u | ((lv + 1u) * 40u);
			NSMutableData *buf = [NSMutableData dataWithLength:(size_t)d * d * d * 4];
			uint32_t *wp = (uint32_t *)buf.mutableBytes;
			for (unsigned i = 0; i < d * d * d; i++) wp[i] = col;
			[t3 replaceRegion:MTLRegionMake3D(0, 0, 0, d, d, d) mipmapLevel:lv slice:0 withBytes:wp bytesPerRow:d * 4 bytesPerImage:d * d * 4];
		}
		id<MTLBuffer> bMipOut = [dev newBufferWithLength:MIPS * 4 options:MTLResourceStorageModeShared];
		memset(bMipOut.contents, 0, MIPS * 4);
		id<MTLTexture> dst2d = texture(MTLPixelFormatRGBA8Unorm, 8, 8, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, nil);

		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
		[ce setComputePipelineState:cp3d];
		[ce setTexture:t3 atIndex:0];
		[ce setBuffer:bMipOut offset:0 atIndex:0];
		[ce dispatchThreads:MTLSizeMake(MIPS, 1, 1) threadsPerThreadgroup:MTLSizeMake(MIPS, 1, 1)];
		[ce endEncoding];

		id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
		[be copyFromTexture:t3 sourceSlice:0 sourceLevel:1 sourceOrigin:MTLOriginMake(0, 0, 3) sourceSize:MTLSizeMake(8, 8, 1)
		          toTexture:dst2d destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
		[be endEncoding];
		NSString *err = finish(cb);

		const uint32_t *mOut = (const uint32_t *)bMipOut.contents;
		unsigned badMips = 0;
		for (unsigned lv = 0; lv < MIPS; lv++) badMips += (abs((int)mOut[lv] - (int)((lv + 1u) * 40u)) > 1);
		uint32_t blitPx = pixel(dst2d, 3, 3, 0);
		BOOL m3dOk = !err && badMips == 0 && blitPx == 0xff000050u;
		ok &= m3dOk;
		[msg appendFormat:@"3dmip(bad=%u blit=%08x %@)", badMips, blitPx, err ?: @"ok"];
	}

	result("gpu55_heap_bindless", ok, @"%@", msg);
}

/* 5. (GPU-55 Stage 3a / G3.5 + G3.8) MTLCounterSampleBuffer timestamp queries across compute/blit passes
 *    and dynamic vertex stride (48 B) + >4095 SSBO vertex pulling (4160 B). */
static void t_gpu55_counters_stride(void)
{
	static NSString *const src =
		@"#include <metal_stdlib>\n"
		"using namespace metal;\n"
		"kernel void k_ts_work(device uint *b [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n"
		"    uint v = i + 1u;\n"
		"    for (uint k = 0; k < 16u; k++) v = v * 1664525u + 1013904223u;\n"
		"    b[i] = v;\n"
		"}\n"
		"struct VStrIn { float2 pos [[attribute(0)]]; float4 col [[attribute(1)]]; };\n"
		"struct VStrOut { float4 p [[position]]; float4 c; };\n"
		"vertex VStrOut v_stride(VStrIn in [[stage_in]]) {\n"
		"    VStrOut o; o.p = float4(in.pos, 0.5f, 1.0f); o.c = in.col; return o;\n"
		"}\n"
		"fragment float4 f_stride(VStrOut in [[stage_in]]) { return in.c; }\n";
	NSError *e = nil;
	id<MTLLibrary> l = gpu55Library(src, 0, &e);
	id<MTLComputePipelineState> cpWork = l ? [dev newComputePipelineStateWithFunction:[l newFunctionWithName:@"k_ts_work"] error:&e] : nil;
	if (!l || !cpWork) {
		result("gpu55_counters_stride", NO, @"compile failed: %@", e.localizedDescription);
		return;
	}

	BOOL ok = YES;
	NSMutableString *msg = [NSMutableString string];

	/* A. MTLCounterSampleBuffer (MTLCommonCounterSetTimestamp) */
	{
		id<MTLCounterSet> tsSet = nil;
		for (id<MTLCounterSet> cs in dev.counterSets) {
			if ([cs.name isEqualToString:MTLCommonCounterSetTimestamp]) { tsSet = cs; break; }
		}
		MTLCounterSampleBufferDescriptor *csd = [MTLCounterSampleBufferDescriptor new];
		csd.counterSet = tsSet;
		csd.sampleCount = 8;
		csd.storageMode = MTLStorageModeShared;
		csd.label = @"hm3dtest_ts";
		NSError *ce = nil;
		id<MTLCounterSampleBuffer> csb = tsSet ? [dev newCounterSampleBufferWithDescriptor:csd error:&ce] : nil;

		id<MTLBuffer> bWork = [dev newBufferWithLength:256 * 4 options:MTLResourceStorageModeShared];
		id<MTLBuffer> bBlit = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
		NSString *err = nil;
		BOOL tsOk = NO;
		uint64_t t0 = 0, t5 = 0, t7 = 0;
		if (csb) {
			id<MTLCommandBuffer> cb = [queue commandBuffer];

			MTLComputePassDescriptor *cpd = [MTLComputePassDescriptor computePassDescriptor];
			cpd.sampleBufferAttachments[0].sampleBuffer = csb;
			cpd.sampleBufferAttachments[0].startOfEncoderSampleIndex = 0;
			cpd.sampleBufferAttachments[0].endOfEncoderSampleIndex = 2;
			id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoderWithDescriptor:cpd];
			[enc setComputePipelineState:cpWork];
			[enc setBuffer:bWork offset:0 atIndex:0];
			[enc dispatchThreads:MTLSizeMake(256, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
			[enc sampleCountersInBuffer:csb atSampleIndex:1 withBarrier:YES];
			[enc dispatchThreads:MTLSizeMake(256, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
			[enc endEncoding];

			MTLBlitPassDescriptor *bpd = [MTLBlitPassDescriptor blitPassDescriptor];
			bpd.sampleBufferAttachments[0].sampleBuffer = csb;
			bpd.sampleBufferAttachments[0].startOfEncoderSampleIndex = 3;
			bpd.sampleBufferAttachments[0].endOfEncoderSampleIndex = 5;
			id<MTLBlitCommandEncoder> be = [cb blitCommandEncoderWithDescriptor:bpd];
			[be fillBuffer:bBlit range:NSMakeRange(0, 512) value:0x33];
			[be sampleCountersInBuffer:csb atSampleIndex:4 withBarrier:YES];
			[be copyFromBuffer:bBlit sourceOffset:0 toBuffer:bBlit destinationOffset:512 size:512];
			[be endEncoding];

			err = finish(cb);
			NSData *resolved = [csb resolveCounterRange:NSMakeRange(0, 8)];
			if (!err && resolved.length == 8 * sizeof(MTLCounterResultTimestamp)) {
				const MTLCounterResultTimestamp *r = (const MTLCounterResultTimestamp *)resolved.bytes;
				t0 = r[0].timestamp; t5 = r[5].timestamp; t7 = r[7].timestamp;
				BOOL mono = YES;
				for (int i = 0; i < 6; i++) {
					mono &= (r[i].timestamp != MTLCounterErrorValue && r[i].timestamp > 0);
					if (i > 0) mono &= (r[i].timestamp >= r[i - 1].timestamp);
				}
				BOOL unsampledErr = (r[6].timestamp == MTLCounterErrorValue && r[7].timestamp == MTLCounterErrorValue);
				tsOk = mono && unsampledErr;
			}
		}
		ok &= tsOk;
		[msg appendFormat:@"ts(ok=%d dt=%lluns errSlot=%d %@) ", tsOk, (unsigned long long)(t5 >= t0 ? t5 - t0 : 0),
		 t7 == MTLCounterErrorValue, err ?: ce.localizedDescription ?: @"ok"];
	}

	/* B. Dynamic vertex stride (48 B) AND >4095 SSBO vertex pulling (4160 B) */
	{
		MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
		vd.attributes[0].format = MTLVertexFormatFloat2;
		vd.attributes[0].offset = 0;
		vd.attributes[0].bufferIndex = 0;
		vd.attributes[1].format = MTLVertexFormatFloat4;
		vd.attributes[1].offset = 16;
		vd.attributes[1].bufferIndex = 0;
		vd.layouts[0].stride = MTLBufferLayoutStrideDynamic;
		vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;

		MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
		rpd.vertexFunction = [l newFunctionWithName:@"v_stride"];
		rpd.fragmentFunction = [l newFunctionWithName:@"f_stride"];
		rpd.vertexDescriptor = vd;
		rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
		NSError *pe = nil;
		id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&pe];

		const float quadPos[4][2] = { { -1, -1 }, { 1, -1 }, { -1, 1 }, { 1, 1 } };
		const NSUInteger s48 = 48, s4160 = 4160;
		id<MTLBuffer> vb48 = [dev newBufferWithLength:4 * s48 options:MTLResourceStorageModeShared];
		id<MTLBuffer> vb4160 = [dev newBufferWithLength:4 * s4160 options:MTLResourceStorageModeShared];
		memset(vb48.contents, 0, 4 * s48);
		memset(vb4160.contents, 0, 4 * s4160);
		for (int i = 0; i < 4; i++) {
			float *p48 = (float *)((char *)vb48.contents + i * s48);
			p48[0] = quadPos[i][0]; p48[1] = quadPos[i][1];
			p48[4] = 0.0f; p48[5] = 1.0f; p48[6] = 0.0f; p48[7] = 1.0f; /* green */

			float *pBig = (float *)((char *)vb4160.contents + i * s4160);
			pBig[0] = quadPos[i][0]; pBig[1] = quadPos[i][1];
			pBig[4] = 0.0f; pBig[5] = 0.0f; pBig[6] = 1.0f; pBig[7] = 1.0f; /* blue */
		}

		id<MTLTexture> t48 = target(), tBig = target();
		uint32_t px48 = 0, pxBig = 0;
		NSString *err = nil;
		if (pso) {
			id<MTLCommandBuffer> cb = [queue commandBuffer];
			id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:pass(t48, nil)];
			[e1 setRenderPipelineState:pso];
			[e1 setVertexBuffer:vb48 offset:0 attributeStride:s48 atIndex:0];
			[e1 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
			[e1 endEncoding];

			id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:pass(tBig, nil)];
			[e2 setRenderPipelineState:pso];
			[e2 setVertexBuffer:vb4160 offset:0 attributeStride:s4160 atIndex:0];
			[e2 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
			[e2 endEncoding];
			err = finish(cb);
			px48 = pixel(t48, 32, 32, 0);
			pxBig = pixel(tBig, 32, 32, 0);
		}
		BOOL strOk = pso != nil && !err && px48 == 0xff00ff00u && pxBig == 0xffff0000u;
		ok &= strOk;
		[msg appendFormat:@"stride(48=%08x 4160=%08x %@)", px48, pxBig, err ?: pe.localizedDescription ?: @"ok"];
	}

	result("gpu55_counters_stride", ok, @"%@", msg);
}

/* 6. (GPU-55 Stage 3a / G3.10 + G3.11) Depth/stencil buffer blit options, multiview vertex amplification,
 *    setPointSize:, pull-model interpolant + FS barycentrics, gather_compare PSO, and shared texture handles. */
static void t_gpu55_g310_g311(void)
{
	static NSString *const src =
		@"#include <metal_stdlib>\n"
		"using namespace metal;\n"
		"struct VAmpOut { float4 p [[position]]; float4 c; };\n"
		"vertex VAmpOut v_amp(uint vid [[vertex_id]], ushort ampId [[amplification_id]]) {\n"
		"    float2 k = float2(vid & 1, (vid >> 1) & 1);\n"
		"    VAmpOut o;\n"
		"    o.p = float4(k * 2.0f - 1.0f, 0.5f, 1.0f);\n"
		"    o.c = (ampId == 0u) ? float4(1, 0, 0, 1) : float4(0, 1, 0, 1);\n"
		"    return o;\n"
		"}\n"
		"fragment float4 f_amp(VAmpOut in [[stage_in]]) { return in.c; }\n"
		"vertex float4 v_pt(uint vid [[vertex_id]]) { return float4(0.0f, 0.0f, 0.5f, 1.0f); }\n"
		"fragment float4 f_red() { return float4(1, 0, 0, 1); }\n"
		"struct VPull { float4 p [[position]]; float4 attr; };\n"
		"struct FPull { float4 p [[position]]; interpolant<float4, interpolation::perspective> attr; };\n"
		"vertex VPull v_pull(uint vid [[vertex_id]]) {\n"
		"    const float2 pos[3] = { {-1, -1}, {3, -1}, {-1, 3} };\n"
		"    const float4 col[3] = { {1, 0, 0, 1}, {0, 1, 0, 1}, {0, 0, 1, 1} };\n"
		"    VPull o; o.p = float4(pos[vid], 0.5f, 1.0f); o.attr = col[vid]; return o;\n"
		"}\n"
		"fragment float4 f_pull(FPull in [[stage_in]], float3 bary [[barycentric_coord]]) {\n"
		"    float4 c = in.attr.interpolate_at_center();\n"
		"    float diff = length(c.rgb - bary);\n"
		"    return float4(c.rgb, diff < 0.03f ? 1.0f : 0.0f);\n"
		"}\n"
		"vertex float4 v_fsq(uint vid [[vertex_id]]) {\n"
		"    float2 k = float2(vid & 1, (vid >> 1) & 1);\n"
		"    return float4(k * 2.0f - 1.0f, 0.5f, 1.0f);\n"
		"}\n"
		"fragment float4 f_gather_cmp(depth2d<float> d [[texture(0)]]) {\n"
		"    constexpr sampler s(filter::nearest, compare_func::greater);\n"
		"    float4 g = d.gather_compare(s, float2(0.5f, 0.5f), 0.5f);\n"
		"    return float4(g.x, g.y, g.z, 1.0f);\n"
		"}\n";
	NSError *e = nil;
	id<MTLLibrary> l = gpu55Library(src, MTLLanguageVersion3_1, &e);
	if (!l) {
		result("gpu55_g310_g311", NO, @"compile failed: %@", e.localizedDescription);
		return;
	}
	id<MTLRenderPipelineState> (^mkPso)(NSString *, NSString *, void (^)(MTLRenderPipelineDescriptor *)) =
		^id<MTLRenderPipelineState>(NSString *vs, NSString *fs, void (^more)(MTLRenderPipelineDescriptor *)) {
		MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
		d.vertexFunction = [l newFunctionWithName:vs];
		d.fragmentFunction = fs ? [l newFunctionWithName:fs] : nil;
		d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
		if (more) more(d);
		NSError *pe = nil;
		return [dev newRenderPipelineStateWithDescriptor:d error:&pe];
	};

	BOOL ok = YES;
	NSMutableString *msg = [NSMutableString string];

	/* A. Depth32Float_Stencil8 -> buffer readback with DepthFromDepthStencil & StencilFromDepthStencil */
	{
		id<MTLTexture> cTex = texture(MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageRenderTarget, nil);
		id<MTLTexture> dsTex = texture(MTLPixelFormatDepth32Float_Stencil8, 32, 32, MTLTextureUsageRenderTarget, ^(MTLTextureDescriptor *d) {
			d.storageMode = MTLStorageModePrivate;
		});
		id<MTLBuffer> dBuf = [dev newBufferWithLength:32 * 32 * 4 options:MTLResourceStorageModeShared];
		id<MTLBuffer> sBuf = [dev newBufferWithLength:32 * 32 options:MTLResourceStorageModeShared];
		memset(dBuf.contents, 0, 32 * 32 * 4);
		memset(sBuf.contents, 0, 32 * 32);

		MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
		dsd.depthCompareFunction = MTLCompareFunctionAlways;
		dsd.depthWriteEnabled = YES;
		dsd.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
		dsd.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
		dsd.backFaceStencil = dsd.frontFaceStencil;
		id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];

		id<MTLRenderPipelineState> pDs = pipeline(@"vquad", @"flat", MTLPixelFormatDepth32Float_Stencil8, ^(MTLRenderPipelineDescriptor *d) {
			d.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
		});
		MTLRenderPassDescriptor *rp = pass(cTex, dsTex);
		rp.stencilAttachment.texture = dsTex;
		rp.stencilAttachment.loadAction = MTLLoadActionClear;
		rp.stencilAttachment.clearStencil = 0;
		rp.stencilAttachment.storeAction = MTLStoreActionStore;
		struct U u = kFull;
		u.z = 0.25f;

		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
		[re setDepthStencilState:dss];
		[re setStencilReferenceValue:0x5a];
		draw(re, pDs, u);
		[re endEncoding];

		id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
		[be copyFromTexture:dsTex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(32, 32, 1)
		           toBuffer:dBuf destinationOffset:0 destinationBytesPerRow:32 * 4 destinationBytesPerImage:32 * 32 * 4
		            options:MTLBlitOptionDepthFromDepthStencil];
		[be copyFromTexture:dsTex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(32, 32, 1)
		           toBuffer:sBuf destinationOffset:0 destinationBytesPerRow:32 destinationBytesPerImage:32 * 32
		            options:MTLBlitOptionStencilFromDepthStencil];
		[be endEncoding];
		NSString *err = finish(cb);
		float dv = ((const float *)dBuf.contents)[16 * 32 + 16];
		uint8_t sv = ((const uint8_t *)sBuf.contents)[16 * 32 + 16];
		BOOL dsOk = !err && fabsf(dv - 0.25f) < 1e-4f && sv == 0x5au;
		ok &= dsOk;
		[msg appendFormat:@"ds(z=%.2f s=%02x ok=%d) ", dv, sv, dsOk];
	}

	/* B. Multiview vertex amplification (2 views -> 2DArray slices 0 & 1 distinct colors) */
	{
		id<MTLTexture> arr = texture(MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, ^(MTLTextureDescriptor *d) {
			d.textureType = MTLTextureType2DArray;
			d.arrayLength = 2;
		});
		id<MTLRenderPipelineState> pAmp = mkPso(@"v_amp", @"f_amp", ^(MTLRenderPipelineDescriptor *d) {
			d.maxVertexAmplificationCount = 2;
			d.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
		});
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:pass(arr, nil)];
		MTLVertexAmplificationViewMapping maps[2] = { { 0, 0 }, { 0, 1 } };
		[re setRenderPipelineState:pAmp];
		[re setVertexAmplificationCount:2 viewMappings:maps];
		[re drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
		[re endEncoding];
		NSString *err = finish(cb);
		uint32_t s0 = pixel(arr, 16, 16, 0), s1 = pixel(arr, 16, 16, 1);
		BOOL ampOk = pAmp != nil && !err && s0 == 0xff0000ffu && s1 == 0xff00ff00u;
		ok &= ampOk;
		[msg appendFormat:@"amp(%08x,%08x ok=%d) ", s0, s1, ampOk];
	}

	/* C. setPointSize:8.0f */
	{
		id<MTLTexture> t = target();
		id<MTLRenderPipelineState> pPt = mkPso(@"v_pt", @"f_red", nil);
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:pass(t, nil)];
		[re setRenderPipelineState:pPt];
		SEL psSel = sel_registerName("setPointSize:");
		BOOL hasSel = [re respondsToSelector:psSel];
		if (hasSel) ((void (*)(id, SEL, float))objc_msgSend)(re, psSel, 8.0f);
		[re drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:1];
		[re endEncoding];
		NSString *err = finish(cb);
		unsigned nr = reds(t);
		BOOL ptOk = pPt != nil && hasSel && !err && nr == 64;
		ok &= ptOk;
		[msg appendFormat:@"pt(%upx ok=%d) ", nr, ptOk];
	}

	/* D. Pull-model interpolant<float4, interpolation::perspective> + FS [[barycentric_coord]] */
	{
		id<MTLTexture> t = target();
		id<MTLRenderPipelineState> pPull = mkPso(@"v_pull", @"f_pull", nil);
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:pass(t, nil)];
		[re setRenderPipelineState:pPull];
		[re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
		[re endEncoding];
		NSString *err = finish(cb);
		uint32_t g = pixel(t, 32, 32, 0);
		int r = g & 0xff, gr = (g >> 8) & 0xff, b = (g >> 16) & 0xff, a = (g >> 24) & 0xff;
		BOOL pullOk = pPull != nil && !err && a == 255 && abs(r - 128) <= 6 && abs(gr - 65) <= 6 && abs(b - 63) <= 6 && abs((r + gr + b) - 255) <= 4;
		ok &= pullOk;
		[msg appendFormat:@"pull(%08x ok=%d) ", g, pullOk];
	}

	/* E. gather_compare PSO + depth2d execution */
	{
		id<MTLTexture> zTex = texture(MTLPixelFormatDepth32Float, 16, 16, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, ^(MTLTextureDescriptor *d) {
			d.storageMode = MTLStorageModePrivate;
		});
		id<MTLTexture> t = target();
		id<MTLRenderPipelineState> pGc = mkPso(@"v_fsq", @"f_gather_cmp", nil);
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		MTLRenderPassDescriptor *zp = [MTLRenderPassDescriptor renderPassDescriptor];
		zp.depthAttachment.texture = zTex;
		zp.depthAttachment.loadAction = MTLLoadActionClear;
		zp.depthAttachment.clearDepth = 0.25;
		zp.depthAttachment.storeAction = MTLStoreActionStore;
		id<MTLRenderCommandEncoder> ze = [cb renderCommandEncoderWithDescriptor:zp];
		[ze endEncoding];

		id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:pass(t, nil)];
		[re setRenderPipelineState:pGc];
		[re setFragmentTexture:zTex atIndex:0];
		[re drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
		[re endEncoding];
		NSString *err = finish(cb);
		uint32_t g = pixel(t, 20, 20, 0);
		BOOL gcOk = pGc != nil && !err && g == 0xffffffffu;
		ok &= gcOk;
		[msg appendFormat:@"gc(%08x ok=%d) ", g, gcOk];
	}

	/* F. newSharedTextureHandle / newSharedTextureWithHandle: */
	{
		MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:32 height:32 mipmapped:NO];
		td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
		td.storageMode = MTLStorageModeShared;
		id<MTLTexture> sh1 = [dev newSharedTextureWithDescriptor:td];
		uint32_t fill[32 * 32];
		for (int i = 0; i < 32 * 32; i++) fill[i] = 0xff336699u;
		if (sh1) [sh1 replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 withBytes:fill bytesPerRow:32 * 4];
		MTLSharedTextureHandle *h = sh1 ? [sh1 newSharedTextureHandle] : nil;
		id<MTLTexture> sh2 = h ? [dev newSharedTextureWithHandle:h] : nil;
		uint32_t g = sh2 ? pixel(sh2, 10, 10, 0) : 0;
		BOOL shOk = (sh1 != nil && h != nil && sh2 != nil && g == 0xff336699u);
		ok &= shOk;
		[msg appendFormat:@"sh(%08x ok=%d)", g, shOk];
	}

	result("gpu55_g310_g311", ok, @"%@", msg);
}

/* 7. (GPU-55 Stage 3b / G3.4 + G4.6) Render & Compute ICBs (direct, indirect range, blit copy/reset)
 *    and MTLIOCommandQueue (file handle, loadBytes, loadBuffer, loadTexture, signalEvent). */
static void t_gpu55_icb_io(void)
{
	static NSString *const src =
		@"#include <metal_stdlib>\n"
		"using namespace metal;\n"
		"kernel void k_icb_add(const device uint *in [[buffer(0)]], device uint *out [[buffer(1)]], uint i [[thread_position_in_grid]]) {\n"
		"    out[i] = in[i] + 42u;\n"
		"}\n";
	NSError *e = nil;
	id<MTLLibrary> l = gpu55Library(src, 0, &e);
	if (!l) {
		result("gpu55_icb_io", NO, @"compile failed: %@", e.localizedDescription);
		return;
	}

	BOOL ok = YES;
	NSMutableString *msg = [NSMutableString string];

	/* A. Render ICB (drawPrimitives, drawIndexedPrimitives, indirectBuffer range, blit copy & reset) */
	{
		id<MTLRenderPipelineState> pIcb = pipeline(@"vquad", @"flat", MTLPixelFormatInvalid, ^(MTLRenderPipelineDescriptor *d) {
			d.supportIndirectCommandBuffers = YES;
		});
		MTLIndirectCommandBufferDescriptor *ricbd = [MTLIndirectCommandBufferDescriptor new];
		ricbd.commandTypes = MTLIndirectCommandTypeDraw | MTLIndirectCommandTypeDrawIndexed;
		ricbd.inheritPipelineState = NO;
		ricbd.inheritBuffers = NO;
		ricbd.maxVertexBufferBindCount = 2;
		ricbd.maxFragmentBufferBindCount = 1;
		id<MTLIndirectCommandBuffer> icb1 = [dev newIndirectCommandBufferWithDescriptor:ricbd maxCommandCount:4 options:MTLResourceStorageModeShared];
		id<MTLIndirectCommandBuffer> icb2 = [dev newIndirectCommandBufferWithDescriptor:ricbd maxCommandCount:4 options:MTLResourceStorageModeShared];

		struct U uRed = kFull;
		struct U uGrn = kFull;
		uGrn.color[0] = 0.0f; uGrn.color[1] = 1.0f; uGrn.color[2] = 0.0f; uGrn.color[3] = 1.0f;
		id<MTLBuffer> bRed = [dev newBufferWithBytes:&uRed length:sizeof(uRed) options:MTLResourceStorageModeShared];
		id<MTLBuffer> bGrn = [dev newBufferWithBytes:&uGrn length:sizeof(uGrn) options:MTLResourceStorageModeShared];
		const uint16_t idx[6] = { 0, 1, 2, 2, 1, 3 };
		id<MTLBuffer> bIdx = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
		MTLIndirectCommandBufferExecutionRange execRange = { 1u, 1u };
		id<MTLBuffer> bRange = [dev newBufferWithBytes:&execRange length:sizeof(execRange) options:MTLResourceStorageModeShared];

		uint32_t pxRed = 0, pxGrn = 0, pxCopy = 0, pxReset = 0;
		NSString *err = nil;
		if (pIcb && icb1 && icb2) {
			id<MTLIndirectRenderCommand> rc0 = [icb1 indirectRenderCommandAtIndex:0];
			[rc0 setRenderPipelineState:pIcb];
			[rc0 setVertexBuffer:bRed offset:0 atIndex:0];
			[rc0 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:1 baseInstance:0];

			id<MTLIndirectRenderCommand> rc1 = [icb1 indirectRenderCommandAtIndex:1];
			[rc1 setRenderPipelineState:pIcb];
			[rc1 setVertexBuffer:bGrn offset:0 atIndex:0];
			[rc1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16
			               indexBuffer:bIdx indexBufferOffset:0 instanceCount:1 baseVertex:0 baseInstance:0];

			id<MTLTexture> tRed = target(), tGrn = target(), tCopy = target(), tReset = target();
			id<MTLCommandBuffer> cb = [queue commandBuffer];

			id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:pass(tRed, nil)];
			[e0 executeCommandsInBuffer:icb1 withRange:NSMakeRange(0, 1)];
			[e0 endEncoding];

			id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:pass(tGrn, nil)];
			[e1 executeCommandsInBuffer:icb1 indirectBuffer:bRange indirectBufferOffset:0];
			[e1 endEncoding];

			id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
			[be copyIndirectCommandBuffer:icb1 sourceRange:NSMakeRange(0, 1) destination:icb2 destinationIndex:0];
			[be resetCommandsInBuffer:icb1 withRange:NSMakeRange(0, 1)];
			[be endEncoding];

			id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:pass(tCopy, nil)];
			[e2 executeCommandsInBuffer:icb2 withRange:NSMakeRange(0, 1)];
			[e2 endEncoding];

			id<MTLRenderCommandEncoder> e3 = [cb renderCommandEncoderWithDescriptor:pass(tReset, nil)];
			[e3 executeCommandsInBuffer:icb1 withRange:NSMakeRange(0, 1)];
			[e3 endEncoding];

			err = finish(cb);
			pxRed = pixel(tRed, 32, 32, 0);
			pxGrn = pixel(tGrn, 32, 32, 0);
			pxCopy = pixel(tCopy, 32, 32, 0);
			pxReset = pixel(tReset, 32, 32, 0);
		}
		BOOL rOk = pIcb && icb1 && icb2 && !err && pxRed == 0xff0000ffu && pxGrn == 0xff00ff00u &&
		           pxCopy == 0xff0000ffu && pxReset == 0xff000000u;
		ok &= rOk;
		[msg appendFormat:@"ricb(%08x,%08x,cp=%08x,rst=%08x ok=%d) ", pxRed, pxGrn, pxCopy, pxReset, rOk];
	}

	/* B. Compute ICB (concurrentDispatchThreadgroups:) */
	{
		MTLComputePipelineDescriptor *cpd = [MTLComputePipelineDescriptor new];
		cpd.computeFunction = [l newFunctionWithName:@"k_icb_add"];
		cpd.supportIndirectCommandBuffers = YES;
		NSError *pe = nil;
		id<MTLComputePipelineState> cpIcb = [dev newComputePipelineStateWithDescriptor:cpd options:0 reflection:nil error:&pe];

		MTLIndirectCommandBufferDescriptor *cicbd = [MTLIndirectCommandBufferDescriptor new];
		cicbd.commandTypes = MTLIndirectCommandTypeConcurrentDispatch;
		cicbd.inheritPipelineState = NO;
		cicbd.inheritBuffers = NO;
		cicbd.maxKernelBufferBindCount = 2;
		id<MTLIndirectCommandBuffer> cicb = [dev newIndirectCommandBufferWithDescriptor:cicbd maxCommandCount:2 options:MTLResourceStorageModeShared];

		enum { N = 64 };
		id<MTLBuffer> cIn = [dev newBufferWithLength:N * 4 options:MTLResourceStorageModeShared];
		id<MTLBuffer> cOut = [dev newBufferWithLength:N * 4 options:MTLResourceStorageModeShared];
		uint32_t *inP = (uint32_t *)cIn.contents;
		for (uint32_t i = 0; i < N; i++) inP[i] = i * 3u + 5u;
		memset(cOut.contents, 0, N * 4);

		unsigned bad = N;
		NSString *err = nil;
		if (cpIcb && cicb) {
			id<MTLIndirectComputeCommand> cc = [cicb indirectComputeCommandAtIndex:0];
			[cc setComputePipelineState:cpIcb];
			[cc setKernelBuffer:cIn offset:0 atIndex:0];
			[cc setKernelBuffer:cOut offset:0 atIndex:1];
			[cc concurrentDispatchThreadgroups:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];

			id<MTLCommandBuffer> cb = [queue commandBuffer];
			id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
			[ce executeCommandsInBuffer:cicb withRange:NSMakeRange(0, 1)];
			[ce endEncoding];
			err = finish(cb);
			const uint32_t *outP = (const uint32_t *)cOut.contents;
			bad = 0;
			for (uint32_t i = 0; i < N; i++) bad += (outP[i] != (i * 3u + 5u) + 42u);
		}
		BOOL cOk = cpIcb && cicb && !err && bad == 0;
		ok &= cOk;
		[msg appendFormat:@"cicb(bad=%u ok=%d) ", bad, cOk];
	}

	/* C. MTLIOCommandQueue (newIOFileHandleWithURL:, loadBytes:, loadBuffer:, loadTexture:, signalEvent:) */
	{
		NSString *ioPath = [NSString stringWithFormat:@"/tmp/hm3dtest_gpu55_io_%d.bin", (int)getpid()];
		NSURL *ioUrl = [NSURL fileURLWithPath:ioPath];
		enum { FileBytes = 512 + 16 * 16 * 4 };
		uint8_t fileData[FileBytes];
		for (unsigned i = 0; i < FileBytes; i++) fileData[i] = (uint8_t)((i * 37u + 19u) & 0xffu);
		[[NSData dataWithBytes:fileData length:FileBytes] writeToURL:ioUrl atomically:YES];

		BOOL ioOk = NO;
		MTLIOStatus st = MTLIOStatusError;
		uint64_t evVal = 0;
		NSError *ioErr = nil;
		@try {
			MTLIOCommandQueueDescriptor *iod = [MTLIOCommandQueueDescriptor new];
			iod.type = MTLIOCommandQueueTypeSerial;
			iod.priority = MTLIOPriorityNormal;
			id<MTLIOCommandQueue> ioq = [dev newIOCommandQueueWithDescriptor:iod error:&ioErr];
			id<MTLIOFileHandle> fh = ioq ? [dev newIOFileHandleWithURL:ioUrl error:&ioErr] : nil;
			id<MTLSharedEvent> ioEv = [dev newSharedEvent];
			uint8_t rawDst[256] = { 0 };
			id<MTLBuffer> ioBuf = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
			memset(ioBuf.contents, 0, 256);
			id<MTLTexture> ioTex = texture(MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, nil);

			if (ioq && fh && ioEv && ioBuf && ioTex) {
				id<MTLIOCommandBuffer> iocb = [ioq commandBuffer];
				[iocb loadBytes:rawDst size:256 sourceHandle:fh sourceHandleOffset:0];
				[iocb loadBuffer:ioBuf offset:0 size:256 sourceHandle:fh sourceHandleOffset:256];
				[iocb loadTexture:ioTex slice:0 level:0 size:MTLSizeMake(16, 16, 1)
				    sourceBytesPerRow:16 * 4 sourceBytesPerImage:16 * 16 * 4
				    destinationOrigin:MTLOriginMake(0, 0, 0) sourceHandle:fh sourceHandleOffset:512];
				[iocb signalEvent:ioEv value:7];
				[iocb commit];
				[iocb waitUntilCompleted];
				st = iocb.status;
				ioErr = iocb.error;
				evVal = ioEv.signaledValue;

				uint8_t texGot[16 * 16 * 4] = { 0 };
				[ioTex getBytes:texGot bytesPerRow:16 * 4 fromRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0];
				ioOk = (st == MTLIOStatusComplete && ioErr == nil && evVal == 7 &&
				        memcmp(rawDst, fileData, 256) == 0 &&
				        memcmp(ioBuf.contents, fileData + 256, 256) == 0 &&
				        memcmp(texGot, fileData + 512, 16 * 16 * 4) == 0);
			}
		} @finally {
			[[NSFileManager defaultManager] removeItemAtURL:ioUrl error:nil];
		}
		ok &= ioOk;
		[msg appendFormat:@"io(st=%ld ev=%llu ok=%d %@)", (long)st, (unsigned long long)evVal, ioOk, ioErr.localizedDescription ?: @"ok"];
	}

	result("gpu55_icb_io", ok, @"%@", msg);
}

/* 8. (GPU-55 Stage 4 / G5.1) Metal 4 API surface: MTL4CommandQueue, MTL4CommandAllocator, MTL4CommandBuffer,
 *    MTL4ArgumentTable, MTL4Compiler, MTLTensor, MTL4ComputeCommandEncoder (compute + blit copy), MTL4RenderCommandEncoder. */
static void t_gpu55_mtl4(void)
{
	if (![dev respondsToSelector:@selector(newMTL4CommandQueue)]) {
		result("gpu55_mtl4", NO, @"device does not respond to newMTL4CommandQueue");
		return;
	}
	static NSString *const src =
		@"#include <metal_stdlib>\n"
		"using namespace metal;\n"
		"kernel void k_mtl4(const device uint *in [[buffer(0)]], device uint *out [[buffer(1)]], uint i [[thread_position_in_grid]]) {\n"
		"    out[i] = in[i] * 7u + 3u;\n"
		"}\n"
		"vertex float4 v_mtl4(uint vid [[vertex_id]]) {\n"
		"    float2 k = float2(vid & 1, (vid >> 1) & 1);\n"
		"    return float4(k * 2.0f - 1.0f, 0.5f, 1.0f);\n"
		"}\n"
		"fragment float4 f_mtl4(constant float4 &col [[buffer(0)]]) { return col; }\n";
	NSError *e = nil;
	id<MTLLibrary> l4 = gpu55Library(src, 0, &e);
	if (!l4) {
		result("gpu55_mtl4", NO, @"compile failed: %@", e.localizedDescription);
		return;
	}

	/* A. MTLTensor (replaceSliceOrigin: / getBytes:) */
	BOOL tensorOk = NO;
	{
		NSInteger dims[2] = { 4, 4 }, orig[2] = { 0, 0 }, str[2] = { 1, 4 };
		MTLTensorExtents *eDims = [[MTLTensorExtents alloc] initWithRank:2 values:dims];
		MTLTensorExtents *eOrig = [[MTLTensorExtents alloc] initWithRank:2 values:orig];
		MTLTensorExtents *eStr = [[MTLTensorExtents alloc] initWithRank:2 values:str];
		MTLTensorDescriptor *td = [MTLTensorDescriptor new];
		td.dimensions = eDims;
		td.dataType = MTLTensorDataTypeFloat32;
		td.usage = MTLTensorUsageCompute;
		td.storageMode = MTLStorageModeShared;
		id<MTLTensor> tensor = [dev newTensorWithDescriptor:td error:&e];
		if (tensor) {
			float tIn[16], tOut[16] = { 0 };
			for (int i = 0; i < 16; i++) tIn[i] = (float)(i + 1) * 0.5f;
			[tensor replaceSliceOrigin:eOrig sliceDimensions:eDims withBytes:tIn strides:eStr];
			[tensor getBytes:tOut strides:eStr fromSliceOrigin:eOrig sliceDimensions:eDims];
			unsigned badT = 0;
			for (int i = 0; i < 16; i++) badT += (fabsf(tOut[i] - tIn[i]) > 1e-5f);
			tensorOk = (badT == 0);
		}
	}

	/* B. MTL4Compiler -> compute + render PSOs */
	MTL4CompilerDescriptor *cd4 = [MTL4CompilerDescriptor new];
	cd4.label = @"hm3dtest_c4";
	id<MTL4Compiler> comp4 = [dev newCompilerWithDescriptor:cd4 error:&e];

	MTL4LibraryFunctionDescriptor *cfd = [MTL4LibraryFunctionDescriptor new];
	cfd.library = l4; cfd.name = @"k_mtl4";
	MTL4ComputePipelineDescriptor *cpd4 = [MTL4ComputePipelineDescriptor new];
	cpd4.computeFunctionDescriptor = cfd;
	id<MTLComputePipelineState> cps4 = comp4 ? [comp4 newComputePipelineStateWithDescriptor:cpd4 compilerTaskOptions:nil error:&e] : nil;

	MTL4LibraryFunctionDescriptor *vfd = [MTL4LibraryFunctionDescriptor new];
	vfd.library = l4; vfd.name = @"v_mtl4";
	MTL4LibraryFunctionDescriptor *ffd = [MTL4LibraryFunctionDescriptor new];
	ffd.library = l4; ffd.name = @"f_mtl4";
	MTL4RenderPipelineDescriptor *rpd4 = [MTL4RenderPipelineDescriptor new];
	rpd4.vertexFunctionDescriptor = vfd;
	rpd4.fragmentFunctionDescriptor = ffd;
	rpd4.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
	id<MTLRenderPipelineState> rps4 = comp4 ? [comp4 newRenderPipelineStateWithDescriptor:rpd4 compilerTaskOptions:nil error:&e] : nil;

	/* C. MTL4CommandQueue, Allocator, CommandBuffer, ArgumentTable, Compute+Blit, Render */
	id<MTL4CommandQueue> q4 = [dev newMTL4CommandQueue];
	id<MTL4CommandAllocator> alloc4 = [dev newCommandAllocator];
	id<MTL4CommandBuffer> cb4 = [dev newCommandBuffer];
	MTL4ArgumentTableDescriptor *atd = [MTL4ArgumentTableDescriptor new];
	atd.maxBufferBindCount = 4;
	atd.maxTextureBindCount = 2;
	atd.initializeBindings = YES;
	id<MTL4ArgumentTable> cArgs = [dev newArgumentTableWithDescriptor:atd error:&e];
	id<MTL4ArgumentTable> rArgs = [dev newArgumentTableWithDescriptor:atd error:&e];

	enum { N = 64 };
	id<MTLBuffer> bIn = [dev newBufferWithLength:N * 4 options:MTLResourceStorageModeShared];
	id<MTLBuffer> bMid = [dev newBufferWithLength:N * 4 options:MTLResourceStorageModeShared];
	id<MTLBuffer> bCopy = [dev newBufferWithLength:N * 4 options:MTLResourceStorageModeShared];
	const float magenta[4] = { 1.0f, 0.0f, 1.0f, 1.0f };
	id<MTLBuffer> bCol = [dev newBufferWithBytes:magenta length:sizeof(magenta) options:MTLResourceStorageModeShared];
	id<MTLTexture> rt4 = target();
	uint32_t *inP = (uint32_t *)bIn.contents;
	for (uint32_t i = 0; i < N; i++) inP[i] = i + 10u;
	memset(bMid.contents, 0, N * 4);
	memset(bCopy.contents, 0, N * 4);

	MTLResidencySetDescriptor *rsd4 = [MTLResidencySetDescriptor new];
	rsd4.initialCapacity = 8;
	id<MTLResidencySet> rs4 = [dev newResidencySetWithDescriptor:rsd4 error:nil];
	if (rs4) {
		[rs4 addAllocation:bIn]; [rs4 addAllocation:bMid]; [rs4 addAllocation:bCopy];
		[rs4 addAllocation:bCol]; [rs4 addAllocation:rt4];
		[rs4 commit];
		[rs4 requestResidency];
	}

	if (!q4 || !alloc4 || !cb4 || !comp4 || !cps4 || !rps4 || !cArgs || !rArgs) {
		if (rs4) [rs4 endResidency];
		result("gpu55_mtl4", NO, @"init failed (q=%d a=%d cb=%d c=%d cps=%d rps=%d at=%d t=%d %@)",
		       q4 != nil, alloc4 != nil, cb4 != nil, comp4 != nil, cps4 != nil, rps4 != nil,
		       cArgs != nil && rArgs != nil, tensorOk, e.localizedDescription ?: @"");
		return;
	}

	if (rs4) [q4 addResidencySet:rs4];
	[cArgs setAddress:bIn.gpuAddress atIndex:0];
	[cArgs setAddress:bMid.gpuAddress atIndex:1];
	[rArgs setAddress:bCol.gpuAddress atIndex:0];

	[cb4 beginCommandBufferWithAllocator:alloc4];
	if (rs4) [cb4 useResidencySet:rs4];

	id<MTL4ComputeCommandEncoder> ce4 = [cb4 computeCommandEncoder];
	[ce4 setComputePipelineState:cps4];
	[ce4 setArgumentTable:cArgs];
	[ce4 dispatchThreads:MTLSizeMake(N, 1, 1) threadsPerThreadgroup:MTLSizeMake(N, 1, 1)];
	[ce4 barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
	[ce4 copyFromBuffer:bMid sourceOffset:0 toBuffer:bCopy destinationOffset:0 size:N * 4];
	[ce4 endEncoding];

	MTL4RenderPassDescriptor *rp4 = [MTL4RenderPassDescriptor new];
	rp4.colorAttachments[0].texture = rt4;
	rp4.colorAttachments[0].loadAction = MTLLoadActionClear;
	rp4.colorAttachments[0].storeAction = MTLStoreActionStore;
	rp4.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
	id<MTL4RenderCommandEncoder> re4 = [cb4 renderCommandEncoderWithDescriptor:rp4];
	[re4 setRenderPipelineState:rps4];
	[re4 setArgumentTable:rArgs atStages:MTLRenderStageFragment];
	[re4 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
	[re4 endEncoding];

	[cb4 endCommandBuffer];

	id<MTLSharedEvent> ev4 = [dev newSharedEvent];
	__block NSError *fbErr = nil;
	dispatch_semaphore_t sem = dispatch_semaphore_create(0);
	MTL4CommitOptions *copt = [MTL4CommitOptions new];
	[copt addFeedbackHandler:^(id<MTL4CommitFeedback> fb) {
		fbErr = fb.error;
		dispatch_semaphore_signal(sem);
	}];
	id<MTL4CommandBuffer> cbs[1] = { cb4 };
	[q4 commit:cbs count:1 options:copt];
	[q4 signalEvent:ev4 value:1];

	long waited = dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(5 * NSEC_PER_SEC)));
	const CFAbsoluteTime t0 = CFAbsoluteTimeGetCurrent();
	while (ev4.signaledValue < 1 && CFAbsoluteTimeGetCurrent() - t0 < 5.0) usleep(1000);

	if (rs4) { [q4 removeResidencySet:rs4]; [rs4 endResidency]; }
	[alloc4 reset];

	const uint32_t *midP = (const uint32_t *)bMid.contents;
	const uint32_t *cpyP = (const uint32_t *)bCopy.contents;
	unsigned badComp = 0, badCopy = 0;
	for (uint32_t i = 0; i < N; i++) {
		uint32_t want = (i + 10u) * 7u + 3u;
		badComp += (midP[i] != want);
		badCopy += (cpyP[i] != want);
	}
	uint32_t px = pixel(rt4, 32, 32, 0);
	BOOL ok = waited == 0 && !fbErr && ev4.signaledValue >= 1 && tensorOk && badComp == 0 && badCopy == 0 && px == 0xffff00ffu;
	result("gpu55_mtl4", ok, @"tensor=%d compBad=%u copyBad=%u px=%08x ev=%llu %@",
	       tensorOk, badComp, badCopy, px, (unsigned long long)ev4.signaledValue, fbErr.localizedDescription ?: @"ok");
}

/* 9. (GPU-55 Stage 3c / G3.7) Quad & indexed triangle hardware tessellation with compute-written half factors.
 *    Guards cleanly on pre-Stage-3c bundles so it compiles on f7551b93 and runs real HW tessellation once Stage 3c lands. */
static void t_gpu55_tess(void)
{
	SEL suppSel = sel_registerName("supportsTessellation");
	BOOL hasSuppSel = [dev respondsToSelector:suppSel];
	BOOL suppTess = hasSuppSel ? ((BOOL (*)(id, SEL))objc_msgSend)(dev, suppSel) : NO;
	if (hasSuppSel && !suppTess) {
		result("gpu55_tess", YES, @"skipped (supportsTessellation=NO)");
		return;
	}

	static NSString *const src =
		@"#include <metal_stdlib>\n"
		"using namespace metal;\n"
		"kernel void k_tess_factors(device MTLQuadTessellationFactorsHalf *qf [[buffer(0)]],\n"
		"                           device MTLTriangleTessellationFactorsHalf *tf [[buffer(1)]]) {\n"
		"    qf[0].edgeTessellationFactor[0] = half(4.0h);\n"
		"    qf[0].edgeTessellationFactor[1] = half(4.0h);\n"
		"    qf[0].edgeTessellationFactor[2] = half(4.0h);\n"
		"    qf[0].edgeTessellationFactor[3] = half(4.0h);\n"
		"    qf[0].insideTessellationFactor[0] = half(4.0h);\n"
		"    qf[0].insideTessellationFactor[1] = half(4.0h);\n"
		"    tf[0].edgeTessellationFactor[0] = half(4.0h);\n"
		"    tf[0].edgeTessellationFactor[1] = half(4.0h);\n"
		"    tf[0].edgeTessellationFactor[2] = half(4.0h);\n"
		"    tf[0].insideTessellationFactor = half(4.0h);\n"
		"}\n"
		"struct TessCP { float2 pos [[attribute(0)]]; };\n"
		"struct TessPatchQuad { patch_control_point<TessCP> cp; };\n"
		"struct TessPatchTri  { patch_control_point<TessCP> cp; };\n"
		"struct TessOut { float4 p [[position]]; float4 c; };\n"
		"[[patch(quad, 4)]]\n"
		"vertex TessOut v_tess_quad(TessPatchQuad in [[stage_in]], float2 uv [[position_in_patch]]) {\n"
		"    float2 b = mix(in.cp[0].pos, in.cp[1].pos, uv.x);\n"
		"    float2 t = mix(in.cp[3].pos, in.cp[2].pos, uv.x);\n"
		"    TessOut o; o.p = float4(mix(b, t, uv.y), 0.5f, 1.0f); o.c = float4(0, 1, 0, 1); return o;\n"
		"}\n"
		"[[patch(triangle, 3)]]\n"
		"vertex TessOut v_tess_tri(TessPatchTri in [[stage_in]], float3 uvw [[position_in_patch]]) {\n"
		"    float2 p = in.cp[0].pos * uvw.x + in.cp[1].pos * uvw.y + in.cp[2].pos * uvw.z;\n"
		"    TessOut o; o.p = float4(p, 0.5f, 1.0f); o.c = float4(0, 0, 1, 1); return o;\n"
		"}\n"
		"fragment float4 f_tess(TessOut in [[stage_in]]) { return in.c; }\n";

	NSError *e = nil;
	id<MTLLibrary> tl = gpu55Library(src, 0, &e);
	if (!tl) {
		result("gpu55_tess", NO, @"compile failed: %@", e.localizedDescription);
		return;
	}
	id<MTLComputePipelineState> cpFac = [dev newComputePipelineStateWithFunction:[tl newFunctionWithName:@"k_tess_factors"] error:&e];

	MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
	vd.attributes[0].format = MTLVertexFormatFloat2;
	vd.attributes[0].offset = 0;
	vd.attributes[0].bufferIndex = 0;
	vd.layouts[0].stride = 8;
	vd.layouts[0].stepFunction = MTLVertexStepFunctionPerPatchControlPoint;
	vd.layouts[0].stepRate = 1;

	MTLRenderPipelineDescriptor *qd = [MTLRenderPipelineDescriptor new];
	qd.vertexFunction = [tl newFunctionWithName:@"v_tess_quad"];
	qd.fragmentFunction = [tl newFunctionWithName:@"f_tess"];
	qd.vertexDescriptor = vd;
	qd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
	qd.tessellationPartitionMode = MTLTessellationPartitionModeInteger;
	qd.maxTessellationFactor = 16;
	qd.tessellationFactorScaleEnabled = YES;
	qd.tessellationFactorFormat = MTLTessellationFactorFormatHalf;
	qd.tessellationControlPointIndexType = MTLTessellationControlPointIndexTypeNone;
	qd.tessellationFactorStepFunction = MTLTessellationFactorStepFunctionPerPatch;
	qd.tessellationOutputWindingOrder = MTLWindingCounterClockwise;
	NSError *pe = nil;
	id<MTLRenderPipelineState> pQuad = [dev newRenderPipelineStateWithDescriptor:qd error:&pe];

	MTLRenderPipelineDescriptor *td = [qd copy];
	td.vertexFunction = [tl newFunctionWithName:@"v_tess_tri"];
	td.tessellationControlPointIndexType = MTLTessellationControlPointIndexTypeUInt16;
	id<MTLRenderPipelineState> pTri = pQuad ? [dev newRenderPipelineStateWithDescriptor:td error:&pe] : nil;

	if (!pQuad || !pTri) {
		if (!hasSuppSel) {
			result("gpu55_tess", YES, @"skipped (pre-Stage-3c bundle: %@)", pe.localizedDescription ?: @"no tessellation PSO");
			return;
		}
		result("gpu55_tess", NO, @"tessellation PSO failed: %@", pe.localizedDescription);
		return;
	}

	id<MTLBuffer> qfBuf = [dev newBufferWithLength:sizeof(MTLQuadTessellationFactorsHalf) options:MTLResourceStorageModeShared];
	id<MTLBuffer> tfBuf = [dev newBufferWithLength:sizeof(MTLTriangleTessellationFactorsHalf) options:MTLResourceStorageModeShared];
	memset(qfBuf.contents, 0, sizeof(MTLQuadTessellationFactorsHalf));
	memset(tfBuf.contents, 0, sizeof(MTLTriangleTessellationFactorsHalf));

	const float quadCP[4][2] = { { -1, -1 }, { 1, -1 }, { 1, 1 }, { -1, 1 } };
	const float triCP[4][2] = { { 9, 9 }, { -1, -1 }, { 3, -1 }, { -1, 3 } }; /* idx 0 unused poison vertex */
	const uint16_t triIdx[3] = { 1, 2, 3 };
	id<MTLBuffer> bQuadCP = [dev newBufferWithBytes:quadCP length:sizeof(quadCP) options:MTLResourceStorageModeShared];
	id<MTLBuffer> bTriCP = [dev newBufferWithBytes:triCP length:sizeof(triCP) options:MTLResourceStorageModeShared];
	id<MTLBuffer> bTriIdx = [dev newBufferWithBytes:triIdx length:sizeof(triIdx) options:MTLResourceStorageModeShared];

	id<MTLTexture> tQuad = target(), tTri = target();
	id<MTLCommandBuffer> cb = [queue commandBuffer];

	id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
	[ce setComputePipelineState:cpFac];
	[ce setBuffer:qfBuf offset:0 atIndex:0];
	[ce setBuffer:tfBuf offset:0 atIndex:1];
	[ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
	[ce endEncoding];

	id<MTLRenderCommandEncoder> eQ = [cb renderCommandEncoderWithDescriptor:pass(tQuad, nil)];
	[eQ setRenderPipelineState:pQuad];
	[eQ setTessellationFactorBuffer:qfBuf offset:0 instanceStride:0];
	[eQ setTessellationFactorScale:1.0f];
	[eQ setVertexBuffer:bQuadCP offset:0 atIndex:0];
	[eQ drawPatches:4 patchStart:0 patchCount:1 patchIndexBuffer:nil patchIndexBufferOffset:0 instanceCount:1 baseInstance:0];
	[eQ endEncoding];

	id<MTLRenderCommandEncoder> eT = [cb renderCommandEncoderWithDescriptor:pass(tTri, nil)];
	[eT setRenderPipelineState:pTri];
	[eT setTessellationFactorBuffer:tfBuf offset:0 instanceStride:0];
	[eT setTessellationFactorScale:1.0f];
	[eT setVertexBuffer:bTriCP offset:0 atIndex:0];
	[eT drawIndexedPatches:3 patchStart:0 patchCount:1 patchIndexBuffer:nil patchIndexBufferOffset:0
	    controlPointIndexBuffer:bTriIdx controlPointIndexBufferOffset:0 instanceCount:1 baseInstance:0];
	[eT endEncoding];

	NSString *err = finish(cb);
	if (!hasSuppSel && err && [err rangeOfString:@"tessellation" options:NSCaseInsensitiveSearch].location != NSNotFound) {
		result("gpu55_tess", YES, @"skipped (pre-Stage-3c bundle: %@)", err);
		return;
	}
	uint32_t pxQ = pixel(tQuad, 32, 32, 0), pxT = pixel(tTri, 32, 32, 0);
	BOOL ok = cpFac != nil && !err && pxQ == 0xff00ff00u && pxT == 0xffff0000u;
	result("gpu55_tess", ok, @"quad=%08x tri=%08x %@", pxQ, pxT, err ?: @"ok");
}

/* (GPU-52 G1.1) 4x MSAA GMEM fbRead + linear-space sRGB and HDR RGBA16Float MSAA tile resolves.
 * Writes HM3D_OUT/ms-fbread.raw, ms-srgb-edge.raw, ms-fp16-hdr.raw when HM3D_OUT is set for GMEM vs sysmem diffing. */
static void t_gpu52_msaa(void)
{
	const char *dir = getenv("HM3D_OUT");
	/* 1. 4x MSAA fbRead (color(0)) across multiple tiles with memoryless MSAA target + resolve */
	{
		const unsigned w = 700, h = 444;
		id<MTLTexture> ms = sized(MTLPixelFormatBGRA8Unorm, w, h, 4, YES);
		id<MTLTexture> z = sized(MTLPixelFormatDepth32Float_Stencil8, w, h, 4, YES);
		id<MTLTexture> out = sized(MTLPixelFormatBGRA8Unorm, w, h, 1, NO);
		id<MTLRenderPipelineState> pFlat = pipeline(@"vquad", @"flat", MTLPixelFormatDepth32Float_Stencil8, ^(MTLRenderPipelineDescriptor *d) {
			d.rasterSampleCount = 4;
			d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
			d.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
		});
		id<MTLRenderPipelineState> pFb = pipeline(@"vquad", @"overit", MTLPixelFormatDepth32Float_Stencil8, ^(MTLRenderPipelineDescriptor *d) {
			d.rasterSampleCount = 4;
			d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
			d.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
		});
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		MTLRenderPassDescriptor *d = pass(ms, z);
		d.stencilAttachment.texture = z;
		d.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.2, 0.3, 1.0);
		d.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
		d.colorAttachments[0].resolveTexture = out;
		d.depthAttachment.storeAction = d.stencilAttachment.storeAction = MTLStoreActionDontCare;
		id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:d];
		triangles(e, pFlat, 7, 80, 1.0f);
		/* Overlay 60 diagonal triangles using framebuffer fetch [[color(0)]] with alpha 0.5 */
		[e setRenderPipelineState:pFb];
		[e setDepthStencilState:depthState(MTLCompareFunctionAlways, NO)];
		srand(19);
		for (unsigned i = 0; i < 60; i++) {
			float r[7];
			for (unsigned k = 0; k < 7; k++) r[k] = (float)(rand() % 10000) / 10000.0f;
			struct U u = { { r[0] * 2 - 1, r[1] * 2 - 1, r[0] * 2 - 1 + (r[2] - 0.5f), r[1] * 2 - 1 + (r[3] - 0.5f) },
				       { r[4], r[5], r[6], 0.5f }, 0.5f, { 0 } };
			[e setVertexBytes:&u length:sizeof(u) atIndex:0];
			[e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:3];
		}
		[e endEncoding];
		NSString *err = finish(cb);
		NSMutableData *px = [NSMutableData dataWithLength:w * h * 4];
		[out getBytes:px.mutableBytes bytesPerRow:w * 4 fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
		uint64_t hash = 0xcbf29ce484222325ull;
		const uint8_t *b = px.bytes;
		unsigned edges = 0;
		for (NSUInteger i = 0; i < px.length; i++) hash = (hash ^ b[i]) * 0x100000001b3ull;
		for (NSUInteger i = 4; i < px.length; i += 4) edges += memcmp(b + i, b + i - 4, 4) != 0;
		if (dir) [px writeToFile:[NSString stringWithFormat:@"%s/ms-fbread.raw", dir] atomically:NO];
		result("gpu52-ms-fbread", !err && edges > w, @"%ux%u, %016llx, %u edges, %@", w, h, hash, edges, err ?: @"ok");
	}
	/* 2. 4x MSAA BGRA8Unorm_sRGB resolve: 50% edge coverage between black(0) and white(1) must average in linear light (~188), not sRGB byte space (128) */
	{
		const unsigned w = 256, h = 256;
		id<MTLTexture> ms = sized(MTLPixelFormatBGRA8Unorm_sRGB, w, h, 4, YES);
		id<MTLTexture> out = sized(MTLPixelFormatBGRA8Unorm_sRGB, w, h, 1, NO);
		id<MTLRenderPipelineState> p = pipeline(@"vquad", @"flat", MTLPixelFormatInvalid, ^(MTLRenderPipelineDescriptor *d) {
			d.rasterSampleCount = 4;
			d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm_sRGB;
		});
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		MTLRenderPassDescriptor *d = pass(ms, nil);
		d.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
		d.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
		d.colorAttachments[0].resolveTexture = out;
		id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:d];
		[e setRenderPipelineState:p];
		/* Full-height quad ending at x = 128.5 px (NDC = 1.0/256) so column 128 has 2 of 4 samples covered -> linear 0.5 -> sRGB ~188 */
		struct U u = { { -1.0f, -1.0f, 1.0f / 256.0f, 1.0f }, { 1, 1, 1, 1 }, 0.5f, { 0 } };
		[e setVertexBytes:&u length:sizeof(u) atIndex:0];
		[e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
		[e endEncoding];
		NSString *err = finish(cb);
		NSMutableData *px = [NSMutableData dataWithLength:w * h * 4];
		[out getBytes:px.mutableBytes bytesPerRow:w * 4 fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
		if (dir) [px writeToFile:[NSString stringWithFormat:@"%s/ms-srgb-edge.raw", dir] atomically:NO];
		const uint8_t *b = px.bytes;
		const uint8_t inside = b[(128 * w + 64) * 4 + 2];
		const uint8_t edge   = b[(128 * w + 128) * 4 + 2];
		const uint8_t outside = b[(128 * w + 200) * 4 + 2];
		BOOL ok = !err && inside == 255 && outside == 0 && edge >= 180 && edge <= 195;
		result("gpu52-ms-srgb", ok, @"inside=%u edge=%u (want ~188 linear, not 128) outside=%u %@", inside, edge, outside, err ?: @"ok");
	}
	/* 3. 4x MSAA RGBA16Float HDR resolve: verify unclamped half-float averaging (0.0 + 4.0 -> 2.0 at 50% edge) */
	{
		const unsigned w = 256, h = 256;
		id<MTLTexture> ms = sized(MTLPixelFormatRGBA16Float, w, h, 4, YES);
		id<MTLTexture> out = sized(MTLPixelFormatRGBA16Float, w, h, 1, NO);
		id<MTLRenderPipelineState> p = pipeline(@"vquad", @"flat", MTLPixelFormatInvalid, ^(MTLRenderPipelineDescriptor *d) {
			d.rasterSampleCount = 4;
			d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
		});
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		MTLRenderPassDescriptor *d = pass(ms, nil);
		d.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 2.0, 0.5, 1.0);
		d.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
		d.colorAttachments[0].resolveTexture = out;
		id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:d];
		[e setRenderPipelineState:p];
		struct U u = { { -1.0f, -1.0f, 1.0f / 256.0f, 1.0f }, { 4.0f, 0.0f, 2.5f, 1.0f }, 0.5f, { 0 } };
		[e setVertexBytes:&u length:sizeof(u) atIndex:0];
		[e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
		[e endEncoding];
		NSString *err = finish(cb);
		NSMutableData *px = [NSMutableData dataWithLength:w * h * 8];
		[out getBytes:px.mutableBytes bytesPerRow:w * 8 fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
		if (dir) [px writeToFile:[NSString stringWithFormat:@"%s/ms-fp16-hdr.raw", dir] atomically:NO];
		const __fp16 *hpx = (const __fp16 *)px.bytes;
		const float inR = (float)hpx[(128 * w + 64) * 4 + 0];
		const float edR = (float)hpx[(128 * w + 128) * 4 + 0];
		const float edG = (float)hpx[(128 * w + 128) * 4 + 1];
		const float edB = (float)hpx[(128 * w + 128) * 4 + 2];
		const float outG = (float)hpx[(128 * w + 200) * 4 + 1];
		BOOL ok = !err && fabsf(inR - 4.0f) < 0.05f && fabsf(edR - 2.0f) < 0.05f && fabsf(edG - 1.0f) < 0.05f &&
		          fabsf(edB - 1.5f) < 0.05f && fabsf(outG - 2.0f) < 0.05f;
		result("gpu52-ms-fp16", ok, @"inR=%.2f edge=(%.2f,%.2f,%.2f) outG=%.2f %@", inR, edR, edG, edB, outG, err ?: @"ok");
	}
}

int main(int argc, char **argv)
{
	@autoreleasepool {
		static const struct { const char *name; void (*run)(void); } tests[] = {
			{ "caps", t_caps }, { "lines", t_lines }, { "clamp", t_clamp }, { "msaa", t_msaa }, { "mstiles", t_mstiles }, { "mscost", t_mscost }, { "drawcost", t_drawcost }, { "vtxcost", t_vtxcost }, { "maptiles", t_maptiles }, { "surface", t_surface }, { "zresolve", t_zresolve }, { "slices", t_slices },
			{ "swizzle", t_swizzle }, { "lod", t_lod }, { "storage", t_storage }, { "early", t_early }, { "noraster", t_noraster }, { "clipdist", t_clipdist }, { "discard", t_discard },
			{ "layers", t_layers }, { "viewports", t_viewports }, { "stencil", t_stencil }, { "stage-in", t_stagein }, { "levels", t_levels }, { "groups", t_groups }, { "morph", t_morph },
			{ "indirect", t_indirect }, { "reflection", t_reflection }, { "scene", t_scene }, { "omni", t_omni },
			{ "events", t_events }, { "nocopy", t_nocopy }, { "batch", t_batch },
			{ "flatvary", t_flatvary }, { "deriv", t_deriv }, { "lodquery", t_lodquery }, { "lrz", t_lrz }, { "cull", t_cull }, { "bits", t_bits }, { "p010", t_p010 },
			{ "gpu53caps", t_gpu53caps }, { "bc", t_bc }, { "newfmts", t_newfmts }, { "texbuf", t_texbuf }, { "msarray", t_msarray }, { "msaa_frag", t_msaa_frag },
			{ "gpu55_vft", t_gpu55_vft }, { "gpu55_archive_residency", t_gpu55_archive_residency }, { "gpu55_atomics_tg", t_gpu55_atomics_tg },
			{ "gpu55_heap_bindless", t_gpu55_heap_bindless }, { "gpu55_counters_stride", t_gpu55_counters_stride }, { "gpu55_g310_g311", t_gpu55_g310_g311 },
			{ "gpu55_icb_io", t_gpu55_icb_io }, { "gpu55_mtl4", t_gpu55_mtl4 }, { "gpu55_tess", t_gpu55_tess },
			{ "gpu52_msaa", t_gpu52_msaa },
		};
		setenv("HAKIOS_METAL_ALL", "1", 1);   /* the plug-in shows itself to the processes it lists alone */
		NSString *path = @(getenv("HM3D_BUNDLE") ?: "/System/Library/Extensions/NamiMetal.bundle");
		NSBundle *b = [NSBundle bundleWithPath:path];
		NSError *e = nil;
		Class c = [b loadAndReturnError:&e] ? NSClassFromString(@"NamiMetalDevice") : Nil;
		io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOAcceleratorES"));

		if (c == Nil || s == IO_OBJECT_NULL) {
			printf("no device class in %s (%s) or no IOAcceleratorES (%u)\n", path.UTF8String, e.description.UTF8String, s);
			return 2;
		}
		dev = ((id (*)(id, SEL, mach_port_t))objc_msgSend)([c alloc], sel_registerName("initWithAcceleratorPort:"), s);
		/* what MTLAddDevice sends a device before a client sees it: the limits, families and feature answers */
		for (NSString *n in @[ @"initLimits", @"initGPUFamilySupport", @"initFeatureQueries" ]) {
			SEL sel = NSSelectorFromString(n);
			if ([(id)dev respondsToSelector:sel]) ((void (*)(id, SEL))objc_msgSend)((id)dev, sel);
		}
		queue = [dev newCommandQueue];
		if (getenv("HM3D_DUMP")) {
			pipelineWas = (MakePipeline)
			    method_setImplementation(class_getInstanceMethod(c, @selector(newRenderPipelineStateWithDescriptor:error:)), (IMP)dumped);
		}
		if (dev == nil || queue == nil) { printf("no device or queue\n"); return 2; }
		lib = [dev newLibraryWithSource:kSource options:nil error:&e];
		if (lib == nil) { printf("newLibraryWithSource: %s\n", e.localizedDescription.UTF8String); return 2; }
		for (unsigned i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
			if (argc > 1 && ![[@(argv[1]) componentsSeparatedByString:@","] containsObject:@(tests[i].name)]) continue;
			@autoreleasepool {
				@try { tests[i].run(); }
				@catch (NSException *x) { result(tests[i].name, NO, @"exception %@", x.reason); }
			}
		}
		printf("%d tests, %d failed\n", ran, failed);
	}
	return failed != 0;
}
