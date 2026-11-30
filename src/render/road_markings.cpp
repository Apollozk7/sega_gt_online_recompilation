#include "render/road_markings.h"
#include <array>
#include <cmath>
#include <cstdio>

namespace sgt::host
{
namespace
{
struct RoadTriangle
{
    RoadVertex a, b, c;
    float area;
};

float cross_xz(const RoadVertex& a, const RoadVertex& b, const RoadVertex& c)
{
    return (b.x - a.x) * (c.z - a.z) - (b.z - a.z) * (c.x - a.x);
}

bool road_facing(const RoadVertex& a, const RoadVertex& b, const RoadVertex& c)
{
    const float nx = (b.y - a.y) * (c.z - a.z) - (b.z - a.z) * (c.y - a.y);
    const float ny = cross_xz(a, b, c);
    const float nz = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
    return ny * ny > .64f * (nx * nx + ny * ny + nz * nz) && std::abs(ny) > 1e-6f;
}
} // namespace

unsigned conform_road_markings(std::vector<RoadMesh>& meshes, std::size_t first, bool report)
{
    const auto candidate = [](const RoadMesh& mesh)
    {
        return !mesh.car && !mesh.lit && road_paint_texture(mesh.texture) && !mesh.indices.empty();
    };
    if (std::none_of(meshes.begin() + first, meshes.end(), candidate))
        return 0;
    std::vector<RoadTriangle> road;
    for (auto it = meshes.begin() + first; it != meshes.end(); ++it)
    {
        const auto& mesh = *it;
        if (mesh.car || (mesh.flags & 0x40) || road_paint_texture(mesh.texture))
            continue;
        for (std::size_t i = 0; i < mesh.indices.size(); i += 3)
        {
            const auto& a = mesh.vertices[mesh.indices[i]];
            const auto& b = mesh.vertices[mesh.indices[i + 1]];
            const auto& c = mesh.vertices[mesh.indices[i + 2]];
            if (road_facing(a, b, c))
                road.push_back({a, b, c, cross_xz(a, b, c)});
        }
    }
    const auto road_height = [](const RoadTriangle& t, const RoadVertex& p)
    {
        const float a = cross_xz(t.b, t.c, p) / t.area;
        const float b = cross_xz(t.c, t.a, p) / t.area;
        return a * t.a.y + b * t.b.y + (1 - a - b) * t.c.y;
    };
    unsigned corrected = 0, authored = 0, skipped_upright = 0;
    for (auto it = meshes.begin() + first; it != meshes.end(); ++it)
    {
        auto& mesh = *it;
        if (!candidate(mesh))
            continue;
        bool planar = true;
        for (std::size_t i = 0; i < mesh.indices.size(); i += 3)
            planar &=
                road_facing(mesh.vertices[mesh.indices[i]], mesh.vertices[mesh.indices[i + 1]],
                            mesh.vertices[mesh.indices[i + 2]]);
        if (!planar)
        {
            ++skipped_upright;
            continue; // Preserve upright pit boards and other shared-atlas objects.
        }
        std::vector<RoadVertex> vertices;
        std::vector<unsigned> indices;
        bool supported = true, touched = false;
        for (std::size_t i = 0; i < mesh.indices.size(); i += 3)
        {
            const auto& p0 = mesh.vertices[mesh.indices[i]];
            const auto& p1 = mesh.vertices[mesh.indices[i + 1]];
            const auto& p2 = mesh.vertices[mesh.indices[i + 2]];
            const float paint_area = cross_xz(p0, p1, p2);
            const float min_x = std::min({p0.x, p1.x, p2.x}), max_x = std::max({p0.x, p1.x, p2.x});
            const float min_z = std::min({p0.z, p1.z, p2.z}), max_z = std::max({p0.z, p1.z, p2.z});
            float covered = 0;
            for (const auto& triangle : road)
            {
                if (std::max({triangle.a.x, triangle.b.x, triangle.c.x}) < min_x ||
                    std::min({triangle.a.x, triangle.b.x, triangle.c.x}) > max_x ||
                    std::max({triangle.a.z, triangle.b.z, triangle.c.z}) < min_z ||
                    std::min({triangle.a.z, triangle.b.z, triangle.c.z}) > max_z)
                    continue;
                // Sutherland-Hodgman: the paint triangle clipped to this road triangle, in plan view.
                std::vector<RoadVertex> polygon{p0, p1, p2}, next;
                const float side = triangle.area > 0 ? 1.f : -1.f;
                const std::array<const RoadVertex*, 4> edge{&triangle.a, &triangle.b, &triangle.c, &triangle.a};
                for (unsigned e = 0; e < 3 && polygon.size() >= 3; ++e)
                {
                    next.clear();
                    for (std::size_t k = 0; k < polygon.size(); ++k)
                    {
                        const auto& from = polygon[k];
                        const auto& to = polygon[(k + 1) % polygon.size()];
                        const float d0 = side * cross_xz(*edge[e], *edge[e + 1], from);
                        const float d1 = side * cross_xz(*edge[e], *edge[e + 1], to);
                        if (d0 >= 0)
                            next.push_back(from);
                        if ((d0 >= 0) != (d1 >= 0))
                        {
                            const float t = d0 / (d0 - d1);
                            auto cut = from;
                            cut.x = from.x + (to.x - from.x) * t;
                            cut.z = from.z + (to.z - from.z) * t;
                            next.push_back(cut);
                        }
                    }
                    polygon.swap(next);
                }
                if (polygon.size() < 3)
                    continue;
                float area = 0, cx = 0, cz = 0;
                for (std::size_t k = 0; k < polygon.size(); ++k)
                {
                    const auto& a = polygon[k];
                    const auto& b = polygon[(k + 1) % polygon.size()];
                    area += cross_xz(polygon.front(), a, b);
                    cx += a.x;
                    cz += a.z;
                }
                area = std::abs(area) * .5f;
                if (area <= std::abs(paint_area) * 1e-6f)
                    continue;
                RoadVertex centre = p0;
                centre.x = cx / polygon.size();
                centre.z = cz / polygon.size();
                const float w0 = cross_xz(p1, p2, centre) / paint_area, w1 = cross_xz(p2, p0, centre) / paint_area;
                const float paint_y = w0 * p0.y + w1 * p1.y + (1 - w0 - w1) * p2.y;
                if (std::abs(paint_y - road_height(triangle, centre)) > 2.5f)
                    continue; // 25 cm maximum gap, in original model units: other road layers stay separate.
                covered += area;
                const auto& p = triangle.a;
                const auto& q = triangle.b;
                const auto& r = triangle.c;
                float nx = (q.y - p.y) * (r.z - p.z) - (q.z - p.z) * (r.y - p.y);
                float ny = (q.z - p.z) * (r.x - p.x) - (q.x - p.x) * (r.z - p.z);
                float nz = (q.x - p.x) * (r.y - p.y) - (q.y - p.y) * (r.x - p.x);
                const float length = std::sqrt(nx * nx + ny * ny + nz * nz) * (ny < 0 ? -1.f : 1.f);
                const unsigned base = unsigned(vertices.size());
                for (const auto& point : polygon)
                {
                    const float a = cross_xz(p1, p2, point) / paint_area, b = cross_xz(p2, p0, point) / paint_area;
                    const float c = 1 - a - b;
                    RoadVertex vertex = p0;
                    vertex.x = point.x;
                    vertex.z = point.z;
                    vertex.u = a * p0.u + b * p1.u + c * p2.u;
                    vertex.v = a * p0.v + b * p1.v + c * p2.v;
                    vertex.r = a * p0.r + b * p1.r + c * p2.r;
                    vertex.g = a * p0.g + b * p1.g + c * p2.g;
                    vertex.b = a * p0.b + b * p1.b + c * p2.b;
                    vertex.a = a * p0.a + b * p1.a + c * p2.a;
                    // On the road plane plus 0.02 mm; the biased receiver pass keeps it in front.
                    vertex.y = road_height(triangle, point) + .0002f;
                    vertex.nx = nx / length;
                    vertex.ny = ny / length;
                    vertex.nz = nz / length;
                    vertices.push_back(vertex);
                }
                for (unsigned k = 1; k + 1 < polygon.size(); ++k)
                    indices.insert(indices.end(), {base, base + k, base + k + 1});
            }
            // Never partially deform paint that overhangs the road or spans stacked layers.
            const float target = std::abs(paint_area) * .5f;
            supported &= covered >= target * .99f && covered <= target * 1.01f;
            touched |= covered > 0;
        }
        if (!touched)
            continue;
        if (!supported)
        {
            // Overhanging or layered paint keeps its authored shape but still draws in the
            // paint pass, so it never depth-fights the road as a coplanar solid.
            vertices = mesh.vertices;
            indices = mesh.indices;
            ++authored;
        }
        mesh.grounded_vertices = std::move(vertices);
        mesh.grounded_indices = std::move(indices);
        mesh.road_decal = true;
        ++corrected;
    }
    if (report && (corrected || skipped_upright))
        std::printf("ROAD PAINT: %u meshes in the paint pass (%u keep their authored shape), %u upright "
                    "skipped.\n",
                    corrected, authored, skipped_upright);
    return corrected;
}

}
