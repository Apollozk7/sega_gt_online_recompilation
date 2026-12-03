#include "app/package_paths.h"
#include "app/runtime_bundle.h"
#include <SDL3/SDL.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <compressapi.h>
#else
#include <zlib.h>
extern "C" const unsigned char sgt_runtime_bundle_begin[];
extern "C" const unsigned char sgt_runtime_bundle_end[];
#endif
#include <filesystem>
#include <fstream>
#include <vector>
#include <cstring>
#include <cstdio>
#include <stdexcept>

namespace sgt::host
{
void ensure_runtime_bundle()
{
#ifdef _WIN32
    const auto module = GetModuleHandleW(nullptr);
    const auto resource = FindResourceW(module, MAKEINTRESOURCEW(102), MAKEINTRESOURCEW(10));
    if (!resource)
        throw std::runtime_error(
            "Executable is missing its embedded support files; rebuild the game");
    const auto loaded = LoadResource(module, resource);
    const auto* bytes = static_cast<const unsigned char*>(LockResource(loaded));
    const auto size = SizeofResource(module, resource);
    if (!bytes || size < 44 || std::memcmp(bytes, "SGTRUN01", 8))
        throw std::runtime_error("Invalid embedded runtime bundle");
#else
    const unsigned char* bytes = sgt_runtime_bundle_begin;
    const std::size_t size = static_cast<std::size_t>(sgt_runtime_bundle_end - sgt_runtime_bundle_begin);
    if (!bytes || size < 44 || std::memcmp(bytes, "SGTRUN02", 8))
        throw std::runtime_error("Invalid embedded runtime bundle");
#endif
    std::string identity;

    for (unsigned i = 8; i < 40; ++i)
    {
        identity += "0123456789abcdef"[bytes[i] >> 4];
        identity += "0123456789abcdef"[bytes[i] & 15];
    }

    const char* base = sgt::host::cache_utf8();
    if (!base)
        throw std::runtime_error("Cannot locate game folder");
    const auto root = std::filesystem::u8path(base), marker = root / "runtime/bundle.version";
    std::string installed;
    {
        std::ifstream f(marker);
        f >> installed;
    }

    std::size_t offset = 40;
    auto word = [&]()
    {
        if (offset > size || size - offset < 4)
            throw std::runtime_error("Truncated runtime bundle");
        unsigned n = 0;
        std::memcpy(&n, bytes + offset, 4);
        offset += 4;
        return n;
    };
    const unsigned count = word();
    if (count > 10000)
        throw std::runtime_error("Invalid runtime file count");

#ifdef _WIN32
    struct Decoder
    {
        DECOMPRESSOR_HANDLE value = nullptr;

        ~Decoder()
        {
            if (value)
                CloseDecompressor(value);
        }
    } decoder;
#endif

    unsigned restored = 0;
    bool announced = false;

    for (unsigned i = 0; i < count; ++i)
    {
        const auto name_size = word(), raw_size = word(), compressed_size = word();
        if (!name_size || name_size > 1024 || raw_size > 512 * 1024 * 1024 || offset > size ||
            name_size > size - offset)
            throw std::runtime_error("Invalid embedded runtime entry");
        const std::string name(reinterpret_cast<const char*>(bytes + offset), name_size);
        offset += name_size;
        const auto relative = std::filesystem::u8path(name);
        if (relative.is_absolute() || relative.has_root_name())
            throw std::runtime_error("Invalid runtime path");
        for (const auto& part : relative)
            if (part == "..")
                throw std::runtime_error("Invalid runtime path traversal");
        if (compressed_size > size - offset)
            throw std::runtime_error("Truncated runtime payload");
        const auto destination = root / relative;
        std::error_code error;
        const auto actual = std::filesystem::file_size(destination, error);
        if (installed != identity || error || actual != raw_size)
        {
            if (!announced)
            {
                announced = true;
                std::puts("Preparing bundled support files in cache...");
                std::fflush(stdout);
            }
            std::vector<unsigned char> output(raw_size);
#ifdef _WIN32
            if (!decoder.value &&
                !CreateDecompressor(COMPRESS_ALGORITHM_XPRESS_HUFF, nullptr, &decoder.value))
                throw std::runtime_error("Cannot initialize Windows runtime decompression");
            SIZE_T written = 0;
            if (raw_size && (!Decompress(decoder.value, bytes + offset, compressed_size,
                                         output.data(), output.size(), &written) ||
                             written != raw_size))
                throw std::runtime_error("Cannot unpack embedded support file: " + name);
#else
            if (raw_size)
            {
                uLongf dest_len = static_cast<uLongf>(raw_size);
                if (uncompress(output.data(), &dest_len, bytes + offset, static_cast<uLong>(compressed_size)) != Z_OK ||
                    dest_len != raw_size)
                    throw std::runtime_error("Cannot unpack embedded support file: " + name);
            }
#endif
            // A new bundle often changes only scripts or shaders. Preserve
            // identical DLLs rather than reopening potentially loaded files.
            if (!error && actual == raw_size)
            {
                std::ifstream current(destination, std::ios::binary);
                std::vector<unsigned char> existing(raw_size);
                if (current.read(reinterpret_cast<char*>(existing.data()), existing.size()) &&
                    existing == output)
                {
                    offset += compressed_size;
                    continue;
                }
            }

            std::filesystem::create_directories(destination.parent_path());
            std::ofstream file(destination, std::ios::binary | std::ios::trunc);
            if (!file.write(reinterpret_cast<const char*>(output.data()), output.size()))
                throw std::runtime_error("Cannot install support file: " + name +
                                         "; game folder must be writable");
            file.close();
            if (!file)
                throw std::runtime_error("Cannot finish support file: " + name);
            ++restored;
        }
        offset += compressed_size;
    }
    if (offset != size)
        throw std::runtime_error("Trailing runtime bundle data");
    if (restored || installed != identity)
    {
        std::filesystem::create_directories(marker.parent_path());
        std::ofstream f(marker);
        if (!(f << identity << '\n'))
            throw std::runtime_error("Cannot record installed runtime version");
        std::printf("Bundled support ready: %u files restored.\n", restored);
    }
}
} // namespace sgt::host
