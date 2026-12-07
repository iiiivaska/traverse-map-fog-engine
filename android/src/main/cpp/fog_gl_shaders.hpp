#ifndef TV_FOG_GL_SHADERS_HPP
#define TV_FOG_GL_SHADERS_HPP

namespace traverse::fog::gl {

// Explicit `precision highp float;` guards against Mali mediump precision issues (#4951).
inline constexpr const char* kPass1CellVertexShader = R"GLSL(#version 300 es
precision highp float;
layout(location = 0) in vec2 a_corner;
layout(location = 1) in vec3 a_cell_xyr;
uniform mat4 u_anchored_mvp;
out vec2 v_local;
out float v_half_len;
void main() {
    vec2 world_pos = a_cell_xyr.xy + a_corner * a_cell_xyr.z;
    gl_Position = u_anchored_mvp * vec4(world_pos, 0.0, 1.0);
    v_local = a_corner;
    v_half_len = 0.0;
}
)GLSL";

inline constexpr const char* kPass1CapsuleVertexShader = R"GLSL(#version 300 es
precision highp float;
layout(location = 0) in vec2 a_corner;
layout(location = 1) in vec4 a_cap_ab;
layout(location = 2) in float a_cap_r;
uniform mat4 u_anchored_mvp;
out vec2 v_local;
out float v_half_len;
void main() {
    vec2 a = a_cap_ab.xy;
    vec2 b = a_cap_ab.zw;
    vec2 mid = 0.5 * (a + b);
    vec2 delta = b - a;
    float seg_len = length(delta);
    vec2 dir = (seg_len > 1e-7) ? (delta / seg_len) : vec2(1.0, 0.0);
    vec2 perp = vec2(-dir.y, dir.x);
    float r = max(a_cap_r, 1e-7);
    float half_len = 0.5 * seg_len;
    float along = a_corner.x * (half_len + r);
    float across = a_corner.y * r;
    vec2 world_pos = mid + dir * along + perp * across;
    gl_Position = u_anchored_mvp * vec4(world_pos, 0.0, 1.0);
    v_local = vec2(along / r, across / r);
    v_half_len = half_len / r;
}
)GLSL";

inline constexpr const char* kPass1CutoutFragmentShader = R"GLSL(#version 300 es
precision highp float;
uniform float u_edge_softness;
in vec2 v_local;
in float v_half_len;
out float o_fog_opacity;
void main() {
    float cx = clamp(v_local.x, -v_half_len, v_half_len);
    float d = length(vec2(v_local.x - cx, v_local.y));
    float inner = max(0.0, 1.0 - clamp(u_edge_softness, 0.02, 0.95));
    o_fog_opacity = clamp(smoothstep(inner, 1.0, d), 0.0, 1.0);
}
)GLSL";

inline constexpr const char* kPass2FullscreenVertexShader = R"GLSL(#version 300 es
precision highp float;
out vec2 v_uv;
void main() {
    vec2 pos = vec2((gl_VertexID == 1) ? 3.0 : -1.0, (gl_VertexID == 2) ? 3.0 : -1.0);
    gl_Position = vec4(pos, 0.0, 1.0);
    v_uv = 0.5 * (pos + vec2(1.0));
}
)GLSL";

inline constexpr const char* kPass2CompositeFragmentShader = R"GLSL(#version 300 es
precision highp float;
uniform sampler2D u_r8_mask;
uniform vec4 u_fog_tint_rgba;
uniform float u_opacity;
uniform float u_shimmer_time;
uniform float u_shimmer_amplitude;
in vec2 v_uv;
out vec4 o_color;
void main() {
    float mask = texture(u_r8_mask, v_uv).r;
    float base_alpha = clamp(u_opacity, 0.70, 0.85);
    float wave = sin(v_uv.x * 14.0 + u_shimmer_time) * cos(v_uv.y * 11.0 - u_shimmer_time * 0.7);
    float alpha = clamp(base_alpha * mask + u_shimmer_amplitude * wave * mask, 0.0, 0.90);
    o_color = vec4(u_fog_tint_rgba.rgb, alpha);
}
)GLSL";

} // namespace traverse::fog::gl

#endif // TV_FOG_GL_SHADERS_HPP
