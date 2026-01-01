#version 450
/* GG6F: a vertex shader run as a compute kernel (AGX3C_STAGE_VS_CS): attributes, vertex / instance ids, two record cells */
layout(location = 0) in vec4 pos;
layout(location = 1) in vec4 col;
layout(location = 0) out vec4 ocol;
void main()
{
   gl_Position = pos * 2.0 + vec4(float(gl_VertexIndex), float(gl_InstanceIndex), 0.0, 1.0);
   ocol = col.bgra;
}
