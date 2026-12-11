// Nine float4 lanes per body. The last lane also carries world gravity.
struct Body {
  float4 position_mass, rotation, velocity_restitution, omega_friction;
  float4 force_damping, torque_damping, inertia_dynamic, geometry,
      plane_gravity;
};

struct StoredContact {
  float4 normal_depth, location;
  uint4 indices;
};
struct Bounds {
  float4 low, high;
};
RWStructuredBuffer<Body> bodies : register(u0);
RWStructuredBuffer<StoredContact> contacts : register(u1);
RWStructuredBuffer<Bounds> bounds : register(u2);
RWStructuredBuffer<uint> masks : register(u3);
RWStructuredBuffer<uint> counters : register(u4);
RWStructuredBuffer<uint> order : register(u5);
RWStructuredBuffer<uint> arguments : register(u6);
RWStructuredBuffer<uint> overflow : register(u7);
cbuffer Config : register(b0) {
  uint body_count, worlds, stride, capacity;
  float dt;
  uint sort_k, sort_j, color;
};
#define COLORS 8
#define NONE 0xffffffffu
// counters: current contacts, persistent overflow flag, then counts and offsets
// per color.
float3 rotate3(float4 q, float3 v) {
  float3 t = 2.0 * cross(q.xyz, v);
  return v + q.w * t + cross(q.xyz, t);
}
float3 inverse_rotate(float4 q, float3 v) {
  return rotate3(float4(-q.xyz, q.w), v);
}
float3 inv_inertia(Body b, float3 v) {
  if (b.inertia_dynamic.w == 0)
    return float3(0, 0, 0);
  return rotate3(b.rotation,
                 inverse_rotate(b.rotation, v) * b.inertia_dynamic.xyz);
}
float3 half_bounds(Body b) {
  if (b.geometry.w == 0)
    return float3(b.geometry.x, b.geometry.x, b.geometry.x);
  float3 h = b.geometry.xyz;
  return abs(rotate3(b.rotation, float3(h.x, 0, 0))) +
         abs(rotate3(b.rotation, float3(0, h.y, 0))) +
         abs(rotate3(b.rotation, float3(0, 0, h.z)));
}
void store_contact(uint a, uint b, float3 p, float3 n, float depth) {
  uint slot;
  InterlockedAdd(counters[0], 1, slot);
  if (slot >= capacity) {
    InterlockedOr(counters[1], 1);
    return;
  }
  StoredContact c;
  c.normal_depth = float4(n, depth);
  c.location = float4(p, 0);
  c.indices = uint4(a, b, 0, 0);
  contacts[slot] = c;
}
// Orient mixed pairs as sphere-box, sphere-plane or box-plane, as in
// detect_pair.
void detect(Body a, uint ia, Body b, uint ib) {
  if (a.inertia_dynamic.w == 0 && b.inertia_dynamic.w == 0)
    return;
  if (a.geometry.w > b.geometry.w) {
    Body tmp = a;
    a = b;
    b = tmp;
    uint idx = ia;
    ia = ib;
    ib = idx;
  }
  float3 pa = a.position_mass.xyz, pb = b.position_mass.xyz;
  if (b.geometry.w == 2) {
    float3 n = b.geometry.xyz;
    if (a.geometry.w == 2)
      return;
    if (a.geometry.w == 0) {
      float d = a.geometry.x - (dot(n, pa) - b.plane_gravity.x);
      if (d <= 0)
        return;
      store_contact(ia, ib, pa - n * (a.geometry.x - 0.5 * d), -n, d);
      return;
    }
    for (uint k = 0; k < 8; ++k) {
      float3 sign3 =
          float3((k & 4u) ? 1 : -1, (k & 2u) ? 1 : -1, (k & 1u) ? 1 : -1);
      float3 p = pa + rotate3(a.rotation, sign3 * a.geometry.xyz);
      float d = b.plane_gravity.x - dot(p, n);
      if (d > 0) {
        store_contact(ia, ib, p, -n, d);
      }
    }
    return;
  }
  if (b.geometry.w == 0) {
    float3 delta = pb - pa;
    float sum = a.geometry.x + b.geometry.x, sq = dot(delta, delta);
    if (sq >= sum * sum)
      return;
    float dist = sqrt(sq);
    float3 n = dist > 1e-5 ? delta / dist : float3(0, 1, 0);
    store_contact(ia, ib, pa + n * (a.geometry.x - (sum - dist) * 0.5), n,
                  sum - dist);
    return;
  }
  if (a.geometry.w == 0) {
    float3 local_p = inverse_rotate(b.rotation, pa - pb);
    float3 h = b.geometry.xyz, nearest = clamp(local_p, -h, h);
    float3 delta = local_p - nearest;
    float sq = dot(delta, delta), radius = a.geometry.x;
    if (sq >= radius * radius)
      return;
    float dist = sqrt(sq), depth = radius - dist;
    float3 n;
    if (dist > 1e-5)
      n = -delta / dist;
    else {
      float3 gap = h - abs(local_p);
      uint axis = gap.x <= gap.y && gap.x <= gap.z ? 0 : gap.y <= gap.z ? 1 : 2;
      n = float3(0, 0, 0);
      n[axis] = local_p[axis] >= 0 ? -1 : 1;
      depth = radius + gap[axis];
    }
    store_contact(ia, ib, pb + rotate3(b.rotation, nearest),
                  normalize(rotate3(b.rotation, n)), depth);
    return;
  }
  float3 ha = half_bounds(a), hb = half_bounds(b);
  float3 lo = max(pa - ha, pb - hb), hi = min(pa + ha, pb + hb),
         overlap = hi - lo;
  if (any(overlap <= 0))
    return;
  uint axis = overlap.x <= overlap.y && overlap.x <= overlap.z ? 0
              : overlap.y <= overlap.z                         ? 1
                                                               : 2;
  float3 n = float3(0, 0, 0);
  n[axis] = pb[axis] >= pa[axis] ? 1 : -1;
  store_contact(ia, ib, 0.5 * (lo + hi), n, overlap[axis]);
  return;
}
float3 at_velocity(Body b, float3 r) {
  return b.velocity_restitution.xyz + cross(b.omega_friction.xyz, r);
}
float denom(Body b, float3 r, float3 axis) {
  return b.position_mass.w +
         dot(cross(inv_inertia(b, cross(r, axis)), r), axis);
}
Body impulse(Body b, float3 r, float3 j) {
  if (b.inertia_dynamic.w != 0) {
    b.velocity_restitution.xyz += j * b.position_mass.w;
    b.omega_friction.xyz += inv_inertia(b, cross(r, j));
  }
  return b;
}
void solve(StoredContact c) {
  uint ia = c.indices.x, ib = c.indices.y;
  Body a = bodies[ia], b = bodies[ib];
  float3 ra = c.location.xyz - a.position_mass.xyz,
         rb = c.location.xyz - b.position_mass.xyz;
  float3 n = c.normal_depth.xyz;
  float speed = dot(at_velocity(b, rb) - at_velocity(a, ra), n);
  if (speed > 0)
    return;
  float d = denom(a, ra, n) + denom(b, rb, n);
  if (d <= 1e-7)
    return;
  float e = abs(speed) < 1
                ? 0
                : min(a.velocity_restitution.w, b.velocity_restitution.w);
  float j = -(1 + e) * speed / d;
  a = impulse(a, ra, -j * n);
  b = impulse(b, rb, j * n);
  float3 relative = at_velocity(b, rb) - at_velocity(a, ra);
  float3 tangent = relative - n * dot(relative, n);
  if (dot(tangent, tangent) > 1e-8) {
    tangent = normalize(tangent);
    d = denom(a, ra, tangent) + denom(b, rb, tangent);
    if (d > 1e-7) {
      float limit = j * sqrt(a.omega_friction.w * b.omega_friction.w);
      float3 friction =
          tangent * clamp(-dot(relative, tangent) / d, -limit, limit);
      a = impulse(a, ra, -friction);
      b = impulse(b, rb, friction);
    }
  }
  if (a.inertia_dynamic.w != 0)
    bodies[ia] = a;
  if (b.inertia_dynamic.w != 0)
    bodies[ib] = b;
}
void correct_position(StoredContact c) {
  uint ia = c.indices.x, ib = c.indices.y;
  Body a = bodies[ia], b = bodies[ib];
  float sum = a.position_mass.w + b.position_mass.w;
  if (sum <= 0)
    return;
  float3 corr =
      c.normal_depth.xyz * (max(c.normal_depth.w - 0.005f, 0.0f) / sum * 0.6f);
  if (a.inertia_dynamic.w != 0)
    bodies[ia].position_mass.xyz -= corr * a.position_mass.w;
  if (b.inertia_dynamic.w != 0)
    bodies[ib].position_mass.xyz += corr * b.position_mass.w;
}

#define ENTRY(name)                                                            \
  [numthreads(TX, 1, 1)] void name(uint3 thread_id : SV_DispatchThreadID)
#define ID (thread_id.x + thread_id.y * 65535u * TX)
ENTRY(prepare) {
  uint i = ID;
  if (i == 0) {
    counters[0] = 0;
    if (sort_j != 0)
      counters[1] = 0;
  }
  if (i <= COLORS)
    counters[2 + i] = 0;
  if (i < worlds)
    overflow[i] = NONE;
  if (i >= worlds * stride)
    return;
  uint local = i % stride;
  Bounds box;
  box.low = float4(3.402823e38f, 0, 0, asfloat(NONE));
  box.high = box.low;
  if (local < body_count) {
    uint idx = (i / stride) * body_count + local;
    masks[idx] = 0;
    Body b = bodies[idx];
    if (b.inertia_dynamic.w != 0) {
      b.velocity_restitution.xyz +=
          (b.plane_gravity.yzw + b.force_damping.xyz * b.position_mass.w) * dt;
      b.velocity_restitution.xyz *= saturate(1 - b.force_damping.w * dt);
      b.omega_friction.xyz *= saturate(1 - b.torque_damping.w * dt);
      bodies[idx] = b;
    }
    float3 h = half_bounds(b);
    box.low = float4(b.position_mass.xyz - h, asfloat(idx));
    box.high = float4(b.position_mass.xyz + h, 0);
    if (b.geometry.w == 2) {
      box.low.xyz = -1e30;
      box.high.xyz = 1e30;
    }
  }
  bounds[i] = box;
}
ENTRY(sort_bounds) {
  uint i = ID, j = i ^ sort_j;
  if (i >= worlds * stride || j <= i)
    return;
  Bounds a = bounds[i], b = bounds[j];
  bool after = a.low.x > b.low.x ||
               (a.low.x == b.low.x && asuint(a.low.w) > asuint(b.low.w));
  if (after == (((i % stride) & sort_k) == 0)) {
    bounds[i] = b;
    bounds[j] = a;
  }
}
ENTRY(find_contacts) {
  uint i = ID;
  if (i >= worlds * stride || i % stride >= body_count)
    return;
  Bounds a = bounds[i];
  uint ai = asuint(a.low.w), end = i - i % stride + body_count;
  Body body = bodies[ai];
  if (body.geometry.w == 2)
    return;
  // Each finite body tests the planes. A shared floor need not scan the world
  // on one lane.
  for (uint plane = i - i % stride; plane < i; ++plane) {
    uint pi = asuint(bounds[plane].low.w);
    Body floor_body = bodies[pi];
    if (floor_body.geometry.w != 2)
      break;
    detect(body, ai, floor_body, pi);
  }
  for (uint j = i + 1; j < end; ++j) {
    Bounds b = bounds[j];
    if (b.low.x > a.high.x)
      break;
    if (any(a.low.yz > b.high.yz) || any(b.low.yz > a.high.yz))
      continue;
    uint bi = asuint(b.low.w);
    detect(body, ai, bodies[bi], bi);
  }
}
// Generate indirect sizes on device. No CPU read of the active contact count.
void launch_size(uint slot, uint count) {
  uint groups = (count + TX - 1) / TX;
  arguments[3 * slot] = min(groups, 65535u);
  arguments[3 * slot + 1] = max(1u, (groups + 65534) / 65535);
  arguments[3 * slot + 2] = 1;
}
[numthreads(1, 1, 1)] void size_contacts() {
  launch_size(0, min(counters[0], capacity));
} ENTRY(color_contacts) {
  uint i = ID;
  if (i >= min(counters[0], capacity))
    return;
  uint4 idx = contacts[i].indices;
  uint a = idx.x, b = idx.y;
  bool write_a = bodies[a].inertia_dynamic.w != 0,
       write_b = bodies[b].inertia_dynamic.w != 0;
  uint c = 0;
  [unroll] for (; c < COLORS; ++c) {
    uint bit = 1u << c, previous = 0;
    if (write_a) {
      InterlockedOr(masks[a], bit, previous);
      if (previous & bit)
        continue;
    }
    if (write_b) {
      InterlockedOr(masks[b], bit, previous);
      if (previous & bit) {
        if (write_a)
          InterlockedAnd(masks[a], ~bit);
        continue;
      }
    }
    break;
  }
  idx.z = c;
  InterlockedAdd(counters[2 + c], 1, idx.w);
  if (c == COLORS)
    InterlockedExchange(overflow[a / body_count], i, idx.w);
  contacts[i].indices = idx;
}
[numthreads(1, 1, 1)] void size_colors() {
  uint base = 0;
  for (uint c = 0; c < COLORS; ++c) {
    counters[3 + COLORS + c] = base;
    uint count = counters[2 + c];
    base += count;
    launch_size(1 + c, count);
  }
  launch_size(1 + COLORS, counters[2 + COLORS] > 0 ? worlds : 0);
} ENTRY(scatter) {
  uint i = ID;
  if (i >= min(counters[0], capacity))
    return;
  uint4 idx = contacts[i].indices;
  if (idx.z < COLORS)
    order[counters[3 + COLORS + idx.z] + idx.w] = i;
}
void solve_color(uint i, bool position) {
  if (color < COLORS) {
    if (i >= counters[2 + color])
      return;
    StoredContact c = contacts[order[counters[3 + COLORS + color] + i]];
    if (position)
      correct_position(c);
    else
      solve(c);
  } else if (i < worlds) {
    // Rare saturated bodies: serialize the remaining contacts only, per world.
    uint j = overflow[i];
    while (j != NONE) {
      StoredContact c = contacts[j];
      if (position)
        correct_position(c);
      else
        solve(c);
      j = c.indices.w;
    }
  }
}
ENTRY(velocity) { solve_color(ID, false); }
ENTRY(position) { solve_color(ID, true); }
ENTRY(integrate) {
  uint i = ID;
  if (i >= body_count * worlds)
    return;
  Body b = bodies[i];
  if (b.inertia_dynamic.w == 0)
    return;
  b.position_mass.xyz += dt * b.velocity_restitution.xyz;
  float4 q = b.rotation;
  float3 w = b.omega_friction.xyz;
  q += 0.5 * dt * float4(q.w * w + cross(w, q.xyz), -dot(w, q.xyz));
  b.rotation = length(q) > 1e-6 ? normalize(q) : float4(0, 0, 0, 1);
  b.force_damping.xyz = 0;
  b.torque_damping.xyz = 0;
  bodies[i] = b;
}
