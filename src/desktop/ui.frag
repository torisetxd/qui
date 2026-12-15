#version 450

layout(set = 0, binding = 0) uniform sampler2D atlas;

layout(push_constant) uniform FrameConstants {
  vec2 framebuffer_size;
  float corner_radius;
  float padding;
} frame;

layout(location = 0) in vec2 in_uv;
layout(location = 1) flat in vec4 in_color;
layout(location = 2) flat in uint in_flags;
layout(location = 3) flat in vec2 in_size;
layout(location = 4) in vec2 in_local_pos;
layout(location = 5) flat in vec2 in_params;

layout(location = 0) out vec4 out_color;

vec3 srgb_to_linear(vec3 color) {
  bvec3 low = lessThanEqual(color, vec3(0.04045));
  vec3 linear_low = color / 12.92;
  vec3 linear_high = pow((color + 0.055) / 1.055, vec3(2.4));
  return mix(linear_high, linear_low, vec3(low));
}

// The toplevel has no shape of its own on Wayland, so the window clips itself:
// every fragment outside the rounded window rectangle is dropped and the
// compositor sees the desktop through the transparent corners.
float window_corner_alpha() {
  const float radius = frame.corner_radius;
  if (radius <= 0.0)
    return 1.0;
  const vec2 half_size = frame.framebuffer_size * 0.5;
  const vec2 centered = abs(gl_FragCoord.xy - half_size);
  const float r = min(radius, min(half_size.x, half_size.y));
  const vec2 q = centered - half_size + vec2(r);
  const float dist = length(max(q, vec2(0.0))) + min(max(q.x, q.y), 0.0) - r;
  return smoothstep(0.5, -0.5, dist);
}

vec4 shade_fragment() {
  const uint solid_flag = 1u;
  const uint color_glyph_flag = 4u;
  const uint rounded_flag = 8u;

  if ((in_flags & solid_flag) != 0u) {
    if ((in_flags & rounded_flag) != 0u) {
      const float radius = in_params.x;
      const float stroke = in_params.y;
      const vec2 half_size = in_size * 0.5;
      const vec2 centered = abs(in_local_pos - half_size);
      const float r = min(radius, min(half_size.x, half_size.y));
      const vec2 q = centered - half_size + vec2(r);
      const float dist = length(max(q, vec2(0.0))) + min(max(q.x, q.y), 0.0) - r;

      float alpha_factor = 1.0;
      if (stroke > 0.0) {
        const float stroke_dist = abs(dist + stroke * 0.5) - stroke * 0.5;
        alpha_factor = smoothstep(0.5, -0.5, stroke_dist);
      } else {
        alpha_factor = smoothstep(0.5, -0.5, dist);
      }

      if (alpha_factor <= 0.0) {
        discard;
      }
      const float a = in_color.a * alpha_factor;
      return vec4(in_color.rgb * a, a);
    }

    return vec4(in_color.rgb * in_color.a, in_color.a);
  }

  if ((in_flags & color_glyph_flag) != 0u) {
    const vec4 sampled = texture(atlas, in_uv);
    const float alpha = sampled.a * in_color.a;
    const vec3 straight_rgb =
        sampled.a > 0.0 ? sampled.rgb / sampled.a : vec3(0.0);
    return vec4(srgb_to_linear(straight_rgb) * alpha, alpha);
  }

  // FreeType has already rasterized monochrome glyphs for the pixel grid.
  // Address the atlas from the glyph's local pixel coordinate instead of a
  // floating-point interpolated UV. This guarantees a one-to-one texel map and
  // cannot cross into a neighbor or padding because of interpolation error.
  const ivec2 atlas_size = textureSize(atlas, 0);
  const ivec2 atlas_origin = ivec2(round(in_params * vec2(atlas_size)));
  const ivec2 glyph_size = max(ivec2(round(in_size)), ivec2(1));
  const ivec2 local_texel =
      clamp(ivec2(floor(in_local_pos)), ivec2(0), glyph_size - ivec2(1));
  const ivec2 texel =
      clamp(atlas_origin + local_texel, ivec2(0), atlas_size - ivec2(1));
  const vec4 sampled = texelFetch(atlas, texel, 0);
  const float alpha = in_color.a * sampled.a;
  return vec4(in_color.rgb * alpha, alpha);
}

void main() {
  const vec4 color = shade_fragment();
  const float window_alpha = window_corner_alpha();
  if (window_alpha <= 0.0)
    discard;
  out_color = color * window_alpha;
}
