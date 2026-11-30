#include "render/font_rasterizer.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <stdexcept>

namespace sgt::host
{
namespace
{
struct Point
{
    float x, y;
};

struct Edge
{
    Point a, b;
};

std::vector<Edge> trace_outline(unsigned width, unsigned height, const unsigned char* rgba,
                                float threshold)
{
    const auto alpha = [&](int x, int y)
    {
        return x < 0 || y < 0 || x >= int(width) || y >= int(height)
                   ? 0.f
                   : rgba[(std::size_t(y) * width + x) * 4 + 3] / 255.f;
    };
    std::vector<Edge> edges;
    for (int y = -1; y < int(height); ++y)
        for (int x = -1; x < int(width); ++x)
        {
            const std::array<float, 4> values{alpha(x, y), alpha(x + 1, y), alpha(x + 1, y + 1),
                                              alpha(x, y + 1)};
            const std::array<Point, 4> corners{{{x + .5f, y + .5f},
                                                {x + 1.5f, y + .5f},
                                                {x + 1.5f, y + 1.5f},
                                                {x + .5f, y + 1.5f}}};
            std::array<Point, 4> crossings{};
            unsigned count = 0;
            for (unsigned i = 0; i < 4; ++i)
            {
                const unsigned next = (i + 1) % 4;
                if ((values[i] >= threshold) == (values[next] >= threshold))
                    continue;
                const float t = (threshold - values[i]) / (values[next] - values[i]);
                crossings[count++] = {corners[i].x + (corners[next].x - corners[i].x) * t,
                                      corners[i].y + (corners[next].y - corners[i].y) * t};
            }
            if (count == 2)
                edges.push_back({crossings[0], crossings[1]});
            else if (count == 4)
            {
                // Resolve diagonal contacts without joining separate glyph strokes.
                const bool center_inside =
                    (values[0] + values[1] + values[2] + values[3]) >= 4 * threshold;
                if ((values[0] >= threshold) == center_inside)
                {
                    edges.push_back({crossings[0], crossings[1]});
                    edges.push_back({crossings[2], crossings[3]});
                }
                else
                {
                    edges.push_back({crossings[0], crossings[3]});
                    edges.push_back({crossings[1], crossings[2]});
                }
            }
        }
    return edges;
}

// Interpolate straight colour with alpha-weighted samples to avoid dark fringes.
std::array<unsigned char, 3> ink_colour(unsigned width, unsigned height, const unsigned char* rgba,
                                        float x, float y)
{
    x -= .5f;
    y -= .5f;
    const int left = int(std::floor(x)), top = int(std::floor(y));
    const float fx = x - left, fy = y - top;
    std::array<float, 3> colour{};
    float weight = 0;
    for (int dy = 0; dy < 2; ++dy)
        for (int dx = 0; dx < 2; ++dx)
        {
            const auto offset = (std::size_t(std::clamp(top + dy, 0, int(height) - 1)) * width +
                                 std::clamp(left + dx, 0, int(width) - 1)) *
                                4;
            const float w = (dx ? fx : 1 - fx) * (dy ? fy : 1 - fy) * rgba[offset + 3];
            weight += w;
            for (unsigned c = 0; c < 3; ++c)
                colour[c] += rgba[offset + c] * w;
        }
    std::array<unsigned char, 3> result{};
    for (unsigned c = 0; c < 3; ++c)
        result[c] =
            weight > 0
                ? static_cast<unsigned char>(std::clamp(std::lround(colour[c] / weight), 0l, 255l))
                : 0;
    return result;
}
} // namespace

std::vector<unsigned char> rasterize_font_outline(unsigned width, unsigned height,
                                                  const unsigned char* rgba, unsigned scale)
{
    if (!rgba || !width || !height || !scale || scale > 8 || width > 4096 / scale ||
        height > 4096 / scale)
        throw std::runtime_error("Invalid font raster dimensions");
    const unsigned out_width = width * scale, out_height = height * scale;
    unsigned char peak_alpha = 0;
    for (std::size_t i = 3; i < std::size_t(width) * height * 4; i += 4)
        peak_alpha = std::max(peak_alpha, rgba[i]);
    const auto edges = trace_outline(width, height, rgba, peak_alpha / 510.f);
    std::vector<std::vector<const Edge*>> rows(out_height);
    for (const auto& edge : edges)
    {
        const int first = std::max(0, int(std::floor(std::min(edge.a.y, edge.b.y) * scale)));
        const int last =
            std::min(int(out_height), int(std::ceil(std::max(edge.a.y, edge.b.y) * scale)));
        for (int row = first; row < last; ++row)
            rows[row].push_back(&edge);
    }
    std::vector<unsigned char> result(std::size_t(out_width) * out_height * 4);
    std::vector<float> coverage(out_width), intersections;
    constexpr unsigned samples = 4;
    for (unsigned y = 0; y < out_height; ++y)
    {
        std::fill(coverage.begin(), coverage.end(), 0.f);
        for (unsigned sample = 0; sample < samples; ++sample)
        {
            const float scan_y = (y + (sample + .5f) / samples) / scale;
            intersections.clear();
            for (const auto* edge : rows[y])
            {
                if ((edge->a.y <= scan_y && edge->b.y > scan_y) ||
                    (edge->b.y <= scan_y && edge->a.y > scan_y))
                    intersections.push_back(
                        (edge->a.x +
                         (scan_y - edge->a.y) * (edge->b.x - edge->a.x) / (edge->b.y - edge->a.y)) *
                        scale);
            }
            std::sort(intersections.begin(), intersections.end());
            for (std::size_t i = 1; i < intersections.size(); i += 2)
            {
                const float left = std::clamp(intersections[i - 1], 0.f, float(out_width));
                const float right = std::clamp(intersections[i], 0.f, float(out_width));
                for (unsigned x = unsigned(std::floor(left)); x < unsigned(std::ceil(right)); ++x)
                    coverage[x] +=
                        std::max(0.f, std::min(right, x + 1.f) - std::max(left, float(x))) /
                        samples;
            }
        }
        for (unsigned x = 0; x < out_width; ++x)
        {
            if (coverage[x] <= 0)
                continue;
            const auto colour =
                ink_colour(width, height, rgba, (x + .5f) / scale, (y + .5f) / scale);
            const auto offset = (std::size_t(y) * out_width + x) * 4;
            std::copy(colour.begin(), colour.end(), result.begin() + offset);
            result[offset + 3] = static_cast<unsigned char>(
                std::clamp(std::lround(coverage[x] * peak_alpha), 0l, 255l));
        }
    }
    return result;
}
} // namespace sgt::host
