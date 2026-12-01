/**********************************************************************
Copyright (c) 2021 Advanced Micro Devices, Inc. All rights reserved.

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.
********************************************************************/
#include "ssr_common.hlsli"

// Inputs
Texture2D<float> g_depth_buffer							: register(t0, space0);
Texture2D<float4> g_roughness						        : register(t1, space0);
Texture2D<float4> g_normal							    : register(t2, space0);
Texture2D<float> g_depth_buffer_history					: register(t3, space0);
Texture2D<float4> g_roughness_history				        : register(t4, space0);
Texture2D<float4> g_normal_history					    : register(t5, space0);

Texture2D<float4> g_in_radiance					        : register(t6, space0);
Texture2D<float4> g_radiance_history				        : register(t7, space0);
Texture2D<float4> g_motion_vector				        : register(t8, space0);

Texture2D<float4> g_average_radiance_history		        : register(t9, space0);
Texture2D<float> g_variance_history		                : register(t10, space0);
Texture2D<float> g_sample_count_history			        : register(t11, space0);
Texture2D<float2> g_blue_noise_texture                   : register(t12, space0);

// Samplers
SamplerState g_linear_sampler                            : register(s0, space0);

// Outputs
RWTexture2D<float4> g_out_reprojected_radiance		    : register(u0, space1);
RWTexture2D<float4> g_out_average_radiance	            : register(u1, space1);
RWTexture2D<float> g_out_variance		                : register(u2, space1);
RWTexture2D<float> g_out_sample_count		            : register(u3, space1);


float FFX_DNSR_Reflections_GetRandom(int2 pixel_coordinate) { return frac(g_blue_noise_texture.Load(int3(pixel_coordinate.xy % 128, 0)).x + (g_frame_index & 255)*1.61803398875); }
float FFX_DNSR_Reflections_LoadDepth(int2 pixel_coordinate) { return g_depth_buffer.Load(int3(pixel_coordinate, 0)); }
float FFX_DNSR_Reflections_LoadDepthHistory(int2 pixel_coordinate) { if (g_history_valid == 0) return 1; return g_depth_buffer_history.Load(int3(pixel_coordinate, 0)); }
float FFX_DNSR_Reflections_SampleDepthHistory(float2 uv) { if (g_history_valid == 0) return 1; return g_depth_buffer_history.SampleLevel(g_linear_sampler, uv, 0.0f); }
min16float3 FFX_DNSR_Reflections_LoadRadiance(int2 pixel_coordinate) { return (min16float3)g_in_radiance.Load(int3(pixel_coordinate, 0)).xyz; }
min16float3 FFX_DNSR_Reflections_LoadRadianceHistory(int2 pixel_coordinate) { return (min16float3)g_radiance_history.Load(int3(pixel_coordinate, 0)).xyz; }
min16float3 FFX_DNSR_Reflections_SampleRadianceHistory(float2 uv) { return (min16float3)g_radiance_history.SampleLevel(g_linear_sampler, uv, 0.0f).xyz; }
min16float FFX_DNSR_Reflections_SampleNumSamplesHistory(float2 uv) { if (g_history_valid == 0) return 0; return (min16float)g_sample_count_history.SampleLevel(g_linear_sampler, uv, 0.0f).x; }
min16float3 FFX_DNSR_Reflections_LoadWorldSpaceNormal(int2 pixel_coordinate) { return WorldNormal(g_normal.Load(int3(clamp(pixel_coordinate, 0, int2(g_buffer_dimensions)-1), 0)).xyz, false); }
min16float3 FFX_DNSR_Reflections_LoadWorldSpaceNormalHistory(int2 pixel_coordinate) { return WorldNormal(g_normal_history.Load(int3(clamp(pixel_coordinate, 0, int2(g_buffer_dimensions)-1), 0)).xyz, true); }
min16float3 FFX_DNSR_Reflections_SampleWorldSpaceNormalHistory(float2 uv) { return WorldNormal(g_normal_history.SampleLevel(g_linear_sampler, uv, 0.0f).xyz, true); }
min16float FFX_DNSR_Reflections_LoadRoughness(int2 pixel_coordinate) { return (min16float)g_roughness.Load(int3(clamp(pixel_coordinate, 0, int2(g_buffer_dimensions)-1), 0)).a; }
min16float FFX_DNSR_Reflections_SampleRoughnessHistory(float2 uv) { return (min16float)g_roughness_history.SampleLevel(g_linear_sampler, uv, 0.0f).a; }
min16float FFX_DNSR_Reflections_LoadRoughnessHistory(int2 pixel_coordinate) { return (min16float)g_roughness_history.Load(int3(clamp(pixel_coordinate, 0, int2(g_buffer_dimensions)-1), 0)).a; }
float2 FFX_DNSR_Reflections_LoadMotionVector(int2 pixel_coordinate) {
    uint mw, mh;
    g_motion_vector.GetDimensions(mw, mh);
    float2 uv = (pixel_coordinate + .5) * g_inv_buffer_dimensions;
    int2 mvCoord = clamp(int2(uv * float2(mw, mh)), int2(0, 0), int2(mw, mh) - 1);
    float4 motion = g_motion_vector.Load(int3(mvCoord, 0));
    if (g_history_valid == 0) return float2(2, 2);
    if (g_projection.w > 1.5)
    {
        float prevDepthExpected = motion.z * g_temporal_controls.y;
        float2 mv;
        if (motion.w == 0)
        {
            if (g_temporal_controls.z < 0.5) return float2(2, 2);
            mv = g_jitter_uv.xy - g_jitter_uv.zw;
            prevDepthExpected = FFX_DNSR_Reflections_GetLinearDepth(uv, g_depth_buffer.Load(int3(pixel_coordinate, 0)));
        }
        else
        {
            mv = motion.xy + g_jitter_uv.xy - g_jitter_uv.zw;
        }
        float2 previousUV = uv - mv;
        if (any(previousUV <= 0) || any(previousUV >= 1)) return float2(2, 2);
        float previousZ = FFX_DNSR_Reflections_GetLinearDepth(previousUV, g_depth_buffer_history.SampleLevel(g_linear_sampler, previousUV, 0));
        if (abs(previousZ - prevDepthExpected) > max(.12, prevDepthExpected * .06)) return float2(2, 2);
        return mv;
    }
    if (motion.w == 0) return float2(-2,-2);
    float2 delta = -motion.xy + g_jitter_uv.zw - g_jitter_uv.xy;
    float2 previousUV = uv + delta;
    float previousZ = FFX_DNSR_Reflections_GetLinearDepth(previousUV, g_depth_buffer_history.SampleLevel(g_linear_sampler, previousUV, 0));
    // The velocity buffer's previous view depth distinguishes newly visible surfaces.
    if (abs(previousZ-motion.z) > max(.05,motion.z*.02)) return float2(-2,-2);
    return delta;
}
min16float3 FFX_DNSR_Reflections_SamplePreviousAverageRadiance(float2 uv) { return (min16float3)g_average_radiance_history.SampleLevel(g_linear_sampler, uv, 0.0f).xyz; }
min16float FFX_DNSR_Reflections_SampleVarianceHistory(float2 uv) { return (min16float)g_variance_history.SampleLevel(g_linear_sampler, uv, 0.0f).x; }
min16float FFX_DNSR_Reflections_LoadRayLength(int2 pixel_coordinate) { return (min16float)g_in_radiance.Load(int3(pixel_coordinate, 0)).w; }
static float4 s_reproj_radiance = 0;
static float s_reproj_samples = 0;

void FFX_DNSR_Reflections_StoreRadianceReprojected(int2 pixel_coordinate, min16float3 value) { s_reproj_radiance = float4(value, 0); if (all(pixel_coordinate < int2(g_buffer_dimensions))) g_out_reprojected_radiance[pixel_coordinate] = s_reproj_radiance; }
void FFX_DNSR_Reflections_StoreAverageRadiance(int2 pixel_coordinate, min16float3 value) { g_out_average_radiance[pixel_coordinate] = float4(value, 0); }
void FFX_DNSR_Reflections_StoreVariance(int2 pixel_coordinate, min16float value) { if (all(pixel_coordinate < int2(g_buffer_dimensions))) g_out_variance[pixel_coordinate] = value; }
void FFX_DNSR_Reflections_StoreNumSamples(int2 pixel_coordinate, min16float value) { s_reproj_samples = value; if (all(pixel_coordinate < int2(g_buffer_dimensions))) g_out_sample_count[pixel_coordinate] = value; }
#include "../../../third_party/fidelityfx/ffx_denoiser_reflections_reproject.h"

groupshared uint g_tile_glossy;

[numthreads(8, 8, 1)]
void main(uint lane : SV_GroupIndex, uint2 group : SV_GroupID) {
    uint2 local = FFX_DNSR_Reflections_RemapLane8x8(lane);
    uint2 pixel = group * 8 + local;
    if (lane == 0) g_tile_glossy = 0;
    GroupMemoryBarrierWithGroupSync();
    bool in_bounds = all(pixel < g_buffer_dimensions);
    bool is_glossy = in_bounds && FFX_DNSR_Reflections_IsGlossyReflection(FFX_DNSR_Reflections_LoadRoughness(int2(pixel)));
    if (is_glossy) InterlockedOr(g_tile_glossy, 1u);
    GroupMemoryBarrierWithGroupSync();
    if (g_tile_glossy == 0u)
    {
        if (in_bounds)
        {
            g_out_reprojected_radiance[pixel] = 0;
            g_out_variance[pixel] = 0;
            g_out_sample_count[pixel] = 0;
        }
        if (lane == 0)
            g_out_average_radiance[group] = 0;
        return;
    }
    FFX_DNSR_Reflections_Reproject(pixel, local, g_buffer_dimensions, g_temporal_stability_factor, 32);
    if (g_projection.w > 1.5 && is_glossy)
    {
        float2 mv = FFX_DNSR_Reflections_LoadMotionVector(int2(pixel));
        float2 prevUV = (pixel + .5) * g_inv_buffer_dimensions - mv;
        float n = s_reproj_samples;
        float prevConf = (g_history_valid != 0 && n > 1.01 && all(prevUV > 0) && all(prevUV < 1))
            ? saturate(g_radiance_history.SampleLevel(g_linear_sampler, prevUV, 0).w) : 0.0;
        s_reproj_radiance.w = prevConf;
        g_out_reprojected_radiance[pixel] = s_reproj_radiance;
    }
    if (g_temporal_controls.x != 0 && in_bounds)
    {
        uint mw, mh;
        g_motion_vector.GetDimensions(mw, mh);
        float2 puv = (pixel + .5) * g_inv_buffer_dimensions;
        int2 mvCoord = clamp(int2(puv * float2(mw, mh)), int2(0, 0), int2(mw, mh) - 1);
        float4 motion = g_motion_vector.Load(int3(mvCoord, 0));
        float2 uv = puv - motion.xy + g_jitter_uv.zw - g_jitter_uv.xy;
        bool valid = g_history_valid != 0 && motion.w != 0 && motion.z > 0 && all(uv > 0) && all(uv < 1);
        float previousZ = g_projection.z / max(1 - g_depth_buffer_history.SampleLevel(g_linear_sampler, uv, 0), 1e-7);
        valid = valid && abs(previousZ - motion.z) < max(.03, motion.z * .015);
        if (!valid)
        {
            s_reproj_radiance = 0;
            s_reproj_samples = 1;
            g_out_reprojected_radiance[pixel] = 0;
            g_out_sample_count[pixel] = 1;
            g_out_variance[pixel] = 1;
        }
        else
        {
            // Clamp history only against the current receiver's radiance neighborhood.
            float3 low = g_in_radiance.Load(int3(pixel, 0)).rgb, high = low;
            float z = g_depth_buffer.Load(int3(pixel, 0));
            [unroll] for (int y = -1; y <= 1; ++y)
            [unroll] for (int x = -1; x <= 1; ++x)
            {
                int2 q = clamp(int2(pixel) + int2(x, y), 0, int2(g_buffer_dimensions) - 1);
                if (abs(g_depth_buffer.Load(int3(q, 0)) - z) > .001) continue;
                float3 tap = g_in_radiance.Load(int3(q, 0)).rgb;
                low = min(low, tap); high = max(high, tap);
            }
            float3 margin = .02 + (high - low) * .25;
            s_reproj_radiance.rgb = clamp(s_reproj_radiance.rgb, low - margin, high + margin);
            g_out_reprojected_radiance[pixel] = s_reproj_radiance;
            float speed = length(motion.xy * g_buffer_dimensions);
            s_reproj_samples = min(s_reproj_samples, lerp(32, 4, saturate(speed / 24)));
            g_out_sample_count[pixel] = s_reproj_samples;
        }
    }
    // Direct dispatch also visits non-reflective pixels; define their history.
    if (in_bounds && !is_glossy) {
        g_out_reprojected_radiance[pixel] = 0;
        g_out_variance[pixel] = 0;
        g_out_sample_count[pixel] = 0;
    }
}
