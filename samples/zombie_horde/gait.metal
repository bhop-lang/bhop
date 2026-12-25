// 10/11 thighs, 12/13 shoulders, 14 torso, 15/16 shins, 17/18 forearms,
// 19 skull, 20 jaw. Rotate children first, then their parent joints.
static float2 gait_turn(float2 v, float a) {
    float c = cos(a), s = sin(a);
    return float2(v.x*c - v.y*s, v.x*s + v.y*c);
}
static void gfx3d_deform_instance(thread float3 &lp, thread float3 &ln, float2 uv, float time_s, uint iid) {
    float tag = uv.x;
    if (tag < 9.5) return;
    uint kind = iid % 100u;
    bool runner = kind >= 7u && kind < 25u;
    float cadence = runner ? 8.6 : (kind < 7u ? 3.2 : 4.9);
    float seed = float(iid % 97u) * 0.37;
    float ph = time_s * cadence * (0.95 + float(iid % 11u)*0.01) + seed;
    float s = sin(ph), c = cos(ph);
    float bob = -0.046*s*s;
    if (tag < 11.5 || (tag > 14.5 && tag < 16.5)) {
        bool left = tag < 10.5 || abs(tag - 15.0) < 0.5;
        float side = left ? 1.0 : -1.0;
        float lift = max(0.0, side*c);
        if (tag > 14.5) {
            float2 knee = float2(0.38, left ? 0.06 : 0.05);
            float bend = lift * (runner ? 0.88 : 0.53);
            lp.yz = knee + gait_turn(lp.yz - knee, bend);
            ln.yz = gait_turn(ln.yz, bend);
        }
        float stride = -side*s*(runner ? 0.54 : 0.36) - lift*0.19;
        float2 hip = float2(uv.y, 0.0);
        lp.yz = hip + gait_turn(lp.yz - hip, stride);
        ln.yz = gait_turn(ln.yz, stride);
        lp.y += bob;
        return;
    }
    if ((tag > 11.5 && tag < 13.5) || (tag > 16.5 && tag < 18.5)) {
        bool left = tag < 12.5 || abs(tag - 17.0) < 0.5;
        float side = left ? 1.0 : -1.0;
        if (tag > 16.5) {
            float2 elbow = left ? float2(1.06, 0.38) : float2(1.12, 0.40);
            float reach = -0.17 + 0.20*sin(ph*1.7 + seed + side);
            lp.yz = elbow + gait_turn(lp.yz - elbow, reach);
            ln.yz = gait_turn(ln.yz, reach);
        }
        float swing = side*(s*0.24 - 0.08) - 0.13;
        float2 shoulder = float2(uv.y, 0.12);
        lp.yz = shoulder + gait_turn(lp.yz - shoulder, swing);
        ln.yz = gait_turn(ln.yz, swing);
    } else if (tag > 18.5) {
        if (tag > 19.5) {
            float gape = 0.14 + 0.13*sin(ph*1.6 + seed);
            float2 hinge = float2(1.42, 0.25);
            lp.yz = hinge + gait_turn(lp.yz - hinge, gape);
            ln.yz = gait_turn(ln.yz, gape);
        }
        float twitch = 0.13*sin(ph*0.63 + seed) + 0.045*sin(ph*2.7);
        float2 neck = float2(1.39, 0.22);
        lp.yz = neck + gait_turn(lp.yz - neck, twitch);
        ln.yz = gait_turn(ln.yz, twitch);
    }
    // Shoulders and skull inherit the same roll and forward lurch as the chest.
    float roll = 0.085*c + 0.035*sin(seed);
    float pitch = (runner ? 0.16 : 0.045) + 0.065*s;
    lp.y -= 0.72;
    lp.xy = gait_turn(lp.xy, roll);
    ln.xy = gait_turn(ln.xy, roll);
    lp.yz = gait_turn(lp.yz, pitch);
    ln.yz = gait_turn(ln.yz, pitch);
    lp.y += 0.72 + bob;
}
