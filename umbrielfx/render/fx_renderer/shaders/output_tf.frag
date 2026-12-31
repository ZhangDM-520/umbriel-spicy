#define TF_SRGB 1
#define TF_PQ 2
#define TF_EXT_LINEAR 4
#define TF_GAMMA22 8
#define TF_BT1886 16

vec3 linear_color_to_pq(vec3 color) {
  const float c1 = 0.8359375;
  const float c2 = 18.8515625;
  const float c3 = 18.6875;
  const float m = 78.84375;
  const float n = 0.1593017578125;
  vec3 pow_n = pow(clamp(color, vec3(0.0), vec3(1.0)), vec3(n));
  return pow((vec3(c1) + c2 * pow_n) / (vec3(1.0) + c3 * pow_n), vec3(m));
}

vec3 linear_color_to_bt1886(vec3 color) {
  const float lmin = 0.01;
  const float lmax = 100.0;
  float lb = pow(lmin, 1.0 / 2.4);
  float lw = pow(lmax, 1.0 / 2.4);
  float a = pow(lw - lb, 2.4);
  float b = lb / (lw - lb);
  vec3 l = color * (lmax - lmin) + vec3(lmin);
  return pow(l / a, vec3(1.0 / 2.4)) - vec3(b);
}

vec3 apply_output_transform(vec3 rgb, mat3 matrix, int inverse_eotf) {
  rgb = matrix * rgb;
  if (inverse_eotf != TF_EXT_LINEAR) {
    rgb = max(rgb, vec3(0.0));
  }
  if (inverse_eotf == TF_SRGB) {
    rgb = linear_color_to_srgb(rgb);
  } else if (inverse_eotf == TF_PQ) {
    rgb = linear_color_to_pq(rgb);
  } else if (inverse_eotf == TF_GAMMA22) {
    rgb = pow(max(rgb, vec3(0.0)), vec3(1.0 / 2.2));
  } else if (inverse_eotf == TF_BT1886) {
    rgb = linear_color_to_bt1886(rgb);
  }
  return rgb;
}
