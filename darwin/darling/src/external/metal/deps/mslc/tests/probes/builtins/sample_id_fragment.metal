// EXPECT: valid
// DISASM: OpCapability SampleRateShading
// DISASM: BuiltIn SampleId
// DISASM: Flat
//
// [[sample_id]] is the fragment's sample index. Vulkan's SampleId needs the
// SampleRateShading capability (and the sampleRateShading feature on the device).
#include <metal_stdlib>
using namespace metal;
struct In { float4 position [[position]]; };
fragment float4 f(In in [[stage_in]], uint s [[sample_id]])
{
	return float4(float(s));
}
