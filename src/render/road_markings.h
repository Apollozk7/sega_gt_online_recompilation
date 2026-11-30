#pragma once
#include <algorithm>
#include <iterator>
#include <vector>

namespace sgt::host
{
struct RoadVertex
{
    float x = 0, y = 0, z = 0;
    float u = 0, v = 0;
    float r = 1, g = 1, b = 1, a = 1;
    float nx = 0, ny = 1, nz = 0;
};

struct RoadMesh
{
    unsigned texture = 0;
    unsigned flags = 0;
    bool lit = false;
    bool car = false;
    bool road_decal = false;
    std::vector<RoadVertex> vertices;
    std::vector<unsigned> indices;
    std::vector<RoadVertex> grounded_vertices;
    std::vector<unsigned> grounded_indices;
};

unsigned conform_road_markings(std::vector<RoadMesh>&, std::size_t first = 0, bool report = true);

// Original indexed road paint, crossing and starting-grid textures. A key
// identifies a candidate only: some pit panels share the same artwork.
inline bool road_paint_texture(unsigned texture)
{
    static constexpr unsigned keys[]{
        0x01c0003d, 0x01c0003e, 0x01c00042, 0x01c00053, 0x01e00035, 0x01e00036, 0x01e00037, 0x01e00038,
        0x01e0003c, 0x01e00049, 0x01f0001b, 0x01f00034, 0x01f00080, 0x01f00081, 0x01f00082, 0x02000016,
        0x0200002f, 0x02000030, 0x02000095, 0x02000096, 0x02000097, 0x02100021, 0x0210003b, 0x0210003c,
        0x021000a5, 0x021000a6, 0x021000a7, 0x02200038, 0x02200039, 0x02300034, 0x02300035, 0x0240002f,
        0x02400030, 0x025000b1, 0x025000b2, 0x025000ef, 0x026000af, 0x026000b0, 0x026000ef, 0x027000ad,
        0x027000ae, 0x027000ed, 0x08400032, 0x08400033, 0x08400037, 0x08400040, 0x08500007, 0x08500008,
        0x09300007, 0x09300008, 0x0980006a, 0x0980006b, 0x0980006c, 0x0b200014, 0x0b200015, 0x0b2000ca,
        0x0c4000b3, 0x0c4000b4, 0x0c4000b5, 0x0d600020, 0x0d600039, 0x0d600083, 0x0d600084, 0x0d600085,
        0x0d700016, 0x0d70002f, 0x0d700030, 0x0d700095, 0x0d700096, 0x0d700097, 0x0d800023, 0x0d80003c,
        0x0d80003d, 0x0d8000a6, 0x0d8000a7, 0x0d8000a8, 0x0d900039, 0x0d90003a, 0x0da00035, 0x0da00036,
        0x0db0002d, 0x0db0002e, 0x0dc000b0, 0x0dc000b1, 0x0dc000ee, 0x0e2000af, 0x0e2000b0, 0x0e2000ef,
        0x0e3000ad, 0x0e3000ae, 0x0e3000ed, 0x0e40004b, 0x0e40004c, 0x0e400050, 0x0e40005d, 0x0e500005,
        0x0e500006, 0x0e50006f, 0x0e600005, 0x0e600006, 0x0e600076, 0x0e800014, 0x0e800015, 0x0e8000c9,
        0x0f2000ae, 0x0f2000af, 0x0f2000b0};
    return std::binary_search(std::begin(keys), std::end(keys), texture);
}
}
