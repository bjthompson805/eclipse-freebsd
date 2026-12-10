#include "sema/emitter.h"

namespace mslc {

// The integer and three-operand builtins that GLSL.std.450 has no single instruction for. values are
// already one type; type is that type.
Id Emitter::emitIntegerBuiltin(const MathBuiltin& builtin, std::vector<Id>& values, Id type) {
	const std::string name = builtin.name;
	const uint32_t width = _types.vectorWidth(type);
	const Id component = width > 1 ? _types.componentOf(type) : type;
	const uint32_t bits = _types.bitWidth(type);
	const bool isFloat = _types.isFloat(type);
	const bool isSigned = _types.isSignedInt(type);
	const ScalarKind kind = *_types.scalarKindOf(component);

	if (_glslSet == InvalidId) {
		std::vector<uint32_t> setName;
		spirv::Builder::appendString(setName, "GLSL.std.450");
		_glslSet = _builder.emitDecl(spirv::OpExtInstImport, setName);
	}
	const auto shaped = [&](ScalarKind scalarKind) {
		return width > 1 ? _types.vector(scalarKind, width) : _types.scalar(scalarKind);
	};
	const auto ext = [&](Id resultType, uint32_t instruction, std::vector<Id> operands) {
		operands.insert(operands.begin(), { _glslSet, instruction });
		return _builder.emitTyped(spirv::OpExtInst, resultType, operands);
	};
	// A constant of the argument's integer type, the same in every lane. A narrow signed type holds
	// its value sign-extended in the literal word.
	const auto constant = [&](Id constantType, ScalarKind scalarKind, uint64_t value) {
		const Id scalarType = _types.scalar(scalarKind);
		const uint32_t scalarBits = _types.bitWidth(scalarType);
		std::vector<uint32_t> words { static_cast<uint32_t>(value) };
		if (scalarBits == 64) {
			words.push_back(static_cast<uint32_t>(value >> 32));
		} else if (scalarBits < 32) {
			const uint32_t mask = (1u << scalarBits) - 1;
			words[0] &= mask;
			if (isSignedInteger(scalarKind) && (words[0] >> (scalarBits - 1))) {
				words[0] |= ~mask;
			}
		}
		Id id = _builder.emitDeclTyped(spirv::OpConstant, scalarType, words);
		if (_types.vectorWidth(constantType) > 1) {
			id = _builder.emitDeclTyped(spirv::OpConstantComposite, constantType,
				std::vector<uint32_t>(_types.vectorWidth(constantType), id));
		}
		return id;
	};
	const auto boolShape = [&] { return width > 1 ? _types.vector(ScalarKind::Bool, width) : _boolType; };
	const auto bitcast = [&](Id value, Id to) { return _builder.emitTyped(spirv::OpBitcast, to, { value }); };

	if (builtin.shape == MathShape::Min3 || builtin.shape == MathShape::Max3 || builtin.shape == MathShape::Median3) {
		// NMin and NMax (79, 80) answer the other operand for a NaN, as min and max do.
		const auto pick = [&](bool larger, Id a, Id b) {
			const uint32_t instruction = isFloat ? (larger ? 80 : 79)
				: isSigned ? (larger ? 42 : 39) : (larger ? 41 : 38);
			return ext(type, instruction, { a, b });
		};
		if (builtin.shape == MathShape::Median3) {
			const Id low = pick(false, values[0], values[1]);
			const Id high = pick(true, values[0], values[1]);
			const Id median = pick(true, low, pick(false, high, values[2]));
			if (!isFloat) {
				return median;
			}
			// QUIRK: a float median3 whose third operand is NaN is the smaller of the first two, where the plain
			// formula above (NMin and NMax answer the other operand for a NaN) gives the larger. A NaN first or
			// second operand already agrees: it is ignored. Not documented. Evidence: black-box observation of
			// median3 and fmedian3 on an Apple M2 GPU, macOS 27.0.1 (tier 2): for each of the 26 pairs of finite,
			// infinite, denormal and signed-zero values tried as the first two operands with NaN as the third, the
			// result is their minimum (a probe kernel on that GPU, slot median3_f); other GPUs were not observed.
			// Test: the guest test msl_math_builtin_edges (darling-metal), median3 with a NaN third operand.
			const Id thirdIsNaN = _builder.emitTyped(spirv::OpIsNan, boolShape(), { values[2] });
			return _builder.emitTyped(spirv::OpSelect, type, { thirdIsNaN, low, median });
		}
		const bool larger = builtin.shape == MathShape::Max3;
		return pick(larger, pick(larger, values[0], values[1]), values[2]);
	}

	if (isFloat || bits < 8) {
		throw CompileError(name + " takes integer scalars or vectors");
	}
	const ScalarKind unsignedKind = *integerKind(bits, false);
	const Id unsignedType = shaped(unsignedKind);

	if (builtin.shape == MathShape::AbsDiff) {
			const Id greater = _builder.emitTyped(isSigned ? spirv::OpSGreaterThan : spirv::OpUGreaterThan,
				boolShape(), { values[0], values[1] });
			const Id forward = _builder.emitTyped(spirv::OpISub, type, { values[0], values[1] });
			const Id backward = _builder.emitTyped(spirv::OpISub, type, { values[1], values[0] });
			const Id result = _builder.emitTyped(spirv::OpSelect, type, { greater, forward, backward });
			return isSigned ? bitcast(result, unsignedType) : result;
	}

	if (builtin.shape == MathShape::SubSat && !isSigned) {
		const Id greater = _builder.emitTyped(spirv::OpUGreaterThan, boolShape(), { values[0], values[1] });
		const Id difference = _builder.emitTyped(spirv::OpISub, type, { values[0], values[1] });
		return _builder.emitTyped(spirv::OpSelect, type, { greater, difference, constant(type, kind, 0) });
	}

	if (builtin.shape == MathShape::AddSat || builtin.shape == MathShape::SubSat) {
		const bool adding = builtin.shape == MathShape::AddSat;
		const Id result = _builder.emitTyped(adding ? spirv::OpIAdd : spirv::OpISub, type, { values[0], values[1] });
		if (!isSigned) {
			const Id wrapped = _builder.emitTyped(spirv::OpULessThan, boolShape(), { result, values[0] });
			return _builder.emitTyped(spirv::OpSelect, type, { wrapped, constant(type, kind, ~0ull), result });
		}
		// Overflow is a sign change the operands do not explain: for a + b both operands differ in sign
		// from the sum; for a - b the operands differ and the difference's sign is not a's.
		const Id zero = constant(type, kind, 0);
		const Id aXorR = _builder.emitTyped(spirv::OpBitwiseXor, type, { values[0], result });
		const Id other = adding ? _builder.emitTyped(spirv::OpBitwiseXor, type, { values[1], result })
			: _builder.emitTyped(spirv::OpBitwiseXor, type, { values[0], values[1] });
		const Id both = _builder.emitTyped(spirv::OpBitwiseAnd, type, { aXorR, other });
		const Id overflow = _builder.emitTyped(spirv::OpSLessThan, boolShape(), { both, zero });
		const Id negative = _builder.emitTyped(spirv::OpSLessThan, boolShape(), { values[0], zero });
		const uint64_t max = (1ull << (bits - 1)) - 1;
		const Id limit = _builder.emitTyped(spirv::OpSelect, type,
			{ negative, constant(type, kind, max + 1), constant(type, kind, max) });
		return _builder.emitTyped(spirv::OpSelect, type, { overflow, limit, result });
	}

	if (builtin.shape == MathShape::Ctz) {
		if (bits > 32) {
			throw CompileError(name + " of a 64-bit integer is not lowered yet");
		}
		// FindILsb takes 32-bit operands only, so a narrower value is zero-extended and given a set bit
		// just past its width, which makes ctz(0) the width, as Metal defines it.
		const ScalarKind wide = ScalarKind::UInt;
		const Id wideType = shaped(wide);
		Id operand = isSigned ? bitcast(values[0], unsignedType) : values[0];
		if (bits < 32) {
			operand = _builder.emitTyped(spirv::OpUConvert, wideType, { operand });
			operand = _builder.emitTyped(spirv::OpBitwiseOr, wideType, { operand, constant(wideType, wide, 1ull << bits) });
		}
		Id result = ext(wideType, 73, { operand });
		if (bits == 32) {
			const Id isZero = _builder.emitTyped(spirv::OpIEqual, boolShape(), { operand, constant(wideType, wide, 0) });
			result = _builder.emitTyped(spirv::OpSelect, wideType, { isZero, constant(wideType, wide, 32), result });
		} else {
			result = _builder.emitTyped(spirv::OpUConvert, unsignedType, { result });
		}
		return isSigned ? bitcast(result, type) : result;
	}

	if (builtin.shape == MathShape::Mul24 || builtin.shape == MathShape::Mad24) {
		if (bits != 32) {
			throw CompileError(name + " takes 32-bit integers");
		}
		// Only the low 24 bits of each factor count; a signed factor is sign-extended from bit 23.
		const auto low24 = [&](Id value) {
			if (isSigned) {
				const Id eight = constant(type, kind, 8);
				const Id shifted = _builder.emitTyped(spirv::OpShiftLeftLogical, type, { value, eight });
				return _builder.emitTyped(spirv::OpShiftRightArithmetic, type, { shifted, eight });
			}
			return _builder.emitTyped(spirv::OpBitwiseAnd, type, { value, constant(type, kind, 0xFFFFFF) });
		};
		const Id product = _builder.emitTyped(spirv::OpIMul, type, { low24(values[0]), low24(values[1]) });
		return builtin.shape == MathShape::Mul24 ? product
			: _builder.emitTyped(spirv::OpIAdd, type, { product, values[2] });
	}

	throw CompileError(name + " is not lowered yet");
}

} // namespace mslc
