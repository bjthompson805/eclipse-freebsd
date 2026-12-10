// SPDX-FileCopyrightText: 2026 Darling Developers
// SPDX-License-Identifier: MPL-2.0

#ifndef _METAL_MTLINDIRECTCOMMANDBUFFER_H_
#define _METAL_MTLINDIRECTCOMMANDBUFFER_H_

#import <Foundation/Foundation.h>

#import <Metal/MTLDefines.h>
#import <Metal/MTLResource.h>

METAL_DECLARATIONS_BEGIN

typedef NS_OPTIONS(NSUInteger, MTLIndirectCommandType) {
	MTLIndirectCommandTypeDraw = 1,
	MTLIndirectCommandTypeDrawIndexed = 1 << 1,
	MTLIndirectCommandTypeDrawPatches = 1 << 2,
	MTLIndirectCommandTypeDrawIndexedPatches = 1 << 3,
	MTLIndirectCommandTypeConcurrentDispatch = 1 << 5,
	MTLIndirectCommandTypeConcurrentDispatchThreads = 1 << 6,
	MTLIndirectCommandTypeDrawMeshThreadgroups = 1 << 7,
	MTLIndirectCommandTypeDrawMeshThreads = 1 << 8,
};

// The range of commands executeCommandsInBuffer:indirectBuffer:indirectBufferOffset: reads from GPU memory.
typedef struct {
	uint32_t location;
	uint32_t length;
} MTLIndirectCommandBufferExecutionRange;

/**
 * Describes an indirect command buffer to allocate. A stored value is returned unchanged.
 *
 * The native AGX Indium makes buffers of draws (Draw, DrawIndexed) that inherit both the pipeline state and the
 * buffers, encoded by a kernel (render_command); -[MTLDevice newIndirectCommandBufferWithDescriptor:...] returns nil
 * for anything else, and for an Indium without indirect command buffers.
 */
MTL_EXPORT
@interface MTLIndirectCommandBufferDescriptor : NSObject <NSCopying>

@property(nonatomic) BOOL inheritPipelineState;
@property(nonatomic) BOOL inheritBuffers;
@property(nonatomic) NSUInteger maxVertexBufferBindCount;
@property(nonatomic) NSUInteger maxFragmentBufferBindCount;
@property(nonatomic) NSUInteger maxKernelBufferBindCount;
@property(nonatomic) MTLIndirectCommandType commandTypes;

@end

@protocol MTLIndirectCommandBuffer <MTLResource>

// The number of commands (maxCommandCount).
@property(readonly) NSUInteger size;

// Makes the commands in `range` empty: executing one does nothing.
- (void)resetWithRange: (NSRange)range;

@end

METAL_DECLARATIONS_END

#endif // _METAL_MTLINDIRECTCOMMANDBUFFER_H_
