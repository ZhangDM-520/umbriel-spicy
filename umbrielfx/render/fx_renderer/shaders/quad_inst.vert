#version 450

struct QuadInstance {
  mat4 proj;
  vec4 color;
};

layout(std430, set = 0, binding = 0) readonly buffer QuadInstances { QuadInstance instances[]; };

layout(location = 0) out vec4 v_color;

const vec2 VERTICES[4] = vec2[4](vec2(1.0, 0.0), vec2(0.0, 0.0), vec2(1.0, 1.0), vec2(0.0, 1.0));

void main() {
  QuadInstance inst = instances[gl_InstanceIndex];
  vec2 pos = VERTICES[gl_VertexIndex];
  gl_Position = inst.proj * vec4(pos, 0.0, 1.0);
  v_color = inst.color;
}
