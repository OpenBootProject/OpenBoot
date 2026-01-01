#version 450
/* GG6S: one attribute of an integer format (raw 32-bit values), copied into record cell 1 */
layout(location = 0) in uvec4 a;
layout(location = 0) out uvec4 o;
void main()
{
   gl_Position = vec4(0.0);
   o = a;
}
