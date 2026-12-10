// SPDX-FileCopyrightText: 2026 Darling Developers
// SPDX-License-Identifier: MPL-2.0

#ifndef _METAL_MTLINDIRECTCOMMANDBUFFERINTERNAL_H_
#define _METAL_MTLINDIRECTCOMMANDBUFFERINTERNAL_H_

#import <Metal/MTLIndirectCommandBuffer.h>
#import <Metal/MTLArgumentEncoder.h>
#import <Metal/MTLDevice.h>

#if DARLING_METAL_ENABLED
#include <indium/indium.hpp>
#endif

METAL_DECLARATIONS_BEGIN

// private export
MTL_EXPORT
@interface MTLIndirectCommandBufferInternal : NSObject <MTLIndirectCommandBuffer>

#if DARLING_METAL_ENABLED
- (instancetype)initWithIndirectCommandBuffer: (std::shared_ptr<Indium::IndirectCommandBuffer>)buffer
                                       device: (id<MTLDevice>)device
                              resourceOptions: (MTLResourceOptions)options;
#endif

@end

// private export
MTL_EXPORT
@interface MTLArgumentEncoderInternal : NSObject <MTLArgumentEncoder>

#if DARLING_METAL_ENABLED
- (instancetype)initWithEncoder: (std::shared_ptr<Indium::ArgumentEncoder>)encoder
                         device: (id<MTLDevice>)device;
#endif

@end

METAL_DECLARATIONS_END

#if DARLING_METAL_ENABLED
// The Indium indirect command buffer behind `object`, without a message send. Empty for nil and for objects this
// framework did not create.
std::shared_ptr<Indium::IndirectCommandBuffer> MTLIndirectCommandBufferGetIndium(id<MTLIndirectCommandBuffer> object);
#endif

#endif // _METAL_MTLINDIRECTCOMMANDBUFFERINTERNAL_H_
