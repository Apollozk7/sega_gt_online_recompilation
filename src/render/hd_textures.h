#pragma once
#include <SDL3/SDL.h>
#include <cstdint>
#include <filesystem>
#include <string>
#include <unordered_map>

namespace sgt::host
{

struct HdPbrMaps
{
    SDL_GPUTexture* albedo = nullptr;
    SDL_GPUTexture* normal = nullptr;
    SDL_GPUTexture* orm = nullptr;
};

class HdTexturePack
{
public:
    void initialize();
    bool has_entries() const { return !entries.empty(); }
    bool contains(uint64_t mip0_hash) const { return entries.find(mip0_hash) != entries.end(); }
    HdPbrMaps resolve(SDL_GPUDevice* device, uint64_t mip0_hash);
    void release(SDL_GPUDevice* device);

    static uint64_t fnv64(const uint8_t* data, size_t size);

private:
    struct Entry
    {
        std::filesystem::path base_path;
        HdPbrMaps gpu{};
        bool loaded = false;
    };

    bool initialized = false;
    std::unordered_map<uint64_t, Entry> entries;
};

std::filesystem::path hd_texture_pack_directory();
size_t hd_texture_pack_count();

}
