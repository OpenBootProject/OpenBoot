#version 450
/* GG6S: stream output of a VS: position and a colour derived from the vertex id */
layout(location = 0) in vec4 p;
layout(location = 1) out vec4 c;
void main()
{
   gl_Position = p;
   c = vec4(float(gl_VertexIndex), p.x + 100.0, 7.0, float(gl_InstanceIndex));
}
