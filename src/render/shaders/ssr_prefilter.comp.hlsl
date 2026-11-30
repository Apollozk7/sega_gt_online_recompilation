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
Texture2D<float> g_depth_buffer						: register(t0, space0);
Texture2D<float4> g_roughness						    : register(t1, space0);
Texture2D<float4> g_normal						    : register(t2, space0);
Texture2D<float4> g_average_radiance                 : register(t3, space0);
Texture2D<float4> g_in_radiance                      : register(t4, space0);
Texture2D<float> g_in_variance						: register(t5, space0);
Texture2D<float> g_in_sample_count					: register(t6, space0);

// Samplers
SamplerState g_linear_sampler                        : register(s0, space0);

// Outputs
RWTexture2D<float4> g_out_radiance                   : register(u0, space1);
RWTexture2D<float> g_out_variance                    : register(u1, space1);
RWTexture2D<float> g_out_sample_count                : register(u2, space1);


min16float3 FFX_DNSR_Reflections_SampleAverageRadiance(float2 uv) {
    return (min16float3)g_average_radiance.SampleLevel(g_linear_sampler, uv, 0.0f).xyz;
}

min16float FFX_DNSR_Reflections_LoadRoughness(int2 pixel_coordinate) {
    return (min16float)g_roughness.Load(int3(clamp(pixel_coordinate, 0, int2(g_buffer_dimensions)-1), 0)).a;
}

void FFX_DNSR_Reflections_LoadNeighborhood(
    int2 pixel_coordinate,
    out min16float3 radiance,
    out min16float variance,
    out min16float3 normal,
    out float depth,
    int2 screen_size) {
    
    radiance = (min16float3)g_in_radiance.Load(int3(pixel_coordinate, 0)).xyz;
    variance = (min16float)g_in_variance.Load(int3(pixel_coordinate, 0)).x;

    normal = WorldNormal(g_normal.Load(int3(clamp(pixel_coordinate, 0, int2(g_buffer_dimensions)-1), 0)).xyz, false);

    float2 uv = (pixel_coordinate.xy + (0.5f).xx) / float2(screen_size.xy);
    depth = FFX_DNSR_Reflections_GetLinearDepth(uv, g_depth_buffer.Load(int3(pixel_coordinate, 0)));
}

void FFX_DNSR_Reflections_StorePrefilteredReflections(int2 pixel_coordinate, min16float3 radiance, min16float variance) {
    if (all(pixel_coordinate < int2(g_buffer_dimensions))) g_out_radiance[pixel_coordinate] = radiance.xyzz;
    if (all(pixel_coordinate < int2(g_buffer_dimensions))) g_out_variance[pixel_coordinate] = variance.x;
}

#include "../../../third_party/fidelityfx/ffx_denoiser_reflections_prefilter.h"

groupshared uint g_tile_glossy;

[numthreads(8, 8, 1)]
void main(uint lane : SV_GroupIndex, uint2 group : SV_GroupID) {
    uint2 local = FFX_DNSR_Reflections_RemapLane8x8(lane);
    uint2 pixel = group * 8 + local;
    if (lane == 0) g_tile_glossy = 0;
    GroupMemoryBarrierWithGroupSync();
    bool in_bounds = all(pixel < g_buffer_dimensions);
    if (in_bounds && FFX_DNSR_Reflections_IsGlossyReflection(FFX_DNSR_Reflections_LoadRoughness(int2(pixel))))
        InterlockedOr(g_tile_glossy, 1u);
    GroupMemoryBarrierWithGroupSync();
    if (g_tile_glossy == 0u)
    {
        if (in_bounds)
        {
            g_out_radiance[pixel] = 0;
            g_out_variance[pixel] = 0;
        }
        return;
    }
    FFX_DNSR_Reflections_Prefilter(pixel, local, g_buffer_dimensions);
}
