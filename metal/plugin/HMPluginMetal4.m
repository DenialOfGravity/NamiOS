/*
 * HMPluginMetal4.m — Metal 4 API surface (MTL4CommandQueue, MTL4CommandAllocator,
 * MTL4CommandBuffer, MTL4ArgumentTable, MTL4ComputeCommandEncoder, MTL4RenderCommandEncoder,
 * MTL4Compiler, MTL4CounterHeap, MTL4BinaryFunction, MTLTensor) over NamiMetalDevice's
 * Metal 3 / hakios-metal runtime (GPU-55 G5.1).
 *
 * Manual Reference Counting (-fno-objc-arc). Does not modify HMPluginInternal.h or other plugin TUs.
 */
#import "HMPluginInternal.h"

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunguarded-availability-new"

#import <Metal/MTL4ArgumentTable.h>
#import <Metal/MTL4BinaryFunction.h>
#import <Metal/MTL4BinaryFunctionDescriptor.h>
#import <Metal/MTL4BufferRange.h>
#import <Metal/MTL4CommandAllocator.h>
#import <Metal/MTL4CommandBuffer.h>
#import <Metal/MTL4CommandEncoder.h>
#import <Metal/MTL4CommandQueue.h>
#import <Metal/MTL4CommitFeedback.h>
#import <Metal/MTL4Compiler.h>
#import <Metal/MTL4CompilerTask.h>
#import <Metal/MTL4ComputeCommandEncoder.h>
#import <Metal/MTL4ComputePipeline.h>
#import <Metal/MTL4Counters.h>
#import <Metal/MTL4FunctionDescriptor.h>
#import <Metal/MTL4LibraryDescriptor.h>
#import <Metal/MTL4LibraryFunctionDescriptor.h>
#import <Metal/MTL4LinkingDescriptor.h>
#import <Metal/MTL4PipelineState.h>
#import <Metal/MTL4RenderCommandEncoder.h>
#import <Metal/MTL4RenderPass.h>
#import <Metal/MTL4RenderPipeline.h>
#import <Metal/MTL4SpecializedFunctionDescriptor.h>
#import <Metal/MTL4StitchedFunctionDescriptor.h>
#import <Metal/MTLTensor.h>

/* Local forward declarations for NamiMetalDevice / NamiMetalBuffer selectors implemented in other TUs */
@interface NamiMetalDevice (NamiMetal4CrossTU)
- (id<MTLCommandQueue>)newCommandQueue;
- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor
							     options:(MTLPipelineOption)options
							  reflection:(MTLComputePipelineReflection **)reflection
							       error:(NSError **)error;
- (id<MTLDynamicLibrary>)newDynamicLibrary:(id<MTLLibrary>)library error:(NSError **)error;
- (id<MTLDynamicLibrary>)newDynamicLibraryWithURL:(NSURL *)url error:(NSError **)error;
- (id<MTLLibrary>)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)descriptor error:(NSError **)error;
@end

@interface NamiMetalBuffer (NamiMetal4CrossTU)
- (uint64_t)gpuAddress;
- (MTLStorageMode)storageMode;
- (MTLCPUCacheMode)cpuCacheMode;
- (MTLHazardTrackingMode)hazardTrackingMode;
- (MTLResourceOptions)resourceOptions;
- (id<MTLHeap>)heap;
@end

@interface NamiMetalTexture (NamiMetal4CrossTU)
- (MTLResourceID)gpuResourceID;
@end

@interface NamiMetalSamplerState (NamiMetal4CrossTU)
- (MTLResourceID)gpuResourceID;
@end

@interface NamiMetalVisibleFunctionTable (NamiMetal4CrossTU)
- (MTLResourceID)gpuResourceID;
@end

/* --- Live resource registry (maps GPU addresses & MTLResourceIDs back to NamiMetal objects) ------------------ */
/*
 * Metal 4 binds buffers by MTLGPUAddress and textures/samplers/tensors/VFTs by MTLResourceID.
 * In addition to scanning MTLResidencySet allocations attached to the queue/CB at replay time,
 * we passively record resources whose -gpuAddress / -gpuResourceID was queried (e.g. samplers,
 * which are not MTLAllocation and cannot be added to a residency set) using an associated-object
 * dealloc sentinel so entries are automatically removed on dealloc without swizzling -dealloc.
 */
struct hm4_res_entry {
	uint64_t key;
	uint64_t length;
	__unsafe_unretained id obj;
	uint8_t kind; /* 1=buffer, 2=texture, 3=sampler, 4=tensor, 5=vft */
};

static os_unfair_lock hm4_reg_lock = OS_UNFAIR_LOCK_INIT;
static struct hm4_res_entry *hm4_reg_entries = NULL;
static size_t hm4_reg_count = 0;
static size_t hm4_reg_cap = 0;
static char hm4_sentinel_assoc_key;

@interface NamiMetal4RegSentinel : NSObject {
@public
	uint64_t _key;
	uint8_t _kind;
	__unsafe_unretained id _owner;
}
@end

static void
hm4_reg_remove(uint64_t key, uint8_t kind, id owner)
{
	os_unfair_lock_lock(&hm4_reg_lock);
	for (size_t i = 0; i < hm4_reg_count; i++) {
		if (hm4_reg_entries[i].key == key && hm4_reg_entries[i].kind == kind && hm4_reg_entries[i].obj == owner) {
			hm4_reg_entries[i] = hm4_reg_entries[--hm4_reg_count];
			break;
		}
	}
	os_unfair_lock_unlock(&hm4_reg_lock);
}

@implementation NamiMetal4RegSentinel
- (void)dealloc
{
	hm4_reg_remove(_key, _kind, _owner);
	[super dealloc];
}
@end

static void
hm4_reg_add(uint64_t key, uint64_t length, uint8_t kind, id obj)
{
	if (key == 0 || obj == nil) return;
	if (objc_getAssociatedObject(obj, &hm4_sentinel_assoc_key) != nil) return;

	NamiMetal4RegSentinel *s = [[NamiMetal4RegSentinel alloc] init];
	if (s == nil) return;
	s->_key = key;
	s->_kind = kind;
	s->_owner = obj;
	objc_setAssociatedObject(obj, &hm4_sentinel_assoc_key, s, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	[s release];

	os_unfair_lock_lock(&hm4_reg_lock);
	if (hm4_reg_count == hm4_reg_cap) {
		size_t ncap = hm4_reg_cap == 0 ? 64 : hm4_reg_cap * 2;
		struct hm4_res_entry *n = (struct hm4_res_entry *)realloc(hm4_reg_entries, ncap * sizeof(*n));
		if (n == NULL) {
			os_unfair_lock_unlock(&hm4_reg_lock);
			return;
		}
		hm4_reg_entries = n;
		hm4_reg_cap = ncap;
	}
	hm4_reg_entries[hm4_reg_count++] = (struct hm4_res_entry){ key, length, obj, kind };
	os_unfair_lock_unlock(&hm4_reg_lock);
}

/* Swizzle -gpuAddress on NamiMetalBuffer and -gpuResourceID on NamiMetalTexture / Sampler / VFT
 * to passively track resources referenced by Metal 4 argument tables (zero overhead on Metal 3 UI). */
static uint64_t (*hm4_orig_buf_gpuAddress)(id, SEL);
static MTLResourceID (*hm4_orig_tex_gpuResourceID)(id, SEL);
static MTLResourceID (*hm4_orig_samp_gpuResourceID)(id, SEL);
static MTLResourceID (*hm4_orig_vft_gpuResourceID)(id, SEL);

static uint64_t
hm4_hook_buf_gpuAddress(id self, SEL _cmd)
{
	uint64_t addr = hm4_orig_buf_gpuAddress(self, _cmd);
	if (addr != 0) hm4_reg_add(addr, (uint64_t)[(NamiMetalBuffer *)self length], 1, self);
	return addr;
}

static MTLResourceID
hm4_hook_tex_gpuResourceID(id self, SEL _cmd)
{
	MTLResourceID rid = hm4_orig_tex_gpuResourceID(self, _cmd);
	if (rid._impl != 0) hm4_reg_add(rid._impl, 0, 2, self);
	return rid;
}

static MTLResourceID
hm4_hook_samp_gpuResourceID(id self, SEL _cmd)
{
	MTLResourceID rid = hm4_orig_samp_gpuResourceID(self, _cmd);
	if (rid._impl != 0) hm4_reg_add(rid._impl, 0, 3, self);
	return rid;
}

static MTLResourceID
hm4_hook_vft_gpuResourceID(id self, SEL _cmd)
{
	MTLResourceID rid = hm4_orig_vft_gpuResourceID(self, _cmd);
	if (rid._impl != 0) hm4_reg_add(rid._impl, 0, 5, self);
	return rid;
}

static void
hm4_install_hooks(void)
{
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		Method m;
		if ((m = class_getInstanceMethod([NamiMetalBuffer class], @selector(gpuAddress))) != NULL) {
			hm4_orig_buf_gpuAddress = (uint64_t (*)(id, SEL))method_setImplementation(m, (IMP)hm4_hook_buf_gpuAddress);
		}
		if ((m = class_getInstanceMethod([NamiMetalTexture class], @selector(gpuResourceID))) != NULL) {
			hm4_orig_tex_gpuResourceID = (MTLResourceID (*)(id, SEL))method_setImplementation(m, (IMP)hm4_hook_tex_gpuResourceID);
		}
		if ((m = class_getInstanceMethod([NamiMetalSamplerState class], @selector(gpuResourceID))) != NULL) {
			hm4_orig_samp_gpuResourceID = (MTLResourceID (*)(id, SEL))method_setImplementation(m, (IMP)hm4_hook_samp_gpuResourceID);
		}
		if ((m = class_getInstanceMethod([NamiMetalVisibleFunctionTable class], @selector(gpuResourceID))) != NULL) {
			hm4_orig_vft_gpuResourceID = (MTLResourceID (*)(id, SEL))method_setImplementation(m, (IMP)hm4_hook_vft_gpuResourceID);
		}
	});
}

@class NamiMetalTensor;

static id<MTLBuffer>
hm4_resolve_buffer_address(uint64_t addr, NSArray *residencySets, NSUInteger *outOffset)
{
	if (addr == 0) return nil;
	if (outOffset != NULL) *outOffset = 0;

	/* 1. Search attached MTLResidencySets first (authoritative in Metal 4). */
	for (id rs in residencySets) {
		NSArray *allocs = [rs isKindOfClass:[NamiMetalResidencySet class]]
				      ? [(NamiMetalResidencySet *)rs hakiosCommittedAllocations]
				      : ([rs respondsToSelector:@selector(allAllocations)] ? [rs allAllocations] : nil);
		for (id obj in allocs) {
			if ([obj conformsToProtocol:@protocol(MTLBuffer)] || [obj isKindOfClass:[NamiMetalBuffer class]]) {
				uint64_t base = [(id<MTLBuffer>)obj gpuAddress];
				uint64_t len = (uint64_t)[(id<MTLBuffer>)obj length];
				if (base != 0 && addr >= base && addr < base + len) {
					if (outOffset != NULL) *outOffset = (NSUInteger)(addr - base);
					return (id<MTLBuffer>)obj;
				}
			} else if ([obj respondsToSelector:@selector(buffer)] && [obj respondsToSelector:@selector(bufferOffset)]) {
				id<MTLBuffer> tb = [obj buffer];
				if (tb != nil) {
					uint64_t base = [tb gpuAddress];
					uint64_t len = (uint64_t)[tb length];
					if (base != 0 && addr >= base && addr < base + len) {
						if (outOffset != NULL) *outOffset = (NSUInteger)(addr - base);
						return tb;
					}
				}
			}
		}
	}

	/* 2. Fall back to live resource registry. */
	id<MTLBuffer> found = nil;
	os_unfair_lock_lock(&hm4_reg_lock);
	for (size_t i = 0; i < hm4_reg_count; i++) {
		if (hm4_reg_entries[i].kind == 1) {
			uint64_t base = hm4_reg_entries[i].key;
			uint64_t len = hm4_reg_entries[i].length;
			if (addr >= base && addr < base + len) {
				found = (id<MTLBuffer>)hm4_reg_entries[i].obj;
				if (outOffset != NULL) *outOffset = (NSUInteger)(addr - base);
				break;
			}
		}
	}
	os_unfair_lock_unlock(&hm4_reg_lock);
	return found;
}

static id
hm4_resolve_resource_id(uint64_t rid, uint8_t wantKind, NSArray *residencySets)
{
	if (rid == 0) return nil;
	if (wantKind == 2 || wantKind == 0) {
		for (id rs in residencySets) {
			NSArray *allocs = [rs isKindOfClass:[NamiMetalResidencySet class]]
					      ? [(NamiMetalResidencySet *)rs hakiosCommittedAllocations]
					      : ([rs respondsToSelector:@selector(allAllocations)] ? [rs allAllocations] : nil);
			for (id obj in allocs) {
				if ([obj respondsToSelector:@selector(gpuResourceID)]) {
					MTLResourceID cur = [obj gpuResourceID];
					if (cur._impl == rid) return obj;
				}
			}
		}
	}
	id found = nil;
	os_unfair_lock_lock(&hm4_reg_lock);
	for (size_t i = 0; i < hm4_reg_count; i++) {
		if (hm4_reg_entries[i].key == rid && (wantKind == 0 || hm4_reg_entries[i].kind == wantKind)) {
			found = hm4_reg_entries[i].obj;
			break;
		}
	}
	os_unfair_lock_unlock(&hm4_reg_lock);
	return found;
}

static NSError *
hm4_error(NSString *domain, NSInteger code, NSString *msg)
{
	NSDictionary *info = msg != nil ? @{ NSLocalizedDescriptionKey: msg } : nil;
	return [NSError errorWithDomain:(domain ?: @"NamiMetal4ErrorDomain") code:code userInfo:info];
}

/* --- NamiMetalTensor & MTLTensor helpers --------------------------------------------------------------------- */

static BOOL
hm4_tensor_data_type_bits(MTLTensorDataType dt, NSUInteger *outBits)
{
	switch (dt) {
	case MTLTensorDataTypeFloat32:
	case MTLTensorDataTypeInt32:
	case MTLTensorDataTypeUInt32:
		*outBits = 32;
		return YES;
	case MTLTensorDataTypeFloat16:
	case MTLTensorDataTypeBFloat16:
	case MTLTensorDataTypeInt16:
	case MTLTensorDataTypeUInt16:
		*outBits = 16;
		return YES;
	case MTLTensorDataTypeInt8:
	case MTLTensorDataTypeUInt8:
	case MTLTensorDataTypeMetalFloat8UE8M0:
	case MTLTensorDataTypeMetalFloat8E5M2:
	case MTLTensorDataTypeMetalFloat8E4M3:
		*outBits = 8;
		return YES;
	case MTLTensorDataTypeInt4:
	case MTLTensorDataTypeUInt4:
	case MTLTensorDataTypeMetalFloat4E2M1:
		*outBits = 4;
		return YES;
	case MTLTensorDataTypeInt2:
	case MTLTensorDataTypeUInt2:
		*outBits = 2;
		return YES;
	default:
		return NO;
	}
}

static BOOL
hm4_tensor_layout(MTLTensorDescriptor *desc, NSUInteger *outBytes, NSUInteger *outAlign,
		  NSInteger outStrides[MTL_TENSOR_MAX_RANK], NSUInteger *outRank, NSString **outErr)
{
	if (desc == nil) {
		if (outErr != NULL) *outErr = @"MTLTensorDescriptor must not be nil";
		return NO;
	}
	NSUInteger elemBits = 0;
	if (!hm4_tensor_data_type_bits([desc dataType], &elemBits)) {
		if (outErr != NULL) *outErr = @"unsupported MTLTensorDataType";
		return NO;
	}
	MTLTensorExtents *dims = [desc dimensions];
	NSUInteger rank = dims != nil ? [dims rank] : 0;
	if (rank > MTL_TENSOR_MAX_RANK) {
		if (outErr != NULL) *outErr = @"tensor rank exceeds MTL_TENSOR_MAX_RANK";
		return NO;
	}
	MTLTensorExtents *reqStrides = [desc strides];
	if (reqStrides != nil && [reqStrides rank] != rank) {
		if (outErr != NULL) *outErr = @"tensor strides rank must match dimensions rank";
		return NO;
	}
	NSUInteger totalElems = 1;
	for (NSUInteger i = 0; i < rank; i++) {
		NSInteger d = [dims extentAtDimensionIndex:i];
		if (d <= 0) {
			if (outErr != NULL) *outErr = @"tensor dimension extent must be > 0";
			return NO;
		}
		if (reqStrides != nil) {
			NSInteger st = [reqStrides extentAtDimensionIndex:i];
			if (st <= 0) {
				if (outErr != NULL) *outErr = @"tensor stride must be > 0";
				return NO;
			}
			outStrides[i] = st;
		} else {
			outStrides[i] = (NSInteger)totalElems;
		}
		totalElems = (NSUInteger)outStrides[i] * (NSUInteger)d;
	}
	NSUInteger bytes = (totalElems * elemBits + 7) / 8;
	NSUInteger align = elemBits < 8 ? 128 : (elemBits / 8);
	if (align < 16) align = 16;
	if (([desc usage] & MTLTensorUsageMachineLearning) != 0 && align < 64) align = 64;
	bytes = (bytes + align - 1) & ~(align - 1);
	if (bytes == 0) bytes = align;
	if (outBytes != NULL) *outBytes = bytes;
	if (outAlign != NULL) *outAlign = align;
	if (outRank != NULL) *outRank = rank;
	return YES;
}

@interface NamiMetalTensorAuxiliaryPlane : NSObject <MTLTensorAuxiliaryPlane> {
	MTLTensorDataType _dataType;
	MTLTensorExtents *_blockFactors;
	id<MTLBuffer> _buffer;
	NSUInteger _bufferOffset;
	MTLTensorPlaneType _planeType;
}
- (instancetype)initWithPlaneType:(MTLTensorPlaneType)planeType
			 dataType:(MTLTensorDataType)dataType
		     blockFactors:(MTLTensorExtents *)blockFactors
			   buffer:(id<MTLBuffer>)buffer
		     bufferOffset:(NSUInteger)offset;
@end

@implementation NamiMetalTensorAuxiliaryPlane

+ (void)load
{
	Protocol *proto = objc_getProtocol("MTLTensorAuxiliaryPlane");
	if (proto != nil) hm_adopt(self, proto, "MTLTensorAuxiliaryPlane");
}

- (instancetype)initWithPlaneType:(MTLTensorPlaneType)planeType
			 dataType:(MTLTensorDataType)dataType
		     blockFactors:(MTLTensorExtents *)blockFactors
			   buffer:(id<MTLBuffer>)buffer
		     bufferOffset:(NSUInteger)offset
{
	self = [super init];
	if (self == nil) return nil;
	_planeType = planeType;
	_dataType = dataType;
	_blockFactors = [blockFactors copy];
	_buffer = [buffer retain];
	_bufferOffset = offset;
	return self;
}

- (void)dealloc
{
	[_blockFactors release];
	[_buffer release];
	[super dealloc];
}

- (MTLTensorDataType)dataType { return _dataType; }
- (MTLTensorExtents *)blockFactors { return _blockFactors; }
- (id<MTLBuffer>)buffer { return _buffer; }
- (NSUInteger)bufferOffset { return _bufferOffset; }
- (MTLTensorPlaneType)planeType { return _planeType; }

@end

@interface NamiMetalTensor : _MTLResource <MTLTensor> {
	NamiMetalDevice *_device;
	id<MTLBuffer> _buffer;
	NSUInteger _bufferOffset;
	NSUInteger _byteLength;
	MTLTensorExtents *_dimensions;
	MTLTensorExtents *_strides;
	NSInteger _computedStrides[MTL_TENSOR_MAX_RANK];
	NSUInteger _rank;
	MTLTensorDataType _dataType;
	MTLTensorUsage _usage;
	NSArray *_auxiliaryPlanes;
	uint64_t _uniqueIdentifier;
}
- (instancetype)initWithDevice:(NamiMetalDevice *)device
		    descriptor:(MTLTensorDescriptor *)descriptor
			buffer:(id<MTLBuffer>)buffer
			offset:(NSUInteger)offset
	       auxiliaryPlanes:(NSArray *)auxPlanes
			 error:(NSError **)error;
- (id<MTLBuffer>)namiBackingBuffer;
- (NSUInteger)namiBufferOffset;
- (NSUInteger)namiByteLength;
@end

@implementation NamiMetalTensor

+ (void)load
{
	Protocol *proto = objc_getProtocol("MTLTensor");
	if (proto != nil) hm_adopt(self, proto, "MTLTensor");
	hm_adopt(self, @protocol(MTLResource), "MTLResource");
}

- (instancetype)initWithDevice:(NamiMetalDevice *)device
		    descriptor:(MTLTensorDescriptor *)descriptor
			buffer:(id<MTLBuffer>)buffer
			offset:(NSUInteger)offset
	       auxiliaryPlanes:(NSArray *)auxPlanes
			 error:(NSError **)error
{
	self = [super init];
	if (self == nil) return nil;
	NSUInteger bytes = 0, align = 16, rank = 0;
	NSString *errMsg = nil;
	if (!hm4_tensor_layout(descriptor, &bytes, &align, _computedStrides, &rank, &errMsg)) {
		if (error != NULL) *error = hm4_error(@"MTLTensorDomain", MTLTensorErrorInvalidDescriptor, errMsg);
		[self release];
		return nil;
	}
	if (buffer != nil) {
		if (offset > [buffer length] || bytes > [buffer length] - offset) {
			if (error != NULL) {
				*error = hm4_error(@"MTLTensorDomain", MTLTensorErrorInvalidDescriptor,
						   @"backing MTLBuffer too small for tensor descriptor at offset");
			}
			[self release];
			return nil;
		}
		_buffer = [buffer retain];
		_bufferOffset = offset;
	} else {
		MTLResourceOptions opts = [descriptor resourceOptions];
		id<MTLBuffer> allocated = [device newBufferWithLength:bytes options:opts];
		if (allocated == nil) {
			if (error != NULL) {
				*error = hm4_error(@"MTLTensorDomain", MTLTensorErrorInternalError,
						   @"failed to allocate backing MTLBuffer for MTLTensor");
			}
			[self release];
			return nil;
		}
		_buffer = allocated;
		_bufferOffset = 0;
	}
	_device = [device retain];
	_byteLength = bytes;
	_rank = rank;
	_dimensions = [[descriptor dimensions] copy];
	if ([descriptor strides] != nil) {
		_strides = [[descriptor strides] copy];
	} else {
		Class extCls = NSClassFromString(@"MTLTensorExtents");
		if (extCls != Nil) {
			_strides = [[extCls alloc] initWithRank:rank values:(rank > 0 ? _computedStrides : NULL)];
		}
	}
	_dataType = [descriptor dataType];
	_usage = [descriptor usage];
	_auxiliaryPlanes = auxPlanes != nil ? [auxPlanes copy] : [[NSArray alloc] init];
	_uniqueIdentifier = hm_next_resource_id();
	hm4_reg_add(_uniqueIdentifier, _byteLength, 4, self);
	return self;
}

- (void)dealloc
{
	[_auxiliaryPlanes release];
	[_strides release];
	[_dimensions release];
	[_buffer release];
	[_device release];
	[super dealloc];
}

- (id<MTLDevice>)device { return (id<MTLDevice>)_device; }
- (id<MTLBuffer>)buffer { return _buffer; }
- (NSUInteger)bufferOffset { return _bufferOffset; }
- (id<MTLBuffer>)namiBackingBuffer { return _buffer; }
- (NSUInteger)namiBufferOffset { return _bufferOffset; }
- (NSUInteger)namiByteLength { return _byteLength; }
- (MTLTensorExtents *)strides { return _strides; }
- (MTLTensorExtents *)dimensions { return _dimensions; }
- (MTLTensorDataType)dataType { return _dataType; }
- (MTLTensorUsage)usage { return _usage; }
- (NSArray<id<MTLTensorAuxiliaryPlane>> *)auxiliaryPlanes { return _auxiliaryPlanes; }
- (uint64_t)uniqueIdentifier { return _uniqueIdentifier; }
- (MTLResourceID)gpuResourceID { MTLResourceID r = { _uniqueIdentifier }; return r; }

/* MTLResource forwarding to backing MTLBuffer */
- (MTLCPUCacheMode)cpuCacheMode { return [_buffer cpuCacheMode]; }
- (MTLStorageMode)storageMode { return [_buffer storageMode]; }
- (MTLHazardTrackingMode)hazardTrackingMode { return [_buffer hazardTrackingMode]; }
- (MTLResourceOptions)resourceOptions { return [_buffer resourceOptions]; }
- (id<MTLHeap>)heap { return [_buffer heap]; }
- (NSUInteger)heapOffset { return [_buffer heapOffset]; }
- (NSUInteger)allocatedSize { return _byteLength; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { return [_buffer setPurgeableState:state]; }
- (void)makeAliasable { [_buffer makeAliasable]; }
- (BOOL)isAliasable { return [_buffer isAliasable]; }
- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)task_id_token
{
	if ([_buffer respondsToSelector:@selector(setOwnerWithIdentity:)]) {
		return [_buffer setOwnerWithIdentity:task_id_token];
	}
	return KERN_SUCCESS;
}

static void
hm4_tensor_transfer_slice(uint8_t *tensorBase, NSUInteger tensorBytes,
			  const NSInteger *tensorStrides, NSUInteger rank, NSUInteger elemBits,
			  MTLTensorExtents *sliceOrigin, MTLTensorExtents *sliceDimensions,
			  void *callerPtr, MTLTensorExtents *callerStrides, BOOL toTensor)
{
	if (tensorBase == NULL || callerPtr == NULL) return;
	if (rank == 0) {
		NSUInteger sz = (elemBits + 7) / 8;
		if (sz <= tensorBytes) {
			if (toTensor) memcpy(tensorBase, callerPtr, sz);
			else memcpy(callerPtr, tensorBase, sz);
		}
		return;
	}
	NSInteger origin[MTL_TENSOR_MAX_RANK] = { 0 };
	NSInteger dims[MTL_TENSOR_MAX_RANK] = { 0 };
	NSInteger cStrides[MTL_TENSOR_MAX_RANK] = { 0 };
	NSInteger coord[MTL_TENSOR_MAX_RANK] = { 0 };

	for (NSUInteger i = 0; i < rank; i++) {
		origin[i] = sliceOrigin != nil ? [sliceOrigin extentAtDimensionIndex:i] : 0;
		dims[i] = sliceDimensions != nil ? [sliceDimensions extentAtDimensionIndex:i] : 1;
		cStrides[i] = callerStrides != nil ? [callerStrides extentAtDimensionIndex:i] : tensorStrides[i];
		if (origin[i] < 0 || dims[i] <= 0 || cStrides[i] <= 0) return;
	}

	/* Innermost dimension (dim 0) is contiguous with stride 1: transfer dim 0 in bulk per outer coordinate. */
	NSUInteger innerBytes = ((NSUInteger)dims[0] * elemBits + 7) / 8;
	uint8_t *cBase = (uint8_t *)callerPtr;

	for (;;) {
		NSUInteger tElemOff = (NSUInteger)origin[0] * (NSUInteger)tensorStrides[0];
		NSUInteger cElemOff = 0;
		for (NSUInteger i = 1; i < rank; i++) {
			tElemOff += (NSUInteger)(origin[i] + coord[i]) * (NSUInteger)tensorStrides[i];
			cElemOff += (NSUInteger)coord[i] * (NSUInteger)cStrides[i];
		}
		NSUInteger tByteOff = (tElemOff * elemBits) / 8;
		NSUInteger cByteOff = (cElemOff * elemBits) / 8;
		if (tByteOff <= tensorBytes && innerBytes <= tensorBytes - tByteOff) {
			if (toTensor) memcpy(tensorBase + tByteOff, cBase + cByteOff, innerBytes);
			else memcpy(cBase + cByteOff, tensorBase + tByteOff, innerBytes);
		}
		/* Increment outer odometer dims[1..rank-1] */
		NSUInteger d = 1;
		while (d < rank) {
			coord[d]++;
			if (coord[d] < dims[d]) break;
			coord[d] = 0;
			d++;
		}
		if (d >= rank) break;
	}
}

- (void)namiTransferPlane:(MTLTensorPlaneType)plane
	      sliceOrigin:(MTLTensorExtents *)sliceOrigin
	  sliceDimensions:(MTLTensorExtents *)sliceDimensions
		callerPtr:(void *)callerPtr
	    callerStrides:(MTLTensorExtents *)callerStrides
		 toTensor:(BOOL)toTensor
{
	id<MTLBuffer> buf = _buffer;
	NSUInteger baseOff = _bufferOffset;
	NSUInteger availBytes = _byteLength;
	MTLTensorDataType dt = _dataType;
	NSInteger strides[MTL_TENSOR_MAX_RANK];
	memcpy(strides, _computedStrides, sizeof(strides));

	if (plane != MTLTensorPlaneTypeData) {
		id<MTLTensorAuxiliaryPlane> found = nil;
		for (id<MTLTensorAuxiliaryPlane> ap in _auxiliaryPlanes) {
			if ([ap planeType] == plane) {
				found = ap;
				break;
			}
		}
		if (found == nil || [found buffer] == nil) return;
		buf = [found buffer];
		baseOff = [found bufferOffset];
		availBytes = [buf length] > baseOff ? ([buf length] - baseOff) : 0;
		dt = [found dataType];
		/* Compute tight plane strides from dimensions / blockFactors. */
		MTLTensorExtents *bf = [found blockFactors];
		NSUInteger acc = 1;
		for (NSUInteger i = 0; i < _rank; i++) {
			NSInteger d = [_dimensions extentAtDimensionIndex:i];
			NSInteger f = (bf != nil && i < [bf rank]) ? [bf extentAtDimensionIndex:i] : 1;
			if (f <= 0) f = 1;
			NSInteger pd = (d + f - 1) / f;
			strides[i] = (NSInteger)acc;
			acc *= (NSUInteger)(pd > 0 ? pd : 1);
		}
	}

	void *contents = [buf contents];
	if (contents == NULL) return;
	NSUInteger elemBits = 0;
	if (!hm4_tensor_data_type_bits(dt, &elemBits)) return;
	hm4_tensor_transfer_slice((uint8_t *)contents + baseOff, availBytes, strides, _rank, elemBits,
				  sliceOrigin, sliceDimensions, callerPtr, callerStrides, toTensor);
}

- (void)replaceSliceOrigin:(MTLTensorExtents *)sliceOrigin
	   sliceDimensions:(MTLTensorExtents *)sliceDimensions
		 withBytes:(const void *)bytes
		   strides:(MTLTensorExtents *)strides
{
	[self namiTransferPlane:MTLTensorPlaneTypeData sliceOrigin:sliceOrigin sliceDimensions:sliceDimensions
		      callerPtr:(void *)bytes callerStrides:strides toTensor:YES];
}

- (void)getBytes:(void *)bytes
	 strides:(MTLTensorExtents *)strides
 fromSliceOrigin:(MTLTensorExtents *)sliceOrigin
 sliceDimensions:(MTLTensorExtents *)sliceDimensions
{
	[self namiTransferPlane:MTLTensorPlaneTypeData sliceOrigin:sliceOrigin sliceDimensions:sliceDimensions
		      callerPtr:bytes callerStrides:strides toTensor:NO];
}

- (void)getBytes:(void *)bytes
	 strides:(MTLTensorExtents *)strides
 fromSliceOrigin:(MTLTensorExtents *)sliceOrigin
 sliceDimensions:(MTLTensorExtents *)sliceDimensions
	   plane:(MTLTensorPlaneType)plane
{
	[self namiTransferPlane:plane sliceOrigin:sliceOrigin sliceDimensions:sliceDimensions
		      callerPtr:bytes callerStrides:strides toTensor:NO];
}

- (void)replaceSliceOrigin:(MTLTensorExtents *)sliceOrigin
	   sliceDimensions:(MTLTensorExtents *)sliceDimensions
		     plane:(MTLTensorPlaneType)plane
		 withBytes:(const void *)bytes
		   strides:(MTLTensorExtents *)strides
{
	[self namiTransferPlane:plane sliceOrigin:sliceOrigin sliceDimensions:sliceDimensions
		      callerPtr:(void *)bytes callerStrides:strides toTensor:YES];
}

@end

/* --- NamiMetal4CounterHeap ----------------------------------------------------------------------------------- */

@interface NamiMetal4CounterHeap : NSObject <MTL4CounterHeap> {
	NamiMetalDevice *_device;
	NSString *_label;
	MTL4CounterHeapType _type;
	NSUInteger _count;
	uint64_t *_entries;
	os_unfair_lock _lock;
}
- (instancetype)initWithDevice:(NamiMetalDevice *)device descriptor:(MTL4CounterHeapDescriptor *)descriptor;
- (void)namiWriteTimestamp:(uint64_t)ts atIndex:(NSUInteger)index;
- (BOOL)namiCopyRange:(NSRange)range intoBuffer:(void *)dst maxBytes:(size_t)maxBytes;
@end

@implementation NamiMetal4CounterHeap

+ (void)load
{
	Protocol *proto = objc_getProtocol("MTL4CounterHeap");
	if (proto != nil) hm_adopt(self, proto, "MTL4CounterHeap");
}

- (instancetype)initWithDevice:(NamiMetalDevice *)device descriptor:(MTL4CounterHeapDescriptor *)descriptor
{
	self = [super init];
	if (self == nil) return nil;
	_lock = OS_UNFAIR_LOCK_INIT;
	_device = [device retain];
	_type = descriptor != nil ? [descriptor type] : MTL4CounterHeapTypeTimestamp;
	_count = descriptor != nil ? [descriptor count] : 0;
	if (_count > 0) {
		_entries = (uint64_t *)calloc(_count, sizeof(uint64_t));
		if (_entries == NULL) {
			[_device release];
			[self release];
			return nil;
		}
	}
	return self;
}

- (void)dealloc
{
	free(_entries);
	[_label release];
	[_device release];
	[super dealloc];
}

- (NSString *)label
{
	os_unfair_lock_lock(&_lock);
	NSString *ret = [_label copy];
	os_unfair_lock_unlock(&_lock);
	return [ret autorelease];
}

- (void)setLabel:(NSString *)label
{
	NSString *copy = [label copy];
	os_unfair_lock_lock(&_lock);
	[_label release];
	_label = copy;
	os_unfair_lock_unlock(&_lock);
}

- (NSUInteger)count { return _count; }
- (MTL4CounterHeapType)type { return _type; }

- (void)namiWriteTimestamp:(uint64_t)ts atIndex:(NSUInteger)index
{
	os_unfair_lock_lock(&_lock);
	if (_entries != NULL && index < _count) {
		_entries[index] = ts;
	}
	os_unfair_lock_unlock(&_lock);
}

- (BOOL)namiCopyRange:(NSRange)range intoBuffer:(void *)dst maxBytes:(size_t)maxBytes
{
	if (dst == NULL || range.location > _count || range.length > _count - range.location) return NO;
	size_t bytes = range.length * sizeof(uint64_t);
	if (bytes > maxBytes) return NO;
	os_unfair_lock_lock(&_lock);
	if (bytes > 0 && _entries != NULL) {
		memcpy(dst, _entries + range.location, bytes);
	}
	os_unfair_lock_unlock(&_lock);
	return YES;
}

- (NSData *)resolveCounterRange:(NSRange)range
{
	if (range.location > _count || range.length > _count - range.location) return nil;
	size_t bytes = range.length * sizeof(uint64_t);
	NSMutableData *data = [NSMutableData dataWithLength:bytes];
	if (data == nil) return nil;
	[self namiCopyRange:range intoBuffer:[data mutableBytes] maxBytes:bytes];
	return data;
}

- (void)invalidateCounterRange:(NSRange)range
{
	if (range.location > _count || range.length > _count - range.location) return;
	os_unfair_lock_lock(&_lock);
	if (_entries != NULL && range.length > 0) {
		memset(_entries + range.location, 0, range.length * sizeof(uint64_t));
	}
	os_unfair_lock_unlock(&_lock);
}

@end

/* --- NamiMetal4CommandAllocator ------------------------------------------------------------------------------ */

@interface NamiMetal4CommandAllocator : NSObject <MTL4CommandAllocator> {
	NamiMetalDevice *_device;
	NSString *_label;
	uint64_t _allocatedSize;
	os_unfair_lock _lock;
}
- (instancetype)initWithDevice:(NamiMetalDevice *)device label:(NSString *)label;
- (void)namiAccountBytes:(uint64_t)bytes;
@end

@implementation NamiMetal4CommandAllocator

+ (void)load
{
	Protocol *proto = objc_getProtocol("MTL4CommandAllocator");
	if (proto != nil) hm_adopt(self, proto, "MTL4CommandAllocator");
}

- (instancetype)initWithDevice:(NamiMetalDevice *)device label:(NSString *)label
{
	self = [super init];
	if (self == nil) return nil;
	_lock = OS_UNFAIR_LOCK_INIT;
	_device = [device retain];
	_label = [label copy];
	_allocatedSize = 0;
	return self;
}

- (void)dealloc
{
	[_label release];
	[_device release];
	[super dealloc];
}

- (id<MTLDevice>)device { return (id<MTLDevice>)_device; }
- (NSString *)label { return _label; }

- (uint64_t)allocatedSize
{
	os_unfair_lock_lock(&_lock);
	uint64_t sz = _allocatedSize;
	os_unfair_lock_unlock(&_lock);
	return sz;
}

- (void)namiAccountBytes:(uint64_t)bytes
{
	os_unfair_lock_lock(&_lock);
	_allocatedSize += bytes;
	os_unfair_lock_unlock(&_lock);
}

- (void)reset
{
	os_unfair_lock_lock(&_lock);
	_allocatedSize = 0;
	os_unfair_lock_unlock(&_lock);
}

@end

/* --- NamiMetal4ArgumentTable --------------------------------------------------------------------------------- */

struct hm4_arg_snapshot {
	uint8_t bufKind[HM_MAX_BUFFERS];     /* 0=none, 1=gpuAddress, 2=resourceID */
	uint8_t bufHasStride[HM_MAX_BUFFERS];
	uint64_t bufVal[HM_MAX_BUFFERS];
	NSUInteger bufStride[HM_MAX_BUFFERS];
	unsigned bufCount;
	uint64_t texIDs[HM_MAX_TEXTURES];
	unsigned texCount;
	uint64_t sampIDs[HM_MAX_SAMPLERS];
	unsigned sampCount;
};

@interface NamiMetal4ArgumentTable : NSObject <MTL4ArgumentTable> {
	NamiMetalDevice *_device;
	NSString *_label;
	NSUInteger _maxBuffers;
	NSUInteger _maxTextures;
	NSUInteger _maxSamplers;
	BOOL _supportStrides;
	struct hm4_arg_snapshot _state;
	os_unfair_lock _lock;
}
- (instancetype)initWithDevice:(NamiMetalDevice *)device descriptor:(MTL4ArgumentTableDescriptor *)descriptor error:(NSError **)error;
- (void)namiSnapshotInto:(struct hm4_arg_snapshot *)outSnap;
@end

@implementation NamiMetal4ArgumentTable

+ (void)load
{
	Protocol *proto = objc_getProtocol("MTL4ArgumentTable");
	if (proto != nil) hm_adopt(self, proto, "MTL4ArgumentTable");
}

- (instancetype)initWithDevice:(NamiMetalDevice *)device descriptor:(MTL4ArgumentTableDescriptor *)descriptor error:(NSError **)error
{
	self = [super init];
	if (self == nil) return nil;
	_lock = OS_UNFAIR_LOCK_INIT;
	NSUInteger maxB = descriptor != nil ? [descriptor maxBufferBindCount] : HM_MAX_BUFFERS;
	NSUInteger maxT = descriptor != nil ? [descriptor maxTextureBindCount] : HM_MAX_TEXTURES;
	NSUInteger maxS = descriptor != nil ? [descriptor maxSamplerStateBindCount] : HM_MAX_SAMPLERS;
	if (maxB > HM_MAX_BUFFERS || maxT > HM_MAX_TEXTURES || maxS > HM_MAX_SAMPLERS) {
		if (error != NULL) {
			*error = hm4_error(@"MTL4ArgumentTableErrorDomain", 1,
					   @"MTL4ArgumentTableDescriptor bind count exceeds device limit");
		}
		[self release];
		return nil;
	}
	_device = [device retain];
	_label = descriptor != nil ? [[descriptor label] copy] : nil;
	_maxBuffers = maxB;
	_maxTextures = maxT;
	_maxSamplers = maxS;
	_supportStrides = descriptor != nil ? [descriptor supportAttributeStrides] : NO;
	memset(&_state, 0, sizeof(_state));
	return self;
}

- (void)dealloc
{
	[_label release];
	[_device release];
	[super dealloc];
}

- (id<MTLDevice>)device { return (id<MTLDevice>)_device; }
- (NSString *)label { return _label; }

- (void)setAddress:(MTLGPUAddress)gpuAddress atIndex:(NSUInteger)bindingIndex
{
	if (bindingIndex >= _maxBuffers || bindingIndex >= HM_MAX_BUFFERS) return;
	os_unfair_lock_lock(&_lock);
	_state.bufKind[bindingIndex] = gpuAddress != 0 ? 1 : 0;
	_state.bufHasStride[bindingIndex] = 0;
	_state.bufVal[bindingIndex] = gpuAddress;
	_state.bufStride[bindingIndex] = 0;
	if (bindingIndex + 1 > _state.bufCount) _state.bufCount = (unsigned)(bindingIndex + 1);
	os_unfair_lock_unlock(&_lock);
}

- (void)setAddress:(MTLGPUAddress)gpuAddress attributeStride:(NSUInteger)stride atIndex:(NSUInteger)bindingIndex
{
	if (bindingIndex >= _maxBuffers || bindingIndex >= HM_MAX_BUFFERS) return;
	os_unfair_lock_lock(&_lock);
	_state.bufKind[bindingIndex] = gpuAddress != 0 ? 1 : 0;
	_state.bufHasStride[bindingIndex] = 1;
	_state.bufVal[bindingIndex] = gpuAddress;
	_state.bufStride[bindingIndex] = stride;
	if (bindingIndex + 1 > _state.bufCount) _state.bufCount = (unsigned)(bindingIndex + 1);
	os_unfair_lock_unlock(&_lock);
}

- (void)setResource:(MTLResourceID)resourceID atBufferIndex:(NSUInteger)bindingIndex
{
	if (bindingIndex >= _maxBuffers || bindingIndex >= HM_MAX_BUFFERS) return;
	os_unfair_lock_lock(&_lock);
	_state.bufKind[bindingIndex] = resourceID._impl != 0 ? 2 : 0;
	_state.bufHasStride[bindingIndex] = 0;
	_state.bufVal[bindingIndex] = resourceID._impl;
	_state.bufStride[bindingIndex] = 0;
	if (bindingIndex + 1 > _state.bufCount) _state.bufCount = (unsigned)(bindingIndex + 1);
	os_unfair_lock_unlock(&_lock);
}

- (void)setTexture:(MTLResourceID)resourceID atIndex:(NSUInteger)bindingIndex
{
	if (bindingIndex >= _maxTextures || bindingIndex >= HM_MAX_TEXTURES) return;
	os_unfair_lock_lock(&_lock);
	_state.texIDs[bindingIndex] = resourceID._impl;
	if (bindingIndex + 1 > _state.texCount) _state.texCount = (unsigned)(bindingIndex + 1);
	os_unfair_lock_unlock(&_lock);
}

- (void)setSamplerState:(MTLResourceID)resourceID atIndex:(NSUInteger)bindingIndex
{
	if (bindingIndex >= _maxSamplers || bindingIndex >= HM_MAX_SAMPLERS) return;
	os_unfair_lock_lock(&_lock);
	_state.sampIDs[bindingIndex] = resourceID._impl;
	if (bindingIndex + 1 > _state.sampCount) _state.sampCount = (unsigned)(bindingIndex + 1);
	os_unfair_lock_unlock(&_lock);
}

- (void)namiSnapshotInto:(struct hm4_arg_snapshot *)outSnap
{
	os_unfair_lock_lock(&_lock);
	*outSnap = _state;
	os_unfair_lock_unlock(&_lock);
}

@end

/* --- Recorded Metal 4 command operations (replayed onto Metal 3 command buffer at commit time) --------------- */

typedef NS_ENUM(NSInteger, NamiMetal4CmdKind) {
	/* Compute encoder commands */
	NamiMetal4CmdComputeBegin = 1,
	NamiMetal4CmdComputeSetPSO,
	NamiMetal4CmdComputeSetTGMem,
	NamiMetal4CmdComputeDispatchThreads,
	NamiMetal4CmdComputeDispatchGroups,
	NamiMetal4CmdComputeDispatchIndirect,
	NamiMetal4CmdComputeBarrier,
	NamiMetal4CmdComputeUpdateFence,
	NamiMetal4CmdComputeWaitFence,
	NamiMetal4CmdComputeEnd,
	/* Blit commands (encoded on MTL4ComputeCommandEncoder) */
	NamiMetal4CmdBlitCopyBufToBuf,
	NamiMetal4CmdBlitCopyBufToTex,
	NamiMetal4CmdBlitCopyTexToBuf,
	NamiMetal4CmdBlitCopyTexToTexFull,
	NamiMetal4CmdBlitCopyTexToTexSlices,
	NamiMetal4CmdBlitCopyTexToTexRegion,
	NamiMetal4CmdBlitCopyTensorToTensor,
	NamiMetal4CmdBlitFillBuf,
	NamiMetal4CmdBlitGenMipmaps,
	/* Render encoder commands */
	NamiMetal4CmdRenderBegin,
	NamiMetal4CmdRenderSetPSO,
	NamiMetal4CmdRenderSetViewports,
	NamiMetal4CmdRenderSetScissors,
	NamiMetal4CmdRenderSetDepthStencil,
	NamiMetal4CmdRenderSetCullMode,
	NamiMetal4CmdRenderSetDepthClipMode,
	NamiMetal4CmdRenderSetDepthBias,
	NamiMetal4CmdRenderSetFrontWinding,
	NamiMetal4CmdRenderSetFillMode,
	NamiMetal4CmdRenderSetBlendColor,
	NamiMetal4CmdRenderSetStencilRef,
	NamiMetal4CmdRenderSetVisibility,
	NamiMetal4CmdRenderSetColorStoreAction,
	NamiMetal4CmdRenderSetDepthStoreAction,
	NamiMetal4CmdRenderSetStencilStoreAction,
	NamiMetal4CmdRenderDraw,
	NamiMetal4CmdRenderDrawIndexed,
	NamiMetal4CmdRenderDrawIndirect,
	NamiMetal4CmdRenderDrawIndexedIndirect,
	NamiMetal4CmdRenderBarrier,
	NamiMetal4CmdRenderUpdateFence,
	NamiMetal4CmdRenderWaitFence,
	NamiMetal4CmdRenderEnd,
	/* Command-buffer-level counter commands */
	NamiMetal4CmdWriteTimestamp,
	NamiMetal4CmdResolveCounterHeap,
};

@interface NamiMetal4Cmd : NSObject {
@public
	NamiMetal4CmdKind _kind;
	id _obj0;
	id _obj1;
	id _obj2;
	id _obj3;
	id _obj4;
	id _obj5;
	NSUInteger _u0, _u1, _u2, _u3, _u4, _u5;
	NSInteger _i0;
	uint64_t _addr0, _addr1;
	float _f0, _f1, _f2, _f3;
	MTLSize _size0, _size1;
	MTLOrigin _origin0, _origin1;
	NSRange _range0;
	MTLViewport _viewports[16];
	MTLScissorRect _scissors[16];
	struct hm4_arg_snapshot *_snap0;   /* compute or vertex arg table snapshot */
	struct hm4_arg_snapshot *_snap1;   /* fragment arg table snapshot */
}
- (instancetype)initWithKind:(NamiMetal4CmdKind)kind;
@end

@implementation NamiMetal4Cmd

- (instancetype)initWithKind:(NamiMetal4CmdKind)kind
{
	self = [super init];
	if (self == nil) return nil;
	_kind = kind;
	return self;
}

- (void)dealloc
{
	[_obj0 release];
	[_obj1 release];
	[_obj2 release];
	[_obj3 release];
	[_obj4 release];
	[_obj5 release];
	free(_snap0);
	free(_snap1);
	[super dealloc];
}

@end

@class NamiMetal4CommandBuffer;

static void
hm4_bind_compute_args(id<MTLComputeCommandEncoder> enc, const struct hm4_arg_snapshot *snap, NSArray *residencySets)
{
	if (snap == NULL) return;
	for (unsigned i = 0; i < snap->bufCount && i < HM_MAX_BUFFERS; i++) {
		if (snap->bufKind[i] == 1 && snap->bufVal[i] != 0) {
			NSUInteger off = 0;
			id<MTLBuffer> buf = hm4_resolve_buffer_address(snap->bufVal[i], residencySets, &off);
			if (buf != nil) [enc setBuffer:buf offset:off atIndex:i];
		} else if (snap->bufKind[i] == 2 && snap->bufVal[i] != 0) {
			id obj = hm4_resolve_resource_id(snap->bufVal[i], 0, residencySets);
			if ([obj isKindOfClass:[NamiMetalVisibleFunctionTable class]]) {
				[enc setVisibleFunctionTable:(id<MTLVisibleFunctionTable>)obj atBufferIndex:i];
			} else if ([obj isKindOfClass:[NamiMetalTensor class]]) {
				NamiMetalTensor *t = (NamiMetalTensor *)obj;
				[enc setBuffer:[t namiBackingBuffer] offset:[t namiBufferOffset] atIndex:i];
			} else if ([obj isKindOfClass:[NamiMetalBuffer class]] || [obj conformsToProtocol:@protocol(MTLBuffer)]) {
				[enc setBuffer:(id<MTLBuffer>)obj offset:0 atIndex:i];
			}
		}
	}
	for (unsigned i = 0; i < snap->texCount && i < HM_MAX_TEXTURES; i++) {
		if (snap->texIDs[i] != 0) {
			id tex = hm4_resolve_resource_id(snap->texIDs[i], 2, residencySets);
			if (tex != nil) [enc setTexture:(id<MTLTexture>)tex atIndex:i];
		}
	}
	for (unsigned i = 0; i < snap->sampCount && i < HM_MAX_SAMPLERS; i++) {
		if (snap->sampIDs[i] != 0) {
			id samp = hm4_resolve_resource_id(snap->sampIDs[i], 3, residencySets);
			if (samp != nil) [enc setSamplerState:(id<MTLSamplerState>)samp atIndex:i];
		}
	}
}

static void
hm4_bind_render_args(id<MTLRenderCommandEncoder> enc, const struct hm4_arg_snapshot *vsSnap,
		     const struct hm4_arg_snapshot *fsSnap, NSArray *residencySets)
{
	BOOL hasDynStride = [enc respondsToSelector:@selector(setVertexBuffer:offset:attributeStride:atIndex:)];
	if (vsSnap != NULL) {
		for (unsigned i = 0; i < vsSnap->bufCount && i < HM_MAX_BUFFERS; i++) {
			if (vsSnap->bufKind[i] == 1 && vsSnap->bufVal[i] != 0) {
				NSUInteger off = 0;
				id<MTLBuffer> buf = hm4_resolve_buffer_address(vsSnap->bufVal[i], residencySets, &off);
				if (buf != nil) {
					if (vsSnap->bufHasStride[i] && hasDynStride) {
						[enc setVertexBuffer:buf offset:off attributeStride:vsSnap->bufStride[i] atIndex:i];
					} else {
						[enc setVertexBuffer:buf offset:off atIndex:i];
					}
				}
			} else if (vsSnap->bufKind[i] == 2 && vsSnap->bufVal[i] != 0) {
				id obj = hm4_resolve_resource_id(vsSnap->bufVal[i], 0, residencySets);
				if ([obj isKindOfClass:[NamiMetalVisibleFunctionTable class]]) {
					[enc setVertexVisibleFunctionTable:(id<MTLVisibleFunctionTable>)obj atBufferIndex:i];
				} else if ([obj isKindOfClass:[NamiMetalTensor class]]) {
					NamiMetalTensor *t = (NamiMetalTensor *)obj;
					[enc setVertexBuffer:[t namiBackingBuffer] offset:[t namiBufferOffset] atIndex:i];
				} else if ([obj isKindOfClass:[NamiMetalBuffer class]] || [obj conformsToProtocol:@protocol(MTLBuffer)]) {
					[enc setVertexBuffer:(id<MTLBuffer>)obj offset:0 atIndex:i];
				}
			}
		}
		for (unsigned i = 0; i < vsSnap->texCount && i < HM_MAX_TEXTURES; i++) {
			if (vsSnap->texIDs[i] != 0) {
				id tex = hm4_resolve_resource_id(vsSnap->texIDs[i], 2, residencySets);
				if (tex != nil) [enc setVertexTexture:(id<MTLTexture>)tex atIndex:i];
			}
		}
		for (unsigned i = 0; i < vsSnap->sampCount && i < HM_MAX_SAMPLERS; i++) {
			if (vsSnap->sampIDs[i] != 0) {
				id samp = hm4_resolve_resource_id(vsSnap->sampIDs[i], 3, residencySets);
				if (samp != nil) [enc setVertexSamplerState:(id<MTLSamplerState>)samp atIndex:i];
			}
		}
	}
	if (fsSnap != NULL) {
		for (unsigned i = 0; i < fsSnap->bufCount && i < HM_MAX_BUFFERS; i++) {
			if (fsSnap->bufKind[i] == 1 && fsSnap->bufVal[i] != 0) {
				NSUInteger off = 0;
				id<MTLBuffer> buf = hm4_resolve_buffer_address(fsSnap->bufVal[i], residencySets, &off);
				if (buf != nil) [enc setFragmentBuffer:buf offset:off atIndex:i];
			} else if (fsSnap->bufKind[i] == 2 && fsSnap->bufVal[i] != 0) {
				id obj = hm4_resolve_resource_id(fsSnap->bufVal[i], 0, residencySets);
				if ([obj isKindOfClass:[NamiMetalVisibleFunctionTable class]]) {
					[enc setFragmentVisibleFunctionTable:(id<MTLVisibleFunctionTable>)obj atBufferIndex:i];
				} else if ([obj isKindOfClass:[NamiMetalTensor class]]) {
					NamiMetalTensor *t = (NamiMetalTensor *)obj;
					[enc setFragmentBuffer:[t namiBackingBuffer] offset:[t namiBufferOffset] atIndex:i];
				} else if ([obj isKindOfClass:[NamiMetalBuffer class]] || [obj conformsToProtocol:@protocol(MTLBuffer)]) {
					[enc setFragmentBuffer:(id<MTLBuffer>)obj offset:0 atIndex:i];
				}
			}
		}
		for (unsigned i = 0; i < fsSnap->texCount && i < HM_MAX_TEXTURES; i++) {
			if (fsSnap->texIDs[i] != 0) {
				id tex = hm4_resolve_resource_id(fsSnap->texIDs[i], 2, residencySets);
				if (tex != nil) [enc setFragmentTexture:(id<MTLTexture>)tex atIndex:i];
			}
		}
		for (unsigned i = 0; i < fsSnap->sampCount && i < HM_MAX_SAMPLERS; i++) {
			if (fsSnap->sampIDs[i] != 0) {
				id samp = hm4_resolve_resource_id(fsSnap->sampIDs[i], 3, residencySets);
				if (samp != nil) [enc setFragmentSamplerState:(id<MTLSamplerState>)samp atIndex:i];
			}
		}
	}
}

/* --- NamiMetal4CommandBuffer declaration (needed by encoders) ------------------------------------------------ */

@interface NamiMetal4CommandBuffer : NSObject <MTL4CommandBuffer> {
	NamiMetalDevice *_device;
	NSString *_label;
	NamiMetal4CommandAllocator *_allocator;
	NSMutableArray *_commands;
	NSMutableArray *_residencySets;
	NSMutableArray *_debugGroups;
	BOOL _recording;
	BOOL _ended;
	os_unfair_lock _lock;
}
- (instancetype)initWithDevice:(NamiMetalDevice *)device;
- (void)namiAppendCommand:(NamiMetal4Cmd *)cmd;
- (void)namiReplayOnMetal3CommandBuffer:(id<MTLCommandBuffer>)m3cb queueResidencySets:(NSArray *)queueSets;
@end

/* --- NamiMetal4ComputeCommandEncoder ------------------------------------------------------------------------- */

@interface NamiMetal4ComputeCommandEncoder : NSObject <MTL4ComputeCommandEncoder> {
	NamiMetal4CommandBuffer *_commandBuffer;
	NSString *_label;
	NamiMetal4ArgumentTable *_argTable;
	MTLStages _stages;
	BOOL _ended;
}
- (instancetype)initWithCommandBuffer:(NamiMetal4CommandBuffer *)cb;
@end

@implementation NamiMetal4ComputeCommandEncoder

+ (void)load
{
	Protocol *proto = objc_getProtocol("MTL4ComputeCommandEncoder");
	if (proto != nil) hm_adopt(self, proto, "MTL4ComputeCommandEncoder");
	Protocol *base = objc_getProtocol("MTL4CommandEncoder");
	if (base != nil) hm_adopt(self, base, "MTL4CommandEncoder");
}

- (instancetype)initWithCommandBuffer:(NamiMetal4CommandBuffer *)cb
{
	self = [super init];
	if (self == nil) return nil;
	_commandBuffer = [cb retain];
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdComputeBegin];
	[_commandBuffer namiAppendCommand:c];
	[c release];
	return self;
}

- (void)dealloc
{
	[_argTable release];
	[_label release];
	[_commandBuffer release];
	[super dealloc];
}

- (id<MTL4CommandBuffer>)commandBuffer { return _commandBuffer; }
- (NSString *)label { return [[_label copy] autorelease]; }
- (void)setLabel:(NSString *)label { [_label release]; _label = [label copy]; }
- (MTLStages)stages { return _stages; }

- (struct hm4_arg_snapshot *)namiCopyArgSnapshot
{
	if (_argTable == nil) return NULL;
	struct hm4_arg_snapshot *s = (struct hm4_arg_snapshot *)calloc(1, sizeof(*s));
	if (s != NULL) [_argTable namiSnapshotInto:s];
	return s;
}

- (void)setComputePipelineState:(id<MTLComputePipelineState>)state
{
	if (_ended || state == nil) return;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdComputeSetPSO];
	c->_obj0 = [(id)state retain];
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

- (void)setArgumentTable:(id<MTL4ArgumentTable>)argumentTable
{
	if (_ended) return;
	NamiMetal4ArgumentTable *t = [argumentTable isKindOfClass:[NamiMetal4ArgumentTable class]]
					 ? (NamiMetal4ArgumentTable *)argumentTable : nil;
	if (_argTable != t) {
		[_argTable release];
		_argTable = [t retain];
	}
}

- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index
{
	if (_ended) return;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdComputeSetTGMem];
	c->_u0 = length;
	c->_u1 = index;
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

- (void)setImageblockWidth:(NSUInteger)width height:(NSUInteger)height
{
	(void)width;
	(void)height;
}

- (void)dispatchThreads:(MTLSize)threadsPerGrid threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup
{
	if (_ended) return;
	_stages |= MTLStageDispatch;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdComputeDispatchThreads];
	c->_size0 = threadsPerGrid;
	c->_size1 = threadsPerThreadgroup;
	c->_snap0 = [self namiCopyArgSnapshot];
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

- (void)dispatchThreadgroups:(MTLSize)threadgroupsPerGrid threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup
{
	if (_ended) return;
	_stages |= MTLStageDispatch;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdComputeDispatchGroups];
	c->_size0 = threadgroupsPerGrid;
	c->_size1 = threadsPerThreadgroup;
	c->_snap0 = [self namiCopyArgSnapshot];
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

- (void)dispatchThreadgroupsWithIndirectBuffer:(MTLGPUAddress)indirectBuffer
			 threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup
{
	if (_ended) return;
	_stages |= MTLStageDispatch;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdComputeDispatchIndirect];
	c->_addr0 = indirectBuffer;
	c->_size1 = threadsPerThreadgroup;
	c->_snap0 = [self namiCopyArgSnapshot];
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

- (void)dispatchThreadsWithIndirectBuffer:(MTLGPUAddress)indirectBuffer
{
	[self dispatchThreadgroupsWithIndirectBuffer:indirectBuffer threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
}

- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)indirectCommandBuffer withRange:(NSRange)executionRange
{
	(void)indirectCommandBuffer;
	(void)executionRange;
}

- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)indirectCommandbuffer indirectBuffer:(MTLGPUAddress)indirectRangeBuffer
{
	(void)indirectCommandbuffer;
	(void)indirectRangeBuffer;
}

/* Blit commands on MTL4ComputeCommandEncoder */
- (void)copyFromBuffer:(id<MTLBuffer>)sourceBuffer
	  sourceOffset:(NSUInteger)sourceOffset
	      toBuffer:(id<MTLBuffer>)destinationBuffer
     destinationOffset:(NSUInteger)destinationOffset
		  size:(NSUInteger)size
{
	if (_ended || sourceBuffer == nil || destinationBuffer == nil) return;
	_stages |= MTLStageBlit;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdBlitCopyBufToBuf];
	c->_obj0 = [(id)sourceBuffer retain];
	c->_obj1 = [(id)destinationBuffer retain];
	c->_u0 = sourceOffset;
	c->_u1 = destinationOffset;
	c->_u2 = size;
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

- (void)copyFromBuffer:(id<MTLBuffer>)sourceBuffer
	  sourceOffset:(NSUInteger)sourceOffset
     sourceBytesPerRow:(NSUInteger)sourceBytesPerRow
   sourceBytesPerImage:(NSUInteger)sourceBytesPerImage
	    sourceSize:(MTLSize)sourceSize
	     toTexture:(id<MTLTexture>)destinationTexture
      destinationSlice:(NSUInteger)destinationSlice
      destinationLevel:(NSUInteger)destinationLevel
     destinationOrigin:(MTLOrigin)destinationOrigin
	       options:(MTLBlitOption)options
{
	if (_ended || sourceBuffer == nil || destinationTexture == nil) return;
	_stages |= MTLStageBlit;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdBlitCopyBufToTex];
	c->_obj0 = [(id)sourceBuffer retain];
	c->_obj1 = [(id)destinationTexture retain];
	c->_u0 = sourceOffset;
	c->_u1 = sourceBytesPerRow;
	c->_u2 = sourceBytesPerImage;
	c->_u3 = destinationSlice;
	c->_u4 = destinationLevel;
	c->_u5 = (NSUInteger)options;
	c->_size0 = sourceSize;
	c->_origin0 = destinationOrigin;
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

- (void)copyFromBuffer:(id<MTLBuffer>)sourceBuffer
	  sourceOffset:(NSUInteger)sourceOffset
     sourceBytesPerRow:(NSUInteger)sourceBytesPerRow
   sourceBytesPerImage:(NSUInteger)sourceBytesPerImage
	    sourceSize:(MTLSize)sourceSize
	     toTexture:(id<MTLTexture>)destinationTexture
      destinationSlice:(NSUInteger)destinationSlice
      destinationLevel:(NSUInteger)destinationLevel
     destinationOrigin:(MTLOrigin)destinationOrigin
{
	[self copyFromBuffer:sourceBuffer sourceOffset:sourceOffset sourceBytesPerRow:sourceBytesPerRow
	 sourceBytesPerImage:sourceBytesPerImage sourceSize:sourceSize toTexture:destinationTexture
	    destinationSlice:destinationSlice destinationLevel:destinationLevel destinationOrigin:destinationOrigin
		     options:MTLBlitOptionNone];
}

- (void)copyFromTexture:(id<MTLTexture>)sourceTexture
	    sourceSlice:(NSUInteger)sourceSlice
	    sourceLevel:(NSUInteger)sourceLevel
	   sourceOrigin:(MTLOrigin)sourceOrigin
	     sourceSize:(MTLSize)sourceSize
	       toBuffer:(id<MTLBuffer>)destinationBuffer
      destinationOffset:(NSUInteger)destinationOffset
 destinationBytesPerRow:(NSUInteger)destinationBytesPerRow
destinationBytesPerImage:(NSUInteger)destinationBytesPerImage
		options:(MTLBlitOption)options
{
	if (_ended || sourceTexture == nil || destinationBuffer == nil) return;
	_stages |= MTLStageBlit;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdBlitCopyTexToBuf];
	c->_obj0 = [(id)sourceTexture retain];
	c->_obj1 = [(id)destinationBuffer retain];
	c->_u0 = sourceSlice;
	c->_u1 = sourceLevel;
	c->_u2 = destinationOffset;
	c->_u3 = destinationBytesPerRow;
	c->_u4 = destinationBytesPerImage;
	c->_u5 = (NSUInteger)options;
	c->_origin0 = sourceOrigin;
	c->_size0 = sourceSize;
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

- (void)copyFromTexture:(id<MTLTexture>)sourceTexture
	    sourceSlice:(NSUInteger)sourceSlice
	    sourceLevel:(NSUInteger)sourceLevel
	   sourceOrigin:(MTLOrigin)sourceOrigin
	     sourceSize:(MTLSize)sourceSize
	       toBuffer:(id<MTLBuffer>)destinationBuffer
      destinationOffset:(NSUInteger)destinationOffset
 destinationBytesPerRow:(NSUInteger)destinationBytesPerRow
destinationBytesPerImage:(NSUInteger)destinationBytesPerImage
{
	[self copyFromTexture:sourceTexture sourceSlice:sourceSlice sourceLevel:sourceLevel
		 sourceOrigin:sourceOrigin sourceSize:sourceSize toBuffer:destinationBuffer
	    destinationOffset:destinationOffset destinationBytesPerRow:destinationBytesPerRow
     destinationBytesPerImage:destinationBytesPerImage options:MTLBlitOptionNone];
}

- (void)copyFromTexture:(id<MTLTexture>)sourceTexture toTexture:(id<MTLTexture>)destinationTexture
{
	if (_ended || sourceTexture == nil || destinationTexture == nil) return;
	_stages |= MTLStageBlit;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdBlitCopyTexToTexFull];
	c->_obj0 = [(id)sourceTexture retain];
	c->_obj1 = [(id)destinationTexture retain];
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

- (void)copyFromTexture:(id<MTLTexture>)sourceTexture
	    sourceSlice:(NSUInteger)sourceSlice
	    sourceLevel:(NSUInteger)sourceLevel
	      toTexture:(id<MTLTexture>)destinationTexture
       destinationSlice:(NSUInteger)destinationSlice
       destinationLevel:(NSUInteger)destinationLevel
	     sliceCount:(NSUInteger)sliceCount
	     levelCount:(NSUInteger)levelCount
{
	if (_ended || sourceTexture == nil || destinationTexture == nil) return;
	_stages |= MTLStageBlit;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdBlitCopyTexToTexSlices];
	c->_obj0 = [(id)sourceTexture retain];
	c->_obj1 = [(id)destinationTexture retain];
	c->_u0 = sourceSlice;
	c->_u1 = sourceLevel;
	c->_u2 = destinationSlice;
	c->_u3 = destinationLevel;
	c->_u4 = sliceCount;
	c->_u5 = levelCount;
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

- (void)copyFromTexture:(id<MTLTexture>)sourceTexture
	    sourceSlice:(NSUInteger)sourceSlice
	    sourceLevel:(NSUInteger)sourceLevel
	   sourceOrigin:(MTLOrigin)sourceOrigin
	     sourceSize:(MTLSize)sourceSize
	      toTexture:(id<MTLTexture>)destinationTexture
       destinationSlice:(NSUInteger)destinationSlice
       destinationLevel:(NSUInteger)destinationLevel
      destinationOrigin:(MTLOrigin)destinationOrigin
{
	if (_ended || sourceTexture == nil || destinationTexture == nil) return;
	_stages |= MTLStageBlit;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdBlitCopyTexToTexRegion];
	c->_obj0 = [(id)sourceTexture retain];
	c->_obj1 = [(id)destinationTexture retain];
	c->_u0 = sourceSlice;
	c->_u1 = sourceLevel;
	c->_u2 = destinationSlice;
	c->_u3 = destinationLevel;
	c->_origin0 = sourceOrigin;
	c->_size0 = sourceSize;
	c->_origin1 = destinationOrigin;
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

- (void)copyFromTensor:(id<MTLTensor>)sourceTensor
	  sourceOrigin:(MTLTensorExtents *)sourceOrigin
      sourceDimensions:(MTLTensorExtents *)sourceDimensions
	   sourcePlane:(MTLTensorPlaneType)sourcePlane
	      toTensor:(id<MTLTensor>)destinationTensor
     destinationOrigin:(MTLTensorExtents *)destinationOrigin
 destinationDimensions:(MTLTensorExtents *)destinationDimensions
      destinationPlane:(MTLTensorPlaneType)destinationPlane
{
	if (_ended || sourceTensor == nil || destinationTensor == nil) return;
	_stages |= MTLStageBlit;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdBlitCopyTensorToTensor];
	c->_obj0 = [(id)sourceTensor retain];
	c->_obj1 = [sourceOrigin copy];
	c->_obj2 = [sourceDimensions copy];
	c->_obj3 = [(id)destinationTensor retain];
	c->_obj4 = [destinationOrigin copy];
	c->_obj5 = [destinationDimensions copy];
	c->_u0 = (NSUInteger)sourcePlane;
	c->_u1 = (NSUInteger)destinationPlane;
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

- (void)copyFromTensor:(id<MTLTensor>)sourceTensor
	  sourceOrigin:(MTLTensorExtents *)sourceOrigin
      sourceDimensions:(MTLTensorExtents *)sourceDimensions
	      toTensor:(id<MTLTensor>)destinationTensor
     destinationOrigin:(MTLTensorExtents *)destinationOrigin
 destinationDimensions:(MTLTensorExtents *)destinationDimensions
{
	[self copyFromTensor:sourceTensor sourceOrigin:sourceOrigin sourceDimensions:sourceDimensions
		 sourcePlane:MTLTensorPlaneTypeData toTensor:destinationTensor
	   destinationOrigin:destinationOrigin destinationDimensions:destinationDimensions
	    destinationPlane:MTLTensorPlaneTypeData];
}

- (void)fillBuffer:(id<MTLBuffer>)buffer range:(NSRange)range value:(uint8_t)value
{
	if (_ended || buffer == nil) return;
	_stages |= MTLStageBlit;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdBlitFillBuf];
	c->_obj0 = [(id)buffer retain];
	c->_range0 = range;
	c->_u0 = value;
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

- (void)generateMipmapsForTexture:(id<MTLTexture>)texture
{
	if (_ended || texture == nil) return;
	_stages |= MTLStageBlit;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdBlitGenMipmaps];
	c->_obj0 = [(id)texture retain];
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)texture { (void)texture; }
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level { (void)texture; (void)slice; (void)level; }
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)texture { (void)texture; }
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level { (void)texture; (void)slice; (void)level; }
- (void)resetCommandsInBuffer:(id<MTLIndirectCommandBuffer>)buffer withRange:(NSRange)range { (void)buffer; (void)range; }
- (void)copyIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)source sourceRange:(NSRange)sourceRange
		      destination:(id<MTLIndirectCommandBuffer>)destination destinationIndex:(NSUInteger)destinationIndex
{
	(void)source; (void)sourceRange; (void)destination; (void)destinationIndex;
}
- (void)optimizeIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)indirectCommandBuffer withRange:(NSRange)range { (void)indirectCommandBuffer; (void)range; }

/* Acceleration structure stubs (not supported on Adreno 620) */
- (void)buildAccelerationStructure:(id<MTLAccelerationStructure>)accelerationStructure
			descriptor:(MTL4AccelerationStructureDescriptor *)descriptor
		     scratchBuffer:(MTL4BufferRange)scratchBuffer
{
	(void)accelerationStructure; (void)descriptor; (void)scratchBuffer;
}
- (void)refitAccelerationStructure:(id<MTLAccelerationStructure>)sourceAccelerationStructure
			descriptor:(MTL4AccelerationStructureDescriptor *)descriptor
		       destination:(id<MTLAccelerationStructure>)destinationAccelerationStructure
		     scratchBuffer:(MTL4BufferRange)scratchBuffer
{
	(void)sourceAccelerationStructure; (void)descriptor; (void)destinationAccelerationStructure; (void)scratchBuffer;
}
- (void)refitAccelerationStructure:(id<MTLAccelerationStructure>)sourceAccelerationStructure
			descriptor:(MTL4AccelerationStructureDescriptor *)descriptor
		       destination:(id<MTLAccelerationStructure>)destinationAccelerationStructure
		     scratchBuffer:(MTL4BufferRange)scratchBuffer
			   options:(MTLAccelerationStructureRefitOptions)options
{
	(void)sourceAccelerationStructure; (void)descriptor; (void)destinationAccelerationStructure; (void)scratchBuffer; (void)options;
}
- (void)copyAccelerationStructure:(id<MTLAccelerationStructure>)sourceAccelerationStructure
	  toAccelerationStructure:(id<MTLAccelerationStructure>)destinationAccelerationStructure
{
	(void)sourceAccelerationStructure; (void)destinationAccelerationStructure;
}
- (void)writeCompactedAccelerationStructureSize:(id<MTLAccelerationStructure>)accelerationStructure
				       toBuffer:(MTL4BufferRange)buffer
{
	(void)accelerationStructure; (void)buffer;
}
- (void)copyAndCompactAccelerationStructure:(id<MTLAccelerationStructure>)sourceAccelerationStructure
		    toAccelerationStructure:(id<MTLAccelerationStructure>)destinationAccelerationStructure
{
	(void)sourceAccelerationStructure; (void)destinationAccelerationStructure;
}

/* Barriers, fences, timestamps, debug */
- (void)barrierAfterQueueStages:(MTLStages)afterQueueStages
		   beforeStages:(MTLStages)beforeStages
	      visibilityOptions:(MTL4VisibilityOptions)visibilityOptions
{
	(void)afterQueueStages;
	(void)beforeStages;
	if (_ended) return;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdComputeBarrier];
	c->_u0 = (NSUInteger)visibilityOptions;
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

- (void)barrierAfterStages:(MTLStages)afterStages
	 beforeQueueStages:(MTLStages)beforeQueueStages
	 visibilityOptions:(MTL4VisibilityOptions)visibilityOptions
{
	[self barrierAfterQueueStages:afterStages beforeStages:beforeQueueStages visibilityOptions:visibilityOptions];
}

- (void)barrierAfterEncoderStages:(MTLStages)afterEncoderStages
	      beforeEncoderStages:(MTLStages)beforeEncoderStages
		visibilityOptions:(MTL4VisibilityOptions)visibilityOptions
{
	[self barrierAfterQueueStages:afterEncoderStages beforeStages:beforeEncoderStages visibilityOptions:visibilityOptions];
}

- (void)updateFence:(id<MTLFence>)fence afterEncoderStages:(MTLStages)afterEncoderStages
{
	(void)afterEncoderStages;
	if (_ended || fence == nil) return;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdComputeUpdateFence];
	c->_obj0 = [(id)fence retain];
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

- (void)waitForFence:(id<MTLFence>)fence beforeEncoderStages:(MTLStages)beforeEncoderStages
{
	(void)beforeEncoderStages;
	if (_ended || fence == nil) return;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdComputeWaitFence];
	c->_obj0 = [(id)fence retain];
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

- (void)writeTimestampWithGranularity:(MTL4TimestampGranularity)granularity
			     intoHeap:(id<MTL4CounterHeap>)counterHeap
			      atIndex:(NSUInteger)index
{
	(void)granularity;
	if (_ended || counterHeap == nil) return;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdWriteTimestamp];
	c->_obj0 = [(id)counterHeap retain];
	c->_u0 = index;
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

- (void)insertDebugSignpost:(NSString *)string { (void)string; }
- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}

- (void)endEncoding
{
	if (_ended) return;
	_ended = YES;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdComputeEnd];
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

@end

/* --- NamiMetal4RenderCommandEncoder -------------------------------------------------------------------------- */

static MTLRenderPassDescriptor *
hm4_translate_render_pass(MTL4RenderPassDescriptor *desc4)
{
	MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
	if (desc4 == nil || rpd == nil) return rpd;
	for (NSUInteger i = 0; i < 8; i++) {
		MTLRenderPassColorAttachmentDescriptor *src = [[desc4 colorAttachments] objectAtIndexedSubscript:i];
		if (src == nil || [src texture] == nil) continue;
		MTLRenderPassColorAttachmentDescriptor *dst = [[rpd colorAttachments] objectAtIndexedSubscript:i];
		[dst setTexture:[src texture]];
		[dst setLevel:[src level]];
		[dst setSlice:[src slice]];
		[dst setDepthPlane:[src depthPlane]];
		[dst setResolveTexture:[src resolveTexture]];
		[dst setResolveLevel:[src resolveLevel]];
		[dst setResolveSlice:[src resolveSlice]];
		[dst setResolveDepthPlane:[src resolveDepthPlane]];
		[dst setLoadAction:[src loadAction]];
		[dst setStoreAction:[src storeAction]];
		[dst setStoreActionOptions:[src storeActionOptions]];
		[dst setClearColor:[src clearColor]];
	}
	MTLRenderPassDepthAttachmentDescriptor *ds = [desc4 depthAttachment];
	if (ds != nil && [ds texture] != nil) {
		MTLRenderPassDepthAttachmentDescriptor *dd = [rpd depthAttachment];
		[dd setTexture:[ds texture]];
		[dd setLevel:[ds level]];
		[dd setSlice:[ds slice]];
		[dd setDepthPlane:[ds depthPlane]];
		[dd setResolveTexture:[ds resolveTexture]];
		[dd setResolveLevel:[ds resolveLevel]];
		[dd setResolveSlice:[ds resolveSlice]];
		[dd setResolveDepthPlane:[ds resolveDepthPlane]];
		[dd setLoadAction:[ds loadAction]];
		[dd setStoreAction:[ds storeAction]];
		[dd setStoreActionOptions:[ds storeActionOptions]];
		[dd setClearDepth:[ds clearDepth]];
		[dd setDepthResolveFilter:[ds depthResolveFilter]];
	}
	MTLRenderPassStencilAttachmentDescriptor *ss = [desc4 stencilAttachment];
	if (ss != nil && [ss texture] != nil) {
		MTLRenderPassStencilAttachmentDescriptor *sd = [rpd stencilAttachment];
		[sd setTexture:[ss texture]];
		[sd setLevel:[ss level]];
		[sd setSlice:[ss slice]];
		[sd setDepthPlane:[ss depthPlane]];
		[sd setResolveTexture:[ss resolveTexture]];
		[sd setResolveLevel:[ss resolveLevel]];
		[sd setResolveSlice:[ss resolveSlice]];
		[sd setResolveDepthPlane:[ss resolveDepthPlane]];
		[sd setLoadAction:[ss loadAction]];
		[sd setStoreAction:[ss storeAction]];
		[sd setStoreActionOptions:[ss storeActionOptions]];
		[sd setClearStencil:[ss clearStencil]];
		[sd setStencilResolveFilter:[ss stencilResolveFilter]];
	}
	[rpd setRenderTargetArrayLength:[desc4 renderTargetArrayLength]];
	[rpd setRenderTargetWidth:[desc4 renderTargetWidth]];
	[rpd setRenderTargetHeight:[desc4 renderTargetHeight]];
	[rpd setDefaultRasterSampleCount:[desc4 defaultRasterSampleCount]];
	[rpd setVisibilityResultBuffer:[desc4 visibilityResultBuffer]];
	return rpd;
}

@interface NamiMetal4RenderCommandEncoder : NSObject <MTL4RenderCommandEncoder> {
	NamiMetal4CommandBuffer *_commandBuffer;
	NSString *_label;
	NamiMetal4ArgumentTable *_vsArgTable;
	NamiMetal4ArgumentTable *_fsArgTable;
	NSUInteger _tileWidth;
	NSUInteger _tileHeight;
	BOOL _ended;
}
- (instancetype)initWithCommandBuffer:(NamiMetal4CommandBuffer *)cb
			   descriptor:(MTL4RenderPassDescriptor *)descriptor
			      options:(MTL4RenderEncoderOptions)options;
@end

@implementation NamiMetal4RenderCommandEncoder

+ (void)load
{
	Protocol *proto = objc_getProtocol("MTL4RenderCommandEncoder");
	if (proto != nil) hm_adopt(self, proto, "MTL4RenderCommandEncoder");
	Protocol *base = objc_getProtocol("MTL4CommandEncoder");
	if (base != nil) hm_adopt(self, base, "MTL4CommandEncoder");
}

- (instancetype)initWithCommandBuffer:(NamiMetal4CommandBuffer *)cb
			   descriptor:(MTL4RenderPassDescriptor *)descriptor
			      options:(MTL4RenderEncoderOptions)options
{
	self = [super init];
	if (self == nil) return nil;
	_commandBuffer = [cb retain];
	_tileWidth = (descriptor != nil && [descriptor tileWidth] > 0) ? [descriptor tileWidth] : 32;
	_tileHeight = (descriptor != nil && [descriptor tileHeight] > 0) ? [descriptor tileHeight] : 32;
	MTLRenderPassDescriptor *rpd = hm4_translate_render_pass(descriptor);
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdRenderBegin];
	c->_obj0 = [rpd retain];
	c->_u0 = (NSUInteger)options;
	[_commandBuffer namiAppendCommand:c];
	[c release];
	return self;
}

- (void)dealloc
{
	[_vsArgTable release];
	[_fsArgTable release];
	[_label release];
	[_commandBuffer release];
	[super dealloc];
}

- (id<MTL4CommandBuffer>)commandBuffer { return _commandBuffer; }
- (NSString *)label { return [[_label copy] autorelease]; }
- (void)setLabel:(NSString *)label { [_label release]; _label = [label copy]; }
- (NSUInteger)tileWidth { return _tileWidth; }
- (NSUInteger)tileHeight { return _tileHeight; }

- (void)namiSnapshotArgsInto:(NamiMetal4Cmd *)c
{
	if (_vsArgTable != nil) {
		c->_snap0 = (struct hm4_arg_snapshot *)calloc(1, sizeof(*c->_snap0));
		if (c->_snap0 != NULL) [_vsArgTable namiSnapshotInto:c->_snap0];
	}
	if (_fsArgTable != nil) {
		c->_snap1 = (struct hm4_arg_snapshot *)calloc(1, sizeof(*c->_snap1));
		if (c->_snap1 != NULL) [_fsArgTable namiSnapshotInto:c->_snap1];
	}
}

- (void)setColorAttachmentMap:(MTLLogicalToPhysicalColorAttachmentMap *)mapping { (void)mapping; }

- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)pipelineState
{
	if (_ended || pipelineState == nil) return;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdRenderSetPSO];
	c->_obj0 = [(id)pipelineState retain];
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

- (void)setArgumentTable:(id<MTL4ArgumentTable>)argumentTable atStages:(MTLRenderStages)stages
{
	if (_ended) return;
	NamiMetal4ArgumentTable *t = [argumentTable isKindOfClass:[NamiMetal4ArgumentTable class]]
					 ? (NamiMetal4ArgumentTable *)argumentTable : nil;
	if ((stages & MTLRenderStageVertex) != 0 && _vsArgTable != t) {
		[_vsArgTable release];
		_vsArgTable = [t retain];
	}
	if ((stages & MTLRenderStageFragment) != 0 && _fsArgTable != t) {
		[_fsArgTable release];
		_fsArgTable = [t retain];
	}
}

- (void)setViewport:(MTLViewport)viewport
{
	[self setViewports:&viewport count:1];
}

- (void)setViewports:(const MTLViewport *)viewports count:(NSUInteger)count
{
	if (_ended || viewports == NULL || count == 0) return;
	if (count > 16) count = 16;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdRenderSetViewports];
	c->_u0 = count;
	memcpy(c->_viewports, viewports, count * sizeof(MTLViewport));
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

- (void)setVertexAmplificationCount:(NSUInteger)count viewMappings:(const MTLVertexAmplificationViewMapping *)viewMappings
{
	(void)count;
	(void)viewMappings;
}

- (void)setScissorRect:(MTLScissorRect)rect
{
	[self setScissorRects:&rect count:1];
}

- (void)setScissorRects:(const MTLScissorRect *)scissorRects count:(NSUInteger)count
{
	if (_ended || scissorRects == NULL || count == 0) return;
	if (count > 16) count = 16;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdRenderSetScissors];
	c->_u0 = count;
	memcpy(c->_scissors, scissorRects, count * sizeof(MTLScissorRect));
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

- (void)setDepthStencilState:(id<MTLDepthStencilState>)depthStencilState
{
	if (_ended) return;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdRenderSetDepthStencil];
	c->_obj0 = [(id)depthStencilState retain];
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

- (void)setCullMode:(MTLCullMode)cullMode
{
	if (_ended) return;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdRenderSetCullMode];
	c->_u0 = (NSUInteger)cullMode;
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

- (void)setDepthClipMode:(MTLDepthClipMode)depthClipMode
{
	if (_ended) return;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdRenderSetDepthClipMode];
	c->_u0 = (NSUInteger)depthClipMode;
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

- (void)setDepthBias:(float)depthBias slopeScale:(float)slopeScale clamp:(float)clamp
{
	if (_ended) return;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdRenderSetDepthBias];
	c->_f0 = depthBias;
	c->_f1 = slopeScale;
	c->_f2 = clamp;
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

- (void)setDepthTestMinBound:(float)minBound maxBound:(float)maxBound { (void)minBound; (void)maxBound; }

- (void)setFrontFacingWinding:(MTLWinding)frontFacingWinding
{
	if (_ended) return;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdRenderSetFrontWinding];
	c->_u0 = (NSUInteger)frontFacingWinding;
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

- (void)setTriangleFillMode:(MTLTriangleFillMode)fillMode
{
	if (_ended) return;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdRenderSetFillMode];
	c->_u0 = (NSUInteger)fillMode;
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

- (void)setBlendColorRed:(float)red green:(float)green blue:(float)blue alpha:(float)alpha
{
	if (_ended) return;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdRenderSetBlendColor];
	c->_f0 = red;
	c->_f1 = green;
	c->_f2 = blue;
	c->_f3 = alpha;
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

- (void)setStencilReferenceValue:(uint32_t)referenceValue
{
	[self setStencilFrontReferenceValue:referenceValue backReferenceValue:referenceValue];
}

- (void)setStencilFrontReferenceValue:(uint32_t)frontReferenceValue backReferenceValue:(uint32_t)backReferenceValue
{
	if (_ended) return;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdRenderSetStencilRef];
	c->_u0 = frontReferenceValue;
	c->_u1 = backReferenceValue;
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

- (void)setVisibilityResultMode:(MTLVisibilityResultMode)mode offset:(NSUInteger)offset
{
	if (_ended) return;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdRenderSetVisibility];
	c->_u0 = (NSUInteger)mode;
	c->_u1 = offset;
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

- (void)setColorStoreAction:(MTLStoreAction)storeAction atIndex:(NSUInteger)colorAttachmentIndex
{
	if (_ended) return;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdRenderSetColorStoreAction];
	c->_u0 = (NSUInteger)storeAction;
	c->_u1 = colorAttachmentIndex;
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

- (void)setDepthStoreAction:(MTLStoreAction)storeAction
{
	if (_ended) return;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdRenderSetDepthStoreAction];
	c->_u0 = (NSUInteger)storeAction;
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

- (void)setStencilStoreAction:(MTLStoreAction)storeAction
{
	if (_ended) return;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdRenderSetStencilStoreAction];
	c->_u0 = (NSUInteger)storeAction;
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

- (void)drawPrimitives:(MTLPrimitiveType)primitiveType
	   vertexStart:(NSUInteger)vertexStart
	   vertexCount:(NSUInteger)vertexCount
	 instanceCount:(NSUInteger)instanceCount
	  baseInstance:(NSUInteger)baseInstance
{
	if (_ended) return;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdRenderDraw];
	c->_u0 = (NSUInteger)primitiveType;
	c->_u1 = vertexStart;
	c->_u2 = vertexCount;
	c->_u3 = instanceCount;
	c->_u4 = baseInstance;
	[self namiSnapshotArgsInto:c];
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

- (void)drawPrimitives:(MTLPrimitiveType)primitiveType
	   vertexStart:(NSUInteger)vertexStart
	   vertexCount:(NSUInteger)vertexCount
	 instanceCount:(NSUInteger)instanceCount
{
	[self drawPrimitives:primitiveType vertexStart:vertexStart vertexCount:vertexCount instanceCount:instanceCount baseInstance:0];
}

- (void)drawPrimitives:(MTLPrimitiveType)primitiveType
	   vertexStart:(NSUInteger)vertexStart
	   vertexCount:(NSUInteger)vertexCount
{
	[self drawPrimitives:primitiveType vertexStart:vertexStart vertexCount:vertexCount instanceCount:1 baseInstance:0];
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType
		   indexCount:(NSUInteger)indexCount
		    indexType:(MTLIndexType)indexType
		  indexBuffer:(MTLGPUAddress)indexBuffer
	    indexBufferLength:(NSUInteger)indexBufferLength
		instanceCount:(NSUInteger)instanceCount
		   baseVertex:(NSInteger)baseVertex
		 baseInstance:(NSUInteger)baseInstance
{
	if (_ended) return;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdRenderDrawIndexed];
	c->_u0 = (NSUInteger)primitiveType;
	c->_u1 = indexCount;
	c->_u2 = (NSUInteger)indexType;
	c->_u3 = indexBufferLength;
	c->_u4 = instanceCount;
	c->_u5 = baseInstance;
	c->_i0 = baseVertex;
	c->_addr0 = indexBuffer;
	[self namiSnapshotArgsInto:c];
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType
		   indexCount:(NSUInteger)indexCount
		    indexType:(MTLIndexType)indexType
		  indexBuffer:(MTLGPUAddress)indexBuffer
	    indexBufferLength:(NSUInteger)indexBufferLength
		instanceCount:(NSUInteger)instanceCount
{
	[self drawIndexedPrimitives:primitiveType indexCount:indexCount indexType:indexType
			indexBuffer:indexBuffer indexBufferLength:indexBufferLength
		      instanceCount:instanceCount baseVertex:0 baseInstance:0];
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType
		   indexCount:(NSUInteger)indexCount
		    indexType:(MTLIndexType)indexType
		  indexBuffer:(MTLGPUAddress)indexBuffer
	    indexBufferLength:(NSUInteger)indexBufferLength
{
	[self drawIndexedPrimitives:primitiveType indexCount:indexCount indexType:indexType
			indexBuffer:indexBuffer indexBufferLength:indexBufferLength
		      instanceCount:1 baseVertex:0 baseInstance:0];
}

- (void)drawPrimitives:(MTLPrimitiveType)primitiveType indirectBuffer:(MTLGPUAddress)indirectBuffer
{
	if (_ended) return;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdRenderDrawIndirect];
	c->_u0 = (NSUInteger)primitiveType;
	c->_addr0 = indirectBuffer;
	[self namiSnapshotArgsInto:c];
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType
		    indexType:(MTLIndexType)indexType
		  indexBuffer:(MTLGPUAddress)indexBuffer
	    indexBufferLength:(NSUInteger)indexBufferLength
	       indirectBuffer:(MTLGPUAddress)indirectBuffer
{
	if (_ended) return;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdRenderDrawIndexedIndirect];
	c->_u0 = (NSUInteger)primitiveType;
	c->_u2 = (NSUInteger)indexType;
	c->_u3 = indexBufferLength;
	c->_addr0 = indexBuffer;
	c->_addr1 = indirectBuffer;
	[self namiSnapshotArgsInto:c];
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)indirectCommandBuffer withRange:(NSRange)executionRange
{
	(void)indirectCommandBuffer; (void)executionRange;
}

- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)indirectCommandBuffer indirectBuffer:(MTLGPUAddress)indirectRangeBuffer
{
	(void)indirectCommandBuffer; (void)indirectRangeBuffer;
}

/* Mesh / tile shaders (not supported on Adreno 620 hardware) */
- (void)setObjectThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index { (void)length; (void)index; }
- (void)drawMeshThreadgroups:(MTLSize)a threadsPerObjectThreadgroup:(MTLSize)b threadsPerMeshThreadgroup:(MTLSize)c { (void)a; (void)b; (void)c; }
- (void)drawMeshThreads:(MTLSize)a threadsPerObjectThreadgroup:(MTLSize)b threadsPerMeshThreadgroup:(MTLSize)c { (void)a; (void)b; (void)c; }
- (void)drawMeshThreadgroupsWithIndirectBuffer:(MTLGPUAddress)a threadsPerObjectThreadgroup:(MTLSize)b threadsPerMeshThreadgroup:(MTLSize)c { (void)a; (void)b; (void)c; }
- (void)dispatchThreadsPerTile:(MTLSize)threadsPerTile { (void)threadsPerTile; }
- (void)setThreadgroupMemoryLength:(NSUInteger)length offset:(NSUInteger)offset atIndex:(NSUInteger)index { (void)length; (void)offset; (void)index; }

/* Barriers, fences, timestamps, debug */
- (void)barrierAfterQueueStages:(MTLStages)afterQueueStages
		   beforeStages:(MTLStages)beforeStages
	      visibilityOptions:(MTL4VisibilityOptions)visibilityOptions
{
	(void)afterQueueStages;
	(void)beforeStages;
	if (_ended) return;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdRenderBarrier];
	c->_u0 = (NSUInteger)visibilityOptions;
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

- (void)barrierAfterStages:(MTLStages)afterStages
	 beforeQueueStages:(MTLStages)beforeQueueStages
	 visibilityOptions:(MTL4VisibilityOptions)visibilityOptions
{
	[self barrierAfterQueueStages:afterStages beforeStages:beforeQueueStages visibilityOptions:visibilityOptions];
}

- (void)barrierAfterEncoderStages:(MTLStages)afterEncoderStages
	      beforeEncoderStages:(MTLStages)beforeEncoderStages
		visibilityOptions:(MTL4VisibilityOptions)visibilityOptions
{
	[self barrierAfterQueueStages:afterEncoderStages beforeStages:beforeEncoderStages visibilityOptions:visibilityOptions];
}

- (void)updateFence:(id<MTLFence>)fence afterEncoderStages:(MTLStages)afterEncoderStages
{
	(void)afterEncoderStages;
	if (_ended || fence == nil) return;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdRenderUpdateFence];
	c->_obj0 = [(id)fence retain];
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

- (void)waitForFence:(id<MTLFence>)fence beforeEncoderStages:(MTLStages)beforeEncoderStages
{
	(void)beforeEncoderStages;
	if (_ended || fence == nil) return;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdRenderWaitFence];
	c->_obj0 = [(id)fence retain];
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

- (void)writeTimestampWithGranularity:(MTL4TimestampGranularity)granularity
			   afterStage:(MTLRenderStages)stage
			     intoHeap:(id<MTL4CounterHeap>)counterHeap
			      atIndex:(NSUInteger)index
{
	(void)granularity;
	(void)stage;
	if (_ended || counterHeap == nil) return;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdWriteTimestamp];
	c->_obj0 = [(id)counterHeap retain];
	c->_u0 = index;
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

- (void)insertDebugSignpost:(NSString *)string { (void)string; }
- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}

- (void)endEncoding
{
	if (_ended) return;
	_ended = YES;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdRenderEnd];
	[_commandBuffer namiAppendCommand:c];
	[c release];
}

@end

/* --- NamiMetal4CommandBuffer implementation ------------------------------------------------------------------ */

@implementation NamiMetal4CommandBuffer

+ (void)load
{
	Protocol *proto = objc_getProtocol("MTL4CommandBuffer");
	if (proto != nil) hm_adopt(self, proto, "MTL4CommandBuffer");
}

- (instancetype)initWithDevice:(NamiMetalDevice *)device
{
	self = [super init];
	if (self == nil) return nil;
	_lock = OS_UNFAIR_LOCK_INIT;
	_device = [device retain];
	_commands = [[NSMutableArray alloc] init];
	_residencySets = [[NSMutableArray alloc] init];
	_debugGroups = [[NSMutableArray alloc] init];
	return self;
}

- (void)dealloc
{
	[_allocator release];
	[_commands release];
	[_residencySets release];
	[_debugGroups release];
	[_label release];
	[_device release];
	[super dealloc];
}

- (id<MTLDevice>)device { return (id<MTLDevice>)_device; }

- (NSString *)label
{
	os_unfair_lock_lock(&_lock);
	NSString *ret = [_label copy];
	os_unfair_lock_unlock(&_lock);
	return [ret autorelease];
}

- (void)setLabel:(NSString *)label
{
	NSString *copy = [label copy];
	os_unfair_lock_lock(&_lock);
	[_label release];
	_label = copy;
	os_unfair_lock_unlock(&_lock);
}

- (void)namiBeginWithAllocator:(id<MTL4CommandAllocator>)allocator options:(MTL4CommandBufferOptions *)options
{
	(void)options;
	os_unfair_lock_lock(&_lock);
	[_allocator release];
	_allocator = [allocator isKindOfClass:[NamiMetal4CommandAllocator class]]
			 ? [(NamiMetal4CommandAllocator *)allocator retain] : nil;
	[_commands removeAllObjects];
	[_residencySets removeAllObjects];
	_recording = YES;
	_ended = NO;
	os_unfair_lock_unlock(&_lock);
}

- (void)beginCommandBufferWithAllocator:(id<MTL4CommandAllocator>)allocator options:(MTL4CommandBufferOptions *)options
{
	[self namiBeginWithAllocator:allocator options:options];
}

- (void)beginCommandBufferWithAllocator:(id<MTL4CommandAllocator>)allocator
{
	[self namiBeginWithAllocator:allocator options:nil];
}

- (void)endCommandBuffer
{
	os_unfair_lock_lock(&_lock);
	_recording = NO;
	_ended = YES;
	os_unfair_lock_unlock(&_lock);
}

- (void)namiAppendCommand:(NamiMetal4Cmd *)cmd
{
	if (cmd == nil) return;
	os_unfair_lock_lock(&_lock);
	[_commands addObject:cmd];
	NamiMetal4CommandAllocator *alloc = [_allocator retain];
	os_unfair_lock_unlock(&_lock);
	if (alloc != nil) {
		[alloc namiAccountBytes:(uint64_t)class_getInstanceSize([NamiMetal4Cmd class]) +
					(cmd->_snap0 != NULL ? sizeof(*cmd->_snap0) : 0) +
					(cmd->_snap1 != NULL ? sizeof(*cmd->_snap1) : 0)];
		[alloc release];
	}
}

- (id<MTL4RenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTL4RenderPassDescriptor *)descriptor
							   options:(MTL4RenderEncoderOptions)options
{
	return [[[NamiMetal4RenderCommandEncoder alloc] initWithCommandBuffer:self descriptor:descriptor options:options] autorelease];
}

- (id<MTL4RenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTL4RenderPassDescriptor *)descriptor
{
	return [self renderCommandEncoderWithDescriptor:descriptor options:MTL4RenderEncoderOptionNone];
}

- (id<MTL4ComputeCommandEncoder>)computeCommandEncoder
{
	return [[[NamiMetal4ComputeCommandEncoder alloc] initWithCommandBuffer:self] autorelease];
}

- (id<MTL4MachineLearningCommandEncoder>)machineLearningCommandEncoder
{
	return nil;
}

- (void)useResidencySet:(id<MTLResidencySet>)residencySet
{
	if (residencySet == nil) return;
	os_unfair_lock_lock(&_lock);
	if ([_residencySets indexOfObjectIdenticalTo:residencySet] == NSNotFound) {
		[_residencySets addObject:residencySet];
	}
	os_unfair_lock_unlock(&_lock);
}

- (void)useResidencySets:(const id<MTLResidencySet> *)residencySets count:(NSUInteger)count
{
	if (residencySets == NULL) return;
	for (NSUInteger i = 0; i < count; i++) {
		[self useResidencySet:residencySets[i]];
	}
}

- (void)pushDebugGroup:(NSString *)string
{
	if (string == nil) return;
	NSString *copy = [string copy];
	os_unfair_lock_lock(&_lock);
	[_debugGroups addObject:copy];
	os_unfair_lock_unlock(&_lock);
	[copy release];
}

- (void)popDebugGroup
{
	os_unfair_lock_lock(&_lock);
	if ([_debugGroups count] > 0) [_debugGroups removeLastObject];
	os_unfair_lock_unlock(&_lock);
}

- (void)writeTimestampIntoHeap:(id<MTL4CounterHeap>)counterHeap atIndex:(NSUInteger)index
{
	if (counterHeap == nil) return;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdWriteTimestamp];
	c->_obj0 = [(id)counterHeap retain];
	c->_u0 = index;
	[self namiAppendCommand:c];
	[c release];
}

- (void)resolveCounterHeap:(id<MTL4CounterHeap>)counterHeap
		 withRange:(NSRange)range
		intoBuffer:(MTL4BufferRange)bufferRange
		 waitFence:(id<MTLFence>)fenceToWait
	       updateFence:(id<MTLFence>)fenceToUpdate
{
	(void)fenceToWait;
	(void)fenceToUpdate;
	if (counterHeap == nil) return;
	NamiMetal4Cmd *c = [[NamiMetal4Cmd alloc] initWithKind:NamiMetal4CmdResolveCounterHeap];
	c->_obj0 = [(id)counterHeap retain];
	c->_range0 = range;
	c->_addr0 = bufferRange.bufferAddress;
	c->_u0 = (NSUInteger)bufferRange.length;
	[self namiAppendCommand:c];
	[c release];
}

- (void)namiReplayOnMetal3CommandBuffer:(id<MTLCommandBuffer>)m3cb queueResidencySets:(NSArray *)queueSets
{
	os_unfair_lock_lock(&_lock);
	NSArray *cmds = [_commands copy];
	NSArray *cbSets = [_residencySets copy];
	os_unfair_lock_unlock(&_lock);

	NSMutableArray *allSets = [[NSMutableArray alloc] initWithCapacity:[cbSets count] + [queueSets count]];
	if (cbSets != nil) [allSets addObjectsFromArray:cbSets];
	if (queueSets != nil) [allSets addObjectsFromArray:queueSets];

	if ([m3cb isKindOfClass:[NamiMetalCommandBuffer class]]) {
		for (id rs in allSets) {
			[(NamiMetalCommandBuffer *)m3cb useResidencySet:rs];
		}
	}

	id<MTLComputeCommandEncoder> compEnc = nil;
	id<MTLBlitCommandEncoder> blitEnc = nil;
	id<MTLRenderCommandEncoder> rendEnc = nil;
	id<MTLComputePipelineState> lastCompPSO = nil;
	NSUInteger lastTGMem[8] = { 0 };
	BOOL hasTGMem[8] = { NO };

	for (NamiMetal4Cmd *c in cmds) {
		switch (c->_kind) {
		case NamiMetal4CmdComputeBegin:
			lastCompPSO = nil;
			memset(lastTGMem, 0, sizeof(lastTGMem));
			memset(hasTGMem, 0, sizeof(hasTGMem));
			break;

		case NamiMetal4CmdComputeSetPSO:
			lastCompPSO = (id<MTLComputePipelineState>)c->_obj0;
			if (compEnc != nil && lastCompPSO != nil) [compEnc setComputePipelineState:lastCompPSO];
			break;

		case NamiMetal4CmdComputeSetTGMem:
			if (c->_u1 < 8) {
				lastTGMem[c->_u1] = c->_u0;
				hasTGMem[c->_u1] = YES;
			}
			if (compEnc != nil) [compEnc setThreadgroupMemoryLength:c->_u0 atIndex:c->_u1];
			break;

		case NamiMetal4CmdComputeDispatchThreads:
		case NamiMetal4CmdComputeDispatchGroups:
		case NamiMetal4CmdComputeDispatchIndirect:
		case NamiMetal4CmdComputeBarrier:
		case NamiMetal4CmdComputeUpdateFence:
		case NamiMetal4CmdComputeWaitFence: {
			if (blitEnc != nil) { [blitEnc endEncoding]; blitEnc = nil; }
			if (rendEnc != nil) { [rendEnc endEncoding]; rendEnc = nil; }
			if (compEnc == nil) {
				compEnc = [m3cb computeCommandEncoder];
				if (lastCompPSO != nil) [compEnc setComputePipelineState:lastCompPSO];
				for (unsigned ti = 0; ti < 8; ti++) {
					if (hasTGMem[ti]) [compEnc setThreadgroupMemoryLength:lastTGMem[ti] atIndex:ti];
				}
			}
			if (c->_kind == NamiMetal4CmdComputeDispatchThreads) {
				hm4_bind_compute_args(compEnc, c->_snap0, allSets);
				[compEnc dispatchThreads:c->_size0 threadsPerThreadgroup:c->_size1];
			} else if (c->_kind == NamiMetal4CmdComputeDispatchGroups) {
				hm4_bind_compute_args(compEnc, c->_snap0, allSets);
				[compEnc dispatchThreadgroups:c->_size0 threadsPerThreadgroup:c->_size1];
			} else if (c->_kind == NamiMetal4CmdComputeDispatchIndirect) {
				hm4_bind_compute_args(compEnc, c->_snap0, allSets);
				NSUInteger off = 0;
				id<MTLBuffer> indBuf = hm4_resolve_buffer_address(c->_addr0, allSets, &off);
				if (indBuf != nil) {
					[compEnc dispatchThreadgroupsWithIndirectBuffer:indBuf
								   indirectBufferOffset:off
								  threadsPerThreadgroup:c->_size1];
				}
			} else if (c->_kind == NamiMetal4CmdComputeBarrier) {
				[compEnc memoryBarrierWithScope:MTLBarrierScopeBuffers | MTLBarrierScopeTextures];
			} else if (c->_kind == NamiMetal4CmdComputeUpdateFence) {
				[compEnc updateFence:(id<MTLFence>)c->_obj0];
			} else if (c->_kind == NamiMetal4CmdComputeWaitFence) {
				[compEnc waitForFence:(id<MTLFence>)c->_obj0];
			}
			break;
		}

		case NamiMetal4CmdComputeEnd:
			if (compEnc != nil) { [compEnc endEncoding]; compEnc = nil; }
			if (blitEnc != nil) { [blitEnc endEncoding]; blitEnc = nil; }
			break;

		case NamiMetal4CmdBlitCopyBufToBuf:
		case NamiMetal4CmdBlitCopyBufToTex:
		case NamiMetal4CmdBlitCopyTexToBuf:
		case NamiMetal4CmdBlitCopyTexToTexFull:
		case NamiMetal4CmdBlitCopyTexToTexSlices:
		case NamiMetal4CmdBlitCopyTexToTexRegion:
		case NamiMetal4CmdBlitFillBuf:
		case NamiMetal4CmdBlitGenMipmaps: {
			if (compEnc != nil) { [compEnc endEncoding]; compEnc = nil; }
			if (rendEnc != nil) { [rendEnc endEncoding]; rendEnc = nil; }
			if (blitEnc == nil) blitEnc = [m3cb blitCommandEncoder];
			if (c->_kind == NamiMetal4CmdBlitCopyBufToBuf) {
				[blitEnc copyFromBuffer:(id<MTLBuffer>)c->_obj0 sourceOffset:c->_u0
					       toBuffer:(id<MTLBuffer>)c->_obj1 destinationOffset:c->_u1 size:c->_u2];
			} else if (c->_kind == NamiMetal4CmdBlitCopyBufToTex) {
				[blitEnc copyFromBuffer:(id<MTLBuffer>)c->_obj0 sourceOffset:c->_u0
				      sourceBytesPerRow:c->_u1 sourceBytesPerImage:c->_u2 sourceSize:c->_size0
					      toTexture:(id<MTLTexture>)c->_obj1 destinationSlice:c->_u3
				       destinationLevel:c->_u4 destinationOrigin:c->_origin0
						options:(MTLBlitOption)c->_u5];
			} else if (c->_kind == NamiMetal4CmdBlitCopyTexToBuf) {
				[blitEnc copyFromTexture:(id<MTLTexture>)c->_obj0 sourceSlice:c->_u0 sourceLevel:c->_u1
					    sourceOrigin:c->_origin0 sourceSize:c->_size0
						toBuffer:(id<MTLBuffer>)c->_obj1 destinationOffset:c->_u2
				  destinationBytesPerRow:c->_u3 destinationBytesPerImage:c->_u4
						 options:(MTLBlitOption)c->_u5];
			} else if (c->_kind == NamiMetal4CmdBlitCopyTexToTexFull) {
				[blitEnc copyFromTexture:(id<MTLTexture>)c->_obj0 toTexture:(id<MTLTexture>)c->_obj1];
			} else if (c->_kind == NamiMetal4CmdBlitCopyTexToTexSlices) {
				[blitEnc copyFromTexture:(id<MTLTexture>)c->_obj0 sourceSlice:c->_u0 sourceLevel:c->_u1
					       toTexture:(id<MTLTexture>)c->_obj1 destinationSlice:c->_u2
					destinationLevel:c->_u3 sliceCount:c->_u4 levelCount:c->_u5];
			} else if (c->_kind == NamiMetal4CmdBlitCopyTexToTexRegion) {
				[blitEnc copyFromTexture:(id<MTLTexture>)c->_obj0 sourceSlice:c->_u0 sourceLevel:c->_u1
					    sourceOrigin:c->_origin0 sourceSize:c->_size0
					       toTexture:(id<MTLTexture>)c->_obj1 destinationSlice:c->_u2
					destinationLevel:c->_u3 destinationOrigin:c->_origin1];
			} else if (c->_kind == NamiMetal4CmdBlitFillBuf) {
				[blitEnc fillBuffer:(id<MTLBuffer>)c->_obj0 range:c->_range0 value:(uint8_t)c->_u0];
			} else if (c->_kind == NamiMetal4CmdBlitGenMipmaps) {
				[blitEnc generateMipmapsForTexture:(id<MTLTexture>)c->_obj0];
			}
			break;
		}

		case NamiMetal4CmdBlitCopyTensorToTensor: {
			/* Fast GPU buffer-to-buffer copy when whole backing buffers match; else slice copy via CPU staging. */
			if (compEnc != nil) { [compEnc endEncoding]; compEnc = nil; }
			if (rendEnc != nil) { [rendEnc endEncoding]; rendEnc = nil; }
			if ([c->_obj0 isKindOfClass:[NamiMetalTensor class]] && [c->_obj3 isKindOfClass:[NamiMetalTensor class]]) {
				NamiMetalTensor *srcT = (NamiMetalTensor *)c->_obj0;
				NamiMetalTensor *dstT = (NamiMetalTensor *)c->_obj3;
				if (c->_u0 == MTLTensorPlaneTypeData && c->_u1 == MTLTensorPlaneTypeData &&
				    [srcT namiByteLength] == [dstT namiByteLength] &&
				    [srcT dataType] == [dstT dataType] &&
				    [srcT namiBackingBuffer] != nil && [dstT namiBackingBuffer] != nil) {
					if (blitEnc == nil) blitEnc = [m3cb blitCommandEncoder];
					[blitEnc copyFromBuffer:[srcT namiBackingBuffer] sourceOffset:[srcT namiBufferOffset]
						       toBuffer:[dstT namiBackingBuffer] destinationOffset:[dstT namiBufferOffset]
							   size:[srcT namiByteLength]];
				} else {
					NSUInteger bits = 32;
					hm4_tensor_data_type_bits([srcT dataType], &bits);
					MTLTensorExtents *sd = (MTLTensorExtents *)c->_obj2;
					NSUInteger elems = 1;
					for (NSUInteger di = 0; sd != nil && di < [sd rank]; di++) {
						NSInteger ext = [sd extentAtDimensionIndex:di];
						if (ext > 0) elems *= (NSUInteger)ext;
					}
					NSUInteger tmpBytes = (elems * bits + 7) / 8;
					void *tmp = tmpBytes > 0 ? malloc(tmpBytes) : NULL;
					if (tmp != NULL) {
						[srcT getBytes:tmp strides:[srcT strides]
						       fromSliceOrigin:(MTLTensorExtents *)c->_obj1
						       sliceDimensions:sd
								 plane:(MTLTensorPlaneType)c->_u0];
						[dstT replaceSliceOrigin:(MTLTensorExtents *)c->_obj4
							 sliceDimensions:(MTLTensorExtents *)c->_obj5
								   plane:(MTLTensorPlaneType)c->_u1
							       withBytes:tmp
								 strides:[dstT strides]];
						free(tmp);
					}
				}
			}
			break;
		}

		case NamiMetal4CmdRenderBegin:
			if (compEnc != nil) { [compEnc endEncoding]; compEnc = nil; }
			if (blitEnc != nil) { [blitEnc endEncoding]; blitEnc = nil; }
			if (rendEnc != nil) { [rendEnc endEncoding]; rendEnc = nil; }
			rendEnc = [m3cb renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)c->_obj0];
			break;

		case NamiMetal4CmdRenderSetPSO:
			if (rendEnc != nil) [rendEnc setRenderPipelineState:(id<MTLRenderPipelineState>)c->_obj0];
			break;

		case NamiMetal4CmdRenderSetViewports:
			if (rendEnc != nil) {
				if (c->_u0 == 1) [rendEnc setViewport:c->_viewports[0]];
				else [rendEnc setViewports:c->_viewports count:c->_u0];
			}
			break;

		case NamiMetal4CmdRenderSetScissors:
			if (rendEnc != nil) {
				if (c->_u0 == 1) [rendEnc setScissorRect:c->_scissors[0]];
				else [rendEnc setScissorRects:c->_scissors count:c->_u0];
			}
			break;

		case NamiMetal4CmdRenderSetDepthStencil:
			if (rendEnc != nil) [rendEnc setDepthStencilState:(id<MTLDepthStencilState>)c->_obj0];
			break;

		case NamiMetal4CmdRenderSetCullMode:
			if (rendEnc != nil) [rendEnc setCullMode:(MTLCullMode)c->_u0];
			break;

		case NamiMetal4CmdRenderSetDepthClipMode:
			if (rendEnc != nil) [rendEnc setDepthClipMode:(MTLDepthClipMode)c->_u0];
			break;

		case NamiMetal4CmdRenderSetDepthBias:
			if (rendEnc != nil) [rendEnc setDepthBias:c->_f0 slopeScale:c->_f1 clamp:c->_f2];
			break;

		case NamiMetal4CmdRenderSetFrontWinding:
			if (rendEnc != nil) [rendEnc setFrontFacingWinding:(MTLWinding)c->_u0];
			break;

		case NamiMetal4CmdRenderSetFillMode:
			if (rendEnc != nil) [rendEnc setTriangleFillMode:(MTLTriangleFillMode)c->_u0];
			break;

		case NamiMetal4CmdRenderSetBlendColor:
			if (rendEnc != nil) [rendEnc setBlendColorRed:c->_f0 green:c->_f1 blue:c->_f2 alpha:c->_f3];
			break;

		case NamiMetal4CmdRenderSetStencilRef:
			if (rendEnc != nil) {
				if (c->_u0 == c->_u1) [rendEnc setStencilReferenceValue:(uint32_t)c->_u0];
				else [rendEnc setStencilFrontReferenceValue:(uint32_t)c->_u0 backReferenceValue:(uint32_t)c->_u1];
			}
			break;

		case NamiMetal4CmdRenderSetVisibility:
			if (rendEnc != nil) [rendEnc setVisibilityResultMode:(MTLVisibilityResultMode)c->_u0 offset:c->_u1];
			break;

		case NamiMetal4CmdRenderSetColorStoreAction:
			if (rendEnc != nil) [rendEnc setColorStoreAction:(MTLStoreAction)c->_u0 atIndex:c->_u1];
			break;

		case NamiMetal4CmdRenderSetDepthStoreAction:
			if (rendEnc != nil) [rendEnc setDepthStoreAction:(MTLStoreAction)c->_u0];
			break;

		case NamiMetal4CmdRenderSetStencilStoreAction:
			if (rendEnc != nil) [rendEnc setStencilStoreAction:(MTLStoreAction)c->_u0];
			break;

		case NamiMetal4CmdRenderDraw:
			if (rendEnc != nil) {
				hm4_bind_render_args(rendEnc, c->_snap0, c->_snap1, allSets);
				[rendEnc drawPrimitives:(MTLPrimitiveType)c->_u0 vertexStart:c->_u1 vertexCount:c->_u2
					  instanceCount:c->_u3 baseInstance:c->_u4];
			}
			break;

		case NamiMetal4CmdRenderDrawIndexed:
			if (rendEnc != nil) {
				hm4_bind_render_args(rendEnc, c->_snap0, c->_snap1, allSets);
				NSUInteger idxOff = 0;
				id<MTLBuffer> idxBuf = hm4_resolve_buffer_address(c->_addr0, allSets, &idxOff);
				if (idxBuf != nil) {
					[rendEnc drawIndexedPrimitives:(MTLPrimitiveType)c->_u0 indexCount:c->_u1
							     indexType:(MTLIndexType)c->_u2 indexBuffer:idxBuf
						     indexBufferOffset:idxOff instanceCount:c->_u4
							    baseVertex:c->_i0 baseInstance:c->_u5];
				}
			}
			break;

		case NamiMetal4CmdRenderDrawIndirect:
			if (rendEnc != nil) {
				hm4_bind_render_args(rendEnc, c->_snap0, c->_snap1, allSets);
				NSUInteger indOff = 0;
				id<MTLBuffer> indBuf = hm4_resolve_buffer_address(c->_addr0, allSets, &indOff);
				if (indBuf != nil) {
					[rendEnc drawPrimitives:(MTLPrimitiveType)c->_u0 indirectBuffer:indBuf indirectBufferOffset:indOff];
				}
			}
			break;

		case NamiMetal4CmdRenderDrawIndexedIndirect:
			if (rendEnc != nil) {
				hm4_bind_render_args(rendEnc, c->_snap0, c->_snap1, allSets);
				NSUInteger idxOff = 0, indOff = 0;
				id<MTLBuffer> idxBuf = hm4_resolve_buffer_address(c->_addr0, allSets, &idxOff);
				id<MTLBuffer> indBuf = hm4_resolve_buffer_address(c->_addr1, allSets, &indOff);
				if (idxBuf != nil && indBuf != nil) {
					[rendEnc drawIndexedPrimitives:(MTLPrimitiveType)c->_u0 indexType:(MTLIndexType)c->_u2
							   indexBuffer:idxBuf indexBufferOffset:idxOff
							indirectBuffer:indBuf indirectBufferOffset:indOff];
				}
			}
			break;

		case NamiMetal4CmdRenderBarrier:
			if (rendEnc != nil) {
				[rendEnc memoryBarrierWithScope:MTLBarrierScopeBuffers | MTLBarrierScopeTextures
						    afterStages:MTLRenderStageVertex | MTLRenderStageFragment
						   beforeStages:MTLRenderStageVertex | MTLRenderStageFragment];
			}
			break;

		case NamiMetal4CmdRenderUpdateFence:
			if (rendEnc != nil) [rendEnc updateFence:(id<MTLFence>)c->_obj0 afterStages:MTLRenderStageFragment];
			break;

		case NamiMetal4CmdRenderWaitFence:
			if (rendEnc != nil) [rendEnc waitForFence:(id<MTLFence>)c->_obj0 beforeStages:MTLRenderStageVertex];
			break;

		case NamiMetal4CmdRenderEnd:
			if (rendEnc != nil) { [rendEnc endEncoding]; rendEnc = nil; }
			break;

		case NamiMetal4CmdWriteTimestamp:
			if ([c->_obj0 isKindOfClass:[NamiMetal4CounterHeap class]]) {
				/* Sample monotonic counter scaled to 19.2 MHz ticks (matches A620 ALWAYS_ON frequency). */
				uint64_t ticks = (uint64_t)((double)hmt_now() * 0.0192);
				[(NamiMetal4CounterHeap *)c->_obj0 namiWriteTimestamp:ticks atIndex:c->_u0];
			}
			break;

		case NamiMetal4CmdResolveCounterHeap:
			if ([c->_obj0 isKindOfClass:[NamiMetal4CounterHeap class]]) {
				NSUInteger dstOff = 0;
				id<MTLBuffer> dstBuf = hm4_resolve_buffer_address(c->_addr0, allSets, &dstOff);
				if (dstBuf != nil && [dstBuf contents] != NULL) {
					NSUInteger avail = [dstBuf length] > dstOff ? ([dstBuf length] - dstOff) : 0;
					NSUInteger cap = (c->_u0 != (NSUInteger)-1 && c->_u0 < avail) ? c->_u0 : avail;
					[(NamiMetal4CounterHeap *)c->_obj0 namiCopyRange:c->_range0
									      intoBuffer:(uint8_t *)[dstBuf contents] + dstOff
										maxBytes:cap];
				}
			}
			break;
		}
	}

	if (compEnc != nil) [compEnc endEncoding];
	if (blitEnc != nil) [blitEnc endEncoding];
	if (rendEnc != nil) [rendEnc endEncoding];

	[allSets release];
	[cbSets release];
	[cmds release];
}

@end

/* --- NamiMetal4CommitFeedback & NamiMetal4CommandQueue ------------------------------------------------------- */

@interface NamiMetal4CommitFeedback : NSObject <MTL4CommitFeedback> {
	NSError *_error;
	CFTimeInterval _gpuStartTime;
	CFTimeInterval _gpuEndTime;
}
- (instancetype)initWithError:(NSError *)error startTime:(CFTimeInterval)start endTime:(CFTimeInterval)end;
@end

@implementation NamiMetal4CommitFeedback

+ (void)load
{
	Protocol *proto = objc_getProtocol("MTL4CommitFeedback");
	if (proto != nil) hm_adopt(self, proto, "MTL4CommitFeedback");
}

- (instancetype)initWithError:(NSError *)error startTime:(CFTimeInterval)start endTime:(CFTimeInterval)end
{
	self = [super init];
	if (self == nil) return nil;
	_error = [error retain];
	_gpuStartTime = start;
	_gpuEndTime = end;
	return self;
}

- (void)dealloc
{
	[_error release];
	[super dealloc];
}

- (NSError *)error { return _error; }
- (CFTimeInterval)GPUStartTime { return _gpuStartTime; }
- (CFTimeInterval)GPUEndTime { return _gpuEndTime; }

@end

@interface NamiMetal4PendingEvent : NSObject {
@public
	id<MTLEvent> _event;
	uint64_t _value;
}
@end

@implementation NamiMetal4PendingEvent
- (void)dealloc { [_event release]; [super dealloc]; }
@end

@interface NamiMetal4CommandQueue : NSObject <MTL4CommandQueue> {
	NamiMetalDevice *_device;
	id<MTLCommandQueue> _m3Queue;
	NSString *_label;
	dispatch_queue_t _feedbackQueue;
	BOOL _ownsFeedbackQueue;
	NSMutableArray *_residencySets;
	NSMutableArray *_pendingWaits;
	os_unfair_lock _lock;
}
- (instancetype)initWithDevice:(NamiMetalDevice *)device descriptor:(MTL4CommandQueueDescriptor *)descriptor;
@end

@implementation NamiMetal4CommandQueue

+ (void)load
{
	Protocol *proto = objc_getProtocol("MTL4CommandQueue");
	if (proto != nil) hm_adopt(self, proto, "MTL4CommandQueue");
}

- (instancetype)initWithDevice:(NamiMetalDevice *)device descriptor:(MTL4CommandQueueDescriptor *)descriptor
{
	self = [super init];
	if (self == nil) return nil;
	_lock = OS_UNFAIR_LOCK_INIT;
	_device = [device retain];
	_m3Queue = [device newCommandQueue];
	if (_m3Queue == nil) {
		[_device release];
		[self release];
		return nil;
	}
	_label = descriptor != nil ? [[descriptor label] copy] : nil;
	if (_label != nil) [_m3Queue setLabel:_label];
	dispatch_queue_t fq = descriptor != nil ? [descriptor feedbackQueue] : NULL;
	if (fq != NULL) {
		dispatch_retain(fq);
		_feedbackQueue = fq;
		_ownsFeedbackQueue = YES;
	} else {
		_feedbackQueue = dispatch_queue_create("nami.metal4.feedback", DISPATCH_QUEUE_SERIAL);
		_ownsFeedbackQueue = YES;
	}
	_residencySets = [[NSMutableArray alloc] init];
	_pendingWaits = [[NSMutableArray alloc] init];
	return self;
}

- (void)dealloc
{
	if (_ownsFeedbackQueue && _feedbackQueue != NULL) dispatch_release(_feedbackQueue);
	[_pendingWaits release];
	[_residencySets release];
	[_label release];
	[_m3Queue release];
	[_device release];
	[super dealloc];
}

- (id<MTLDevice>)device { return (id<MTLDevice>)_device; }
- (NSString *)label { return _label; }

static NSArray *
hm4_extract_feedback_handlers(MTL4CommitOptions *options)
{
	if (options == nil) return nil;
	/* Apple's MTL4CommitOptions stores registered blocks in an internal array/ivar; probe common getters safely. */
	SEL candidates[] = {
		NSSelectorFromString(@"feedbackHandlers"),
		NSSelectorFromString(@"commitFeedbackHandlers"),
	};
	for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
		if (candidates[i] != NULL && [options respondsToSelector:candidates[i]]) {
			id v = ((id (*)(id, SEL))objc_msgSend)(options, candidates[i]);
			if ([v isKindOfClass:[NSArray class]]) return [(NSArray *)v copy];
		}
	}
	Ivar iv = class_getInstanceVariable([options class], "_feedbackHandlers");
	if (iv == NULL) iv = class_getInstanceVariable([options class], "_handlers");
	if (iv != NULL) {
		id v = object_getIvar(options, iv);
		if ([v isKindOfClass:[NSArray class]]) return [(NSArray *)v copy];
	}
	return nil;
}

static id
hm4_extract_feedback_dispatch(MTL4CommitOptions *options)
{
	if (options == nil) return nil;
	SEL s = NSSelectorFromString(@"commitFeedbackDispatch");
	if (s != NULL && [options respondsToSelector:s]) {
		id d = ((id (*)(id, SEL))objc_msgSend)(options, s);
		if (d != nil) return [d retain];
	}
	Ivar iv = class_getInstanceVariable([options class], "_commitFeedbackDispatch");
	if (iv != NULL) {
		id d = object_getIvar(options, iv);
		if (d != nil) return [d retain];
	}
	return nil;
}

- (void)namiCommit:(const id<MTL4CommandBuffer> *)commandBuffers count:(NSUInteger)count options:(MTL4CommitOptions *)options
{
	if (commandBuffers == NULL || count == 0) return;

	os_unfair_lock_lock(&_lock);
	NSArray *setsSnap = [_residencySets copy];
	NSArray *waitsSnap = [_pendingWaits copy];
	[_pendingWaits removeAllObjects];
	os_unfair_lock_unlock(&_lock);

	id<MTLCommandBuffer> m3cb = [_m3Queue commandBuffer];
	if (m3cb == nil) {
		[setsSnap release];
		[waitsSnap release];
		return;
	}

	for (NamiMetal4PendingEvent *pw in waitsSnap) {
		[m3cb encodeWaitForEvent:pw->_event value:pw->_value];
	}
	for (NSUInteger i = 0; i < count; i++) {
		id<MTL4CommandBuffer> cb4 = commandBuffers[i];
		if ([cb4 isKindOfClass:[NamiMetal4CommandBuffer class]]) {
			[(NamiMetal4CommandBuffer *)cb4 namiReplayOnMetal3CommandBuffer:m3cb queueResidencySets:setsSnap];
		}
	}

	id fbDispatch = hm4_extract_feedback_dispatch(options);
	NSArray *handlers = (fbDispatch == nil) ? hm4_extract_feedback_handlers(options) : nil;
	if (fbDispatch != nil || (handlers != nil && [handlers count] > 0)) {
		dispatch_queue_t fq = _feedbackQueue;
		dispatch_retain(fq);
		SEL execSel = NSSelectorFromString(@"executeBlocksWithCommitFeedback:");
		[m3cb addCompletedHandler:^(id<MTLCommandBuffer> completed) {
			CFTimeInterval st = [completed GPUStartTime];
			CFTimeInterval et = [completed GPUEndTime];
			NSError *err = [completed error];
			NamiMetal4CommitFeedback *fb = [[NamiMetal4CommitFeedback alloc] initWithError:err startTime:st endTime:et];
			dispatch_async(fq, ^{
				if (fbDispatch != nil && execSel != NULL && [fbDispatch respondsToSelector:execSel]) {
					((void (*)(id, SEL, id))objc_msgSend)(fbDispatch, execSel, fb);
				}
				for (MTL4CommitFeedbackHandler h in handlers) {
					h(fb);
				}
				[fb release];
				[fbDispatch release];
				[handlers release];
				dispatch_release(fq);
			});
		}];
	} else {
		[handlers release];
	}

	[m3cb commit];
	[setsSnap release];
	[waitsSnap release];
}

- (void)commit:(const id<MTL4CommandBuffer> *)commandBuffers count:(NSUInteger)count options:(MTL4CommitOptions *)options
{
	[self namiCommit:commandBuffers count:count options:options];
}

- (void)commit:(const id<MTL4CommandBuffer> *)commandBuffers count:(NSUInteger)count
{
	[self namiCommit:commandBuffers count:count options:nil];
}

- (void)signalEvent:(id<MTLEvent>)event value:(uint64_t)value
{
	if (event == nil) return;
	id<MTLCommandBuffer> m3cb = [_m3Queue commandBuffer];
	if (m3cb == nil) return;
	os_unfair_lock_lock(&_lock);
	NSArray *waitsSnap = [_pendingWaits copy];
	[_pendingWaits removeAllObjects];
	os_unfair_lock_unlock(&_lock);
	for (NamiMetal4PendingEvent *pw in waitsSnap) {
		[m3cb encodeWaitForEvent:pw->_event value:pw->_value];
	}
	[waitsSnap release];
	[m3cb encodeSignalEvent:event value:value];
	[m3cb commit];
}

- (void)waitForEvent:(id<MTLEvent>)event value:(uint64_t)value
{
	if (event == nil) return;
	NamiMetal4PendingEvent *pw = [[NamiMetal4PendingEvent alloc] init];
	pw->_event = [(id)event retain];
	pw->_value = value;
	os_unfair_lock_lock(&_lock);
	[_pendingWaits addObject:pw];
	os_unfair_lock_unlock(&_lock);
	[pw release];
}

- (void)signalDrawable:(id<MTLDrawable>)drawable
{
	/* Rendering on _m3Queue executes in strict FIFO order; flush a lightweight barrier CB so prior work completes cleanly. */
	if (drawable == nil) return;
	id<MTLCommandBuffer> m3cb = [_m3Queue commandBuffer];
	if (m3cb != nil) [m3cb commit];
}

- (void)waitForDrawable:(id<MTLDrawable>)drawable
{
	(void)drawable;
}

- (void)addResidencySet:(id<MTLResidencySet>)residencySet
{
	if (residencySet == nil) return;
	os_unfair_lock_lock(&_lock);
	if ([_residencySets indexOfObjectIdenticalTo:residencySet] == NSNotFound) {
		[_residencySets addObject:residencySet];
	}
	os_unfair_lock_unlock(&_lock);
	if ([_m3Queue isKindOfClass:[NamiMetalCommandQueue class]]) {
		[(NamiMetalCommandQueue *)_m3Queue addResidencySet:residencySet];
	}
}

- (void)addResidencySets:(const id<MTLResidencySet> *)residencySets count:(NSUInteger)count
{
	if (residencySets == NULL) return;
	for (NSUInteger i = 0; i < count; i++) {
		[self addResidencySet:residencySets[i]];
	}
}

- (void)removeResidencySet:(id<MTLResidencySet>)residencySet
{
	if (residencySet == nil) return;
	os_unfair_lock_lock(&_lock);
	[_residencySets removeObjectIdenticalTo:residencySet];
	os_unfair_lock_unlock(&_lock);
	if ([_m3Queue isKindOfClass:[NamiMetalCommandQueue class]]) {
		[(NamiMetalCommandQueue *)_m3Queue removeResidencySet:residencySet];
	}
}

- (void)removeResidencySets:(const id<MTLResidencySet> *)residencySets count:(NSUInteger)count
{
	if (residencySets == NULL) return;
	for (NSUInteger i = 0; i < count; i++) {
		[self removeResidencySet:residencySets[i]];
	}
}

- (void)updateTextureMappings:(id<MTLTexture>)texture heap:(id<MTLHeap>)heap
		   operations:(const MTL4UpdateSparseTextureMappingOperation *)operations count:(NSUInteger)count
{
	(void)texture; (void)heap; (void)operations; (void)count;
}

- (void)copyTextureMappingsFromTexture:(id<MTLTexture>)sourceTexture toTexture:(id<MTLTexture>)destinationTexture
			    operations:(const MTL4CopySparseTextureMappingOperation *)operations count:(NSUInteger)count
{
	(void)sourceTexture; (void)destinationTexture; (void)operations; (void)count;
}

- (void)updateBufferMappings:(id<MTLBuffer>)buffer heap:(id<MTLHeap>)heap
		  operations:(const MTL4UpdateSparseBufferMappingOperation *)operations count:(NSUInteger)count
{
	(void)buffer; (void)heap; (void)operations; (void)count;
}

- (void)copyBufferMappingsFromBuffer:(id<MTLBuffer>)sourceBuffer toBuffer:(id<MTLBuffer>)destinationBuffer
			  operations:(const MTL4CopySparseBufferMappingOperation *)operations count:(NSUInteger)count
{
	(void)sourceBuffer; (void)destinationBuffer; (void)operations; (void)count;
}

@end

/* --- NamiMetal4BinaryFunction, NamiMetal4CompilerTask & NamiMetal4Compiler ----------------------------------- */

@interface NamiMetal4BinaryFunction : NSObject <MTL4BinaryFunction> {
	NSString *_name;
	MTLFunctionType _functionType;
	id<MTLFunction> _function;
}
- (instancetype)initWithFunction:(id<MTLFunction>)function name:(NSString *)name;
- (id<MTLFunction>)namiFunction;
@end

@implementation NamiMetal4BinaryFunction

+ (void)load
{
	Protocol *proto = objc_getProtocol("MTL4BinaryFunction");
	if (proto != nil) hm_adopt(self, proto, "MTL4BinaryFunction");
}

- (instancetype)initWithFunction:(id<MTLFunction>)function name:(NSString *)name
{
	self = [super init];
	if (self == nil) return nil;
	_function = [(id)function retain];
	_name = [(name ?: [function name]) copy];
	_functionType = function != nil ? [function functionType] : (MTLFunctionType)0;
	return self;
}

- (void)dealloc
{
	[_name release];
	[_function release];
	[super dealloc];
}

- (NSString *)name { return _name; }
- (MTLFunctionType)functionType { return _functionType; }
- (id<MTLFunction>)namiFunction { return _function; }

@end

@interface NamiMetal4CompilerTask : NSObject <MTL4CompilerTask> {
	id<MTL4Compiler> _compiler;
	MTL4CompilerTaskStatus _status;
	NSCondition *_cond;
}
- (instancetype)initWithCompiler:(id<MTL4Compiler>)compiler;
- (void)namiSetStatus:(MTL4CompilerTaskStatus)status;
@end

@implementation NamiMetal4CompilerTask

+ (void)load
{
	Protocol *proto = objc_getProtocol("MTL4CompilerTask");
	if (proto != nil) hm_adopt(self, proto, "MTL4CompilerTask");
}

- (instancetype)initWithCompiler:(id<MTL4Compiler>)compiler
{
	self = [super init];
	if (self == nil) return nil;
	_compiler = [(id)compiler retain];
	_status = MTL4CompilerTaskStatusScheduled;
	_cond = [[NSCondition alloc] init];
	return self;
}

- (void)dealloc
{
	[_cond release];
	[_compiler release];
	[super dealloc];
}

- (id<MTL4Compiler>)compiler { return _compiler; }

- (MTL4CompilerTaskStatus)status
{
	[_cond lock];
	MTL4CompilerTaskStatus s = _status;
	[_cond unlock];
	return s;
}

- (void)namiSetStatus:(MTL4CompilerTaskStatus)status
{
	[_cond lock];
	_status = status;
	if (status == MTL4CompilerTaskStatusFinished) [_cond broadcast];
	[_cond unlock];
}

- (void)waitUntilCompleted
{
	[_cond lock];
	while (_status != MTL4CompilerTaskStatusFinished) {
		[_cond wait];
	}
	[_cond unlock];
}

@end

@interface NamiMetal4Compiler : NSObject <MTL4Compiler> {
	NamiMetalDevice *_device;
	NSString *_label;
	id<MTL4PipelineDataSetSerializer> _serializer;
	dispatch_queue_t _asyncQueue;
}
- (instancetype)initWithDevice:(NamiMetalDevice *)device descriptor:(MTL4CompilerDescriptor *)descriptor;
@end

@implementation NamiMetal4Compiler

+ (void)load
{
	Protocol *proto = objc_getProtocol("MTL4Compiler");
	if (proto != nil) hm_adopt(self, proto, "MTL4Compiler");
}

- (instancetype)initWithDevice:(NamiMetalDevice *)device descriptor:(MTL4CompilerDescriptor *)descriptor
{
	self = [super init];
	if (self == nil) return nil;
	_device = [device retain];
	_label = descriptor != nil ? [[descriptor label] copy] : nil;
	_serializer = descriptor != nil ? [[descriptor pipelineDataSetSerializer] retain] : nil;
	_asyncQueue = dispatch_queue_create("nami.metal4.compiler",
					    dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_CONCURRENT, QOS_CLASS_USER_INITIATED, 0));
	return self;
}

- (void)dealloc
{
	if (_asyncQueue != NULL) dispatch_release(_asyncQueue);
	[_serializer release];
	[_label release];
	[_device release];
	[super dealloc];
}

- (id<MTLDevice>)device { return (id<MTLDevice>)_device; }
- (NSString *)label { return _label; }
- (id<MTL4PipelineDataSetSerializer>)pipelineDataSetSerializer { return _serializer; }

/* Returns a +1 retained id<MTLFunction> from any MTL4FunctionDescriptor subclass. */
- (id<MTLFunction>)namiResolveFunctionDescriptor:(MTL4FunctionDescriptor *)desc error:(NSError **)error
{
	if (desc == nil) return nil;
	Class libFnCls = NSClassFromString(@"MTL4LibraryFunctionDescriptor");
	Class specFnCls = NSClassFromString(@"MTL4SpecializedFunctionDescriptor");
	Class stitchFnCls = NSClassFromString(@"MTL4StitchedFunctionDescriptor");

	if (libFnCls != Nil && [desc isKindOfClass:libFnCls]) {
		MTL4LibraryFunctionDescriptor *ld = (MTL4LibraryFunctionDescriptor *)desc;
		id<MTLLibrary> lib = [ld library];
		NSString *name = [ld name];
		if (lib == nil || name == nil) {
			if (error != NULL) *error = hm4_error(@"MTL4CompilerErrorDomain", 1, @"MTL4LibraryFunctionDescriptor missing library or name");
			return nil;
		}
		id<MTLFunction> fn = [lib newFunctionWithName:name];
		if (fn == nil && error != NULL) {
			*error = hm4_error(@"MTL4CompilerErrorDomain", 2, [NSString stringWithFormat:@"function '%@' not found in library", name]);
		}
		return fn;
	}
	if (specFnCls != Nil && [desc isKindOfClass:specFnCls]) {
		MTL4SpecializedFunctionDescriptor *sd = (MTL4SpecializedFunctionDescriptor *)desc;
		MTL4FunctionDescriptor *base = [sd functionDescriptor];
		if (libFnCls != Nil && [base isKindOfClass:libFnCls]) {
			MTL4LibraryFunctionDescriptor *ld = (MTL4LibraryFunctionDescriptor *)base;
			id<MTLLibrary> lib = [ld library];
			NSString *name = [ld name];
			MTLFunctionConstantValues *cv = [sd constantValues];
			if (lib == nil || name == nil) {
				if (error != NULL) *error = hm4_error(@"MTL4CompilerErrorDomain", 1, @"specialized descriptor missing base library/name");
				return nil;
			}
			if (cv != nil) {
				return [lib newFunctionWithName:name constantValues:cv error:error];
			}
			return [lib newFunctionWithName:name];
		}
		return [self namiResolveFunctionDescriptor:base error:error];
	}
	if (stitchFnCls != Nil && [desc isKindOfClass:stitchFnCls]) {
		MTL4StitchedFunctionDescriptor *st = (MTL4StitchedFunctionDescriptor *)desc;
		MTLFunctionStitchingGraph *graph = [st functionGraph];
		if (graph == nil) {
			if (error != NULL) *error = hm4_error(@"MTL4CompilerErrorDomain", 1, @"MTL4StitchedFunctionDescriptor missing functionGraph");
			return nil;
		}
		NSMutableArray *fns = [[NSMutableArray alloc] init];
		for (MTL4FunctionDescriptor *fd in [st functionDescriptors]) {
			id<MTLFunction> f = [self namiResolveFunctionDescriptor:fd error:error];
			if (f == nil) {
				[fns release];
				return nil;
			}
			[fns addObject:f];
			[f release];
		}
		MTLStitchedLibraryDescriptor *sld = [[MTLStitchedLibraryDescriptor alloc] init];
		[sld setFunctionGraphs:@[ graph ]];
		[sld setFunctions:fns];
		id<MTLLibrary> lib = [_device newLibraryWithStitchedDescriptor:sld error:error];
		[sld release];
		[fns release];
		if (lib == nil) return nil;
		NSString *gName = [graph functionName];
		id<MTLFunction> fn = gName != nil ? [lib newFunctionWithName:gName] : nil;
		[lib release];
		return fn;
	}
	if (error != NULL) *error = hm4_error(@"MTL4CompilerErrorDomain", 3, @"unsupported MTL4FunctionDescriptor subclass");
	return nil;
}

- (MTLLinkedFunctions *)namiBuildLinkedFunctions:(MTL4StaticLinkingDescriptor *)staticLink
				     dynamicLink:(MTL4PipelineStageDynamicLinkingDescriptor *)dynLink
					   error:(NSError **)error
{
	NSMutableArray *pubFns = nil;
	NSMutableArray *privFns = nil;
	NSMutableArray *binFns = nil;

	if (staticLink != nil) {
		for (MTL4FunctionDescriptor *fd in [staticLink functionDescriptors]) {
			id<MTLFunction> f = [self namiResolveFunctionDescriptor:fd error:error];
			if (f == nil) { [pubFns release]; [privFns release]; [binFns release]; return nil; }
			if (pubFns == nil) pubFns = [[NSMutableArray alloc] init];
			[pubFns addObject:f];
			[f release];
		}
		for (MTL4FunctionDescriptor *fd in [staticLink privateFunctionDescriptors]) {
			id<MTLFunction> f = [self namiResolveFunctionDescriptor:fd error:error];
			if (f == nil) { [pubFns release]; [privFns release]; [binFns release]; return nil; }
			if (privFns == nil) privFns = [[NSMutableArray alloc] init];
			[privFns addObject:f];
			[f release];
		}
	}
	if (dynLink != nil) {
		for (id<MTL4BinaryFunction> bf in [dynLink binaryLinkedFunctions]) {
			if ([bf isKindOfClass:[NamiMetal4BinaryFunction class]]) {
				id<MTLFunction> f = [(NamiMetal4BinaryFunction *)bf namiFunction];
				if (f != nil) {
					if (binFns == nil) binFns = [[NSMutableArray alloc] init];
					[binFns addObject:f];
				}
			}
		}
	}
	if (pubFns == nil && privFns == nil && binFns == nil) return nil;
	MTLLinkedFunctions *lf = [[MTLLinkedFunctions alloc] init];
	if (pubFns != nil) [lf setFunctions:pubFns];
	if (privFns != nil) [lf setPrivateFunctions:privFns];
	if (binFns != nil) [lf setBinaryFunctions:binFns];
	[pubFns release];
	[privFns release];
	[binFns release];
	return [lf autorelease];
}

- (id<MTLLibrary>)newLibraryWithDescriptor:(MTL4LibraryDescriptor *)descriptor error:(NSError **)error
{
	if (descriptor == nil || [descriptor source] == nil) {
		if (error != NULL) *error = hm4_error(@"MTL4CompilerErrorDomain", 1, @"MTL4LibraryDescriptor missing source");
		return nil;
	}
	return [_device newLibraryWithSource:[descriptor source] options:[descriptor options] error:error];
}

- (id<MTLDynamicLibrary>)newDynamicLibrary:(id<MTLLibrary>)library error:(NSError **)error
{
	return [_device newDynamicLibrary:library error:error];
}

- (id<MTLDynamicLibrary>)newDynamicLibraryWithURL:(NSURL *)url error:(NSError **)error
{
	return [_device newDynamicLibraryWithURL:url error:error];
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor *)descriptor
					    dynamicLinkingDescriptor:(MTL4PipelineStageDynamicLinkingDescriptor *)dynamicLinkingDescriptor
						 compilerTaskOptions:(MTL4CompilerTaskOptions *)compilerTaskOptions
							       error:(NSError **)error
{
	(void)compilerTaskOptions;
	if (descriptor == nil) {
		if (error != NULL) *error = hm4_error(@"MTL4CompilerErrorDomain", 1, @"MTL4ComputePipelineDescriptor must not be nil");
		return nil;
	}
	id<MTLFunction> fn = [self namiResolveFunctionDescriptor:[descriptor computeFunctionDescriptor] error:error];
	if (fn == nil) return nil;

	MTLComputePipelineDescriptor *m3 = [[MTLComputePipelineDescriptor alloc] init];
	[m3 setComputeFunction:fn];
	[fn release];
	if ([descriptor label] != nil) [m3 setLabel:[descriptor label]];
	[m3 setThreadGroupSizeIsMultipleOfThreadExecutionWidth:[descriptor threadGroupSizeIsMultipleOfThreadExecutionWidth]];
	if ([descriptor maxTotalThreadsPerThreadgroup] > 0) {
		[m3 setMaxTotalThreadsPerThreadgroup:[descriptor maxTotalThreadsPerThreadgroup]];
	}
	if ([descriptor respondsToSelector:@selector(staticLinkingDescriptor)]) {
		NSError *linkErr = nil;
		MTLLinkedFunctions *lf = [self namiBuildLinkedFunctions:[descriptor staticLinkingDescriptor]
							    dynamicLink:dynamicLinkingDescriptor
								  error:&linkErr];
		if (linkErr != nil) {
			if (error != NULL) *error = linkErr;
			[m3 release];
			return nil;
		}
		if (lf != nil) [m3 setLinkedFunctions:lf];
	}
	if (dynamicLinkingDescriptor != nil && [[dynamicLinkingDescriptor preloadedLibraries] count] > 0) {
		[m3 setPreloadedLibraries:[dynamicLinkingDescriptor preloadedLibraries]];
	}
	id<MTLComputePipelineState> pso = [_device newComputePipelineStateWithDescriptor:m3 options:MTLPipelineOptionNone reflection:NULL error:error];
	[m3 release];
	return pso;
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor *)descriptor
						 compilerTaskOptions:(MTL4CompilerTaskOptions *)compilerTaskOptions
							       error:(NSError **)error
{
	return [self newComputePipelineStateWithDescriptor:descriptor dynamicLinkingDescriptor:nil compilerTaskOptions:compilerTaskOptions error:error];
}

- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTL4PipelineDescriptor *)descriptor
					  dynamicLinkingDescriptor:(MTL4RenderPipelineDynamicLinkingDescriptor *)dynamicLinkingDescriptor
					       compilerTaskOptions:(MTL4CompilerTaskOptions *)compilerTaskOptions
							     error:(NSError **)error
{
	(void)compilerTaskOptions;
	Class rpCls = NSClassFromString(@"MTL4RenderPipelineDescriptor");
	if (descriptor == nil || (rpCls != Nil && ![descriptor isKindOfClass:rpCls])) {
		if (error != NULL) {
			*error = hm4_error(@"MTL4CompilerErrorDomain", 4,
					   @"only MTL4RenderPipelineDescriptor is supported on Adreno 620 (tile/mesh pipelines unsupported)");
		}
		return nil;
	}
	MTL4RenderPipelineDescriptor *rp4 = (MTL4RenderPipelineDescriptor *)descriptor;
	id<MTLFunction> vs = [self namiResolveFunctionDescriptor:[rp4 vertexFunctionDescriptor] error:error];
	if (vs == nil) return nil;
	id<MTLFunction> fs = nil;
	if ([rp4 fragmentFunctionDescriptor] != nil) {
		fs = [self namiResolveFunctionDescriptor:[rp4 fragmentFunctionDescriptor] error:error];
		if (fs == nil) {
			[vs release];
			return nil;
		}
	}

	MTLRenderPipelineDescriptor *m3 = [[MTLRenderPipelineDescriptor alloc] init];
	if ([rp4 label] != nil) [m3 setLabel:[rp4 label]];
	[m3 setVertexFunction:vs];
	[m3 setFragmentFunction:fs];
	[vs release];
	[fs release];
	if ([rp4 vertexDescriptor] != nil) [m3 setVertexDescriptor:[rp4 vertexDescriptor]];
	if ([rp4 rasterSampleCount] > 0) [m3 setRasterSampleCount:[rp4 rasterSampleCount]];
	[m3 setAlphaToCoverageEnabled:([rp4 alphaToCoverageState] == MTL4AlphaToCoverageStateEnabled)];
	[m3 setAlphaToOneEnabled:([rp4 alphaToOneState] == MTL4AlphaToOneStateEnabled)];
	[m3 setRasterizationEnabled:[rp4 isRasterizationEnabled]];
	if ([rp4 maxVertexAmplificationCount] > 0) [m3 setMaxVertexAmplificationCount:[rp4 maxVertexAmplificationCount]];
	[m3 setInputPrimitiveTopology:[rp4 inputPrimitiveTopology]];

	for (NSUInteger i = 0; i < 8; i++) {
		MTL4RenderPipelineColorAttachmentDescriptor *src = [[rp4 colorAttachments] objectAtIndexedSubscript:i];
		if (src == nil || [src pixelFormat] == MTLPixelFormatInvalid) continue;
		MTLRenderPipelineColorAttachmentDescriptor *dst = [[m3 colorAttachments] objectAtIndexedSubscript:i];
		[dst setPixelFormat:[src pixelFormat]];
		[dst setBlendingEnabled:([src blendingState] == MTL4BlendStateEnabled)];
		[dst setSourceRGBBlendFactor:[src sourceRGBBlendFactor]];
		[dst setDestinationRGBBlendFactor:[src destinationRGBBlendFactor]];
		[dst setRgbBlendOperation:[src rgbBlendOperation]];
		[dst setSourceAlphaBlendFactor:[src sourceAlphaBlendFactor]];
		[dst setDestinationAlphaBlendFactor:[src destinationAlphaBlendFactor]];
		[dst setAlphaBlendOperation:[src alphaBlendOperation]];
		[dst setWriteMask:[src writeMask]];
	}

	NSError *linkErr = nil;
	MTLLinkedFunctions *vsLink = [self namiBuildLinkedFunctions:[rp4 vertexStaticLinkingDescriptor]
							dynamicLink:(dynamicLinkingDescriptor != nil ? [dynamicLinkingDescriptor vertexLinkingDescriptor] : nil)
							      error:&linkErr];
	if (linkErr != nil) {
		if (error != NULL) *error = linkErr;
		[m3 release];
		return nil;
	}
	if (vsLink != nil) [m3 setVertexLinkedFunctions:vsLink];

	MTLLinkedFunctions *fsLink = [self namiBuildLinkedFunctions:[rp4 fragmentStaticLinkingDescriptor]
							dynamicLink:(dynamicLinkingDescriptor != nil ? [dynamicLinkingDescriptor fragmentLinkingDescriptor] : nil)
							      error:&linkErr];
	if (linkErr != nil) {
		if (error != NULL) *error = linkErr;
		[m3 release];
		return nil;
	}
	if (fsLink != nil) [m3 setFragmentLinkedFunctions:fsLink];

	id<MTLRenderPipelineState> pso = [_device newRenderPipelineStateWithDescriptor:m3 error:error];
	[m3 release];
	return pso;
}

- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTL4PipelineDescriptor *)descriptor
					       compilerTaskOptions:(MTL4CompilerTaskOptions *)compilerTaskOptions
							     error:(NSError **)error
{
	return [self newRenderPipelineStateWithDescriptor:descriptor dynamicLinkingDescriptor:nil compilerTaskOptions:compilerTaskOptions error:error];
}

- (id<MTLRenderPipelineState>)newRenderPipelineStateBySpecializationWithDescriptor:(MTL4PipelineDescriptor *)descriptor
									  pipeline:(id<MTLRenderPipelineState>)pipeline
									     error:(NSError **)error
{
	(void)pipeline;
	return [self newRenderPipelineStateWithDescriptor:descriptor compilerTaskOptions:nil error:error];
}

- (id<MTL4BinaryFunction>)newBinaryFunctionWithDescriptor:(MTL4BinaryFunctionDescriptor *)descriptor
				      compilerTaskOptions:(MTL4CompilerTaskOptions *)compilerTaskOptions
						    error:(NSError **)error
{
	(void)compilerTaskOptions;
	if (descriptor == nil) {
		if (error != NULL) *error = hm4_error(@"MTL4CompilerErrorDomain", 1, @"MTL4BinaryFunctionDescriptor must not be nil");
		return nil;
	}
	id<MTLFunction> fn = [self namiResolveFunctionDescriptor:[descriptor functionDescriptor] error:error];
	if (fn == nil) return nil;
	NamiMetal4BinaryFunction *bf = [[NamiMetal4BinaryFunction alloc] initWithFunction:fn name:[descriptor name]];
	[fn release];
	return bf;
}

- (id<MTL4MachineLearningPipelineState>)newMachineLearningPipelineStateWithDescriptor:(MTL4MachineLearningPipelineDescriptor *)descriptor
										error:(NSError **)error
{
	(void)descriptor;
	if (error != NULL) {
		*error = hm4_error(@"MTL4CompilerErrorDomain", 5, @"MTL4MachineLearningPipelineState is not supported on Adreno 620");
	}
	return nil;
}

/* Asynchronous MTL4Compiler methods returning NamiMetal4CompilerTask */
- (id<MTL4CompilerTask>)newLibraryWithDescriptor:(MTL4LibraryDescriptor *)descriptor
			       completionHandler:(MTLNewLibraryCompletionHandler)completionHandler
{
	NamiMetal4CompilerTask *task = [[NamiMetal4CompilerTask alloc] initWithCompiler:self];
	MTL4LibraryDescriptor *descCopy = [descriptor copy];
	MTLNewLibraryCompletionHandler cb = [completionHandler copy];
	[self retain];
	[task retain];
	dispatch_async(_asyncQueue, ^{
		[task namiSetStatus:MTL4CompilerTaskStatusCompiling];
		NSError *err = nil;
		id<MTLLibrary> lib = [self newLibraryWithDescriptor:descCopy error:&err];
		[task namiSetStatus:MTL4CompilerTaskStatusFinished];
		if (cb != nil) cb(lib, err);
		[lib release];
		[cb release];
		[descCopy release];
		[task release];
		[self release];
	});
	return [task autorelease];
}

- (id<MTL4CompilerTask>)newDynamicLibrary:(id<MTLLibrary>)library
			completionHandler:(MTLNewDynamicLibraryCompletionHandler)completionHandler
{
	NamiMetal4CompilerTask *task = [[NamiMetal4CompilerTask alloc] initWithCompiler:self];
	id<MTLLibrary> libRef = [(id)library retain];
	MTLNewDynamicLibraryCompletionHandler cb = [completionHandler copy];
	[self retain];
	[task retain];
	dispatch_async(_asyncQueue, ^{
		[task namiSetStatus:MTL4CompilerTaskStatusCompiling];
		NSError *err = nil;
		id<MTLDynamicLibrary> dl = [self newDynamicLibrary:libRef error:&err];
		[task namiSetStatus:MTL4CompilerTaskStatusFinished];
		if (cb != nil) cb(dl, err);
		[dl release];
		[cb release];
		[libRef release];
		[task release];
		[self release];
	});
	return [task autorelease];
}

- (id<MTL4CompilerTask>)newDynamicLibraryWithURL:(NSURL *)url
			       completionHandler:(MTLNewDynamicLibraryCompletionHandler)completionHandler
{
	NamiMetal4CompilerTask *task = [[NamiMetal4CompilerTask alloc] initWithCompiler:self];
	NSURL *urlCopy = [url copy];
	MTLNewDynamicLibraryCompletionHandler cb = [completionHandler copy];
	[self retain];
	[task retain];
	dispatch_async(_asyncQueue, ^{
		[task namiSetStatus:MTL4CompilerTaskStatusCompiling];
		NSError *err = nil;
		id<MTLDynamicLibrary> dl = [self newDynamicLibraryWithURL:urlCopy error:&err];
		[task namiSetStatus:MTL4CompilerTaskStatusFinished];
		if (cb != nil) cb(dl, err);
		[dl release];
		[cb release];
		[urlCopy release];
		[task release];
		[self release];
	});
	return [task autorelease];
}

- (id<MTL4CompilerTask>)newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor *)descriptor
				     dynamicLinkingDescriptor:(MTL4PipelineStageDynamicLinkingDescriptor *)dynamicLinkingDescriptor
					  compilerTaskOptions:(MTL4CompilerTaskOptions *)compilerTaskOptions
					    completionHandler:(MTLNewComputePipelineStateCompletionHandler)completionHandler
{
	NamiMetal4CompilerTask *task = [[NamiMetal4CompilerTask alloc] initWithCompiler:self];
	MTL4ComputePipelineDescriptor *descCopy = [descriptor copy];
	MTL4PipelineStageDynamicLinkingDescriptor *dynCopy = [dynamicLinkingDescriptor copy];
	MTL4CompilerTaskOptions *optCopy = [compilerTaskOptions copy];
	MTLNewComputePipelineStateCompletionHandler cb = [completionHandler copy];
	[self retain];
	[task retain];
	dispatch_async(_asyncQueue, ^{
		[task namiSetStatus:MTL4CompilerTaskStatusCompiling];
		NSError *err = nil;
		id<MTLComputePipelineState> pso = [self newComputePipelineStateWithDescriptor:descCopy
								     dynamicLinkingDescriptor:dynCopy
									  compilerTaskOptions:optCopy
											error:&err];
		[task namiSetStatus:MTL4CompilerTaskStatusFinished];
		if (cb != nil) cb(pso, err);
		[pso release];
		[cb release];
		[optCopy release];
		[dynCopy release];
		[descCopy release];
		[task release];
		[self release];
	});
	return [task autorelease];
}

- (id<MTL4CompilerTask>)newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor *)descriptor
					  compilerTaskOptions:(MTL4CompilerTaskOptions *)compilerTaskOptions
					    completionHandler:(MTLNewComputePipelineStateCompletionHandler)completionHandler
{
	return [self newComputePipelineStateWithDescriptor:descriptor dynamicLinkingDescriptor:nil
				       compilerTaskOptions:compilerTaskOptions completionHandler:completionHandler];
}

- (id<MTL4CompilerTask>)newRenderPipelineStateWithDescriptor:(MTL4PipelineDescriptor *)descriptor
				    dynamicLinkingDescriptor:(MTL4RenderPipelineDynamicLinkingDescriptor *)dynamicLinkingDescriptor
					 compilerTaskOptions:(MTL4CompilerTaskOptions *)compilerTaskOptions
					   completionHandler:(MTLNewRenderPipelineStateCompletionHandler)completionHandler
{
	NamiMetal4CompilerTask *task = [[NamiMetal4CompilerTask alloc] initWithCompiler:self];
	MTL4PipelineDescriptor *descCopy = [descriptor copy];
	MTL4RenderPipelineDynamicLinkingDescriptor *dynCopy = [dynamicLinkingDescriptor copy];
	MTL4CompilerTaskOptions *optCopy = [compilerTaskOptions copy];
	MTLNewRenderPipelineStateCompletionHandler cb = [completionHandler copy];
	[self retain];
	[task retain];
	dispatch_async(_asyncQueue, ^{
		[task namiSetStatus:MTL4CompilerTaskStatusCompiling];
		NSError *err = nil;
		id<MTLRenderPipelineState> pso = [self newRenderPipelineStateWithDescriptor:descCopy
								   dynamicLinkingDescriptor:dynCopy
									compilerTaskOptions:optCopy
										      error:&err];
		[task namiSetStatus:MTL4CompilerTaskStatusFinished];
		if (cb != nil) cb(pso, err);
		[pso release];
		[cb release];
		[optCopy release];
		[dynCopy release];
		[descCopy release];
		[task release];
		[self release];
	});
	return [task autorelease];
}

- (id<MTL4CompilerTask>)newRenderPipelineStateWithDescriptor:(MTL4PipelineDescriptor *)descriptor
					 compilerTaskOptions:(MTL4CompilerTaskOptions *)compilerTaskOptions
					   completionHandler:(MTLNewRenderPipelineStateCompletionHandler)completionHandler
{
	return [self newRenderPipelineStateWithDescriptor:descriptor dynamicLinkingDescriptor:nil
				      compilerTaskOptions:compilerTaskOptions completionHandler:completionHandler];
}

- (id<MTL4CompilerTask>)newRenderPipelineStateBySpecializationWithDescriptor:(MTL4PipelineDescriptor *)descriptor
								    pipeline:(id<MTLRenderPipelineState>)pipeline
							   completionHandler:(MTLNewRenderPipelineStateCompletionHandler)completionHandler
{
	(void)pipeline;
	return [self newRenderPipelineStateWithDescriptor:descriptor compilerTaskOptions:nil completionHandler:completionHandler];
}

- (id<MTL4CompilerTask>)newBinaryFunctionWithDescriptor:(MTL4BinaryFunctionDescriptor *)descriptor
				    compilerTaskOptions:(MTL4CompilerTaskOptions *)compilerTaskOptions
				      completionHandler:(MTL4NewBinaryFunctionCompletionHandler)completionHandler
{
	NamiMetal4CompilerTask *task = [[NamiMetal4CompilerTask alloc] initWithCompiler:self];
	MTL4BinaryFunctionDescriptor *descCopy = [descriptor copy];
	MTL4CompilerTaskOptions *optCopy = [compilerTaskOptions copy];
	MTL4NewBinaryFunctionCompletionHandler cb = [completionHandler copy];
	[self retain];
	[task retain];
	dispatch_async(_asyncQueue, ^{
		[task namiSetStatus:MTL4CompilerTaskStatusCompiling];
		NSError *err = nil;
		id<MTL4BinaryFunction> bf = [self newBinaryFunctionWithDescriptor:descCopy compilerTaskOptions:optCopy error:&err];
		[task namiSetStatus:MTL4CompilerTaskStatusFinished];
		if (cb != nil) cb(bf, err);
		[bf release];
		[cb release];
		[optCopy release];
		[descCopy release];
		[task release];
		[self release];
	});
	return [task autorelease];
}

- (id<MTL4CompilerTask>)newMachineLearningPipelineStateWithDescriptor:(MTL4MachineLearningPipelineDescriptor *)descriptor
						    completionHandler:(MTL4NewMachineLearningPipelineStateCompletionHandler)completionHandler
{
	NamiMetal4CompilerTask *task = [[NamiMetal4CompilerTask alloc] initWithCompiler:self];
	MTL4NewMachineLearningPipelineStateCompletionHandler cb = [completionHandler copy];
	[task namiSetStatus:MTL4CompilerTaskStatusFinished];
	if (cb != nil) {
		NSError *err = hm4_error(@"MTL4CompilerErrorDomain", 5, @"MTL4MachineLearningPipelineState is not supported on Adreno 620");
		cb(nil, err);
	}
	[cb release];
	return [task autorelease];
}

@end

/* --- NamiMetalBuffer (NamiMetal4) & NamiMetalDevice (NamiMetal4) --------------------------------------------- */

@interface NamiMetalBuffer (NamiMetal4)
- (id<MTLTensor>)newTensorWithDescriptor:(MTLTensorDescriptor *)descriptor offset:(NSUInteger)offset error:(NSError **)error;
@end

@implementation NamiMetalBuffer (NamiMetal4)

- (id<MTLTensor>)newTensorWithDescriptor:(MTLTensorDescriptor *)descriptor offset:(NSUInteger)offset error:(NSError **)error
{
	hm4_install_hooks();
	return [[NamiMetalTensor alloc] initWithDevice:(NamiMetalDevice *)[self device] descriptor:descriptor
						buffer:(id<MTLBuffer>)self offset:offset auxiliaryPlanes:nil error:error];
}

@end

@interface NamiMetalDevice (NamiMetal4)
- (id<MTL4CommandQueue>)newMTL4CommandQueue;
- (id<MTL4CommandQueue>)newMTL4CommandQueueWithDescriptor:(MTL4CommandQueueDescriptor *)descriptor error:(NSError **)error;
- (id<MTL4CommandAllocator>)newCommandAllocator;
- (id<MTL4CommandAllocator>)newCommandAllocatorWithDescriptor:(MTL4CommandAllocatorDescriptor *)descriptor error:(NSError **)error;
- (id<MTL4CommandBuffer>)newCommandBuffer;
- (id<MTL4ArgumentTable>)newArgumentTableWithDescriptor:(MTL4ArgumentTableDescriptor *)descriptor error:(NSError **)error;
- (id<MTL4Compiler>)newCompilerWithDescriptor:(MTL4CompilerDescriptor *)descriptor error:(NSError **)error;
- (MTLSizeAndAlign)tensorSizeAndAlignWithDescriptor:(MTLTensorDescriptor *)descriptor;
- (id<MTLTensor>)newTensorWithDescriptor:(MTLTensorDescriptor *)descriptor error:(NSError **)error;
- (id<MTLTensor>)newTensorWithDescriptor:(MTLTensorDescriptor *)descriptor
			     attachments:(MTLTensorBufferAttachments *)attachments
				   error:(NSError **)error;
- (id<MTL4CounterHeap>)newCounterHeapWithDescriptor:(MTL4CounterHeapDescriptor *)descriptor error:(NSError **)error;
- (NSUInteger)sizeOfCounterHeapEntry:(MTL4CounterHeapType)type;
- (uint64_t)queryTimestampFrequency;
@end

@implementation NamiMetalDevice (NamiMetal4)

- (id<MTL4CommandQueue>)newMTL4CommandQueue
{
	return [self newMTL4CommandQueueWithDescriptor:nil error:NULL];
}

- (id<MTL4CommandQueue>)newMTL4CommandQueueWithDescriptor:(MTL4CommandQueueDescriptor *)descriptor error:(NSError **)error
{
	hm4_install_hooks();
	NamiMetal4CommandQueue *q = [[NamiMetal4CommandQueue alloc] initWithDevice:self descriptor:descriptor];
	if (q == nil && error != NULL) {
		*error = hm4_error(@"MTL4CommandQueueErrorDomain", MTL4CommandQueueErrorInternal, @"failed to create NamiMetal4CommandQueue");
	}
	return q;
}

- (id<MTL4CommandAllocator>)newCommandAllocator
{
	return [self newCommandAllocatorWithDescriptor:nil error:NULL];
}

- (id<MTL4CommandAllocator>)newCommandAllocatorWithDescriptor:(MTL4CommandAllocatorDescriptor *)descriptor error:(NSError **)error
{
	(void)error;
	hm4_install_hooks();
	return [[NamiMetal4CommandAllocator alloc] initWithDevice:self label:(descriptor != nil ? [descriptor label] : nil)];
}

- (id<MTL4CommandBuffer>)newCommandBuffer
{
	hm4_install_hooks();
	return [[NamiMetal4CommandBuffer alloc] initWithDevice:self];
}

- (id<MTL4ArgumentTable>)newArgumentTableWithDescriptor:(MTL4ArgumentTableDescriptor *)descriptor error:(NSError **)error
{
	hm4_install_hooks();
	return [[NamiMetal4ArgumentTable alloc] initWithDevice:self descriptor:descriptor error:error];
}

- (id<MTL4Compiler>)newCompilerWithDescriptor:(MTL4CompilerDescriptor *)descriptor error:(NSError **)error
{
	(void)error;
	hm4_install_hooks();
	return [[NamiMetal4Compiler alloc] initWithDevice:self descriptor:descriptor];
}

- (MTLSizeAndAlign)tensorSizeAndAlignWithDescriptor:(MTLTensorDescriptor *)descriptor
{
	NSUInteger bytes = 0, align = 16, rank = 0;
	NSInteger strides[MTL_TENSOR_MAX_RANK];
	if (!hm4_tensor_layout(descriptor, &bytes, &align, strides, &rank, NULL)) {
		return (MTLSizeAndAlign){ 0, 0 };
	}
	return (MTLSizeAndAlign){ bytes, align };
}

- (id<MTLTensor>)newTensorWithDescriptor:(MTLTensorDescriptor *)descriptor error:(NSError **)error
{
	hm4_install_hooks();
	return [[NamiMetalTensor alloc] initWithDevice:self descriptor:descriptor buffer:nil offset:0 auxiliaryPlanes:nil error:error];
}

- (id<MTLTensor>)newTensorWithDescriptor:(MTLTensorDescriptor *)descriptor
			     attachments:(MTLTensorBufferAttachments *)attachments
				   error:(NSError **)error
{
	hm4_install_hooks();
	if (attachments == nil) {
		if (error != NULL) {
			*error = hm4_error(@"MTLTensorDomain", MTLTensorErrorInvalidDescriptor,
					   @"MTLTensorBufferAttachments must not be nil");
		}
		return nil;
	}
	id<MTLBuffer> dataBuf = [attachments bufferForPlane:MTLTensorPlaneTypeData];
	NSUInteger dataOff = [attachments offsetForPlane:MTLTensorPlaneTypeData];
	if (dataBuf == nil) {
		if (error != NULL) {
			*error = hm4_error(@"MTLTensorDomain", MTLTensorErrorInvalidDescriptor,
					   @"MTLTensorBufferAttachments missing buffer for MTLTensorPlaneTypeData");
		}
		return nil;
	}
	NSMutableArray *auxList = [[NSMutableArray alloc] init];
	MTLTensorAuxiliaryPlaneDescriptorMap *auxMap = [descriptor respondsToSelector:@selector(auxiliaryPlanes)]
							   ? [descriptor auxiliaryPlanes] : nil;
	if (auxMap != nil) {
		MTLTensorAuxiliaryPlaneDescriptor *scalesDesc = [auxMap descriptorForPlane:MTLTensorPlaneTypeScales];
		if (scalesDesc != nil) {
			id<MTLBuffer> scalesBuf = [attachments bufferForPlane:MTLTensorPlaneTypeScales];
			NSUInteger scalesOff = [attachments offsetForPlane:MTLTensorPlaneTypeScales];
			if (scalesBuf == nil) {
				[auxList release];
				if (error != NULL) {
					*error = hm4_error(@"MTLTensorDomain", MTLTensorErrorInvalidDescriptor,
							   @"MTLTensorBufferAttachments missing buffer for MTLTensorPlaneTypeScales");
				}
				return nil;
			}
			NamiMetalTensorAuxiliaryPlane *ap = [[NamiMetalTensorAuxiliaryPlane alloc]
			    initWithPlaneType:MTLTensorPlaneTypeScales
				     dataType:[scalesDesc dataType]
				 blockFactors:[scalesDesc blockFactors]
				       buffer:scalesBuf
				 bufferOffset:scalesOff];
			if (ap != nil) {
				[auxList addObject:ap];
				[ap release];
			}
		}
	}
	id<MTLTensor> tensor = [[NamiMetalTensor alloc] initWithDevice:self descriptor:descriptor buffer:dataBuf
								offset:dataOff auxiliaryPlanes:auxList error:error];
	[auxList release];
	return tensor;
}

- (id<MTL4CounterHeap>)newCounterHeapWithDescriptor:(MTL4CounterHeapDescriptor *)descriptor error:(NSError **)error
{
	if (descriptor == nil) {
		if (error != NULL) *error = hm4_error(@"MTL4CounterHeapErrorDomain", 1, @"MTL4CounterHeapDescriptor must not be nil");
		return nil;
	}
	NamiMetal4CounterHeap *heap = [[NamiMetal4CounterHeap alloc] initWithDevice:self descriptor:descriptor];
	if (heap == nil && error != NULL) {
		*error = hm4_error(@"MTL4CounterHeapErrorDomain", 2, @"failed to allocate NamiMetal4CounterHeap");
	}
	return heap;
}

- (NSUInteger)sizeOfCounterHeapEntry:(MTL4CounterHeapType)type
{
	return type == MTL4CounterHeapTypeTimestamp ? sizeof(MTL4TimestampHeapEntry) : 0;
}

- (uint64_t)queryTimestampFrequency
{
	/* Adreno 620 CP_ALWAYS_ON_COUNTER runs at the 19.2 MHz QTimer XO clock. */
	return 19200000ULL;
}

@end

#pragma clang diagnostic pop
