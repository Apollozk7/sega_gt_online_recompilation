#pragma once

#include <algorithm>
#include <cmath>

namespace sgt::host
{
// Native interpretation, not recovered Xbox material categories.
enum class PbrSurface
{
    Unknown,
    Paint,
    Glass,
    Rubber,
    Chrome,
    ReflectiveTrim,
    Plastic,
    Dielectric,
    Metal,
    Fabric,
    Leather,
    Carbon,
    Wood,
    Concrete,
    Asphalt,
    Vegetation,
    Water,
    Stone,
    Ceramic,
    WheelAtlas,
    Mixed,
    Count
};

// These are recovered authoring paths, independent of physical surface identity.
// Vertex-colored and unlit geometry retain their baked diffuse lighting; optional
// reviewed inference adds a separate specular response without the car light bank.
enum class MaterialLighting
{
    AuthoredLit,
    VertexColor,
    Unlit,
    Count
};

constexpr MaterialLighting material_lighting(bool lit, bool vertex_color)
{
    return lit            ? MaterialLighting::AuthoredLit
           : vertex_color ? MaterialLighting::VertexColor
                          : MaterialLighting::Unlit;
}

constexpr const char* material_lighting_name(MaterialLighting lighting)
{
    switch (lighting)
    {
    case MaterialLighting::AuthoredLit:
        return "authored lit / PBR";
    case MaterialLighting::VertexColor:
        return "authored vertex colour (preserved illumination)";
    case MaterialLighting::Unlit:
        return "authored unlit texture/material (preserved illumination)";
    default:
        return "unresolved lighting path";
    }
}

struct PbrMaterial
{
    PbrSurface surface = PbrSurface::Unknown;
    float roughness = 0.7f;
    float metallic = 0;
    float clear_coat = 0;
    float clear_coat_roughness = 0.1f;
};

constexpr const char* pbr_surface_name(PbrSurface surface)
{
    switch (surface)
    {
    case PbrSurface::Paint:
        return "paint";
    case PbrSurface::Glass:
        return "glass";
    case PbrSurface::Rubber:
        return "rubber";
    case PbrSurface::Chrome:
        return "chrome";
    case PbrSurface::ReflectiveTrim:
        return "reflective trim";
    case PbrSurface::Plastic:
        return "plastic";
    case PbrSurface::Metal:
        return "inferred metal";
    case PbrSurface::Fabric:
        return "inferred fabric";
    case PbrSurface::Leather:
        return "inferred leather";
    case PbrSurface::Carbon:
        return "inferred carbon composite";
    case PbrSurface::Wood:
        return "inferred wood";
    case PbrSurface::Concrete:
        return "inferred masonry/concrete";
    case PbrSurface::Asphalt:
        return "inferred asphalt";
    case PbrSurface::Vegetation:
        return "inferred vegetation";
    case PbrSurface::Water:
        return "inferred water";
    case PbrSurface::Stone:
        return "inferred stone/soil";
    case PbrSurface::Ceramic:
        return "inferred ceramic";
    case PbrSurface::WheelAtlas:
        return "inferred mixed wheel atlas";
    case PbrSurface::Mixed:
        return "inferred mixed dielectric atlas";
    case PbrSurface::Dielectric:
        return "generic dielectric (authored specular)";
    default:
        return "unknown";
    }
}

constexpr PbrMaterial pbr_preset(PbrSurface surface)
{
    switch (surface)
    {
    case PbrSurface::Paint:
        return {surface, 0.35f, 0, 1, 0.1f};
    case PbrSurface::Glass:
        return {surface, 0.05f, 0, 0, 0.1f};
    case PbrSurface::Rubber:
        return {surface, 0.85f, 0, 0, 0.1f};
    case PbrSurface::Chrome:
        return {surface, 0.12f, 1, 0, 0.1f};
    case PbrSurface::ReflectiveTrim:
        return {surface, 0.18f, 0.85f, 0, 0.1f};
    case PbrSurface::Plastic:
        return {surface, 0.55f, 0, 0, 0.1f};
    case PbrSurface::Dielectric:
        return {surface, 0.7f, 0, 0, 0.1f};
    default:
        return {};
    }
}

inline PbrMaterial classify_pbr_material(bool car, bool paint, unsigned reflection_role,
                                         PbrSurface override_surface = PbrSurface::Unknown,
                                         bool lit = false, float shininess = 1,
                                         float specular_strength = 0)
{
    if (override_surface != PbrSurface::Unknown)
        return pbr_preset(override_surface);
    // Match the original reflection-role precedence. Non-car surfaces need their own evidence.
    if (car && (paint || (reflection_role & 1)))
        return pbr_preset(PbrSurface::Paint);
    if (car && (reflection_role & 2))
        return pbr_preset(PbrSurface::Glass);
    // Role 4 is cubemapped bright trim (chrome bumpers, exhausts, mirrors, metallic bezels);
    // keep metallic chrome when specular is authored and soften matte/unlit trim otherwise.
    if (car && (reflection_role & 4))
    {
        auto material = pbr_preset(PbrSurface::ReflectiveTrim);
        if (lit && specular_strength <= 0.05f)
        {
            material.roughness = 0.32f;
            material.metallic = 0.35f;
        }
        return material;
    }
    // Only authored lit surfaces have usable albedo and normals. Baked track textures
    // retain their original illumination; applying the car light bank would double-light them.
    if (lit)
    {
        auto material = pbr_preset(PbrSurface::Dielectric);
        // Match the width of the authored Blinn-Phong lobe, without guessing metalness.
        const float exponent = std::isfinite(shininess) ? std::max(shininess, 0.f) : 0.f;
        material.roughness = specular_strength > 0
                                 ? std::clamp(std::pow(2.f / (exponent + 2.f), .25f), .25f, .9f)
                                 : .85f;
        return material;
    }
    return {};
}
} // namespace sgt::host
