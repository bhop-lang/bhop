// Procedural GPU skeletal limb articulation driven by vertex UV tags (>= 10.0)
// uv.x: 10=L-leg, 11=R-leg, 12=L-arm, 13=R-arm, 14=upper-body sway; uv.y: pivot Y
static void gfx3d_deform_instance(thread float3 &lp, thread float3 &ln, float2 uv, float time_s, uint iid) {
    if (uv.x < 9.5) return;
    uint kind = iid % 100u;
    float cadence = (kind >= 7u && kind < 25u) ? 7.4 : ((kind < 7u) ? 3.2 : 4.6);
    float ph = time_s * cadence + float(iid % 97u) * 0.37;
    float s = sin(ph);
    float c = cos(ph);
    float py = uv.y;
    if (uv.x < 13.5) {
        float ang = 0.0;
        if (uv.x < 10.5)      ang =  s * 0.62;
        else if (uv.x < 11.5) ang = -s * 0.62;
        else if (uv.x < 12.5) ang = -s * 0.28 + 0.08;
        else                  ang =  s * 0.28 - 0.08;
        float ca = cos(ang), sa = sin(ang);
        float dy = lp.y - py;
        float dz = lp.z;
        lp.y = py + dy * ca - dz * sa;
        lp.z = dy * sa + dz * ca;
        float ny = ln.y;
        float nz = ln.z;
        ln.y = ny * ca - nz * sa;
        ln.z = ny * sa + nz * ca;
    } else if (uv.x < 14.5) {
        // Upper torso + head organic shambling roll & forward bob
        float roll = s * 0.11;
        float pitch = c * 0.06;
        float cr = cos(roll), sr = sin(roll);
        float dx = lp.x;
        float dy = lp.y - py;
        lp.x = dx * cr - dy * sr;
        lp.y = py + dx * sr + dy * cr;
        float nx = ln.x, ny = ln.y;
        ln.x = nx * cr - ny * sr;
        ln.y = nx * sr + ny * cr;
        float cp = cos(pitch), sp = sin(pitch);
        dy = lp.y - py;
        float dz = lp.z;
        lp.y = py + dy * cp - dz * sp;
        lp.z = dy * sp + dz * cp;
    }
}
