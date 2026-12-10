// EXPECT: valid
// DISASM-NO-MATCH: OpCapability SampleRateShading[\s\S]*OpCapability SampleRateShading
// DISASM: BuiltIn SampleId
// DISASM: Sample
//
// The capability is declared once when both the builtin and [[sample_perspective]] need it.
#include <metal_stdlib>
using namespace metal;
struct In { float4 position [[position]]; float v [[user(locn0), sample_perspective]]; };
fragment float4 f(In in [[stage_in]], uint s [[sample_id]])
{
	return float4(in.v + float(s));
}
