#version 450

layout(location = 0) in vec2 in_position;
layout(location = 1) in vec2 in_size;
layout(location = 2) in vec2 in_uv_min;
layout(location = 3) in vec2 in_uv_max;
layout(location = 4) in uint in_color;
layout(location = 5) in uint in_flags;

layout(push_constant) uniform FrameConstants {
  vec2 framebuffer_size;
  float corner_radius;
  float padding;
} frame;

layout(location = 0) out vec2 out_uv;
layout(location = 1) flat out vec4 out_color;
layout(location = 2) flat out uint out_flags;
layout(location = 3) flat out vec2 out_size;
layout(location = 4) out vec2 out_local_pos;
layout(location = 5) flat out vec2 out_params;

vec3 srgb_to_linear(vec3 color) {
  bvec3 low = lessThanEqual(color, vec3(0.04045));
  vec3 linear_low = color / 12.92;
  vec3 linear_high = pow((color + 0.055) / 1.055, vec3(2.4));
  return mix(linear_high, linear_low, vec3(low));
}

void main() {
  const vec2 corners[6] = vec2[](
      vec2(0.0, 0.0), vec2(1.0, 0.0), vec2(0.0, 1.0),
      vec2(0.0, 1.0), vec2(1.0, 0.0), vec2(1.0, 1.0));
  const vec2 corner = corners[gl_VertexIndex];

  vec2 pos = in_position;
  vec2 size = in_size;
  vec2 local_pos = corner * in_size;

  // For SDF rounded elements, expand vertex quad by 1.0px so subpixel AA fringes aren't clipped
  if ((in_flags & 8u) != 0u) {
    const float pad = 1.0;
    pos -= vec2(pad);
    size += vec2(pad * 2.0);
    local_pos = corner * size - vec2(pad);
  }

  const vec2 pixel = pos + corner * size;
  const vec2 ndc = vec2(
      pixel.x / frame.framebuffer_size.x * 2.0 - 1.0,
      pixel.y / frame.framebuffer_size.y * 2.0 - 1.0);

  gl_Position = vec4(ndc, 0.0, 1.0);
  out_uv = mix(in_uv_min, in_uv_max, corner);
  const vec4 color = unpackUnorm4x8(in_color);
  out_color = vec4(srgb_to_linear(color.rgb), color.a);
  out_flags = in_flags;
  out_size = in_size;
  out_local_pos = local_pos;
  out_params = in_uv_min;
}

