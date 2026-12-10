// EXPECT: valid
// DISASM-MATCH: OpTypeInt 8 0
//
// A fixed underlying type narrower than int (uchar here) keeps its range, a typedef of a scoped
// enum qualifies its enumerators, and a function takes and returns the enum by value.
#include <metal_stdlib>
using namespace metal;
enum class Small : uchar { Lo = 1, Hi = 255 };
enum class Wide : uint { Big = 4000000000u };
typedef Small S;
constant Small kSmall = Small::Hi;
struct Pair { Small s; int v; };
int weight(Small s) { return s == Small::Hi ? 7 : 3; }
Small pick(int x) { return x ? Small::Hi : Small::Lo; }
kernel void k(device uint* out [[buffer(0)]], uint i [[thread_position_in_grid]])
{
	S t = S::Hi;
	Pair p = { Small::Lo, 2 };
	out[0] = static_cast<uint>(t) + static_cast<uint>(Wide::Big);
	out[1] = weight(pick(int(i))) + static_cast<uint>(p.s) + p.v;
	out[2] = kSmall == Small::Hi;
}
