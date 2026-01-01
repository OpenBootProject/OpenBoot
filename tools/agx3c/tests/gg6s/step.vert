#version 450
/* GG6S: a per-vertex attribute of slot 0 and a per-instance attribute of slot 1 (step rate 2), and the instance id */
layout(location = 0) in vec4 p;
layout(location = 1) in vec4 q;
layout(location = 0) out vec4 o;
void main()
{
   gl_Position = p;
   o = q + vec4(0.0, 0.0, 0.0, float(gl_InstanceIndex));
}
