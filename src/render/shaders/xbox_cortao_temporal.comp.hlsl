// Spartan Engine CORTAO plane-aware spatiotemporal accumulation, moving-occluder rejection, and variance estimation.
static const float g_pi                 = 3.14159265358979323846f;
static const float g_history_max_frames = 32.0f;
static const float g_ssao_max_geo_depth = 64000.0f;
static const float g_ssao_sky_threshold = 64512.0f;
static const float g_ssao_sky_depth     = 65504.0f;

Texture2D<float4> texRaw      : register(t0, space0);
Texture2D<float4> texHistRead : register(t1, space0);
Texture2D<float4> texMetaRead : register(t2, space0);
Texture2D<float4> texGeom     : register(t3, space0);
Texture2D<float4> texOldGeom  : register(t4, space0);
Texture2D<float4> texVelocity : register(t5, space0);

SamplerState sRaw      : register(s0, space0);
SamplerState sHistRead : register(s1, space0);
SamplerState sMetaRead : register(s2, space0);
SamplerState sGeom     : register(s3, space0);
SamplerState sOldGeom  : register(s4, space0);
SamplerState sVelocity : register(s5, space0);

RWTexture2D<float4> outHist : register(u0, space1);
RWTexture2D<float4> outMeta : register(u1, space1);

cbuffer CortaoTemporalParams : register(b0, space2)
{
    float4           projection;      // fx, fy, ox, oy
    float4           options;         // radius, vel_z_scale, reset_history (0/1), camera_static (0/1)
    float4           resolution;      // width, height, inv_w, inv_h
    float4           jitter;          // cur_jx, cur_jy, old_jx, old_jy
    float4           cam_right;
    float4           cam_up;
    float4           cam_forward;
    float4           old_right;
    float4           old_up;
    float4           old_forward;
    row_major float4x4 view_to_prev_clip;
    float4           prev_proj_info;  // abs(old_proj[11]), prev_vp_ndc_x, prev_vp_ndc_y, has_scene_velocity
};

float3 safe_normal(float3 n)
{
    float len2 = dot(n, n);
    return len2 > 1e-8f ? (n * rsqrt(len2)) : float3(0.0f, 0.0f, -1.0f);
}

float geom_view_depth(float4 g)
{
    if (g.w >= 0.996f || dot(g.xyz, g.xyz) < 0.5f)
    {
        return g_ssao_sky_depth;
    }
    return 1.0f / (1.0f - g.w);
}

float3 current_world_normal(float3 n_view)
{
    float3 n = safe_normal(n_view);
    return cam_right.xyz * n.x + cam_up.xyz * n.y + cam_forward.xyz * n.z;
}

float3 previous_world_normal(int2 pixel)
{
    float3 n = safe_normal(texOldGeom.Load(int3(pixel, 0)).xyz);
    return old_right.xyz * n.x + old_up.xyz * n.y + old_forward.xyz * n.z;
}

float4 unproject_terms()
{
    float inv_x = 1.0f / projection.x;
    float inv_y = 1.0f / projection.y;
    return float4(2.0f * inv_x, -2.0f * inv_y, (-1.0f - projection.z) * inv_x, (1.0f - projection.w) * inv_y);
}

// Previous-frame jittered UV and view depth for a world-static point via camera matrices.
float3 camera_previous(float2 uv, float view_z, float4 unproj)
{
    float3 view_pos  = float3((uv * unproj.xy + unproj.zw) * view_z, view_z);
    float4 prev_clip = mul(float4(view_pos, 1.0f), view_to_prev_clip);
    if (prev_clip.w <= 1e-4f)
    {
        return float3(-1.0f, -1.0f, g_ssao_sky_depth);
    }
    float2 prev_ndc = prev_clip.xy / prev_clip.w + jitter.zw + prev_proj_info.yz;
    float2 prev_uv  = prev_ndc * float2(0.5f, -0.5f) + 0.5f;
    float  prev_z   = min(prev_clip.w / max(prev_proj_info.x, 1e-6f), g_ssao_max_geo_depth);
    return float3(prev_uv, prev_z);
}

// Per-pixel motion UV offset (cur_uv -> prev_uv) and previous view depth from active velocity buffer.
float4 velocity_buffer_sample(int2 pixel, float2 uv, float view_z, uint2 vel_size)
{
    int2   vp     = clamp(int2((float2(pixel) + 0.5f) * resolution.zw * float2(vel_size)), int2(0, 0), int2(vel_size) - 1);
    float4 motion = texVelocity.Load(int3(vp, 0));
    if (motion.w > 0.5f)
    {
        float2 vel_uv = -motion.xy + (jitter.zw - jitter.xy) * float2(0.5f, -0.5f);
        float  prev_z = min(abs(motion.z) / max(options.y, 1e-6f), g_ssao_max_geo_depth);
        return float4(vel_uv, prev_z, 1.0f);
    }
    if (options.w > 0.5f)
    {
        return float4((jitter.zw - jitter.xy) * float2(0.5f, -0.5f), view_z, 1.0f);
    }
    return float4(0.0f, 0.0f, 0.0f, 0.0f);
}

static const float2 k_mover_dirs[16] =
{
    float2( 1.0000000f,  0.0000000f), float2( 0.7071068f,  0.7071068f),
    float2( 0.0000000f,  1.0000000f), float2(-0.7071068f,  0.7071068f),
    float2(-1.0000000f,  0.0000000f), float2(-0.7071068f, -0.7071068f),
    float2( 0.0000000f, -1.0000000f), float2( 0.7071068f, -0.7071068f),
    float2( 0.9238795f,  0.3826834f), float2( 0.3826834f,  0.9238795f),
    float2(-0.3826834f,  0.9238795f), float2(-0.9238795f,  0.3826834f),
    float2(-0.9238795f, -0.3826834f), float2(-0.3826834f, -0.9238795f),
    float2( 0.3826834f, -0.9238795f), float2( 0.9238795f, -0.3826834f),
};

// 16 taps (2 rings of 8) spread around the tile center to detect moving occluders (cars, wheels)
// within reach of the AO kernel so departing occluders do not drag dark trails across static roads.
float4 moving_occluder_tap(int2 center, uint index, int2 out_size, float view_depth, float4 unproj, uint2 vel_size)
{
    const float radius_px = min(options.x * projection.x * float(out_size.x) / max(view_depth, 1e-4f), 0.25f * float(out_size.y));
    const uint  ring      = index >> 3u;
    const float dist      = radius_px * (ring == 0u ? 0.70f : 1.55f) + 4.0f;
    const int2  tap       = clamp(center + int2(round(k_mover_dirs[index] * dist)), int2(0, 0), out_size - 1);
    const float tap_z     = geom_view_depth(texGeom.Load(int3(tap, 0)));
    if (tap_z >= g_ssao_sky_threshold)
    {
        return float4(0.0f, 0.0f, 0.0f, 4.0f);
    }
    const float2 tap_uv      = (float2(tap) + 0.5f) * resolution.zw;
    const float2 tap_cam_vel = camera_previous(tap_uv, tap_z, unproj).xy - tap_uv;
    const float4 tap_vel_s   = velocity_buffer_sample(tap, tap_uv, tap_z, vel_size);
    const float2 tap_vel     = tap_vel_s.w > 0.5f ? tap_vel_s.xy : tap_cam_vel;
    const float  mover       = smoothstep(0.4f, 0.8f, length((tap_vel - tap_cam_vel) * resolution.xy));
    return float4(tap_vel * mover, mover, mover > 0.5f ? float(ring) : 4.0f);
}

struct history_tap
{
    float  vis;
    float  m2;
    float  age;
    float  accept;
    float2 gather_uv;
    float4 weights;
};

history_tap fetch_history(
    float2 prev_uv,
    float2 prev_size,
    float  expected_z,
    float  gx,
    float  gy,
    float3 normal_world,
    float  gate_lo,
    float  gate_hi)
{
    history_tap h = (history_tap)0;
    if (any(prev_uv < 0.0f) || any(prev_uv > 1.0f))
    {
        return h;
    }

    const float2 prev_px   = clamp(prev_uv * prev_size - 0.5f, 0.0f, prev_size - 1.0f);
    const int2   prev_base = int2(floor(prev_px));
    const float2 prev_frac = prev_px - float2(prev_base);
    const float4 spatial4  = float4(
        (1.0f - prev_frac.x) * (1.0f - prev_frac.y),
        prev_frac.x          * (1.0f - prev_frac.y),
        (1.0f - prev_frac.x) * prev_frac.y,
        prev_frac.x          * prev_frac.y);

    // Gather 2x2 footprint and reorder (.w, .z, .x, .y) -> tl, tr, bl, br.
    const float2 gather_uv = (float2(prev_base) + 1.0f) / prev_size;
    const float4 pv_g      = texMetaRead.GatherRed(sMetaRead, gather_uv);
    const float4 pa_g      = texMetaRead.GatherGreen(sMetaRead, gather_uv);
    const float4 pm2_g     = texMetaRead.GatherBlue(sMetaRead, gather_uv);
    const float4 ph_g      = texHistRead.GatherAlpha(sHistRead, gather_uv);
    const float4 pv4       = float4(pv_g.w,  pv_g.z,  pv_g.x,  pv_g.y);
    const float4 pa4       = float4(pa_g.w,  pa_g.z,  pa_g.x,  pa_g.y);
    const float4 pm2_4     = float4(pm2_g.w, pm2_g.z, pm2_g.x, pm2_g.y);
    const float4 ph4       = float4(ph_g.w,  ph_g.z,  ph_g.x,  ph_g.y);

    // Predict each corner's depth on the local tangent plane so grazing slopes never fail the depth gate.
    const float4 dx4      = float4(-prev_frac.x, 1.0f - prev_frac.x, -prev_frac.x, 1.0f - prev_frac.x);
    const float4 dy4      = float4(-prev_frac.y, -prev_frac.y, 1.0f - prev_frac.y, 1.0f - prev_frac.y);
    const float4 ez4      = expected_z + gx * dx4 + gy * dy4;
    const float4 r4       = abs(pv4 - ez4) / max(expected_z, 1e-3f);
    const float4 depth_w4 = (1.0f - smoothstep(gate_lo.xxxx, gate_hi.xxxx, r4)) * float4(pv4 < g_ssao_sky_threshold);

    if (dot(depth_w4, 1.0f.xxxx) <= 0.0f)
    {
        return h;
    }

    const int2  max_prev    = int2(prev_size) - 1;
    const int2  nearest_px  = clamp(int2(round(prev_px)), int2(0, 0), max_prev);
    const float nearest_dot = dot(previous_world_normal(nearest_px), normal_world);
    float4      normal_w4   = 1.0f.xxxx;
    if (nearest_dot < 0.90f)
    {
        normal_w4 = 0.0f;
        [unroll]
        for (uint tap = 0u; tap < 4u; ++tap)
        {
            if (depth_w4[tap] > 0.0f)
            {
                int2   p      = clamp(prev_base + int2(tap & 1u, tap >> 1u), int2(0, 0), max_prev);
                float3 prev_n = previous_world_normal(p);
                normal_w4[tap] = smoothstep(0.60f, 0.88f, dot(prev_n, normal_world));
            }
        }
    }

    const float4 w4         = spatial4 * depth_w4 * normal_w4;
    const float  weight_sum = dot(w4, 1.0f.xxxx);

    h.accept = smoothstep(0.15f, 0.65f, weight_sum);
    if (h.accept > 0.0f)
    {
        h.weights   = w4 / weight_sum;
        h.vis       = dot(ph4,   h.weights);
        h.m2        = dot(pm2_4, h.weights);
        h.age       = dot(pa4,   h.weights) * g_history_max_frames;
        h.gather_uv = gather_uv;
    }
    return h;
}

#define TILE_DIM 10
#define TILE_N   (TILE_DIM * TILE_DIM)
groupshared float  g_tile_visibility[TILE_N];
groupshared float  g_tile_depth[TILE_N];
groupshared float3 g_tile_normal[TILE_N];
groupshared float3 g_tile_bent[TILE_N];
groupshared float4 g_tile_mover[16];
groupshared uint   gs_tile_has_geo;

[numthreads(8, 8, 1)]
void main(uint3 thread_id : SV_DispatchThreadID, uint3 group_thread_id : SV_GroupThreadID)
{
    const int2  out_size    = int2(resolution.xy);
    const uint2 group_base  = thread_id.xy - group_thread_id.xy;
    const int2  tile_origin = int2(group_base) - 1;
    const uint  tile_index  = group_thread_id.y * 8u + group_thread_id.x;
    const int2  clamped_px  = min(int2(thread_id.xy), out_size - 1);

    if (tile_index == 0u)
    {
        gs_tile_has_geo = 0u;
    }
    GroupMemoryBarrierWithGroupSync();

    const float4 geom_self = texGeom.Load(int3(clamped_px, 0));
    const float  z_self    = geom_view_depth(geom_self);
    if (z_self < g_ssao_sky_threshold)
    {
        InterlockedOr(gs_tile_has_geo, 1u);
    }
    GroupMemoryBarrierWithGroupSync();

    if (gs_tile_has_geo == 0u)
    {
        if (all(int2(thread_id.xy) < out_size))
        {
            outHist[thread_id.xy] = float4(0.0f, 0.0f, 0.0f, 1.0f);
            outMeta[thread_id.xy] = float4(g_ssao_sky_depth, 1.0f, 1.0f, 0.0f);
        }
        return;
    }

    uint2 vel_size;
    texVelocity.GetDimensions(vel_size.x, vel_size.y);
    const float4 unproj = unproject_terms();

    for (uint i = tile_index; i < TILE_N; i += 64u)
    {
        const int2   tile_pixel = clamp(tile_origin + int2(i % TILE_DIM, i / TILE_DIM), int2(0, 0), out_size - 1);
        const float4 tile_ao    = texRaw.Load(int3(tile_pixel, 0));
        const float4 tile_g     = texGeom.Load(int3(tile_pixel, 0));
        g_tile_visibility[i]    = tile_ao.w;
        g_tile_bent[i]          = tile_ao.xyz;
        g_tile_depth[i]         = geom_view_depth(tile_g);
        g_tile_normal[i]        = current_world_normal(tile_g.xyz);
    }
    if (tile_index < 16u)
    {
        if (prev_proj_info.w > 0.5f && options.z < 0.5f)
        {
            const int2  mover_center = min(int2(group_base) + 4, out_size - 1);
            const float center_z     = geom_view_depth(texGeom.Load(int3(mover_center, 0)));
            const float mover_z      = center_z < g_ssao_sky_threshold ? center_z : z_self;
            g_tile_mover[tile_index] = moving_occluder_tap(mover_center, tile_index, out_size, mover_z, unproj, vel_size);
        }
        else
        {
            g_tile_mover[tile_index] = float4(0.0f, 0.0f, 0.0f, 4.0f);
        }
    }
    GroupMemoryBarrierWithGroupSync();

    if (tile_index == 0u)
    {
        float4 acc = g_tile_mover[0];
        [unroll]
        for (uint k = 1u; k < 16u; ++k)
        {
            float4 tap = g_tile_mover[k];
            acc = float4(acc.xyz + tap.xyz, min(acc.w, tap.w));
        }
        g_tile_mover[0] = acc;
    }
    GroupMemoryBarrierWithGroupSync();

    const float4 mover = g_tile_mover[0];
    if (any(int2(thread_id.xy) >= out_size))
    {
        return;
    }

    const uint2  pixel      = thread_id.xy;
    const float2 uv         = (float2(pixel) + 0.5f) * resolution.zw;
    const float  view_z     = z_self;
    const int2   center     = int2(pixel) - tile_origin;
    const int    center_idx = center.y * TILE_DIM + center.x;
    const float3 normal_w   = g_tile_normal[center_idx];

    if (view_z >= g_ssao_sky_threshold)
    {
        outHist[pixel] = float4(0.0f, 0.0f, 0.0f, 1.0f);
        outMeta[pixel] = float4(g_ssao_sky_depth, 1.0f, 1.0f, 0.0f);
        return;
    }

    const float depth_scale = 1.0f / max(view_z, 1e-3f);

    // Min-slope screen-space depth gradient so the 3x3 neighborhood and history fetch stay locked onto sloped surfaces.
    const float zxp = g_tile_depth[center_idx + 1];
    const float zxn = g_tile_depth[center_idx - 1];
    const float zyp = g_tile_depth[center_idx + TILE_DIM];
    const float zyn = g_tile_depth[center_idx - TILE_DIM];
    const float gx  = abs(zxp - view_z) < abs(view_z - zxn) ? (zxp - view_z) : (view_z - zxn);
    const float gy  = abs(zyp - view_z) < abs(view_z - zyn) ? (zyp - view_z) : (view_z - zyn);

    const float  raw_vis  = g_tile_visibility[center_idx];
    const float3 raw_bent = g_tile_bent[center_idx];

    float  cur_sum  = 0.0f;
    float  cur_sum2 = 0.0f;
    float  cur_wsum = 0.0f;
    float  v_min    = raw_vis;
    float  v_max    = raw_vis;
    float3 bent_sum = 0.0f;
    float3 bent_min = raw_bent;
    float3 bent_max = raw_bent;

    [unroll]
    for (int dy = -1; dy <= 1; ++dy)
    {
        [unroll]
        for (int dx = -1; dx <= 1; ++dx)
        {
            const uint   cache_index = (center.y + dy) * TILE_DIM + center.x + dx;
            const float  ao_n        = g_tile_visibility[cache_index];
            const float  z_pred      = view_z + gx * float(dx) + gy * float(dy);
            const float  r_n         = abs(g_tile_depth[cache_index] - z_pred) * depth_scale;
            const float  n_dot       = saturate(dot(normal_w, g_tile_normal[cache_index]));
            const float  surface_w   = (1.0f - smoothstep(0.015f, 0.08f, r_n)) * exp2(-14.0f * (1.0f - n_dot));
            const float  kernel_w    = float((2 - abs(dx)) * (2 - abs(dy)));
            const float  w_n         = surface_w * kernel_w;
            const float3 bent        = g_tile_bent[cache_index];
            if (surface_w > 0.1f)
            {
                v_min    = min(v_min, ao_n);
                v_max    = max(v_max, ao_n);
                bent_min = min(bent_min, bent);
                bent_max = max(bent_max, bent);
            }
            bent_sum += bent * w_n;
            cur_sum  += ao_n * w_n;
            cur_sum2 += ao_n * ao_n * w_n;
            cur_wsum += w_n;
        }
    }

    const float  inv_wsum      = cur_wsum > 1e-4f ? rcp(cur_wsum) : 0.0f;
    const float  spatial_vis   = cur_wsum > 1e-4f ? cur_sum  * inv_wsum : raw_vis;
    const float  spatial_m2    = cur_wsum > 1e-4f ? cur_sum2 * inv_wsum : raw_vis * raw_vis;
    const float  spatial_var   = max(spatial_m2 - spatial_vis * spatial_vis, 0.0f);
    const float  spatial_sigma = sqrt(spatial_var);
    const float3 spatial_bent  = cur_wsum > 1e-4f ? bent_sum * inv_wsum : raw_bent;

    const float3 prev_camera      = camera_previous(uv, view_z, unproj);
    const float2 velocity_matrix  = prev_camera.xy - uv;
    const float4 vel_sample       = velocity_buffer_sample(int2(pixel), uv, view_z, vel_size);
    const bool   has_object_depth = vel_sample.w > 0.5f && vel_sample.z > 0.0f && vel_sample.z < g_ssao_sky_threshold;
    const float2 velocity_raw     = vel_sample.w > 0.5f ? vel_sample.xy : velocity_matrix;
    const float  prev_expected_z  = has_object_depth ? vel_sample.z : prev_camera.z;

    const float  vel_disagree_px = length((velocity_raw - velocity_matrix) * resolution.xy);
    const float  dyn_blend       = smoothstep(0.4f, 0.8f, vel_disagree_px);
    const float2 surface_vel     = lerp(velocity_matrix, velocity_raw, dyn_blend);

    const float2 mover_vel   = mover.z > 0.0f ? mover.xy / mover.z : 0.0f.xx;
    const float  mover_apart = smoothstep(0.4f, 0.8f, length((mover_vel - velocity_raw) * resolution.xy));
    const float  mover_near  = saturate(mover.z) * (1.0f - dyn_blend) * mover_apart;
    const float2 velocity    = lerp(surface_vel, mover_vel, mover_near);
    const float  mover_close = mover.w < 0.5f ? mover_near : 0.0f;
    const float2 prev_uv     = uv + velocity;

    const float vel_px       = length(velocity * resolution.xy);
    const bool  too_fast     = vel_px > 96.0f;
    const bool  skip_history = options.z > 0.5f;

    const float3 view_pos      = float3((uv * unproj.xy + unproj.zw) * view_z, view_z);
    const float3 view_dir      = normalize(-view_pos);
    const float  n_dot_v       = saturate(abs(dot(safe_normal(geom_self.xyz), view_dir)));
    const float  grazing_slack = (1.0f - n_dot_v) * 0.012f;

    float  blend_current = 1.0f;
    float  hist_vis      = spatial_vis;
    float  hist_m2       = spatial_m2;
    float3 hist_bent     = spatial_bent;
    float  new_age       = 1.0f;

    if (!skip_history && !too_fast)
    {
        const float vel_slack = has_object_depth ? 0.0f : saturate(vel_px / 32.0f) * 0.015f;
        const float gate_lo   = 0.008f + grazing_slack + vel_slack;
        const float gate_hi   = 0.032f + grazing_slack * 3.0f + vel_slack * 4.0f;

        history_tap history = fetch_history(prev_uv, resolution.xy, prev_expected_z, gx, gy, normal_w, gate_lo, gate_hi);
        if (mover_near > 0.0f)
        {
            const history_tap surface_history = fetch_history(uv + surface_vel, resolution.xy, prev_expected_z, gx, gy, normal_w, gate_lo, gate_hi);
            const float       trail_margin    = surface_history.vis < history.vis ? (spatial_sigma + 0.02f) * mover_close : 0.0f;
            if (surface_history.accept > 0.0f && (history.accept <= 0.0f || abs(surface_history.vis - spatial_vis) + trail_margin < abs(history.vis - spatial_vis)))
            {
                history = surface_history;
            }
        }

        const float depth_accept = history.accept;
        if (depth_accept > 0.0f)
        {
            const float prev_age = history.age;
            const float raw_hist = history.vis;

            const float motion_trust      = smoothstep(2.0f, 8.0f, vel_px);
            const float fast_trust        = smoothstep(10.0f, 44.0f, vel_px);
            const float release_gate      = max(motion_trust, mover_near);
            const float aabb_strength_vel = max(smoothstep(6.0f, 28.0f, vel_px), mover_near);
            const float age_conf          = saturate(prev_age / 8.0f) * (1.0f - max(fast_trust, mover_near));
            const float aabb_strength     = aabb_strength_vel * (1.0f - age_conf);

            const float var_half        = max(spatial_sigma * 2.0f, (v_max - v_min) * 0.5f);
            const float clamp_lo_base   = min(v_min, spatial_vis - var_half);
            const float clamp_hi_base   = max(v_max, spatial_vis + var_half);
            const float clamp_margin    = 0.03f + (1.0f - aabb_strength) * (var_half + 0.06f);
            const float clamp_margin_lo = lerp(clamp_margin, 0.0f, release_gate);
            const float clamped         = clamp(raw_hist, clamp_lo_base - clamp_margin_lo, clamp_hi_base + clamp_margin);

            const float clip_lo     = lerp(0.06f, 0.22f, saturate(var_half * 2.0f));
            const float clip_hi     = clip_lo + 0.16f;
            const float clip_amount = abs(raw_hist - clamped);
            const float trust       = 1.0f - smoothstep(clip_lo, clip_hi, clip_amount);

            const float fast_max_age     = lerp(6.0f, 18.0f, has_object_depth ? depth_accept * trust : 0.0f);
            const float max_age          = min(lerp(g_history_max_frames, fast_max_age, fast_trust), lerp(lerp(g_history_max_frames, 8.0f, mover_near), 2.0f, mover_close));
            const float eff_trust        = lerp(1.0f, trust, aabb_strength);
            const float occluder_release = release_gate * max(smoothstep(0.03f, 0.10f, spatial_vis - raw_hist - var_half), smoothstep(0.01f, 0.04f, v_min - raw_hist));
            const float eff_accept       = depth_accept * eff_trust * (1.0f - occluder_release);

            new_age  = 1.0f + min(prev_age, max_age - 1.0f) * eff_accept;
            hist_vis = clamped;
            hist_m2  = history.m2;

            const float4 br_g = texHistRead.GatherRed(sHistRead, history.gather_uv);
            const float4 bg_g = texHistRead.GatherGreen(sHistRead, history.gather_uv);
            const float4 bb_g = texHistRead.GatherBlue(sHistRead, history.gather_uv);
            const float3 previous_bent = float3(
                dot(float4(br_g.w, br_g.z, br_g.x, br_g.y), history.weights),
                dot(float4(bg_g.w, bg_g.z, bg_g.x, bg_g.y), history.weights),
                dot(float4(bb_g.w, bb_g.z, bb_g.x, bb_g.y), history.weights));
            const float bent_margin = lerp(0.18f, 0.05f, aabb_strength);
            hist_bent = clamp(previous_bent, bent_min - bent_margin, bent_max + bent_margin);

            blend_current = rcp(new_age);
        }
    }

    const float  prefilter_w = saturate(1.0f - (new_age - 1.0f) / 3.0f);
    const float  cur_vis     = lerp(raw_vis,  spatial_vis,  prefilter_w);
    const float  cur_m2      = lerp(raw_vis * raw_vis, spatial_m2, prefilter_w);
    const float3 cur_bent    = lerp(raw_bent, spatial_bent, prefilter_w);

    const float  resolved_ao   = saturate(lerp(hist_vis,  cur_vis,  blend_current));
    const float  resolved_m2   = saturate(lerp(hist_m2,   cur_m2,   blend_current));
    const float3 resolved_bent = lerp(hist_bent, cur_bent, blend_current);

    const float temporal_var = max(resolved_m2 - resolved_ao * resolved_ao, 0.0f);
    const float var_blend    = saturate((new_age - 1.0f) / 4.0f);
    const float out_var      = lerp(max(spatial_var, temporal_var), temporal_var, var_blend);

    outHist[pixel] = float4(resolved_bent, resolved_ao);
    outMeta[pixel] = float4(view_z, saturate(new_age / g_history_max_frames), resolved_m2, out_var);
}
