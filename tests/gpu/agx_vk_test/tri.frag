#version 450
layout(location = 0) out vec4 color;
#ifdef READCULL
in float gl_CullDistance[2];
#endif
#ifdef SMOOTHVEC2
#define LINVEC2
#define VEC2_INTERP
#else
#define VEC2_INTERP noperspective
#endif
#ifdef LINVEC2
layout(location = 0) VEC2_INTERP in vec2 v;
#endif
#ifdef LINSPLIT
layout(location = 0) noperspective in float a;
layout(location = 1) noperspective in float b;
#endif
void main()
{
#ifdef READCULL
   // Red only if the second cull distance arrives non-negative.
   color = gl_CullDistance[1] >= 0.0 ? vec4(1.0, 0.0, 0.0, 1.0) : vec4(0.0, 1.0, 0.0, 1.0);
#elif defined(LINVEC2)
   // Red only if both components of the vec2 arrive.
   color = v.x > 0.5 && v.y > 1.5 ? vec4(1.0, 0.0, 0.0, 1.0) : vec4(0.0, 0.0, 1.0, 1.0);
#elif defined(LINSPLIT)
   // Red only if both linear floats arrive.
   color = a > 0.5 && b > 1.5 ? vec4(1.0, 0.0, 0.0, 1.0) : vec4(0.0, 0.0, 1.0, 1.0);
#else
   color = vec4(1.0, 0.0, 0.0, 1.0);
#endif
}
