#version 450
#ifdef LAYERED
#extension GL_ARB_shader_viewport_layer_array : require
#endif
// A rectangle (x0, y0, x1, y1 in NDC) at depth z, from six vertices.
layout(push_constant) uniform Quad { vec4 rect; vec4 color; float z; } q;
void main()
{
   const vec2 corners[6] = vec2[](vec2(0, 0), vec2(1, 0), vec2(0, 1),
                                  vec2(1, 0), vec2(1, 1), vec2(0, 1));
   vec2 c = corners[gl_VertexIndex];
   vec2 position = mix(q.rect.xy, q.rect.zw, c);
#ifdef LAYERED
   gl_Layer = gl_InstanceIndex;
   if (gl_Layer == 1)
      position.x = -position.x;
#endif
   gl_Position = vec4(position, q.z, 1.0);
}
