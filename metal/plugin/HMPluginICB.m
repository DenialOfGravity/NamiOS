/*
 * HMPluginICB.m — Indirect Command Buffers (GPU-55 G3.4: MTLIndirectCommandBuffer,
 * MTLIndirectRenderCommand, MTLIndirectComputeCommand). Manual reference counting (-fno-objc-arc).
 */
#import "HMPluginInternal.h"

static void
hm_icb_clear_objs(struct hm_icb_objs *o)
{
	if (o == NULL) return;
	[o->pipeline release];
	o->pipeline = nil;
	for (unsigned i = 0; i < HM_ICB_MAX_BUFFERS; i++) {
		[o->vertexBufs[i] release];
		o->vertexBufs[i] = nil;
		[o->fragmentBufs[i] release];
		o->fragmentBufs[i] = nil;
	}
	[o->indexBuf release];
	o->indexBuf = nil;
	[o->depthStencil release];
	o->depthStencil = nil;
}

static void
hm_icb_copy_objs(struct hm_icb_objs *dst, const struct hm_icb_objs *src)
{
	struct hm_icb_objs prev = *dst;
	dst->pipeline = [src->pipeline retain];
	for (unsigned i = 0; i < HM_ICB_MAX_BUFFERS; i++) {
		dst->vertexBufs[i] = [src->vertexBufs[i] retain];
		dst->fragmentBufs[i] = [src->fragmentBufs[i] retain];
	}
	dst->indexBuf = [src->indexBuf retain];
	dst->depthStencil = [src->depthStencil retain];
	hm_icb_clear_objs(&prev);
}

@interface NamiMetalIndirectCommandBuffer (HMICBPrivate)
- (struct hm_icb_slot *)hmSlotTable;
- (void)hmRenderSetPipeline:(id<MTLRenderPipelineState>)pipeline atIndex:(NSUInteger)idx;
- (void)hmRenderSetVertexBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset stride:(NSUInteger)stride hasStride:(BOOL)hasStride
			atIndex:(NSUInteger)bufIndex slot:(NSUInteger)idx;
- (void)hmRenderSetFragmentBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)bufIndex slot:(NSUInteger)idx;
- (void)hmRenderDrawPrimitives:(MTLPrimitiveType)prim vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count
		 instanceCount:(NSUInteger)instances baseInstance:(NSUInteger)baseInstance slot:(NSUInteger)idx;
- (void)hmRenderDrawIndexed:(MTLPrimitiveType)prim indexCount:(NSUInteger)count indexType:(MTLIndexType)indexType
		indexBuffer:(id<MTLBuffer>)indexBuffer indexBufferOffset:(NSUInteger)indexOffset
	      instanceCount:(NSUInteger)instances baseVertex:(NSInteger)baseVertex baseInstance:(NSUInteger)baseInstance slot:(NSUInteger)idx;
- (void)hmRenderSetDepthStencil:(id<MTLDepthStencilState>)state slot:(NSUInteger)idx;
- (void)hmRenderSetDepthBias:(float)bias slopeScale:(float)slope clamp:(float)clamp slot:(NSUInteger)idx;
- (void)hmRenderSetDepthClipMode:(MTLDepthClipMode)mode slot:(NSUInteger)idx;
- (void)hmRenderSetCullMode:(MTLCullMode)mode slot:(NSUInteger)idx;
- (void)hmRenderSetFrontFacingWinding:(MTLWinding)winding slot:(NSUInteger)idx;
- (void)hmRenderSetTriangleFillMode:(MTLTriangleFillMode)mode slot:(NSUInteger)idx;

- (void)hmComputeSetPipeline:(id<MTLComputePipelineState>)pipeline atIndex:(NSUInteger)idx;
- (void)hmComputeSetKernelBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset stride:(NSUInteger)stride hasStride:(BOOL)hasStride
			 atIndex:(NSUInteger)bufIndex slot:(NSUInteger)idx;
- (void)hmComputeDispatch:(MTLSize)grid threadsPerThreadgroup:(MTLSize)tg nonUniform:(BOOL)nonUniform slot:(NSUInteger)idx;
- (void)hmComputeSetThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)memIndex slot:(NSUInteger)idx;
- (void)hmComputeSetStageInRegion:(MTLRegion)region slot:(NSUInteger)idx;
- (void)hmComputeSetImageblockWidth:(NSUInteger)width height:(NSUInteger)height slot:(NSUInteger)idx;

- (void)hmSetBarrier:(BOOL)on slot:(NSUInteger)idx;
@end

@implementation NamiMetalIndirectCommandBuffer

+ (void)load
{
	hm_adopt(self, @protocol(MTLIndirectCommandBuffer), "MTLIndirectCommandBuffer");
}

HM_REFUSES_OUT_LOUD

static BOOL
hm_icb_bool_prop(id obj, const char *selName, BOOL fallback)
{
	SEL s = sel_getUid(selName);
	if (obj != nil && [obj respondsToSelector:s]) {
		return ((BOOL (*)(id, SEL))objc_msgSend)(obj, s);
	}
	return fallback;
}

static NSUInteger
hm_icb_uint_prop(id obj, const char *selName, NSUInteger fallback)
{
	SEL s = sel_getUid(selName);
	if (obj != nil && [obj respondsToSelector:s]) {
		return ((NSUInteger (*)(id, SEL))objc_msgSend)(obj, s);
	}
	return fallback;
}

- (instancetype)initWithHakiosDevice:(NamiMetalDevice *)device
			  descriptor:(MTLIndirectCommandBufferDescriptor *)descriptor
		     maxCommandCount:(NSUInteger)maxCount
			     options:(MTLResourceOptions)options
{
	self = [super init];
	if (self == nil) return nil;

	_device = [device retain];
	_maxCommandCount = maxCount;
	_commandTypes = [descriptor commandTypes];
	_options = options;
	_inheritPipelineState = [descriptor inheritPipelineState];
	_inheritBuffers = [descriptor inheritBuffers];
	_inheritDepthStencilState = hm_icb_bool_prop(descriptor, "inheritDepthStencilState", YES);
	_inheritDepthBias = hm_icb_bool_prop(descriptor, "inheritDepthBias", YES);
	_inheritDepthClipMode = hm_icb_bool_prop(descriptor, "inheritDepthClipMode", YES);
	_inheritCullMode = hm_icb_bool_prop(descriptor, "inheritCullMode", YES);
	_inheritFrontFacingWinding = hm_icb_bool_prop(descriptor, "inheritFrontFacingWinding", YES);
	_inheritTriangleFillMode = hm_icb_bool_prop(descriptor, "inheritTriangleFillMode", YES);
	_supportDynamicAttributeStride = hm_icb_bool_prop(descriptor, "supportDynamicAttributeStride", NO);
	_maxVertexBufferBindCount = _inheritBuffers ? 0 : MIN([descriptor maxVertexBufferBindCount], (NSUInteger)HM_ICB_MAX_BUFFERS);
	_maxFragmentBufferBindCount = _inheritBuffers ? 0 : MIN([descriptor maxFragmentBufferBindCount], (NSUInteger)HM_ICB_MAX_BUFFERS);
	_maxKernelBufferBindCount = _inheritBuffers ? 0 : MIN([descriptor maxKernelBufferBindCount], (NSUInteger)HM_ICB_MAX_BUFFERS);
	_maxKernelThreadgroupMemoryBindCount = MIN(hm_icb_uint_prop(descriptor, "maxKernelThreadgroupMemoryBindCount", HM_ICB_MAX_TG_MEM),
						   (NSUInteger)HM_ICB_MAX_TG_MEM);
	_hakiosUniqueIdentifier = hm_next_resource_id();
	_lock = OS_UNFAIR_LOCK_INIT;

	const NSUInteger allocCount = maxCount > 0 ? maxCount : 1;
	const size_t slotBytes = (size_t)allocCount * sizeof(struct hm_icb_slot);
	const size_t gpuBytes = slotBytes < 64 ? 64 : slotBytes;

	_gpuBuffer = [device newBufferWithLength:gpuBytes options:MTLResourceStorageModeShared];
	if (_gpuBuffer == nil) {
		hm_print("refused: an indirect command buffer of %lu commands (%zu bytes): GPU buffer allocation failed\n",
			 (unsigned long)maxCount, gpuBytes);
		[self release];
		return nil;
	}
	void *contents = [_gpuBuffer contents];
	if (contents != NULL) {
		memset(contents, 0, gpuBytes);
	}
	_objs = (struct hm_icb_objs *)calloc(allocCount, sizeof(struct hm_icb_objs));
	if (_objs == NULL) {
		[self release];
		return nil;
	}
	return self;
}

- (void)dealloc
{
	if (_objs != NULL) {
		for (NSUInteger i = 0; i < _maxCommandCount; i++) {
			hm_icb_clear_objs(&_objs[i]);
		}
		free(_objs);
		_objs = NULL;
	}
	[_gpuBuffer release];
	[_device release];
	[super dealloc];
}

- (struct hm_icb_slot *)hmSlotTable
{
	return _gpuBuffer != nil ? (struct hm_icb_slot *)[_gpuBuffer contents] : NULL;
}

- (NamiMetalBuffer *)hakiosBuffer                  { return _gpuBuffer; }
- (MTLIndirectCommandType)hakiosCommandTypes       { return _commandTypes; }
- (BOOL)hakiosInheritPipelineState                 { return _inheritPipelineState; }
- (BOOL)hakiosInheritBuffers                       { return _inheritBuffers; }
- (BOOL)hakiosInheritDepthStencilState             { return _inheritDepthStencilState; }
- (BOOL)hakiosInheritDepthBias                     { return _inheritDepthBias; }
- (BOOL)hakiosInheritDepthClipMode                 { return _inheritDepthClipMode; }
- (BOOL)hakiosInheritCullMode                      { return _inheritCullMode; }
- (BOOL)hakiosInheritFrontFacingWinding            { return _inheritFrontFacingWinding; }
- (BOOL)hakiosInheritTriangleFillMode              { return _inheritTriangleFillMode; }
- (NSUInteger)hakiosMaxVertexBuffers               { return _maxVertexBufferBindCount; }
- (NSUInteger)hakiosMaxFragmentBuffers             { return _maxFragmentBufferBindCount; }
- (NSUInteger)hakiosMaxKernelBuffers               { return _maxKernelBufferBindCount; }

- (void)hakiosResetRange:(NSRange)range
{
	if (range.location >= _maxCommandCount || range.length == 0) return;
	const NSUInteger len = MIN(range.length, _maxCommandCount - range.location);
	os_unfair_lock_lock(&_lock);
	struct hm_icb_slot *slots = [self hmSlotTable];
	for (NSUInteger i = 0; i < len; i++) {
		const NSUInteger idx = range.location + i;
		if (slots != NULL) memset(&slots[idx], 0, sizeof(struct hm_icb_slot));
		hm_icb_clear_objs(&_objs[idx]);
	}
	os_unfair_lock_unlock(&_lock);
}

- (void)resetWithRange:(NSRange)range
{
	[self hakiosResetRange:range];
}

- (BOOL)hakiosCopyRange:(NSRange)sourceRange toICB:(NamiMetalIndirectCommandBuffer *)destination destinationIndex:(NSUInteger)destinationIndex
{
	if (destination == nil) return NO;
	if (sourceRange.location > _maxCommandCount || sourceRange.length > _maxCommandCount - sourceRange.location) return NO;
	if (destinationIndex > destination->_maxCommandCount || sourceRange.length > destination->_maxCommandCount - destinationIndex) return NO;
	if (sourceRange.length == 0) return YES;

	if (self == destination) {
		os_unfair_lock_lock(&_lock);
		struct hm_icb_slot *slots = [self hmSlotTable];
		const BOOL backward = destinationIndex > sourceRange.location;
		for (NSUInteger k = 0; k < sourceRange.length; k++) {
			const NSUInteger off = backward ? (sourceRange.length - 1 - k) : k;
			const NSUInteger srcIdx = sourceRange.location + off;
			const NSUInteger dstIdx = destinationIndex + off;
			if (srcIdx == dstIdx) continue;
			if (slots != NULL) slots[dstIdx] = slots[srcIdx];
			hm_icb_copy_objs(&_objs[dstIdx], &_objs[srcIdx]);
		}
		os_unfair_lock_unlock(&_lock);
		return YES;
	}

	NamiMetalIndirectCommandBuffer *first = ((uintptr_t)self < (uintptr_t)destination) ? self : destination;
	NamiMetalIndirectCommandBuffer *second = (first == self) ? destination : self;
	os_unfair_lock_lock(&first->_lock);
	os_unfair_lock_lock(&second->_lock);
	struct hm_icb_slot *srcSlots = [self hmSlotTable];
	struct hm_icb_slot *dstSlots = [destination hmSlotTable];
	for (NSUInteger k = 0; k < sourceRange.length; k++) {
		const NSUInteger srcIdx = sourceRange.location + k;
		const NSUInteger dstIdx = destinationIndex + k;
		if (srcSlots != NULL && dstSlots != NULL) dstSlots[dstIdx] = srcSlots[srcIdx];
		hm_icb_copy_objs(&destination->_objs[dstIdx], &_objs[srcIdx]);
	}
	os_unfair_lock_unlock(&second->_lock);
	os_unfair_lock_unlock(&first->_lock);
	return YES;
}

- (BOOL)hakiosSnapshotSlotAtIndex:(NSUInteger)index outSlot:(struct hm_icb_slot *)outSlot outObjs:(struct hm_icb_objs *)outObjs
{
	if (index >= _maxCommandCount || outSlot == NULL || outObjs == NULL) return NO;
	memset(outObjs, 0, sizeof(*outObjs));
	os_unfair_lock_lock(&_lock);
	struct hm_icb_slot *slots = [self hmSlotTable];
	if (slots == NULL) {
		os_unfair_lock_unlock(&_lock);
		return NO;
	}
	*outSlot = slots[index];
	if (outSlot->command_kind != HM_ICB_CMD_NONE) {
		outObjs->pipeline = [_objs[index].pipeline retain];
		for (uint32_t m = outSlot->vertex_buf_mask; m != 0; m &= m - 1) {
			const unsigned b = (unsigned)__builtin_ctz(m);
			if (b < HM_ICB_MAX_BUFFERS) outObjs->vertexBufs[b] = [_objs[index].vertexBufs[b] retain];
		}
		for (uint32_t m = outSlot->fragment_buf_mask; m != 0; m &= m - 1) {
			const unsigned b = (unsigned)__builtin_ctz(m);
			if (b < HM_ICB_MAX_BUFFERS) outObjs->fragmentBufs[b] = [_objs[index].fragmentBufs[b] retain];
		}
		outObjs->indexBuf = [_objs[index].indexBuf retain];
		outObjs->depthStencil = [_objs[index].depthStencil retain];
	}
	os_unfair_lock_unlock(&_lock);
	return YES;
}

- (void)hakiosReleaseSnapshotObjs:(struct hm_icb_objs *)objs
{
	hm_icb_clear_objs(objs);
}

/* --- <MTLIndirectCommandBuffer> & <MTLResource> --- */

- (NSUInteger)size                               { return _maxCommandCount; }
- (id<MTLDevice>)device                          { return (id<MTLDevice>)_device; }
- (MTLStorageMode)storageMode
{
	return (MTLStorageMode)((_options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift);
}
- (MTLCPUCacheMode)cpuCacheMode
{
	return (MTLCPUCacheMode)((_options & MTLResourceCPUCacheModeMask) >> MTLResourceCPUCacheModeShift);
}
- (MTLHazardTrackingMode)hazardTrackingMode
{
	return (MTLHazardTrackingMode)((_options & MTLResourceHazardTrackingModeMask) >> MTLResourceHazardTrackingModeShift);
}
- (MTLResourceOptions)resourceOptions            { return _options; }
- (NSUInteger)allocatedSize                      { return _gpuBuffer != nil ? [_gpuBuffer length] : 0; }
- (id<MTLHeap>)heap                              { return nil; }
- (NSUInteger)heapOffset                         { return 0; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state
{
	return _gpuBuffer != nil ? [(id<MTLResource>)_gpuBuffer setPurgeableState:state] : MTLPurgeableStateNonVolatile;
}
- (void)makeAliasable                            {}
- (BOOL)isAliasable                              { return NO; }
- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)task_id_token { (void)task_id_token; return KERN_SUCCESS; }
- (uint64_t)uniqueIdentifier                     { return _hakiosUniqueIdentifier; }
- (MTLResourceID)gpuResourceID
{
	MTLResourceID rid = { _gpuBuffer != nil ? [(id<MTLBuffer>)_gpuBuffer gpuAddress] : _hakiosUniqueIdentifier };
	return rid;
}

- (id)indirectRenderCommandAtIndex:(NSUInteger)commandIndex
{
	if ((_commandTypes & (MTLIndirectCommandTypeDraw | MTLIndirectCommandTypeDrawIndexed)) == 0) {
		HM_ONCE("refused: indirectRenderCommandAtIndex: on a compute-only indirect command buffer\n");
		return nil;
	}
	if (commandIndex >= _maxCommandCount) {
		hm_print("refused: indirectRenderCommandAtIndex:%lu out of bounds (size %lu)\n",
			 (unsigned long)commandIndex, (unsigned long)_maxCommandCount);
		return nil;
	}
	return [[[NamiMetalIndirectRenderCommand alloc] initWithICB:self index:commandIndex] autorelease];
}

- (id)indirectComputeCommandAtIndex:(NSUInteger)commandIndex
{
	if ((_commandTypes & (MTLIndirectCommandTypeConcurrentDispatch | MTLIndirectCommandTypeConcurrentDispatchThreads)) == 0) {
		HM_ONCE("refused: indirectComputeCommandAtIndex: on a render-only indirect command buffer\n");
		return nil;
	}
	if (commandIndex >= _maxCommandCount) {
		hm_print("refused: indirectComputeCommandAtIndex:%lu out of bounds (size %lu)\n",
			 (unsigned long)commandIndex, (unsigned long)_maxCommandCount);
		return nil;
	}
	return [[[NamiMetalIndirectComputeCommand alloc] initWithICB:self index:commandIndex] autorelease];
}

/* --- Private slot mutators (all serialized under _lock) --- */

- (void)hmRenderSetPipeline:(id<MTLRenderPipelineState>)pipeline atIndex:(NSUInteger)idx
{
	if (idx >= _maxCommandCount || _inheritPipelineState) return;
	if (pipeline != nil && ![pipeline isKindOfClass:[NamiMetalRenderPipelineState class]]) {
		HM_ONCE("refused: indirect render command received foreign render pipeline class %s\n",
			class_getName(object_getClass(pipeline)));
		return;
	}
	os_unfair_lock_lock(&_lock);
	struct hm_icb_slot *slots = [self hmSlotTable];
	[(id)pipeline retain];
	[_objs[idx].pipeline release];
	_objs[idx].pipeline = (id)pipeline;
	if (slots != NULL) {
		slots[idx].pipeline_id = pipeline != nil ? [pipeline gpuResourceID]._impl : 0;
		if (pipeline != nil) slots[idx].flags |= HM_ICB_FLAG_HAS_PIPELINE;
		else slots[idx].flags &= ~HM_ICB_FLAG_HAS_PIPELINE;
	}
	os_unfair_lock_unlock(&_lock);
}

- (void)hmRenderSetVertexBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset stride:(NSUInteger)stride hasStride:(BOOL)hasStride
			atIndex:(NSUInteger)bufIndex slot:(NSUInteger)idx
{
	if (idx >= _maxCommandCount || _inheritBuffers || bufIndex >= _maxVertexBufferBindCount || bufIndex >= HM_ICB_MAX_BUFFERS) return;
	if (buffer != nil && ![buffer isKindOfClass:[NamiMetalBuffer class]]) {
		HM_ONCE("refused: indirect render command vertex buffer at %lu is foreign class %s\n",
			(unsigned long)bufIndex, class_getName(object_getClass(buffer)));
		return;
	}
	os_unfair_lock_lock(&_lock);
	struct hm_icb_slot *slots = [self hmSlotTable];
	NamiMetalBuffer *nb = (NamiMetalBuffer *)buffer;
	[nb retain];
	[_objs[idx].vertexBufs[bufIndex] release];
	_objs[idx].vertexBufs[bufIndex] = nb;
	if (slots != NULL) {
		if (nb != nil) {
			slots[idx].vertex_buf_mask |= (1u << bufIndex);
			slots[idx].vertex_buf_addr[bufIndex] = [(id<MTLBuffer>)nb gpuAddress] + (uint64_t)offset;
			slots[idx].vertex_buf_offset[bufIndex] = (uint64_t)offset;
		} else {
			slots[idx].vertex_buf_mask &= ~(1u << bufIndex);
			slots[idx].vertex_buf_addr[bufIndex] = 0;
			slots[idx].vertex_buf_offset[bufIndex] = 0;
		}
		if (hasStride && stride != NSUIntegerMax) {
			slots[idx].vertex_stride_mask |= (1u << bufIndex);
			slots[idx].vertex_buf_stride[bufIndex] = (uint32_t)stride;
		} else {
			slots[idx].vertex_stride_mask &= ~(1u << bufIndex);
			slots[idx].vertex_buf_stride[bufIndex] = 0;
		}
	}
	os_unfair_lock_unlock(&_lock);
}

- (void)hmRenderSetFragmentBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)bufIndex slot:(NSUInteger)idx
{
	if (idx >= _maxCommandCount || _inheritBuffers || bufIndex >= _maxFragmentBufferBindCount || bufIndex >= HM_ICB_MAX_BUFFERS) return;
	if (buffer != nil && ![buffer isKindOfClass:[NamiMetalBuffer class]]) {
		HM_ONCE("refused: indirect render command fragment buffer at %lu is foreign class %s\n",
			(unsigned long)bufIndex, class_getName(object_getClass(buffer)));
		return;
	}
	os_unfair_lock_lock(&_lock);
	struct hm_icb_slot *slots = [self hmSlotTable];
	NamiMetalBuffer *nb = (NamiMetalBuffer *)buffer;
	[nb retain];
	[_objs[idx].fragmentBufs[bufIndex] release];
	_objs[idx].fragmentBufs[bufIndex] = nb;
	if (slots != NULL) {
		if (nb != nil) {
			slots[idx].fragment_buf_mask |= (1u << bufIndex);
			slots[idx].fragment_buf_addr[bufIndex] = [(id<MTLBuffer>)nb gpuAddress] + (uint64_t)offset;
			slots[idx].fragment_buf_offset[bufIndex] = (uint64_t)offset;
		} else {
			slots[idx].fragment_buf_mask &= ~(1u << bufIndex);
			slots[idx].fragment_buf_addr[bufIndex] = 0;
			slots[idx].fragment_buf_offset[bufIndex] = 0;
		}
	}
	os_unfair_lock_unlock(&_lock);
}

- (void)hmRenderDrawPrimitives:(MTLPrimitiveType)prim vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count
		 instanceCount:(NSUInteger)instances baseInstance:(NSUInteger)baseInstance slot:(NSUInteger)idx
{
	if (idx >= _maxCommandCount || (_commandTypes & MTLIndirectCommandTypeDraw) == 0) return;
	os_unfair_lock_lock(&_lock);
	struct hm_icb_slot *slots = [self hmSlotTable];
	[_objs[idx].indexBuf release];
	_objs[idx].indexBuf = nil;
	if (slots != NULL) {
		slots[idx].command_kind = HM_ICB_CMD_DRAW;
		slots[idx].primitive_type = (uint32_t)prim;
		slots[idx].vertex_start = (uint32_t)start;
		slots[idx].vertex_count = (uint32_t)count;
		slots[idx].instance_count = (uint32_t)instances;
		slots[idx].base_vertex = 0;
		slots[idx].base_instance = (uint32_t)baseInstance;
		slots[idx].index_buf_addr = 0;
		slots[idx].index_buf_offset = 0;
	}
	os_unfair_lock_unlock(&_lock);
}

- (void)hmRenderDrawIndexed:(MTLPrimitiveType)prim indexCount:(NSUInteger)count indexType:(MTLIndexType)indexType
		indexBuffer:(id<MTLBuffer>)indexBuffer indexBufferOffset:(NSUInteger)indexOffset
	      instanceCount:(NSUInteger)instances baseVertex:(NSInteger)baseVertex baseInstance:(NSUInteger)baseInstance slot:(NSUInteger)idx
{
	if (idx >= _maxCommandCount || (_commandTypes & MTLIndirectCommandTypeDrawIndexed) == 0) return;
	if (indexBuffer == nil || ![indexBuffer isKindOfClass:[NamiMetalBuffer class]]) {
		HM_ONCE("refused: indirect indexed draw missing or foreign index buffer\n");
		return;
	}
	os_unfair_lock_lock(&_lock);
	struct hm_icb_slot *slots = [self hmSlotTable];
	NamiMetalBuffer *nb = (NamiMetalBuffer *)indexBuffer;
	[nb retain];
	[_objs[idx].indexBuf release];
	_objs[idx].indexBuf = nb;
	if (slots != NULL) {
		slots[idx].command_kind = HM_ICB_CMD_DRAW_INDEXED;
		slots[idx].primitive_type = (uint32_t)prim;
		slots[idx].index_type = (uint32_t)indexType;
		slots[idx].vertex_start = 0;
		slots[idx].vertex_count = (uint32_t)count;
		slots[idx].instance_count = (uint32_t)instances;
		slots[idx].base_vertex = (int32_t)baseVertex;
		slots[idx].base_instance = (uint32_t)baseInstance;
		slots[idx].index_buf_addr = [(id<MTLBuffer>)nb gpuAddress] + (uint64_t)indexOffset;
		slots[idx].index_buf_offset = (uint64_t)indexOffset;
	}
	os_unfair_lock_unlock(&_lock);
}

- (void)hmRenderSetDepthStencil:(id<MTLDepthStencilState>)state slot:(NSUInteger)idx
{
	if (idx >= _maxCommandCount || _inheritDepthStencilState) return;
	if (state != nil && ![state isKindOfClass:[NamiMetalDepthStencilState class]]) return;
	os_unfair_lock_lock(&_lock);
	struct hm_icb_slot *slots = [self hmSlotTable];
	NamiMetalDepthStencilState *ds = (NamiMetalDepthStencilState *)state;
	[ds retain];
	[_objs[idx].depthStencil release];
	_objs[idx].depthStencil = ds;
	if (slots != NULL) slots[idx].flags |= HM_ICB_FLAG_HAS_DEPTH_STENCIL;
	os_unfair_lock_unlock(&_lock);
}

- (void)hmRenderSetDepthBias:(float)bias slopeScale:(float)slope clamp:(float)clamp slot:(NSUInteger)idx
{
	if (idx >= _maxCommandCount || _inheritDepthBias) return;
	os_unfair_lock_lock(&_lock);
	struct hm_icb_slot *slots = [self hmSlotTable];
	if (slots != NULL) {
		slots[idx].depth_bias = bias;
		slots[idx].depth_slope_scale = slope;
		slots[idx].depth_bias_clamp = clamp;
		slots[idx].flags |= HM_ICB_FLAG_HAS_DEPTH_BIAS;
	}
	os_unfair_lock_unlock(&_lock);
}

- (void)hmRenderSetDepthClipMode:(MTLDepthClipMode)mode slot:(NSUInteger)idx
{
	if (idx >= _maxCommandCount || _inheritDepthClipMode) return;
	os_unfair_lock_lock(&_lock);
	struct hm_icb_slot *slots = [self hmSlotTable];
	if (slots != NULL) {
		slots[idx].depth_clip_mode = (uint32_t)mode;
		slots[idx].flags |= HM_ICB_FLAG_HAS_DEPTH_CLIP;
	}
	os_unfair_lock_unlock(&_lock);
}

- (void)hmRenderSetCullMode:(MTLCullMode)mode slot:(NSUInteger)idx
{
	if (idx >= _maxCommandCount || _inheritCullMode) return;
	os_unfair_lock_lock(&_lock);
	struct hm_icb_slot *slots = [self hmSlotTable];
	if (slots != NULL) {
		slots[idx].cull_mode = (uint32_t)mode;
		slots[idx].flags |= HM_ICB_FLAG_HAS_CULL_MODE;
	}
	os_unfair_lock_unlock(&_lock);
}

- (void)hmRenderSetFrontFacingWinding:(MTLWinding)winding slot:(NSUInteger)idx
{
	if (idx >= _maxCommandCount || _inheritFrontFacingWinding) return;
	os_unfair_lock_lock(&_lock);
	struct hm_icb_slot *slots = [self hmSlotTable];
	if (slots != NULL) {
		slots[idx].front_winding = (uint32_t)winding;
		slots[idx].flags |= HM_ICB_FLAG_HAS_WINDING;
	}
	os_unfair_lock_unlock(&_lock);
}

- (void)hmRenderSetTriangleFillMode:(MTLTriangleFillMode)mode slot:(NSUInteger)idx
{
	if (idx >= _maxCommandCount || _inheritTriangleFillMode) return;
	os_unfair_lock_lock(&_lock);
	struct hm_icb_slot *slots = [self hmSlotTable];
	if (slots != NULL) {
		slots[idx].fill_mode = (uint32_t)mode;
		slots[idx].flags |= HM_ICB_FLAG_HAS_FILL_MODE;
	}
	os_unfair_lock_unlock(&_lock);
}

- (void)hmComputeSetPipeline:(id<MTLComputePipelineState>)pipeline atIndex:(NSUInteger)idx
{
	if (idx >= _maxCommandCount || _inheritPipelineState) return;
	if (pipeline != nil && ![pipeline isKindOfClass:[NamiMetalComputePipelineState class]]) {
		HM_ONCE("refused: indirect compute command received foreign compute pipeline class %s\n",
			class_getName(object_getClass(pipeline)));
		return;
	}
	os_unfair_lock_lock(&_lock);
	struct hm_icb_slot *slots = [self hmSlotTable];
	[(id)pipeline retain];
	[_objs[idx].pipeline release];
	_objs[idx].pipeline = (id)pipeline;
	if (slots != NULL) {
		slots[idx].pipeline_id = pipeline != nil ? [pipeline gpuResourceID]._impl : 0;
		if (pipeline != nil) slots[idx].flags |= HM_ICB_FLAG_HAS_PIPELINE;
		else slots[idx].flags &= ~HM_ICB_FLAG_HAS_PIPELINE;
	}
	os_unfair_lock_unlock(&_lock);
}

- (void)hmComputeSetKernelBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset stride:(NSUInteger)stride hasStride:(BOOL)hasStride
			 atIndex:(NSUInteger)bufIndex slot:(NSUInteger)idx
{
	if (idx >= _maxCommandCount || _inheritBuffers || bufIndex >= _maxKernelBufferBindCount || bufIndex >= HM_ICB_MAX_BUFFERS) return;
	if (buffer != nil && ![buffer isKindOfClass:[NamiMetalBuffer class]]) {
		HM_ONCE("refused: indirect compute command kernel buffer at %lu is foreign class %s\n",
			(unsigned long)bufIndex, class_getName(object_getClass(buffer)));
		return;
	}
	os_unfair_lock_lock(&_lock);
	struct hm_icb_slot *slots = [self hmSlotTable];
	NamiMetalBuffer *nb = (NamiMetalBuffer *)buffer;
	[nb retain];
	[_objs[idx].vertexBufs[bufIndex] release];
	_objs[idx].vertexBufs[bufIndex] = nb;
	if (slots != NULL) {
		if (nb != nil) {
			slots[idx].vertex_buf_mask |= (1u << bufIndex);
			slots[idx].vertex_buf_addr[bufIndex] = [(id<MTLBuffer>)nb gpuAddress] + (uint64_t)offset;
			slots[idx].vertex_buf_offset[bufIndex] = (uint64_t)offset;
		} else {
			slots[idx].vertex_buf_mask &= ~(1u << bufIndex);
			slots[idx].vertex_buf_addr[bufIndex] = 0;
			slots[idx].vertex_buf_offset[bufIndex] = 0;
		}
		if (hasStride && stride != NSUIntegerMax) {
			slots[idx].vertex_stride_mask |= (1u << bufIndex);
			slots[idx].vertex_buf_stride[bufIndex] = (uint32_t)stride;
		} else {
			slots[idx].vertex_stride_mask &= ~(1u << bufIndex);
			slots[idx].vertex_buf_stride[bufIndex] = 0;
		}
	}
	os_unfair_lock_unlock(&_lock);
}

- (void)hmComputeDispatch:(MTLSize)grid threadsPerThreadgroup:(MTLSize)tg nonUniform:(BOOL)nonUniform slot:(NSUInteger)idx
{
	const MTLIndirectCommandType need = nonUniform ? MTLIndirectCommandTypeConcurrentDispatchThreads
						       : MTLIndirectCommandTypeConcurrentDispatch;
	if (idx >= _maxCommandCount || (_commandTypes & need) == 0) return;
	os_unfair_lock_lock(&_lock);
	struct hm_icb_slot *slots = [self hmSlotTable];
	if (slots != NULL) {
		slots[idx].command_kind = nonUniform ? HM_ICB_CMD_CONCURRENT_DISPATCH_THREADS : HM_ICB_CMD_CONCURRENT_DISPATCH;
		slots[idx].grid_size[0] = (uint32_t)grid.width;
		slots[idx].grid_size[1] = (uint32_t)grid.height;
		slots[idx].grid_size[2] = (uint32_t)grid.depth;
		slots[idx].tg_size[0] = (uint32_t)tg.width;
		slots[idx].tg_size[1] = (uint32_t)tg.height;
		slots[idx].tg_size[2] = (uint32_t)tg.depth;
	}
	os_unfair_lock_unlock(&_lock);
}

- (void)hmComputeSetThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)memIndex slot:(NSUInteger)idx
{
	if (idx >= _maxCommandCount || memIndex >= HM_ICB_MAX_TG_MEM) return;
	os_unfair_lock_lock(&_lock);
	struct hm_icb_slot *slots = [self hmSlotTable];
	if (slots != NULL) {
		slots[idx].tg_mem_mask |= (1u << memIndex);
		slots[idx].tg_mem_len[memIndex] = (uint32_t)length;
	}
	os_unfair_lock_unlock(&_lock);
}

- (void)hmComputeSetStageInRegion:(MTLRegion)region slot:(NSUInteger)idx
{
	if (idx >= _maxCommandCount) return;
	os_unfair_lock_lock(&_lock);
	struct hm_icb_slot *slots = [self hmSlotTable];
	if (slots != NULL) {
		slots[idx].stage_in_origin[0] = (uint32_t)region.origin.x;
		slots[idx].stage_in_origin[1] = (uint32_t)region.origin.y;
		slots[idx].stage_in_origin[2] = (uint32_t)region.origin.z;
		slots[idx].stage_in_size[0] = (uint32_t)region.size.width;
		slots[idx].stage_in_size[1] = (uint32_t)region.size.height;
		slots[idx].stage_in_size[2] = (uint32_t)region.size.depth;
		slots[idx].flags |= HM_ICB_FLAG_HAS_STAGE_IN;
	}
	os_unfair_lock_unlock(&_lock);
}

- (void)hmComputeSetImageblockWidth:(NSUInteger)width height:(NSUInteger)height slot:(NSUInteger)idx
{
	if (idx >= _maxCommandCount) return;
	if (width != 0 || height != 0) {
		HM_ONCE("indirect compute command setImageblockWidth:%lu height:%lu (sysmem GPU has no tile imageblock; stored as no-op)\n",
			(unsigned long)width, (unsigned long)height);
	}
	os_unfair_lock_lock(&_lock);
	struct hm_icb_slot *slots = [self hmSlotTable];
	if (slots != NULL) {
		slots[idx].imageblock_w = (uint32_t)width;
		slots[idx].imageblock_h = (uint32_t)height;
	}
	os_unfair_lock_unlock(&_lock);
}

- (void)hmSetBarrier:(BOOL)on slot:(NSUInteger)idx
{
	if (idx >= _maxCommandCount) return;
	os_unfair_lock_lock(&_lock);
	struct hm_icb_slot *slots = [self hmSlotTable];
	if (slots != NULL) {
		if (on) slots[idx].flags |= HM_ICB_FLAG_BARRIER;
		else slots[idx].flags &= ~HM_ICB_FLAG_BARRIER;
	}
	os_unfair_lock_unlock(&_lock);
}

@end

/* ============================================================================================================
 * NamiMetalIndirectRenderCommand (<MTLIndirectRenderCommand>)
 * ============================================================================================================ */

@implementation NamiMetalIndirectRenderCommand

+ (void)load
{
	hm_adopt(self, @protocol(MTLIndirectRenderCommand), "MTLIndirectRenderCommand");
}

HM_REFUSES_OUT_LOUD

- (instancetype)initWithICB:(NamiMetalIndirectCommandBuffer *)icb index:(NSUInteger)index
{
	self = [super init];
	if (self == nil) return nil;
	_icb = [icb retain];
	_index = index;
	return self;
}

- (void)dealloc
{
	[_icb release];
	[super dealloc];
}

- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)pipelineState
{
	[_icb hmRenderSetPipeline:pipelineState atIndex:_index];
}

- (void)setVertexBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	[_icb hmRenderSetVertexBuffer:buffer offset:offset stride:NSUIntegerMax hasStride:NO atIndex:index slot:_index];
}

- (void)setVertexBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index
{
	[_icb hmRenderSetVertexBuffer:buffer offset:offset stride:stride hasStride:YES atIndex:index slot:_index];
}

- (void)setFragmentBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	[_icb hmRenderSetFragmentBuffer:buffer offset:offset atIndex:index slot:_index];
}

- (void)drawPrimitives:(MTLPrimitiveType)primitiveType vertexStart:(NSUInteger)vertexStart vertexCount:(NSUInteger)vertexCount
	 instanceCount:(NSUInteger)instanceCount baseInstance:(NSUInteger)baseInstance
{
	[_icb hmRenderDrawPrimitives:primitiveType vertexStart:vertexStart vertexCount:vertexCount
		       instanceCount:instanceCount baseInstance:baseInstance slot:_index];
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType indexCount:(NSUInteger)indexCount indexType:(MTLIndexType)indexType
		  indexBuffer:(id<MTLBuffer>)indexBuffer indexBufferOffset:(NSUInteger)indexBufferOffset
		instanceCount:(NSUInteger)instanceCount baseVertex:(NSInteger)baseVertex baseInstance:(NSUInteger)baseInstance
{
	[_icb hmRenderDrawIndexed:primitiveType indexCount:indexCount indexType:indexType indexBuffer:indexBuffer
		indexBufferOffset:indexBufferOffset instanceCount:instanceCount baseVertex:baseVertex baseInstance:baseInstance slot:_index];
}

- (void)setBarrier   { [_icb hmSetBarrier:YES slot:_index]; }
- (void)clearBarrier { [_icb hmSetBarrier:NO slot:_index]; }

- (void)setDepthStencilState:(id<MTLDepthStencilState>)depthStencilState { [_icb hmRenderSetDepthStencil:depthStencilState slot:_index]; }
- (void)setDepthBias:(float)depthBias slopeScale:(float)slopeScale clamp:(float)clamp
{
	[_icb hmRenderSetDepthBias:depthBias slopeScale:slopeScale clamp:clamp slot:_index];
}
- (void)setDepthClipMode:(MTLDepthClipMode)depthClipMode         { [_icb hmRenderSetDepthClipMode:depthClipMode slot:_index]; }
- (void)setCullMode:(MTLCullMode)cullMode                        { [_icb hmRenderSetCullMode:cullMode slot:_index]; }
- (void)setFrontFacingWinding:(MTLWinding)frontFacingWinding     { [_icb hmRenderSetFrontFacingWinding:frontFacingWinding slot:_index]; }
- (void)setTriangleFillMode:(MTLTriangleFillMode)fillMode        { [_icb hmRenderSetTriangleFillMode:fillMode slot:_index]; }

- (void)reset
{
	[_icb hakiosResetRange:NSMakeRange(_index, 1)];
}

@end

/* ============================================================================================================
 * NamiMetalIndirectComputeCommand (<MTLIndirectComputeCommand>)
 * ============================================================================================================ */

@implementation NamiMetalIndirectComputeCommand

+ (void)load
{
	hm_adopt(self, @protocol(MTLIndirectComputeCommand), "MTLIndirectComputeCommand");
}

HM_REFUSES_OUT_LOUD

- (instancetype)initWithICB:(NamiMetalIndirectCommandBuffer *)icb index:(NSUInteger)index
{
	self = [super init];
	if (self == nil) return nil;
	_icb = [icb retain];
	_index = index;
	return self;
}

- (void)dealloc
{
	[_icb release];
	[super dealloc];
}

- (void)setComputePipelineState:(id<MTLComputePipelineState>)pipelineState
{
	[_icb hmComputeSetPipeline:pipelineState atIndex:_index];
}

- (void)setKernelBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	[_icb hmComputeSetKernelBuffer:buffer offset:offset stride:NSUIntegerMax hasStride:NO atIndex:index slot:_index];
}

- (void)setKernelBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index
{
	[_icb hmComputeSetKernelBuffer:buffer offset:offset stride:stride hasStride:YES atIndex:index slot:_index];
}

- (void)concurrentDispatchThreadgroups:(MTLSize)threadgroupsPerGrid threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup
{
	[_icb hmComputeDispatch:threadgroupsPerGrid threadsPerThreadgroup:threadsPerThreadgroup nonUniform:NO slot:_index];
}

- (void)concurrentDispatchThreads:(MTLSize)threadsPerGrid threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup
{
	[_icb hmComputeDispatch:threadsPerGrid threadsPerThreadgroup:threadsPerThreadgroup nonUniform:YES slot:_index];
}

- (void)setBarrier   { [_icb hmSetBarrier:YES slot:_index]; }
- (void)clearBarrier { [_icb hmSetBarrier:NO slot:_index]; }

- (void)setImageblockWidth:(NSUInteger)width height:(NSUInteger)height
{
	[_icb hmComputeSetImageblockWidth:width height:height slot:_index];
}

- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index
{
	[_icb hmComputeSetThreadgroupMemoryLength:length atIndex:index slot:_index];
}

- (void)setStageInRegion:(MTLRegion)region
{
	[_icb hmComputeSetStageInRegion:region slot:_index];
}

- (void)reset
{
	[_icb hakiosResetRange:NSMakeRange(_index, 1)];
}

@end
