// EXPECT: valid
// DISASM: OpSwitch
//
// A scoped enum's enumerators are reached as E::A, convert to an integer only through a cast,
// compare with their own type, and switch. Apple accepts all of it (newLibraryWithSource).
#include <metal_stdlib>
using namespace metal;
enum class Mode : int { Off, On = 5, Auto };
enum struct Plain { X, Y };
kernel void k(device int* out [[buffer(0)]], uint i [[thread_position_in_grid]])
{
	Mode m = i ? Mode::Auto : Mode::On;
	out[0] = static_cast<int>(m);
	out[1] = (int)Mode::Auto;
	out[2] = int(Plain::Y);
	out[3] = m == Mode::Auto;
	out[4] = m != Mode::Off;
	out[5] = m < Mode::Auto;
	switch (m) {
		case Mode::Off: out[6] = 10; break;
		case Mode::On: out[6] = 20; break;
		default: out[6] = 30; break;
	}
	m = Mode::Off;
	out[7] = static_cast<int>(static_cast<Mode>(6));
	out[8] = static_cast<int>(m);
}
