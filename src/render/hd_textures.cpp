#include "render/hd_textures.h"
#include "app/package_paths.h"
#include "recompilation_launcher.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <vector>

namespace sgt::host
{
namespace fs = std::filesystem;

namespace
{

struct DdsImage
{
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t mip_count = 0;
    SDL_GPUTextureFormat format = SDL_GPU_TEXTUREFORMAT_INVALID;
    bool compressed = false;
    uint32_t element_bytes = 0; // bytes per pixel (uncompressed) or bytes per 4x4 block (compressed)
    std::vector<uint8_t> data;
};

uint32_t rd32_le(const uint8_t* p)
{
    uint32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

bool read_dds_dx10(const fs::path& path, DdsImage& out)
{
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file)
        return false;
    const auto file_size = file.tellg();
    if (file_size < 148)
        return false;
    file.seekg(0, std::ios::beg);

    uint8_t header[148]{};
    if (!file.read(reinterpret_cast<char*>(header), sizeof(header)))
        return false;
    if (std::memcmp(header, "DDS ", 4) != 0)
        return false;
    if (rd32_le(header + 4) != 124)
        return false;
    if (std::memcmp(header + 84, "DX10", 4) != 0)
        return false;

    const uint32_t height = rd32_le(header + 12);
    const uint32_t width = rd32_le(header + 16);
    const uint32_t mip_count = (std::max)(1u, rd32_le(header + 28));
    const uint32_t dxgi_format = rd32_le(header + 128);
    const uint32_t dimension = rd32_le(header + 132);
    if (!width || !height || dimension != 3u)
        return false;

    SDL_GPUTextureFormat gpu_format = SDL_GPU_TEXTUREFORMAT_INVALID;
    bool compressed = false;
    uint32_t element_bytes = 0;
    switch (dxgi_format)
    {
    case 28: // DXGI_FORMAT_R8G8B8A8_UNORM
        gpu_format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        compressed = false;
        element_bytes = 4;
        break;
    case 49: // DXGI_FORMAT_R8G8_UNORM
        gpu_format = SDL_GPU_TEXTUREFORMAT_R8G8_UNORM;
        compressed = false;
        element_bytes = 2;
        break;
    case 71: // DXGI_FORMAT_BC1_UNORM
        gpu_format = SDL_GPU_TEXTUREFORMAT_BC1_RGBA_UNORM;
        compressed = true;
        element_bytes = 8;
        break;
    case 77: // DXGI_FORMAT_BC3_UNORM
        gpu_format = SDL_GPU_TEXTUREFORMAT_BC3_RGBA_UNORM;
        compressed = true;
        element_bytes = 16;
        break;
    case 83: // DXGI_FORMAT_BC5_UNORM
        gpu_format = SDL_GPU_TEXTUREFORMAT_BC5_RG_UNORM;
        compressed = true;
        element_bytes = 16;
        break;
    case 98: // DXGI_FORMAT_BC7_UNORM
        gpu_format = SDL_GPU_TEXTUREFORMAT_BC7_RGBA_UNORM;
        compressed = true;
        element_bytes = 16;
        break;
    default:
        return false;
    }

    const uint32_t block_dim = compressed ? 4u : 1u;
    size_t expected_bytes = 0;
    for (uint32_t level = 0; level < mip_count; ++level)
    {
        const uint32_t w = (std::max)(1u, width >> level);
        const uint32_t h = (std::max)(1u, height >> level);
        const uint32_t cols = (w + block_dim - 1u) / block_dim;
        const uint32_t rows = (h + block_dim - 1u) / block_dim;
        expected_bytes += size_t(cols) * size_t(rows) * size_t(element_bytes);
    }

    const size_t payload_size = size_t(file_size) - sizeof(header);
    if (payload_size < expected_bytes)
        return false;

    out.width = width;
    out.height = height;
    out.mip_count = mip_count;
    out.format = gpu_format;
    out.compressed = compressed;
    out.element_bytes = element_bytes;
    out.data.resize(expected_bytes);
    return bool(file.read(reinterpret_cast<char*>(out.data.data()), std::streamsize(expected_bytes)));
}

SDL_GPUTexture* upload_dds(SDL_GPUDevice* device, const fs::path& path)
{
    DdsImage dds;
    if (!read_dds_dx10(path, dds))
        return nullptr;

    SDL_GPUTextureCreateInfo tex_desc{};
    tex_desc.type = SDL_GPU_TEXTURETYPE_2D;
    tex_desc.format = dds.format;
    tex_desc.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
    tex_desc.width = dds.width;
    tex_desc.height = dds.height;
    tex_desc.layer_count_or_depth = 1;
    tex_desc.num_levels = dds.mip_count;
    SDL_GPUTexture* texture = SDL_CreateGPUTexture(device, &tex_desc);
    if (!texture)
        return nullptr;

    const bool direct3d = SDL_strcmp(SDL_GetGPUDeviceDriver(device), "direct3d12") == 0;
    const uint32_t block_dim = dds.compressed ? 4u : 1u;

    struct MipLayout
    {
        uint32_t w = 0;
        uint32_t h = 0;
        uint32_t src_offset = 0;
        uint32_t dst_offset = 0;
        uint32_t src_row_bytes = 0;
        uint32_t dst_row_bytes = 0;
        uint32_t rows = 0;
        uint32_t pixels_per_row = 0;
    };
    std::vector<MipLayout> layouts(dds.mip_count);
    uint32_t src_cursor = 0;
    uint32_t upload_bytes = 0;
    for (uint32_t level = 0; level < dds.mip_count; ++level)
    {
        auto& m = layouts[level];
        m.w = (std::max)(1u, dds.width >> level);
        m.h = (std::max)(1u, dds.height >> level);
        const uint32_t cols = (m.w + block_dim - 1u) / block_dim;
        m.rows = (m.h + block_dim - 1u) / block_dim;
        m.src_row_bytes = cols * dds.element_bytes;
        m.dst_row_bytes = direct3d ? ((m.src_row_bytes + 255u) & ~255u) : m.src_row_bytes;
        m.pixels_per_row = (m.dst_row_bytes / dds.element_bytes) * block_dim;
        m.src_offset = src_cursor;
        m.dst_offset = direct3d ? ((upload_bytes + 511u) & ~511u) : upload_bytes;
        src_cursor += m.src_row_bytes * m.rows;
        upload_bytes = m.dst_offset + m.dst_row_bytes * m.rows;
    }

    SDL_GPUTransferBufferCreateInfo tb_desc{SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, upload_bytes};
    SDL_GPUTransferBuffer* staging = SDL_CreateGPUTransferBuffer(device, &tb_desc);
    if (!staging)
    {
        SDL_ReleaseGPUTexture(device, texture);
        return nullptr;
    }

    auto* mapped = static_cast<uint8_t*>(SDL_MapGPUTransferBuffer(device, staging, false));
    if (!mapped)
    {
        SDL_ReleaseGPUTransferBuffer(device, staging);
        SDL_ReleaseGPUTexture(device, texture);
        return nullptr;
    }

    for (const auto& m : layouts)
    {
        const uint8_t* src = dds.data.data() + m.src_offset;
        uint8_t* dst = mapped + m.dst_offset;
        if (m.src_row_bytes == m.dst_row_bytes)
        {
            std::memcpy(dst, src, size_t(m.src_row_bytes) * size_t(m.rows));
        }
        else
        {
            for (uint32_t y = 0; y < m.rows; ++y)
                std::memcpy(dst + size_t(y) * m.dst_row_bytes, src + size_t(y) * m.src_row_bytes, m.src_row_bytes);
        }
    }
    SDL_UnmapGPUTransferBuffer(device, staging);

    SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(device);
    if (!cmd)
    {
        SDL_ReleaseGPUTransferBuffer(device, staging);
        SDL_ReleaseGPUTexture(device, texture);
        return nullptr;
    }

    SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(cmd);
    if (!copy)
    {
        SDL_CancelGPUCommandBuffer(cmd);
        SDL_ReleaseGPUTransferBuffer(device, staging);
        SDL_ReleaseGPUTexture(device, texture);
        return nullptr;
    }

    const bool block_footprint = dds.compressed && direct3d;
    for (uint32_t level = 0; level < dds.mip_count; ++level)
    {
        const auto& m = layouts[level];
        SDL_GPUTextureTransferInfo from{};
        from.transfer_buffer = staging;
        from.offset = m.dst_offset;
        from.pixels_per_row = m.pixels_per_row;
        SDL_GPUTextureRegion to{};
        to.texture = texture;
        to.mip_level = level;
        to.w = block_footprint ? ((m.w + 3u) & ~3u) : m.w;
        to.h = block_footprint ? ((m.h + 3u) & ~3u) : m.h;
        to.d = 1;
        SDL_UploadToGPUTexture(copy, &from, &to, false);
    }
    SDL_EndGPUCopyPass(copy);
    if (!SDL_SubmitGPUCommandBuffer(cmd))
    {
        SDL_ReleaseGPUTransferBuffer(device, staging);
        SDL_ReleaseGPUTexture(device, texture);
        return nullptr;
    }
    SDL_ReleaseGPUTransferBuffer(device, staging);
    return texture;
}

}

uint64_t HdTexturePack::fnv64(const uint8_t* data, size_t size)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < size; ++i)
    {
        h ^= data[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

std::filesystem::path hd_texture_pack_directory()
{
    const fs::path candidates[] = {
        recompilation_launcher::package() / "textures",
        cache_directory() / "textures",
    };
    for (const auto& candidate : candidates)
    {
        std::error_code ec;
        if (fs::is_regular_file(candidate / "index.txt", ec))
            return candidate;
    }
    return {};
}

size_t hd_texture_pack_count()
{
    const fs::path dir = hd_texture_pack_directory();
    if (dir.empty())
        return 0;

    std::ifstream index(dir / "index.txt");
    if (!index)
        return 0;

    size_t count = 0;
    std::string line;
    while (std::getline(index, line))
    {
        const auto first = line.find_first_not_of(" \t\r\n");
        if (first == std::string::npos || line[first] == '#' || line[first] == ';')
            continue;
        std::istringstream ss(line.substr(first));
        std::string hash_str, stem;
        if (!(ss >> hash_str >> stem))
            continue;
        try
        {
            (void)std::stoull(hash_str, nullptr, 16);
        }
        catch (...)
        {
            continue;
        }
        std::error_code ec;
        if (fs::is_regular_file(dir / (stem + "_albedo.dds"), ec))
            ++count;
    }
    return count;
}

void HdTexturePack::initialize()
{
    if (initialized)
        return;
    initialized = true;

    const fs::path dir = hd_texture_pack_directory();
    if (dir.empty())
        return;

    std::ifstream index(dir / "index.txt");
    if (!index)
        return;

    std::string line;
    while (std::getline(index, line))
    {
        const auto first = line.find_first_not_of(" \t\r\n");
        if (first == std::string::npos || line[first] == '#' || line[first] == ';')
            continue;
        std::istringstream ss(line.substr(first));
        std::string hash_str, stem;
        if (!(ss >> hash_str >> stem))
            continue;
        uint64_t hash = 0;
        try
        {
            hash = std::stoull(hash_str, nullptr, 16);
        }
        catch (...)
        {
            continue;
        }
        entries.emplace(hash, Entry{dir / stem, {}, false});
    }
    if (!entries.empty())
    {
        std::fprintf(stderr, "HD textures: indexed %zu sets from %s\n",
                     entries.size(), recompilation_launcher::utf8(dir.wstring()).c_str());
    }
}

HdPbrMaps HdTexturePack::resolve(SDL_GPUDevice* device, uint64_t mip0_hash)
{
    if (!initialized)
        initialize();
    const auto it = entries.find(mip0_hash);
    if (it == entries.end())
        return {};
    auto& entry = it->second;
    if (!entry.loaded)
    {
        entry.loaded = true;
        const auto base = entry.base_path.wstring();
        entry.gpu.albedo = upload_dds(device, fs::path(base + L"_albedo.dds"));
        if (entry.gpu.albedo)
        {
            entry.gpu.normal = upload_dds(device, fs::path(base + L"_normal.dds"));
            entry.gpu.orm = upload_dds(device, fs::path(base + L"_orm.dds"));
            std::fprintf(stderr, "HD textures: loaded %s (normal=%d orm=%d)\n",
                         recompilation_launcher::utf8(entry.base_path.filename().wstring()).c_str(),
                         entry.gpu.normal != nullptr ? 1 : 0,
                         entry.gpu.orm != nullptr ? 1 : 0);
        }
    }
    return entry.gpu;
}

void HdTexturePack::release(SDL_GPUDevice* device)
{
    if (!device)
        return;
    for (auto& [hash, entry] : entries)
    {
        if (entry.gpu.albedo) SDL_ReleaseGPUTexture(device, entry.gpu.albedo);
        if (entry.gpu.normal) SDL_ReleaseGPUTexture(device, entry.gpu.normal);
        if (entry.gpu.orm) SDL_ReleaseGPUTexture(device, entry.gpu.orm);
        entry.gpu = {};
        entry.loaded = false;
    }
}

}
