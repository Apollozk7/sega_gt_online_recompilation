#pragma once
#include "render/pbr_material.h"

namespace sgt::host
{
struct InferredMaterial
{
    PbrMaterial material;
    unsigned confidence = 0;
};

struct MaterialEvidence
{
    unsigned texture = 0, model = 0, flags = 0;
    bool lit = false, car = false, emissive = false;
    float shininess = 1, specular_strength = 0;
    PbrSurface pbr_surface = PbrSurface::Unknown;
    bool rotating_wheel = false;
};

InferredMaterial infer_pbr_material(const MaterialEvidence&, PbrMaterial original);
void verify_inferred_material_registry();
} // namespace sgt::host