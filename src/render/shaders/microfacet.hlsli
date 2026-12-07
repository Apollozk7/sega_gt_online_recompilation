float3 fresnel(float cosine, float3 f0)
{
    float u = 1.0 - saturate(cosine);
    float u2 = u * u;
    return f0 + (1.0 - f0) * (u2 * u2 * u);
}

// Karis / Lazarov analytic split-sum specular environment BRDF (scale, bias).
float2 envBrdfAB(float NoV, float roughness)
{
    const float4 c0 = float4(-1.0, -0.0275, -0.572, 0.022);
    const float4 c1 = float4(1.0, 0.0425, 1.04, -0.04);
    float4 r = roughness * c0 + c1;
    float a004 = min(r.x * r.x, exp2(-9.28 * NoV)) * r.x + r.y;
    return max(float2(-1.04, 1.04) * a004 + r.zw, 0.0);
}

float3 envBrdfApprox(float NoV, float roughness, float3 F0)
{
    float2 ab = envBrdfAB(NoV, roughness);
    return max(F0 * ab.x + ab.y, 0.0);
}

// Fdez-Aguera (2019) / Kulla-Conty multi-scattering energy compensation for rough surfaces.
float3 multiScatterEnergy(float3 F0, float2 dfg)
{
    float ess = max(dfg.x + dfg.y, 0.05);
    return 1.0 + F0 * (1.0 / ess - 1.0);
}

// Lagarde & de Rousiers (Frostbite) physical specular occlusion from ambient occlusion + roughness.
float specularOcclusion(float NoV, float ao, float roughness)
{
    return saturate(pow(NoV + ao, exp2(-16.0 * roughness - 1.0)) - 1.0 + ao);
}

// Trowbridge-Reitz GGX NDF * Height-Correlated Smith visibility term.
float microfacet(float NoV, float NoL, float NoH, float perceptualRoughness)
{
    // Allow crisp automotive clearcoat & chrome highlights while Tokuyoshi-Kaplanyan
    // geometric specular AA handles curved/distant aliasing cleanly.
    float r = max(perceptualRoughness, 0.045);
    float a = r * r;
    float a2 = a * a;
    float denominator = NoH * NoH * (a2 - 1.0) + 1.0;
    float D = a2 / (3.14159265359 * denominator * denominator);
    float visibility =
        0.5 /
        max(NoL * sqrt(NoV * NoV * (1.0 - a2) + a2) + NoV * sqrt(NoL * NoL * (1.0 - a2) + a2), 0.00001);
    return D * visibility;
}
