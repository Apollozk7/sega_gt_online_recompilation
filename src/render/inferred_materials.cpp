#include "render/inferred_materials.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <stdexcept>

namespace sgt::host
{
namespace
{
struct Profile
{
    unsigned texture;
    PbrSurface surface;
    float roughness, metallic, coat;
    unsigned confidence;
};

constexpr Profile profiles[]{
#include "render/inferred_materials.inc"
};
// The texture IDs are sparse. Store one-based registry positions so a miss
// stops at the first empty slot and never changes the immutable table.
constexpr size_t profile_slot_count = [] {
    size_t count = 1;
    while (count < 2 * std::size(profiles)) count *= 2;
    return count;
}();
static_assert(std::size(profiles) <= UINT16_MAX);
size_t profile_slot(unsigned texture)
{
    const uint32_t mixed = (texture ^ (texture >> 16)) * 0x9e3779b1u;
    return (mixed ^ (mixed >> 16)) & (profile_slot_count - 1);
}

const auto profile_slots = [] {
    std::array<uint16_t, profile_slot_count> slots{};
    for (size_t i = 0; i < std::size(profiles); ++i)
    {
        auto slot = profile_slot(profiles[i].texture);
        while (slots[slot]) slot = (slot + 1) % slots.size();
        slots[slot] = uint16_t(i + 1);
    }
    return slots;
}();

const Profile* find_profile(unsigned texture)
{
    auto slot = profile_slot(texture);
    while (const auto index = profile_slots[slot])
    {
        const auto& profile = profiles[index - 1];
        if (profile.texture == texture) return &profile;
        slot = (slot + 1) % profile_slots.size();
    }
    return nullptr;
}

enum class MaterialPart : uint8_t
{
    Unknown,
    Body,
    Wheel,
    Brake,
    Lamp
};

struct Part
{
    unsigned model;
    MaterialPart part;
};

constexpr Part parts[]{
#include "render/inferred_material_parts.inc"
};

constexpr auto part_by_model = [] {
    std::array<MaterialPart, parts[std::size(parts) - 1].model + 1> table{};
    for (const auto& p : parts) table[p.model] = p.part;
    return table;
}();

constexpr bool valid_registry()
{
    for (unsigned i = 0; i < std::size(profiles); ++i)
    {
        const auto& p = profiles[i];
        if ((i && p.texture <= profiles[i - 1].texture) || p.roughness < .04f || p.roughness > 1 ||
            p.metallic < 0 || p.metallic > 1 || p.coat < 0 || p.coat > 1 || !p.confidence ||
            p.confidence > 3)
            return false;
    }
    for (unsigned i = 1; i < std::size(parts); ++i)
        if (parts[i].model <= parts[i - 1].model)
            return false;
    return true;
}

static_assert(valid_registry());
} // namespace

InferredMaterial infer_pbr_material(const MaterialEvidence& mesh, PbrMaterial original)
{
    // Recovered paint/glass roles and explicit native metadata remain authoritative.
    if (mesh.pbr_surface != PbrSurface::Unknown || original.surface == PbrSurface::Paint ||
        original.surface == PbrSurface::Glass || original.surface == PbrSurface::Rubber)
        return {original, 0};
    const auto* profile = find_profile(mesh.texture);
    if (!profile || profile->surface == PbrSurface::Unknown)
        return {original, 0};
    if (original.surface == PbrSurface::ReflectiveTrim && profile->surface == PbrSurface::Mixed)
        return {original, 0};
    PbrMaterial value{profile->surface, profile->roughness, profile->metallic, profile->coat, .1f};
    unsigned confidence = profile->confidence;
    if (mesh.lit && mesh.car && original.surface == PbrSurface::Dielectric &&
        mesh.specular_strength <= 0.05f && value.surface == PbrSurface::Chrome)
    {
        // Non-cubemapped decals/emblems authored with zero specular must not collapse into dark mirrors.
        value.roughness = std::max(value.roughness, 0.28f);
        value.metallic = std::min(value.metallic, 0.65f);
    }
    if (mesh.car && mesh.lit && profile->surface == PbrSurface::Mixed)
    {
        const auto part = mesh.model < part_by_model.size() ? part_by_model[mesh.model] : MaterialPart::Unknown;
        // The translated draw identifies the primary spinning mesh even for runtime model IDs.
        if (mesh.rotating_wheel)
            value = {PbrSurface::WheelAtlas, .45f, 0, 0, .1f};
        else if (part != MaterialPart::Unknown)
        {
            if (part == MaterialPart::Brake)
                value = {PbrSurface::Metal, .48f, 1, 0, .1f};
            else if (part == MaterialPart::Wheel)
                value = {PbrSurface::WheelAtlas, .45f, 0, 0, .1f};
            else if (part == MaterialPart::Lamp)
                value = {PbrSurface::Glass, .09f, 0, 0, .1f};
            else
                value = {PbrSurface::Mixed, .65f, 0, 0, .1f};
        }
    }
    // Narrow the authoring estimate using the source highlight width, not a brightness-to-gloss
    // map.
    if (mesh.lit && value.surface != PbrSurface::Rubber && value.surface != PbrSurface::Glass &&
        value.surface != PbrSurface::WheelAtlas && value.surface != PbrSurface::Fabric &&
        mesh.specular_strength > 0)
    {
        const float authored = std::pow(
            2.f / ((std::isfinite(mesh.shininess) ? std::max(mesh.shininess, 0.f) : 0.f) + 2.f),
            .25f);
        value.roughness = std::clamp(.8f * value.roughness + .2f * authored,
                                     std::max(.04f, value.roughness - .12f),
                                     std::min(1.f, value.roughness + .12f));
    }
    // Photos, glow sprites and blended foliage keep their authored unlit response.
    if (!mesh.lit && (mesh.emissive ||
                      ((mesh.flags & 0x40) && value.surface != PbrSurface::Glass &&
                       value.surface != PbrSurface::Water && value.metallic == 0)))
        return {original, 0};
    return {value, confidence};
}

void verify_inferred_material_registry()
{
    for (const auto& profile : profiles)
        if (find_profile(profile.texture) != &profile) throw std::runtime_error("Incorrect material texture index");
    if (!valid_registry())
        throw std::runtime_error("Invalid inferred material registry");
}
} // namespace sgt::host