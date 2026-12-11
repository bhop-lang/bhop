#include <metal_stdlib>
using namespace metal;

struct VertexIn {
    packed_float3 pos;
    packed_float3 normal;
    packed_float2 uv;
    packed_float3 color;
};

struct DrawUniforms {
    float4x4 mvp;
    float4x4 model;
    float4x4 light_vp;           // directional light view-projection for shadow mapping
    float4 albedo_metallic;      // rgb = albedo, w = metallic
    float4 emissive_roughness;   // rgb = emissive, w = roughness
    float4 cam_pos_shading;      // xyz = cam_pos, w = shading (0=Unlit, 1=Phong, 2=PBR)
    float4 ambient_color;        // rgb = ambient * intensity, w = light_count
    float4 light_pos_type[4];    // xyz = dir (type=0) or pos (type=1), w = type
    float4 light_color_int[4];   // rgb = color, w = intensity
    float4 anim_params;          // x = time_s, y = material enables instance deformation
};

#ifdef GFX3D_INSTANCE_DEFORMATION
static void gfx3d_deform_instance(thread float3 &lp, thread float3 &ln, float2 uv, float time_s, uint iid);
#endif

struct ShadowOut {
    float4 clip_pos [[position]];
};

struct VertexOut {
    float4 clip_pos [[position]];
    float3 world_pos;
    float3 world_normal;
    float2 uv;
    float3 vcolor;
    float4 light_clip_pos;
};

// ---- Shadow depth-only vertex shaders -------------------------------------

vertex ShadowOut shadow_vertex(
    const device VertexIn *verts [[buffer(0)]],
    constant DrawUniforms &u [[buffer(1)]],
    uint vid [[vertex_id]]
) {
    VertexIn v = verts[vid];
    ShadowOut out;
    float4 wp = u.model * float4(float3(v.pos), 1.0);
    out.clip_pos = u.light_vp * wp;
    return out;
}

vertex ShadowOut shadow_instanced_vertex(
    const device VertexIn *verts [[buffer(0)]],
    constant DrawUniforms &u [[buffer(1)]],
    const device float4 *inst_pos_scale [[buffer(2)]],
    const device float4 *inst_color [[buffer(3)]],
    uint vid [[vertex_id]],
    uint iid [[instance_id]]
) {
    VertexIn v = verts[vid];
    float4 ps = inst_pos_scale[iid];
    float yaw = inst_color[iid].w;
    float cy = cos(yaw);
    float sy = sin(yaw);
    float3 lp = float3(v.pos);
    float3 ln = float3(v.normal);
#ifdef GFX3D_INSTANCE_DEFORMATION
    if (u.anim_params.y != 0.0) {
        gfx3d_deform_instance(lp, ln, float2(v.uv), u.anim_params.x, iid);
    }
#endif
    lp *= ps.w;
    float3 rp = float3(lp.x * cy + lp.z * sy, lp.y, -lp.x * sy + lp.z * cy);
    float3 wp = rp + ps.xyz;
    ShadowOut out;
    out.clip_pos = u.light_vp * float4(wp, 1.0);
    return out;
}

// ---- Main PBR vertex shaders ----------------------------------------------

vertex VertexOut pbr_vertex(
    const device VertexIn *verts [[buffer(0)]],
    constant DrawUniforms &u [[buffer(1)]],
    uint vid [[vertex_id]]
) {
    VertexIn v = verts[vid];
    VertexOut out;
    float4 wp = u.model * float4(float3(v.pos), 1.0);
    out.clip_pos = u.mvp * float4(float3(v.pos), 1.0);
    out.world_pos = wp.xyz;
    out.world_normal = normalize((u.model * float4(float3(v.normal), 0.0)).xyz);
    out.uv = float2(v.uv);
    out.vcolor = float3(v.color);
    out.light_clip_pos = u.light_vp * wp;
    return out;
}

vertex VertexOut pbr_instanced_vertex(
    const device VertexIn *verts [[buffer(0)]],
    constant DrawUniforms &u [[buffer(1)]],
    const device float4 *inst_pos_scale [[buffer(2)]],
    const device float4 *inst_color [[buffer(3)]],
    uint vid [[vertex_id]],
    uint iid [[instance_id]]
) {
    VertexIn v = verts[vid];
    float4 ps = inst_pos_scale[iid];
    float4 ic = inst_color[iid];
    float yaw = ic.w;
    float cy = cos(yaw);
    float sy = sin(yaw);
    float3 lp = float3(v.pos);
    float3 ln = float3(v.normal);
#ifdef GFX3D_INSTANCE_DEFORMATION
    if (u.anim_params.y != 0.0) {
        gfx3d_deform_instance(lp, ln, float2(v.uv), u.anim_params.x, iid);
    }
#endif
    lp *= ps.w;
    float3 rp = float3(lp.x * cy + lp.z * sy, lp.y, -lp.x * sy + lp.z * cy);
    float3 world_p = rp + ps.xyz;
    float3 rn = float3(ln.x * cy + ln.z * sy, ln.y, -ln.x * sy + ln.z * cy);
    VertexOut out;
    out.clip_pos = u.mvp * float4(world_p, 1.0);
    out.world_pos = world_p;
    out.world_normal = normalize(rn);
    out.uv = float2(v.uv);
    out.vcolor = float3(v.color) * ic.rgb;
    out.light_clip_pos = u.light_vp * float4(world_p, 1.0);
    return out;
}

// ---- 3x3 PCF soft shadow sampling -----------------------------------------

static float sample_shadow_pcf(depth2d<float> shadow_map, float4 light_clip_pos, float ndl) {
    float3 ndc = light_clip_pos.xyz / max(light_clip_pos.w, 1.0e-5);
    float2 uv = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
    float depth = ndc.z;
    if (uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0 || depth < 0.0 || depth > 1.0) {
        return 1.0;
    }
    constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::nearest);
    float bias = max(0.0022 * (1.0 - ndl), 0.0006);
    float2 texel = float2(1.0 / 2048.0, 1.0 / 2048.0);
    float lit = 0.0;
    for (int dy = -1; dy <= 1; dy++) {
        for (int dx = -1; dx <= 1; dx++) {
            float d = shadow_map.sample(s, uv + float2(float(dx), float(dy)) * texel);
            lit += (depth - bias <= d) ? 1.0 : 0.0;
        }
    }
    return lit / 9.0;
}

// ---- Cook-Torrance GGX PBR BRDF -------------------------------------------

static float3 eval_pbr(
    float3 base,
    float metallic,
    float roughness,
    float3 N,
    float3 V,
    float3 L,
    float ndl,
    float3 radiance
) {
    float3 H = normalize(V + L);
    float ndh = max(dot(N, H), 0.0);
    float ndv = max(dot(N, V), 0.001);
    float hdv = max(dot(H, V), 0.0);

    float alpha = roughness * roughness;
    float a2 = alpha * alpha;
    float denom = ndh * ndh * (a2 - 1.0) + 1.0;
    float D = a2 / (3.14159265 * denom * denom + 0.0001);

    float k = (roughness + 1.0) * (roughness + 1.0) * 0.125;
    float G = (ndv / (ndv * (1.0 - k) + k)) * (ndl / (ndl * (1.0 - k) + k));

    float3 F0 = mix(float3(0.04), base, metallic);
    float om = 1.0 - hdv;
    float3 F = F0 + (1.0 - F0) * (om * om * om * om * om);

    float3 spec = F * ((D * G) / (4.0 * ndv * ndl + 0.001));
    float3 kd = (1.0 - F) * (1.0 - metallic);
    float3 diff = kd * base / 3.14159265;
    return (diff + spec) * radiance * ndl;
}

fragment float4 pbr_fragment(
    VertexOut in [[stage_in]],
    constant DrawUniforms &u [[buffer(1)]],
    depth2d<float> shadow_map [[texture(0)]],
    texture2d<float> albedo_tex [[texture(1)]]
) {
    constexpr sampler tex_s(coord::normalized, address::repeat, filter::linear);
    float3 tex_col = albedo_tex.sample(tex_s, in.uv).rgb;
    float3 base = u.albedo_metallic.rgb * in.vcolor * tex_col;
    float metallic = u.albedo_metallic.w;
    float roughness = clamp(u.emissive_roughness.w, 0.05, 1.0);
    float3 emissive = u.emissive_roughness.rgb;
    int shading = int(u.cam_pos_shading.w + 0.5);

    if (shading == 0) {
        float3 c = base + emissive;
        c = c / (1.0 + c);
        return float4(pow(clamp(c, 0.0, 1.0), float3(1.0 / 2.2)), 1.0);
    }

    float3 N = normalize(in.world_normal);
    float3 V = normalize(u.cam_pos_shading.xyz - in.world_pos);
    float3 accum = emissive + base * u.ambient_color.rgb;
    int lcount = min(int(u.ambient_color.w + 0.5), 4);
    bool applied_shadow = false;

    for (int i = 0; i < lcount; i++) {
        float ltype = u.light_pos_type[i].w;
        float3 lcol = u.light_color_int[i].rgb;
        float lint = u.light_color_int[i].w;
        float3 L;
        float atten = 1.0;
        if (ltype < 0.5) {
            L = normalize(-u.light_pos_type[i].xyz);
        } else {
            float3 to_l = u.light_pos_type[i].xyz - in.world_pos;
            float d2 = dot(to_l, to_l);
            L = normalize(to_l);
            atten = 1.0 / (1.0 + 0.09 * sqrt(d2) + 0.032 * d2);
        }
        float ndl = max(dot(N, L), 0.0);
        if (ndl > 0.0) {
            float vis = 1.0;
            if (ltype < 0.5 && !applied_shadow) {
                vis = sample_shadow_pcf(shadow_map, in.light_clip_pos, ndl);
                applied_shadow = true;
            }
            float3 rad = lcol * (lint * atten * vis);
            if (shading == 1) {
                float3 H = normalize(V + L);
                float spec = pow(max(dot(N, H), 0.0), 32.0) * 0.5;
                accum += (base * ndl + float3(spec)) * rad;
            } else {
                accum += eval_pbr(base, metallic, roughness, N, V, L, ndl, rad);
            }
        }
    }

    float3 mapped = accum / (1.0 + accum);
    float3 srgb = pow(clamp(mapped, 0.0, 1.0), float3(1.0 / 2.2));
    return float4(srgb, 1.0);
}
