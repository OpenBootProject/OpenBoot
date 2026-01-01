#version 450
// Metal fs_vary `return in.col;` (code/e903c53751da5bb3)
layout(location = 0) in vec4 col;
layout(location = 0) out vec4 c;
void main() { c = col; }
