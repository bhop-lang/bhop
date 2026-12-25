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
    float4 anim_params;          // x = time_s, y = instance deformation, z = bump height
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
    const device uint *ids [[buffer(4)]],
    constant uint &indexed [[buffer(5)]],
    uint vid [[vertex_id]],
    uint draw_id [[instance_id]]
) {
    uint iid = indexed != 0u ? ids[draw_id] : draw_id;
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

// ---- Procedural volcanic storm cloud sky shader (fast single-pass 2D fBm) -

static float sky_hash(float2 p) {
    float h = dot(p, float2(127.1, 311.7));
    return fract(sin(h) * 43758.5453123);
}

static float sky_noise(float2 p) {
    float2 i = floor(p);
    float2 f = fract(p);
    float2 u = f * f * (3.0 - 2.0 * f);
    float a = sky_hash(i);
    float b = sky_hash(i + float2(1.0, 0.0));
    float c = sky_hash(i + float2(0.0, 1.0));
    float d = sky_hash(i + float2(1.0, 1.0));
    return mix(mix(a, b, u.x), mix(c, d, u.x), u.y);
}

static float sky_fbm(float2 p) {
    float v = 0.0;
    float a = 0.52;
    const float2x2 rot = float2x2(0.80, -0.60, 0.60, 0.80);
    for (int i = 0; i < 5; i++) {
        v += a * sky_noise(p);
        p = rot * p * 2.04 + float2(17.3, 9.1);
        a *= 0.50;
    }
    return v;
}

static float3 eval_storm_sky(float3 dir, constant DrawUniforms &u) {
    float t = u.anim_params.x;
    float elev = max(dir.y, 0.0);

    // Sun direction from directional light slot 0 (fallback if none)
    float3 sun_dir = normalize(float3(0.38, 0.58, -0.72));
    if (u.ambient_color.w >= 1.0 && u.light_pos_type[0].w < 0.5) {
        sun_dir = normalize(-u.light_pos_type[0].xyz);
    }

    // Curved atmospheric dome projection: visible right above the skyscraper rooflines
    float2 wind1 = float2(t * 0.11, t * 0.045);
    float2 wind2 = float2(t * 0.18, -t * 0.07);
    float2 p = dir.xz / (elev + 0.18) * 1.55;

    // Domain-warped fBm for bold, billowing, turbulent storm cloud structure
    float2 warp = float2(
        sky_fbm(p * 0.75 + wind2),
        sky_fbm(p * 0.75 - wind2 + float2(4.7, 8.3))
    );
    float n1 = sky_fbm(p + wind1 + (warp - 0.5) * 1.45);
    float n2 = sky_fbm(p * 2.3 + wind2 * 1.3 - (warp - 0.5) * 0.65);
    float raw_d = n1 * 0.74 + n2 * 0.26;

    // High-contrast storm deck (~75-80% thick dark clouds with blazing sunlit rifts)
    float density = smoothstep(0.39, 0.63, raw_d);
    float horiz_fade = smoothstep(0.01, 0.12, elev);
    density *= horiz_fade;

    // 1-tap directional self-shadowing toward the sun for strong 3D billowing relief
    float2 sun_off = sun_dir.xz * 0.32;
    float d_sun = smoothstep(0.39, 0.63, sky_fbm(p + sun_off + wind1 + (warp - 0.5) * 1.45));
    float lit_edge = clamp((density - d_sun) * 4.2 + 0.22, 0.0, 1.0);

    // Dramatic fiery volcanic sky behind the clouds so breaks really glow
    float3 zenith_sky = float3(0.22, 0.11, 0.10);
    float3 horiz_sky  = float3(1.15, 0.44, 0.15);
    float3 sky_col = mix(horiz_sky, zenith_sky, pow(elev, 0.42));

    // Golden volcanic sunlight + forward-scattering halo filtering through cloud rifts
    float sun_dot = max(dot(dir, sun_dir), 0.0);
    float sun_halo = pow(sun_dot, 5.0);
    float sun_disc = pow(sun_dot, 64.0);
    float gap = clamp(1.0 - density * 0.90, 0.05, 1.0);
    sky_col += float3(2.2, 1.05, 0.32) * sun_halo * (0.45 + 1.15 * gap);
    sky_col += float3(3.2, 2.3, 1.1) * sun_disc * gap;

    // Cloud shading: heavy dark obsidian bellies vs bright copper-gold sunlit ridges
    float3 cloud_dark = float3(0.025, 0.025, 0.035);
    float3 cloud_mid  = float3(0.14, 0.11, 0.12);
    float3 cloud_lit  = float3(1.25, 0.56, 0.20);
    float3 cloud_col = mix(cloud_dark, cloud_mid, lit_edge * 0.75);
    float silver = pow(sun_dot, 3.0) * (1.0 - density * 0.55) * (0.40 + 1.10 * lit_edge);
    cloud_col += cloud_lit * (lit_edge * 0.55 + silver * 1.45);

    // Internal sheet lightning blazing through the storm cloud deck from within
    if (u.ambient_color.w >= 3.0) {
        float flash = clamp(u.light_color_int[2].w / 140.0, 0.0, 1.0);
        if (flash > 0.01) {
            float3 bolt_dir = normalize(u.light_pos_type[2].xyz - u.cam_pos_shading.xyz);
            float bdot = max(dot(dir, bolt_dir), 0.0);
            float sheet = pow(bdot, 4.0) * (0.45 + 1.15 * density);
            cloud_col += float3(0.95, 1.15, 1.85) * flash * (sheet * 3.6 + 0.32 * density);
            sky_col += float3(0.65, 0.80, 1.25) * flash * pow(bdot, 2.5) * 0.9;
        }
    }

    float3 final_col = mix(sky_col, cloud_col, density);
    // Lighter smoky haze at the very bottom so cloud contrast stays crisp above buildings
    float haze = exp(-abs(dir.y) * 11.0);
    float3 haze_col = float3(0.32, 0.16, 0.10) + float3(0.45, 0.20, 0.08) * sun_halo;
    final_col = mix(final_col, haze_col, haze * 0.48);

    // Below horizon: dark smoky mist
    if (dir.y < 0.0) {
        final_col = mix(final_col, float3(0.05, 0.04, 0.045), clamp(-dir.y * 5.0, 0.0, 1.0));
    }
    return final_col;
}

// ---- Raindrop concentric ripple normal perturbation for wet puddles -------

static float2 rain_ripple_layer(float2 p, float t) {
    float2 cell = floor(p);
    float2 f = fract(p);
    float h1 = sky_hash(cell);
    float h2 = sky_hash(cell + float2(31.7, 17.3));
    float2 center = float2(0.25 + 0.50 * h1, 0.25 + 0.50 * h2);
    float age = fract(t * 1.15 + h1 * 1.7 + h2);
    float2 diff = f - center;
    float d = length(diff);
    float radius = age * 0.44;
    float ring = sin((d - radius) * 38.0) * exp(-abs(d - radius) * 16.0);
    float fade = (1.0 - age) * (1.0 - age) * smoothstep(0.46, 0.04, d);
    return (diff / (d + 0.002)) * (ring * fade);
}

static float asphalt_height(float2 wp) {
    return sky_noise(wp * 6.5) * 0.60 + sky_noise(wp * 16.5 + float2(5.2, 1.9)) * 0.40;
}

static float2 asphalt_micro_grad(float2 wp) {
    float e = 0.035;
    float h0 = asphalt_height(wp);
    float hx = asphalt_height(wp + float2(e, 0.0));
    float hz = asphalt_height(wp + float2(0.0, e));
    return float2(h0 - hx, h0 - hz) * 3.8;
}

static float concrete_height(float2 p) {
    float coarse = sky_noise(p * 1.8) * 0.55;
    float fine   = sky_noise(p * 9.5 + float2(3.7, 8.1)) * 0.30;
    float pits   = smoothstep(0.68, 0.85, sky_noise(p * 19.0 + float2(1.3, 4.9))) * 0.15;
    return coarse + fine - pits;
}

static float2 concrete_micro_grad(float2 p) {
    float e = 0.04;
    float h0 = concrete_height(p);
    float hx = concrete_height(p + float2(e, 0.0));
    float hy = concrete_height(p + float2(0.0, e));
    return float2(h0 - hx, h0 - hy) * 4.2;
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

    if (shading == 3) {
        float3 dir = normalize(in.world_pos - u.cam_pos_shading.xyz);
        float3 c = eval_storm_sky(dir, u);
        c = c / (1.0 + c);
        return float4(pow(clamp(c, 0.0, 1.0), float3(1.0 / 2.2)), 1.0);
    }

    float3 N = normalize(in.world_normal);
    float3 V = normalize(u.cam_pos_shading.xyz - in.world_pos);
    float puddle = 0.0;
    float damp = 0.0;
    float concrete_wet = 0.0;
    if (shading == 4) {
        // Two-stage wetness: wide soaked dark rim (`damp`) -> glass-flat standing water (`puddle`)
        float p_noise = sky_fbm(in.world_pos.xz * 0.095 + float2(3.1, 7.4));
        damp = smoothstep(0.35, 0.49, p_noise);
        puddle = smoothstep(0.49, 0.56, p_noise);

        // Porous asphalt darkens dramatically when wet; puddles become ultra-smooth mirrors
        float dark = mix(0.72, 0.28, damp);
        dark = mix(dark, 0.14, puddle);
        base *= dark;
        roughness = mix(0.44, 0.15, damp);
        roughness = mix(roughness, 0.04, puddle);

        // Bumpy tarmac micro-facets outside puddles vs. dead-flat rippled water inside puddles
        float2 micro = asphalt_micro_grad(in.world_pos.xz) * (1.0 - puddle);
        float2 rip = float2(0.0, 0.0);
        if (puddle > 0.02) {
            float t = u.anim_params.x;
            rip = (rain_ripple_layer(in.world_pos.xz * 0.90, t)
                 + rain_ripple_layer(in.world_pos.xz * 1.55 + float2(11.3, 5.7), t * 1.28 + 0.37) * 0.75) * puddle;
        }
        N = normalize(float3(micro.x * 0.26 + rip.x * 0.24, 1.0, micro.y * 0.26 + rip.y * 0.24));
    } else if (shading == 5) {
        // World-space triplanar worn & rain-streaked concrete (zero UV stretching across buildings/stairs/walkways)
        bool is_top = abs(N.y) > 0.65;
        bool is_x = abs(N.x) > 0.55;
        float2 wp2 = is_top ? in.world_pos.xz : (is_x ? in.world_pos.zy : in.world_pos.xy);

        // Concrete aggregate blotches, formwork panel joints, and pitted micro-bumps
        float blotch = sky_fbm(wp2 * 0.38 + float2(2.1, 6.4));
        float grain  = sky_noise(wp2 * 7.5);
        float2 grad  = concrete_micro_grad(wp2);

        // Formwork panel seams (horizontal pours every 2.4m, vertical joints every 3.6m)
        float seam_x = smoothstep(0.035, 0.0, abs(fract(wp2.x / 3.6) - 0.5) * 2.0);
        float seam_y = smoothstep(0.04, 0.0, abs(fract(wp2.y / 2.4) - 0.5) * 2.0);
        float seam   = max(seam_x, seam_y);

        // Fine weathered cracks
        float crack = smoothstep(0.022, 0.0, abs(sky_fbm(wp2 * 0.75 + float2(9.2, 1.4)) - 0.5));

        if (is_top) {
            // Walkways, stairs, and rooftops: worn concrete slabs + damp rain patches
            float wet_patch = smoothstep(0.42, 0.62, sky_fbm(wp2 * 0.24 + float2(5.7, 3.3)));
            concrete_wet = wet_patch * 0.75;
            float wear = 0.78 + blotch * 0.30 + (grain - 0.5) * 0.14 - seam * 0.26 - crack * 0.28;
            base *= clamp(wear, 0.35, 1.15) * mix(0.88, 0.46, wet_patch);
            roughness = mix(0.82, 0.18, wet_patch);
            N = normalize(float3(grad.x * 0.22 * (1.0 - wet_patch * 0.6), N.y, grad.y * 0.22 * (1.0 - wet_patch * 0.6)));
        } else {
            // Vertical building walls & pillars: elongated rain-soot drips + ground-level ash splash grime
            float streak = smoothstep(0.38, 0.72, sky_fbm(float2(wp2.x * 1.10, wp2.y * 0.15) + float2(4.2, 1.1)));
            float base_grime = 1.0 - smoothstep(0.0, 2.6, in.world_pos.y);
            concrete_wet = streak * 0.55;

            float wear = 0.86 + (blotch - 0.5) * 0.32 + (grain - 0.5) * 0.12
                       - seam * 0.22 - crack * 0.24 - streak * 0.28 - base_grime * 0.34;
            base *= clamp(wear, 0.30, 1.12);
            roughness = clamp(mix(roughness, 0.26, streak * 0.75) + base_grime * 0.12, 0.12, 0.96);

            // Perturb wall normal along its local tangent plane
            if (is_x) {
                N = normalize(float3(N.x, grad.y * 0.20, grad.x * 0.20));
            } else {
                N = normalize(float3(grad.x * 0.20, grad.y * 0.20, N.z));
            }
        }
    }
    // Recover the world-space height gradient from screen derivatives. Fade
    // subpixel relief in the distance and leave standing water undisturbed.
    if (u.anim_params.z > 0.0) {
        float3 dpdx = dfdx(in.world_pos), dpdy = dfdy(in.world_pos);
        float3 face = normalize(in.world_normal);
        float3 tx = cross(dpdy, face), ty = cross(face, dpdx);
        float det = dot(dpdx, tx);
        float3 slope = (dfdx(tex_col.r) * tx + dfdy(tex_col.r) * ty)
                     * (sign(det) * u.anim_params.z / max(abs(det), 1.0e-9));
        float fade = 1.0 - smoothstep(0.035, 0.14, max(length(dpdx), length(dpdy)));
        N = normalize(N - slope * fade * (1.0 - puddle) / max(1.0, length(slope) * 1.5));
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

    // Mirror-like Fresnel reflection in puddles + broken glistening sheen on soaked rough tarmac
    if (shading == 4) {
        float ndv = max(dot(N, V), 0.001);
        float fresnel = 0.10 + 0.90 * pow(1.0 - ndv, 3.5);
        float3 R = reflect(-V, N);
        R.y = max(R.y, 0.03);
        float3 env_col = eval_storm_sky(normalize(R), u);
        float wet_sheen = mix(0.06, 0.44, damp);
        float refl_strength = mix(wet_sheen, 0.95, puddle) * fresnel;
        accum = mix(accum, env_col, clamp(refl_strength, 0.0, 0.94));
    } else if (shading == 5 && concrete_wet > 0.05) {
        // Subtle rain-slicked sky sheen on wet rooftop/walkway patches & wall rain streaks
        float ndv = max(dot(N, V), 0.001);
        float fresnel = 0.04 + 0.96 * pow(1.0 - ndv, 4.0);
        float3 R = reflect(-V, N);
        R.y = max(R.y, 0.05);
        float3 env_col = eval_storm_sky(normalize(R), u);
        accum = mix(accum, env_col, clamp(concrete_wet * fresnel * 0.55, 0.0, 0.48));
    }

    float3 mapped = accum / (1.0 + accum);
    float3 srgb = pow(clamp(mapped, 0.0, 1.0), float3(1.0 / 2.2));
    return float4(srgb, 1.0);
}
