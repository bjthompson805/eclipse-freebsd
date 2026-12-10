// SPDX-FileCopyrightText: 2026 Darling Developers
// SPDX-License-Identifier: MPL-2.0

#import <Metal/MTLIndirectCommandBuffer.h>
#import <Metal/MTLIndirectCommandBufferInternal.h>
#import <Metal/MTLBufferInternal.h>
#import <Metal/MTLTypesInternal.h>
#import <Metal/stubs.h>

#if __LP64__


@implementation MTLIndirectCommandBufferDescriptor

@synthesize inheritPipelineState = _inheritPipelineState;
@synthesize inheritBuffers = _inheritBuffers;
@synthesize maxVertexBufferBindCount = _maxVertexBufferBindCount;
@synthesize maxFragmentBufferBindCount = _maxFragmentBufferBindCount;
@synthesize maxKernelBufferBindCount = _maxKernelBufferBindCount;
@synthesize commandTypes = _commandTypes;

- (id)copyWithZone: (NSZone*)zone
{
	MTLIndirectCommandBufferDescriptor* copy =
		[[MTLIndirectCommandBufferDescriptor allocWithZone: zone] init];

	copy.inheritPipelineState = _inheritPipelineState;
	copy.inheritBuffers = _inheritBuffers;
	copy.maxVertexBufferBindCount = _maxVertexBufferBindCount;
	copy.maxFragmentBufferBindCount = _maxFragmentBufferBindCount;
	copy.maxKernelBufferBindCount = _maxKernelBufferBindCount;
	copy.commandTypes = _commandTypes;

	return copy;
}

@end

#endif // __LP64__

@implementation MTLIndirectCommandBufferInternal

#if DARLING_METAL_ENABLED

{
	std::shared_ptr<Indium::IndirectCommandBuffer> _buffer;
}

@synthesize device = _device;
@synthesize resourceOptions = _resourceOptions;
@synthesize label = _label;

std::shared_ptr<Indium::IndirectCommandBuffer> MTLIndirectCommandBufferGetIndium(id<MTLIndirectCommandBuffer> object)
{
	static const Class internalClass = [MTLIndirectCommandBufferInternal class];

	if (!MTLObjectIsInstanceOf(object, internalClass)) {
		return nullptr;
	}
	return ((MTLIndirectCommandBufferInternal*)object)->_buffer;
}

- (instancetype)initWithIndirectCommandBuffer: (std::shared_ptr<Indium::IndirectCommandBuffer>)buffer
                                       device: (id<MTLDevice>)device
                              resourceOptions: (MTLResourceOptions)options
{
	self = [super init];
	if (self != nil) {
		_buffer = buffer;
		_device = [device retain];
		_resourceOptions = options;
	}
	return self;
}

- (void)dealloc
{
	[_device release];
	[_label release];
	[super dealloc];
}

- (NSUInteger)size
{
	return _buffer->size();
}

- (void)resetWithRange: (NSRange)range
{
	_buffer->reset(Indium::Range<size_t> { range.location, range.length });
}

- (id<MTLHeap>)heap
{
	return nil;
}

- (NSUInteger)heapOffset
{
	return 0;
}

- (NSUInteger)allocatedSize
{
	return _buffer->allocatedSize();
}

- (void)makeAliasable
{
}

- (BOOL)isAliasable
{
	return NO;
}

- (MTLPurgeableState)setPurgeableState: (MTLPurgeableState)state
{
	// as MTLBuffer: resources are never purgeable (MTLBuffer.mm)
	return MTLPurgeableStateNonVolatile;
}

- (MTLCPUCacheMode)cpuCacheMode
{
	return static_cast<MTLCPUCacheMode>((self.resourceOptions >> MTLResourceCPUCacheModeShift) & 0x0f);
}

- (MTLStorageMode)storageMode
{
	return static_cast<MTLStorageMode>((self.resourceOptions >> MTLResourceStorageModeShift) & 0x0f);
}

- (MTLHazardTrackingMode)hazardTrackingMode
{
	return static_cast<MTLHazardTrackingMode>((self.resourceOptions >> MTLResourceHazardTrackingModeShift) & 0x0f);
}

#else

@dynamic device;
@dynamic resourceOptions;
@dynamic label;
@dynamic size;
@dynamic cpuCacheMode;
@dynamic storageMode;
@dynamic hazardTrackingMode;
@dynamic heap;
@dynamic heapOffset;
@dynamic allocatedSize;

MTL_UNSUPPORTED_CLASS

#endif

@end

@implementation MTLArgumentEncoderInternal

#if DARLING_METAL_ENABLED

{
	std::shared_ptr<Indium::ArgumentEncoder> _encoder;
}

@synthesize device = _device;
@synthesize label = _label;

- (instancetype)initWithEncoder: (std::shared_ptr<Indium::ArgumentEncoder>)encoder
                         device: (id<MTLDevice>)device
{
	self = [super init];
	if (self != nil) {
		_encoder = encoder;
		_device = [device retain];
	}
	return self;
}

- (void)dealloc
{
	[_device release];
	[_label release];
	[super dealloc];
}

- (NSUInteger)encodedLength
{
	return _encoder->encodedLength();
}

- (NSUInteger)alignment
{
	return _encoder->alignment();
}

- (void)setArgumentBuffer: (id<MTLBuffer>)argumentBuffer offset: (NSUInteger)offset
{
	_encoder->setArgumentBuffer(MTLBufferGetIndium(argumentBuffer), offset);
}

- (void)setArgumentBuffer: (id<MTLBuffer>)argumentBuffer startOffset: (NSUInteger)startOffset arrayElement: (NSUInteger)arrayElement
{
	// the stride between array elements is not confirmed against Metal: nothing set
	NSLog(@"MTLArgumentEncoder: -setArgumentBuffer:startOffset:arrayElement: is not implemented");
}

- (void)setIndirectCommandBuffer: (id<MTLIndirectCommandBuffer>)indirectCommandBuffer atIndex: (NSUInteger)index
{
	_encoder->setIndirectCommandBuffer(MTLIndirectCommandBufferGetIndium(indirectCommandBuffer), index);
}

// Not implemented by any Indium yet: logged, nothing written.
- (void)setBuffer: (id<MTLBuffer>)buffer offset: (NSUInteger)offset atIndex: (NSUInteger)index
{
	NSLog(@"MTLArgumentEncoder: -setBuffer:offset:atIndex: is not implemented");
}

- (void)setBuffers: (const id<MTLBuffer> _Nullable[_Nonnull])buffers offsets: (const NSUInteger[_Nonnull])offsets withRange: (NSRange)range
{
	NSLog(@"MTLArgumentEncoder: -setBuffers:offsets:withRange: is not implemented");
}

- (void)setTexture: (id<MTLTexture>)texture atIndex: (NSUInteger)index
{
	NSLog(@"MTLArgumentEncoder: -setTexture:atIndex: is not implemented");
}

- (void)setTextures: (const id<MTLTexture> _Nullable[_Nonnull])textures withRange: (NSRange)range
{
	NSLog(@"MTLArgumentEncoder: -setTextures:withRange: is not implemented");
}

- (void)setSamplerState: (id<MTLSamplerState>)sampler atIndex: (NSUInteger)index
{
	NSLog(@"MTLArgumentEncoder: -setSamplerState:atIndex: is not implemented");
}

- (void)setSamplerStates: (const id<MTLSamplerState> _Nullable[_Nonnull])samplers withRange: (NSRange)range
{
	NSLog(@"MTLArgumentEncoder: -setSamplerStates:withRange: is not implemented");
}

- (void*)constantDataAtIndex: (NSUInteger)index
{
	NSLog(@"MTLArgumentEncoder: -constantDataAtIndex: is not implemented");
	return NULL;
}

- (void)setRenderPipelineState: (id<MTLRenderPipelineState>)pipeline atIndex: (NSUInteger)index
{
	NSLog(@"MTLArgumentEncoder: -setRenderPipelineState:atIndex: is not implemented");
}

- (void)setComputePipelineState: (id<MTLComputePipelineState>)pipeline atIndex: (NSUInteger)index
{
	NSLog(@"MTLArgumentEncoder: -setComputePipelineState:atIndex: is not implemented");
}

- (id<MTLArgumentEncoder>)newArgumentEncoderForBufferAtIndex: (NSUInteger)index
{
	NSLog(@"MTLArgumentEncoder: -newArgumentEncoderForBufferAtIndex: is not implemented");
	return nil;
}

#else

@dynamic device;
@dynamic label;
@dynamic encodedLength;
@dynamic alignment;

MTL_UNSUPPORTED_CLASS

#endif

@end
