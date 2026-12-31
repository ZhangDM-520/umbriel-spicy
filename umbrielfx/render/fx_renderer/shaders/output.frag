#version 450
#extension GL_GOOGLE_include_directive : require

layout(location = 0) in vec2 v_texcoord;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 1, std140) uniform FragUBO {
  mat4 color_matrix;
  int copy_encoded_sdr;
  int inverse_eotf;
  float lut_dim;
  int has_lut;
  float icc_lut_dim;
  float _pad0;
  float _pad1;
  float _pad2;
};

layout(set = 0, binding = 2) uniform sampler2D tex;
layout(set = 0, binding = 3) uniform sampler2D lut;
layout(set = 0, binding = 4) uniform sampler2D icc_lut;

#include "icc_lut.frag"

float linear_channel_to_srgb(float x) { return max(min(x * 12.92, 0.04045), 1.055 * pow(x, 1.0 / 2.4) - 0.055); }

vec3 linear_color_to_srgb(vec3 color) {
  return vec3(linear_channel_to_srgb(color.r), linear_channel_to_srgb(color.g), linear_channel_to_srgb(color.b));
}

#include "output_tf.frag"

float unpack_lut(vec2 encoded) {
  vec2 bytes = floor(encoded * 255.0 + 0.5);
  return (bytes.x * 256.0 + bytes.y) / 65535.0;
}

float sample_lut(float value, float row) {
  float position = clamp(value, 0.0, 1.0) * (lut_dim - 1.0);
  float lower = floor(position);
  float upper = min(lower + 1.0, lut_dim - 1.0);
  float y = (row + 0.5) / 3.0;
  float a = unpack_lut(texture(lut, vec2((lower + 0.5) / lut_dim, y)).ra);
  float b = unpack_lut(texture(lut, vec2((upper + 0.5) / lut_dim, y)).ra);
  return mix(a, b, position - lower);
}

void main() {
  vec4 color = texture(tex, v_texcoord);

  // Unconverting would zero RGB where alpha is zero, but a direct frame keeps it.
  if (copy_encoded_sdr != 0) {
    out_color = color;
    return;
  }

  float alpha = color.a;
  vec3 rgb = alpha == 0.0 ? vec3(0.0) : color.rgb / alpha;

  if (icc_lut_dim > 0.0) {
    rgb = mat3(color_matrix) * rgb;
    rgb = sample_icc_lut(icc_lut, icc_lut_dim, linear_color_to_srgb(max(rgb, vec3(0.0))));
  } else {
    rgb = apply_output_transform(rgb, mat3(color_matrix), inverse_eotf);
  }
  if (has_lut != 0) {
    rgb = max(rgb, vec3(0.0));
    rgb = vec3(sample_lut(rgb.r, 0.0), sample_lut(rgb.g, 1.0), sample_lut(rgb.b, 2.0));
  }

  out_color = vec4(rgb * alpha, alpha);
}
