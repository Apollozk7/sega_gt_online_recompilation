#include "xbox/runtime.h"
#include "xbox/disc.h"
#include <algorithm>
#include <windows.h>
#include <wincrypt.h>
#include <array>
#include <cstring>
#include <fstream>
#include <set>
#include <stdexcept>

namespace
{
uint32_t word(const uint8_t* data)
{
    uint32_t value;
    std::memcpy(&value, data, sizeof(value));
    return value;
}

void read_at(std::ifstream& disc, uint64_t offset, void* out, size_t size)
{
    if (!disc.seekg(offset).read(static_cast<char*>(out), size))
        throw std::runtime_error("Truncated or unreadable Xbox disc image");
}
}

std::string sha256(const std::vector<uint8_t>& data)
{
    std::array<uint8_t, 32> digest;
    DWORD size = sizeof(digest);
    if (!CryptHashCertificate2(L"SHA256", 0, nullptr, data.data(), DWORD(data.size()), digest.data(), &size))
        throw std::runtime_error("Unable to calculate SHA-256");
    std::string hash;
    for (auto byte : digest)
    {
        constexpr char hex[] = "0123456789abcdef";
        hash += hex[byte >> 4];
        hash += hex[byte & 15];
    }
    return hash;
}

XboxDisc::XboxDisc(const std::filesystem::path& path) : input(path, std::ios::binary | std::ios::ate)
{
    if (!input || input.tellg() < 0) throw std::runtime_error("Cannot open the selected disc image");
    length = uint64_t(input.tellg());
    std::array<uint8_t, 2048> descriptor;
    read_at(input, 65536, descriptor.data(), descriptor.size());
    if (std::memcmp(descriptor.data(), "MICROSOFT*XBOX*MEDIA", 20) ||
        std::memcmp(descriptor.data() + 2028, "MICROSOFT*XBOX*MEDIA", 20))
        throw std::runtime_error("Expected an Xbox XISO with a sector-zero partition");
    std::memcpy(&timestamp, descriptor.data() + 28, sizeof(timestamp));
    root = {"", word(descriptor.data() + 20), word(descriptor.data() + 24), 16};
}

void XboxDisc::read(const DiscEntry& file, uint32_t offset, void* out, uint32_t bytes)
{
    const uint64_t base = uint64_t(file.sector) * 2048;
    if (uint64_t(offset) + bytes > file.size || base + file.size > length)
        throw std::runtime_error("Xbox disc entry out of bounds");
    if (bytes) read_at(input, base + offset, out, bytes);
}

std::vector<DiscEntry> XboxDisc::list(const DiscEntry& directory)
{
    if (!directory.directory() || directory.size > 16 * 1024 * 1024)
        throw std::runtime_error("Invalid Xbox disc directory");
    if (!directory.size) return {};
    std::vector<uint8_t> data(directory.size);
    read(directory, 0, data.data(), directory.size);
    std::vector<uint32_t> pending{0};
    std::set<uint32_t> visited;
    while (!pending.empty())
    {
        const auto offset = pending.back();
        pending.pop_back();
        if (!visited.insert(offset).second || offset + 14 > data.size())
            throw std::runtime_error("Invalid Xbox disc directory link");
        const auto* h = data.data() + offset;
        if (!h[13] || offset + 14 + h[13] > data.size())
            throw std::runtime_error("Invalid Xbox disc entry name");
        for (unsigned field : {0u, 2u})
        {
            const auto child = 4u * (h[field] | h[field + 1] << 8);
            if (child) pending.push_back(child);
        }
    }
    std::vector<DiscEntry> result;
    for (auto offset : visited)
    {
        const auto* h = data.data() + offset;
        result.push_back({std::string(reinterpret_cast<const char*>(h + 14), h[13]),
                          word(h + 4), word(h + 8), h[12]});
    }
    return result;
}

std::optional<DiscEntry> XboxDisc::find(std::string_view path, DiscEntry directory)
{
    while (!path.empty())
    {
        const auto split = path.find_first_of("/\\");
        const auto part = path.substr(0, split);
        if (!part.empty())
        {
            if (!directory.directory()) return {};
            auto entries = list(directory);
            auto entry = std::find_if(entries.begin(), entries.end(), [&](const DiscEntry& item) {
                return item.name.size() == part.size() && !_strnicmp(item.name.c_str(), part.data(), part.size());
            });
            if (entry == entries.end()) return {};
            directory = *entry;
        }
        if (split == path.npos) break;
        path.remove_prefix(split + 1);
    }
    return directory;
}

std::vector<uint8_t> XboxDisc::executable()
{
    auto entry = find("default.xbe", root);
    if (!entry || entry->directory() || entry->size != 8065024)
        throw std::runtime_error("Missing or unsupported default.xbe in Xbox disc root");
    std::vector<uint8_t> xbe(entry->size);
    read(*entry, 0, xbe.data(), entry->size);
    if (sha256(xbe) != XBE_SHA256)
        throw std::runtime_error("Unsupported default.xbe SHA-256. Select the European Sega GT Online disc.");
    return xbe;
}
