#include <metal_stdlib>
using namespace metal;

// ============================================================================
// TraVerse map-fog-engine — 2-Pass GPU Fog of War Metal Shaders (ADR-002 §2.2)
//
// Pass 1 (Dirty-Flag Only):
//   Renders CPU-culled explored H3 cells and simplified corridor capsules
//   (40-60 m) in camera-anchor-relative Mercator space into a half-resolution
//   MTLPixelFormat.r8Unorm cutout texture (clear = 1.0 unexplored, 0.0 = revealed)
//   using MTLBlendOperation.min so overlapping corridors blend cleanly without seams.
//
// Pass 2 (Single Fullscreen Pass, above roads & 3D fill-extrusion buildings):
//   Draws a single fullscreen triangle (vertex_id 0..2, zero VBO) compositing
//   atmospheric Fog of War (alpha 0.70..0.85) modulated by the half-res R8 mask.
//   Shimmer is strictly disabled when isRecordingActive == true (static fog).
// ============================================================================

struct FogPass1Uniforms {
    float4x4 anchoredMvp;   // projectionMatrix * Translate(anchorX, anchorY, 0) computed in double on CPU
    float edgeSoftness;     // [0.0, 1.0] soft radial falloff width ratio
    float padding0;
    float padding1;
    float padding2;
};

struct FogCellInstance {
    float relX;
    float relY;
    float radiusMerc;
};

struct FogCapsuleInstance {
    float ax;
    float ay;
    float bx;
    float by;
    float radiusMerc;
};

struct FogPass1Out {
    float4 position [[position]];
    float2 localCoord;      // Cell: [-1, 1]^2; Capsule: local space along segment
    float halfLength;       // 0 for cells, half segment length / radius for capsules
    float edgeSoftness;
};

// Quad corner offsets for instanced 2-triangle (6-vertex) billboards.
constant float2 kQuadCorners[6] = {
    float2(-1.0, -1.0),
    float2( 1.0, -1.0),
    float2(-1.0,  1.0),
    float2(-1.0,  1.0),
    float2( 1.0, -1.0),
    float2( 1.0,  1.0)
};

vertex FogPass1Out fog_pass1_cell_vertex(
    uint vertexId [[vertex_id]],
    uint instanceId [[instance_id]],
    constant FogCellInstance* cells [[buffer(0)]],
    constant FogPass1Uniforms& uniforms [[buffer(1)]]
) {
    FogCellInstance cell = cells[instanceId];
    float2 corner = kQuadCorners[vertexId % 6u];
    float2 worldPos = float2(cell.relX, cell.relY) + corner * cell.radiusMerc;

    FogPass1Out out;
    out.position = uniforms.anchoredMvp * float4(worldPos, 0.0, 1.0);
    out.localCoord = corner;
    out.halfLength = 0.0;
    out.edgeSoftness = clamp(uniforms.edgeSoftness, 0.02, 0.95);
    return out;
}

vertex FogPass1Out fog_pass1_capsule_vertex(
    uint vertexId [[vertex_id]],
    uint instanceId [[instance_id]],
    constant FogCapsuleInstance* capsules [[buffer(0)]],
    constant FogPass1Uniforms& uniforms [[buffer(1)]]
) {
    FogCapsuleInstance cap = capsules[instanceId];
    float2 a = float2(cap.ax, cap.ay);
    float2 b = float2(cap.bx, cap.by);
    float2 mid = 0.5 * (a + b);
    float2 delta = b - a;
    float segLen = length(delta);
    float2 dir = (segLen > 1e-7) ? (delta / segLen) : float2(1.0, 0.0);
    float2 perp = float2(-dir.y, dir.x);

    float r = max(cap.radiusMerc, 1e-7);
    float halfLen = 0.5 * segLen;
    float2 corner = kQuadCorners[vertexId % 6u];

    float along = corner.x * (halfLen + r);
    float across = corner.y * r;
    float2 worldPos = mid + dir * along + perp * across;

    FogPass1Out out;
    out.position = uniforms.anchoredMvp * float4(worldPos, 0.0, 1.0);
    out.localCoord = float2(along / r, across / r);
    out.halfLength = halfLen / r;
    out.edgeSoftness = clamp(uniforms.edgeSoftness, 0.02, 0.95);
    return out;
}

// Outputs remaining fog opacity in R channel (0.0 = fully revealed, 1.0 = full fog).
// Pipeline MUST use MTLBlendOperation.min so overlapping cutouts smoothly union.
fragment float fog_pass1_cutout_fragment(FogPass1Out in [[stage_in]]) {
    float clampedX = clamp(in.localCoord.x, -in.halfLength, in.halfLength);
    float2 diff = float2(in.localCoord.x - clampedX, in.localCoord.y);
    float dist = length(diff);

    float innerEdge = max(0.0, 1.0 - in.edgeSoftness);
    float fogOpacity = smoothstep(innerEdge, 1.0, dist);
    return saturate(fogOpacity);
}

// ----------------------------------------------------------------------------
// Pass 2: Fullscreen Atmospheric Fog of War Composite
// ----------------------------------------------------------------------------

struct FogPass2Uniforms {
    float4 fogTintRgba;     // Token-sourced map/fog RGBA (RGB tint + base alpha)
    float opacity;          // Clamped [0.70, 0.85] per ADR-002 §2.2
    float shimmerTime;      // Frozen at 0.0 whenever shimmerEnabled == false / recording active
    float shimmerAmplitude; // 0.0 when static fog; subtle <= 0.03 during interactive browse
    float padding;
};

struct FogPass2Out {
    float4 position [[position]];
    float2 uv;
};

vertex FogPass2Out fog_pass2_fullscreen_vertex(uint vertexId [[vertex_id]]) {
    // Fullscreen triangle covering NDC [-1, 1]^2 with zero VBO overhead.
    float2 pos = float2(
        (vertexId == 1u) ? 3.0 : -1.0,
        (vertexId == 2u) ? 3.0 : -1.0
    );
    FogPass2Out out;
    out.position = float4(pos, 0.0, 1.0);
    out.uv = float2(0.5 * (pos.x + 1.0), 0.5 * (1.0 - pos.y));
    return out;
}

fragment float4 fog_pass2_composite_fragment(
    FogPass2Out in [[stage_in]],
    texture2d<float, access::sample> r8VisibilityMask [[texture(0)]],
    sampler linearSampler [[sampler(0)]],
    constant FogPass2Uniforms& uniforms [[buffer(0)]]
) {
    float maskValue = r8VisibilityMask.sample(linearSampler, in.uv).r;
    float baseAlpha = clamp(uniforms.opacity, 0.70, 0.85);

    // Subtle atmospheric shimmer strictly gated off during recording (shimmerAmplitude == 0.0).
    float shimmerWave = sin(in.uv.x * 14.0 + uniforms.shimmerTime) *
                        cos(in.uv.y * 11.0 - uniforms.shimmerTime * 0.7);
    float shimmerOffset = uniforms.shimmerAmplitude * shimmerWave * maskValue;

    float finalAlpha = clamp(baseAlpha * maskValue + shimmerOffset, 0.0, 0.90);
    return float4(uniforms.fogTintRgba.rgb, finalAlpha);
}
