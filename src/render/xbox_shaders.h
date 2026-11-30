// Shared SDL3 GPU shader and compute pipeline loaders for the Xbox renderer.
#pragma once

#include "app/package_paths.h"

#include <SDL3/SDL.h>

#include <cstdint>
#include <fstream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace sgt::render
{

struct ReleaseShader
{
    SDL_GPUDevice* device = nullptr;

    void operator()(SDL_GPUShader* shader) const
    {
        SDL_ReleaseGPUShader(device, shader);
    }
};

using ShaderHandle = std::unique_ptr<SDL_GPUShader, ReleaseShader>;

inline ShaderHandle load_shader(SDL_GPUDevice* device, std::string name,
                                SDL_GPUShaderStage stage, unsigned samplers,
                                unsigned uniforms = 1, unsigned storage_buffers = 0)
{
    const bool dxil = (SDL_GetGPUShaderFormats(device) & SDL_GPU_SHADERFORMAT_DXIL) != 0;
    name += stage == SDL_GPU_SHADERSTAGE_FRAGMENT ? ".frag" : ".vert";
    name += dxil ? ".dxil" : ".spv";
    const auto path = sgt::host::cache_directory() / "shaders" / name;
    std::ifstream file(path, std::ios::binary);
    std::vector<uint8_t> code((std::istreambuf_iterator<char>(file)), {});
    if (code.empty())
    {
        throw std::runtime_error("Missing Xbox GPU shader " + name);
    }
    SDL_GPUShaderCreateInfo info{};
    info.code = code.data();
    info.code_size = code.size();
    info.entrypoint = "main";
    info.format = dxil ? SDL_GPU_SHADERFORMAT_DXIL : SDL_GPU_SHADERFORMAT_SPIRV;
    info.stage = stage;
    info.num_uniform_buffers = uniforms;
    info.num_samplers = samplers;
    info.num_storage_buffers = storage_buffers;
    ShaderHandle shader(SDL_CreateGPUShader(device, &info), {device});
    if (!shader)
    {
        throw std::runtime_error(SDL_GetError());
    }
    return shader;
}

inline SDL_GPUComputePipeline* load_compute(SDL_GPUDevice* device, const char* name,
                                            SDL_GPUComputePipelineCreateInfo info)
{
    const bool dxil = (SDL_GetGPUShaderFormats(device) & SDL_GPU_SHADERFORMAT_DXIL) != 0;
    const auto path = sgt::host::cache_directory() / "shaders" /
                      (std::string(name) + (dxil ? ".comp.dxil" : ".comp.spv"));
    std::ifstream input(path, std::ios::binary);
    std::vector<uint8_t> code((std::istreambuf_iterator<char>(input)), {});
    if (code.empty())
    {
        throw std::runtime_error("Missing GPU compute shader " + path.string());
    }
    info.code = code.data();
    info.code_size = code.size();
    info.entrypoint = "main";
    info.format = dxil ? SDL_GPU_SHADERFORMAT_DXIL : SDL_GPU_SHADERFORMAT_SPIRV;
    auto* result = SDL_CreateGPUComputePipeline(device, &info);
    if (!result)
    {
        throw std::runtime_error(SDL_GetError());
    }
    return result;
}

inline bool texture_filter_supported(uint32_t filter)
{
    const unsigned minify = (filter >> 16) & 255;
    const unsigned magnify = filter >> 24;
    return (filter & 0xe000) == 0x2000 && minify >= 1 && minify <= 6 && (magnify == 1 || magnify == 2);
}

} // namespace sgt::render
