// Spartan Engine CORTAO 3-pass variance-guided tangent-plane edge-stopping a-trous wavelet denoiser.
//   pass 0 (step = 1): full 3x3 cached in 10x10 LDS -> cancels 1px blue noise
//   pass 1 (step = 2): 4 axial taps (+/-2, 0), (0, +/-2) -> 7x7 coverage
//   pass 2 (step = 4): 4 diagonal taps (+/-3, +/-3) + bent normal resolve + g_ao_power -> float4(vis, bent_view)
static const float g_ao_power           = 1.40f;
static const float g_ssao_sky_threshold = 64512.0f;

Texture2D<float4> texIn   : register(t0, space0);
Texture2D<float4> texMeta : register(t1, space0);
Texture2D<float4> texGeom : register(t2, space0);

SamplerState sIn   : register(s0, space0);
SamplerState sMeta : register(s1, space0);
SamplerState sGeom : register(s2, space0);

RWTexture2D<float4> texOut : register(u0, space1);

cbuffer CortaoDenoiseParams : register(b0, space2)
{
    float4 projection;  // fx, fy, ox, oy
    float4 resolution;  // width, height, inv_w, inv_h
    uint4  pass_params; // x = step_size (1/2/4), y = final_pass (0/1), z = bent_enabled (0/1), w = 0
    float4 cam_right;
    float4 cam_up;
    float4 cam_forward;
};

float3 safe_normal(float3 n)
{
    float len2 = dot(n, n);
    return len2 > 1e-8f ? (n * rsqrt(len2)) : float3(0.0f, 0.0f, -1.0f);
}

float4 unproject_terms()
{
    float inv_x = 1.0f / projection.x;
    float inv_y = 1.0f / projection.y;
    return float4(2.0f * inv_x, -2.0f * inv_y, (-1.0f - projection.z) * inv_x, (1.0f - projection.w) * inv_y);
}

float3 view_position(float2 uv, float view_z, float4 unproj)
{
    float2 ray = uv * unproj.xy + unproj.zw;
    return float3(ray * view_z, view_z);
}

#define DENOISE_LDS_W 10
#define DENOISE_LDS_H 10
#define DENOISE_LDS_N (DENOISE_LDS_W * DENOISE_LDS_H)
groupshared float4 g_lds_ao[DENOISE_LDS_N];
groupshared float4 g_lds_normal_depth[DENOISE_LDS_N];
groupshared uint   gs_denoise_has_geo;

[numthreads(8, 8, 1)]
void main(uint3 thread_id : SV_DispatchThreadID, uint3 group_thread_id : SV_GroupThreadID, uint3 group_id : SV_GroupID)
{
    const int2 out_size   = int2(resolution.xy);
    const int2 max_coord  = out_size - 1;
    const uint thread_idx = group_thread_id.y * 8u + group_thread_id.x;
    const int  step       = max(int(pass_params.x), 1);
    const bool is_final   = pass_params.y != 0u;

    if (thread_idx == 0u)
    {
        gs_denoise_has_geo = 0u;
    }
    GroupMemoryBarrierWithGroupSync();

    const int2   c_clamped   = min(int2(thread_id.xy), max_coord);
    const float4 meta_self   = texMeta.Load(int3(c_clamped, 0));
    const bool   is_geo_self = meta_self.r < g_ssao_sky_threshold;
    if (is_geo_self)
    {
        InterlockedOr(gs_denoise_has_geo, 1u);
    }
    GroupMemoryBarrierWithGroupSync();

    if (gs_denoise_has_geo == 0u)
    {
        if (all(int2(thread_id.xy) <= max_coord))
        {
            texOut[thread_id.xy] = is_final ? float4(1.0f, 0.0f, 0.0f, -1.0f) : float4(0.0f, 0.0f, 0.0f, 1.0f);
        }
        return;
    }

    if (step == 1)
    {
        const int2 tile_origin = int2(group_id.xy) * 8 - 1;
        for (uint i = thread_idx; i < DENOISE_LDS_N; i += 64u)
        {
            const int2 scoord     = clamp(tile_origin + int2(i % DENOISE_LDS_W, i / DENOISE_LDS_W), int2(0, 0), max_coord);
            g_lds_ao[i]           = texIn.Load(int3(scoord, 0));
            g_lds_normal_depth[i] = float4(safe_normal(texGeom.Load(int3(scoord, 0)).xyz), texMeta.Load(int3(scoord, 0)).r);
        }
        GroupMemoryBarrierWithGroupSync();
    }

    const int2 c = int2(thread_id.xy);
    if (any(c > max_coord))
    {
        return;
    }

    if (!is_geo_self)
    {
        float3 n_sky = safe_normal(texGeom.Load(int3(c, 0)).xyz);
        texOut[c] = is_final ? float4(1.0f, n_sky) : float4(0.0f, 0.0f, 0.0f, 1.0f);
        return;
    }

    const int    lds_center_idx = (int(group_thread_id.y) + 1) * DENOISE_LDS_W + (int(group_thread_id.x) + 1);
    const float4 ao_c           = step == 1 ? g_lds_ao[lds_center_idx] : texIn.Load(int3(c, 0));
    const float  z_c            = meta_self.r;
    const float  age_norm       = meta_self.g;
    const float  var_c          = meta_self.a;
    const float3 nv_c           = step == 1 ? g_lds_normal_depth[lds_center_idx].xyz : safe_normal(texGeom.Load(int3(c, 0)).xyz);

    const float2 inv_size = resolution.zw;
    const float4 unproj   = unproject_terms();
    const float2 uv_c     = (float2(c) + 0.5f) * inv_size;
    const float3 pos_v_c  = view_position(uv_c, z_c, unproj);

    const float noisy           = saturate(1.0f - age_norm);
    const float pixel_world     = z_c * abs(unproj.y) * inv_size.y;
    const float effective_step  = step == 4 ? 3.5f : float(step);
    const float sigma_plane     = max(pixel_world * effective_step * 2.5f, 0.012f * z_c);
    const float inv_sigma_plane = rcp(max(sigma_plane, 1e-4f));

    const float sigma_n = lerp(16.0f, 9.0f, noisy);

    const float step_decay = step == 1 ? 1.0f : (step == 2 ? 0.80f : 0.60f);
    const float sigma_v    = sqrt(max(var_c, 1e-6f));
    const float phi_v      = lerp(2.6f, 5.0f, noisy) * step_decay;
    const float vis_floor  = lerp(0.045f, 0.14f, noisy) * step_decay;
    const float inv_phi_v  = rcp(max(phi_v * sigma_v + vis_floor, 1e-4f));

    const float center_w = step == 1
        ? lerp(3.5f, 1.5f, saturate(noisy + sigma_v * 2.0f))
        : lerp(2.5f, 1.2f, saturate(noisy + sigma_v * 2.0f));
    float4      sum      = ao_c * center_w;
    float       wsum     = center_w;

    if (step == 1)
    {
        static const int2 offsets8[8] =
        {
            int2(-1, -1), int2(0, -1), int2(1, -1),
            int2(-1,  0),              int2(1,  0),
            int2(-1,  1), int2(0,  1), int2(1,  1)
        };
        static const float weights8[8] =
        {
            1.0f, 2.0f, 1.0f,
            2.0f,       2.0f,
            1.0f, 2.0f, 1.0f
        };

        const int2 lds_c = int2(group_thread_id.xy) + 1;
        [unroll]
        for (int j = 0; j < 8; ++j)
        {
            const int2   off   = offsets8[j];
            const int    p_idx = (lds_c.y + off.y) * DENOISE_LDS_W + (lds_c.x + off.x);
            const float4 n_z   = g_lds_normal_depth[p_idx];
            if (n_z.w >= g_ssao_sky_threshold)
            {
                continue;
            }

            const float4 ao_q    = g_lds_ao[p_idx];
            const int2   q       = clamp(c + off, int2(0, 0), max_coord);
            const float2 uv_q    = (float2(q) + 0.5f) * inv_size;
            const float3 pos_v_q = view_position(uv_q, n_z.w, unproj);
            const float  plane_d = abs(dot(pos_v_q - pos_v_c, nv_c));

            const float e_z = plane_d * inv_sigma_plane;
            const float e_n = sigma_n * (1.0f - saturate(dot(n_z.xyz, nv_c)));
            const float e_v = abs(ao_q.w - ao_c.w) * inv_phi_v;
            const float w   = weights8[j] * exp2(-(e_z * e_z * 1.442695f + e_n + e_v));
            sum  += ao_q * w;
            wsum += w;
        }
    }
    else
    {
        static const int2 offsets_axial[4]    = { int2(-2,  0), int2(2,  0), int2( 0, -2), int2(0, 2) };
        static const int2 offsets_diagonal[4] = { int2(-3, -3), int2(3, -3), int2(-3,  3), int2(3, 3) };
        const float tap_weight                = step == 2 ? 2.0f : 1.5f;

        [unroll]
        for (int j = 0; j < 4; ++j)
        {
            const int2  off = step == 2 ? offsets_axial[j] : offsets_diagonal[j];
            const int2  q   = clamp(c + off, int2(0, 0), max_coord);
            const float z_q = texMeta.Load(int3(q, 0)).r;
            if (z_q >= g_ssao_sky_threshold)
            {
                continue;
            }

            const float4 ao_q = texIn.Load(int3(q, 0));
            const float3 nv_q = safe_normal(texGeom.Load(int3(q, 0)).xyz);

            const float2 uv_q    = (float2(q) + 0.5f) * inv_size;
            const float3 pos_v_q = view_position(uv_q, z_q, unproj);
            const float  plane_d = abs(dot(pos_v_q - pos_v_c, nv_c));

            const float e_z = plane_d * inv_sigma_plane;
            const float e_n = sigma_n * (1.0f - saturate(dot(nv_q, nv_c)));
            const float e_v = abs(ao_q.w - ao_c.w) * inv_phi_v;
            const float w   = tap_weight * exp2(-(e_z * e_z * 1.442695f + e_n + e_v));
            sum  += ao_q * w;
            wsum += w;
        }
    }

    const float4 filtered = sum / max(wsum, 1e-4f);
    if (is_final)
    {
        const float3 n_world    = safe_normal(cam_right.xyz * nv_c.x + cam_up.xyz * nv_c.y + cam_forward.xyz * nv_c.z);
        const float3 dir_world  = n_world * filtered.w + filtered.xyz;
        const float3 bent_world = (pass_params.z != 0u && dot(dir_world, n_world) > 1e-5f) ? normalize(dir_world) : n_world;
        float3       bent_view  = safe_normal(float3(dot(bent_world, cam_right.xyz), dot(bent_world, cam_up.xyz), dot(bent_world, cam_forward.xyz)));
        if (dot(bent_view, nv_c) <= 0.0f)
        {
            bent_view = nv_c;
        }
        const float visibility = pow(saturate(filtered.w), g_ao_power);
        texOut[c] = float4(visibility, bent_view);
    }
    else
    {
        texOut[c] = filtered;
    }
}
