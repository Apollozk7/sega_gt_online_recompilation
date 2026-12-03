#pragma once
#include <SDL3/SDL.h>
#include <array>
#include <memory>
#include <string>

namespace sgt::host
{
// NGX Super Resolution adapter. All calls/resource lifetimes stay on the render thread.
class Dlss
{
    struct Impl;
    std::unique_ptr<Impl> impl_;

public:
    Dlss(SDL_GPUDevice*, int output_width, int output_height, bool hdr, const std::string& mode, bool reversed_depth = false);
    ~Dlss();
    bool active() const;
    int render_width() const;
    int render_height() const;
    std::array<float, 2> jitter(); // Render-pixel offsets; positive x=right, y=down.
    void reset();
    bool evaluate(SDL_GPUCommandBuffer*, SDL_GPUTexture* color, SDL_GPUTexture* depth,
                  SDL_GPUTexture* motion, SDL_GPUTexture* bias, SDL_GPUTexture* output,
                  const std::array<float, 2>& jitter);
    static void shutdown_device(SDL_GPUDevice*);
};
} // namespace sgt::host
