// EXPECT: valid
// DISASM-MATCH: OpCompositeConstruct %v4int %[_0-9a-zA-Z]+ %[_0-9a-zA-Z]+ %int_0 %int_1
// DISASM-MATCH: OpBitcast %uint %int_1
// DISASM-MATCH: OpConvertSToF %float %int_1
// Refs #416: the vector-widening prelude a d3d11-to-MSL translator puts in front of its fragment shaders: declared-only
// primary templates with explicit and partial specializations, an alias template over a member type of an
// instance, and a function template whose return type and body name members of instances of its parameter.
#include <metal_stdlib>
using namespace metal;

struct PInput
{
	float4 v1 [[ user(idxInOut1) ]];
};

struct POutput
{
	float4 o0 [[ color(0) ]];
};

constant uint2 icb[2] = { uint2(3, 4), uint2(5, 6) };

namespace
{
#define ALWAYS_INLINE [[maybe_unused]] inline __attribute__((always_inline))

template<typename T, unsigned N> struct IdxVectorHelper;
template<> struct IdxVectorHelper<float, 1>		{ using Type = float; };
template<> struct IdxVectorHelper<float, 2>		{ using Type = float2; };
template<> struct IdxVectorHelper<float, 3>		{ using Type = float3; };
template<> struct IdxVectorHelper<float, 4>		{ using Type = float4; };
template<> struct IdxVectorHelper<uint, 1>		{ using Type = uint; };
template<> struct IdxVectorHelper<uint, 2>		{ using Type = uint2; };
template<> struct IdxVectorHelper<uint, 3>		{ using Type = uint3; };
template<> struct IdxVectorHelper<uint, 4>		{ using Type = uint4; };
template<> struct IdxVectorHelper<int, 1>		{ using Type = int; };
template<> struct IdxVectorHelper<int, 2>		{ using Type = int2; };
template<> struct IdxVectorHelper<int, 3>		{ using Type = int3; };
template<> struct IdxVectorHelper<int, 4>		{ using Type = int4; };
template<typename T, unsigned N>
using IdxVector = typename IdxVectorHelper<T,N>::Type;

template <typename T> struct IdxVectorTraits;
template <> struct IdxVectorTraits <float>		{ typedef float Component;	enum { kLength = 1 }; };
template <> struct IdxVectorTraits <float2>		{ typedef float Component;	enum { kLength = 2 }; };
template <> struct IdxVectorTraits <float3>		{ typedef float Component;	enum { kLength = 3 }; };
template <> struct IdxVectorTraits <float4>		{ typedef float Component;	enum { kLength = 4 }; };
template <> struct IdxVectorTraits <int>		{ typedef int Component;	enum { kLength = 1 }; };
template <> struct IdxVectorTraits <int2>		{ typedef int Component;	enum { kLength = 2 }; };
template <> struct IdxVectorTraits <int3>		{ typedef int Component;	enum { kLength = 3 }; };
template <> struct IdxVectorTraits <int4>		{ typedef int Component;	enum { kLength = 4 }; };
template <> struct IdxVectorTraits <uint>		{ typedef uint Component;	enum { kLength = 1 }; };
template <> struct IdxVectorTraits <uint2>		{ typedef uint Component;	enum { kLength = 2 }; };
template <> struct IdxVectorTraits <uint3>		{ typedef uint Component;	enum { kLength = 3 }; };
template <> struct IdxVectorTraits <uint4>		{ typedef uint Component;	enum { kLength = 4 }; };


template <typename T, uint L> struct IdxWidenHelper;

template <typename T> struct IdxWidenHelper <T, 4>
{
	ALWAYS_INLINE static IdxVector<T,4> IdxWiden(IdxVector<T,4> inSample) { return inSample; }
};

template <typename T> struct IdxWidenHelper <T, 3>
{
	ALWAYS_INLINE static IdxVector<T,4> IdxWiden(IdxVector<T,3> inSample) { return IdxVector<T,4>(inSample.x, inSample.y, inSample.z, 1); }
};

template <typename T> struct IdxWidenHelper <T, 2>
{
	ALWAYS_INLINE static IdxVector<T,4> IdxWiden(IdxVector<T,2> inSample) { return IdxVector<T,4>(inSample.x, inSample.y, 0, 1); }
};

template <typename T> struct IdxWidenHelper <T, 1>
{
	ALWAYS_INLINE static IdxVector<T,4> IdxWiden(T inSample) { return IdxVector<T,4>(inSample, 0, 0, 1); }
};

template <typename T> IdxVector<typename IdxVectorTraits<T>::Component, 4> IdxWidenSample( T inSample )
{
	return IdxWidenHelper< typename IdxVectorTraits<T>::Component, IdxVectorTraits<T>::kLength >::IdxWiden(inSample);
}
} // end anonymous namespace

fragment POutput fragment_main
(
	PInput input [[ stage_in ]]
)
{
	POutput output;
	float4 a = IdxWidenSample(input.v1.xyz);
	int4 b = IdxWidenSample(int2(input.v1.xy));
	uint4 c = IdxWidenSample(icb[int(input.v1.w)]);
	float4 d = IdxWidenSample(input.v1);
	float4 e = IdxWidenSample(input.v1.x);
	output.o0 = a + float4(b) + float4(c) + d + e;
	return output;
}
