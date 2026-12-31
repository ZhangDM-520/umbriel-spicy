#version 450
#extension GL_GOOGLE_include_directive : require

#define SOURCE_TEXTURE_RGBA 1
#define SOURCE_TEXTURE_RGBX 2
#define SOURCE_TEXTURE_EXTERNAL 3

#ifndef SOURCE
#define SOURCE SOURCE_TEXTURE_RGBA
#endif
#if !defined(EFFECTS) && defined(HAS_EFFECTS)
#define EFFECTS HAS_EFFECTS
#endif
#ifndef EFFECTS
#define EFFECTS 0
#endif
#ifndef SAMPLE_CLAMP
#define SAMPLE_CLAMP 0
#endif

layout(location = 0) in vec2 v_texcoord;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 1, std140) uniform FragUBO {
  mat4 primaries_matrix;
  vec4 sample_bounds;
  vec2 source_luminances;
  vec2 size;
  vec2 position;
  vec2 clip_size;
  vec2 clip_position;
  float alpha;
  int source_tf;
  float source_tf_power;
  float lum_multiplier;
  int target_tf;
  int map_hdr_to_sdr;
  float source_lut_dim;
  float discard_transparent;
  int clip_inside;
  int umbriel_corner_shape;
  float radius_top_left;
  float radius_top_right;
  float radius_bottom_left;
  float radius_bottom_right;
  float clip_radius_top_left;
  float clip_radius_top_right;
  float clip_radius_bottom_left;
  float clip_radius_bottom_right;
  mat4 region_mask_matrix;
  int has_region_mask;
  int _pad0;
  int _pad1;
  int _pad2;
  mat4 output_matrix;
  int output_inverse_eotf;
  int apply_output_xform;
  int _pad3;
  int _pad4;
};

layout(set = 0, binding = 2) uniform sampler2D tex;
layout(set = 0, binding = 3) uniform sampler2D source_lut;
layout(set = 0, binding = 4) uniform sampler2D region_mask;

#include "icc_lut.frag"

#if EFFECTS
#include "corner_shape.glsl"
#include "corner_alpha.frag"
#endif

#define TRANSFER_FUNCTION_PASSTHROUGH 0
#define TRANSFER_FUNCTION_SRGB 1
#define TRANSFER_FUNCTION_ST2084_PQ 2
#define TRANSFER_FUNCTION_EXT_LINEAR 4
#define TRANSFER_FUNCTION_GAMMA22 8
#define TRANSFER_FUNCTION_BT1886 16
#define TRANSFER_FUNCTION_POWER 32
#define TRANSFER_FUNCTION_LUT 64
#define TRANSFER_FUNCTION_ICC_LUT 128

#if SAMPLE_CLAMP
#define SAMPLE_AT(uv) clamp((uv), sample_bounds.xy, sample_bounds.zw)
#else
#define SAMPLE_AT(uv) (uv)
#endif

vec4 sample_texel(vec2 uv) {
#if SOURCE == SOURCE_TEXTURE_RGBA || SOURCE == SOURCE_TEXTURE_EXTERNAL
  return texture(tex, SAMPLE_AT(uv));
#elif SOURCE == SOURCE_TEXTURE_RGBX
  return vec4(texture(tex, SAMPLE_AT(uv)).rgb, 1.0);
#endif
}

float srgb_channel_to_linear(float x) { return x > 0.04045 ? pow((x + 0.055) / 1.055, 2.4) : x / 12.92; }

vec3 srgb_color_to_linear(vec3 color) {
  return vec3(srgb_channel_to_linear(color.r), srgb_channel_to_linear(color.g), srgb_channel_to_linear(color.b));
}

vec3 pq_color_to_linear(vec3 color) {
  float inv_m1 = 1.0 / 0.1593017578125;
  float inv_m2 = 1.0 / 78.84375;
  float c1 = 0.8359375;
  float c2 = 18.8515625;
  float c3 = 18.6875;
  vec3 power = pow(color, vec3(inv_m2));
  vec3 num = max(power - c1, 0.0);
  vec3 denom = c2 - c3 * power;
  return pow(num / denom, vec3(inv_m1));
}

vec3 bt1886_color_to_linear(vec3 color) {
  float l_min = source_luminances.x;
  float l_max = source_luminances.y;
  float lb = pow(l_min, 1.0 / 2.4);
  float lw = pow(l_max, 1.0 / 2.4);
  float a = pow(lw - lb, 2.4);
  float b = lb / (lw - lb);
  vec3 luminance = a * pow(color + vec3(b), vec3(2.4));
  return (luminance - l_min) / (l_max - l_min);
}

float linear_channel_to_srgb(float x) { return x > 0.0031308 ? 1.055 * pow(x, 1.0 / 2.4) - 0.055 : 12.92 * x; }

vec3 linear_color_to_srgb(vec3 color) {
  return vec3(linear_channel_to_srgb(color.r), linear_channel_to_srgb(color.g), linear_channel_to_srgb(color.b));
}

float unpack_source_lut(vec2 encoded) {
  vec2 bytes = floor(encoded * 255.0 + 0.5);
  return (bytes.x * 256.0 + bytes.y) / 65535.0;
}

// 3x1D decode for a transfer curve with no analytic form. Each channel owns a
// row; the table is sampled with the same 16-bit packing the output LUT uses.
float sample_source_lut(float value, float row) {
  float position = clamp(value, 0.0, 1.0) * (source_lut_dim - 1.0);
  float lower = floor(position);
  float upper = min(lower + 1.0, source_lut_dim - 1.0);
  float y = (row + 0.5) / 3.0;
  float a = unpack_source_lut(texture(source_lut, vec2((lower + 0.5) / source_lut_dim, y)).ra);
  float b = unpack_source_lut(texture(source_lut, vec2((upper + 0.5) / source_lut_dim, y)).ra);
  return mix(a, b, position - lower);
}

vec3 linear_color_to_gamma22(vec3 color) { return pow(max(color, vec3(0.0)), vec3(1.0 / 2.2)); }

#include "output_tf.frag"

vec3 hdr_to_sdr(vec3 color) {
  // Retain shadows and midtones, then roll highlights toward SDR peak with a
  // continuous Reinhard shoulder. Scaling the triplet retains channel ratios
  // instead of turning distinct bright colors into independently clipped ones.
  const float knee = 0.8;
  float peak = max(max(color.r, color.g), color.b);
  if (peak <= knee) {
    return color;
  }
  float excess = peak - knee;
  float mapped_peak = knee + excess / (1.0 + excess / (1.0 - knee));
  return color * (mapped_peak / peak);
}

vec4 convert_color(vec4 color) {
  if (source_tf == TRANSFER_FUNCTION_PASSTHROUGH) {
    return color;
  }

  float color_alpha = color.a;
  vec3 rgb = color_alpha == 0.0 ? vec3(0.0) : color.rgb / color_alpha;
  // Extended-linear negative channels carry colors outside the source gamut.
  // Preserve them through the primary conversion and linear blend buffer.
  if (source_tf != TRANSFER_FUNCTION_EXT_LINEAR) {
    rgb = max(rgb, vec3(0.0));
  }

  if (source_tf == TRANSFER_FUNCTION_ICC_LUT) {
    // The inverse atlas packs extended linear sRGB in [-1, 2].
    rgb = sample_icc_lut(source_lut, source_lut_dim, rgb) * 3.0 - 1.0;
  } else if (source_tf == TRANSFER_FUNCTION_LUT) {
    rgb = vec3(sample_source_lut(rgb.r, 0.0), sample_source_lut(rgb.g, 1.0), sample_source_lut(rgb.b, 2.0));
  } else if (source_tf == TRANSFER_FUNCTION_SRGB) {
    rgb = srgb_color_to_linear(rgb);
  } else if (source_tf == TRANSFER_FUNCTION_ST2084_PQ) {
    rgb = pq_color_to_linear(rgb);
  } else if (source_tf == TRANSFER_FUNCTION_GAMMA22) {
    rgb = pow(rgb, vec3(2.2));
  } else if (source_tf == TRANSFER_FUNCTION_POWER) {
    rgb = pow(rgb, vec3(source_tf_power));
  } else if (source_tf == TRANSFER_FUNCTION_BT1886) {
    rgb = bt1886_color_to_linear(rgb);
  }

  rgb *= lum_multiplier;
  rgb = mat3(primaries_matrix) * rgb;
  if (map_hdr_to_sdr != 0) {
    rgb = hdr_to_sdr(rgb);
  }
  if (target_tf == TRANSFER_FUNCTION_SRGB) {
    rgb = linear_color_to_srgb(max(rgb, vec3(0.0)));
  } else if (target_tf == TRANSFER_FUNCTION_GAMMA22) {
    rgb = linear_color_to_gamma22(rgb);
  }

  return vec4(rgb * color_alpha, color_alpha);
}

void main() {
  vec4 color = convert_color(sample_texel(v_texcoord));
#if EFFECTS
  float quad_corner_alpha =
      corner_alpha(size, position, false, radius_top_left, radius_top_right, radius_bottom_left, radius_bottom_right);

  // Clipping
  float clip_corner_alpha = corner_alpha(
      clip_size, clip_position, clip_inside == 0, clip_radius_top_left, clip_radius_top_right, clip_radius_bottom_left,
      clip_radius_bottom_right
  );

  out_color = color * alpha * quad_corner_alpha * clip_corner_alpha;
#else
  out_color = color * alpha;
#endif

  if (has_region_mask != 0) {
    vec2 mask_uv = (vec3(gl_FragCoord.xy, 1.0) * mat3(region_mask_matrix)).xy;
    out_color *= texture(region_mask, mask_uv).a;
  }
  if (apply_output_xform != 0) {
    float out_alpha = out_color.a;
    vec3 out_rgb = out_alpha == 0.0 ? vec3(0.0) : out_color.rgb / out_alpha;
    out_color = vec4(apply_output_transform(out_rgb, mat3(output_matrix), output_inverse_eotf) * out_alpha, out_alpha);
  }
  if (out_color.a < discard_transparent) {
    discard;
  }
}
