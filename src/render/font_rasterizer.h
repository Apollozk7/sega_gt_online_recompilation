#pragma once
#include <vector>

namespace sgt::host
{
// Recover the bitmap's half-coverage outline; no substitute typeface is used.
std::vector<unsigned char> rasterize_font_outline(unsigned width, unsigned height,
                                                  const unsigned char* rgba, unsigned scale);
} // namespace sgt::host
