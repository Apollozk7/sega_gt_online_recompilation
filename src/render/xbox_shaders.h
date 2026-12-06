// Shared SDL3 GPU shader and compute pipeline loaders for the Xbox renderer.
#pragma once

#include "app/package_paths.h"

#include <SDL3/SDL.h>

#include <cstdint>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace sgt::render
{

inline std::shared_ptr<const std::vector<uint8_t>> cached_shader_bytecode(const std::filesystem::path& path)
{
    static std::mutex cache_mutex;
    static std::unordered_map<std::string, std::shared_ptr<const std::vector<uint8_t>>> cache;
    const std::string key = path.u8string();
    {
        std::lock_guard<std::mutex> lock(cache_mutex);
        if (const auto it = cache.find(key); it != cache.end())
            return it->second;
    }
    std::ifstream file(path, std::ios::binary);
    auto code = std::make_shared<std::vector<uint8_t>>(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    if (code->empty())
        return {};
    std::lock_guard<std::mutex> lock(cache_mutex);
    auto [it, inserted] = cache.emplace(key, std::move(code));
    return it->second;
}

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
    const auto code = cached_shader_bytecode(path);
    if (!code || code->empty())
    {
        throw std::runtime_error("Missing Xbox GPU shader " + name);
    }
    SDL_GPUShaderCreateInfo info{};
    info.code = code->data();
    info.code_size = code->size();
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
    const auto code = cached_shader_bytecode(path);
    if (!code || code->empty())
    {
        throw std::runtime_error("Missing GPU compute shader " + path.string());
    }
    info.code = code->data();
    info.code_size = code->size();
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

inline std::string filter_pipeline_key(const char* name, SDL_GPUTextureFormat format, unsigned num_targets)
{
    return std::string(name) + "|" + std::to_string(unsigned(format)) + "|" + std::to_string(num_targets);
}

} // namespace sgt::render
