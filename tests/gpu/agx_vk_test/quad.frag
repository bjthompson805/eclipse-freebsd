#version 450
layout(push_constant) uniform Quad { vec4 rect; vec4 color; float z; } q;
layout(location = 0) out vec4 color;
void main()
{
   color = q.color;
}
