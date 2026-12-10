#version 450
// One triangle over the upper-left half of the target: x + y < 63 in pixels.
#ifdef SMOOTHVEC2
#define LINVEC2
#define VEC2_INTERP
#else
#define VEC2_INTERP noperspective
#endif
#ifdef LINVEC2
layout(location = 0) VEC2_INTERP out vec2 v;
#endif
#ifdef LINSPLIT
layout(location = 0) noperspective out float a;
layout(location = 1) noperspective out float b;
#endif
#ifdef CULL2
out float gl_CullDistance[2];
#elif defined(CULL1)
out float gl_CullDistance[1];
#endif
// The vertex index keeps the linker from folding written values into
// constants, which would drop their coefficient bindings.
#define NC(x) ((x) * float(gl_VertexIndex >= 0))
void main()
{
   const vec2 corners[3] = vec2[](vec2(-1.0, -1.0), vec2(1.0, -1.0), vec2(-1.0, 1.0));
   gl_Position = vec4(corners[gl_VertexIndex], 0.0, 1.0);
#ifdef LINVEC2
   v = NC(vec2(1.0, 2.0));
#endif
#ifdef LINSPLIT
   a = NC(1.0);
   b = NC(2.0);
#endif
#ifdef CULL2
   // vkdraw-cull2*: two cull distances. CULL2 at every vertex; MIX0 or
   // MIX1 makes that plane +1 at vertex 0 and -1 at the others.
   gl_CullDistance[0] = NC(CULL2);
   gl_CullDistance[1] = NC(CULL2);
#ifdef MIX0
   gl_CullDistance[0] = gl_VertexIndex == 0 ? 1.0 : -1.0;
#endif
#ifdef MIX1
   gl_CullDistance[1] = gl_VertexIndex == 0 ? 1.0 : -1.0;
#endif
#elif defined(CULL1)
   gl_CullDistance[0] = CULL1;
#endif
}
