float3 fresnel(float cosine, float3 f0)
{
    float u = 1.0 - saturate(cosine);
    float u2 = u * u;
    return f0 + (1.0 - f0) * (u2 * u2 * u);
}

float microfacet(float NoV, float NoL, float NoH, float perceptualRoughness)
{
    // Minimum width avoids singular highlights on original low-detail normals.
    float r = max(perceptualRoughness, 0.12);
    float a = r * r, a2 = a * a;
    float denominator = NoH * NoH * (a2 - 1) + 1;
    float D = a2 / (3.14159265359 * denominator * denominator);
    float visibility =
        0.5 /
        max(NoL * sqrt(NoV * NoV * (1 - a2) + a2) + NoV * sqrt(NoL * NoL * (1 - a2) + a2), 0.00001);
    return D * visibility;
}
