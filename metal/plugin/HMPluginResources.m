#import "HMPluginInternal.h"

/* (ws-hm-alib) HM_BLIT_WB: blits, views and replaceRegion over a SHADOW copy (see bench/plugin.py) */
/* (ws-hm-camfix) HM_MSAA_FALLBACK: unset or 1 = a multisample texture the core refuses is made single-sample; 2 = every
 * multisample texture is; 0 = refused as before */
int
hm_msaa_fallback(void)
{
	static int v = -1;

	if (v < 0) {
		const char *e = getenv("HM_MSAA_FALLBACK");

		v = e == NULL || e[0] == '\0' ? 1 : e[0] == '0' ? 0 : e[0] == '2' ? 2 : 1;
	}
	return v;
}


@implementation NamiMetalFence
- (instancetype)initWithDevice:(id<MTLDevice>)device
{
	self = [super init];
	if (self != nil) {
		_device = [device retain];
	}
	return self;
}
- (void)dealloc
{
	[_label release];
	[_device release];
	[super dealloc];
}
- (id<MTLDevice>)device { return _device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label
{
	[label retain];
	[_label release];
	_label = label;
}
@end

static Class
hm_iosurface_shared_event_class(void)
{
	static Class cls;
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		cls = NSClassFromString(@"IOSurfaceSharedEvent");
	});
	return cls;
}

@implementation NamiMetalEvent
- (instancetype)initWithDevice:(id<MTLDevice>)device
{
	return [self initWithDevice:device options:0];
}

- (instancetype)initWithDevice:(id<MTLDevice>)device options:(NSUInteger)options
{
	self = [super init];
	if (self != nil) {
		_device = [device retain];
		_lock = [[NSCondition alloc] init];
		Class iosCls = hm_iosurface_shared_event_class();
		if (iosCls != Nil) {
			const SEL initOptsSel = sel_getUid("initWithOptions:");
			if ([iosCls instancesRespondToSelector:initOptsSel]) {
				_iosEvent = ((id (*)(id, SEL, NSUInteger))objc_msgSend)([iosCls alloc], initOptsSel, options);
			} else {
				_iosEvent = [[iosCls alloc] init];
			}
			if (_iosEvent != nil) {
				const SEL portSel = sel_getUid("eventPort");
				if ([_iosEvent respondsToSelector:portSel]) {
					_eventPort = ((mach_port_t (*)(id, SEL))objc_msgSend)(_iosEvent, portSel);
				}
			}
		}
		if (_iosEvent == nil) {
			_listeners = [[NSMutableArray alloc] init];
		}
	}
	return self;
}

- (instancetype)initWithDevice:(id<MTLDevice>)device machPort:(mach_port_t)machPort
{
	if (machPort == MACH_PORT_NULL) {
		[self release];
		return nil;
	}
	self = [super init];
	if (self != nil) {
		Class iosCls = hm_iosurface_shared_event_class();
		const SEL initPortSel = sel_getUid("initWithMachPort:");
		if (iosCls == Nil || ![iosCls instancesRespondToSelector:initPortSel]) {
			[self release];
			return nil;
		}
		/* -[IOSurfaceSharedEvent initWithMachPort:] takes its own +1 Mach send right and drops it in -dealloc. */
		_iosEvent = ((id (*)(id, SEL, mach_port_t))objc_msgSend)([iosCls alloc], initPortSel, machPort);
		if (_iosEvent == nil) {
			[self release];
			return nil;
		}
		const SEL portSel = sel_getUid("eventPort");
		if ([_iosEvent respondsToSelector:portSel]) {
			_eventPort = ((mach_port_t (*)(id, SEL))objc_msgSend)(_iosEvent, portSel);
		}
		if (_eventPort == MACH_PORT_NULL) {
			[_iosEvent release];
			_iosEvent = nil;
			[self release];
			return nil;
		}
		_device = [device retain];
		_lock = [[NSCondition alloc] init];
	}
	return self;
}

- (instancetype)initWithDevice:(id<MTLDevice>)device sharedEventHandle:(MTLSharedEventHandle *)handle
{
	if (handle == nil) {
		[self release];
		return nil;
	}
	mach_port_t port = MACH_PORT_NULL;
	const SEL portSel = sel_getUid("eventPort");
	if ([handle respondsToSelector:portSel]) {
		port = ((mach_port_t (*)(id, SEL))objc_msgSend)(handle, portSel);
	}
	if (port == MACH_PORT_NULL) {
		[self release];
		return nil;
	}
	self = [self initWithDevice:device machPort:port];
	if (self != nil) {
		NSString *lbl = [handle label];
		if (lbl != nil) {
			_label = [lbl copy];
		}
		const SEL traceSel = sel_getUid("labelTraceID");
		if ([handle respondsToSelector:traceSel]) {
			_labelTraceID = ((uint64_t (*)(id, SEL))objc_msgSend)(handle, traceSel);
		}
	}
	return self;
}

- (void)dealloc
{
	_eventPort = MACH_PORT_NULL;
	[_iosEvent release];
	[_listeners release];
	[_lock release];
	[_label release];
	[_device release];
	[super dealloc];
}

- (id<MTLDevice>)device { return _device; }
- (mach_port_t)eventPort { return _eventPort; }
- (uint64_t)labelTraceID { return _labelTraceID; }
- (id)IOSurfaceSharedEvent { return _iosEvent; }

- (uint64_t)globalTraceObjectID
{
	const SEL sel = sel_getUid("globalTraceObjectID");
	if (_iosEvent != nil && [_iosEvent respondsToSelector:sel]) {
		return ((uint64_t (*)(id, SEL))objc_msgSend)(_iosEvent, sel);
	}
	return 0;
}

- (BOOL)supportsRollback
{
	const SEL sel = sel_getUid("supportsRollback");
	if (_iosEvent != nil && [_iosEvent respondsToSelector:sel]) {
		return ((BOOL (*)(id, SEL))objc_msgSend)(_iosEvent, sel);
	}
	return NO;
}

- (NSString *)label
{
	NSString *r;

	[_lock lock];
	r = [_label retain];
	[_lock unlock];
	return [r autorelease];
}

- (void)setLabel:(NSString *)label
{
	NSString *copy = [label copy];
	NSString *old;

	[_lock lock];
	old = _label;
	_label = copy;
	[_lock unlock];
	[old release];
}

- (uint64_t)signaledValue
{
	if (_iosEvent != nil) {
		return ((uint64_t (*)(id, SEL))objc_msgSend)(_iosEvent, sel_getUid("signaledValue"));
	}
	uint64_t v;

	[_lock lock];
	v = _value;
	[_lock unlock];
	return v;
}

- (void)setSignaledValue:(uint64_t)value { [self hakiosSignal:value]; }

/* the value set (a completing command buffer's signal, or the processor's), the waiters woken, and every listener whose
 * value it reaches called on its own dispatch queue, once */
- (void)hakiosSignal:(uint64_t)value
{
	if (_iosEvent != nil) {
		((void (*)(id, SEL, uint64_t))objc_msgSend)(_iosEvent, sel_getUid("setSignaledValue:"), value);
		return;
	}
	NSMutableArray *due = [NSMutableArray array];

	[_lock lock];
	if (value > _value) {
		_value = value;
	}
	for (NSArray *l in [[_listeners copy] autorelease]) {
		if ([[l objectAtIndex:0] unsignedLongLongValue] <= _value) {
			[due addObject:l];
			[_listeners removeObject:l];
		}
	}
	[_lock broadcast];
	[_lock unlock];
	for (NSArray *l in due) {
		MTLSharedEventListener *listener = [l objectAtIndex:1];
		MTLSharedEventNotificationBlock block = [l objectAtIndex:2];
		dispatch_queue_t q = [listener respondsToSelector:@selector(dispatchQueue)] ? [listener dispatchQueue] : nil;

		[self retain];
		dispatch_async(q != nil ? q : dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
			block((id<MTLSharedEvent>)self, value);
			[self release];
		});
	}
}

- (BOOL)hakiosReached:(uint64_t)value
{
	return [self signaledValue] >= value;
}

- (void)hakiosWaitFor:(uint64_t)value
{
	if (_iosEvent != nil) {
		while (![self waitUntilSignaledValue:value timeoutMS:60000]) {
		}
		return;
	}
	[_lock lock];
	while (_value < value) {
		[_lock wait];
	}
	[_lock unlock];
}

- (BOOL)hakiosWaitFor:(uint64_t)value seconds:(double)seconds
{
	if (_iosEvent != nil) {
		const uint64_t ms = seconds <= 0.0 ? 0 : (uint64_t)(seconds * 1000.0 + 0.5);
		return [self waitUntilSignaledValue:value timeoutMS:ms];
	}
	NSDate *until = [NSDate dateWithTimeIntervalSinceNow:seconds];
	BOOL reached;

	[_lock lock];
	while (_value < value && [_lock waitUntilDate:until]) {
	}
	reached = _value >= value;
	[_lock unlock];
	return reached;
}

- (void)notifyListener:(MTLSharedEventListener *)listener atValue:(uint64_t)value block:(MTLSharedEventNotificationBlock)block
{
	if (block == nil) {
		return;
	}
	if (_iosEvent != nil && _eventPort != MACH_PORT_NULL) {
		const SEL notifySel = sel_getUid("_notifyEventPort:event:atValue:block:");
		if (listener != nil && [listener respondsToSelector:notifySel]) {
			((void (*)(id, SEL, mach_port_t, id, uint64_t, MTLSharedEventNotificationBlock))objc_msgSend)(
			    listener, notifySel, _eventPort, self, value, block);
			return;
		}
		dispatch_queue_t q = [listener respondsToSelector:@selector(dispatchQueue)] ? [listener dispatchQueue] : nil;
		MTLSharedEventNotificationBlock blk = [block copy];
		[self retain];
		dispatch_async(q != nil ? q : dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
			[self hakiosWaitFor:value];
			blk((id<MTLSharedEvent>)self, [self signaledValue]);
			[blk release];
			[self release];
		});
		return;
	}
	BOOL now;

	[_lock lock];
	now = _value >= value;
	if (!now) {
		[_listeners addObject:@[ @(value), listener != nil ? (id)listener : (id)[NSNull null], [[block copy] autorelease] ]];
	}
	[_lock unlock];
	if (now) {
		dispatch_queue_t q = [listener respondsToSelector:@selector(dispatchQueue)] ? [listener dispatchQueue] : nil;
		const uint64_t v = [self signaledValue];

		[self retain];
		dispatch_async(q != nil ? q : dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
			block((id<MTLSharedEvent>)self, v);
			[self release];
		});
	}
}

- (BOOL)waitUntilSignaledValue:(uint64_t)value timeoutMS:(uint64_t)milliseconds
{
	if (_iosEvent != nil) {
		return ((BOOL (*)(id, SEL, uint64_t, uint64_t))objc_msgSend)(
		    _iosEvent, sel_getUid("waitUntilSignaledValue:timeoutMS:"), value, milliseconds);
	}
	NSDate *until = [NSDate dateWithTimeIntervalSinceNow:(double)milliseconds / 1000.0];
	BOOL reached;

	[_lock lock];
	while (_value < value && [_lock waitUntilDate:until]) {
	}
	reached = _value >= value;
	[_lock unlock];
	return reached;
}

- (MTLSharedEventHandle *)newSharedEventHandle
{
	if (_iosEvent == nil || _eventPort == MACH_PORT_NULL) {
		hm_refusal(self, _cmd, "shared event has no backing IOSurfaceSharedEvent Mach port; it returns nil");
		return nil;
	}
	Class hcls = NSClassFromString(@"MTLSharedEventHandle");
	const SEL initEvSel = sel_getUid("initWithSharedEvent:");
	if (hcls != Nil && [hcls instancesRespondToSelector:initEvSel]) {
		/* Stock -[MTLSharedEventHandle initWithSharedEvent:] queries -eventPort (takes +1 send right), -label, and -labelTraceID. */
		return ((MTLSharedEventHandle *(*)(id, SEL, id))objc_msgSend)([hcls alloc], initEvSel, self);
	}
	hm_refusal(self, _cmd, "MTLSharedEventHandle class is unavailable; it returns nil");
	return nil;
}
@end

/* the tight layout's numbers for one level: its rows of blocks, a row's bytes, and where the level starts */
void
hm_tight_level(NSUInteger width, NSUInteger height, NSUInteger levels, unsigned bw, unsigned bh, unsigned bytes, NSUInteger level,
	       NSUInteger *offset, NSUInteger *rowBytes, NSUInteger *rows)
{
	NSUInteger at = 0;

	for (NSUInteger l = 0; l < levels; l++) {
		const NSUInteger w = l < 64 ? MAX(width >> l, (NSUInteger)1) : 1;
		const NSUInteger h = l < 64 ? MAX(height >> l, (NSUInteger)1) : 1;
		const NSUInteger row = (w + bw - 1) / bw * bytes, down = (h + bh - 1) / bh;

		if (l == level) {
			*offset = at;
			*rowBytes = row;
			*rows = down;
			return;
		}
		at += row * down;
	}
	*offset = at;   /* (LEVEL past the last: where the next would start, the whole size) */
	*rowBytes = 0;
	*rows = 0;
}

@implementation NamiMetalTextureLayout
- (instancetype)initWithDescriptor:(MTLTextureDescriptor *)descriptor blockW:(unsigned)bw blockH:(unsigned)bh bytes:(unsigned)bytes
{
	self = [super init];
	if (self != nil) {
		_blockW = bw;
		_blockH = bh;
		_bytes = bytes;
		_width = [descriptor width];
		_height = [descriptor height];
		_levels = MAX([descriptor mipmapLevelCount], (NSUInteger)1);
	}
	return self;
}

- (NSUInteger)size
{
	NSUInteger offset, row, rows;

	hm_tight_level(_width, _height, _levels, _blockW, _blockH, _bytes, _levels, &offset, &row, &rows);
	return offset;
}

- (NSUInteger)alignment { return 64; }
- (void)initializeTextureMemory:(void *)memory { (void)memory; }   /* nothing to set up: the bytes are rows, nothing else */
- (void)finalizeTextureMemory:(void *)memory { (void)memory; }

/* "hakios-tight-v1\0": this layout's name for staged bytes to be checked against (16 bytes, ImageIO keeps them) */
struct hm_watermark { uint64_t a, b; };
- (struct hm_watermark)watermark
{
	struct hm_watermark w = { 0, 0 };   /* (upstream 9fb61a08) plain ATX watermark so every process reads it */
	return w;
}

/* REGION of LEVEL (slice 0, depth 1) between the caller's rows and the tight layout's, in whole blocks either way */
static BOOL
hm_layout_rows(NamiMetalTextureLayout *l, unsigned bw, unsigned bh, unsigned bytes, NSUInteger width, NSUInteger height, NSUInteger levels,
	       NSUInteger slice, NSUInteger level, MTLRegion r, NSUInteger *at, NSUInteger *rowBytes, NSUInteger *rows, NSUInteger *pitch)
{
	NSUInteger offset, row, down;

	(void)l;
	if (slice != 0 || level >= levels || r.origin.z != 0 || r.size.depth != 1 || r.origin.x % bw != 0 || r.origin.y % bh != 0) {
		hm_print("refused: a texture layout's copy of %lux%lu at (%lu, %lu) of level %lu, slice %lu: one slice, depth 1, whole blocks\n",
			 (unsigned long)r.size.width, (unsigned long)r.size.height, (unsigned long)r.origin.x, (unsigned long)r.origin.y,
			 (unsigned long)level, (unsigned long)slice);
		return NO;
	}
	hm_tight_level(width, height, levels, bw, bh, bytes, level, &offset, &row, &down);
	*at = offset + r.origin.y / bh * row + r.origin.x / bw * bytes;
	*rowBytes = (r.size.width + bw - 1) / bw * bytes;
	*rows = (r.size.height + bh - 1) / bh;
	*pitch = row;
	return YES;
}

- (void)copyFromLinearBytes:(const void *)linear linearOffset:(NSUInteger)linearOffset linearBytesPerRow:(NSUInteger)linearBytesPerRow
	linearBytesPerImage:(NSUInteger)linearBytesPerImage toTextureMemory:(void *)memory textureSlice:(NSUInteger)slice
	       textureLevel:(NSUInteger)level textureRegion:(MTLRegion)region
{
	NSUInteger at, rowBytes, rows, pitch;

	(void)linearBytesPerImage;
	if (!hm_layout_rows(self, _blockW, _blockH, _bytes, _width, _height, _levels, slice, level, region, &at, &rowBytes, &rows, &pitch)) return;
	for (NSUInteger r = 0; r < rows; r++) {
		memcpy((uint8_t *)memory + at + r * pitch, (const uint8_t *)linear + linearOffset + r * linearBytesPerRow, rowBytes);
	}
}

- (void)copyFromTextureMemory:(const void *)memory textureSlice:(NSUInteger)slice textureLevel:(NSUInteger)level
		textureRegion:(MTLRegion)region toLinearBytes:(void *)linear linearOffset:(NSUInteger)linearOffset
	    linearBytesPerRow:(NSUInteger)linearBytesPerRow linearBytesPerImage:(NSUInteger)linearBytesPerImage
{
	NSUInteger at, rowBytes, rows, pitch;

	(void)linearBytesPerImage;
	if (!hm_layout_rows(self, _blockW, _blockH, _bytes, _width, _height, _levels, slice, level, region, &at, &rowBytes, &rows, &pitch)) return;
	for (NSUInteger r = 0; r < rows; r++) {
		memcpy((uint8_t *)linear + linearOffset + r * linearBytesPerRow, (const uint8_t *)memory + at + r * pitch, rowBytes);
	}
}
@end

@implementation NamiMetalArgumentEncoder {
	NSMutableDictionary *_nested;   /* (GPU-55 G3.3) @(memberId) -> child HakiosReflBufferBinding */
}
HM_REFUSES_OUT_LOUD

+ (void)load
{
	hm_adopt(self, @protocol(MTLArgumentEncoder), "MTLArgumentEncoder");
}

/* The size and alignment of a member of DATATYPE as the shader's struct has it (Metal's scalar and vector types: a
 * three-component vector takes a four's room), 8 and 8 for a descriptor; NO for a type no table here has.
 * Adapted from hakios-xnu-kernel/graphics/arcturus/runtime/ArcturusEngineCA.m (MIT). */
static BOOL
hm_argument_size(MTLDataType type, NSUInteger *size, NSUInteger *align, BOOL *data)
{
	/* base scalar bytes and component count by MTLDataType, the scalar and vector runs of the enum */
	static const struct { MTLDataType first; unsigned bytes; } runs[] = {
		{ MTLDataTypeFloat, 4 }, { MTLDataTypeHalf, 2 }, { MTLDataTypeInt, 4 }, { MTLDataTypeUInt, 4 },
		{ MTLDataTypeShort, 2 }, { MTLDataTypeUShort, 2 }, { MTLDataTypeChar, 1 }, { MTLDataTypeUChar, 1 },
		{ MTLDataTypeBool, 1 }, { MTLDataTypeLong, 8 }, { MTLDataTypeULong, 8 },
	};

	*data = YES;
	switch (type) {
	case MTLDataTypePointer: case MTLDataTypeTexture: case MTLDataTypeSampler: case MTLDataTypeIndirectCommandBuffer:
	case MTLDataTypeRenderPipeline: case MTLDataTypeComputePipeline: case MTLDataTypeVisibleFunctionTable:
	case MTLDataTypeIntersectionFunctionTable: case MTLDataTypePrimitiveAccelerationStructure:
	case MTLDataTypeInstanceAccelerationStructure:
		*size = 8;
		*align = 8;
		*data = NO;
		return YES;
	default:
		break;
	}
	for (size_t r = 0; r < sizeof(runs) / sizeof(runs[0]); r++) {
		if (type >= runs[r].first && type < runs[r].first + 4) {
			const unsigned comps = (unsigned)(type - runs[r].first) + 1, room = comps == 3 ? 4 : comps;

			*size = *align = runs[r].bytes * room;
			return YES;
		}
	}
	/* float matrices: columns of a float vector of ROWS, a three-row column four floats */
	if (type >= MTLDataTypeFloat2x2 && type <= MTLDataTypeFloat4x4) {
		const unsigned k = (unsigned)(type - MTLDataTypeFloat2x2), cols = 2 + k / 3, rows = 2 + k % 3;

		*align = 4 * (rows == 3 ? 4 : rows);
		*size = *align * cols;
		return YES;
	}
	/* half matrices: columns of a half vector of ROWS, a three-row column four halfs */
	if (type >= MTLDataTypeHalf2x2 && type <= MTLDataTypeHalf4x4) {
		const unsigned k = (unsigned)(type - MTLDataTypeHalf2x2), cols = 2 + k / 3, rows = 2 + k % 3;

		*align = 2 * (rows == 3 ? 4 : rows);
		*size = *align * cols;
		return YES;
	}
	return NO;
}

- (instancetype)initWithDevice:(id)device arguments:(NSArray *)arguments
{
	self = [super init];
	if (self == nil) return nil;
	NSArray *sorted = [arguments sortedArrayUsingComparator:^NSComparisonResult(MTLArgumentDescriptor *a, MTLArgumentDescriptor *b) {
		return [a index] < [b index] ? NSOrderedAscending : [a index] > [b index] ? NSOrderedDescending : NSOrderedSame;
	}];
	NSUInteger widest = 8;

	_device = [device retain];
	_count = [sorted count];
	_ids = calloc(_count + 1, sizeof(NSUInteger));
	_offsets = calloc(_count + 1, sizeof(NSUInteger));
	_lengths = calloc(_count + 1, sizeof(NSUInteger));
	_strides = calloc(_count + 1, sizeof(NSUInteger));
	_data = calloc(_count + 1, sizeof(BOOL));
	for (NSUInteger i = 0; i < _count; i++) {
		MTLArgumentDescriptor *d = sorted[i];
		NSUInteger size = 8, align = 8;
		BOOL data = NO;

		if (!hm_argument_size([d dataType], &size, &align, &data)) {
			hm_print("refused: an argument encoder's member %lu of data type %lu, which no size here is known for; it is laid "
				 "out as a descriptor, eight bytes\n", (unsigned long)[d index], (unsigned long)[d dataType]);
		}
		if ([d dataType] == MTLDataTypeStruct || [d dataType] == MTLDataTypeArray) {
			/* (a struct of numbers: its size is the shader's to know; the block alignment the application gives) */
			align = MAX((NSUInteger)[d constantBlockAlignment], (NSUInteger)1);
		}
		_ids[i] = [d index];
		_offsets[i] = (_length + align - 1) / align * align;
		_lengths[i] = [d arrayLength] != 0 ? [d arrayLength] : 1;
		_strides[i] = (size + align - 1) / align * align;
		_data[i] = data;
		_length = _offsets[i] + _strides[i] * _lengths[i];
		widest = MAX(widest, align);
	}
	_length = (_length + widest - 1) / widest * widest;
	_alignment = widest;
	return self;
}

/* a function's set as its metadata lays it out (hakios_metal_argument_buffer_layout): each member at its own offset,
 * one element each -- the front end reads an array member as members of their own -- and the set eight bytes a member */
- (instancetype)initWithDevice:(id)device ids:(const unsigned *)ids offsets:(const unsigned *)offsets count:(NSUInteger)count
{
	self = [super init];
	if (self == nil) return nil;
	_device = [device retain];
	_count = count;
	_ids = calloc(_count + 1, sizeof(NSUInteger));
	_offsets = calloc(_count + 1, sizeof(NSUInteger));
	_lengths = calloc(_count + 1, sizeof(NSUInteger));
	_strides = calloc(_count + 1, sizeof(NSUInteger));
	_data = calloc(_count + 1, sizeof(BOOL));
	for (NSUInteger i = 0; i < _count; i++) {
		_ids[i] = ids[i];
		_offsets[i] = offsets[i];
		_lengths[i] = 1;
		_strides[i] = 8;
		_length = MAX(_length, (NSUInteger)offsets[i] + 8);
	}
	return self;
}

/* a set as a pipeline's reflection lays it out (HakiosReflBufferBinding): every member's own offset, element size,
 * array length and whether it is a number, and the set's size and alignment as the shader has them */
- (instancetype)initWithDevice:(id)device ids:(const NSUInteger *)ids offsets:(const NSUInteger *)offsets strides:(const NSUInteger *)strides
			lengths:(const NSUInteger *)lengths data:(const BOOL *)data count:(NSUInteger)count length:(NSUInteger)length
		      alignment:(NSUInteger)alignment
{
	self = [super init];
	if (self == nil) return nil;
	_device = [device retain];
	_count = count;
	_ids = calloc(_count + 1, sizeof(NSUInteger));
	_offsets = calloc(_count + 1, sizeof(NSUInteger));
	_lengths = calloc(_count + 1, sizeof(NSUInteger));
	_strides = calloc(_count + 1, sizeof(NSUInteger));
	_data = calloc(_count + 1, sizeof(BOOL));
	for (NSUInteger i = 0; i < _count; i++) {
		_ids[i] = ids[i];
		_offsets[i] = offsets[i];
		_strides[i] = strides[i] != 0 ? strides[i] : 8;
		_lengths[i] = lengths[i] != 0 ? lengths[i] : 1;
		_data[i] = data[i];
		_length = MAX(_length, _offsets[i] + _strides[i] * _lengths[i]);
	}
	_alignment = MAX(alignment, (NSUInteger)8);
	_length = MAX(_length, length);
	_length = (_length + _alignment - 1) / _alignment * _alignment;
	snprintf(_source, sizeof(_source), "a pipeline's reflection");
	return self;
}

- (void)dealloc
{
	free(_ids);
	free(_offsets);
	free(_lengths);
	free(_strides);
	free(_data);
	[_nested release];
	[_buffer release];
	[_label release];
	[_device release];
	[super dealloc];
}

- (id<MTLDevice>)device { return _device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { [label retain]; [_label release]; _label = label; }
- (void)hakiosSetSource:(const char *)source { snprintf(_source, sizeof(_source), "%s", source); }
- (NSUInteger)encodedLength { return _length; }
- (NSUInteger)alignment { return _alignment != 0 ? _alignment : 8; }

- (void)setArgumentBuffer:(id)buffer offset:(NSUInteger)offset
{
	[buffer retain];
	[_buffer release];
	_buffer = buffer;
	_base = offset;
}

- (void)setArgumentBuffer:(id)buffer startOffset:(NSUInteger)startOffset arrayElement:(NSUInteger)arrayElement
{
	[self setArgumentBuffer:buffer offset:startOffset + arrayElement * _length];
}

/* the bytes of member ID's element ELEMENT in the buffer set above, or NULL (said once) */
- (uint64_t *)hakiosSlot:(NSUInteger)index element:(NSUInteger)element isData:(BOOL)isData
{
	if (_buffer == nil) {
		HM_ONCE("an argument encoder was given a member before an argument buffer; nothing is written\n");
		return NULL;
	}
	const NSUInteger bufLen = [(id<MTLBuffer>)_buffer length];
	uint8_t *contents = (uint8_t *)[(id<MTLBuffer>)_buffer contents];
	if (contents == NULL) {
		return NULL;
	}
	for (NSUInteger i = 0; i < _count; i++) {
		if (index >= _ids[i] && index < _ids[i] + _lengths[i]) {
			const NSUInteger rel = (index - _ids[i]) + element;
			if (rel >= _lengths[i]) return NULL;
			if (_strides[i] != 0 && rel > NSUIntegerMax / _strides[i]) return NULL;
			const NSUInteger elemOff = _strides[i] * rel;
			if (_base > bufLen || _offsets[i] > bufLen - _base) return NULL;
			const NSUInteger start = _base + _offsets[i];
			if (elemOff > bufLen - start) return NULL;
			const NSUInteger at = start + elemOff;
			const NSUInteger need = isData ? _strides[i] : (NSUInteger)sizeof(uint64_t);
			if (need > bufLen - at) return NULL;
			return (uint64_t *)(contents + at);
		}
	}
	{
		/* which encoder: where its layout came from and the ids it has, so that a member missing from it is told from a
		 * member missing from the function's own set */
		char ids[160] = "";
		size_t n = 0;

		for (NSUInteger i = 0; i < _count && n < sizeof(ids); i++) {
			n += (size_t)snprintf(ids + n, sizeof(ids) - n, "%s%lu", i ? "," : "", (unsigned long)_ids[i]);
		}
		hm_print("refused: an argument encoder's member %lu, which its layout has not got (ids %s, from %s); nothing is written\n",
			 (unsigned long)index, ids, _source[0] ? _source : "a descriptor array");
	}
	return NULL;
}

- (void)setBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	uint64_t *w = [self hakiosSlot:index element:0 isData:NO];
	if (w != NULL) *w = buffer != nil ? [(id<MTLBuffer>)buffer gpuAddress] + offset : 0;
}

- (void)setBuffers:(const id *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) [self setBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
}

- (void)setTexture:(id)texture atIndex:(NSUInteger)index
{
	uint64_t *w = [self hakiosSlot:index element:0 isData:NO];
	if (w != NULL) *w = texture != nil ? [(id<MTLTexture>)texture gpuResourceID]._impl : 0;
}

- (void)setTextures:(const id *)textures withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) [self setTexture:textures[i] atIndex:range.location + i];
}

- (void)setSamplerState:(id)sampler atIndex:(NSUInteger)index
{
	uint64_t *w = [self hakiosSlot:index element:0 isData:NO];
	if (w != NULL) *w = sampler != nil ? [(id<MTLSamplerState>)sampler gpuResourceID]._impl : 0;
}

- (void)setSamplerStates:(const id *)samplers withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) [self setSamplerState:samplers[i] atIndex:range.location + i];
}

- (void)setVisibleFunctionTable:(id<MTLVisibleFunctionTable>)visibleFunctionTable atIndex:(NSUInteger)index
{
	uint64_t *w = [self hakiosSlot:index element:0 isData:NO];
	if (w != NULL) *w = visibleFunctionTable != nil ? [visibleFunctionTable gpuResourceID]._impl : 0;
}

- (void)setVisibleFunctionTables:(const id<MTLVisibleFunctionTable> *)visibleFunctionTables withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setVisibleFunctionTable:visibleFunctionTables[i] atIndex:range.location + i];
	}
}

/* (GPU-55 G3.4) Indirect command buffer descriptor slots in argument buffers */
- (void)setIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)indirectCommandBuffer atIndex:(NSUInteger)index
{
	uint64_t *w = [self hakiosSlot:index element:0 isData:NO];
	if (w != NULL) *w = indirectCommandBuffer != nil ? [indirectCommandBuffer gpuResourceID]._impl : 0;
}

- (void)setIndirectCommandBuffers:(const id<MTLIndirectCommandBuffer> *)buffers withRange:(NSRange)range
{
	if (buffers == NULL) return;
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setIndirectCommandBuffer:buffers[i] atIndex:range.location + i];
	}
}

/* where the number with [[id(INDEX)]] lies in the set: the shader reads it there (the set is bound whole for it) */
- (void *)constantDataAtIndex:(NSUInteger)index
{
	for (NSUInteger i = 0; i < _count; i++) {
		if (index >= _ids[i] && index < _ids[i] + _lengths[i] && !_data[i]) {
			hm_print("refused: -[MTLArgumentEncoder constantDataAtIndex:%lu]: the member is a descriptor, not a number; it "
				 "returns NULL\n", (unsigned long)index);
			return NULL;
		}
	}
	return [self hakiosSlot:index element:0 isData:YES];
}

- (void)hakiosSetNested:(id)binding atIndex:(NSUInteger)index
{
	if (binding == nil) return;
	if (_nested == nil) _nested = [[NSMutableDictionary alloc] init];
	_nested[@(index)] = binding;
}

- (id)newArgumentEncoderForBufferAtIndex:(NSUInteger)index
{
	id child = _nested != nil ? _nested[@(index)] : nil;
	if (child != nil) {
		SEL makeEnc = sel_getUid("hakiosEncoderWithDevice:");
		if ([child respondsToSelector:makeEnc]) {
			id enc = ((id (*)(id, SEL, id))objc_msgSend)(child, makeEnc, _device);
			if (enc != nil) {
				char src[96];
				snprintf(src, sizeof(src), "nested buffer %lu of %s", (unsigned long)index,
					 _source[0] ? _source : "an argument encoder");
				[enc hakiosSetSource:src];
				return enc;
			}
		}
	}
	hm_print("refused: a nested argument encoder (member %lu, from %s): no nested argument buffer layout at this index; it returns nil\n",
		 (unsigned long)index, _source[0] ? _source : "a descriptor array");
	return nil;
}
@end

/*
 * (GPU-49 B13) HM_HEAP_REUSE=0|1: whether a resource counted against a heap gives its size back when it goes (and names the
 * heap in -heap). Default: 1, but 0 in backboardd. CoreAnimation asks its transient surface heap first and the device only when
 * the heap says nil. Its own surfaces it pools; a heap's it destroys after the frame. While each resource here is an
 * allocation of its own, a heap that never fills makes a new texture for every pass, where a full one leaves CA its pool.
 * (The same was measured on the davinci port, hakios-xnu-kernel-davinci 9c7b4fad.)
 */
static int
hm_heap_reuse_on(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("HM_HEAP_REUSE");

		on = e != NULL && e[0] != 0 ? atoi(e) != 0 : strcmp(getprogname(), "backboardd") != 0;
	}
	return on;
}
/* counted resources made, refused because the heap was full, sizes given back (HM_POOL_LOG prints them) */
static unsigned long long hm_heap_counts[3];
unsigned long long hm_textures_made;   /* every -newTextureWithDescriptor: of the device, a heap's among them */
int
hm_heap_counted(unsigned long long out[3])
{
	for (int i = 0; i < 3; i++) out[i] = __atomic_load_n(&hm_heap_counts[i], __ATOMIC_RELAXED);
	return hm_heap_reuse_on();
}

@implementation NamiMetalHeap

- (NSUInteger)allocatedSize { return [_descriptor size]; }
/* MPS asks a heap Apple's SPI (-protectionOptions first, which raised and took mediaserverd down once heaps were sized
 * and made): what MTLHeapSPI declares is answered or named by the forwarding below, never an unrecognized selector */
HM_REFUSES_OUT_LOUD

- (instancetype)initWithDevice:(id)device descriptor:(MTLHeapDescriptor *)descriptor
{
	if (objc_getProtocol("MTLHeapSPI") != NULL) {
		hm_adopt([self class], objc_getProtocol("MTLHeapSPI"), "MTLHeapSPI");
	}
	self = [super init];
	if (self != nil) {
		_device = [device retain];
		_descriptor = [descriptor copy];
		if ([_descriptor type] == MTLHeapTypePlacement && [_descriptor size] > 0) {
			/* (GPU-55 G2.5) Placement heaps own a single backing GPU BO of descriptor.size so sub-allocated
			 * buffers and textures alias explicit offsets with shared GPU IOVA and CPU mapping. */
			_memory = hakios_metal_buffer_new([(NamiMetalDevice *)_device hakiosDevice], (uint64_t)[_descriptor size]);
			if (_memory == NULL) {
				hm_print("refused: a placement heap of %lu bytes: %s; it returns nil\n",
					 (unsigned long)[_descriptor size], hakios_metal_error());
				[self release];
				return nil;
			}
		}
	}
	return self;
}
- (void)dealloc
{
	if (_memory != NULL) hakios_metal_buffer_free(_memory);   /* (a texture in it retains the heap: none is left) */
	free(_taken);
	[_descriptor release];
	[_label release];
	[_device release];
	[super dealloc];
}
- (id<MTLDevice>)device { return _device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { [label retain]; [_label release]; _label = label; }
- (MTLStorageMode)storageMode { return [_descriptor storageMode]; }
- (MTLCPUCacheMode)cpuCacheMode { return [_descriptor cpuCacheMode]; }
- (MTLHazardTrackingMode)hazardTrackingMode { return [_descriptor hazardTrackingMode]; }
- (MTLResourceOptions)resourceOptions { return [_descriptor resourceOptions]; }
- (MTLHeapType)type { return [_descriptor type]; }
- (NSUInteger)protectionOptions { return 0; }   /* no protected memory on this port, as a texture answers */
- (NSUInteger)size { return [_descriptor size]; }
- (NSUInteger)hakiosTaken   /* (under _lock) */
{
	NSUInteger bytes = 0;

	for (unsigned i = 0; i < _takenCount; i++) bytes += _taken[i].bytes;
	return bytes;
}
- (NSUInteger)usedSize
{
	os_unfair_lock_lock(&_lock);
	const NSUInteger bytes = _used + [self hakiosTaken];
	os_unfair_lock_unlock(&_lock);
	return bytes;
}
- (NSUInteger)currentAllocatedSize { return [_descriptor size]; }
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment
{
	NSUInteger size = [_descriptor size];
	if ([_descriptor type] == MTLHeapTypePlacement) {
		return size;
	}
	NSUInteger aligned = [self usedSize];

	if (alignment > 1 && (alignment & (alignment - 1)) == 0) {
		if (aligned > NSUIntegerMax - (alignment - 1)) {
			return 0;
		}
		aligned = (aligned + alignment - 1) & ~(alignment - 1);
	}
	return size > aligned ? size - aligned : 0;
}
- (uint64_t)gpuAddress
{
	os_unfair_lock_lock(&_lock);
	const uint64_t addr = _memory != NULL ? hakios_metal_buffer_gpu_address(_memory) : 0;
	os_unfair_lock_unlock(&_lock);
	return addr;
}
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { (void)state; return MTLPurgeableStateNonVolatile; }

/* a resource from the budget: the device's own allocation, refused (nil) when it would overrun the heap, as Metal's is */
- (id)hakiosCounted:(id)resource
{
	NSUInteger size = resource != nil ? [(id<MTLResource>)resource allocatedSize] : 0;
	const NSUInteger cap = [_descriptor size];

	if (resource == nil) return nil;
	os_unfair_lock_lock(&_lock);
	const NSUInteger cur = _used + [self hakiosTaken];
	const BOOL fits = size <= cap && cur <= cap - size;
	if (fits) _used += size;
	os_unfair_lock_unlock(&_lock);
	__atomic_fetch_add(&hm_heap_counts[fits ? 0 : 1], 1, __ATOMIC_RELAXED);
	if (!fits) {
		[resource release];
		return nil;
	}
	if (!hm_heap_reuse_on()) return resource;   /* its -heap stays nil and its size stays used */
	if ([resource isKindOfClass:[NamiMetalBuffer class]]) {
		[(NamiMetalBuffer *)resource hakiosSetCountedHeap:self bytes:size];
	} else if ([resource isKindOfClass:[NamiMetalTexture class]]) {
		[(NamiMetalTexture *)resource hakiosSetCountedHeap:self bytes:size];
	}
	return resource;
}

- (void)hakiosReleaseCounted:(NSUInteger)bytes
{
	os_unfair_lock_lock(&_lock);
	_used = _used >= bytes ? _used - bytes : 0;
	os_unfair_lock_unlock(&_lock);
	__atomic_fetch_add(&hm_heap_counts[2], 1, __ATOMIC_RELAXED);
}
/* (USR-12) HM_HEAP_ALIAS=1 (default): a kernel's temporary texture made from a private heap lies in the heap's memory, and
 * after -makeAliasable another may lie over it. Espresso's MPSEngine makes one heap for all blobs of a colour of its
 * graph and sends -makeAliasable to each texture whose -heap is not nil: with an allocation each, a network held the sum
 * of its blobs, not the largest. 0: every resource its own allocation, as before. Only what a kernel stores to and
 * nothing draws into; anything else a heap is asked for keeps its own allocation. */
static int
hm_heap_alias_on(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("HM_HEAP_ALIAS");

		on = e == NULL || e[0] == 0 || atoi(e) != 0;
	}
	return on;
}
/* *REFUSED: the heap has no room for it (Metal's nil); else nil means "not one for the heap's memory" */
- (id)hakiosResident:(MTLTextureDescriptor *)d refused:(BOOL *)refused
{
	const MTLTextureUsage usage = [d usage] & ~(MTLTextureUsage)(MTLTextureUsagePixelFormatView | 0x30000);
	const MTLTextureType type = [d textureType];
	hakios_metal_texture *texture = NULL;
	NSUInteger bytes, at = 0;
	uint64_t took = 0;
	unsigned slot = 0;

	*refused = NO;
	if (!hm_heap_alias_on() || d == nil || [_descriptor type] != MTLHeapTypeAutomatic || [_descriptor storageMode] != MTLStorageModePrivate ||
	    (type != MTLTextureType2DArray && type != MTLTextureType2D) || (usage & MTLTextureUsageShaderWrite) == 0 ||
	    (usage & ~(MTLTextureUsage)(MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite)) != 0 || [d mipmapLevelCount] != 1 ||
	    [d sampleCount] != 1 || [d depth] != 1 || (type == MTLTextureType2D && [d arrayLength] != 1) ||
	    [d swizzle].red != MTLTextureSwizzleRed || [d swizzle].green != MTLTextureSwizzleGreen ||
	    [d swizzle].blue != MTLTextureSwizzleBlue || [d swizzle].alpha != MTLTextureSwizzleAlpha) {
		return nil;
	}
	bytes = [_device heapTextureSizeAndAlignWithDescriptor:d].size;
	if (bytes == 0) return nil;
	bytes = (bytes + 4095) & ~(NSUInteger)4095;

	os_unfair_lock_lock(&_lock);
	for (slot = 0; slot < _takenCount && _taken[slot].at - at < bytes; slot++) {
		at = _taken[slot].at + _taken[slot].bytes;
	}
	if (at + bytes > [_descriptor size] || _used + [self hakiosTaken] + bytes > [_descriptor size]) {
		*refused = YES;
		goto out;
	}
	if (_takenCount == _takenRoom) {
		struct hm_heap_range *more = realloc(_taken, (_takenRoom + 16) * sizeof *more);

		if (more == NULL) goto out;
		_taken = more;
		_takenRoom += 16;
	}
	if (_memory == NULL) {
		_memory = hakios_metal_buffer_new([(NamiMetalDevice *)_device hakiosDevice], (uint64_t)[_descriptor size]);
		if (_memory == NULL) goto out;   /* (too large in one piece: its own allocation is tried) */
	}
	texture = hakios_metal_texture_new_in_heap(_memory, (uint64_t)at, (unsigned)type, (unsigned)[d pixelFormat], (unsigned)[d width],
						   (unsigned)[d height], (unsigned)[d arrayLength], (unsigned)usage, &took);
	if (texture != NULL) {
		memmove(_taken + slot + 1, _taken + slot, (_takenCount - slot) * sizeof *_taken);
		_taken[slot] = (struct hm_heap_range){ at, bytes };
		_takenCount++;
		_residents++;
	} else if (_residents == 0) {
		hakios_metal_buffer_free(_memory);
		_memory = NULL;
	}
out:
	os_unfair_lock_unlock(&_lock);
	if (texture == NULL) return nil;
	HM_ONCE("a heap of %lu bytes holds its textures in its own memory (HM_HEAP_ALIAS)\n", (unsigned long)[_descriptor size]);

	NamiMetalTexture *made = [[NamiMetalTexture alloc] initWithHakiosDevice:(NamiMetalDevice *)_device texture:texture descriptor:d usage:usage];

	if (made == nil) {
		[self hakiosRelease:at taken:YES gone:YES];
		return nil;
	}
	[made hakiosSetHeap:self offset:at bytes:bytes];
	return made;
}
/* a resource's bytes at OFFSET are free again (TAKEN: they were not yet), and the resource is GONE. A command buffer still
 * using them keeps the memory, and runs before any that uses the next resource there. */
- (void)hakiosRelease:(NSUInteger)offset taken:(BOOL)taken gone:(BOOL)gone
{
	hakios_metal_buffer *memory = NULL;
	const BOOL isPlacement = [_descriptor type] == MTLHeapTypePlacement;

	os_unfair_lock_lock(&_lock);
	if (!isPlacement) {
		for (unsigned i = 0; taken && i < _takenCount; i++) {
			if (_taken[i].at == offset) {
				memmove(_taken + i, _taken + i + 1, (_takenCount - i - 1) * sizeof *_taken);
				_takenCount--;
				break;
			}
		}
		if (gone && _residents > 0 && --_residents == 0) {
			memory = _memory;
			_memory = NULL;
		}
	} else if (gone && _residents > 0) {
		_residents--;
	}
	os_unfair_lock_unlock(&_lock);
	if (memory != NULL) hakios_metal_buffer_free(memory);
}
- (id)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options
{
	/* (USR-12 / GPU-55 G2.5) Automatic-heap buffers stay individually sized via hakiosCounted: so Espresso/MPS
	 * private heaps do not eagerly commit full descriptor.size BOs or mix 64 B buffer slots into hakiosResident:'s
	 * 4 KiB-aligned texture free-list. Placement heaps use newBufferWithLength:options:offset: directly on _memory. */
	return [self hakiosCounted:[_device newBufferWithLength:length options:options]];
}
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
{
	BOOL refused;
	id resident = [self hakiosResident:descriptor refused:&refused];

	if (resident != nil || refused) return resident;
	return [self hakiosCounted:[_device newTextureWithDescriptor:descriptor]];
}
/* (GPU-55 G2.5) Real placement heap buffer sub-allocation aliasing [offset, offset + length) of _memory. */
- (id)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options offset:(NSUInteger)offset
{
	const NSUInteger cap = [_descriptor size];
	if ([_descriptor type] != MTLHeapTypePlacement || _memory == NULL || length == 0) {
		hm_print("refused: placement buffer of %lu bytes at offset %lu on %s heap of %lu bytes; it returns nil\n",
			 (unsigned long)length, (unsigned long)offset,
			 [_descriptor type] == MTLHeapTypePlacement ? "placement" : "non-placement", (unsigned long)cap);
		return nil;
	}
	const MTLSizeAndAlign sa = [_device heapBufferSizeAndAlignWithLength:length options:options];
	const NSUInteger align = sa.align != 0 ? sa.align : 64;
	if ((offset % align) != 0 || offset > cap || length > cap - offset) {
		hm_print("refused: placement buffer of %lu bytes at offset %lu (align %lu) outside heap of %lu bytes; it returns nil\n",
			 (unsigned long)length, (unsigned long)offset, (unsigned long)align, (unsigned long)cap);
		return nil;
	}
	hakios_metal_buffer *sub = hakios_metal_buffer_new_in_heap(_memory, (uint64_t)offset, (uint64_t)length);
	if (sub == NULL) {
		hm_print("refused: placement buffer of %lu bytes at offset %lu: %s; it returns nil\n",
			 (unsigned long)length, (unsigned long)offset, hakios_metal_error());
		return nil;
	}
	os_unfair_lock_lock(&_lock);
	_residents++;
	os_unfair_lock_unlock(&_lock);
	NamiMetalBuffer *made = [[NamiMetalBuffer alloc] initWithHakiosDevice:(NamiMetalDevice *)_device
								   heapBuffer:sub heap:self offset:offset bytes:sa.size ? sa.size : length];
	if (made == nil) {
		hakios_metal_buffer_free(sub);
		[self hakiosRelease:offset taken:NO gone:YES];
		return nil;
	}
	return made;
}
- (id)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options atOffset:(NSUInteger)offset
{
	return [self newBufferWithLength:length options:options offset:offset];
}
- (id)hakiosBufferFromDescriptor:(id)descriptor placed:(BOOL)placed offset:(NSUInteger)offset
{
	if (descriptor == nil) {
		return nil;
	}
	SEL sLen = sel_getUid("length"), sOpts = sel_getUid("resourceOptions"), sNoCopy = sel_getUid("noCopy"),
	    sSurf = sel_getUid("iosurface");
	if (![descriptor respondsToSelector:sLen]) {
		hm_print("refused: heap buffer descriptor %s does not respond to -length; it returns nil\n",
			 class_getName(object_getClass(descriptor)));
		return nil;
	}
	if ([descriptor respondsToSelector:sNoCopy] && ((BOOL (*)(id, SEL))objc_msgSend)(descriptor, sNoCopy)) {
		hm_print("refused: noCopy buffer descriptor on heap is not served; it returns nil\n");
		return nil;
	}
	if ([descriptor respondsToSelector:sSurf] && ((void *(*)(id, SEL))objc_msgSend)(descriptor, sSurf) != NULL) {
		hm_print("refused: IOSurface-backed buffer descriptor on heap is not served; it returns nil\n");
		return nil;
	}
	NSUInteger length = ((NSUInteger (*)(id, SEL))objc_msgSend)(descriptor, sLen);
	MTLResourceOptions options = [descriptor respondsToSelector:sOpts] ?
		((MTLResourceOptions (*)(id, SEL))objc_msgSend)(descriptor, sOpts) : MTLResourceStorageModeShared;
	return placed ? [self newBufferWithLength:length options:options offset:offset] :
			[self newBufferWithLength:length options:options];
}
- (id)newBufferWithDescriptor:(id)descriptor
{
	return [self hakiosBufferFromDescriptor:descriptor placed:NO offset:0];
}
- (id)newBufferWithDescriptor:(id)descriptor offset:(NSUInteger)offset
{
	return [self hakiosBufferFromDescriptor:descriptor placed:YES offset:offset];
}
/* (GPU-55 G2.5) Real placement heap texture sub-allocation aliasing [offset, offset + sa.size) of _memory. */
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor offset:(NSUInteger)offset
{
	const NSUInteger cap = [_descriptor size];
	if (descriptor == nil || [_descriptor type] != MTLHeapTypePlacement || _memory == NULL) {
		hm_print("refused: placement texture at offset %lu on %s heap of %lu bytes; it returns nil\n",
			 (unsigned long)offset, [_descriptor type] == MTLHeapTypePlacement ? "placement" : "non-placement", (unsigned long)cap);
		return nil;
	}
	const MTLSizeAndAlign sa = [_device heapTextureSizeAndAlignWithDescriptor:descriptor];
	const NSUInteger align = sa.align != 0 ? sa.align : 4096;
	if (sa.size == 0 || (offset % align) != 0 || offset > cap || sa.size > cap - offset) {
		hm_print("refused: placement texture of %lu bytes at offset %lu (align %lu) outside heap of %lu bytes; it returns nil\n",
			 (unsigned long)sa.size, (unsigned long)offset, (unsigned long)align, (unsigned long)cap);
		return nil;
	}
	MTLTextureUsage usage = [descriptor usage] & ~(MTLTextureUsage)(MTLTextureUsagePixelFormatView | 0x30000);
	const MTLTextureType type = [descriptor textureType];
	const BOOL isDepth = [descriptor pixelFormat] == MTLPixelFormatDepth32Float ||
			     [descriptor pixelFormat] == MTLPixelFormatDepth32Float_Stencil8 ||
			     [descriptor pixelFormat] == (MTLPixelFormat)255 ||
			     [descriptor pixelFormat] == MTLPixelFormatDepth16Unorm ||
			     [descriptor pixelFormat] == MTLPixelFormatStencil8;
	if (usage == MTLTextureUsageUnknown) {
		usage = isDepth || type == MTLTextureType2DMultisample || type == MTLTextureType2DMultisampleArray
			    ? MTLTextureUsageRenderTarget : MTLTextureUsageShaderRead;
	}
	if (type == MTLTextureType2DMultisample || type == MTLTextureType2DMultisampleArray) {
		usage &= ~(MTLTextureUsage)MTLTextureUsageShaderWrite;
	}
	const unsigned layers = type == MTLTextureType2DArray || type == MTLTextureType1DArray || type == MTLTextureType2DMultisampleArray
				    ? (unsigned)[descriptor arrayLength] :
				type == MTLTextureTypeCubeArray ? (unsigned)[descriptor arrayLength] * 6 :
				type == MTLTextureTypeCube ? 6 :
				type == MTLTextureType3D ? (unsigned)[descriptor depth] : 1;
	uint64_t took = 0;
	hakios_metal_texture *texture = hakios_metal_texture_new_in_heap_full(
		_memory, (uint64_t)offset, (unsigned)type, (unsigned)[descriptor pixelFormat],
		(unsigned)[descriptor width], (unsigned)[descriptor height], layers,
		(unsigned)[descriptor mipmapLevelCount], (unsigned)[descriptor sampleCount],
		(unsigned)usage, &took);
	if (texture == NULL) {
		hm_print("refused: placement texture (%lux%lu, fmt %lu, type %lu) at offset %lu: %s; it returns nil\n",
			 (unsigned long)[descriptor width], (unsigned long)[descriptor height],
			 (unsigned long)[descriptor pixelFormat], (unsigned long)type, (unsigned long)offset, hakios_metal_error());
		return nil;
	}
	os_unfair_lock_lock(&_lock);
	_residents++;
	os_unfair_lock_unlock(&_lock);
	NamiMetalTexture *made = [[NamiMetalTexture alloc] initWithHakiosDevice:(NamiMetalDevice *)_device texture:texture descriptor:descriptor usage:usage];
	if (made == nil) {
		[self hakiosRelease:offset taken:NO gone:YES];
		return nil;
	}
	[made hakiosSetHeap:self offset:offset bytes:(NSUInteger)(took ? took : sa.size)];
	return made;
}
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor atOffset:(NSUInteger)offset
{
	return [self newTextureWithDescriptor:descriptor offset:offset];
}
/* acceleration structures belong to ray tracing, which this GPU's path does not have (the device has none either) */
- (id)newAccelerationStructureWithSize:(NSUInteger)size { (void)size; return [self hakiosNoRayTracing]; }
- (id)newAccelerationStructureWithDescriptor:(MTLAccelerationStructureDescriptor *)d { (void)d; return [self hakiosNoRayTracing]; }
- (id)newAccelerationStructureWithSize:(NSUInteger)size offset:(NSUInteger)offset { (void)size; (void)offset; return [self hakiosNoRayTracing]; }
- (id)newAccelerationStructureWithDescriptor:(MTLAccelerationStructureDescriptor *)d offset:(NSUInteger)offset
{
	(void)d; (void)offset;
	return [self hakiosNoRayTracing];
}
- (id)hakiosNoRayTracing
{
	hm_print("refused: an acceleration structure from a heap: no ray tracing on this GPU's path; it returns nil\n");
	return nil;
}
@end

/* ============================================================================================================
 * The buffer: hakios-metal's GPU memory with its CPU mapping
 * ============================================================================================================ */

@implementation NamiMetalBuffer

/* Conformance is a static property of the class and callers test it (MPS tests the command buffer's before anything
 * else); it is declared for the one protocol this class does answer. */
+ (void)load
{
	hm_adopt(self, @protocol(MTLBuffer), "MTLBuffer");
}

HM_REFUSES_OUT_LOUD

- (instancetype)initWithHakiosDevice:(NamiMetalDevice *)device length:(NSUInteger)length
{
	self = [super init];
	if (self == nil) {
		return nil;
	}
	static uint32_t hmBufFailTotal = 0, hmBufFailStreak = 0;
	_buffer = hakios_metal_buffer_new([device hakiosDevice], length);
	if (_buffer == NULL) {
		uint32_t tot = __atomic_add_fetch(&hmBufFailTotal, 1, __ATOMIC_RELAXED);
		uint32_t stk = __atomic_add_fetch(&hmBufFailStreak, 1, __ATOMIC_RELAXED);
		if (tot <= 8 || (tot <= 4096 && (tot & (tot - 1)) == 0) || (tot % 65536) == 0) {
			hm_print("refused: a buffer of %lu bytes (#%u): %s\n", (unsigned long)length, tot, hakios_metal_error());
		}
		if (stk >= 64) {
			usleep(1000);
		}
		[self release];
		return nil;
	}
	__atomic_store_n(&hmBufFailStreak, 0, __ATOMIC_RELAXED);
	_device = [device retain];
	return self;
}

- (void)dealloc
{
	if (_buffer != NULL) {
		hakios_metal_buffer_free(_buffer);   /* a command buffer still using it keeps its own reference */
	}
	if (_iosurface != NULL) {
		CFRelease(_iosurface);
	}
	if (_heap != nil) {
		if (_heapResident) {
			const BOOL taken = !_heapAliasable && [_heap type] == MTLHeapTypeAutomatic;
			[_heap hakiosRelease:_heapOffset taken:taken gone:YES];
		} else {
			[_heap hakiosReleaseCounted:_heapBytes];
		}
		[_heap release];
	}
	free(_callerBase);
	if (_deallocator != nil) {
		_deallocator(_callerBytes, _callerLength);
		[_deallocator release];
	}
	[_device release];
	[super dealloc];
}

- (instancetype)initWithHakiosDevice:(NamiMetalDevice *)device existingBuffer:(hakios_metal_buffer *)buf callerBytes:(void *)bytes length:(NSUInteger)length writable:(BOOL)writable
{
	self = [super init];
	if (self == nil) return nil;
	_buffer = buf;
	_device = [device retain];
	_callerBytes = bytes;
	_callerLength = length;
	_callerWritable = writable;
	_zeroCopy = YES;
	return self;
}

- (instancetype)initWithHakiosDevice:(NamiMetalDevice *)device heapBuffer:(hakios_metal_buffer *)buf heap:(NamiMetalHeap *)heap offset:(NSUInteger)offset bytes:(NSUInteger)bytes
{
	self = [super init];
	if (self == nil) return nil;
	_buffer = buf;
	_device = [device retain];
	_heap = [heap retain];
	_heapOffset = offset;
	_heapBytes = bytes;
	_heapResident = YES;
	return self;
}

- (instancetype)initWithHakiosDevice:(NamiMetalDevice *)device iosurface:(IOSurfaceRef)surface buffer:(hakios_metal_buffer *)buf
{
	self = [super init];
	if (self == nil) return nil;
	_buffer = buf;
	_device = [device retain];
	if (surface != NULL) {
		CFRetain(surface);
		_iosurface = surface;
	}
	_zeroCopy = YES;
	return self;
}

- (IOSurfaceRef)iosurface { return _iosurface; }

- (void)hakiosSetDeallocator:(void (^)(void *, NSUInteger))deallocator bytes:(void *)bytes length:(NSUInteger)length
{
	_deallocator = deallocator != nil ? [deallocator copy] : nil;
	_callerBytes = bytes;
	_callerLength = length;
	_callerWritable = hm_probe_writable(bytes, length);
}

- (void)hakiosSetCountedHeap:(NamiMetalHeap *)heap bytes:(NSUInteger)bytes
{
	[heap retain];
	[_heap release];
	_heap = heap;
	_heapOffset = 0;
	_heapBytes = bytes;
	_heapResident = NO;
}
- (NSUInteger)hakiosHeapBytes    { return _heapBytes; }
- (BOOL)hakiosHeapResident       { return _heapResident; }

- (BOOL)hakiosHasCallerBytes { return !_zeroCopy && _callerBytes != NULL && _callerLength != 0 && _callerWritable; }

- (void)hakiosIncInflight
{
	os_unfair_lock_lock(&_syncLock);
	_gpuInflight++;
	os_unfair_lock_unlock(&_syncLock);
}

/* (GPU-49 B10) A no-copy buffer the kernel would not map is a copy, and command buffers using it overlap: the caller
 * writes its bytes for the next one while the GPU still writes this one's. So neither side's bytes are copied whole over
 * the other's: against the bytes both last agreed on, what the caller changed goes in, what the GPU changed comes out.
 * (Both under _syncLock.) */
- (void)hakiosTakeCallerBytes
{
	uint8_t *g = (uint8_t *)hakios_metal_buffer_contents(_buffer);
	const uint8_t *from = (const uint8_t *)_callerBytes;

	if (g == NULL) return;
	if (_callerBase == NULL) {
		_callerBase = malloc(_callerLength);
		if (_callerBase != NULL) memcpy(_callerBase, from, _callerLength);
		if (_callerBase != NULL || _gpuInflight <= 1) memcpy(g, from, _callerLength);
		return;
	}
	for (NSUInteger at = 0; at < _callerLength; at += 4096) {
		const NSUInteger n = MIN(_callerLength - at, (NSUInteger)4096);

		if (memcmp(from + at, _callerBase + at, n) == 0) continue;
		for (NSUInteger i = at; i < at + n; i++) {
			const uint8_t v = from[i];

			if (v != _callerBase[i]) g[i] = _callerBase[i] = v;
		}
	}
}

- (void)hakiosGiveCallerBytes
{
	const uint8_t *g = (const uint8_t *)hakios_metal_buffer_contents(_buffer);
	uint8_t *to = (uint8_t *)_callerBytes;
	uint8_t now[4096];

	if (g == NULL) return;
	if (_callerBase == NULL) {
		if (_gpuInflight == 0) memcpy(to, g, _callerLength);
		return;
	}
	for (NSUInteger at = 0; at < _callerLength; at += sizeof(now)) {
		const NSUInteger n = MIN(_callerLength - at, (NSUInteger)sizeof(now));

		memcpy(now, g + at, n);   /* (one read of write-combined memory) */
		if (memcmp(now, _callerBase + at, n) == 0) continue;
		for (NSUInteger i = 0; i < n; i++) {
			if (now[i] != _callerBase[at + i]) to[at + i] = _callerBase[at + i] = now[i];
		}
	}
}

- (void)hakiosBeginUseOn:(id)commandBuffer
{
	if (![self hakiosHasCallerBytes] || _buffer == NULL || ![commandBuffer isKindOfClass:[NamiMetalCommandBuffer class]]) {
		return;
	}
	if (![(NamiMetalCommandBuffer *)commandBuffer hakiosTrackBufferWriteBack:self]) {
		return;
	}
	os_unfair_lock_lock(&_syncLock);
	[self hakiosTakeCallerBytes];
	os_unfair_lock_unlock(&_syncLock);
}

/* a command buffer that used it is done: what the GPU wrote goes to the caller now, whatever else still uses it */
- (void)hakiosEndUse
{
	os_unfair_lock_lock(&_syncLock);
	if (_gpuInflight > 0) _gpuInflight--;
	if ([self hakiosHasCallerBytes] && _buffer != NULL) [self hakiosGiveCallerBytes];
	os_unfair_lock_unlock(&_syncLock);
}

/* one that used it was let go without a commit */
- (void)hakiosCancelUse
{
	os_unfair_lock_lock(&_syncLock);
	if (_gpuInflight > 0) _gpuInflight--;
	os_unfair_lock_unlock(&_syncLock);
}

- (hakios_metal_buffer *)hakiosBuffer { return _buffer; }

- (void *)contents
{
	if (_callerBytes != NULL && _callerWritable) return _callerBytes;
	void *p = hakios_metal_buffer_contents(_buffer);
	if (p == NULL && _iosurface != NULL) p = IOSurfaceGetBaseAddress(_iosurface);
	return p;
}
- (NSUInteger)length        { return (NSUInteger)hakios_metal_buffer_length(_buffer); }
- (uint64_t)gpuAddress      { return hakios_metal_buffer_gpu_address(_buffer); }
- (NSUInteger)allocatedSize { return [self length]; }
- (id)device                { return _device; }

/* The memory is write-combined and the GPU reads it through no cache of the processor's, so there is nothing to push
 * out: a no-op that is the truth about this memory, not an omission (and the method is macOS-only in any case). */
- (void)didModifyRange:(NSRange)range { (void)range; }

/* what was asked for does not change what was given: one kind of memory, described as what it is */
- (MTLStorageMode)storageMode               { return MTLStorageModeShared; }
- (MTLCPUCacheMode)cpuCacheMode             { return MTLCPUCacheModeWriteCombined; }
- (MTLResourceOptions)resourceOptions       { return MTLResourceStorageModeShared | MTLResourceCPUCacheModeWriteCombined; }
- (MTLHazardTrackingMode)hazardTrackingMode { return MTLHazardTrackingModeDefault; }
- (id)heap                                  { return _heap; }
- (NSUInteger)heapOffset                    { return _heapOffset; }
- (BOOL)isAliasable                         { return _heapAliasable; }
- (void)makeAliasable
{
	if (_heap != nil) {
		if (!__atomic_exchange_n(&_heapAliasable, YES, __ATOMIC_ACQ_REL)) {
			if (_heapResident && [_heap type] == MTLHeapTypeAutomatic) {
				[_heap hakiosRelease:_heapOffset taken:YES gone:NO];
			}
		}
		return;
	}
	HM_ONCE("a non-heap buffer was asked to become aliasable; ignored\n");
}
- (BOOL)doesAliasResource:(id)resource
{
	if (_heap == nil || !_heapResident || resource == nil || [resource heap] != _heap) return NO;
	NSUInteger otherOff = 0, otherBytes = 0;
	if ([resource isKindOfClass:[NamiMetalBuffer class]]) {
		if (![(NamiMetalBuffer *)resource hakiosHeapResident]) return NO;
		otherOff = [(NamiMetalBuffer *)resource heapOffset];
		otherBytes = [(NamiMetalBuffer *)resource hakiosHeapBytes];
	} else if ([resource isKindOfClass:[NamiMetalTexture class]]) {
		if (![(NamiMetalTexture *)resource hakiosHeapResident]) return NO;
		otherOff = [(NamiMetalTexture *)resource heapOffset];
		otherBytes = [(NamiMetalTexture *)resource hakiosHeapBytes];
	} else {
		return NO;
	}
	return _heapOffset < otherOff + otherBytes && otherOff < _heapOffset + _heapBytes;
}
- (BOOL)doesAliasAnyResources:(const id *)resources count:(NSUInteger)count
{
	for (NSUInteger i = 0; i < count; i++) {
		if ([self doesAliasResource:resources[i]]) return YES;
	}
	return NO;
}
- (BOOL)doesAliasAllResources:(const id *)resources count:(NSUInteger)count
{
	for (NSUInteger i = 0; i < count; i++) {
		if (![self doesAliasResource:resources[i]]) return NO;
	}
	return count != 0;
}

/* the kernel holds the pages from allocation to release, so a buffer here is never volatile, whatever was asked */
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state
{
	return (MTLPurgeableState)hakios_metal_buffer_set_purgeable(_buffer, (unsigned)state);   /* (GPU-11) HM_PURGE */
}

/* A texture over the buffer's own bytes (hakios-metal: Texture::overBuffer), when the rows are ones the TP takes from
 * memory as they lie: a pitch and a start that are multiples of 64 bytes. Rows that are not -- QuartzCore's
 * copy_image_to_texture hands an image's own row bytes, whatever its width made them -- are copied into a texture of
 * the GPU's layout instead, as the texture is made: a copy then, not a view, so a later write to the buffer is not seen
 * through it. Its one caller writes the buffer before and never after. */
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bytesPerRow
{
	MTLTextureUsage usage;
	hakios_metal_texture *texture;

	if (descriptor == nil || ![descriptor isKindOfClass:[MTLTextureDescriptor class]]) {
		hm_refusal(self, _cmd, "was given no MTLTextureDescriptor; it returns nil");
		return nil;
	}
	if ([self hakiosHasCallerBytes]) {
		os_unfair_lock_lock(&_syncLock);
		[self hakiosTakeCallerBytes];
		os_unfair_lock_unlock(&_syncLock);
	}
	usage = [descriptor usage] == MTLTextureUsageUnknown
		    ? ([descriptor textureType] == MTLTextureTypeTextureBuffer
			   ? (MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite)
			   : (MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget))
		    : [descriptor usage];
	usage &= MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
	texture = hakios_metal_texture_new_buffer(_buffer, (unsigned)[descriptor textureType], (unsigned)[descriptor pixelFormat],
						  (unsigned)[descriptor width], (unsigned)[descriptor height], (unsigned)usage, (uint64_t)offset,
						  (uint64_t)bytesPerRow);
	if (texture == NULL && [descriptor textureType] != MTLTextureTypeTextureBuffer && (bytesPerRow % 64 != 0 || offset % 64 != 0)) {
		const uint8_t *base = [self hakiosHasCallerBytes] ? (const uint8_t *)_callerBytes : (const uint8_t *)hakios_metal_buffer_contents(_buffer);
		const uint8_t *from = base != NULL ? base + offset : NULL;

		HM_ONCE("a texture over a buffer's rows of %lu bytes from %lu, which the GPU cannot take as they lie, is a copy of them, "
			"made now\n", (unsigned long)bytesPerRow, (unsigned long)offset);
		texture = hakios_metal_texture_new_levels([_device hakiosDevice], (unsigned)[descriptor textureType], (unsigned)[descriptor pixelFormat],
							  (unsigned)[descriptor width], (unsigned)[descriptor height], 1, (unsigned)usage);
		/* (upstream d7170b7f) check the source rows against the buffer before reading */
		if (texture != NULL && (from == NULL ||
					hakios_metal_buffer_holds_region(_buffer, (uint64_t)offset, texture, (unsigned)[descriptor width],
									 (unsigned)[descriptor height], 0, (uint64_t)bytesPerRow, 0) != 0 ||
					hakios_metal_texture_replace(texture, 0, 0, (unsigned)[descriptor width], (unsigned)[descriptor height], from,
								     (uint64_t)bytesPerRow) != 0)) {
			hakios_metal_texture_free(texture);
			texture = NULL;
		}
	}
	if (texture == NULL) {
		hm_print("refused: a texture over a buffer (%lux%lu, pixel format %lu, rows of %lu bytes from %lu): %s; nil\n",
			 (unsigned long)[descriptor width], (unsigned long)[descriptor height], (unsigned long)[descriptor pixelFormat],
			 (unsigned long)bytesPerRow, (unsigned long)offset, hakios_metal_error());
		return nil;
	}
	return [[NamiMetalTexture alloc] initWithHakiosDevice:_device texture:texture descriptor:descriptor usage:usage];
}

/* the SPI form QuartzCore sends: the image size beside the rows, which a single 2D level does not need */
- (id)newLinearTextureWithDescriptor:(MTLTextureDescriptor *)descriptor offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bytesPerRow
			bytesPerImage:(NSUInteger)bytesPerImage
{
	(void)bytesPerImage;
	return [self newTextureWithDescriptor:descriptor offset:offset bytesPerRow:bytesPerRow];
}

/* debug markers name ranges for a GPU debugger; there is none here, and keeping nothing loses nothing */
- (void)addDebugMarker:(NSString *)marker range:(NSRange)range { (void)marker; (void)range; }
- (void)removeAllDebugMarkers { }
- (int)responsibleProcess { return 0; }
- (void)setResponsibleProcess:(int)pid { (void)pid; }
- (void)setResponsibleTaskIDs:(const unsigned int *)ids count:(NSUInteger)count { (void)ids; (void)count; }

@end

/* ============================================================================================================
 * The texture: hakios-metal's GPU memory in the GPU's own layout, with Metal's vocabulary for a texture over it
 * ============================================================================================================ */

@implementation NamiMetalTexture

- (unsigned)hakiosStorageKind
{
	return _iosurface != NULL ? 0 : 1 + (unsigned)((_askedOptions >> MTLResourceStorageModeShift) & 0xf);
}

/* The four protocols a texture answers, declared at runtime because no base class brings them: the public <MTLTexture>
 * (compiled into this image by the @protocol() reference) and three of Metal.framework's own, which are in every process
 * that loaded Metal. Where Metal tests a texture's conformance at all it tests MTLTextureImplementation, not MTLTexture
 * (-[MTLRenderPassColorAttachmentDescriptorInternal setTexture:], a render path); the compute path tests nothing. */
+ (void)load
{
	hm_adopt(self, @protocol(MTLTexture), "MTLTexture");
	hm_adopt(self, objc_getProtocol("MTLTextureSPI"), "MTLTextureSPI");
	hm_adopt(self, objc_getProtocol("MTLTextureImplementation"), "MTLTextureImplementation");
	hm_adopt(self, objc_getProtocol("MTLResourceSPI"), "MTLResourceSPI");
}

HM_REFUSES_OUT_LOUD

- (instancetype)init
{
	self = [super init];
	if (self != nil) {
		pthread_mutex_init(&_shadowLock, NULL);
	}
	return self;
}

- (instancetype)initWithHakiosDevice:(NamiMetalDevice *)device texture:(hakios_metal_texture *)texture
			  descriptor:(MTLTextureDescriptor *)descriptor usage:(MTLTextureUsage)usage
{
	/* -[_MTLObjectWithLabel init] is the designated initialiser of a resource: _MTLResource adds no ivars and no
	 * initialiser of its own, and Apple's own texture chain ends in the same init */
	self = [self init];
	if (self == nil) {
		hakios_metal_texture_free(texture);
		return nil;
	}
	_device = [device retain];
	_texture = texture;
	_usage = usage;
	_askedOptions = [descriptor resourceOptions];
	_allowGPUOptimizedContents = [descriptor allowGPUOptimizedContents];
	_uniqueIdentifier = hm_next_resource_id();
	{
		const MTLPixelFormat hmFmt = [descriptor pixelFormat];
		_hmIsXr = (hmFmt == (MTLPixelFormat)552 || hmFmt == (MTLPixelFormat)553 || hmFmt == (MTLPixelFormat)554 || hmFmt == (MTLPixelFormat)555);
		_hmPlainTex = !_hmIsXr;
	}
	return self;
}

- (void)dealloc
{
	if (_texture != NULL && (_parent == nil || _ownsView)) {
		hakios_metal_texture_free(_texture);   /* a command buffer still using it keeps its memory */
	}
	if (_heap != nil) {   /* (USR-12 / GPU-55 G2.5) */
		if (_heapResident) {
			const BOOL taken = !_heapAliasable && [_heap type] == MTLHeapTypeAutomatic;
			[_heap hakiosRelease:_heapOffset taken:taken gone:YES];
		} else {
			[_heap hakiosReleaseCounted:_heapBytes];
		}
		[_heap release];
	}
	if (_iosurface != NULL) {
		__sync_fetch_and_sub(&hm_surf_live, 1);   /* (redfin hmv8) */
		static int said;
		if (hm_trace_on() && IOSurfaceGetWidth(_iosurface) * IOSurfaceGetHeight(_iosurface) >= 2000000 && _parent == nil &&
		    (_usage & MTLTextureUsageRenderTarget) != 0 && said++ < 400) {
			hm_print("trace: display-sized surface %u (%zux%zu) let go (frame %llu, %.0f ms after the last buffer completed: encode %.1f GPU %.1f ms; "
				 "%ld textures over surfaces left)\n", IOSurfaceGetID(_iosurface), IOSurfaceGetWidth(_iosurface), IOSurfaceGetHeight(_iosurface),
				 hm_tr_frame(), (hm_now() - hm_tr_last_done) * 1e3, hm_tr_last_enc * 1e3, hm_tr_last_gpu * 1e3, hm_surf_live);
			hm_tr_event("display-sized surface %u let go", IOSurfaceGetID(_iosurface));
		}
		CFRelease(_iosurface);
	}
	free(_shadowBase);
	pthread_mutex_destroy(&_shadowLock);
	[_shadowUsers release];   /* (redfin hmv12) */
	if (_turnedSurface != NULL) {
		hakios_metal_texture_free(_turnedSurface);
	}
	if (_transposedTex != NULL) {
		hakios_metal_texture_free(_transposedTex);
	}
	[_parent release];
	if (_deallocator != nil) {
		_deallocator(_deallocBytes, _deallocLength);
		Block_release(_deallocator);
	}
	[_device release];
	[super dealloc];
}

- (hakios_metal_texture *)hakiosTexture { return _texture; }

- (void)hakiosSetDeallocator:(void (^)(void *, NSUInteger))deallocator bytes:(void *)bytes length:(NSUInteger)length
{
	_deallocator = Block_copy(deallocator);
	_deallocBytes = bytes;
	_deallocLength = length;
}

/* --- <MTLResource>: one kind of memory, described as what it is (the buffer says the same) --- */

- (id)device                                { return _device; }
- (MTLStorageMode)storageMode               { return MTLStorageModeShared; }
- (MTLCPUCacheMode)cpuCacheMode             { return MTLCPUCacheModeWriteCombined; }
- (MTLResourceOptions)resourceOptions       { return MTLResourceStorageModeShared | MTLResourceCPUCacheModeWriteCombined; }
- (MTLHazardTrackingMode)hazardTrackingMode { return MTLHazardTrackingModeDefault; }
- (id)heap                                  { return _heap; }   /* (USR-12) nil: an allocation of its own */
- (NSUInteger)heapOffset                    { return _heapOffset; }
- (NSUInteger)hakiosHeapBytes               { return _heapBytes; }
- (BOOL)hakiosHeapResident                  { return _heapResident; }
- (BOOL)isAliasable                         { return _heapAliasable; }
- (void)hakiosSetHeap:(NamiMetalHeap *)heap offset:(NSUInteger)offset bytes:(NSUInteger)bytes
{
	_heap = [heap retain];
	_heapOffset = offset;
	_heapBytes = bytes;
	_heapResident = YES;
}

- (void)hakiosSetCountedHeap:(NamiMetalHeap *)heap bytes:(NSUInteger)bytes
{
	[heap retain];
	[_heap release];
	_heap = heap;
	_heapOffset = 0;
	_heapBytes = bytes;
	_heapResident = NO;
}

/* the layout's own bytes, every level and slice of it (the core's plan, which -heapTextureSizeAndAlignWithDescriptor:
 * answers with too, so that a heap counts a texture as it sized it); a view's are its parent's memory */
- (NSUInteger)allocatedSize
{
	return _heap != nil ? _heapBytes : (NSUInteger)hakios_metal_texture_allocated_bytes(_texture);
}

/* one in its heap's memory gives its bytes back to the heap; placement resources mark aliasable without freeing _taken */
- (void)makeAliasable
{
	if (_heap != nil) {
		if (!__atomic_exchange_n(&_heapAliasable, YES, __ATOMIC_ACQ_REL)) {
			if (_heapResident && [_heap type] == MTLHeapTypeAutomatic) {
				[_heap hakiosRelease:_heapOffset taken:YES gone:NO];
			}
		}
		return;
	}
	HM_ONCE("a non-heap texture was asked to become aliasable; ignored\n");
}

- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state
{
	return (MTLPurgeableState)hakios_metal_texture_set_purgeable(_texture, (unsigned)state);   /* (GPU-11) HM_PURGE */
}

/* --- <MTLResourceSPI> --- */

/* complete the moment it exists: the memory is mapped and -replaceRegion: has copied when it returns; nothing is deferred
 * (CoreAnimation's finish_image waits on this, and NO would be a wait for ever) */
- (BOOL)isComplete                               { return YES; }
- (void)waitUntilComplete                        { }
- (MTLResourceOptions)unfilteredResourceOptions  { return _askedOptions; }
- (NSUInteger)protectionOptions                  { return 0; }   /* no protected memory on this port */
- (BOOL)isPurgeable                              { return NO; }
- (BOOL)doesAliasResource:(id)resource
{
	if (_heap == nil || !_heapResident || resource == nil || [resource heap] != _heap) return NO;
	NSUInteger otherOff = 0, otherBytes = 0;
	if ([resource isKindOfClass:[NamiMetalTexture class]]) {
		if (![(NamiMetalTexture *)resource hakiosHeapResident]) return NO;
		otherOff = [(NamiMetalTexture *)resource heapOffset];
		otherBytes = [(NamiMetalTexture *)resource hakiosHeapBytes];
	} else if ([resource isKindOfClass:[NamiMetalBuffer class]]) {
		if (![(NamiMetalBuffer *)resource hakiosHeapResident]) return NO;
		otherOff = [(NamiMetalBuffer *)resource heapOffset];
		otherBytes = [(NamiMetalBuffer *)resource hakiosHeapBytes];
	} else {
		return NO;
	}
	return _heapOffset < otherOff + otherBytes && otherOff < _heapOffset + _heapBytes;
}
- (BOOL)doesAliasAnyResources:(const id *)resources count:(NSUInteger)count
{
	for (NSUInteger i = 0; i < count; i++) {
		if ([self doesAliasResource:resources[i]]) return YES;
	}
	return NO;
}
- (BOOL)doesAliasAllResources:(const id *)resources count:(NSUInteger)count
{
	for (NSUInteger i = 0; i < count; i++) {
		if (![self doesAliasResource:resources[i]]) return NO;
	}
	return count != 0;
}
- (int)responsibleProcess                        { return 0; }   /* no accounting of GPU memory by process in this kernel */
- (void)setResponsibleProcess:(int)pid           { (void)pid; }
- (void)setResponsibleTaskIDs:(const unsigned int *)ids count:(NSUInteger)count { (void)ids; (void)count; }

/* --- <MTLTexture>: the shape --- */

- (NSUInteger)width                 { return ([self hakiosDirectRotation] == 1 || [self hakiosDirectRotation] == 3) ? hakios_metal_texture_height(_texture) : hakios_metal_texture_width(_texture); }
- (NSUInteger)height                { return ([self hakiosDirectRotation] == 1 || [self hakiosDirectRotation] == 3) ? hakios_metal_texture_width(_texture) : hakios_metal_texture_height(_texture); }
- (NSUInteger)depth                 { return hakios_metal_texture_type(_texture) == MTLTextureType3D ? hakios_metal_texture_depth(_texture) : 1; }
- (MTLPixelFormat)pixelFormat       { return _ycbcr != 0 || _ycbcrNative ? _ycbcrFormat :
				      _turnedSurface != NULL ? (MTLPixelFormat)hakios_metal_texture_format(_turnedSurface) :   /* (DSP-14) its surface's */
				      (MTLPixelFormat)hakios_metal_texture_format(_texture); }
- (MTLTextureType)textureType       { return _hmMsWanted > 1 ? MTLTextureType2DMultisample : (MTLTextureType)hakios_metal_texture_type(_texture); }
- (MTLTextureUsage)usage            { return _usage; }
- (NSUInteger)mipmapLevelCount      { return hakios_metal_texture_levels(_texture); }
- (NSUInteger)arrayLength
{
	const unsigned type = hakios_metal_texture_type(_texture);

	return type == MTLTextureType2DArray || type == MTLTextureType1DArray || type == MTLTextureType2DMultisampleArray
		   ? hakios_metal_texture_depth(_texture) :
	       type == MTLTextureTypeCubeArray ? hakios_metal_texture_depth(_texture) / 6 : 1;
}
- (NSUInteger)sampleCount           { return _hmMsWanted > 1 ? _hmMsWanted : hakios_metal_texture_samples(_texture); }
- (NSUInteger)hmMsWanted            { return _hmMsWanted; }   /* (ws-hm-camfix) */
- (BOOL)hmMsKept                    { return _hmMsKept; }   /* (GPU-46) */
- (void)setHmMsKept:(BOOL)kept     { _hmMsKept = kept; }
- (void)hmSetMsWanted:(NSUInteger)samples { _hmMsWanted = samples; }
- (BOOL)hmAllowRenderTarget
{
	if ((_usage & MTLTextureUsageRenderTarget) != 0) return YES;
	if (_texture == NULL || hakios_metal_texture_allow_render_target(_texture) != 0) return NO;
	_usage |= MTLTextureUsageRenderTarget;
	return YES;
}
- (BOOL)isFramebufferOnly           { return NO; }    /* every texture here can be read back and written by the processor */
- (BOOL)allowGPUOptimizedContents   { return _allowGPUOptimizedContents; }
- (id)parentTexture                 { return _parent; }
- (NSUInteger)parentRelativeLevel   { return _parentLevel; }
- (NSUInteger)parentRelativeSlice   { return _parentSlice; }
- (id)rootResource
{
	NamiMetalTexture *r = self;

	while (r->_parent != nil) r = r->_parent;
	return r;
}
- (id)buffer                        { return nil; }   /* not a view of an MTLBuffer either: the memory is the texture's own */
- (NSUInteger)bufferOffset          { return 0; }
- (NSUInteger)bufferBytesPerRow     { return (NSUInteger)hakios_metal_texture_bytes_per_row(_texture); }   /* the GPU's pitch */
- (IOSurfaceRef)iosurface           { return _iosurface; }
- (NSUInteger)iosurfacePlane        { return _iosurfacePlane; }
/* A surface whose rows the GPU cannot take as they lie (a pitch that is not a multiple of 64 bytes: a client that chose
 * its own bytesPerRow, 480 for a 120-pixel BGRA picture) is read through a copy of its rows in a texture of the GPU's
 * layout. The copy is made again whenever the surface's seed has moved, which IOSurface does on every unlock after a
 * write, at the moment the texture is bound for a draw -- so a draw sees the surface as it was when the draw was encoded,
 * which is what a sample of a surface another program is still writing could show anyway. */
- (BOOL)hakiosIsShadow { return _shadow || (_parent != nil && hm_blit_wb() && [_parent hakiosIsShadow]); }   /* (ws-hm-alib) a view of a copy too */
- (BOOL)hakiosIsTurned { return _turnedSurface != NULL; }

- (void)hakiosSetTurned:(hakios_metal_texture *)surface rotation:(unsigned)rotation
{
	_turnedSurface = surface;
	_turn = rotation;
}

/* the framebuffer as drawn, turned into the surface the display scans out */
- (void)hakiosTurnInto:(hakios_metal_cb *)cb
{
	if (_turnedSurface != NULL && hakios_metal_cb_blit_rotated(cb, _texture, _turnedSurface, _turn) != 0) {
		HM_ONCE("refused: a turned framebuffer's copy into its surface: %s\n", hakios_metal_error());
	}
	if (_turnedSurface != NULL && _iosurface != NULL) {   /* (redfin hmv4) the surface now holds this texture's frame */
		_turnGen = hm_surface_gen(IOSurfaceGetID(_iosurface), 1);
		_turnGenKnown = YES;
	}
}

/* (redfin hmv4) HM_ROTFIX: before a pass that loads, the surface turned back into this texture if something else wrote it */
- (void)hakiosRefreshTurned:(hakios_metal_cb *)cb
{
	if (_turnedSurface == NULL || _iosurface == NULL || !hm_rotfix_on()) return;
	const uint32_t gen = hm_surface_gen(IOSurfaceGetID(_iosurface), 0);
	if (_turnGenKnown && gen == _turnGen) return;
	if (hakios_metal_cb_blit_rotated(cb, _turnedSurface, _texture, _turn == 2 ? 2 : 4 - _turn) != 0) {
		HM_ONCE("refused: a surface turned back into its turned framebuffer (HM_ROTFIX): %s\n", hakios_metal_error());
		return;
	}
	hm_tr_event("turned framebuffer over surface %u loaded from the surface (write %u, had %u)", IOSurfaceGetID(_iosurface), gen, _turnGen);
	_turnGen = gen;
	_turnGenKnown = YES;
}

- (void)hakiosMarkTurnedCurrent
{
	if (_turnedSurface != NULL && _iosurface != NULL) {
		_turnGen = hm_surface_gen(IOSurfaceGetID(_iosurface), 0);
		_turnGenKnown = YES;
	}
}

- (hakios_metal_texture *)hakiosSampledTexture
{
	if (_turnedSurface != NULL) return _turnedSurface;
	if (_parent != nil && !_ownsView) return [(NamiMetalTexture *)_parent hakiosSampledTexture];
	return _texture;
}

- (uint32_t)hakiosSurfaceID
{
	if (_iosurface != NULL) return IOSurfaceGetID(_iosurface);
	if (_parent != nil) return [(NamiMetalTexture *)_parent hakiosSurfaceID];
	return 0;
}

- (void)hakiosSetDirectRotation:(unsigned)rotation
{
	_directRot = rotation;
}

- (unsigned)hakiosDirectRotation
{
	if (_directRot != 0) return _directRot;
	if (_parent != nil) return [(NamiMetalTexture *)_parent hakiosDirectRotation];
	return 0;
}

- (hakios_metal_texture *)hakiosTransposedTexture
{
	hakios_metal_texture *t = __atomic_load_n(&_transposedTex, __ATOMIC_ACQUIRE);

	if (t != NULL) return t;
	if (_texture == NULL || _device == nil) return NULL;
	@synchronized (self) {
		t = __atomic_load_n(&_transposedTex, __ATOMIC_RELAXED);
		if (t != NULL) return t;
		hakios_metal_device *dev = [_device hakiosDevice];
		const unsigned w = hakios_metal_texture_height(_texture);
		const unsigned h = hakios_metal_texture_width(_texture);
		const unsigned fmt = hakios_metal_texture_format(_texture);
		const unsigned type = hakios_metal_texture_type(_texture);
		const unsigned levels = hakios_metal_texture_levels(_texture);
		const unsigned samples = hakios_metal_texture_samples(_texture);
		const unsigned usage = hakios_metal_texture_usage(_texture);
		if (hakios_metal_texture_memoryless(_texture)) {
			t = hakios_metal_texture_new_memoryless(dev, type, fmt, w, h, levels, samples, usage, 0);
		} else if (samples > 1) {
			t = hakios_metal_texture_new_multisample(dev, fmt, w, h, samples, usage);
		} else {
			t = hakios_metal_texture_new_levels(dev, type, fmt, w, h, levels, usage);
		}
		__atomic_store_n(&_transposedTex, t, __ATOMIC_RELEASE);
	}
	return t;
}

/* A copy a kernel or a pass may have written: its rows back into the surface, the surface's seed moving as for any
 * write, and the copy then current with it (the next refresh does not read back what was just written). */
/* (ws-hm-photos) the rows a shadow copy mirrors: the whole surface's, or one plane's (HM_PLANE_SHADOW) */
- (uint8_t *)hmShadowRows
{
	return _hmPlaneShadow ? (uint8_t *)IOSurfaceGetBaseAddressOfPlane(_iosurface, _iosurfacePlane) : (uint8_t *)IOSurfaceGetBaseAddress(_iosurface);
}
- (size_t)hmShadowRowBytes
{
	return _hmPlaneShadow ? IOSurfaceGetBytesPerRowOfPlane(_iosurface, _iosurfacePlane) : IOSurfaceGetBytesPerRow(_iosurface);
}
- (size_t)hmShadowHeight
{
	return _hmPlaneShadow ? IOSurfaceGetHeightOfPlane(_iosurface, _iosurfacePlane) : IOSurfaceGetHeight(_iosurface);
}

- (void)hakiosMarkBlitWritten
{
	if (_parent != nil) {
		[_parent hakiosMarkBlitWritten];
		return;
	}
	pthread_mutex_lock(&_shadowLock);
	_blitWritten = YES;
	pthread_mutex_unlock(&_shadowLock);
}

- (void)hakiosWriteBackShadow
{
	if (_parent != nil) {
		[_parent hakiosWriteBackShadow];
		return;
	}
	pthread_mutex_lock(&_shadowLock);
	if (!_shadow || _iosurface == NULL || ((_usage & (MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget)) == 0 && !_blitWritten)) {   /* (ws-hm-alib) */
		pthread_mutex_unlock(&_shadowLock);
		return;
	}
	/* Only the bytes the GPU changed from the base go back. CoreAnimation draws one surface (the App Library's
	 * snapshot) in several passes through several textures, each a copy of its own, and the next pass's copy is taken
	 * when it is encoded -- before the last one's command buffer has written back when the GPU is busy. Writing a
	 * whole copy back then put its stale rows over what the other pass drew: black bands that moved from frame to
	 * frame. Against the base, each copy carries only its own drawing, and passes into different parts merge. */
	const size_t bytes = [self hmShadowRowBytes] * [self hmShadowHeight];   /* (ws-hm-photos) a plane's rows under HM_PLANE_SHADOW */
	const double began = hm_now();
	uint8_t *now = malloc(bytes);

	if (now == NULL || IOSurfaceLock(_iosurface, 0, NULL) != kIOReturnSuccess) {
		free(now);
		pthread_mutex_unlock(&_shadowLock);
		return;
	}
	uint8_t *surface = [self hmShadowRows];   /* (ws-hm-photos) */
	const BOOL hasBase = _shadowBase != NULL && _shadowBaseBytes >= bytes;

	memcpy(now, hasBase ? _shadowBase : surface, bytes);
	(void)hakios_metal_texture_read(_texture, 0, 0, hakios_metal_texture_width(_texture), hakios_metal_texture_height(_texture), now,
					(uint64_t)[self hmShadowRowBytes]);
	if (!hasBase) {
		memcpy(surface, now, bytes);
	} else {
		for (size_t i = 0; i < bytes; i++) {
			if (now[i] != _shadowBase[i]) {
				surface[i] = now[i];
			}
		}
	}
	IOSurfaceUnlock(_iosurface, 0, NULL);
	free(_shadowBase);
	_shadowBase = now;
	_shadowBaseBytes = bytes;
	_shadowSeed = IOSurfaceGetSeed(_iosurface);
	pthread_mutex_unlock(&_shadowLock);
	hm_fps_shadow(NO, hm_now() - began);
}

/* (ws-hm-planes) HM_PLANE_NATIVE: the rows are one plane of the surface, in place */
- (void)hmSetPlaneNative
{
	_hmPlaneNative = YES;
}

/* (ws-hm-planes) CB writes this plane (a kernel binding it writable, a pass drawing into it): when it completes, the
 * surface's seed moves (a write lock and unlock), as after Apple's driver writes a surface, so what converts the
 * picture from its planes does it again. Once a buffer. */
- (void)hmPlaneWritten:(id)cb
{
	if (_parent != nil) {
		[(NamiMetalTexture *)_parent hmPlaneWritten:cb];
		return;
	}
	if (!_hmPlaneNative || _iosurface == NULL || cb == nil || !hm_plane_seed_on() ||
	    ![cb isKindOfClass:[NamiMetalCommandBuffer class]]) {
		return;
	}
	if (![(NamiMetalCommandBuffer *)cb hakiosTrackPlaneWritten:self]) {
		return;
	}
	/* Block_copy retains written (which retains _iosurface until dealloc), so uncommitted CBs release cleanly with no leak. */
	NamiMetalTexture *written = self;
	[cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
		(void)done;
		IOSurfaceRef s = written->_iosurface;
		if (s != NULL) {
			if (IOSurfaceLock(s, 0, NULL) == kIOReturnSuccess) {
				IOSurfaceUnlock(s, 0, NULL);
			}
			hm_surface_gen(IOSurfaceGetID(s), 1);
		}
	}];
}

/* (ws-hm-photos) HM_PLANE_SHADOW: a copy of one plane of a multi-plane surface */
- (void)hmShadowPlane:(IOSurfaceRef)surface plane:(NSUInteger)plane
{
	_hmPlainTex = NO;
	[self hakiosSetIOSurface:surface plane:plane];
	_hmPlaneShadow = YES;
	_shadow = YES;
	_shadowSeed = IOSurfaceGetSeed(surface) + 1;   /* (not the surface's seed: the first refresh copies) */
	[self hakiosRefreshShadow];
}

- (void)hakiosShadow:(IOSurfaceRef)surface
{
	_hmPlainTex = NO;
	[self hakiosSetIOSurface:surface plane:0];
	_shadow = YES;
	_shadowSeed = IOSurfaceGetSeed(surface) + 1;   /* (not the surface's seed: the first refresh copies) */
	[self hakiosRefreshShadow];
}

/* A '420f' or '420v' surface sampled as Metal's private format 500. Apple's texture unit converts YCbCr to RGB as it
 * samples, and CoreAnimation's shader (fixed_frag_lph_cph) takes the sample as the colour: it does no conversion of
 * its own. The A6xx texture unit has no such conversion -- it returns (Y, Cb, Cr) as they are (probe 9m2), which drew
 * the home screen's wallpaper with its orange pink and its teal olive. So such a texture is an RGBA8 copy converted
 * here, from the surface's matrix (its IOSurfaceYCbCrMatrix attachment: BT.709 when it says so, BT.601 otherwise,
 * which is what the wallpaper's own HEIC declares) and range, made again when the surface's seed moves as the other
 * copies are. Each 2x2 block of luma takes its one chroma sample (the 4:2:0 siting). */
/* (redfin hmyc) the matrix (1 BT.601, 2 BT.709) and range of a two-plane surface: its IOSurfaceYCbCrMatrix attachment
 * when it has one; without (NamiSurface drops values), an HD '420v' picture (1280x720 and up, a decoder's) BT.709 as
 * CoreVideo tags those and SweetMetal2 takes them, anything else BT.601 (the wallpaper's HEIC, the camera's 420f).
 * Full range unless '420v'. */
void
hm_ycbcr_kind(IOSurfaceRef surface, int *matrix, int *full)
{
	CFTypeRef value = IOSurfaceCopyValue(surface, CFSTR("IOSurfaceYCbCrMatrix"));
	CFTypeRef cloc = IOSurfaceCopyValue(surface, CFSTR("IOSurfaceChromaLocationTopField"));
	const uint32_t pf = IOSurfaceGetPixelFormat(surface);
	const BOOL video = (pf == 0x34323076u || pf == 0x78343230u);   /* '420v' or 'x420' */
	int locBits = 0;
	if (cloc != NULL) {
		if (CFGetTypeID(cloc) == CFStringGetTypeID()) {
			if (CFStringCompare((CFStringRef)cloc, CFSTR("Center"), 0) == kCFCompareEqualTo) locBits = 3;
			else if (CFStringCompare((CFStringRef)cloc, CFSTR("Left"), 0) == kCFCompareEqualTo) locBits = 2;
		}
		CFRelease(cloc);
	}
	*full = (!video ? 1 : 0) | (locBits << 2);
	*matrix = video && IOSurfaceGetWidth(surface) * IOSurfaceGetHeight(surface) >= 1280 * 720 ? 2 : 1;
	if (value != NULL) {
		if (CFGetTypeID(value) == CFStringGetTypeID()) {
			if (CFStringFind((CFStringRef)value, CFSTR("2020"), 0).location != kCFNotFound) *matrix = 3;
			else if (CFStringFind((CFStringRef)value, CFSTR("709"), 0).location != kCFNotFound) *matrix = 2;
			else if (CFStringFind((CFStringRef)value, CFSTR("601"), 0).location != kCFNotFound) *matrix = 1;
		}
		CFRelease(value);
	}
}

- (void)hakiosShadowYCbCr:(IOSurfaceRef)surface format:(MTLPixelFormat)format
{
	_hmPlainTex = NO;
	int matrix = 1, full = 1;   /* (redfin hmyc) hm_ycbcr_kind: the native path's rule */

	hm_ycbcr_kind(surface, &matrix, &full);
	_ycbcr = matrix;
	_ycbcrFormat = format;
	_ycbcrFull = full != 0;
	[self hakiosShadow:surface];
}


/* (redfin hmyc) HM_YCBCR=native: the GPU converts at the next draw whenever the surface's seed moved (hakiosRefreshShadow
 * tells the core at each bind); nothing is copied here */
- (void)hakiosYCbCrNative:(IOSurfaceRef)surface format:(MTLPixelFormat)format
{
	_hmPlainTex = NO;
	[self hakiosSetIOSurface:surface plane:0];
	_ycbcrNative = YES;
	_ycbcrFormat = format;
	_ycbcrSeed = IOSurfaceGetSeed(surface);
	hakios_metal_texture_ycbcr_touch(_texture, _ycbcrSeed);
}

/* (redfin hmyc) the core's conversion (hakios_metal_ycbcr_convert): the integers ycbcr_decode uses on the GPU, so
 * HM_YCBCR=cpu and native draw the same bytes (nearest chroma, 16.16 fixed point, within 1 LSB of the exact formula);
 * 540 the planes as they are (R Cr, G Y, B Cb) -- VideoToolbox applies the matrix itself */
- (void)hakiosConvertYCbCr
{
	const size_t w = hakios_metal_texture_width(_texture), h = hakios_metal_texture_height(_texture);
	const uint8_t *luma = IOSurfaceGetBaseAddressOfPlane(_iosurface, 0), *chroma = IOSurfaceGetBaseAddressOfPlane(_iosurface, 1);
	const size_t lumaRow = IOSurfaceGetBytesPerRowOfPlane(_iosurface, 0), chromaRow = IOSurfaceGetBytesPerRowOfPlane(_iosurface, 1);
	const size_t cw = IOSurfaceGetWidthOfPlane(_iosurface, 1), ch = IOSurfaceGetHeightOfPlane(_iosurface, 1);
	if (_ycbcrFormat == (MTLPixelFormat)543) {
		/* (DSP-12) P010 10-bit MSB-aligned ('x420'/'xf20') -> RGBA16Unorm (R=Cr, G=Y, B=Cb, A=1) */
		if (luma == NULL || chroma == NULL || cw < (w + 1) / 2 || ch < (h + 1) / 2 || lumaRow < 2 * w || chromaRow < 4 * cw) {
			return;
		}
		uint64_t *rows16 = malloc(w * h * 8);
		if (rows16 == NULL) return;
		for (size_t y = 0; y < h; y++) {
			const uint16_t *l = (const uint16_t *)(luma + y * lumaRow);
			const uint16_t *c = (const uint16_t *)(chroma + (y >> 1) * chromaRow);
			uint64_t *o = rows16 + y * w;
			for (size_t x = 0; x < w; x++) {
				const size_t ci = x & ~(size_t)1;
				const uint64_t yv = l[x] & 0xFFC0u;
				const uint64_t cb = c[ci] & 0xFFC0u;
				const uint64_t cr = c[ci + 1] & 0xFFC0u;
				o[x] = cr | (yv << 16) | (cb << 32) | (0xFFFFULL << 48);
			}
		}
		(void)hakios_metal_texture_replace(_texture, 0, 0, (unsigned)w, (unsigned)h, rows16, (uint64_t)w * 8);
		free(rows16);
		return;
	}
	uint8_t *rows = malloc(w * h * 4);

	if (rows == NULL || luma == NULL || chroma == NULL || cw < (w + 1) / 2 || ch < (h + 1) / 2 || lumaRow < w || chromaRow < 2 * cw) {
		free(rows);
		return;
	}
	hakios_metal_ycbcr_convert(luma, lumaRow, chroma, chromaRow, (unsigned)w, (unsigned)h, (unsigned)_ycbcr, _ycbcrFull ? 1 : 0,
				   _ycbcrFormat == (MTLPixelFormat)540, rows, (uint64_t)w * 4);
	(void)hakios_metal_texture_replace(_texture, 0, 0, (unsigned)w, (unsigned)h, rows, (uint64_t)w * 4);
	free(rows);
}

/* (redfin hmv12) HM_SHADOW_WAIT: CB reads (or, WRITER, draws and writes back) this copy. Readers stay listed until
 * their buffer completes, writers until their write-back has run; buffers not committed are not waited for (the one
 * being encoded), and one that only this list still holds was given up. */
- (void)hakiosShadowUse:(id)cb writer:(BOOL)writer
{
	if (_parent != nil) {
		[_parent hakiosShadowUse:cb writer:writer];
		return;
	}
	if (!_shadow || cb == nil || ![cb isKindOfClass:[NamiMetalCommandBuffer class]] || !hm_shadow_wait()) {
		return;
	}
	@synchronized (self) {
		if (_shadowUsers == nil) _shadowUsers = [[NSMutableArray alloc] init];
		[self hakiosShadowPrune];
		if (!writer) {
			for (NSArray *u in _shadowUsers) {
				if ([u objectAtIndex:0] == cb) return;
			}
		}
		[_shadowUsers addObject:[NSArray arrayWithObjects:cb, [NSNumber numberWithBool:writer], nil]];
	}
}

/* (lock held) readers whose buffer completed, and entries whose buffer nobody else holds */
- (void)hakiosShadowPrune
{
	NSMutableIndexSet *gone = [NSMutableIndexSet indexSet];

	for (NSUInteger i = 0; i < [_shadowUsers count]; i++) {
		NSArray *u = [_shadowUsers objectAtIndex:i];
		NamiMetalCommandBuffer *b = [u objectAtIndex:0];

		if ([b retainCount] <= 1 || (![[u objectAtIndex:1] boolValue] && [b hmdCompleted])) {   /* (ws-hm-defer) */
			[gone addIndex:i];
		}
	}
	[_shadowUsers removeObjectsAtIndexes:gone];
}

/* before the processor rewrites the copy: every committed buffer listed done with it (at most HM_SHADOW_WAIT_MS);
 * NO (and no wait) when ONLY_IF_IDLE and one is not: HM_SHADOW_FRESH's refresh with the seed unmoved is left to a
 * later buffer rather than stalling every frame behind the GPU */
- (BOOL)hakiosShadowWaitUsers:(BOOL)onlyIfIdle
{
	if (!hm_shadow_wait() || _shadowUsers == nil) {
		return YES;
	}
	const double began = hm_now();
	BOOL waited = NO;

	for (;;) {
		BOOL busy = NO;

		@synchronized (self) {
			[self hakiosShadowPrune];
			for (NSArray *u in _shadowUsers) {
				if ([(NamiMetalCommandBuffer *)[u objectAtIndex:0] hakiosCommitted]) busy = YES;
			}
		}
		if (!busy) break;
		if (onlyIfIdle) {
			__sync_fetch_and_add(&hm_shadow_fresh_put_off, 1);
			return NO;
		}
		if (hm_now() - began > hm_shadow_wait_secs()) {
			__sync_fetch_and_add(&hm_shadow_wait_cut, 1);
			break;
		}
		waited = YES;
		usleep(200);
	}
	if (waited) {
		__sync_fetch_and_add(&hm_shadow_waits, 1);
		__sync_fetch_and_add(&hm_shadow_wait_us, (long)((hm_now() - began) * 1e6));
	}
	return YES;
}

/* the write-back of CB's drawing: deferred when a later committed buffer is still drawing the copy (reading it now
 * would catch that drawing half done); that buffer's write-back, against the same base, carries this one's too */
- (void)hakiosWriteBackShadowFrom:(id)cb
{
	if (_parent != nil) {
		[_parent hakiosWriteBackShadowFrom:cb];
		return;
	}
	BOOL later = NO;

	if (hm_shadow_wait() && _shadowUsers != nil) {
		@synchronized (self) {
			for (NSArray *u in _shadowUsers) {
				NamiMetalCommandBuffer *b = [u objectAtIndex:0];

				if (b != cb && [[u objectAtIndex:1] boolValue] && [b hakiosCommitted] && ![b hmdCompleted]) {   /* (ws-hm-defer) */
					later = YES;
				}
			}
		}
	}
	if (later) {
		__sync_fetch_and_add(&hm_shadow_wb_deferred, 1);
	} else {
		[self hakiosWriteBackShadow];
	}
	if (_shadowUsers != nil) {
		@synchronized (self) {
			for (NSUInteger i = 0; i < [_shadowUsers count]; i++) {
				NSArray *u = [_shadowUsers objectAtIndex:i];

				if ([u objectAtIndex:0] == cb && [[u objectAtIndex:1] boolValue]) {
					[_shadowUsers removeObjectAtIndex:i];
					break;
				}
			}
		}
	}
}

- (void)hakiosRefreshShadow
{
	if (_parent != nil) {
		[_parent hakiosRefreshShadow];   /* the rows a view reads are its parent's, copy included */
		if (_swizzled) {   /* ...but a swizzled view of a two-plane surface decodes a copy of its own */
			const NamiMetalTexture *root = _parent;

			while (root->_parent != nil) root = root->_parent;
			if (root->_ycbcrNative) hakios_metal_texture_ycbcr_touch(_texture, root->_ycbcrSeed);
		}
		return;
	}
	if (_ycbcrNative && _iosurface != NULL) {   /* (redfin hmyc) the GPU converts again at the next draw if the seed moved */
		const uint32_t ys = IOSurfaceGetSeed(_iosurface);

		if (ys != _ycbcrSeed) {
			_ycbcrSeed = ys;
			hakios_metal_texture_ycbcr_touch(_texture, ys);
		}
		return;
	}
	if (_hmIsXr && !_shadow && _iosurface != NULL && _texture != NULL && hakios_metal_xr_reuse_mode() != 0) {   /* (GPU-36) XR only */
		const uint32_t xs = IOSurfaceGetSeed(_iosurface);

		if (!_xrSeedKnown || xs != _xrSeed) {
			_xrSeed = xs;
			_xrSeedKnown = YES;
			hakios_metal_texture_xr_touch(_texture, xs);
		}
	}
	uint32_t seed;

	if (!_shadow || _iosurface == NULL) {
		return;
	}
	BOOL forced = NO;
	if ((seed = IOSurfaceGetSeed(_iosurface)) == _shadowSeed) {   /* (redfin hmv8) HM_SHADOW_FRESH */
		if (!hm_shadow_fresh() || _ycbcr != 0 || (_usage & (MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget)) != 0 || _blitWritten ||
		    _shadowFrame == hm_tr_frame()) {
			return;
		}
		forced = YES;
	}
	if (![self hakiosShadowWaitUsers:forced]) {   /* (redfin hmv12) HM_SHADOW_WAIT: no buffer still reading or drawing the copy */
		return;   /* (a forced refresh with buffers in flight: the next buffer tries again) */
	}
	pthread_mutex_lock(&_shadowLock);
	if ((seed = IOSurfaceGetSeed(_iosurface)) == _shadowSeed && !forced) {
		pthread_mutex_unlock(&_shadowLock);
		return;
	}
	_shadowFrame = hm_tr_frame();
	__sync_fetch_and_add(&hm_shadow_copies, 1);
	if (forced) __sync_fetch_and_add(&hm_shadow_forced, 1);
	if (IOSurfaceLock(_iosurface, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) {
		pthread_mutex_unlock(&_shadowLock);
		return;
	}
	const double began = hm_now();
	if (_ycbcr != 0) {
		[self hakiosConvertYCbCr];
	} else {
		(void)hakios_metal_texture_replace(_texture, 0, 0, hakios_metal_texture_width(_texture), hakios_metal_texture_height(_texture),
						   [self hmShadowRows], (uint64_t)[self hmShadowRowBytes]);   /* (ws-hm-photos) */
		/* a copy something writes keeps what it took, for -hakiosWriteBackShadow to tell its own drawing from */
		if ((_usage & (MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget)) != 0 || _blitWritten) {   /* (ws-hm-alib) */
			const size_t bytes = [self hmShadowRowBytes] * [self hmShadowHeight];   /* (ws-hm-photos) */

			if (_shadowBase == NULL || _shadowBaseBytes < bytes) {
				free(_shadowBase);
				_shadowBase = malloc(bytes);
				_shadowBaseBytes = _shadowBase != NULL ? bytes : 0;
			}
			if (_shadowBase != NULL) {
				memcpy(_shadowBase, [self hmShadowRows], bytes);
			}
		}
	}
	IOSurfaceUnlock(_iosurface, kIOSurfaceLockReadOnly, NULL);
	_shadowSeed = seed;
	pthread_mutex_unlock(&_shadowLock);
	hm_fps_shadow(YES, hm_now() - began);
	if (hm_trace_on() || hm_now() - began > 0.008) {   /* (redfin hmv4) a surface copied in on the processor */
		const double ms = (hm_now() - began) * 1e3;

		hm_tr_event("surface %u copied in (%s, %zux%zu rows %zu): %.1f ms", IOSurfaceGetID(_iosurface), _ycbcr ? "YCbCr" : "rows",
			    IOSurfaceGetWidth(_iosurface), IOSurfaceGetHeight(_iosurface), IOSurfaceGetBytesPerRow(_iosurface), ms);
		if (ms > 8) hm_print("trace: surface %u copied in on the processor (%s, %zux%zu, rows %zu, seed %u): %.1f ms\n", IOSurfaceGetID(_iosurface),
				      _ycbcr ? "YCbCr converted" : "rows", IOSurfaceGetWidth(_iosurface), IOSurfaceGetHeight(_iosurface),
				      IOSurfaceGetBytesPerRow(_iosurface), seed, ms);
	}
}

- (void)hakiosSetIOSurface:(IOSurfaceRef)surface plane:(NSUInteger)plane
{
	if (surface != NULL) {
		CFRetain(surface);
	}
	if (_iosurface != NULL) {
		CFRelease(_iosurface);
	}
	if ((_iosurface == NULL) != (surface == NULL)) {   /* (redfin hmv8) */
		const long live = __sync_add_and_fetch(&hm_surf_live, surface != NULL ? 1 : -1);
		if (live > hm_surf_live_max) hm_surf_live_max = live;
	}
	_iosurface = surface;
	_iosurfacePlane = plane;
}
- (void)hakiosSetShareable:(BOOL)shareable { _shareable = shareable; }
- (BOOL)isShareable                 { return _shareable || _iosurface != NULL; }
- (BOOL)isSparse                    { return NO; }
- (NSUInteger)firstMipmapInTail     { return 0; }
- (NSUInteger)tailSizeInBytes       { return 0; }
- (MTLTextureCompressionType)compressionType { return MTLTextureCompressionTypeLossless; }
/* the identity: red 2, green 3, blue 4, alpha 5 (MTLTextureSwizzle). The catch-all's zeros would be four
 * MTLTextureSwizzleZero, a texture every channel of which reads 0. */
- (MTLTextureSwizzleChannels)swizzle { return _swizzled ? _swizzle : MTLTextureSwizzleChannelsDefault; }

/* what an argument buffer holds for this texture: the core's id, which a draw or dispatch reading the buffer finds the
 * texture by (a view of a level or slices is a texture of its own, with its own) */
- (MTLResourceID)gpuResourceID
{
	MTLResourceID rid = { hakios_metal_texture_resource_id(_texture) };

	return rid;
}

/* (GPU-55 G3.11) Shared texture handle via IOSurface Mach port (matching MTLSharedEventHandle pattern). */
- (id)newSharedTextureHandle
{
	if (_iosurface == NULL) {
		hm_refusal(self, _cmd, "only IOSurface-backed or newSharedTextureWithDescriptor: textures can create a shared handle; it returns nil");
		return nil;
	}
	Class hcls = NSClassFromString(@"MTLSharedTextureHandle");
	const SEL initSurfSel = sel_getUid("initWithIOSurface:label:");
	if (hcls != Nil && [hcls instancesRespondToSelector:initSurfSel]) {
		id h = ((id (*)(id, SEL, IOSurfaceRef, NSString *))objc_msgSend)([hcls alloc], initSurfSel, _iosurface, [self label]);
		if (h != nil) return h;
	}
	return [[NamiMetalSharedTextureHandle alloc] initWithDevice:_device iosurface:_iosurface
							pixelFormat:[self pixelFormat] usage:_usage label:[self label]];
}

/* A view is a second descriptor over the same memory. The one this plug-in makes is the view that changes nothing --
 * same format, type, every level, every slice -- which is what sokol-gfx asks for every image it samples (it binds
 * views, never images): such a view IS the texture under a second object, so it shares the parent's hakios texture and
 * keeps the parent alive. A view that reinterprets the format or picks out levels needs a descriptor of its own, which
 * hakios-metal does not make yet; LOUD because of what a quiet nil did in the earlier plug-in: CoreAnimation's
 * update_image stored it, unchecked, over a texture it already had, and images composited as nothing. */
- (NSUInteger)hakiosSliceCount
{
	const MTLTextureType t = [self textureType];

	return t == MTLTextureType2DArray || t == MTLTextureType1DArray || t == MTLTextureType2DMultisampleArray ? [self arrayLength] :
	       t == MTLTextureTypeCubeArray ? 6 * [self arrayLength] :
	       t == MTLTextureTypeCube ? 6 : 1;
}

- (id)hakiosViewWithPixelFormat:(MTLPixelFormat)pixelFormat textureType:(MTLTextureType)type levels:(NSRange)levels
			 slices:(NSRange)slices asked:(SEL)cmd
{
	NamiMetalTexture *view;

	if ([self pixelFormat] != (MTLPixelFormat)550 && [self pixelFormat] != (MTLPixelFormat)551) {
		pixelFormat = hm_xr10_format(pixelFormat);   /* (redfin hmv4, DSP-14: preserve 550/551 over b3a8) */
	}
	hakios_metal_texture *own = NULL;
	/* the texture's slices, as Metal counts a view's: a 2D array's layers, a cube's six faces, one for the rest */
	const NSUInteger allSlices = [self hakiosSliceCount];

	/* the whole texture as it is shares its handle; anything else (a level, a slice, another format of the same size a
	 * pixel -- MPS takes each level of a pyramid so) is the core's own view of the same memory */
	if (pixelFormat != [self pixelFormat] || type != [self textureType] || levels.location != 0 ||
	    levels.length != [self mipmapLevelCount] || slices.location != 0 || slices.length != allSlices) {
		own = hakios_metal_texture_new_view(_texture, (unsigned)pixelFormat, (unsigned)type, (unsigned)levels.location, (unsigned)levels.length,
						    (unsigned)slices.location, (unsigned)slices.length);
		if (own == NULL) {
			hm_print("refused: -[%s %s] format %lu type %lu levels %lu+%lu slices %lu+%lu of a texture of format %lu type %lu "
				 "with %lu levels: %s; it returns nil\n",
				 class_getName(object_getClass(self)), sel_getName(cmd), (unsigned long)pixelFormat, (unsigned long)type,
				 (unsigned long)levels.location, (unsigned long)levels.length, (unsigned long)slices.location,
				 (unsigned long)slices.length, (unsigned long)[self pixelFormat], (unsigned long)[self textureType],
				 (unsigned long)[self mipmapLevelCount], hakios_metal_error());
			return nil;
		}
	}
	view = [[NamiMetalTexture alloc] init];   /* -[_MTLObjectWithLabel init], as the designated initialiser above */
	if (view == nil) {
		if (own != NULL) hakios_metal_texture_free(own);
		return nil;
	}
	view->_parent = [self retain];
	view->_device = [_device retain];
	view->_texture = own != NULL ? own : _texture;
	view->_ownsView = own != NULL;
	view->_parentLevel = levels.location;
	view->_parentSlice = slices.location;
	view->_usage = _usage;
	view->_askedOptions = _askedOptions;
	view->_allowGPUOptimizedContents = _allowGPUOptimizedContents;
	view->_uniqueIdentifier = hm_next_resource_id();
	if (_iosurface != NULL) {
		[view hakiosSetIOSurface:_iosurface plane:_iosurfacePlane];
	}
	return view;
}

- (id)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat
{
	return [self hakiosViewWithPixelFormat:pixelFormat textureType:[self textureType]
					levels:NSMakeRange(0, [self mipmapLevelCount]) slices:NSMakeRange(0, [self hakiosSliceCount]) asked:_cmd];
}

- (id)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat textureType:(MTLTextureType)type levels:(NSRange)levels slices:(NSRange)slices
{
	return [self hakiosViewWithPixelFormat:pixelFormat textureType:type levels:levels slices:slices asked:_cmd];
}

- (id)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat textureType:(MTLTextureType)type levels:(NSRange)levels slices:(NSRange)slices
			    swizzle:(MTLTextureSwizzleChannels)swizzle
{
	NamiMetalTexture *view = [self hakiosViewWithPixelFormat:pixelFormat textureType:type levels:levels slices:slices asked:_cmd];
	hakios_metal_texture *swizzled;

	if (view == nil || (swizzle.red == MTLTextureSwizzleRed && swizzle.green == MTLTextureSwizzleGreen &&
			    swizzle.blue == MTLTextureSwizzleBlue && swizzle.alpha == MTLTextureSwizzleAlpha)) {
		return view;
	}
	/* the same memory through a descriptor of its own, its swizzle over the view's (the core composes them) */
	swizzled = hakios_metal_texture_new_swizzled(view->_texture, swizzle.red, swizzle.green, swizzle.blue, swizzle.alpha);
	if (swizzled == NULL) {
		hm_print("refused: a view swizzled (%u %u %u %u): %s; it returns nil\n", swizzle.red, swizzle.green, swizzle.blue, swizzle.alpha,
			 hakios_metal_error());
		[view release];
		return nil;
	}
	if (view->_ownsView) hakios_metal_texture_free(view->_texture);
	view->_texture = swizzled;
	view->_ownsView = YES;
	view->_swizzled = YES;
	view->_swizzle = swizzle;
	return view;
}

/* (GPU-44) the descriptor's own swizzle, laid over a texture just made: the memory through a descriptor of its own, as a swizzled
 * view has it. NO with the core's sentence. */
- (BOOL)hakiosSwizzle:(MTLTextureSwizzleChannels)swizzle
{
	hakios_metal_texture *swizzled;

	if (swizzle.red == MTLTextureSwizzleRed && swizzle.green == MTLTextureSwizzleGreen && swizzle.blue == MTLTextureSwizzleBlue &&
	    swizzle.alpha == MTLTextureSwizzleAlpha) {
		return YES;
	}
	swizzled = hakios_metal_texture_new_swizzled(_texture, swizzle.red, swizzle.green, swizzle.blue, swizzle.alpha);
	if (swizzled == NULL) return NO;
	hakios_metal_texture_free(_texture);
	_texture = swizzled;
	_swizzled = YES;
	_swizzle = swizzle;
	return YES;
}

/* iOS 27 (Metal 3/4): -[_MTLTexture newTextureViewWithDescriptor:] returns nil; CoreImage/WebGPU/QuartzCore
 * reference this selector. Read MTLTextureViewDescriptor properties dynamically so older SDK headers build. */
- (id)newTextureViewWithDescriptor:(id)descriptor
{
	if (descriptor == nil) {
		hm_print("refused: -[NamiMetalTexture newTextureViewWithDescriptor:] with nil descriptor; it returns nil\n");
		return nil;
	}
	SEL sFmt = sel_getUid("pixelFormat"), sType = sel_getUid("textureType"),
	    sLvls = sel_getUid("levelRange"), sLvlsOld = sel_getUid("levels"),
	    sSlcs = sel_getUid("sliceRange"), sSlcsOld = sel_getUid("slices"),
	    sSwz = sel_getUid("swizzle");
	MTLPixelFormat fmt = [descriptor respondsToSelector:sFmt] ?
		((MTLPixelFormat (*)(id, SEL))objc_msgSend)(descriptor, sFmt) : [self pixelFormat];
	MTLTextureType type = [descriptor respondsToSelector:sType] ?
		((MTLTextureType (*)(id, SEL))objc_msgSend)(descriptor, sType) : [self textureType];
	NSRange levels = [descriptor respondsToSelector:sLvls] ?
		((NSRange (*)(id, SEL))objc_msgSend)(descriptor, sLvls) :
		([descriptor respondsToSelector:sLvlsOld] ?
			((NSRange (*)(id, SEL))objc_msgSend)(descriptor, sLvlsOld) :
			NSMakeRange(0, [self mipmapLevelCount]));
	const NSUInteger allSlices = [self textureType] == MTLTextureType2DArray || [self textureType] == MTLTextureType1DArray ||
				     [self textureType] == MTLTextureType2DMultisampleArray ? [self arrayLength] :
				     [self textureType] == MTLTextureTypeCubeArray ? 6 * [self arrayLength] :
				     [self textureType] == MTLTextureTypeCube ? 6 : 1;
	NSRange slices = [descriptor respondsToSelector:sSlcs] ?
		((NSRange (*)(id, SEL))objc_msgSend)(descriptor, sSlcs) :
		([descriptor respondsToSelector:sSlcsOld] ?
			((NSRange (*)(id, SEL))objc_msgSend)(descriptor, sSlcsOld) :
			NSMakeRange(0, allSlices));
	MTLTextureSwizzleChannels swizzle = [descriptor respondsToSelector:sSwz] ?
		((MTLTextureSwizzleChannels (*)(id, SEL))objc_msgSend)(descriptor, sSwz) :
		MTLTextureSwizzleChannelsDefault;
	return [self newTextureViewWithPixelFormat:fmt textureType:type levels:levels slices:slices swizzle:swizzle];
}

/* --- <MTLTexture>: the bytes --- */

/* a level or slice this texture has not got, a region with depth, or no bytes at all: refused by name and nothing is
 * copied, because a copy into level 0 instead would read as a result */
- (BOOL)hakiosRegion:(MTLRegion)region level:(NSUInteger)level slice:(NSUInteger)slice bytes:(const void *)bytes isFor:(const char *)what
{
	const BOOL layered = hm_layered(hakios_metal_texture_type(_texture));
	if (level >= hakios_metal_texture_levels(_texture) || (slice != 0 && !(layered && slice < hakios_metal_texture_depth(_texture)))) {
		hm_print("refused: %s of level %lu, slice %lu: this texture has %u level(s) and one slice; nothing is copied\n",
			 what, (unsigned long)level, (unsigned long)slice, hakios_metal_texture_levels(_texture));
		return NO;
	}
	if ((region.origin.z != 0 || region.size.depth != 1) && hakios_metal_texture_type(_texture) != MTLTextureType3D) {
		hm_print("refused: %s of a region at z %lu with depth %lu: a 2D texture has z 0 and depth 1; nothing is copied\n",
			 what, (unsigned long)region.origin.z, (unsigned long)region.size.depth);
		return NO;
	}
	if (bytes == NULL) {
		hm_print("refused: %s with no bytes; nothing is copied\n", what);
		return NO;
	}
	return YES;
}

/* The 4-argument form is Apple's own convenience over the 6-argument one: -[IOGPUMetalTexture replaceRegion:mipmapLevel:
 * withBytes:bytesPerRow:] sends the 6-argument form with slice 0 and bytesPerImage 0, and AGXTexture overrides only the
 * 6-argument forms. The same shape here, so that one implementation holds every rule. */
- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level withBytes:(const void *)bytes bytesPerRow:(NSUInteger)bytesPerRow
{
	[self replaceRegion:region mipmapLevel:level slice:0 withBytes:bytes bytesPerRow:bytesPerRow bytesPerImage:0];
}

- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice withBytes:(const void *)bytes
	  bytesPerRow:(NSUInteger)bytesPerRow bytesPerImage:(NSUInteger)bytesPerImage
{
	if (![self hakiosRegion:region level:level slice:slice bytes:bytes isFor:"replaceRegion"]) {
		return;
	}
	/* a 2D array's layer SLICE, or a cube's face: the core's slice copy, one slice at the layer */
	if (hm_layered(hakios_metal_texture_type(_texture))) {
		if (hakios_metal_texture_replace_3d(_texture, (unsigned)level, (unsigned)region.origin.x, (unsigned)region.origin.y, (unsigned)slice, (unsigned)region.size.width,
						    (unsigned)region.size.height, 1, bytes, bytesPerRow, bytesPerImage) != 0) {
			hm_print("refused: replaceRegion of %lux%lu of layer %lu of a 2D array: %s; nothing is copied\n", (unsigned long)region.size.width,
				 (unsigned long)region.size.height, (unsigned long)slice, hakios_metal_error());
		}
		return;
	}
	/* a 3D texture's slices, each image BYTES_PER_IMAGE further on in the caller's memory (ignored for one image) */
	if (hakios_metal_texture_type(_texture) == MTLTextureType3D) {
		if (hakios_metal_texture_replace_3d(_texture, (unsigned)level, (unsigned)region.origin.x, (unsigned)region.origin.y, (unsigned)region.origin.z,
						    (unsigned)region.size.width, (unsigned)region.size.height, (unsigned)region.size.depth, bytes,
						    bytesPerRow, bytesPerImage) != 0) {
			hm_print("refused: replaceRegion of %lux%lux%lu of a 3D texture: %s; nothing is copied\n", (unsigned long)region.size.width,
				 (unsigned long)region.size.height, (unsigned long)region.size.depth, hakios_metal_error());
		}
		return;
	}
	/* BYTES_PER_ROW is the CALLER's stride for the caller's memory; the texture's rows are hakios-metal's pitch apart, and
	 * the core copies row by row between the two (a region outside the texture, or a stride shorter than its rows, is
	 * its refusal, with the numbers) */
	const BOOL hmwbOk = hakios_metal_texture_replace_level(_texture, (unsigned)level, (unsigned)region.origin.x, (unsigned)region.origin.y,
					       (unsigned)region.size.width, (unsigned)region.size.height, bytes, bytesPerRow) == 0;
	if (hmwbOk) [self hmwbPutRegion:region level:level bytes:bytes bytesPerRow:bytesPerRow];   /* (ws-hm-alib) HM_BLIT_WB */
	if (!hmwbOk) {
		hm_print("refused: replaceRegion of %lux%lu at (%lu, %lu), the caller's rows %lu bytes apart: %s; nothing is copied\n",
			 (unsigned long)region.size.width, (unsigned long)region.size.height, (unsigned long)region.origin.x,
			 (unsigned long)region.origin.y, (unsigned long)bytesPerRow, hakios_metal_error());
	}
}

- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)bytesPerRow fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level
{
	[self getBytes:bytes bytesPerRow:bytesPerRow bytesPerImage:0 fromRegion:region mipmapLevel:level slice:0];
}

- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)bytesPerRow bytesPerImage:(NSUInteger)bytesPerImage fromRegion:(MTLRegion)region
     mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice
{
	if (![self hakiosRegion:region level:level slice:slice bytes:bytes isFor:"getBytes"]) {
		return;
	}
	if (hm_layered(hakios_metal_texture_type(_texture))) {
		if (hakios_metal_texture_read_3d(_texture, (unsigned)level, (unsigned)region.origin.x, (unsigned)region.origin.y, (unsigned)slice, (unsigned)region.size.width,
						 (unsigned)region.size.height, 1, bytes, bytesPerRow, bytesPerImage) != 0) {
			hm_print("refused: getBytes of %lux%lu of layer %lu of a 2D array: %s; nothing is copied\n", (unsigned long)region.size.width,
				 (unsigned long)region.size.height, (unsigned long)slice, hakios_metal_error());
		}
		return;
	}
	if (hakios_metal_texture_type(_texture) == MTLTextureType3D) {
		if (hakios_metal_texture_read_3d(_texture, (unsigned)level, (unsigned)region.origin.x, (unsigned)region.origin.y, (unsigned)region.origin.z,
						 (unsigned)region.size.width, (unsigned)region.size.height, (unsigned)region.size.depth, bytes, bytesPerRow,
						 bytesPerImage) != 0) {
			hm_print("refused: getBytes of %lux%lux%lu of a 3D texture: %s; nothing is copied\n", (unsigned long)region.size.width,
				 (unsigned long)region.size.height, (unsigned long)region.size.depth, hakios_metal_error());
		}
		return;
	}
	if (hakios_metal_texture_read_level(_texture, (unsigned)level, (unsigned)region.origin.x, (unsigned)region.origin.y,
					    (unsigned)region.size.width, (unsigned)region.size.height, bytes, bytesPerRow) != 0) {
		hm_print("refused: getBytes of %lux%lu at (%lu, %lu), the caller's rows %lu bytes apart: %s; nothing is copied\n",
			 (unsigned long)region.size.width, (unsigned long)region.size.height, (unsigned long)region.origin.x,
			 (unsigned long)region.origin.y, (unsigned long)bytesPerRow, hakios_metal_error());
	}
}

/* --- <MTLTextureSPI> --- */

- (BOOL)isCompressed                      { return NO; }   /* linear rows; no lossless compression on this GPU's path */
- (NSInteger)compressionFeedback          { return 0; }
- (BOOL)isDrawable                        { return NO; }   /* no CAMetalLayer hands these out */
- (unsigned)swizzleKey                    { return 0; }    /* the identity swizzle's key */
- (NSUInteger)numFaces
{
	const MTLTextureType t = [self textureType];

	return (t == MTLTextureTypeCube || t == MTLTextureTypeCubeArray) ? 6 : 1;
}
- (NSUInteger)rotation                    { return 0; }
- (uint64_t)uniqueIdentifier              { return _uniqueIdentifier; }
- (uint64_t)gpuHandle                     { return _uniqueIdentifier; }
- (uint64_t)gpuAddress                    { return hakios_metal_texture_gpu_address(_texture); }   /* real: the Bo's */
- (uint64_t)sparseSurfaceDefaultValue     { return 0; }    /* nothing is sparse, so nothing is unmapped */

/* the index in a resource table, for argument buffers: there is no table here (the dispatch binds by descriptor), so the
 * answer is 0 and the line is what makes a caller that writes it somewhere readable in the log */
- (NSUInteger)resourceIndex
{
	HM_ONCE("a texture's resourceIndex was asked for; this plug-in has no resource table (no argument buffers), and answers 0\n");
	return 0;
}

/* --- <MTLTextureImplementation> --- */

/* what Metal's diagnostics print for this texture; the argument is Apple's indent level */
- (NSString *)formattedDescription:(NSUInteger)level
{
	(void)level;
	return [NSString stringWithFormat:@"<%s %p \"%@\": %lux%lu, pixel format %lu, usage %#lx, rows %lu bytes apart (the GPU's "
					  "pitch), GPU address %#llx, id %llu>", class_getName(object_getClass(self)), self, [self label],
					  (unsigned long)[self width], (unsigned long)[self height], (unsigned long)[self pixelFormat],
					  (unsigned long)_usage, (unsigned long)[self bufferBytesPerRow],
					  (unsigned long long)hakios_metal_texture_gpu_address(_texture), (unsigned long long)_uniqueIdentifier];
}

@end

@implementation NamiMetalTexture (HMBlitWB)

/* the SHADOW texture whose copy this is: itself, or the one a view (of a view) is of; nil for any other */
- (NamiMetalTexture *)hmwbRoot
{
	if (_parent != nil) return [_parent hmwbRoot];
	return _shadow && _iosurface != NULL ? self : nil;
}

/* a blit reads this texture: the copy as the surface is now (the seed moved), as for a sampled texture */
- (void)hmwbBlitRead:(id)cb
{
	if (!hm_blit_wb() || [self hmwbRoot] == nil) return;
	[self hakiosRefreshShadow];
	[self hakiosShadowUse:cb writer:NO];
	__sync_fetch_and_add(&hm_wb_blit_reads, 1);
}

/* a blit writes this texture at LEVEL: the copy made current first (a blit into part of it keeps the rest), a base kept
 * (what the write-back tells the blit's bytes from), and the copy written back when CB completes -- listed once a buffer */
- (BOOL)hmwbBlitWrite:(id)cb level:(NSUInteger)level
{
	NamiMetalTexture *root = hm_blit_wb() ? [self hmwbRoot] : nil;

	if (root == nil || cb == nil || ![cb isKindOfClass:[NamiMetalCommandBuffer class]]) return NO;
	if (level + (_parent != nil ? _parentLevel : 0) != 0 || root->_ycbcr != 0 || root->_ycbcrNative || root->_hmPlaneShadow) {   /* (ws-hm-photos) */
		__sync_fetch_and_add(&hm_wb_blit_skipped, 1);
		HM_ONCE("blit wb: a blit into level %lu of a surface's copy (or a YCbCr copy) is not written back: a surface has level 0 only\n",
				(unsigned long)level);
		return NO;
	}
	[root hakiosMarkBlitWritten];
	[root hakiosRefreshShadow];
	pthread_mutex_lock(&root->_shadowLock);
	if (root->_shadowBase == NULL) {
		const size_t bytes = IOSurfaceGetBytesPerRow(root->_iosurface) * IOSurfaceGetHeight(root->_iosurface);

		if (IOSurfaceLock(root->_iosurface, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess) {
			uint8_t *b = malloc(bytes);

			if (b != NULL) {
				memcpy(b, IOSurfaceGetBaseAddress(root->_iosurface), bytes);
				root->_shadowBase = b;
				root->_shadowBaseBytes = bytes;
			}
			IOSurfaceUnlock(root->_iosurface, kIOSurfaceLockReadOnly, NULL);
		}
	}
	pthread_mutex_unlock(&root->_shadowLock);
	if ([(NamiMetalCommandBuffer *)cb hakiosAddWriteBack:root blit:YES]) {
		[root hakiosShadowUse:cb writer:YES];   /* HM_SHADOW_WAIT: a writer until its write-back has run */
	}
	return YES;
}

/* replaceRegion on a SHADOW copy: the caller's rows into the surface too (and the copy's base, so a later write-back
 * does not take them for GPU drawing); 2D level 0 of an uncompressed format of the copy's own pixel size */
- (void)hmwbPutRegion:(MTLRegion)region level:(NSUInteger)level bytes:(const void *)bytes bytesPerRow:(NSUInteger)bytesPerRow
{
	NamiMetalTexture *root = hm_blit_wb() ? [self hmwbRoot] : nil;

	if (root == nil || bytes == NULL || level + (_parent != nil ? _parentLevel : 0) != 0 || root->_ycbcr != 0 || root->_ycbcrNative ||
	    root->_hmPlaneShadow) {   /* (ws-hm-photos) */
		if (root != nil && root->_hmPlaneShadow) HM_ONCE("HM_PLANE_SHADOW: replaceRegion into a plane's copy is not written into the surface\n");
		return;
	}
	IOSurfaceRef s = root->_iosurface;
	const unsigned bpp = hakios_metal_texture_bytes_per_pixel(root->_texture), fmt = hakios_metal_texture_format(root->_texture);
	const size_t bpr = IOSurfaceGetBytesPerRow(s);

	if (bpp == 0 || (fmt >= 130 && fmt <= 236) || hakios_metal_texture_bytes_per_pixel(_texture) != bpp ||
		region.origin.x + region.size.width > IOSurfaceGetWidth(s) || region.origin.y + region.size.height > IOSurfaceGetHeight(s) ||
		(region.origin.x + region.size.width) * bpp > bpr || bytesPerRow < region.size.width * bpp) {
		HM_ONCE("replaceRegion wb: a region of a surface's copy is not written into the surface (format %u, %u bytes a pixel)\n", fmt, bpp);
		return;
	}
	pthread_mutex_lock(&root->_shadowLock);
	const BOOL current = IOSurfaceGetSeed(s) == root->_shadowSeed;

	if (IOSurfaceLock(s, 0, NULL) != kIOReturnSuccess) {
		pthread_mutex_unlock(&root->_shadowLock);
		return;
	}
	uint8_t *surface = IOSurfaceGetBaseAddress(s);

	for (NSUInteger y = 0; y < region.size.height; y++) {
		const size_t at = (region.origin.y + y) * bpr + region.origin.x * bpp;
		const size_t rowCopy = region.size.width * bpp;
		const uint8_t *row = (const uint8_t *)bytes + y * bytesPerRow;

		memcpy(surface + at, row, rowCopy);
		if (root->_shadowBase != NULL && at <= root->_shadowBaseBytes && rowCopy <= root->_shadowBaseBytes - at) {
			memcpy(root->_shadowBase + at, row, rowCopy);
		}
	}
	IOSurfaceUnlock(s, 0, NULL);
	/* (GPU-49) a copy that was behind its surface stays behind: the next use takes the rest of it in, these rows with it */
	if (current) root->_shadowSeed = IOSurfaceGetSeed(s);
	pthread_mutex_unlock(&root->_shadowLock);
	__sync_fetch_and_add(&hm_wb_put, 1);
}

/* a blit target's write-back has run (or was deferred to a later writer's, which carries it): counted, and with HM_DD
 * one line, the surface's own memory probed after it */
- (void)hmwbNoteBlitWriteBack:(id)cb deferred:(BOOL)deferred seed:(uint32_t)seed ms:(double)ms
{

	__sync_fetch_and_add(deferred ? &hm_wb_blit_deferred : &hm_wb_blit, 1);
	(void)cb; (void)deferred; (void)seed; (void)ms;
}
@end

@implementation NamiMetalDepthStencilState

- (instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLDepthStencilDescriptor *)descriptor
{
	self = [super init];
	if (self == nil) {
		return nil;
	}
	_device = [device retain];
	_label = [[descriptor label] copy];
	_compare = (unsigned)[descriptor depthCompareFunction];
	_write = [descriptor isDepthWriteEnabled];
	/* a face Metal leaves nil is its default, Always / Keep / Keep / Keep with all-ones masks; the test is on only when
	 * some face can change a pixel's fate or the stencil, so that a state with the default faces costs no stencil
	 * registers and binds on a pass with no stencil attachment as Metal lets it */
	{
		MTLStencilDescriptor *faces[2] = { [descriptor frontFaceStencil], [descriptor backFaceStencil] };
		struct hakios_metal_stencil_face *out[2] = { &_front, &_back };

		for (int i = 0; i < 2; i++) {
			MTLStencilDescriptor *f = faces[i];
			struct hakios_metal_stencil_face *o = out[i];

			o->compare = f != nil ? (unsigned)[f stencilCompareFunction] : (unsigned)MTLCompareFunctionAlways;
			o->stencil_fail = f != nil ? (unsigned)[f stencilFailureOperation] : (unsigned)MTLStencilOperationKeep;
			o->depth_fail = f != nil ? (unsigned)[f depthFailureOperation] : (unsigned)MTLStencilOperationKeep;
			o->pass = f != nil ? (unsigned)[f depthStencilPassOperation] : (unsigned)MTLStencilOperationKeep;
			o->read_mask = f != nil ? (unsigned)[f readMask] & 0xff : 0xff;
			o->write_mask = f != nil ? (unsigned)[f writeMask] & 0xff : 0xff;
			if (o->compare != (unsigned)MTLCompareFunctionAlways || o->stencil_fail != (unsigned)MTLStencilOperationKeep ||
			    o->depth_fail != (unsigned)MTLStencilOperationKeep || o->pass != (unsigned)MTLStencilOperationKeep) {
				_stencil = YES;
			}
		}
	}
	return self;
}

- (void)dealloc
{
	[_device release];
	[_label release];
	[super dealloc];
}

- (NSString *)label { return _label; }
- (id<MTLDevice>)device { return _device; }
- (MTLResourceID)gpuResourceID { MTLResourceID r = { 0 }; return r; }   /* argument buffers are not served */
- (unsigned)hakiosDepthCompare { return _compare; }
- (BOOL)hakiosDepthWrite { return _write; }
- (BOOL)hakiosStencil { return _stencil; }
- (const struct hakios_metal_stencil_face *)hakiosStencilFront { return &_front; }
- (const struct hakios_metal_stencil_face *)hakiosStencilBack { return &_back; }

@end

@implementation NamiMetalSamplerState

/* the base declares <MTLSamplerStateSPI>, which adopts the public protocol; declared again here so that a
 * conformsToProtocol: on the public name is a static yes whatever the SPI's adoption list says in this Metal */
+ (void)load
{
	hm_adopt(self, @protocol(MTLSamplerState), "MTLSamplerState");
}

HM_REFUSES_OUT_LOUD

- (instancetype)initWithHakiosDevice:(NamiMetalDevice *)device sampler:(hakios_metal_sampler *)sampler descriptor:(MTLSamplerDescriptor *)descriptor
{
	/* the designated initialiser, given only what -newSamplerStateWithDescriptor: has already checked it accepts: it
	 * keeps the device (retained), the label (copied) and the pixel format, and answers <MTLSamplerState> from them */
	self = [super initWithDevice:device samplerDescriptor:descriptor];
	if (self == nil) {
		hakios_metal_sampler_free(sampler);
		return nil;
	}
	_hakiosSampler = sampler;
	_hakiosUniqueIdentifier = hm_next_resource_id();
	_hakiosDevice = device;
	_hakiosDescriptor = [descriptor copy];
	return self;
}

/* (GPU-44) the encoders' -set...SamplerState:lodMinClamp:lodMaxClamp:atIndex: replace the sampler's own two clamps for that
 * binding. The hardware has them in the sampler's words (TEX_SAMP_1), so the binding gets a sampler of its own, made
 * once a pair (in the words' 1/256 steps) and kept here: a texture streamed in level by level moves its clamp a few
 * steps, then stays. A clamp the core refuses binds the sampler as it was made. */
- (NamiMetalSamplerState *)hakiosClampedTo:(float)lodMinClamp max:(float)lodMaxClamp
{
	const float lo = lodMinClamp > 0.0f ? MIN(lodMinClamp, 16.0f) : 0.0f, hi = lodMaxClamp > 0.0f ? MIN(lodMaxClamp, 16.0f) : 0.0f;
	const float ownLo = MIN(MAX([_hakiosDescriptor lodMinClamp], 0.0f), 16.0f), ownHi = MIN(MAX([_hakiosDescriptor lodMaxClamp], 0.0f), 16.0f);
	const unsigned key = (unsigned)(lo * 256.0f) << 16 | (unsigned)(hi * 256.0f);
	NamiMetalSamplerState *made;

	if (key == ((unsigned)(ownLo * 256.0f) << 16 | (unsigned)(ownHi * 256.0f))) return self;
	@synchronized (self) {
		if ((made = [_hakiosClamped objectForKey:@(key)]) == nil) {
			MTLSamplerDescriptor *d = [_hakiosDescriptor copy];

			[d setLodMinClamp:lo];
			[d setLodMaxClamp:hi >= 16.0f ? FLT_MAX : hi];
			made = [[(id<MTLDevice>)_hakiosDevice newSamplerStateWithDescriptor:d] autorelease];
			[d release];
			if (made == nil) return self;
			if (_hakiosClamped == nil) _hakiosClamped = [[NSMutableDictionary alloc] init];
			if ([_hakiosClamped count] >= 64) [_hakiosClamped removeAllObjects];   /* (an encoder retains the one it bound) */
			[_hakiosClamped setObject:made forKey:@(key)];
		}
		return [[made retain] autorelease];
	}
}

- (void)dealloc
{
	[_hakiosDescriptor release];
	[_hakiosClamped release];
	if (_hakiosSampler != NULL) {
		hakios_metal_sampler_free(_hakiosSampler);   /* a dispatch copied its four words; nothing in flight points at it */
	}
	[super dealloc];
}

- (hakios_metal_sampler *)hakiosSampler { return _hakiosSampler; }

/* The base's -gpuResourceID is -gpuHandle is -uniqueIdentifier, and the last is a nil-stub: a sampler would have
 * gpuResourceID 0, which an argument-buffer encoder would write as a handle. uniqueIdentifier is answered from the
 * textures' counter (never 0, never an address); gpuResourceID is the core's id, what an argument buffer holds for the
 * sampler and a draw or dispatch reading it finds the sampler by. */
- (uint64_t)uniqueIdentifier { return _hakiosUniqueIdentifier; }
- (MTLResourceID)gpuResourceID
{
	MTLResourceID rid = { hakios_metal_sampler_resource_id(_hakiosSampler) };

	return rid;
}

@end

/* ============================================================================================================
 * Visible function handles and tables (GPU-55 G1.2)
 * ============================================================================================================ */

@implementation NamiMetalFunctionHandle

+ (void)load
{
	hm_adopt(self, @protocol(MTLFunctionHandle), "MTLFunctionHandle");
}

HM_REFUSES_OUT_LOUD

- (instancetype)initWithHakiosDevice:(NamiMetalDevice *)device name:(NSString *)name
			functionType:(MTLFunctionType)type index:(uint32_t)index
{
	self = [super init];
	if (self == nil) return nil;
	_device = [device retain];
	_name = [name copy];
	_functionType = type;
	_hakiosIndex = index;
	_hakiosUniqueIdentifier = hm_next_resource_id();
	return self;
}

- (void)dealloc
{
	[_device release];
	[_name release];
	[super dealloc];
}

- (id)device                       { return _device; }
- (NSString *)name                 { return _name; }
- (MTLFunctionType)functionType    { return _functionType; }
- (uint32_t)hakiosIndex            { return _hakiosIndex; }
- (uint64_t)uniqueIdentifier       { return _hakiosUniqueIdentifier; }
- (MTLResourceID)gpuResourceID
{
	MTLResourceID rid = { _hakiosUniqueIdentifier };
	return rid;
}

@end

@implementation NamiMetalVisibleFunctionTable

+ (void)load
{
	hm_adopt(self, @protocol(MTLVisibleFunctionTable), "MTLVisibleFunctionTable");
}

HM_REFUSES_OUT_LOUD

- (instancetype)initWithHakiosDevice:(NamiMetalDevice *)device functionCount:(NSUInteger)count
{
	self = [super init];
	if (self == nil) return nil;
	const NSUInteger n = count > 0 ? count : 1;
	_device = [device retain];
	_functionCount = count;
	_lock = OS_UNFAIR_LOCK_INIT;
	_hakiosUniqueIdentifier = hm_next_resource_id();
	_entries = (uint32_t *)calloc(n, sizeof(uint32_t));
	if (_entries == NULL) {
		[self release];
		return nil;
	}
	_buffer = [device newBufferWithLength:n * sizeof(uint32_t) options:0];
	if (_buffer == nil) {
		[self release];
		return nil;
	}
	void *p = [(id<MTLBuffer>)_buffer contents];
	if (p != NULL) {
		memset(p, 0, n * sizeof(uint32_t));
	}
	return self;
}

- (void)dealloc
{
	free(_entries);
	[_buffer release];
	[_device release];
	[super dealloc];
}

- (void)setFunction:(id<MTLFunctionHandle>)function atIndex:(NSUInteger)index
{
	if (index >= _functionCount) return;
	uint32_t fid = 0;
	if (function != nil) {
		if ([function isKindOfClass:[NamiMetalFunctionHandle class]]) {
			fid = [(NamiMetalFunctionHandle *)function hakiosIndex];
		} else {
			HM_ONCE("refused: -[MTLVisibleFunctionTable setFunction:atIndex:] received foreign handle class %s\n",
				class_getName(object_getClass(function)));
		}
	}
	os_unfair_lock_lock(&_lock);
	_entries[index] = fid;
	uint32_t *gpu = (uint32_t *)[(id<MTLBuffer>)_buffer contents];
	if (gpu != NULL) {
		gpu[index] = fid;
	}
	os_unfair_lock_unlock(&_lock);
}

- (void)setFunctions:(const id<MTLFunctionHandle> *)functions withRange:(NSRange)range
{
	if (functions == NULL) return;
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setFunction:functions[i] atIndex:range.location + i];
	}
}

- (NamiMetalBuffer *)hakiosBuffer { return _buffer; }

- (NamiMetalBuffer *)hakiosSnapshotForCommandBuffer:(NamiMetalCommandBuffer *)cb offset:(NSUInteger *)outOffset
{
	const NSUInteger n = _functionCount > 0 ? _functionCount : 1;
	const NSUInteger bytes = n * sizeof(uint32_t);
	if (cb != nil && n <= 256) {
		uint32_t tmp[256];
		os_unfair_lock_lock(&_lock);
		memcpy(tmp, _entries, bytes);
		os_unfair_lock_unlock(&_lock);
		NSUInteger off = 0;
		NamiMetalBuffer *arena = [cb hakiosArenaBytes:tmp length:bytes offset:&off];
		if (arena != nil) {
			if (outOffset != NULL) *outOffset = off;
			return arena;
		}
	}
	if (outOffset != NULL) *outOffset = 0;
	return _buffer;
}

- (id)device                                     { return _device; }
- (MTLCPUCacheMode)cpuCacheMode                  { return MTLCPUCacheModeDefaultCache; }
- (MTLStorageMode)storageMode                    { return MTLStorageModePrivate; }
- (MTLHazardTrackingMode)hazardTrackingMode      { return MTLHazardTrackingModeTracked; }
- (MTLResourceOptions)resourceOptions            { return MTLResourceStorageModePrivate; }
- (id<MTLHeap>)heap                              { return nil; }
- (NSUInteger)heapOffset                         { return 0; }
- (NSUInteger)allocatedSize                      { return _buffer != nil ? [(id<MTLBuffer>)_buffer length] : 0; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { (void)state; return MTLPurgeableStateNonVolatile; }
- (void)makeAliasable                            {}
- (BOOL)isAliasable                              { return NO; }
- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)task_id_token { (void)task_id_token; return KERN_SUCCESS; }
- (uint64_t)uniqueIdentifier                     { return _hakiosUniqueIdentifier; }
- (MTLResourceID)gpuResourceID
{
	MTLResourceID rid = { _buffer != nil ? [(id<MTLBuffer>)_buffer gpuAddress] : _hakiosUniqueIdentifier };
	return rid;
}

@end

/* ============================================================================================================
 * The compute pipeline state: one compiled kernel
 * ============================================================================================================ */

@implementation NamiMetalComputePipelineState

+ (void)load
{
	hm_adopt(self, @protocol(MTLComputePipelineState), "MTLComputePipelineState");
}

HM_REFUSES_OUT_LOUD

- (instancetype)initWithHakiosDevice:(NamiMetalDevice *)device kernel:(hakios_metal_kernel *)kernel descriptor:(id)descriptor
{
	self = [super initWithDevice:device pipelineStateDescriptor:descriptor];
	if (self == nil) {
		hakios_metal_kernel_free(kernel);
		return nil;
	}
	_device = [device retain];
	_kernel = kernel;
	_label = [[descriptor label] copy];
	_hakiosUniqueIdentifier = hm_next_resource_id();
	_supportICB = (descriptor != nil && [descriptor respondsToSelector:@selector(supportIndirectCommandBuffers)] &&
		       [(MTLComputePipelineDescriptor *)descriptor supportIndirectCommandBuffers]) ? YES : NO;
	return self;
}

- (void)dealloc
{
	if (_kernel != NULL) {
		hakios_metal_kernel_free(_kernel);   /* a dispatch in flight keeps its own reference */
	}
	[_air release];
	[_linkedNames release];
	[_linkedAir release];
	[_linkedTypes release];
	[_device release];
	[_label release];
	[super dealloc];
}

- (hakios_metal_kernel *)hakiosKernel { return _kernel; }

- (void)hakiosSetBitcode:(NSData *)air constants:(const hakios_metal_constant *)constants count:(unsigned)count
	     linkedNames:(NSArray *)names air:(NSArray *)linkedAir types:(NSArray *)types
{
	[air retain];
	[_air release];
	_air = air;
	_constantCount = count > 128 ? 128 : count;
	if (_constantCount != 0 && constants != NULL) {
		memcpy(_constants, constants, _constantCount * sizeof(hakios_metal_constant));
	}
	NSArray *nc = [names copy], *ac = [linkedAir copy], *tc = [types copy];
	[_linkedNames release];
	[_linkedAir release];
	[_linkedTypes release];
	_linkedNames = nc;
	_linkedAir = ac;
	_linkedTypes = tc;
}

- (id)functionHandleWithName:(NSString *)name
{
	if (name == nil || _linkedNames == nil) return nil;
	NSUInteger idx = [_linkedNames indexOfObject:name];
	if (idx == NSNotFound) return nil;
	MTLFunctionType ft = idx < [_linkedTypes count] ? (MTLFunctionType)[_linkedTypes[idx] unsignedIntegerValue] : MTLFunctionTypeVisible;
	return [[[NamiMetalFunctionHandle alloc] initWithHakiosDevice:_device name:name functionType:ft index:(uint32_t)(idx + 1)] autorelease];
}

- (id)functionHandleWithFunction:(id<MTLFunction>)function
{
	return function != nil ? [self functionHandleWithName:[function name]] : nil;
}

- (id)newVisibleFunctionTableWithDescriptor:(MTLVisibleFunctionTableDescriptor *)descriptor
{
	NSUInteger count = descriptor != nil ? [descriptor functionCount] : 0;
	return [[NamiMetalVisibleFunctionTable alloc] initWithHakiosDevice:_device functionCount:count];
}

- (id)newComputePipelineStateWithAdditionalBinaryFunctions:(NSArray<id<MTLFunction>> *)functions error:(NSError **)error
{
	if (_air == nil || [_air length] == 0) {
		if (error != NULL) {
			*error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorInternal
						 userInfo:@{ NSLocalizedDescriptionKey: @"compute pipeline has no retained AIR bitcode for additional binary functions" }];
		}
		return nil;
	}
	NSMutableArray *names = [NSMutableArray arrayWithArray:_linkedNames ?: @[]];
	NSMutableArray *airs = [NSMutableArray arrayWithArray:_linkedAir ?: @[]];
	NSMutableArray *types = [NSMutableArray arrayWithArray:_linkedTypes ?: @[]];
	SEL bitcodeSel = sel_getUid("bitcodeData");
	for (id f in functions ?: @[]) {
		NSString *fname = [f name];
		if (fname == nil || [names containsObject:fname]) continue;
		NSData *fAir = [f respondsToSelector:bitcodeSel] ? ((NSData *(*)(id, SEL))objc_msgSend)(f, bitcodeSel) : nil;
		if (fAir == nil || [fAir length] == 0) {
			if (error != NULL) {
				*error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorUnsupported
							 userInfo:@{ NSLocalizedDescriptionKey: [NSString stringWithFormat:@"additional binary function %@ has no AIR bitcode", fname] }];
			}
			return nil;
		}
		[names addObject:fname];
		[airs addObject:fAir];
		MTLFunctionType ft = [f respondsToSelector:@selector(functionType)] ? [(id<MTLFunction>)f functionType] : MTLFunctionTypeVisible;
		[types addObject:@((NSUInteger)ft)];
	}
	const unsigned n = (unsigned)MIN([names count], (NSUInteger)256);
	hakios_metal_linked linked[256];
	for (unsigned i = 0; i < n; i++) {
		NSData *d = airs[i];
		linked[i].name = [names[i] UTF8String];
		linked[i].bitcode = [d bytes];
		linked[i].size = [d length];
	}
	hakios_metal_kernel *k = hakios_metal_kernel_compile_bitcode_linked([_air bytes], [_air length], _constants, _constantCount, linked, n);
	if (k == NULL) {
		if (error != NULL) {
			const char *why = hakios_metal_error();
			*error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorInternal
						 userInfo:@{ NSLocalizedDescriptionKey: [NSString stringWithUTF8String:why ? why : "compile failed"] }];
		}
		return nil;
	}
	Class internal = objc_getClass("MTLComputePipelineDescriptorInternal");
	id desc = internal != Nil ? [[internal alloc] init] : (id)[[MTLComputePipelineDescriptor alloc] init];
	if (_label != nil) [desc setLabel:_label];
	if (_supportICB && [desc respondsToSelector:@selector(setSupportIndirectCommandBuffers:)]) {
		[(MTLComputePipelineDescriptor *)desc setSupportIndirectCommandBuffers:YES];
	}
	NamiMetalComputePipelineState *pso = [[NamiMetalComputePipelineState alloc] initWithHakiosDevice:_device kernel:k descriptor:desc];
	[desc release];
	[pso hakiosSetBitcode:_air constants:_constants count:_constantCount linkedNames:names air:airs types:types];
	return pso;
}

/* the three numbers the base class answers with nothing: they come from whoever compiled the kernel */
- (NSUInteger)maxTotalThreadsPerThreadgroup { return hakios_metal_kernel_max_threads(_kernel); }
- (NSUInteger)threadExecutionWidth          { return hakios_metal_kernel_execution_width(_kernel); }
- (NSUInteger)staticThreadgroupMemoryLength { return hakios_metal_kernel_threadgroup_memory(_kernel); }
- (id)device                                { return _device; }
- (NSString *)label                         { return _label; }
- (BOOL)supportIndirectCommandBuffers       { return _supportICB; }
/* -[_MTLComputePipelineState uniqueIdentifier] is an empty function body returning undefined x0 */
- (uint64_t)uniqueIdentifier                { return _hakiosUniqueIdentifier; }
- (NSUInteger)resourceIndex                 { return 0; }
- (NSUInteger)allocatedSize                 { return 0; }
- (MTLResourceID)gpuResourceID
{
	MTLResourceID rid = { _hakiosUniqueIdentifier };

	return rid;
}

@end

/* ============================================================================================================
 * The render pipeline state: one linked vertex + fragment program
 * ============================================================================================================ */

@implementation NamiMetalRenderPipelineState

/* the base declares the public protocol itself; declared again so that a conformsToProtocol: is a static yes whatever
 * this Metal's adoption list says, as the sampler does */
+ (void)load
{
	hm_adopt(self, @protocol(MTLRenderPipelineState), "MTLRenderPipelineState");
}

/* boot-arg metal_trace_release (a diagnostic): the release that frees a render pipeline state says so, with its label
 * and who called -- each frame as its image and the offset in it, for the host to name (ipsw dyld a2s). A state freed
 * while a client still draws with it is otherwise seen only as some other object at its address. */
- (oneway void)release
{
	static int traced = -1;

	if (traced < 0) {
		char args[1024] = {0};
		size_t size = sizeof(args) - 1;
		traced = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "metal_trace_release") != NULL;
	}
	if (traced && [self retainCount] == 1) {
		char what[128];
		NSString *label = [(id<MTLRenderPipelineState>)self label];
		snprintf(what, sizeof(what), "trace: freeing render pipeline state %p \"%s\":", (void *)self,
			 label != nil ? [label UTF8String] : "-");
		hm_print_callers(what);
	}
	[super release];
}

HM_REFUSES_OUT_LOUD

- (instancetype)initWithHakiosDevice:(NamiMetalDevice *)device program:(hakios_metal_program *)program
			  descriptor:(MTLRenderPipelineDescriptor *)descriptor
{
	/* the designated initialiser, given a descriptor -newRenderPipelineStateWithDescriptor:error: has already checked
	 * (non-nil, the right class, no tessellation-with-ICB): it keeps the label (copied) and the device, reads
	 * supportIndirectCommandBuffers, textureWriteRoundingMode and meshFunction (nil here), and answers <MTLRenderPipelineState> from them */
	self = [super initWithDevice:device pipelineStateDescriptor:descriptor];
	if (self == nil) {
		hm_program_free(program);
		return nil;
	}
	_hakiosDevice = [device retain];
	_program = program;
	_hakiosUniqueIdentifier = hm_next_resource_id();
	_supportICB = (descriptor != nil && [descriptor respondsToSelector:@selector(supportIndirectCommandBuffers)] &&
		       [descriptor supportIndirectCommandBuffers]) ? YES : NO;
	return self;
}

- (void)dealloc
{
	for (id v in [_specialised objectEnumerator]) {
		if ([v isKindOfClass:[NSValue class]]) hm_program_free((hakios_metal_program *)[v pointerValue]);
	}
	for (id v in [_specialisedVs objectEnumerator]) {
		if ([v isKindOfClass:[NSValue class]]) hm_program_free((hakios_metal_program *)[v pointerValue]);
	}
	[_specialisedVs release];
	[_specialised release];
	[_vsAir release];
	[_fsAir release];
	[_linkedNames release];
	[_linkedAir release];
	[_linkedTypes release];
	[_descriptorCopy release];
	if (_program != NULL) {
		hm_program_free(_program);   /* a draw in flight keeps its own reference */
	}
	[_hakiosDevice release];
	[super dealloc];
}

- (hakios_metal_program *)hakiosProgram { return _program; }

- (void)hakiosSetLinkedNames:(NSArray *)names air:(NSArray *)linkedAir types:(NSArray *)types
		  descriptor:(MTLRenderPipelineDescriptor *)descriptor
{
	NSArray *nc = [names copy], *ac = [linkedAir copy], *tc = [types copy];
	[_linkedNames release];
	[_linkedAir release];
	[_linkedTypes release];
	_linkedNames = nc;
	_linkedAir = ac;
	_linkedTypes = tc;
	MTLRenderPipelineDescriptor *dc = descriptor != nil ? [descriptor copy] : nil;
	[_descriptorCopy release];
	_descriptorCopy = dc;
}

- (id)functionHandleWithName:(NSString *)name stage:(MTLRenderStages)stage
{
	(void)stage;
	if (name == nil || _linkedNames == nil) return nil;
	NSUInteger idx = [_linkedNames indexOfObject:name];
	if (idx == NSNotFound) return nil;
	MTLFunctionType ft = idx < [_linkedTypes count] ? (MTLFunctionType)[_linkedTypes[idx] unsignedIntegerValue] : MTLFunctionTypeVisible;
	return [[[NamiMetalFunctionHandle alloc] initWithHakiosDevice:_hakiosDevice name:name functionType:ft index:(uint32_t)(idx + 1)] autorelease];
}

- (id)functionHandleWithFunction:(id<MTLFunction>)function stage:(MTLRenderStages)stage
{
	return function != nil ? [self functionHandleWithName:[function name] stage:stage] : nil;
}

- (id)newVisibleFunctionTableWithDescriptor:(MTLVisibleFunctionTableDescriptor *)descriptor stage:(MTLRenderStages)stage
{
	(void)stage;
	NSUInteger count = descriptor != nil ? [descriptor functionCount] : 0;
	return [[NamiMetalVisibleFunctionTable alloc] initWithHakiosDevice:_hakiosDevice functionCount:count];
}

- (id)newRenderPipelineStateWithAdditionalBinaryFunctions:(MTLRenderPipelineFunctionsDescriptor *)additionalBinaryFunctions error:(NSError **)error
{
	if (_descriptorCopy == nil) {
		if (error != NULL) {
			*error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorInternal
						 userInfo:@{ NSLocalizedDescriptionKey: @"render pipeline has no retained descriptor for additional binary functions" }];
		}
		return nil;
	}
	MTLRenderPipelineDescriptor *d = [_descriptorCopy copy];
	if (additionalBinaryFunctions != nil) {
		NSArray *addV = [additionalBinaryFunctions vertexAdditionalBinaryFunctions];
		NSArray *addF = [additionalBinaryFunctions fragmentAdditionalBinaryFunctions];
		if ([addV count] != 0) {
			MTLLinkedFunctions *lf = [[d vertexLinkedFunctions] copy] ?: [[MTLLinkedFunctions alloc] init];
			NSMutableArray *all = [NSMutableArray arrayWithArray:[lf binaryFunctions] ?: @[]];
			[all addObjectsFromArray:addV];
			[lf setBinaryFunctions:all];
			[d setVertexLinkedFunctions:lf];
			[lf release];
		}
		if ([addF count] != 0) {
			MTLLinkedFunctions *lf = [[d fragmentLinkedFunctions] copy] ?: [[MTLLinkedFunctions alloc] init];
			NSMutableArray *all = [NSMutableArray arrayWithArray:[lf binaryFunctions] ?: @[]];
			[all addObjectsFromArray:addF];
			[lf setBinaryFunctions:all];
			[d setFragmentLinkedFunctions:lf];
			[lf release];
		}
	}
	id<MTLRenderPipelineState> pso = [_hakiosDevice newRenderPipelineStateWithDescriptor:d error:error];
	[d release];
	return pso;
}

/* (ws-hm-plugcpu) HM_PLUG_FAST=1: the draw path's CPU cut (bench/plugin.py HM_PLUGCPU_EDITS); 0 (default) as before */
int
hm_plug_fast(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("HM_PLUG_FAST");

		on = e == NULL || e[0] == '\0' || e[0] != '0';
		if (on) hm_print("plug fast: on (HM_PLUG_FAST=1): specialisation cache, bound handles, hooks read once an encoder\n");
	}
	return on;
}

/* boot-arg metal_nospec: every draw with the pipeline's own program, no uber shader specialised */
static BOOL
hm_spec_off(void)
{
	static int off = -1;

	if (off < 0) {
		char args[1024] = {0};
		size_t size = sizeof(args) - 1;

		off = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "metal_nospec") != NULL;
		{   /* (redfin hmv5) HM_SPEC: 0 (default) off, 1 on */
			const char *e = getenv("HM_SPEC");

			if (e == NULL || e[0] == 0 || atoi(e) == 0) off = 1;
			hm_print("uber-shader specialisation %s (HM_SPEC=%s)\n", off ? "off" : "on", e != NULL ? e : "unset");
		}
	}
	return off != 0;
}

/* (GPU-15) HM_VS_SPEC=1 (default): specialize large uber vertex stages (e.g. RenderBox uber_vertex, >= 1024 words)
 * alongside FS specialization when VS[binding] carries the same inline control buffer bytes as FS[binding]. */
static BOOL
hm_vs_spec_on(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("HM_VS_SPEC");

		on = (e == NULL || e[0] == '\0' || atoi(e) != 0) ? 1 : 0;
	}
	return on != 0;
}

/* An uber shader -- a fragment stage of thousands of instructions that reads a small constant buffer -- takes its path
 * through them by that buffer's bytes in every fragment: CoreAnimation's fixed_frag_lph_cpf is 15 000 instructions and
 * one of its draws took 9.6 ms over 1.2 million pixels with its textures' reads gone or not, when the path its
 * configuration takes is 16 to 48 instructions. Such a pipeline keeps its fragment function (and, under HM_VS_SPEC,
 * any large uber vertex function sharing the same control buffer) so that a program can be compiled for each content
 * of the buffer (hakios_metal_program_specialize_vs). */
- (void)hakiosKeepFragment:(NSData *)air constants:(const hakios_metal_constant *)constants count:(unsigned)count
		    vertex:(NSData *)vsAir vsConstants:(const hakios_metal_constant *)vsConstants vsCount:(unsigned)vsCount
{
	_specBinding = -1;
	_vsSpecEligible = NO;
	_vsSpecMaskRead = -1;
	if (hakios_metal_program_stage_words(_program, 1) < 4096) return;   /* (redfin hmv7) kept with HM_SPEC=0 too */
	for (unsigned i = 0; i < hakios_metal_program_resource_count(_program, 1); i++) {
		unsigned kind, index, size;

		if (hakios_metal_program_resource(_program, 1, i, &kind, &index, &size) == 0 && kind == HAKIOS_METAL_RESOURCE_CONSTANT_BUFFER &&
		    size != 0 && size <= 256 && (_specBinding < 0 || (unsigned)index < (unsigned)_specBinding)) {
			_specBinding = (int)index;
			_specLength = size;
		}
	}
	if (_specBinding < 0) return;
	_fsAir = [air retain];
	_fsConstantCount = count < 64 ? count : 64;
	memcpy(_fsConstants, constants, _fsConstantCount * sizeof(*constants));
	_specialised = [[NSMutableDictionary alloc] init];
	_specialisedVs = [[NSMutableDictionary alloc] init];
	_specMaskRead = -1;
	_specSeen = 0;

	/* (GPU-15) Check whether the vertex stage is also a large uber shader reading the same control buffer. */
	if (vsAir != nil && hakios_metal_program_stage_words(_program, 0) >= 1024) {
		for (unsigned i = 0; i < hakios_metal_program_resource_count(_program, 0); i++) {
			unsigned kind, index, size;

			if (hakios_metal_program_resource(_program, 0, i, &kind, &index, &size) == 0 &&
			    kind == HAKIOS_METAL_RESOURCE_CONSTANT_BUFFER && index == (unsigned)_specBinding && size == _specLength) {
				_vsSpecEligible = YES;
				_vsAir = [vsAir retain];
				_vsConstantCount = vsCount < 64 ? vsCount : 64;
				memcpy(_vsConstants, vsConstants, _vsConstantCount * sizeof(*vsConstants));
				break;
			}
		}
	}

	int hmMaskDone = 0;
	if (hm_spec_mask_on() && _specLength <= sizeof(_specMask)) {   /* (redfin hm-trace) HM_SPEC_MASK_DISK=1: filed by an earlier process */
		unsigned char mask[256];
		const int64_t t0 = hmt_now();
		const int r = hakios_metal_known_control_mask_cached([_fsAir bytes], [_fsAir length], _fsConstants, _fsConstantCount,
							       (unsigned)_specBinding, mask, _specLength);

		if (r >= 0) {
			if ((unsigned)r < _specLength) {
				memcpy(_specMask, mask, _specLength);
				__atomic_store_n(&_specMaskRead, r, __ATOMIC_RELEASE);
			}
			hmMaskDone = 1;
			hm_print("spec mask: %s reads %d of %u bytes of its buffer %d: from the disk cache in %.2f ms (HM_SPEC_MASK_DISK)\n",
				 hakios_metal_program_name(_program), r, _specLength, _specBinding, (hmt_now() - t0) / 1e6);
		}
	}
	if (!hmMaskDone && hm_spec_mask_on() && _specLength <= sizeof(_specMask)) {   /* (redfin hm-int4) HM_SPEC_MASK, on a utility queue */
		[self retain];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
			unsigned char mask[256];
			char m[256 + 1] = "";

			hakios_metal_compile_background(1);
			const int r = hakios_metal_known_control_mask([_fsAir bytes], [_fsAir length], _fsConstants, _fsConstantCount,
								   (unsigned)_specBinding, mask, _specLength);
			hakios_metal_compile_background(0);
			for (unsigned i = 0; r >= 0 && i < _specLength; i++) m[i] = mask[i] ? 'r' : '.';
			if (r >= 0 && (unsigned)r < _specLength) {   /* (all read: nothing to leave out) */
				memcpy(_specMask, mask, _specLength);
				__atomic_store_n(&_specMaskRead, r, __ATOMIC_RELEASE);
			}
			hm_print("spec mask: %s reads %d of %u bytes of its buffer %d: %s%s\n", hakios_metal_program_name(_program), r, _specLength,
				 _specBinding, r >= 0 ? m : "no mask: ", r >= 0 ? "" : hakios_metal_error());
			[self release];
		});
	}
	if (_vsSpecEligible && hm_vs_spec_on() && hm_spec_mask_on() && _specLength <= sizeof(_vsSpecMask)) {
		unsigned char vmask[256];
		const int vr = hakios_metal_known_control_mask_cached([_vsAir bytes], [_vsAir length], _vsConstants, _vsConstantCount,
								      (unsigned)_specBinding, vmask, _specLength);
		if (vr >= 0) {
			if ((unsigned)vr < _specLength) {
				memcpy(_vsSpecMask, vmask, _specLength);
				__atomic_store_n(&_vsSpecMaskRead, vr, __ATOMIC_RELEASE);
			}
		} else {
			[self retain];
			dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
				unsigned char qmask[256];

				hakios_metal_compile_background(1);
				const int r = hakios_metal_known_control_mask([_vsAir bytes], [_vsAir length], _vsConstants, _vsConstantCount,
									      (unsigned)_specBinding, qmask, _specLength);
				hakios_metal_compile_background(0);
				if (r >= 0 && (unsigned)r < _specLength) {
					memcpy(_vsSpecMask, qmask, _specLength);
					__atomic_store_n(&_vsSpecMaskRead, r, __ATOMIC_RELEASE);
				}
				[self release];
			});
		}
	}
}

/* (redfin hm-int4) the configurations a pipeline was specialised for, against KEY: the nearest one (fewest bytes
 * apart) and the bytes it differs in, into OUT */
static void
hm_spec_nearest(NSDictionary *seen, NSData *key, char *out, size_t size)
{
	const unsigned char *k = [key bytes];
	NSData *best = nil;
	unsigned bestN = ~0u;

	for (NSData *o in seen) {
		const unsigned char *b = [o bytes];
		unsigned n = 0;

		if (o == key || [o isEqual:key] || [o length] != [key length]) continue;
		for (NSUInteger i = 0; i < [key length]; i++) n += b[i] != k[i];
		if (n < bestN) bestN = n, best = o;
	}
	if (best == nil) {
		snprintf(out, size, "the first");
		return;
	}
	int at = snprintf(out, size, "nearest earlier one differs in %u byte(s):", bestN);
	const unsigned char *b = [best bytes];

	for (NSUInteger i = 0; i < [key length] && at > 0 && (size_t)at + 8 < size; i++) {
		if (b[i] != k[i]) at += snprintf(out + at, size - at, " %u(%02x>%02x)", (unsigned)i, b[i], k[i]);
	}
}

/* the program for a draw whose fragment buffers are BUFFERS: the one compiled for what the deciding buffer holds, or
 * the pipeline's own while that one compiles (on a queue of its own: a compilation is 0.4 s on the host, and a frame
 * must not wait for it). 64 contents at most a pipeline; past them the pipeline's own. */
#define HM_SPEC_QUEUES 3
- (hakios_metal_program *)hakiosProgramFor:(hakios_metal_buffer *const *)buffers offsets:(const uint64_t *)offsets count:(unsigned)count
				 vsBuffers:(hakios_metal_buffer *const *)vsBuffers vsOffsets:(const uint64_t *)vsOffsets vsCount:(unsigned)vsCount
			       offscreenRT:(BOOL)offscreenRT syncUsedMs:(int32_t *)syncUsedMs
{
	static dispatch_queue_t compiling[HM_SPEC_QUEUES], urgentCompiling[HM_SPEC_QUEUES];
	static unsigned turn;
	static dispatch_once_t once;

	/* (redfin hmv7) the fragment is kept whatever HM_SPEC says (hakiosKeepFragment), so that a blamed or denied uber
	 * shader can still be specialised; HM_SPEC=0 alone draws the pipeline's own program, as before */
	if (_specialised == nil) return _program;
	int wait;
	if (!hm_plug_fast()) {
		wait = hm_v7_wait(_program);
	} else if (_hmFastWait == 1) {   /* (ws-hm-plugcpu) yes stays yes */
		wait = 1;
	} else if (_hmFastWait == 0) {
		wait = hm_v7_wait(_program);
		_hmFastWait = wait ? 1 : 2;
	} else {   /* no: what can turn it is the program's hangs (HM_HANG_BLAME); the rest is the environment, read once */
		const int after = hm_v7_blame_after();

		wait = after && hakios_metal_program_hangs(_program) >= (unsigned)after ? hm_v7_wait(_program) : 0;
		if (wait) _hmFastWait = 1;
	}
	if (!wait && hm_spec_off()) return _program;
	if (_specBinding < 0 || (unsigned)_specBinding >= count || buffers[_specBinding] == NULL) {
		if (wait) hm_v7_left_out(_program, "no configuration buffer bound to fold");
		return wait ? NULL : _program;
	}
	const uint8_t *bytes = (const uint8_t *)hakios_metal_buffer_contents(buffers[_specBinding]);
	const uint64_t length = hakios_metal_buffer_length(buffers[_specBinding]), at = offsets[_specBinding];
	if (bytes == NULL || at > length || length - at < _specLength) {
		if (wait) hm_v7_left_out(_program, "its configuration buffer is shorter than the program reads");
		return wait ? NULL : _program;
	}
	unsigned char hmNoucKey[256];   /* (ws-hm-int12) HM_NOUC: the configuration read once, into cacheable memory */
	if (hakios_metal_nouc() && _specLength <= sizeof(hmNoucKey)) {
		const uint8_t *k = (const uint8_t *)hakios_metal_buffer_read(buffers[_specBinding], at, _specLength, hmNoucKey);

		if (k != NULL) bytes = (const uint8_t *)((uintptr_t)k - (uintptr_t)at);   /* (bytes[at + i] below: K[i]) */
	}
	const unsigned char *fsRaw = bytes + at;
	BOOL useVs = NO;
	if (_vsSpecEligible && hm_vs_spec_on() && vsBuffers != NULL && vsOffsets != NULL &&
	    (unsigned)_specBinding < vsCount && vsBuffers[_specBinding] != NULL) {
		const uint8_t *vbytes = (const uint8_t *)hakios_metal_buffer_contents(vsBuffers[_specBinding]);
		const uint64_t vlen = hakios_metal_buffer_length(vsBuffers[_specBinding]), vat = vsOffsets[_specBinding];
		if (vbytes != NULL && vat <= vlen && vlen - vat >= _specLength) {
			unsigned char hmNoucVsKey[256];
			const unsigned char *vsRaw = vbytes + vat;
			if (hakios_metal_nouc() && _specLength <= sizeof(hmNoucVsKey)) {
				const uint8_t *vk = (const uint8_t *)hakios_metal_buffer_read(vsBuffers[_specBinding], vat, _specLength, hmNoucVsKey);
				if (vk != NULL) vsRaw = vk;
			}
			if (memcmp(vsRaw, fsRaw, _specLength) == 0) useVs = YES;
		}
	}
	const int fsMaskOk = __atomic_load_n(&_specMaskRead, __ATOMIC_ACQUIRE) >= 0;   /* (ws-hm-plugcpu) read once for both */
	const int vsMaskOk = !useVs || __atomic_load_n(&_vsSpecMaskRead, __ATOMIC_ACQUIRE) >= 0;
	const int useMask = fsMaskOk && vsMaskOk;
	const int hmMasked = (useVs ? 2 : 0) | (useMask ? 1 : 0);
	unsigned char hmMaskBuf[256];
	const unsigned char *hmKeyPtr = fsRaw;
	if (useMask) {
		for (unsigned i = 0; i < _specLength; i++) {
			const unsigned char m = useVs ? (_specMask[i] | _vsSpecMask[i]) : _specMask[i];
			hmMaskBuf[i] = m ? fsRaw[i] : 0;
		}
		hmKeyPtr = hmMaskBuf;
	}
	const uint32_t hmFastSlot = hm_plug_fast() ? hm_fast_prog_slot(hmKeyPtr, _specLength, hmMasked) : 0;
	if (hm_plug_fast() && _specLength <= sizeof(_hmFastTbl[0].key)) {   /* (GPU-36) 16-entry inline direct-mapped lookup */
		hakios_metal_program *hit = NULL;
		os_unfair_lock_lock(&_hmFastLock);
		struct hm_fast_prog *e = &_hmFastTbl[hmFastSlot];
		if (e->valid && e->masked == (uint8_t)hmMasked && e->len == (uint16_t)_specLength && memcmp(e->key, hmKeyPtr, _specLength) == 0) hit = e->prog;
		os_unfair_lock_unlock(&_hmFastLock);
		if (hit != NULL) return hit;
	}
	NSData *key = [NSData dataWithBytes:hmKeyPtr length:_specLength];
	NSMutableDictionary *dict = useVs ? _specialisedVs : _specialised;
	hakios_metal_program *found = wait ? NULL : _program;
	BOOL start = NO, mine = NO;

	@synchronized(self) {
		id have = [dict objectForKey:key];

		if ([have isKindOfClass:[NSValue class]]) {   /* (a failed one is a string, never an NSValue) */
			found = (hakios_metal_program *)[have pointerValue];
			if (hm_plug_fast() && found != NULL && _specLength <= sizeof(_hmFastTbl[0].key)) {
				os_unfair_lock_lock(&_hmFastLock);
				struct hm_fast_prog *e = &_hmFastTbl[hmFastSlot];
				memcpy(e->key, hmKeyPtr, _specLength);
				e->masked = (uint8_t)hmMasked;
				e->len = (uint16_t)_specLength;
				e->prog = found;
				e->valid = 1;
				os_unfair_lock_unlock(&_hmFastLock);
			}
		} else if (have == nil && wait) {
			[dict setObject:[NSNull null] forKey:key];   /* (no limit: each one is a configuration CA draws) */
			mine = YES;
		} else if (have == nil && [dict count] < 64) {
			[dict setObject:(hm_spec_steal_on() ? hm_spec_queued() : [NSNull null]) forKey:key];
			start = YES;
		} else if (wait && have == hm_spec_queued()) {   /* (redfin hm-int5) HM_SPEC_STEAL: queued, not started: this thread compiles it */
			[dict setObject:[NSNull null] forKey:key];
			mine = YES;
		} else if (wait && [have isKindOfClass:[NSString class]]) {
			found = NULL;   /* its specialisation failed before */
		}
	}
	if (mine && hm_spec_async()) {   /* (redfin hm-cache / GPU-34) HM_SPEC_ASYNC=1: warm cache sync, cold miss async */
		struct timespec t0, t1;
		clock_gettime(CLOCK_MONOTONIC, &t0);
		hakios_metal_program *cp = hakios_metal_program_specialize_vs_cached(_program, [_fsAir bytes], [_fsAir length], _fsConstants, _fsConstantCount,
										     (unsigned)_specBinding, [key bytes], [key length],
										     useVs ? 1 : 0, useVs ? [key bytes] : NULL, useVs ? [key length] : 0);
		if (cp != NULL) {
			clock_gettime(CLOCK_MONOTONIC, &t1);
			@synchronized(self) {
				[dict setObject:[NSValue valueWithPointer:cp] forKey:key];
			}
			if (hm_plug_fast() && _specLength <= sizeof(_hmFastTbl[0].key)) {
				os_unfair_lock_lock(&_hmFastLock);
				struct hm_fast_prog *e = &_hmFastTbl[hmFastSlot];
				memcpy(e->key, hmKeyPtr, _specLength);
				e->masked = (uint8_t)hmMasked;
				e->len = (uint16_t)_specLength;
				e->prog = cp;
				e->valid = 1;
				os_unfair_lock_unlock(&_hmFastLock);
			}
			hm_print("specialise (cached, HM_SPEC_ASYNC): %s for %u bytes of its buffer %d: %u/%u instruction words, not %u/%u, in %.2f ms\n",
			         hakios_metal_program_name(_program), _specLength, _specBinding,
			         hakios_metal_program_stage_words(cp, 0), hakios_metal_program_stage_words(cp, 1),
			         hakios_metal_program_stage_words(_program, 0), hakios_metal_program_stage_words(_program, 1),
			         (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6);
			return cp;
		}
		const int offBudget = hm_spec_offscreen_budget_ms();
		const int32_t usedMs = syncUsedMs != NULL ? __atomic_load_n(syncUsedMs, __ATOMIC_RELAXED) : 0;
		/* (GPU-23) Allow at most one sync compile per CB under the default 90 ms budget (no stacking);
		 * larger explicit budgets allow another only if remaining headroom >= 100 ms. */
		const BOOL syncOffscreen = offscreenRT && offBudget > 0 &&
					   (usedMs == 0 || usedMs + 100 <= offBudget);
		if (!syncOffscreen) {
			mine = NO;
			start = YES;
			hm_v7_left_out(_program, offscreenRT
				? "its specialisation for this configuration is being compiled [offscreen, budget-exceeded] (HM_SPEC_ASYNC)"
				: "its specialisation for this configuration is being compiled [display, first-miss] (HM_SPEC_ASYNC)");
		}
	} else if (wait && found == NULL && !mine && hm_spec_async()) {
		/* (GPU-23) Bounded wait (HM_SPEC_WAIT_MS, default 12 ms = ~1 frame at 90 Hz) so a nearly-finished
		 * high-QoS async compile lands without dropping the draw. */
		const int waitMs = hm_spec_wait_ms();
		for (int i = 0; i < waitMs && found == NULL; i++) {
			id have;

			@synchronized(self) {
				have = [dict objectForKey:key];
			}
			if ([have isKindOfClass:[NSValue class]]) {
				found = (hakios_metal_program *)[have pointerValue];
				break;
			}
			if (![have isKindOfClass:[NSNull class]]) break;
			usleep(1000);
		}
		if (found != NULL) {
			if (hm_plug_fast() && _specLength <= sizeof(_hmFastTbl[0].key)) {
				os_unfair_lock_lock(&_hmFastLock);
				struct hm_fast_prog *e = &_hmFastTbl[hmFastSlot];
				memcpy(e->key, hmKeyPtr, _specLength);
				e->masked = (uint8_t)hmMasked;
				e->len = (uint16_t)_specLength;
				e->prog = found;
				e->valid = 1;
				os_unfair_lock_unlock(&_hmFastLock);
			}
			return found;
		}
		hm_v7_left_out(_program, offscreenRT
			? "its specialisation for this configuration is being compiled or failed [offscreen, wait-expired] (HM_SPEC_ASYNC)"
			: "its specialisation for this configuration is being compiled or failed [display, wait-expired] (HM_SPEC_ASYNC)");
		return NULL;
	}
	if (wait && found == NULL && !mine && !start) {
		/* being specialised on the queue (asked for before the blame): wait for it, up to 5 s */
		for (int i = 0; i < 2500 && found == NULL; i++) {
			id have;

			@synchronized(self) {
				have = [dict objectForKey:key];
			}
			if ([have isKindOfClass:[NSValue class]]) found = (hakios_metal_program *)[have pointerValue];
			else if (![have isKindOfClass:[NSNull class]]) break;
			else usleep(2000);
		}
		if (found == NULL) hm_v7_left_out(_program, "its specialisation for this configuration failed or is not done in 5 s");
		return found;
	}
	if (mine) {
		struct timespec t0, t1;
		double ca[9], cb[9];

		hm_compile_snap(ca);
		clock_gettime(CLOCK_MONOTONIC, &t0);
		hakios_metal_program *p = hakios_metal_program_specialize_vs(_program, [_fsAir bytes], [_fsAir length], _fsConstants, _fsConstantCount,
									     (unsigned)_specBinding, [key bytes], [key length],
									     useVs ? 1 : 0, useVs ? [key bytes] : NULL, useVs ? [key length] : 0);
		clock_gettime(CLOCK_MONOTONIC, &t1);
		hm_compile_snap(cb);
		const double elapsedMs = (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
		if (syncUsedMs != NULL) {
			__atomic_add_fetch(syncUsedMs, (int32_t)(elapsedMs + 0.5), __ATOMIC_RELAXED);
		}
		hm_tr_event("specialise (waited for) %s: %.0f ms", hakios_metal_program_name(_program), elapsedMs);   /* (redfin hmv8) */
		{   /* (redfin hm-cache) where the stage came from, the CPU time, and the configuration's bytes */
			char hex[2 * 256 + 1] = "";
			const unsigned char *kb = [key bytes];

			char near[400] = "";

			for (NSUInteger i = 0; i < [key length] && i < 256; i++) snprintf(hex + 2 * i, 3, "%02x", kb[i]);
			@synchronized(self) {   /* (redfin hm-int4) which configuration this is, and how it differs */
				_specSeen++;
				hm_spec_nearest(dict, key, near, sizeof(near));
			}
			hm_print("specialise (waited for, hmv7): %s for %u bytes of its buffer %d: %s%u/%u instruction words, not %u/%u, in %.0f ms "
				 "(%s; CPU %.0f ms, front end %.0f, folding %.0f); configuration %s (#%u, %s%s)\n",
				 hakios_metal_program_name(_program), _specLength, _specBinding, p != NULL ? "" : "FAILED: ",
				 p != NULL ? hakios_metal_program_stage_words(p, 0) : 0, p != NULL ? hakios_metal_program_stage_words(p, 1) : 0,
				 hakios_metal_program_stage_words(_program, 0), hakios_metal_program_stage_words(_program, 1),
				 (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6, hm_compile_source(ca, cb), cb[4] - ca[4],
				 cb[5] - ca[5], cb[6] - ca[6], hex, _specSeen, near, useMask ? "; never-read bytes masked" : "");
		}
		if (p == NULL) hm_print("specialise: %s\n", hakios_metal_error());
		@synchronized(self) {
			[dict setObject:p != NULL ? (id)[NSValue valueWithPointer:p] : (id)@"failed" forKey:key];
		}
		if (p != NULL && hm_plug_fast() && _specLength <= sizeof(_hmFastTbl[0].key)) {
			os_unfair_lock_lock(&_hmFastLock);
			struct hm_fast_prog *e = &_hmFastTbl[hmFastSlot];
			memcpy(e->key, hmKeyPtr, _specLength);
			e->masked = (uint8_t)hmMasked;
			e->len = (uint16_t)_specLength;
			e->prog = p;
			e->valid = 1;
			os_unfair_lock_unlock(&_hmFastLock);
		}
		if (p == NULL) hm_v7_left_out(_program, "its specialisation for this configuration failed");
		return p;
	}
	if (start) {
		dispatch_once(&once, ^{
			dispatch_queue_attr_t attr = hm_spec_qos_on() ?   /* (redfin hm-cache/GPU-26) HM_SPEC_QOS: background compiles stay UTILITY */
				dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0) : DISPATCH_QUEUE_SERIAL;
			dispatch_queue_attr_t uattr = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
			for (unsigned qi = 0; qi < HM_SPEC_QUEUES; qi++) {
				compiling[qi] = dispatch_queue_create("hakios.metal.specialise", attr);
				urgentCompiling[qi] = dispatch_queue_create("hakios.metal.specialise.urgent", uattr);
			}
		});
		const BOOL urgent = wait != 0;
		[self retain];
		dispatch_async((urgent ? urgentCompiling : compiling)[__atomic_fetch_add(&turn, 1, __ATOMIC_RELAXED) % HM_SPEC_QUEUES], ^{
			struct timespec t0, t1;

			if (hm_spec_steal_on() && !wait) {   /* (redfin hm-int5) taken over by a waiting thread (not wait==1 HM_SPEC_ASYNC which stores NSNull) */
				BOOL taken;

				@synchronized(self) {
					taken = [dict objectForKey:key] != hm_spec_queued();
					if (!taken) [dict setObject:[NSNull null] forKey:key];
				}
				if (taken) {
					if (hm_fps_on()) hm_print("specialise: %s: a waiting draw compiled it first (HM_SPEC_STEAL)\n", hakios_metal_program_name(_program));
					[self release];
					return;
				}
			}
			clock_gettime(CLOCK_MONOTONIC, &t0);
			if (!urgent && hm_spec_qos_on()) hakios_metal_compile_background(1);   /* (GPU-23) urgent denied uber compiles run unthrottled */
			hakios_metal_program *p = hakios_metal_program_specialize_vs(_program, [_fsAir bytes], [_fsAir length], _fsConstants, _fsConstantCount,
										     (unsigned)_specBinding, [key bytes], [key length],
										     useVs ? 1 : 0, useVs ? [key bytes] : NULL, useVs ? [key length] : 0);
			if (!urgent) hakios_metal_compile_background(0);   /* (a GCD worker: nothing kept for its next block) */
			clock_gettime(CLOCK_MONOTONIC, &t1);
			if (p == NULL) {
				hm_print("specialise: %s for its buffer %d: %s; its own program goes on\n", hakios_metal_program_name(_program), _specBinding,
					 hakios_metal_error());
			} else if (hm_fps_on() || hm_spec_async()) {
				hm_print("specialise: %s for %u bytes of its buffer %d: %u/%u instruction words, not %u/%u, in %.0f ms\n", hakios_metal_program_name(_program),
					 _specLength, _specBinding, hakios_metal_program_stage_words(p, 0), hakios_metal_program_stage_words(p, 1),
					 hakios_metal_program_stage_words(_program, 0), hakios_metal_program_stage_words(_program, 1),
					 (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6);
			}
			@synchronized(self) {
				[dict setObject:p != NULL ? (id)[NSValue valueWithPointer:p] : (id)@"failed" forKey:key];
			}
			[self release];
		});
	}
	return found;
}

/* The base's uniqueIdentifier is a nil-stub and its gpuResourceID is the resourceIndex ivar (0): a pipeline would be
 * told apart from every other by nothing. Answered from the textures' counter, for the same reason (never 0, never an
 * address). Matters only to argument buffers and indirect command buffers, neither of which is here. */
- (uint64_t)uniqueIdentifier { return _hakiosUniqueIdentifier; }

- (MTLResourceID)gpuResourceID
{
	MTLResourceID rid = { _hakiosUniqueIdentifier };

	return rid;
}
- (BOOL)supportIndirectCommandBuffers       { return _supportICB; }
/* Matches AGXA13FamilyRenderPipeline (0x18c402f04): 0 when there is no tile program */
- (NSUInteger)maxTotalThreadsPerThreadgroup { return 0; }
- (NSUInteger)resourceIndex                 { return 0; }
- (NSUInteger)allocatedSize
{
	if (_program == NULL) return 0;
	return (NSUInteger)(hakios_metal_program_stage_words(_program, 0) +
			    hakios_metal_program_stage_words(_program, 1)) * 4;
}

@end

/* ============================================================================================================
 * (GPU-55 G1.6) MTLBinaryArchive & MTLDynamicLibrary
 * ============================================================================================================ */

@interface NamiMetalDevice (NamiBinaryArchiveHelpers)
- (BOOL)hakiosAddComputeDescriptor:(MTLComputePipelineDescriptor *)descriptor
			 toArchive:(hakios_metal_binary_archive *)archive error:(NSError **)error;
- (BOOL)hakiosAddRenderDescriptor:(MTLRenderPipelineDescriptor *)descriptor
			toArchive:(hakios_metal_binary_archive *)archive error:(NSError **)error;
- (BOOL)hakiosAddFunctionDescriptor:(MTLFunctionDescriptor *)descriptor library:(id<MTLLibrary>)library
			  toArchive:(hakios_metal_binary_archive *)archive error:(NSError **)error;
@end

static NSError *
hm_archive_error(MTLBinaryArchiveError code, NSString *msg)
{
	return [NSError errorWithDomain:MTLBinaryArchiveDomain code:(NSInteger)code
			       userInfo:@{ NSLocalizedDescriptionKey: msg ?: @"binary archive error" }];
}

static NSError *
hm_dynlib_error(MTLDynamicLibraryError code, NSString *msg)
{
	return [NSError errorWithDomain:MTLDynamicLibraryDomain code:(NSInteger)code
			       userInfo:@{ NSLocalizedDescriptionKey: msg ?: @"dynamic library error" }];
}

@implementation NamiMetalBinaryArchive

+ (void)load
{
	hm_adopt(self, @protocol(MTLBinaryArchive), "MTLBinaryArchive");
}

- (instancetype)initWithHakiosDevice:(NamiMetalDevice *)device url:(NSURL *)url error:(NSError **)error
{
	self = [super init];
	if (self == nil) return nil;
	_lock = OS_UNFAIR_LOCK_INIT;
	_device = [device retain];
	if (url != nil) {
		NSError *readErr = nil;
		NSData *data = [NSData dataWithContentsOfURL:url options:0 error:&readErr];
		if (data == nil) {
			if (error != NULL) {
				*error = readErr ?: hm_archive_error(MTLBinaryArchiveErrorInvalidFile,
								     @"failed to read binary archive URL");
			}
			[self release];
			return nil;
		}
		_archive = hakios_metal_binary_archive_from_bytes([data bytes], [data length]);
		if (_archive == NULL) {
			if (error != NULL) {
				const char *why = hakios_metal_error();
				*error = hm_archive_error(MTLBinaryArchiveErrorInvalidFile,
							  why != NULL && why[0] != '\0' ? [NSString stringWithUTF8String:why]
											: @"invalid binary archive file");
			}
			[self release];
			return nil;
		}
	} else {
		_archive = hakios_metal_binary_archive_new();
		if (_archive == NULL) {
			if (error != NULL) *error = hm_archive_error(MTLBinaryArchiveErrorInternalError, @"archive allocation failed");
			[self release];
			return nil;
		}
	}
	return self;
}

- (void)dealloc
{
	if (_archive != NULL) hakios_metal_binary_archive_free(_archive);
	[_label release];
	[_device release];
	[super dealloc];
}

- (id<MTLDevice>)device { return (id<MTLDevice>)_device; }

- (NSString *)label
{
	os_unfair_lock_lock(&_lock);
	NSString *r = [_label copy];
	os_unfair_lock_unlock(&_lock);
	return [r autorelease];
}

- (void)setLabel:(NSString *)label
{
	NSString *c = [label copy];
	os_unfair_lock_lock(&_lock);
	NSString *old = _label;
	_label = c;
	os_unfair_lock_unlock(&_lock);
	[old release];
}

- (hakios_metal_binary_archive *)hakiosArchive { return _archive; }

- (void)hakiosSeedCompilerCache
{
	if (_archive != NULL) hakios_metal_binary_archive_seed_cache(_archive);
}

- (BOOL)addComputePipelineFunctionsWithDescriptor:(MTLComputePipelineDescriptor *)descriptor error:(NSError **)error
{
	if (descriptor == nil) {
		if (error != NULL) *error = hm_archive_error(MTLBinaryArchiveErrorUnexpectedElement, @"nil compute pipeline descriptor");
		return NO;
	}
	return [_device hakiosAddComputeDescriptor:descriptor toArchive:_archive error:error];
}

- (BOOL)addRenderPipelineFunctionsWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor error:(NSError **)error
{
	if (descriptor == nil) {
		if (error != NULL) *error = hm_archive_error(MTLBinaryArchiveErrorUnexpectedElement, @"nil render pipeline descriptor");
		return NO;
	}
	return [_device hakiosAddRenderDescriptor:descriptor toArchive:_archive error:error];
}

- (BOOL)addTileRenderPipelineFunctionsWithDescriptor:(MTLTileRenderPipelineDescriptor *)descriptor error:(NSError **)error
{
	(void)descriptor;
	if (error != NULL) {
		*error = hm_archive_error(MTLBinaryArchiveErrorCompilationFailure,
					  @"tile render pipelines are not supported on Adreno 620");
	}
	return NO;
}

- (BOOL)addMeshRenderPipelineFunctionsWithDescriptor:(id)descriptor error:(NSError **)error
{
	(void)descriptor;
	if (error != NULL) {
		*error = hm_archive_error(MTLBinaryArchiveErrorCompilationFailure,
					  @"mesh render pipelines are not supported on Adreno 620");
	}
	return NO;
}

- (BOOL)addLibraryWithDescriptor:(id)descriptor error:(NSError **)error
{
	if (descriptor == nil) {
		if (error != NULL) *error = hm_archive_error(MTLBinaryArchiveErrorUnexpectedElement, @"nil stitched library descriptor");
		return NO;
	}
	if ([_device respondsToSelector:@selector(newLibraryWithStitchedDescriptor:error:)]) {
		id<MTLLibrary> lib = [(id<MTLDevice>)_device newLibraryWithStitchedDescriptor:descriptor error:error];
		if (lib == nil) return NO;
		for (NSString *fname in [lib functionNames] ?: @[]) {
			MTLFunctionDescriptor *fd = [[MTLFunctionDescriptor alloc] init];
			[fd setName:fname];
			[_device hakiosAddFunctionDescriptor:fd library:lib toArchive:_archive error:NULL];
			[fd release];
		}
		[lib release];
		return YES;
	}
	return YES;
}

- (BOOL)addFunctionWithDescriptor:(MTLFunctionDescriptor *)descriptor library:(id<MTLLibrary>)library error:(NSError **)error
{
	if (descriptor == nil || library == nil) {
		if (error != NULL) *error = hm_archive_error(MTLBinaryArchiveErrorUnexpectedElement, @"nil function descriptor or library");
		return NO;
	}
	return [_device hakiosAddFunctionDescriptor:descriptor library:library toArchive:_archive error:error];
}

- (BOOL)serializeToURL:(NSURL *)url error:(NSError **)error
{
	if (url == nil || ![url isFileURL]) {
		if (error != NULL) *error = hm_archive_error(MTLBinaryArchiveErrorInvalidFile, @"binary archive URL must be a file URL");
		return NO;
	}
	void *buf = NULL;
	size_t len = 0;
	if (hakios_metal_binary_archive_serialize(_archive, &buf, &len) != 0) {
		if (error != NULL) {
			const char *why = hakios_metal_error();
			*error = hm_archive_error(MTLBinaryArchiveErrorInternalError,
						  why != NULL && why[0] != '\0' ? [NSString stringWithUTF8String:why]
										: @"binary archive serialization failed");
		}
		return NO;
	}
	NSData *data = [[NSData alloc] initWithBytesNoCopy:buf length:len freeWhenDone:YES];
	BOOL ok = [data writeToURL:url options:NSDataWritingAtomic error:error];
	[data release];
	return ok;
}

/*
 * MTLBinaryArchiveInternal SPI lookup selectors called by Metal's MultiLevelFunctionCache
 * when probing an archive array on a specialized-function / stitched-library cache miss.
 * Returning nil tells Metal the key is not cached in this archive so it moves on cleanly.
 */
- (id)newSpecializedFunctionWithHash:(const void *)hash libraryPath:(NSString *)libraryPath
{
	(void)hash;
	(void)libraryPath;
	return nil;
}

- (id)newStitchedLibraryWithKey:(const void *)key descriptors:(id)descriptors
{
	(void)key;
	(void)descriptors;
	return nil;
}

- (id)getBinaryDataForKey:(const void *)key reflectionType:(NSUInteger)reflectionType
{
	(void)key;
	(void)reflectionType;
	return nil;
}

@end

/* Simple FNV-1a 64-bit checksum for NMDL dynamic library containers */
static uint64_t
hm_nmdl_checksum(const uint8_t *p, size_t n)
{
	uint64_t h = 0x9e3779b97f4a7c15ull ^ n;
	for (size_t i = 0; i < n; i++) {
		h = (h ^ p[i]) * 0x100000001b3ull;
	}
	return h ^ (h >> 29);
}

static const uint32_t kNmdlMagic = 0x4c444d4eu;   /* "NMDL" */
static const uint32_t kNmdlVersion = 1u;

@implementation NamiMetalDynamicLibrary

+ (void)load
{
	hm_adopt(self, @protocol(MTLDynamicLibrary), "MTLDynamicLibrary");
}

- (instancetype)initWithHakiosDevice:(NamiMetalDevice *)device installName:(NSString *)installName
			       names:(NSArray *)names air:(NSArray *)air types:(NSArray *)types
{
	self = [super init];
	if (self == nil) return nil;
	_lock = OS_UNFAIR_LOCK_INIT;
	_device = [device retain];
	_installName = [installName length] != 0 ? [installName copy] : [@"@rpath/libnami_dynamic.metallib" copy];
	_functionNames = [names copy] ?: [@[] retain];
	_functionAir = [air copy] ?: [@[] retain];
	_functionTypes = [types copy] ?: [@[] retain];
	return self;
}

- (instancetype)initWithHakiosDevice:(NamiMetalDevice *)device serializedData:(NSData *)data error:(NSError **)error
{
	if (data == nil || [data length] < 20) {
		if (error != NULL) *error = hm_dynlib_error(MTLDynamicLibraryErrorInvalidFile, @"dynamic library file too small");
		[self release];
		return nil;
	}
	const uint8_t *p = (const uint8_t *)[data bytes];
	const size_t total = [data length];
	const size_t body = total - 8;
	uint64_t storedSum = 0;
	memcpy(&storedSum, p + body, 8);
	if (storedSum != hm_nmdl_checksum(p, body)) {
		if (error != NULL) *error = hm_dynlib_error(MTLDynamicLibraryErrorInvalidFile, @"dynamic library checksum mismatch");
		[self release];
		return nil;
	}
	size_t off = 0;
#define NMDL_READ(dst, sz) do { \
	if (off + (sz) > body) { \
		if (error != NULL) *error = hm_dynlib_error(MTLDynamicLibraryErrorInvalidFile, @"dynamic library truncated"); \
		[self release]; \
		return nil; \
	} \
	memcpy((dst), p + off, (sz)); \
	off += (sz); \
} while (0)
	uint32_t magic = 0, ver = 0, inLen = 0, count = 0;
	NMDL_READ(&magic, 4);
	NMDL_READ(&ver, 4);
	if (magic != kNmdlMagic || ver != kNmdlVersion) {
		if (error != NULL) *error = hm_dynlib_error(MTLDynamicLibraryErrorInvalidFile, @"dynamic library magic/version mismatch");
		[self release];
		return nil;
	}
	NMDL_READ(&inLen, 4);
	if (off + inLen > body) {
		if (error != NULL) *error = hm_dynlib_error(MTLDynamicLibraryErrorInvalidFile, @"dynamic library truncated installName");
		[self release];
		return nil;
	}
	NSString *installName = [[[NSString alloc] initWithBytes:p + off length:inLen encoding:NSUTF8StringEncoding] autorelease];
	off += inLen;
	NMDL_READ(&count, 4);
	if (count > 4096) {
		if (error != NULL) *error = hm_dynlib_error(MTLDynamicLibraryErrorInvalidFile, @"dynamic library function count out of range");
		[self release];
		return nil;
	}
	NSMutableArray *names = [NSMutableArray arrayWithCapacity:count];
	NSMutableArray *airs = [NSMutableArray arrayWithCapacity:count];
	NSMutableArray *types = [NSMutableArray arrayWithCapacity:count];
	for (uint32_t i = 0; i < count; i++) {
		uint32_t nLen = 0, fType = 0, bLen = 0;
		NMDL_READ(&nLen, 4);
		if (off + nLen > body) {
			if (error != NULL) *error = hm_dynlib_error(MTLDynamicLibraryErrorInvalidFile, @"dynamic library truncated function name");
			[self release];
			return nil;
		}
		NSString *fname = [[[NSString alloc] initWithBytes:p + off length:nLen encoding:NSUTF8StringEncoding] autorelease];
		off += nLen;
		NMDL_READ(&fType, 4);
		NMDL_READ(&bLen, 4);
		if (off + bLen > body) {
			if (error != NULL) *error = hm_dynlib_error(MTLDynamicLibraryErrorInvalidFile, @"dynamic library truncated function bitcode");
			[self release];
			return nil;
		}
		NSData *bc = [NSData dataWithBytes:p + off length:bLen];
		off += bLen;
		if (fname != nil && bc != nil && bLen != 0) {
			[names addObject:fname];
			[airs addObject:bc];
			[types addObject:@((NSUInteger)fType)];
		}
	}
#undef NMDL_READ
	return [self initWithHakiosDevice:device installName:installName names:names air:airs types:types];
}

- (void)dealloc
{
	[_label release];
	[_installName release];
	[_functionNames release];
	[_functionAir release];
	[_functionTypes release];
	[_device release];
	[super dealloc];
}

- (id<MTLDevice>)device { return (id<MTLDevice>)_device; }
- (NSString *)installName { return _installName; }
- (NSArray *)hakiosFunctionNames { return _functionNames; }
- (NSArray *)hakiosFunctionAir { return _functionAir; }
- (NSArray *)hakiosFunctionTypes { return _functionTypes; }

- (NSString *)label
{
	os_unfair_lock_lock(&_lock);
	NSString *r = [_label copy];
	os_unfair_lock_unlock(&_lock);
	return [r autorelease];
}

- (void)setLabel:(NSString *)label
{
	NSString *c = [label copy];
	os_unfair_lock_lock(&_lock);
	NSString *old = _label;
	_label = c;
	os_unfair_lock_unlock(&_lock);
	[old release];
}

- (BOOL)serializeToURL:(NSURL *)url error:(NSError **)error
{
	if (url == nil || ![url isFileURL]) {
		if (error != NULL) *error = hm_dynlib_error(MTLDynamicLibraryErrorInvalidFile, @"dynamic library URL must be a file URL");
		return NO;
	}
	NSMutableData *out = [NSMutableData dataWithCapacity:256];
	[out appendBytes:&kNmdlMagic length:4];
	[out appendBytes:&kNmdlVersion length:4];
	NSData *inUtf8 = [_installName dataUsingEncoding:NSUTF8StringEncoding] ?: [NSData data];
	uint32_t inLen = (uint32_t)[inUtf8 length];
	[out appendBytes:&inLen length:4];
	if (inLen != 0) [out appendData:inUtf8];
	uint32_t count = (uint32_t)[_functionNames count];
	[out appendBytes:&count length:4];
	for (uint32_t i = 0; i < count; i++) {
		NSData *nUtf8 = [[_functionNames objectAtIndex:i] dataUsingEncoding:NSUTF8StringEncoding] ?: [NSData data];
		NSData *bc = [_functionAir objectAtIndex:i];
		uint32_t nLen = (uint32_t)[nUtf8 length];
		uint32_t fType = (uint32_t)[[_functionTypes objectAtIndex:i] unsignedIntegerValue];
		uint32_t bLen = (uint32_t)[bc length];
		[out appendBytes:&nLen length:4];
		if (nLen != 0) [out appendData:nUtf8];
		[out appendBytes:&fType length:4];
		[out appendBytes:&bLen length:4];
		if (bLen != 0) [out appendData:bc];
	}
	uint64_t sum = hm_nmdl_checksum((const uint8_t *)[out bytes], [out length]);
	[out appendBytes:&sum length:8];
	return [out writeToURL:url options:NSDataWritingAtomic error:error];
}

@end

/* ============================================================================================================
 * (GPU-55 G1.9) MTLResidencySet & Queue/CommandBuffer residency wiring
 * ============================================================================================================ */

@implementation NamiMetalResidencySet

+ (void)load
{
	Protocol *proto = objc_getProtocol("MTLResidencySet");
	if (proto != nil) hm_adopt(self, proto, "MTLResidencySet");
}

- (instancetype)initWithHakiosDevice:(NamiMetalDevice *)device descriptor:(id)descriptor
{
	self = [super init];
	if (self == nil) return nil;
	_lock = OS_UNFAIR_LOCK_INIT;
	_device = [device retain];
	NSUInteger cap = 0;
	if (descriptor != nil) {
		if ([descriptor respondsToSelector:@selector(label)]) {
			_label = [[descriptor label] copy];
		}
		if ([descriptor respondsToSelector:@selector(initialCapacity)]) {
			cap = [descriptor initialCapacity];
		}
	}
	_pending = [[NSMutableSet alloc] initWithCapacity:cap];
	_committed = [[NSArray alloc] init];
	return self;
}

- (void)dealloc
{
	[_pending release];
	[_committed release];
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

- (void)requestResidency
{
	os_unfair_lock_lock(&_lock);
	_resident = YES;
	os_unfair_lock_unlock(&_lock);
}

- (void)endResidency
{
	os_unfair_lock_lock(&_lock);
	_resident = NO;
	os_unfair_lock_unlock(&_lock);
}

- (void)addAllocation:(id)allocation
{
	if (allocation == nil) return;
	os_unfair_lock_lock(&_lock);
	[_pending addObject:allocation];
	os_unfair_lock_unlock(&_lock);
}

- (void)addAllocations:(const id *)allocations count:(NSUInteger)count
{
	if (allocations == NULL || count == 0) return;
	os_unfair_lock_lock(&_lock);
	for (NSUInteger i = 0; i < count; i++) {
		if (allocations[i] != nil) [_pending addObject:allocations[i]];
	}
	os_unfair_lock_unlock(&_lock);
}

- (void)removeAllocation:(id)allocation
{
	if (allocation == nil) return;
	os_unfair_lock_lock(&_lock);
	[_pending removeObject:allocation];
	os_unfair_lock_unlock(&_lock);
}

- (void)removeAllocations:(const id *)allocations count:(NSUInteger)count
{
	if (allocations == NULL || count == 0) return;
	os_unfair_lock_lock(&_lock);
	for (NSUInteger i = 0; i < count; i++) {
		if (allocations[i] != nil) [_pending removeObject:allocations[i]];
	}
	os_unfair_lock_unlock(&_lock);
}

- (void)removeAllAllocations
{
	os_unfair_lock_lock(&_lock);
	[_pending removeAllObjects];
	os_unfair_lock_unlock(&_lock);
}

- (BOOL)containsAllocation:(id)anAllocation
{
	if (anAllocation == nil) return NO;
	os_unfair_lock_lock(&_lock);
	BOOL has = [_pending containsObject:anAllocation];
	os_unfair_lock_unlock(&_lock);
	return has;
}

- (NSArray *)allAllocations
{
	os_unfair_lock_lock(&_lock);
	NSArray *copy = [[_pending allObjects] copy];
	os_unfair_lock_unlock(&_lock);
	return [copy autorelease];
}

- (NSUInteger)allocationCount
{
	os_unfair_lock_lock(&_lock);
	NSUInteger n = [_pending count];
	os_unfair_lock_unlock(&_lock);
	return n;
}

- (void)commit
{
	os_unfair_lock_lock(&_lock);
	NSArray *snap = [[_pending allObjects] copy];
	NSArray *old = _committed;
	_committed = snap;
	uint64_t total = 0;
	for (id alloc in snap) {
		if ([alloc respondsToSelector:@selector(allocatedSize)]) {
			total += (uint64_t)[(id<MTLResource>)alloc allocatedSize];
		}
	}
	_allocatedSize = total;
	os_unfair_lock_unlock(&_lock);
	[old release];
}

- (NSArray *)hakiosCommittedAllocations
{
	os_unfair_lock_lock(&_lock);
	NSArray *snap = [_committed retain];
	os_unfair_lock_unlock(&_lock);
	return [snap autorelease];
}

@end

static os_unfair_lock hm_residency_assoc_lock = OS_UNFAIR_LOCK_INIT;
static const char hm_queue_residency_key = 0;
static const char hm_cb_residency_key = 0;

@implementation NamiMetalCommandQueue (NamiResidency)

- (void)addResidencySet:(id)residencySet
{
	if (residencySet == nil) return;
	os_unfair_lock_lock(&hm_residency_assoc_lock);
	NSMutableSet *sets = objc_getAssociatedObject(self, &hm_queue_residency_key);
	if (sets == nil) {
		sets = [[NSMutableSet alloc] init];
		objc_setAssociatedObject(self, &hm_queue_residency_key, sets, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
		[sets release];
	}
	[sets addObject:residencySet];
	os_unfair_lock_unlock(&hm_residency_assoc_lock);
}

- (void)addResidencySets:(const id *)residencySets count:(NSUInteger)count
{
	if (residencySets == NULL || count == 0) return;
	for (NSUInteger i = 0; i < count; i++) [self addResidencySet:residencySets[i]];
}

- (void)removeResidencySet:(id)residencySet
{
	if (residencySet == nil) return;
	os_unfair_lock_lock(&hm_residency_assoc_lock);
	NSMutableSet *sets = objc_getAssociatedObject(self, &hm_queue_residency_key);
	[sets removeObject:residencySet];
	os_unfair_lock_unlock(&hm_residency_assoc_lock);
}

- (void)removeResidencySets:(const id *)residencySets count:(NSUInteger)count
{
	if (residencySets == NULL || count == 0) return;
	for (NSUInteger i = 0; i < count; i++) [self removeResidencySet:residencySets[i]];
}

@end

@implementation NamiMetalCommandBuffer (NamiResidency)

- (void)useResidencySet:(id)residencySet
{
	if (residencySet == nil) return;
	NSArray *snap = [residencySet isKindOfClass:[NamiMetalResidencySet class]]
			    ? [(NamiMetalResidencySet *)residencySet hakiosCommittedAllocations]
			    : nil;
	os_unfair_lock_lock(&hm_residency_assoc_lock);
	NSMutableArray *held = objc_getAssociatedObject(self, &hm_cb_residency_key);
	if (held == nil) {
		held = [[NSMutableArray alloc] init];
		objc_setAssociatedObject(self, &hm_cb_residency_key, held, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
		[held release];
	}
	[held addObject:residencySet];
	if (snap != nil && [snap count] != 0) [held addObject:snap];
	os_unfair_lock_unlock(&hm_residency_assoc_lock);
}

- (void)useResidencySets:(const id *)residencySets count:(NSUInteger)count
{
	if (residencySets == NULL || count == 0) return;
	for (NSUInteger i = 0; i < count; i++) [self useResidencySet:residencySets[i]];
}

@end

/* ============================================================================================================
 * (GPU-55 G3.5) Counter sample buffers & GPU timestamp queries (A620 ALWAYS_ON 19.2 MHz)
 * ============================================================================================================ */

@implementation NamiMetalCounter
+ (void)load { hm_adopt(self, @protocol(MTLCounter), "MTLCounter"); }
- (instancetype)initWithName:(NSString *)name
{
	if ((self = [super init]) == nil) return nil;
	_name = [name copy];
	return self;
}
- (void)dealloc
{
	[_name release];
	[super dealloc];
}
- (NSString *)name { return _name; }
@end

@implementation NamiMetalCounterSet
+ (void)load { hm_adopt(self, @protocol(MTLCounterSet), "MTLCounterSet"); }
- (instancetype)initWithName:(NSString *)name counters:(NSArray *)counters
{
	if ((self = [super init]) == nil) return nil;
	_name = [name copy];
	_counters = [counters copy];
	return self;
}
- (void)dealloc
{
	[_name release];
	[_counters release];
	[super dealloc];
}
- (NSString *)name { return _name; }
- (NSArray *)counters { return _counters; }
@end

@implementation NamiMetalCounterSampleBuffer
+ (void)load { hm_adopt(self, @protocol(MTLCounterSampleBuffer), "MTLCounterSampleBuffer"); }
- (instancetype)initWithHakiosDevice:(NamiMetalDevice *)device descriptor:(MTLCounterSampleBufferDescriptor *)descriptor error:(NSError **)error
{
	if ((self = [super init]) == nil) return nil;
	if (device == nil || descriptor == nil || [descriptor sampleCount] == 0) {
		if (error != NULL) {
			*error = [NSError errorWithDomain:MTLCounterErrorDomain code:MTLCounterSampleBufferErrorInvalid
						 userInfo:@{ NSLocalizedDescriptionKey: @"counter sample buffer descriptor invalid or sampleCount == 0" }];
		}
		[self release];
		return nil;
	}
	id<MTLCounterSet> cs = [descriptor counterSet];
	if (cs == nil || ![[cs name] isEqualToString:MTLCommonCounterSetTimestamp]) {
		if (error != NULL) {
			*error = [NSError errorWithDomain:MTLCounterErrorDomain code:MTLCounterSampleBufferErrorInvalid
						 userInfo:@{ NSLocalizedDescriptionKey: @"only MTLCommonCounterSetTimestamp counter set is supported on A620" }];
		}
		[self release];
		return nil;
	}
	const NSUInteger count = [descriptor sampleCount];
	if (count > (NSUInteger)(UINT64_MAX / sizeof(uint64_t))) {
		if (error != NULL) {
			*error = [NSError errorWithDomain:MTLCounterErrorDomain code:MTLCounterSampleBufferErrorInvalid
						 userInfo:@{ NSLocalizedDescriptionKey: @"counter sample buffer sampleCount overflow" }];
		}
		[self release];
		return nil;
	}
	_device = [device retain];
	_sampleCount = count;
	_label = [[descriptor label] copy];
	const uint64_t bytes = (uint64_t)count * sizeof(uint64_t);
	_buffer = hakios_metal_buffer_new([device hakiosDevice], bytes);
	if (_buffer == NULL) {
		if (error != NULL) {
			*error = [NSError errorWithDomain:MTLCounterErrorDomain code:MTLCounterSampleBufferErrorOutOfMemory
						 userInfo:@{ NSLocalizedDescriptionKey: [NSString stringWithUTF8String:hakios_metal_error()] }];
		}
		[self release];
		return nil;
	}
	/* Initialize every slot to UINT64_MAX sentinel so unsampled slots resolve as MTLCounterErrorValue. */
	uint64_t *raw = (uint64_t *)hakios_metal_buffer_contents(_buffer);
	if (raw != NULL) {
		for (NSUInteger i = 0; i < count; i++) raw[i] = UINT64_MAX;
	}
	return self;
}
- (void)dealloc
{
	if (_buffer != NULL) hakios_metal_buffer_free(_buffer);
	[_label release];
	[_device release];
	[super dealloc];
}
- (hakios_metal_buffer *)hakiosBuffer { return _buffer; }
- (id<MTLDevice>)device { return (id<MTLDevice>)_device; }
- (NSString *)label { return _label; }
- (NSUInteger)sampleCount { return _sampleCount; }
- (NSData *)resolveCounterRange:(NSRange)range
{
	if (_buffer == NULL || range.location > _sampleCount || range.length > _sampleCount - range.location) {
		return nil;
	}
	NSMutableData *out = [NSMutableData dataWithLength:range.length * sizeof(MTLCounterResultTimestamp)];
	if (out == nil) return nil;
	MTLCounterResultTimestamp *dst = (MTLCounterResultTimestamp *)[out mutableBytes];
	const uint64_t *raw = (const uint64_t *)hakios_metal_buffer_contents(_buffer);
	for (NSUInteger i = 0; i < range.length; i++) {
		dst[i].timestamp = raw != NULL ? hakios_metal_resolve_timestamp_ticks(raw[range.location + i]) : MTLCounterErrorValue;
	}
	return out;
}
@end

/* ============================================================================================================
 * (GPU-55 G3.11) Shared texture handle backed by IOSurface Mach port / global ID
 * ============================================================================================================ */

@implementation NamiMetalSharedTextureHandle
+ (BOOL)supportsSecureCoding { return YES; }
- (instancetype)initWithDevice:(NamiMetalDevice *)device iosurface:(IOSurfaceRef)surface
		   pixelFormat:(MTLPixelFormat)pixelFormat usage:(MTLTextureUsage)usage label:(NSString *)label
{
	if ((self = [super init]) == nil) return nil;
	_device = [device retain];
	_label = [label copy];
	_pixelFormat = pixelFormat;
	_usage = usage;
	_width = surface != NULL ? IOSurfaceGetWidth(surface) : 0;
	_height = surface != NULL ? IOSurfaceGetHeight(surface) : 0;
	_surfaceID = surface != NULL ? IOSurfaceGetID(surface) : 0;
	_machPort = surface != NULL ? IOSurfaceCreateMachPort(surface) : MACH_PORT_NULL;
	return self;
}
- (instancetype)initWithCoder:(NSCoder *)coder
{
	if ((self = [super init]) == nil) return nil;
	_label = [[coder decodeObjectOfClass:[NSString class] forKey:@"label"] copy];
	_surfaceID = (uint32_t)[coder decodeInt32ForKey:@"surfaceID"];
	_pixelFormat = (MTLPixelFormat)[coder decodeIntegerForKey:@"pixelFormat"];
	_usage = (MTLTextureUsage)[coder decodeIntegerForKey:@"usage"];
	_width = (NSUInteger)[coder decodeIntegerForKey:@"width"];
	_height = (NSUInteger)[coder decodeIntegerForKey:@"height"];
	_machPort = MACH_PORT_NULL;
	return self;
}
- (void)encodeWithCoder:(NSCoder *)coder
{
	if (_label != nil) [coder encodeObject:_label forKey:@"label"];
	[coder encodeInt32:(int32_t)_surfaceID forKey:@"surfaceID"];
	[coder encodeInteger:(NSInteger)_pixelFormat forKey:@"pixelFormat"];
	[coder encodeInteger:(NSInteger)_usage forKey:@"usage"];
	[coder encodeInteger:(NSInteger)_width forKey:@"width"];
	[coder encodeInteger:(NSInteger)_height forKey:@"height"];
}
- (void)dealloc
{
	if (_machPort != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), _machPort);
	[_label release];
	[_device release];
	[super dealloc];
}
- (id<MTLDevice>)device { return (id<MTLDevice>)_device; }
- (NSString *)label { return _label; }
- (mach_port_t)hakiosMachPort { return _machPort; }
- (uint32_t)hakiosSurfaceID { return _surfaceID; }
- (MTLPixelFormat)hakiosPixelFormat { return _pixelFormat; }
- (MTLTextureUsage)hakiosUsage { return _usage; }
- (NSUInteger)hakiosWidth { return _width; }
- (NSUInteger)hakiosHeight { return _height; }
@end
