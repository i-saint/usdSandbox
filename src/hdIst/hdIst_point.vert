#version 450
layout(set = 0, binding = 0, std140) uniform Camera { mat4 modelViewProjection; } camera;
layout(location = 0) in vec3 position;
void main() {
    gl_Position = camera.modelViewProjection * vec4(position, 1.0);
    gl_PointSize = 2.0;
}
