#version 440
layout(location=0) in vec4 vertex;
layout(location=1) in vec2 textureCoord;
layout(location=0) out vec2 texCoord;
layout(std140,binding=0) uniform Uniforms { mat4 matrix; float opacity; int space; int gray; int warning; } u;
void main() {
    texCoord = textureCoord;
    gl_Position = u.matrix * vertex;
}
