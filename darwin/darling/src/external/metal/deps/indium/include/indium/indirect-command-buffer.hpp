#pragma once

#include <indium/resource.hpp>
#include <indium/types.hpp>

#include <cstdint>
#include <memory>

namespace Indium {
	class Buffer;

	/** The commands an indirect command buffer may hold (MTLIndirectCommandType's bits). */
	enum class IndirectCommandType: uint64_t {
		Draw = 1 << 0,
		DrawIndexed = 1 << 1,
		DrawPatches = 1 << 2,
		DrawIndexedPatches = 1 << 3,
		ConcurrentDispatch = 1 << 5,
		ConcurrentDispatchThreads = 1 << 6,
		DrawMeshThreadgroups = 1 << 7,
		DrawMeshThreads = 1 << 8,
	};

	INDIUM_BITFLAG_ENUM_CLASS(IndirectCommandType);

	struct IndirectCommandBufferDescriptor {
		IndirectCommandType commandTypes = static_cast<IndirectCommandType>(0);
		/** Whether the commands take the encoder's pipeline state and buffers instead of their own. */
		bool inheritPipelineState = false;
		bool inheritBuffers = false;
		size_t maxVertexBufferBindCount = 0;
		size_t maxFragmentBufferBindCount = 0;
		size_t maxKernelBufferBindCount = 0;
	};

	/**
	 * Commands encoded on the GPU (a shader's render_command) or the CPU, executed by a render command encoder
	 * (RenderCommandEncoder::executeCommandsInBuffer).
	 */
	class IndirectCommandBuffer: public Resource {
	public:
		virtual ~IndirectCommandBuffer() = default;

		/** The number of commands it holds (maxCommandCount). */
		virtual size_t size() const = 0;

		/** Makes the commands in `range` empty: executing one does nothing. */
		virtual void reset(Range<size_t> range) = 0;
	};

	/**
	 * Writes the descriptors of an argument buffer (an `[[id(n)]]` struct a function takes in a buffer) into a
	 * buffer, the layout the function's metadata gives it.
	 */
	class ArgumentEncoder {
	public:
		virtual ~ArgumentEncoder() = default;

		virtual std::shared_ptr<Device> device() = 0;

		/** The bytes one argument buffer takes, and the alignment it needs. */
		virtual size_t encodedLength() const = 0;
		virtual size_t alignment() const = 0;

		/** Where the following calls write: `offset` bytes into `buffer`, which must stay alive while they do. */
		virtual void setArgumentBuffer(const std::shared_ptr<Buffer>& buffer, size_t offset) = 0;

		/** The `command_buffer` member with `[[id(index)]]`. */
		virtual void setIndirectCommandBuffer(const std::shared_ptr<IndirectCommandBuffer>& indirectCommandBuffer, size_t index) = 0;
	};
};
