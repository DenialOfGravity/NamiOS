/*
 * HMPluginIO.m — MTLIOCommandQueue, MTLIOCommandBuffer, MTLIOFileHandle, and scratch buffer
 * allocator implementation for NamiMetal.bundle (GPU-55 G4.6b).
 *
 * Manual Reference Counting (-fno-objc-arc). Does not modify HMPluginInternal.h.
 */
#import "HMPluginInternal.h"
#import <Metal/MTLIOCommandQueue.h>
#import <Metal/MTLIOCommandBuffer.h>
#import <Metal/MTLIOCompressor.h>
#include <errno.h>

/* Local declarations for libcompression dynamic lookup (avoids extra link dependency). */
typedef enum {
	HM_COMP_LZ4      = 0x100,
	HM_COMP_ZLIB     = 0x205,
	HM_COMP_LZMA     = 0x306,
	HM_COMP_LZBITMAP = 0x702,
	HM_COMP_LZFSE    = 0x801,
} hm_compression_algo_t;

typedef size_t (*hm_compression_decode_fn)(uint8_t *dst_buffer, size_t dst_size,
					   const uint8_t *src_buffer, size_t src_size,
					   void *scratch_buffer, hm_compression_algo_t algorithm);

static hm_compression_decode_fn
hm_io_load_compression_decode(void)
{
	static hm_compression_decode_fn fn = NULL;
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		void *h = dlopen("/usr/lib/libcompression.dylib", RTLD_LAZY | RTLD_LOCAL);
		if (h != NULL) {
			fn = (hm_compression_decode_fn)dlsym(h, "compression_decode_buffer");
		}
	});
	return fn;
}

static BOOL
hm_io_compression_algo(MTLIOCompressionMethod method, hm_compression_algo_t *outAlgo)
{
	switch (method) {
	case MTLIOCompressionMethodZlib:     *outAlgo = HM_COMP_ZLIB;     return YES;
	case MTLIOCompressionMethodLZFSE:    *outAlgo = HM_COMP_LZFSE;    return YES;
	case MTLIOCompressionMethodLZ4:      *outAlgo = HM_COMP_LZ4;      return YES;
	case MTLIOCompressionMethodLZMA:     *outAlgo = HM_COMP_LZMA;     return YES;
	case MTLIOCompressionMethodLZBitmap: *outAlgo = HM_COMP_LZBITMAP; return YES;
	default: return NO;
	}
}

static NSError *
hm_io_error(MTLIOError code, NSString *message)
{
	NSDictionary *info = message != nil ? @{ NSLocalizedDescriptionKey: message } : nil;
	return [NSError errorWithDomain:MTLIOErrorDomain code:code userInfo:info];
}

/* --- NamiMetalIOScratchBuffer & NamiMetalIOScratchBufferAllocator -------------------------------------------- */

@interface NamiMetalIOScratchBuffer : NSObject <MTLIOScratchBuffer> {
	id<MTLBuffer> _buffer;
}
- (instancetype)initWithBuffer:(id<MTLBuffer>)buffer;
@end

@implementation NamiMetalIOScratchBuffer

+ (void)load
{
	Protocol *proto = objc_getProtocol("MTLIOScratchBuffer");
	if (proto != nil) hm_adopt(self, proto, "MTLIOScratchBuffer");
}

- (instancetype)initWithBuffer:(id<MTLBuffer>)buffer
{
	self = [super init];
	if (self == nil) return nil;
	_buffer = [buffer retain];
	return self;
}

- (void)dealloc
{
	[_buffer release];
	[super dealloc];
}

- (id<MTLBuffer>)buffer
{
	return _buffer;
}

@end

@interface NamiMetalIOScratchBufferAllocator : NSObject <MTLIOScratchBufferAllocator> {
	NamiMetalDevice *_device;
}
- (instancetype)initWithDevice:(NamiMetalDevice *)device;
@end

@implementation NamiMetalIOScratchBufferAllocator

+ (void)load
{
	Protocol *proto = objc_getProtocol("MTLIOScratchBufferAllocator");
	if (proto != nil) hm_adopt(self, proto, "MTLIOScratchBufferAllocator");
}

- (instancetype)initWithDevice:(NamiMetalDevice *)device
{
	self = [super init];
	if (self == nil) return nil;
	_device = [device retain];
	return self;
}

- (void)dealloc
{
	[_device release];
	[super dealloc];
}

- (id<MTLIOScratchBuffer>)newScratchBufferWithMinimumSize:(NSUInteger)minimumSize
{
	NSUInteger sz = minimumSize < 4096 ? 4096 : ((minimumSize + 4095) & ~(NSUInteger)4095);
	id<MTLBuffer> buf = [_device newBufferWithLength:sz options:MTLResourceStorageModeShared];
	if (buf == nil) return nil;
	NamiMetalIOScratchBuffer *sb = [[NamiMetalIOScratchBuffer alloc] initWithBuffer:buf];
	[buf release];
	return sb;
}

@end

/* --- NamiMetalIOFileHandle ----------------------------------------------------------------------------------- */

@interface NamiMetalIOFileHandle : NSObject <MTLIOFileHandle> {
	int _fd;
	uint64_t _fileSize;
	BOOL _compressed;
	MTLIOCompressionMethod _compressionMethod;
	uint8_t *_decodedBytes;
	size_t _decodedSize;
	BOOL _decodedAttempted;
	NSError *_decodeError;
	NSString *_label;
	os_unfair_lock _lock;
}
- (instancetype)initWithURL:(NSURL *)url compressed:(BOOL)compressed compressionMethod:(MTLIOCompressionMethod)method error:(NSError **)error;
- (BOOL)namiReadBytes:(void *)dst length:(size_t)length offset:(uint64_t)offset error:(NSError **)error;
@end

@implementation NamiMetalIOFileHandle

+ (void)load
{
	Protocol *proto = objc_getProtocol("MTLIOFileHandle");
	if (proto != nil) hm_adopt(self, proto, "MTLIOFileHandle");
}

- (instancetype)initWithURL:(NSURL *)url
		 compressed:(BOOL)compressed
	  compressionMethod:(MTLIOCompressionMethod)method
		      error:(NSError **)error
{
	self = [super init];
	if (self == nil) return nil;
	_fd = -1;
	_lock = OS_UNFAIR_LOCK_INIT;
	_compressed = compressed;
	_compressionMethod = method;

	if (url == nil || ![url isFileURL]) {
		if (error != NULL) *error = hm_io_error(MTLIOErrorURLInvalid, @"MTLIOFileHandle requires a valid file URL");
		[self release];
		return nil;
	}
	if (compressed) {
		hm_compression_algo_t algo = HM_COMP_ZLIB;
		if (!hm_io_compression_algo(method, &algo)) {
			if (error != NULL) {
				*error = hm_io_error(MTLIOErrorInternal,
						     [NSString stringWithFormat:@"unsupported MTLIOCompressionMethod (%ld)", (long)method]);
			}
			[self release];
			return nil;
		}
	}

	const char *path = [url fileSystemRepresentation];
	if (path == NULL || path[0] == '\0') {
		if (error != NULL) *error = hm_io_error(MTLIOErrorURLInvalid, @"MTLIOFileHandle URL has empty filesystem path");
		[self release];
		return nil;
	}

	int fd = open(path, O_RDONLY);
	if (fd < 0) {
		int err = errno;
		if (error != NULL) {
			*error = hm_io_error(MTLIOErrorURLInvalid,
					     [NSString stringWithFormat:@"failed to open %s: %s", path, strerror(err)]);
		}
		[self release];
		return nil;
	}
	struct stat st;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
		int err = errno;
		close(fd);
		if (error != NULL) {
			*error = hm_io_error(MTLIOErrorURLInvalid,
					     [NSString stringWithFormat:@"%s is not a readable regular file (%s)", path, strerror(err)]);
		}
		[self release];
		return nil;
	}
	_fd = fd;
	_fileSize = st.st_size > 0 ? (uint64_t)st.st_size : 0;
	return self;
}

- (void)dealloc
{
	if (_fd >= 0) {
		close(_fd);
		_fd = -1;
	}
	if (_decodedBytes != NULL) {
		free(_decodedBytes);
		_decodedBytes = NULL;
	}
	[_decodeError release];
	[_label release];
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

static BOOL
hm_io_pread_exact(int fd, void *dst, size_t length, uint64_t offset, NSError **error)
{
	uint8_t *p = (uint8_t *)dst;
	size_t remain = length;
	uint64_t off = offset;
	while (remain > 0) {
		ssize_t n = pread(fd, p, remain, (off_t)off);
		if (n < 0) {
			if (errno == EINTR) continue;
			int err = errno;
			if (error != NULL) {
				*error = hm_io_error(MTLIOErrorInternal,
						     [NSString stringWithFormat:@"pread failed at offset %llu: %s",
						      (unsigned long long)off, strerror(err)]);
			}
			return NO;
		}
		if (n == 0) {
			if (error != NULL) {
				*error = hm_io_error(MTLIOErrorInternal,
						     [NSString stringWithFormat:@"unexpected EOF reading %zu bytes at offset %llu",
						      length, (unsigned long long)offset]);
			}
			return NO;
		}
		p += (size_t)n;
		off += (uint64_t)n;
		remain -= (size_t)n;
	}
	return YES;
}

- (BOOL)namiEnsureDecoded:(NSError **)error
{
	os_unfair_lock_lock(&_lock);
	if (_decodedAttempted) {
		BOOL ok = (_decodedBytes != NULL && _decodeError == nil);
		NSError *cachedErr = [_decodeError retain];
		os_unfair_lock_unlock(&_lock);
		if (!ok && error != NULL) *error = [cachedErr autorelease];
		else [cachedErr release];
		return ok;
	}
	os_unfair_lock_unlock(&_lock);

	hm_compression_algo_t algo = HM_COMP_ZLIB;
	hm_compression_decode_fn decodeFn = hm_io_load_compression_decode();
	if (decodeFn == NULL || !hm_io_compression_algo(_compressionMethod, &algo)) {
		NSError *e = hm_io_error(MTLIOErrorInternal, @"libcompression decoder unavailable for compressed MTLIOFileHandle");
		os_unfair_lock_lock(&_lock);
		_decodedAttempted = YES;
		_decodeError = [e retain];
		os_unfair_lock_unlock(&_lock);
		if (error != NULL) *error = e;
		return NO;
	}

	if (_fileSize == 0 || _fileSize > (256ULL << 20)) {
		NSError *e = hm_io_error(MTLIOErrorInternal, @"compressed MTLIOFileHandle size is empty or exceeds 256 MiB");
		os_unfair_lock_lock(&_lock);
		_decodedAttempted = YES;
		_decodeError = [e retain];
		os_unfair_lock_unlock(&_lock);
		if (error != NULL) *error = e;
		return NO;
	}

	uint8_t *src = (uint8_t *)malloc((size_t)_fileSize);
	if (src == NULL) {
		NSError *e = hm_io_error(MTLIOErrorInternal, @"out of memory reading compressed MTLIOFileHandle");
		if (error != NULL) *error = e;
		return NO;
	}
	NSError *readErr = nil;
	if (!hm_io_pread_exact(_fd, src, (size_t)_fileSize, 0, &readErr)) {
		free(src);
		if (error != NULL) *error = readErr;
		return NO;
	}

	size_t cap = (size_t)_fileSize * 4;
	if (cap < 65536) cap = 65536;
	const size_t maxCap = (256u << 20);
	uint8_t *dst = NULL;
	size_t decoded = 0;

	while (cap <= maxCap) {
		dst = (uint8_t *)malloc(cap);
		if (dst == NULL) break;
		decoded = decodeFn(dst, cap, src, (size_t)_fileSize, NULL, algo);
		if (decoded > 0 && decoded < cap) {
			break;
		}
		free(dst);
		dst = NULL;
		if (decoded == 0) break;
		if (cap >= maxCap) break;
		cap = (cap <= maxCap / 2) ? (cap * 2) : maxCap;
	}
	free(src);

	if (dst == NULL || decoded == 0) {
		NSError *e = hm_io_error(MTLIOErrorInternal,
					 @"failed to decompress MTLIOFileHandle (unsupported container or corrupt stream)");
		os_unfair_lock_lock(&_lock);
		_decodedAttempted = YES;
		_decodeError = [e retain];
		os_unfair_lock_unlock(&_lock);
		if (error != NULL) *error = e;
		return NO;
	}

	os_unfair_lock_lock(&_lock);
	if (!_decodedAttempted) {
		_decodedBytes = dst;
		_decodedSize = decoded;
		_decodedAttempted = YES;
		dst = NULL;
	}
	os_unfair_lock_unlock(&_lock);
	if (dst != NULL) free(dst);
	return YES;
}

- (BOOL)namiReadBytes:(void *)dst length:(size_t)length offset:(uint64_t)offset error:(NSError **)error
{
	if (length == 0) return YES;
	if (dst == NULL) {
		if (error != NULL) *error = hm_io_error(MTLIOErrorInternal, @"destination pointer is NULL");
		return NO;
	}
	if (_compressed) {
		if (![self namiEnsureDecoded:error]) return NO;
		if (offset > _decodedSize || length > _decodedSize - offset) {
			if (error != NULL) {
				*error = hm_io_error(MTLIOErrorInternal,
						     @"compressed MTLIOFileHandle read exceeds decoded stream length");
			}
			return NO;
		}
		memcpy(dst, _decodedBytes + offset, length);
		return YES;
	}
	if (offset > _fileSize || length > _fileSize - offset) {
		if (error != NULL) {
			*error = hm_io_error(MTLIOErrorInternal,
					     [NSString stringWithFormat:@"read range [%llu, %llu) exceeds file size %llu",
					      (unsigned long long)offset, (unsigned long long)(offset + length),
					      (unsigned long long)_fileSize]);
		}
		return NO;
	}
	return hm_io_pread_exact(_fd, dst, length, offset, error);
}

@end

/* --- NamiMetalIOCommandBuffer & NamiMetalIOCommandQueue ------------------------------------------------------ */

@class NamiMetalIOCommandQueue;
@class NamiMetalIOCommandBuffer;

typedef NS_ENUM(NSInteger, NamiMetalIOOpKind) {
	NamiMetalIOOpLoadBytes = 0,
	NamiMetalIOOpLoadBuffer = 1,
	NamiMetalIOOpLoadTexture = 2,
	NamiMetalIOOpBarrier = 3,
	NamiMetalIOOpWaitEvent = 4,
	NamiMetalIOOpSignalEvent = 5,
	NamiMetalIOOpCopyStatus = 6,
};

@interface NamiMetalIOOp : NSObject {
@public
	NamiMetalIOOpKind _kind;
	BOOL _retainRefs;
	void *_pointer;
	NSUInteger _sizeBytes;
	NSUInteger _offset;
	NSUInteger _sourceOffset;
	id _sourceHandle;
	id _buffer;
	id _texture;
	id _event;
	uint64_t _eventValue;
	NSUInteger _slice;
	NSUInteger _level;
	MTLSize _texSize;
	NSUInteger _sourceBytesPerRow;
	NSUInteger _sourceBytesPerImage;
	MTLOrigin _destOrigin;
}
- (instancetype)initWithKind:(NamiMetalIOOpKind)kind retainRefs:(BOOL)retainRefs;
@end

@implementation NamiMetalIOOp

- (instancetype)initWithKind:(NamiMetalIOOpKind)kind retainRefs:(BOOL)retainRefs
{
	self = [super init];
	if (self == nil) return nil;
	_kind = kind;
	_retainRefs = retainRefs;
	return self;
}

- (void)dealloc
{
	if (_retainRefs) {
		[_sourceHandle release];
		[_buffer release];
		[_texture release];
		[_event release];
	}
	[super dealloc];
}

@end

@interface NamiMetalIOCommandQueue : NSObject <MTLIOCommandQueue> {
	NamiMetalDevice *_device;
	dispatch_queue_t _ioQueue;
	dispatch_queue_t _completionQueue;
	dispatch_semaphore_t _cbSem;
	id<MTLIOScratchBufferAllocator> _scratchAllocator;
	BOOL _hasCustomAllocator;
	MTLIOCommandQueueType _type;
	MTLIOPriority _priority;
	NSUInteger _maxCommandBufferCount;
	NSUInteger _maxCommandsInFlight;
	NSMutableArray *_enqueued;
	NSString *_label;
	os_unfair_lock _lock;
}
- (instancetype)initWithDevice:(NamiMetalDevice *)device descriptor:(MTLIOCommandQueueDescriptor *)descriptor;
- (id<MTLIOScratchBuffer>)namiNewScratchBufferWithMinimumSize:(NSUInteger)minimumSize customAllocator:(BOOL *)wasCustom;
- (void)namiEnqueueCommandBuffer:(NamiMetalIOCommandBuffer *)cb;
- (void)namiCommitCommandBuffer:(NamiMetalIOCommandBuffer *)cb;
- (void)namiCommandBufferFinished;
- (dispatch_queue_t)namiCompletionQueue;
@end

@interface NamiMetalIOCommandBuffer : NSObject <MTLIOCommandBuffer> {
	NamiMetalIOCommandQueue *_queue;
	BOOL _retainedReferences;
	NSMutableArray *_ops;
	NSMutableArray *_statusCopies;
	NSMutableArray *_completedHandlers;
	NSMutableArray *_debugGroups;
	NSString *_label;
	MTLIOStatus _status;
	NSError *_error;
	BOOL _enqueued;
	BOOL _committed;
	BOOL _dispatched;
	BOOL _cancelRequested;
	BOOL _finished;
	NSCondition *_cond;
	os_unfair_lock _lock;
}
- (instancetype)initWithQueue:(NamiMetalIOCommandQueue *)queue retainedReferences:(BOOL)retained;
- (BOOL)namiIsCommitted;
- (void)namiExecute;
@end

@implementation NamiMetalIOCommandBuffer

+ (void)load
{
	Protocol *proto = objc_getProtocol("MTLIOCommandBuffer");
	if (proto != nil) hm_adopt(self, proto, "MTLIOCommandBuffer");
}

- (instancetype)initWithQueue:(NamiMetalIOCommandQueue *)queue retainedReferences:(BOOL)retained
{
	self = [super init];
	if (self == nil) return nil;
	_lock = OS_UNFAIR_LOCK_INIT;
	_queue = [queue retain];
	_retainedReferences = retained;
	_ops = [[NSMutableArray alloc] init];
	_statusCopies = [[NSMutableArray alloc] init];
	_completedHandlers = [[NSMutableArray alloc] init];
	_debugGroups = [[NSMutableArray alloc] init];
	_status = MTLIOStatusPending;
	_cond = [[NSCondition alloc] init];
	return self;
}

- (void)dealloc
{
	[_ops release];
	[_statusCopies release];
	[_completedHandlers release];
	[_debugGroups release];
	[_label release];
	[_error release];
	[_cond release];
	[_queue release];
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

- (MTLIOStatus)status
{
	os_unfair_lock_lock(&_lock);
	MTLIOStatus st = _status;
	os_unfair_lock_unlock(&_lock);
	return st;
}

- (NSError *)error
{
	os_unfair_lock_lock(&_lock);
	NSError *e = [_error retain];
	os_unfair_lock_unlock(&_lock);
	return [e autorelease];
}

- (BOOL)namiIsCommitted
{
	os_unfair_lock_lock(&_lock);
	BOOL c = _committed;
	os_unfair_lock_unlock(&_lock);
	return c;
}

- (void)addCompletedHandler:(MTLIOCommandBufferHandler)block
{
	if (block == nil) return;
	MTLIOCommandBufferHandler copy = [block copy];
	os_unfair_lock_lock(&_lock);
	BOOL done = _finished;
	if (!done) {
		[_completedHandlers addObject:copy];
	}
	os_unfair_lock_unlock(&_lock);
	if (done) {
		[self retain];
		dispatch_async([_queue namiCompletionQueue], ^{
			copy(self);
			[copy release];
			[self release];
		});
	} else {
		[copy release];
	}
}

- (void)loadBytes:(void *)pointer
	     size:(NSUInteger)size
     sourceHandle:(id<MTLIOFileHandle>)sourceHandle
sourceHandleOffset:(NSUInteger)sourceHandleOffset
{
	NamiMetalIOOp *op = [[NamiMetalIOOp alloc] initWithKind:NamiMetalIOOpLoadBytes retainRefs:_retainedReferences];
	op->_pointer = pointer;
	op->_sizeBytes = size;
	op->_sourceHandle = _retainedReferences ? [(id)sourceHandle retain] : (id)sourceHandle;
	op->_sourceOffset = sourceHandleOffset;
	os_unfair_lock_lock(&_lock);
	if (!_committed) [_ops addObject:op];
	os_unfair_lock_unlock(&_lock);
	[op release];
}

- (void)loadBuffer:(id<MTLBuffer>)buffer
	    offset:(NSUInteger)offset
	      size:(NSUInteger)size
      sourceHandle:(id<MTLIOFileHandle>)sourceHandle
sourceHandleOffset:(NSUInteger)sourceHandleOffset
{
	NamiMetalIOOp *op = [[NamiMetalIOOp alloc] initWithKind:NamiMetalIOOpLoadBuffer retainRefs:_retainedReferences];
	op->_buffer = _retainedReferences ? [(id)buffer retain] : (id)buffer;
	op->_offset = offset;
	op->_sizeBytes = size;
	op->_sourceHandle = _retainedReferences ? [(id)sourceHandle retain] : (id)sourceHandle;
	op->_sourceOffset = sourceHandleOffset;
	os_unfair_lock_lock(&_lock);
	if (!_committed) [_ops addObject:op];
	os_unfair_lock_unlock(&_lock);
	[op release];
}

- (void)loadTexture:(id<MTLTexture>)texture
	      slice:(NSUInteger)slice
	      level:(NSUInteger)level
	       size:(MTLSize)size
  sourceBytesPerRow:(NSUInteger)sourceBytesPerRow
sourceBytesPerImage:(NSUInteger)sourceBytesPerImage
  destinationOrigin:(MTLOrigin)destinationOrigin
       sourceHandle:(id<MTLIOFileHandle>)sourceHandle
 sourceHandleOffset:(NSUInteger)sourceHandleOffset
{
	NamiMetalIOOp *op = [[NamiMetalIOOp alloc] initWithKind:NamiMetalIOOpLoadTexture retainRefs:_retainedReferences];
	op->_texture = _retainedReferences ? [(id)texture retain] : (id)texture;
	op->_slice = slice;
	op->_level = level;
	op->_texSize = size;
	op->_sourceBytesPerRow = sourceBytesPerRow;
	op->_sourceBytesPerImage = sourceBytesPerImage;
	op->_destOrigin = destinationOrigin;
	op->_sourceHandle = _retainedReferences ? [(id)sourceHandle retain] : (id)sourceHandle;
	op->_sourceOffset = sourceHandleOffset;
	os_unfair_lock_lock(&_lock);
	if (!_committed) [_ops addObject:op];
	os_unfair_lock_unlock(&_lock);
	[op release];
}

- (void)copyStatusToBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset
{
	if (buffer == nil) return;
	NamiMetalIOOp *op = [[NamiMetalIOOp alloc] initWithKind:NamiMetalIOOpCopyStatus retainRefs:_retainedReferences];
	op->_buffer = _retainedReferences ? [(id)buffer retain] : (id)buffer;
	op->_offset = offset;
	os_unfair_lock_lock(&_lock);
	if (!_committed) [_statusCopies addObject:op];
	os_unfair_lock_unlock(&_lock);
	[op release];
}

- (void)addBarrier
{
	NamiMetalIOOp *op = [[NamiMetalIOOp alloc] initWithKind:NamiMetalIOOpBarrier retainRefs:NO];
	os_unfair_lock_lock(&_lock);
	if (!_committed) [_ops addObject:op];
	os_unfair_lock_unlock(&_lock);
	[op release];
}

- (void)waitForEvent:(id<MTLSharedEvent>)event value:(uint64_t)value
{
	if (event == nil) return;
	NamiMetalIOOp *op = [[NamiMetalIOOp alloc] initWithKind:NamiMetalIOOpWaitEvent retainRefs:_retainedReferences];
	op->_event = _retainedReferences ? [(id)event retain] : (id)event;
	op->_eventValue = value;
	os_unfair_lock_lock(&_lock);
	if (!_committed) [_ops addObject:op];
	os_unfair_lock_unlock(&_lock);
	[op release];
}

- (void)signalEvent:(id<MTLSharedEvent>)event value:(uint64_t)value
{
	if (event == nil) return;
	NamiMetalIOOp *op = [[NamiMetalIOOp alloc] initWithKind:NamiMetalIOOpSignalEvent retainRefs:_retainedReferences];
	op->_event = _retainedReferences ? [(id)event retain] : (id)event;
	op->_eventValue = value;
	os_unfair_lock_lock(&_lock);
	if (!_committed) [_ops addObject:op];
	os_unfair_lock_unlock(&_lock);
	[op release];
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

- (void)enqueue
{
	BOOL doEnqueue = NO;
	os_unfair_lock_lock(&_lock);
	if (!_enqueued) {
		_enqueued = YES;
		doEnqueue = YES;
	}
	os_unfair_lock_unlock(&_lock);
	if (doEnqueue) {
		[_queue namiEnqueueCommandBuffer:self];
	}
}

- (void)commit
{
	BOOL doCommit = NO;
	os_unfair_lock_lock(&_lock);
	if (!_committed) {
		_committed = YES;
		_enqueued = YES;
		doCommit = YES;
	}
	os_unfair_lock_unlock(&_lock);
	if (doCommit) {
		[_queue namiCommitCommandBuffer:self];
	}
}

- (void)tryCancel
{
	os_unfair_lock_lock(&_lock);
	if (!_finished) {
		_cancelRequested = YES;
	}
	os_unfair_lock_unlock(&_lock);
}

- (void)waitUntilCompleted
{
	[_cond lock];
	while (!_finished) {
		[_cond wait];
	}
	[_cond unlock];
}

- (BOOL)namiCheckCancelled
{
	os_unfair_lock_lock(&_lock);
	BOOL c = _cancelRequested;
	os_unfair_lock_unlock(&_lock);
	return c;
}

- (void)namiExecute
{
	NSAutoreleasePool *pool = [[NSAutoreleasePool alloc] init];
	MTLIOStatus finalStatus = MTLIOStatusComplete;
	NSError *finalError = nil;

	os_unfair_lock_lock(&_lock);
	NSArray *ops = [_ops copy];
	NSArray *statusCopies = [_statusCopies copy];
	os_unfair_lock_unlock(&_lock);

	for (NamiMetalIOOp *op in ops) {
		if ([self namiCheckCancelled]) {
			finalStatus = MTLIOStatusCancelled;
			break;
		}
		switch (op->_kind) {
		case NamiMetalIOOpBarrier:
			/* Ops inside a command buffer execute sequentially in order; barrier is naturally satisfied. */
			break;

		case NamiMetalIOOpWaitEvent: {
			id ev = op->_event;
			if ([ev isKindOfClass:[NamiMetalEvent class]]) {
				NamiMetalEvent *nev = (NamiMetalEvent *)ev;
				while (![nev hakiosWaitFor:op->_eventValue seconds:0.05]) {
					if ([self namiCheckCancelled]) {
						finalStatus = MTLIOStatusCancelled;
						break;
					}
				}
			} else if ([ev respondsToSelector:@selector(signaledValue)]) {
				while ([(id<MTLSharedEvent>)ev signaledValue] < op->_eventValue) {
					if ([self namiCheckCancelled]) {
						finalStatus = MTLIOStatusCancelled;
						break;
					}
					usleep(1000);
				}
			}
			break;
		}

		case NamiMetalIOOpSignalEvent: {
			id ev = op->_event;
			if ([ev isKindOfClass:[NamiMetalEvent class]]) {
				[(NamiMetalEvent *)ev hakiosSignal:op->_eventValue];
			} else if ([ev respondsToSelector:@selector(setSignaledValue:)]) {
				[(id<MTLSharedEvent>)ev setSignaledValue:op->_eventValue];
			}
			break;
		}

		case NamiMetalIOOpLoadBytes: {
			if (![op->_sourceHandle isKindOfClass:[NamiMetalIOFileHandle class]]) {
				finalStatus = MTLIOStatusError;
				finalError = [hm_io_error(MTLIOErrorInternal, @"invalid MTLIOFileHandle") retain];
				break;
			}
			NSError *err = nil;
			if (![(NamiMetalIOFileHandle *)op->_sourceHandle namiReadBytes:op->_pointer
									       length:op->_sizeBytes
									       offset:op->_sourceOffset
										error:&err]) {
				finalStatus = MTLIOStatusError;
				finalError = [(err ?: hm_io_error(MTLIOErrorInternal, @"loadBytes failed")) retain];
			}
			break;
		}

		case NamiMetalIOOpLoadBuffer: {
			if (![op->_sourceHandle isKindOfClass:[NamiMetalIOFileHandle class]] || op->_buffer == nil) {
				finalStatus = MTLIOStatusError;
				finalError = [hm_io_error(MTLIOErrorInternal, @"invalid buffer or file handle for loadBuffer") retain];
				break;
			}
			id<MTLBuffer> buf = op->_buffer;
			NSUInteger bufLen = [buf length];
			void *contents = [buf contents];
			if (contents == NULL || op->_offset > bufLen || op->_sizeBytes > bufLen - op->_offset) {
				finalStatus = MTLIOStatusError;
				finalError = [hm_io_error(MTLIOErrorInternal, @"loadBuffer range out of bounds or buffer not CPU accessible") retain];
				break;
			}
			NSError *err = nil;
			if (![(NamiMetalIOFileHandle *)op->_sourceHandle namiReadBytes:(uint8_t *)contents + op->_offset
									       length:op->_sizeBytes
									       offset:op->_sourceOffset
										error:&err]) {
				finalStatus = MTLIOStatusError;
				finalError = [(err ?: hm_io_error(MTLIOErrorInternal, @"loadBuffer read failed")) retain];
			}
			break;
		}

		case NamiMetalIOOpLoadTexture: {
			if (![op->_sourceHandle isKindOfClass:[NamiMetalIOFileHandle class]] || op->_texture == nil) {
				finalStatus = MTLIOStatusError;
				finalError = [hm_io_error(MTLIOErrorInternal, @"invalid texture or file handle for loadTexture") retain];
				break;
			}
			id<MTLTexture> tex = op->_texture;
			unsigned bw = 1, bh = 1, bpp = 4;
			if (!hakios_metal_format_block((unsigned)[tex pixelFormat], &bw, &bh, &bpp) || bw == 0 || bh == 0 || bpp == 0) {
				bw = 1;
				bh = 1;
				bpp = 4;
			}
			NSUInteger blocksW = (op->_texSize.width + bw - 1) / bw;
			NSUInteger blocksH = (op->_texSize.height + bh - 1) / bh;
			NSUInteger rowBytes = op->_sourceBytesPerRow != 0 ? op->_sourceBytesPerRow : (blocksW * bpp);
			NSUInteger imageBytes = op->_sourceBytesPerImage != 0 ? op->_sourceBytesPerImage : (rowBytes * blocksH);
			NSUInteger depth = op->_texSize.depth > 0 ? op->_texSize.depth : 1;
			NSUInteger totalBytes = (depth > 1) ? (imageBytes * depth) : (rowBytes * blocksH);
			if (totalBytes == 0) break;

			BOOL wasCustom = NO;
			id<MTLIOScratchBuffer> scratch = [_queue namiNewScratchBufferWithMinimumSize:totalBytes customAllocator:&wasCustom];
			void *stagingPtr = NULL;
			void *heapStaging = NULL;
			if (scratch != nil) {
				id<MTLBuffer> sb = [scratch buffer];
				if (sb != nil && [sb length] >= totalBytes) {
					stagingPtr = [sb contents];
				}
			} else if (wasCustom) {
				/* Apple spec: returning nil from custom scratchBufferAllocator cancels the IO command buffer. */
				finalStatus = MTLIOStatusCancelled;
				break;
			}
			if (stagingPtr == NULL) {
				heapStaging = malloc(totalBytes);
				stagingPtr = heapStaging;
			}
			if (stagingPtr == NULL) {
				[scratch release];
				finalStatus = MTLIOStatusError;
				finalError = [hm_io_error(MTLIOErrorInternal, @"out of memory allocating texture IO staging buffer") retain];
				break;
			}

			NSError *err = nil;
			BOOL ok = [(NamiMetalIOFileHandle *)op->_sourceHandle namiReadBytes:stagingPtr
										     length:totalBytes
										     offset:op->_sourceOffset
										      error:&err];
			if (!ok) {
				finalStatus = MTLIOStatusError;
				finalError = [(err ?: hm_io_error(MTLIOErrorInternal, @"loadTexture read failed")) retain];
			} else {
				MTLRegion region = MTLRegionMake3D(op->_destOrigin.x, op->_destOrigin.y, op->_destOrigin.z,
								   op->_texSize.width, op->_texSize.height, depth);
				[tex replaceRegion:region
				       mipmapLevel:op->_level
					     slice:op->_slice
					 withBytes:stagingPtr
				       bytesPerRow:rowBytes
				     bytesPerImage:(depth > 1 ? imageBytes : 0)];
			}
			if (heapStaging != NULL) free(heapStaging);
			[scratch release];
			break;
		}

		case NamiMetalIOOpCopyStatus:
			break;
		}
		if (finalStatus != MTLIOStatusComplete) break;
	}

	/* Write completion status to all copyStatusToBuffer: targets before signaling completion. */
	for (NamiMetalIOOp *sc in statusCopies) {
		id<MTLBuffer> buf = sc->_buffer;
		void *contents = buf != nil ? [buf contents] : NULL;
		NSUInteger len = buf != nil ? [buf length] : 0;
		if (contents != NULL) {
			if (sc->_offset <= len && sizeof(MTLIOStatus) <= len - sc->_offset) {
				MTLIOStatus st = finalStatus;
				memcpy((uint8_t *)contents + sc->_offset, &st, sizeof(st));
			} else if (sc->_offset <= len && sizeof(uint32_t) <= len - sc->_offset) {
				uint32_t st32 = (uint32_t)finalStatus;
				memcpy((uint8_t *)contents + sc->_offset, &st32, sizeof(st32));
			}
		}
	}

	os_unfair_lock_lock(&_lock);
	_status = finalStatus;
	[_error release];
	_error = finalError;
	NSArray *handlers = [_completedHandlers copy];
	[_completedHandlers removeAllObjects];
	os_unfair_lock_unlock(&_lock);

	[_cond lock];
	_finished = YES;
	[_cond broadcast];
	[_cond unlock];

	for (MTLIOCommandBufferHandler handler in handlers) {
		handler(self);
	}
	[handlers release];
	[ops release];
	[statusCopies release];
	[_queue namiCommandBufferFinished];
	[pool drain];
}

@end

@implementation NamiMetalIOCommandQueue

+ (void)load
{
	Protocol *proto = objc_getProtocol("MTLIOCommandQueue");
	if (proto != nil) hm_adopt(self, proto, "MTLIOCommandQueue");
}

- (instancetype)initWithDevice:(NamiMetalDevice *)device descriptor:(MTLIOCommandQueueDescriptor *)descriptor
{
	self = [super init];
	if (self == nil) return nil;
	_lock = OS_UNFAIR_LOCK_INIT;
	_device = [device retain];
	_type = descriptor != nil ? [descriptor type] : MTLIOCommandQueueTypeConcurrent;
	_priority = descriptor != nil ? [descriptor priority] : MTLIOPriorityNormal;
	_maxCommandBufferCount = (descriptor != nil && [descriptor maxCommandBufferCount] > 0)
				     ? [descriptor maxCommandBufferCount] : 64;
	_maxCommandsInFlight = (descriptor != nil && [descriptor maxCommandsInFlight] > 0)
				   ? [descriptor maxCommandsInFlight] : 64;
	id<MTLIOScratchBufferAllocator> customAlloc = descriptor != nil ? [descriptor scratchBufferAllocator] : nil;
	if (customAlloc != nil) {
		_scratchAllocator = [customAlloc retain];
		_hasCustomAllocator = YES;
	} else {
		_scratchAllocator = [[NamiMetalIOScratchBufferAllocator alloc] initWithDevice:device];
		_hasCustomAllocator = NO;
	}
	_enqueued = [[NSMutableArray alloc] init];
	_cbSem = dispatch_semaphore_create((long)_maxCommandBufferCount);

	dispatch_qos_class_t qos = QOS_CLASS_DEFAULT;
	if (_priority == MTLIOPriorityHigh) qos = QOS_CLASS_USER_INITIATED;
	else if (_priority == MTLIOPriorityLow) qos = QOS_CLASS_UTILITY;

	dispatch_queue_attr_t baseAttr = (_type == MTLIOCommandQueueTypeSerial)
					     ? DISPATCH_QUEUE_SERIAL : DISPATCH_QUEUE_CONCURRENT;
	dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(baseAttr, qos, 0);
	_ioQueue = dispatch_queue_create("nami.metal.io", attr);
	_completionQueue = dispatch_queue_create("nami.metal.io.complete",
						 dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, qos, 0));
	return self;
}

- (void)dealloc
{
	if (_ioQueue != NULL) dispatch_release(_ioQueue);
	if (_completionQueue != NULL) dispatch_release(_completionQueue);
	if (_cbSem != NULL) dispatch_release(_cbSem);
	[_scratchAllocator release];
	[_enqueued release];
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

- (dispatch_queue_t)namiCompletionQueue
{
	return _completionQueue;
}

- (id<MTLIOScratchBuffer>)namiNewScratchBufferWithMinimumSize:(NSUInteger)minimumSize customAllocator:(BOOL *)wasCustom
{
	if (wasCustom != NULL) *wasCustom = _hasCustomAllocator;
	return [_scratchAllocator newScratchBufferWithMinimumSize:minimumSize];
}

- (void)namiDrainEnqueuedLocked
{
	while ([_enqueued count] > 0) {
		id first = [_enqueued objectAtIndex:0];
		if ([first isKindOfClass:[NSNull class]]) {
			[_enqueued removeObjectAtIndex:0];
			dispatch_barrier_async(_ioQueue, ^{});
			continue;
		}
		NamiMetalIOCommandBuffer *cb = (NamiMetalIOCommandBuffer *)first;
		if (![cb namiIsCommitted]) break;
		[cb retain];
		[_enqueued removeObjectAtIndex:0];
		dispatch_semaphore_t sem = _cbSem;
		dispatch_retain(sem);
		dispatch_async(_ioQueue, ^{
			dispatch_semaphore_wait(sem, DISPATCH_TIME_FOREVER);
			dispatch_release(sem);
			[cb namiExecute];
			[cb release];
		});
	}
}

- (void)namiEnqueueCommandBuffer:(NamiMetalIOCommandBuffer *)cb
{
	os_unfair_lock_lock(&_lock);
	if ([_enqueued indexOfObjectIdenticalTo:cb] == NSNotFound) {
		[_enqueued addObject:cb];
	}
	os_unfair_lock_unlock(&_lock);
}

- (void)namiCommitCommandBuffer:(NamiMetalIOCommandBuffer *)cb
{
	os_unfair_lock_lock(&_lock);
	if ([_enqueued indexOfObjectIdenticalTo:cb] == NSNotFound) {
		[_enqueued addObject:cb];
	}
	[self namiDrainEnqueuedLocked];
	os_unfair_lock_unlock(&_lock);
}

- (void)namiCommandBufferFinished
{
	dispatch_semaphore_signal(_cbSem);
}

- (void)enqueueBarrier
{
	os_unfair_lock_lock(&_lock);
	if ([_enqueued count] > 0) {
		[_enqueued addObject:[NSNull null]];
	} else {
		dispatch_barrier_async(_ioQueue, ^{});
	}
	os_unfair_lock_unlock(&_lock);
}

- (id<MTLIOCommandBuffer>)commandBuffer
{
	return [[[NamiMetalIOCommandBuffer alloc] initWithQueue:self retainedReferences:YES] autorelease];
}

- (id<MTLIOCommandBuffer>)commandBufferWithUnretainedReferences
{
	return [[[NamiMetalIOCommandBuffer alloc] initWithQueue:self retainedReferences:NO] autorelease];
}

@end

/* --- NamiMetalDevice (NamiIO) -------------------------------------------------------------------------------- */

@interface NamiMetalDevice (NamiIO)
- (id<MTLIOFileHandle>)newIOFileHandleWithURL:(NSURL *)url error:(NSError **)error;
- (id<MTLIOFileHandle>)newIOFileHandleWithURL:(NSURL *)url
			    compressionMethod:(MTLIOCompressionMethod)compressionMethod
					error:(NSError **)error;
- (id<MTLIOFileHandle>)newIOHandleWithURL:(NSURL *)url error:(NSError **)error;
- (id<MTLIOFileHandle>)newIOHandleWithURL:(NSURL *)url
			compressionMethod:(MTLIOCompressionMethod)compressionMethod
				    error:(NSError **)error;
- (id<MTLIOCommandQueue>)newIOCommandQueueWithDescriptor:(MTLIOCommandQueueDescriptor *)descriptor
						   error:(NSError **)error;
@end

@implementation NamiMetalDevice (NamiIO)

- (id<MTLIOFileHandle>)newIOFileHandleWithURL:(NSURL *)url error:(NSError **)error
{
	return [[NamiMetalIOFileHandle alloc] initWithURL:url compressed:NO compressionMethod:MTLIOCompressionMethodZlib error:error];
}

- (id<MTLIOFileHandle>)newIOFileHandleWithURL:(NSURL *)url
			    compressionMethod:(MTLIOCompressionMethod)compressionMethod
					error:(NSError **)error
{
	return [[NamiMetalIOFileHandle alloc] initWithURL:url compressed:YES compressionMethod:compressionMethod error:error];
}

- (id<MTLIOFileHandle>)newIOHandleWithURL:(NSURL *)url error:(NSError **)error
{
	return [self newIOFileHandleWithURL:url error:error];
}

- (id<MTLIOFileHandle>)newIOHandleWithURL:(NSURL *)url
			compressionMethod:(MTLIOCompressionMethod)compressionMethod
				    error:(NSError **)error
{
	return [self newIOFileHandleWithURL:url compressionMethod:compressionMethod error:error];
}

- (id<MTLIOCommandQueue>)newIOCommandQueueWithDescriptor:(MTLIOCommandQueueDescriptor *)descriptor
						   error:(NSError **)error
{
	if (descriptor == nil) {
		if (error != NULL) *error = hm_io_error(MTLIOErrorInternal, @"MTLIOCommandQueueDescriptor must not be nil");
		return nil;
	}
	NamiMetalIOCommandQueue *q = [[NamiMetalIOCommandQueue alloc] initWithDevice:self descriptor:descriptor];
	if (q == nil && error != NULL) {
		*error = hm_io_error(MTLIOErrorInternal, @"failed to allocate NamiMetalIOCommandQueue");
	}
	return q;
}

@end
