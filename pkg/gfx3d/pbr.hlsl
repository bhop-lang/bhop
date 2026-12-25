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
    float4 anim_params;          // x = time_s, y = instance deformation, z = bump height
};

#ifdef GFX3D_INSTANCE_DEFORMATION
static void gfx3d_deform_instance(inout float3 lp, inout float3 ln, float2 uv, float time_s, uint iid);
#endif


cbuffer Draw : register(b0) { DrawUniforms u; }
StructuredBuffer<float4> positions : register(t2);
StructuredBuffer<float4> colors : register(t3);
StructuredBuffer<uint> visible_ids : register(t4);
cbuffer InstanceDraw : register(b1) { uint visible_base; };
Texture2D<float> shadow_map : register(t0);
Texture2D<float4> albedo_tex : register(t1);
SamplerComparisonState shadow_filter : register(s2);
SamplerState linear_repeat : register(s1);

struct VertexIn {
    float3 pos : POSITION;
    float3 normal : NORMAL;
    float2 uv : TEXCOORD;
    float3 color : COLOR;
};
struct VertexOut {
    float4 clip_pos : SV_Position;
    float3 world_pos : TEXCOORD0;
    float3 world_normal : TEXCOORD1;
    float2 uv : TEXCOORD2;
    float3 vcolor : COLOR;
    float4 light_clip_pos : TEXCOORD3;
};

VertexOut vertex_main(VertexIn v, uint iid : SV_InstanceID) {
    VertexOut o;
#ifdef INSTANCED
    if (visible_base != 0xffffffffu) iid = visible_ids[visible_base + iid];
    float4 ps = positions[iid], ic = colors[iid];
#ifdef GFX3D_INSTANCE_DEFORMATION
    if (u.anim_params.y != 0.0) {
        gfx3d_deform_instance(v.pos, v.normal, v.uv, u.anim_params.x, iid);
    }
#endif
    float c = cos(ic.w), s = sin(ic.w);
    v.pos = float3(v.pos.x*c + v.pos.z*s, v.pos.y, -v.pos.x*s + v.pos.z*c)*ps.w + ps.xyz;
    v.normal = float3(v.normal.x*c + v.normal.z*s, v.normal.y, -v.normal.x*s + v.normal.z*c);
    v.color *= ic.rgb;
#endif
    float4 wp = mul(u.model, float4(v.pos, 1));
    o.world_pos = wp.xyz;
    o.world_normal = normalize(mul(u.model, float4(v.normal, 0)).xyz);
    o.uv = v.uv;
    o.vcolor = v.color;
    o.light_clip_pos = mul(u.light_vp, wp);
#ifdef SHADOW
    o.clip_pos = o.light_clip_pos;
#else
    o.clip_pos = mul(u.mvp, float4(v.pos, 1));
#endif
    return o;
}
static float sample_shadow_pcf(float4 light_clip_pos, float ndl) {
    float3 ndc = light_clip_pos.xyz / max(light_clip_pos.w, 1.0e-5);
    float2 uv = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
    float depth = ndc.z;
    bool outside = any(uv < 0.0) || any(uv > 1.0) || depth < 0.0 || depth > 1.0;
    float bias = max(0.0022 * (1.0 - ndl), 0.0006);
    float2 delta = float2(0.75, 0.75) / 2048.0;
    float reference = depth - bias;
    float lit = shadow_map.SampleCmpLevelZero(shadow_filter, uv - delta, reference)
              + shadow_map.SampleCmpLevelZero(shadow_filter, uv + delta, reference)
              + shadow_map.SampleCmpLevelZero(shadow_filter, uv + float2(delta.x, -delta.y), reference)
              + shadow_map.SampleCmpLevelZero(shadow_filter, uv + float2(-delta.x, delta.y), reference);
    return outside ? 1.0 : lit * 0.25;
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

    float3 F0 = lerp((0.04), base, metallic);
    float om = 1.0 - hdv;
    float3 F = F0 + (1.0 - F0) * (om * om * om * om * om);

    float3 spec = F * ((D * G) / (4.0 * ndv * ndl + 0.001));
    float3 kd = (1.0 - F) * (1.0 - metallic);
    float3 diff = kd * base / 3.14159265;
    return (diff + spec) * radiance * ndl;
}

[earlydepthstencil]
float4 pixel_main(VertexOut v) : SV_Target {
    float3 tex_col = albedo_tex.Sample(linear_repeat, v.uv).rgb;
    float3 base = u.albedo_metallic.rgb * v.vcolor * tex_col;
    float metallic = u.albedo_metallic.w;
    float roughness = clamp(u.emissive_roughness.w, 0.05, 1.0);
    float3 emissive = u.emissive_roughness.rgb;
    int shading = int(u.cam_pos_shading.w + 0.5);

    if (shading == 0) {
        float3 c = base + emissive;
        c = c / (1.0 + c);
        return float4(pow(clamp(c, 0.0, 1.0), (1.0 / 2.2)), 1.0);
    }

    float3 N = normalize(v.world_normal);
    float3 V = normalize(u.cam_pos_shading.xyz - v.world_pos);
    // Recover the world-space height gradient from screen derivatives. Fade
    // subpixel relief in the distance and leave standing water undisturbed.
    if (u.anim_params.z > 0.0) {
        float3 dpdx = ddx(v.world_pos), dpdy = ddy(v.world_pos);
        float3 face = normalize(v.world_normal);
        float3 tx = cross(dpdy, face), ty = cross(face, dpdx);
        float det = dot(dpdx, tx);
        float3 slope = (ddx(tex_col.r) * tx + ddy(tex_col.r) * ty)
                     * (sign(det) * u.anim_params.z / max(abs(det), 1.0e-9));
        float fade = 1.0 - smoothstep(0.035, 0.14, max(length(dpdx), length(dpdy)));
        N = normalize(N - slope * fade / max(1.0, length(slope) * 1.5));
    }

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
            float3 to_l = u.light_pos_type[i].xyz - v.world_pos;
            float d2 = dot(to_l, to_l);
            L = normalize(to_l);
            atten = 1.0 / (1.0 + 0.09 * sqrt(d2) + 0.032 * d2);
        }
        float ndl = max(dot(N, L), 0.0);
        if (ndl > 0.0) {
            float vis = 1.0;
            if (ltype < 0.5 && !applied_shadow) {
                vis = sample_shadow_pcf(v.light_clip_pos, ndl);
                applied_shadow = true;
            }
            float3 rad = lcol * (lint * atten * vis);
            if (shading == 1) {
                float3 H = normalize(V + L);
                float spec = pow(max(dot(N, H), 0.0), 32.0) * 0.5;
                accum += (base * ndl + (spec)) * rad;
            } else {
                accum += eval_pbr(base, metallic, roughness, N, V, L, ndl, rad);
            }
        }
    }

    float3 mapped = accum / (1.0 + accum);
    float3 srgb = pow(clamp(mapped, 0.0, 1.0), (1.0 / 2.2));
    return float4(srgb, 1.0);
}
