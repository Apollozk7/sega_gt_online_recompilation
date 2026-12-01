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
        throw XboxDiscError("Truncated or unreadable Xbox disc image");
}

std::string canonical_xbe_sha256(std::vector<uint8_t> normalized)
{
    // Normalize metadata and media-check fields commonly altered by Xbox ISO/HDD tools
    // (extract-xiso, Qwix, Craxtion, DVD2Xbox) while SHA-256-verifying the rest of the image:
    // - 0x0004..0x0103: 256-byte XBE RSA signature
    // - 0x0220..0x0227: Certificate AllowedMediaTypes & GameRegion flags
    // - 0x0394..0x03a7: .text section SHA-1 header digest
    // - 0x17be46:       1-byte XDK media-check-2 jump opcode (0x7d retail Redump vs 0xeb extract-xiso)
    constexpr size_t media_check_offset = 0x17be46;
    constexpr uint8_t media_check_retail = 0x7d;
    constexpr uint8_t media_check_patched = 0xeb;
    std::memset(normalized.data() + 0x0004, 0, 0x100);
    std::memset(normalized.data() + 0x0220, 0, 8);
    std::memset(normalized.data() + 0x0394, 0, 20);
    if (normalized[media_check_offset] == media_check_patched)
        normalized[media_check_offset] = media_check_retail;
    return sha256(normalized);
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
    if (!input || input.tellg() < 0) throw XboxDiscError("Cannot open the selected disc image");
    length = uint64_t(input.tellg());
    constexpr uint64_t descriptor_offset = 32ull * 2048;
    // Sector-zero XISO, full Redump Original Xbox (XGD1), and XGD2/XGD3 partition offsets.
    constexpr std::array<uint64_t, 4> partition_offsets{0ull, 0x18300000ull, 0x0FD90000ull, 0x02080000ull};
    std::array<uint8_t, 2048> descriptor{};
    bool found = false;
    for (const uint64_t offset : partition_offsets)
    {
        if (offset + descriptor_offset + descriptor.size() > length) continue;
        read_at(input, offset + descriptor_offset, descriptor.data(), descriptor.size());
        if (!std::memcmp(descriptor.data(), "MICROSOFT*XBOX*MEDIA", 20) &&
            !std::memcmp(descriptor.data() + 2028, "MICROSOFT*XBOX*MEDIA", 20))
        {
            partition_offset = offset;
            found = true;
            break;
        }
    }
    if (!found)
    {
        if (length >= 4)
        {
            std::array<uint8_t, 4> magic{};
            read_at(input, 0, magic.data(), magic.size());
            if (!std::memcmp(magic.data(), "CISO", 4))
                throw XboxDiscError("Compressed Xbox images (.cci/.cso) are not supported. Decompress to an .iso or .xiso.iso first.");
            if (!std::memcmp(magic.data(), "XBEH", 4))
                throw XboxDiscError("Select the Xbox disc image (.iso), not an extracted default.xbe file.");
            if (!std::memcmp(magic.data(), "PK\x03\x04", 4) || !std::memcmp(magic.data(), "7z\xBC\xAF", 4) ||
                !std::memcmp(magic.data(), "Rar!", 4))
                throw XboxDiscError("The selected file is a compressed archive. Extract the Xbox .iso first.");
        }
        throw XboxDiscError("Unrecognized Xbox disc image (no Xbox game partition found). Select a standard Xbox .iso or .xiso.iso image.");
    }
    std::memcpy(&timestamp, descriptor.data() + 28, sizeof(timestamp));
    root = {"", word(descriptor.data() + 20), word(descriptor.data() + 24), 16};
}

void XboxDisc::read(const DiscEntry& file, uint32_t offset, void* out, uint32_t bytes)
{
    const uint64_t base = partition_offset + uint64_t(file.sector) * 2048;
    if (uint64_t(offset) + bytes > file.size || base + file.size > length)
        throw std::runtime_error("Xbox disc entry out of bounds");
    if (bytes) read_at(input, base + offset, out, bytes);
}

std::vector<DiscEntry> XboxDisc::list(const DiscEntry& directory)
{
    if (!directory.directory() || directory.size > 16 * 1024 * 1024)
        throw std::runtime_error("Invalid Xbox disc directory");
    if (!directory.size) return {};
    const uint64_t key = (uint64_t(directory.sector) << 32) | directory.size;
    if (const auto cached = directory_cache.find(key); cached != directory_cache.end())
        return cached->second;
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
    result.reserve(visited.size());
    for (auto offset : visited)
    {
        const auto* h = data.data() + offset;
        result.push_back({std::string(reinterpret_cast<const char*>(h + 14), h[13]),
                          word(h + 4), word(h + 8), h[12]});
    }
    directory_cache.emplace(key, result);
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
    constexpr uint32_t expected_xbe_size = 8065024;
    constexpr size_t media_check_offset = 0x17be46;
    constexpr uint8_t media_check_retail = 0x7d;
    constexpr uint8_t media_check_patched = 0xeb;
    constexpr uint32_t retail_allowed_media = 0x00000002u;
    constexpr uint32_t retail_game_region = 0x00000004u;
    constexpr const char* canonical_eu_sha256 = "51ce274cdbf8c7b2d98df07f40daccfd140c867bebb436c1d68231b5380b31bd";

    auto entry = find("default.xbe", root);
    if (!entry || entry->directory())
        throw XboxDiscError("Missing default.xbe in Xbox disc root. Select the European Sega GT Online disc.");
    if (entry->size != expected_xbe_size)
        throw XboxDiscError("Unsupported default.xbe (size " + std::to_string(entry->size) + " bytes). Select the European Sega GT Online disc.");
    std::vector<uint8_t> xbe(entry->size);
    read(*entry, 0, xbe.data(), entry->size);
    const std::string raw_hash = sha256(xbe);
    bool verified = (raw_hash == XBE_SHA256);
    if (!verified && (xbe[media_check_offset] == media_check_retail || xbe[media_check_offset] == media_check_patched))
        verified = (canonical_xbe_sha256(xbe) == canonical_eu_sha256);
    if (!verified)
        throw XboxDiscError("Unsupported default.xbe (SHA-256: " + raw_hash + "). Select the European Sega GT Online disc.");
    // Keep guest certificate flags identical across unmodified Redump and patched XISOs.
    std::memcpy(xbe.data() + 0x0220, &retail_allowed_media, sizeof(retail_allowed_media));
    std::memcpy(xbe.data() + 0x0224, &retail_game_region, sizeof(retail_game_region));
    return xbe;
}
