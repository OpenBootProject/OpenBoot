#version 450
/* GG6S: one attribute of any float-converting format, copied into record cell 1 (the fetch check of VS_CS) */
layout(location = 0) in vec4 a;
layout(location = 0) out vec4 o;
void main()
{
   gl_Position = vec4(0.0);
   o = a;
}
