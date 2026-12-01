// Bend Studio / Days Gone shadow algorithm, configured like Spartan's implementation.
#define WAVE_SIZE 64
#define SAMPLE_COUNT 60
#define HARD_SHADOW_SAMPLES 0
#define FADE_OUT_SAMPLES 12
#define USE_HALF_PIXEL_OFFSET 1
#define USE_UV_PIXEL_BIAS 1
#include "bend_sss_gpu.hlsl"
Texture2D<float> sceneDepth : register(t0, space0);
SamplerState depthSampler : register(s0, space0);
RWTexture2D<float> visibility : register(u0, space1);

cbuffer Settings : register(b0, space2)
{
    float4 lightCoordinate;
    int4 waveOffset;
    float4 depthSettings; // inverse width/height, near, far
    float4 tuning;        // thickness, bilinear threshold, contrast, reserved
    int4 sampleSettings;  // count, hard samples, fade samples, flags
};
[numthreads(WAVE_SIZE, 1, 1)] void main(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID)
{
    DispatchParameters p;
    p.SetDefaults();
    p.BilinearThreshold = clamp(tuning.y, 0.0, 1.0);
    p.BilinearSamplingOffsetMode = (sampleSettings.w & 2) != 0;
    p.IgnoreEdgePixels = (sampleSettings.w & 1) != 0;
    p.SurfaceThickness = clamp(tuning.x, 0.0001, 0.1);
    p.ShadowContrast = clamp(tuning.z, 1.0, 100.0);
    p.UsePrecisionOffset = (sampleSettings.w & 4) != 0;
    // Bound every shared-memory read independently of CPU settings validation.
    p.SampleCount = clamp(sampleSettings.x, 4, SAMPLE_COUNT);
    p.HardShadowSamples = clamp(sampleSettings.y, 0, p.SampleCount);
    p.FadeOutSamples = clamp(sampleSettings.z, 0, p.SampleCount - p.HardShadowSamples);
    // No subgroup assumptions: all 64 threads cooperate through groupshared barriers.
    p.UseEarlyOut = false;
    p.LightCoordinate = lightCoordinate;
    p.WaveOffset = waveOffset.xy;
    p.InvDepthTextureSize = depthSettings.xy;
    p.NearDepthValue = depthSettings.z;
    p.FarDepthValue = depthSettings.w;
    p.ArraySliceIndex = 0;
    uint dw, dh;
    sceneDepth.GetDimensions(dw, dh);
    p.DepthTextureSize = int2(dw, dh);
    p.OutputTexture = visibility;
    WriteScreenSpaceShadow(p, sceneDepth, int3(group), int(thread.x));
}
