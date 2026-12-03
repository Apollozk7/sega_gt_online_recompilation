#include "xbox/save.h"
#include "xbox/career_state.h"
#include "xbox/crypto.h"
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif
#include <SDL3/SDL.h>
#include <algorithm>
#include <cstdio>
#include <fstream>
#include <memory>
#include <stdexcept>

namespace sgt::host
{
std::vector<unsigned>
enumerate_xbox_save_records(const std::vector<XboxSaveRecord>& records, unsigned kind,
                            bool list_all, bool bypass_profile_filter,
                            const std::array<std::uint8_t, 16>& active_profile)
{
    static constexpr const char16_t* prefixes[]{u"Game", u"Repl", u"Ghos"};
    if (kind > 2 || records.size() > 4096)
        throw std::runtime_error("Invalid Xbox save enumeration bounds");
    std::vector<unsigned> selected;
    for (auto i = records.size(); i > 0; --i)
    {
        const auto& record = records[i - 1];
        if (record.name.compare(0, 4, prefixes[kind]) != 0)
            continue;
        if (kind == 0 && !bypass_profile_filter)
        {
            if (!list_all && (!record.timestamp_valid ||
                              !xbox_career_record_matches(record.timestamp, active_profile,
                                                          record.account_available)))
                continue;
            selected.push_back(unsigned(i - 1));
            if (!list_all)
                return selected;
        }
        else
        {
            if (!record.timestamp_valid ||
                (kind == 0 && record.timestamp[12] && !record.account_available))
                continue;
            selected.push_back(unsigned(i - 1));
        }
        if (selected.size() > 20)
            break;
    }
    return selected;
}

bool xbox_account_available(const XboxAccountIdentity& identity,
                            const std::vector<XboxAccountIdentity>& cached)
{
    for (const auto& account : cached)
        if (identity[0] == account[0] && identity[1] == account[1] &&
            ((identity[2] ^ account[2]) & 3) == 0)
            return true;
    return false;
}

bool xbox_career_record_matches(const std::array<std::uint8_t, 32>& timestamp,
                                const std::array<std::uint8_t, 16>& active_profile,
                                bool account_available)
{
    if (timestamp[12] && !account_available)
        return false;
    for (unsigned at = 0; at < 8; ++at)
        if (timestamp[at] != active_profile[at])
            return false;
    if (((timestamp[8] ^ active_profile[8]) & 3) != 0)
        return false;
    // This is strncmp(..., 4), not a four-byte memcmp: a matching NUL ends it.
    for (unsigned at = 12; at < 16; ++at)
    {
        if (timestamp[at] != active_profile[at])
            return false;
        if (!timestamp[at])
            break;
    }
    return true;
}

std::u16string xbox_save_record_name(unsigned kind, const std::array<std::uint16_t, 6>& date)
{
    static constexpr const char16_t* prefixes[]{u"Game  ", u"Replay", u"Ghost "};
    if (kind > 2)
        throw std::runtime_error("Invalid Xbox save record kind");
    char time[64];
    std::snprintf(time, sizeof(time), "%04u/%02u/%02u %02u:%02u:%02u", unsigned(date[0]),
                  unsigned(date[1]), unsigned(date[2]), unsigned(date[3]), unsigned(date[4]),
                  unsigned(date[5]));
    const std::string formatted(time);
    return std::u16string(prefixes[kind]) + std::u16string(formatted.begin(), formatted.end());
}

std::string xbox_save_directory_name(const std::u16string& name)
{
    std::uint64_t value = 0;
    for (auto unit : name)
    {
        if (!unit)
            break;
        value = (value * 0x10000 + std::uint16_t(unit)) % 0xffffffffffc5ull;
    }
    std::string result(12, '0');
    for (unsigned digit = 0; digit < 12; ++digit)
    {
        result[11 - digit] = "0123456789ABCDEF"[value & 15];
        value >>= 4;
    }
    return result;
}

std::vector<std::uint8_t> xbox_save_metadata(const std::u16string& name, bool no_copy)
{
    const auto length = name.find(char16_t(0));
    const auto visible = name.substr(0, length);
    if (visible.size() > 127)
        throw std::runtime_error("Xbox save name exceeds the career selector's 127 UTF-16 units");
    // The original CRT treats 0xffff as WEOF and leaves formatting incomplete.
    if (visible.find(char16_t(0xffff)) != visible.npos)
        throw std::runtime_error("Xbox save name contains the CRT's WEOF value");
    const auto text =
        std::u16string(u"\ufeffName=") + visible + u"\r\n" + (no_copy ? u"NoCopy=1\r\n" : u"");
    std::vector<std::uint8_t> bytes;
    bytes.reserve(text.size() * 2);
    for (auto unit : text)
    {
        bytes.push_back(std::uint8_t(unit));
        bytes.push_back(std::uint8_t(unit >> 8));
    }
    return bytes;
}

namespace
{
constexpr std::size_t maximum_payload_size = 32 * 1024 * 1024;

std::uint32_t read32(const std::vector<std::uint8_t>& data, std::size_t offset)
{
    std::uint32_t value = 0;
    for (unsigned i = 0; i < 4; ++i)
        value |= std::uint32_t(data.at(offset + i)) << (8 * i);
    return value;
}

std::array<std::uint8_t, 20> hmac(const std::array<std::uint8_t, 16>& key, const std::uint8_t* data,
                                  std::size_t size)
{
    if (size > maximum_payload_size)
        throw std::runtime_error("Xbox save payload is too large");
    std::array<std::uint8_t, 20> digest{};
    xbox_hmac_sha1(key.data(), key.size(), data, size, nullptr, 0, digest.data());
    return digest;
}

unsigned swizzled_photo_pixel(unsigned x, unsigned y)
{
    unsigned address = 0;
    for (unsigned bit = 0; bit < 8; ++bit)
    {
        address |= ((x >> bit) & 1) << (2 * bit);
        address |= ((y >> bit) & 1) << (2 * bit + 1);
    }
    return address;
}

std::vector<std::uint8_t> convert_photo_layout(const std::vector<std::uint8_t>& source,
                                               bool to_linear)
{
    if (source.size() != xbox_photo_payload_size)
        throw std::runtime_error("Xbox photo must contain exactly 131072 RGB565 bytes");
    std::vector<std::uint8_t> destination(source.size());
    for (unsigned y = 0; y < xbox_photo_dimension; ++y)
        for (unsigned x = 0; x < xbox_photo_dimension; ++x)
        {
            const auto linear = (y * xbox_photo_dimension + x) * 2;
            const auto swizzled = swizzled_photo_pixel(x, y) * 2;
            const auto from = to_linear ? swizzled : linear;
            const auto to = to_linear ? linear : swizzled;
            destination[to] = source[from];
            destination[to + 1] = source[from + 1];
        }
    return destination;
}
} // namespace

std::vector<std::uint8_t> linear_xbox_photo(const std::vector<std::uint8_t>& photo)
{
    return convert_photo_layout(photo, true);
}

std::vector<std::uint8_t> swizzled_xbox_photo(const std::vector<std::uint8_t>& photo)
{
    return convert_photo_layout(photo, false);
}

XboxPhotoAlbum::XboxPhotoAlbum(unsigned slots) : capacity_(slots)
{
    if (!slots || slots > xbox_photo_capacity)
        throw std::runtime_error("Invalid Xbox photo collection capacity");
}

bool XboxPhotoAlbum::valid() const
{
    if (count() > capacity())
        return false;
    std::array<bool, xbox_photo_capacity> used{};
    for (unsigned i = 0; i < count(); ++i)
    {
        const auto slot = bytes[2 + i];
        if (slot >= count() || used[slot])
            return false;
        used[slot] = true;
    }
    return true;
}

unsigned XboxPhotoAlbum::physical_slot(unsigned display_index) const
{
    if (!valid() || display_index >= count())
        throw std::runtime_error("Invalid Xbox album photo index");
    return bytes[2 + display_index];
}

XboxPhotoInfo XboxPhotoAlbum::info(unsigned display_index) const
{
    const auto at = 22 + physical_slot(display_index) * 6;
    return {bytes[at], bytes[at + 1], std::uint16_t(bytes[at + 2] | (unsigned(bytes[at + 3]) << 8)),
            std::uint16_t(bytes[at + 4] | (unsigned(bytes[at + 5]) << 8))};
}

void XboxPhotoAlbum::set_info(unsigned slot, const XboxPhotoInfo& info)
{
    if (slot >= capacity())
        throw std::runtime_error("Invalid Xbox album physical slot");
    const auto at = 22 + slot * 6;
    bytes[at] = info.mode;
    bytes[at + 1] = info.license;
    bytes[at + 2] = std::uint8_t(info.days);
    bytes[at + 3] = std::uint8_t(info.days >> 8);
    bytes[at + 4] = std::uint8_t(info.model);
    bytes[at + 5] = std::uint8_t(info.model >> 8);
}

void XboxPhotoAlbum::reset_order()
{
    bytes[0] = bytes[1] = 0;
    for (unsigned i = 0; i < capacity(); ++i)
        bytes[2 + i] = std::uint8_t(i);
}

unsigned XboxPhotoAlbum::append(int replace_index)
{
    if (!valid() || replace_index >= int(capacity()))
        throw std::runtime_error("Invalid Xbox album replacement index");
    if (count() < capacity())
    {
        ++bytes[0];
        bytes[count() + 1] = std::uint8_t(count() - 1);
    }
    else if (replace_index < 1)
    {
        // Original default/index-zero behavior increments physical indices.
        // It is intentionally different from moving display index zero.
        for (unsigned i = 0; i < capacity(); ++i)
            bytes[2 + i] = std::uint8_t((bytes[2 + i] + 1) % capacity());
    }
    else if (replace_index != int(capacity() - 1))
    {
        const auto slot = bytes[2 + replace_index];
        for (unsigned i = unsigned(replace_index); i + 1 < capacity(); ++i)
            bytes[2 + i] = bytes[3 + i];
        bytes[1 + capacity()] = slot;
    }
    return bytes[count() + 1];
}

bool xbox_replay_photo_allowed(unsigned count, bool shutter_pressed)
{
    return count < 6 && shutter_pressed; // Original replay shutter 0x11fa70.
}

unsigned xbox_live_photo_mode(unsigned previous, unsigned race_type, unsigned selected_mode)
{
    return race_type == 0 ? selected_mode : previous;
}

unsigned xbox_replay_photo_license(unsigned previous, unsigned race_type, unsigned recorded)
{
    return race_type == 0 ? recorded : previous;
}

unsigned xbox_photo_grid_move(unsigned count, unsigned selected, std::uint32_t keys)
{
    if (!count || count > xbox_photo_capacity || selected >= count)
        throw std::runtime_error("Invalid photo grid selection");
    int page = int(selected / 6), column = int(selected % 3), row = int(selected % 6 / 3);
    const int last = int(count - 1), last_page = last / 6;
    const int available = std::min(5, last - page * 6);
    if (keys & 0x8000)
        row = std::max(0, row - 1);
    else if (keys & 0x4000)
        row = std::min(available / 3, row + 1);
    const int last_column = std::min(2, available - row * 3);
    if (keys & 0x2000)
    {
        if (++column > last_column)
        {
            if (page + 1 <= last_page)
            {
                ++page;
                row = std::min(row, (last - page * 6) / 3);
                column = 0;
            }
            else
                column = last_column;
        }
    }
    else if (keys & 0x1000)
    {
        if (--column < 0)
        {
            if (page > 0)
            {
                --page;
                column = 2;
            }
            else
                column = 0;
        }
    }
    return unsigned(std::clamp(page * 6 + row * 3 + column, 0, last));
}

XboxPhotoAlbum career_photo_album(const CareerState& game)
{
    XboxPhotoAlbum album;
    std::copy_n(game.bytes.begin() + (0x5235d8 - CareerState::base), album.bytes.size(),
                album.bytes.begin());
    return album;
}

unsigned append_career_photo(CareerState& game, const std::vector<std::uint8_t>& pixels,
                             const XboxPhotoInfo& info, int replace_display_index)
{
    if (pixels.size() != xbox_photo_payload_size)
        throw std::runtime_error("Invalid career photo texture size");
    auto album = career_photo_album(game);
    const auto slot = album.append(replace_display_index);
    album.set_info(slot, info);
    auto candidate = pixels; // Allocate before changing the live career.
    game.photo_pixels[slot] = std::move(candidate);
    std::copy(album.bytes.begin(), album.bytes.end(),
              game.bytes.begin() + (0x5235d8 - CareerState::base));
    return slot;
}

std::array<std::uint8_t, 20> xbox_save_signature(const std::vector<std::uint8_t>& payload,
                                                 const XboxSaveKeys& keys, XboxSignatureMode mode)
{
    // 0x189294: flag 0 signs with the title key; flag 1 additionally signs the
    // first digest with XboxHDKey. Header bytes are excluded in both cases.
    auto digest = hmac(keys.title, payload.data(), payload.size());
    if (mode == XboxSignatureMode::console_bound)
        digest = hmac(keys.hard_drive, digest.data(), digest.size());
    return digest;
}

std::vector<std::uint8_t> encode_xbox_save(const std::vector<std::uint8_t>& payload,
                                           const XboxSaveKeys& keys, XboxSignatureMode mode,
                                           XboxSaveLength length)
{
    const auto digest = xbox_save_signature(payload, keys, mode);
    std::vector<std::uint8_t> file(xbox_save_header_size + payload.size());
    // 0x60d70 stores total file size. 0x166530 stores system payload size.
    const auto size =
        std::uint32_t(length == XboxSaveLength::entire_file ? file.size() : payload.size());
    for (unsigned i = 0; i < 4; ++i)
        file[i] = std::uint8_t(size >> (8 * i));
    std::copy(digest.begin(), digest.end(), file.begin() + 4);
    std::copy(payload.begin(), payload.end(), file.begin() + xbox_save_header_size);
    return file;
}

bool decode_xbox_save(const std::vector<std::uint8_t>& file, std::size_t expected_size,
                      const XboxSaveKeys& keys, XboxSignatureMode mode, XboxSaveLength length,
                      std::vector<std::uint8_t>& payload, std::string& error)
{
    if (expected_size > maximum_payload_size ||
        file.size() != xbox_save_header_size + expected_size ||
        read32(file, 0) != (length == XboxSaveLength::entire_file ? file.size() : expected_size))
    {
        error = "Xbox save size or header does not match the expected format.";
        return false;
    }
    std::vector<std::uint8_t> candidate(file.begin() + xbox_save_header_size, file.end());
    const auto digest = xbox_save_signature(candidate, keys, mode);
    unsigned difference = 0;
    for (unsigned i = 0; i < digest.size(); ++i)
        difference |= digest[i] ^ file[4 + i];
    if (difference)
    {
        error = "Xbox save signature failed: damaged file or incorrect title/console keys.";
        return false;
    }
    payload = std::move(candidate);
    error.clear();
    return true;
}

bool load_xbox_save(const std::filesystem::path& path, std::size_t expected_size,
                    const XboxSaveKeys& keys, XboxSignatureMode mode, XboxSaveLength length,
                    std::vector<std::uint8_t>& payload, std::string& error)
{
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input)
    {
        error = "Cannot open Xbox save file.";
        return false;
    }
    if (expected_size > maximum_payload_size ||
        input.tellg() != std::streamoff(xbox_save_header_size + expected_size))
    {
        error = "Xbox save has an unexpected file size.";
        return false;
    }
    std::vector<std::uint8_t> file(xbox_save_header_size + expected_size);
    input.seekg(0);
    if (!input.read(reinterpret_cast<char*>(file.data()), file.size()) ||
        input.peek() != std::char_traits<char>::eof())
    {
        error = "Cannot read complete Xbox save file.";
        return false;
    }
    return decode_xbox_save(file, expected_size, keys, mode, length, payload, error);
}

void save_xbox_save(const std::filesystem::path& path, const std::vector<std::uint8_t>& payload,
                    const XboxSaveKeys& keys, XboxSignatureMode mode, XboxSaveLength length)
{
    const auto bytes = encode_xbox_save(payload, keys, mode, length);
    if (!path.parent_path().empty())
        std::filesystem::create_directories(path.parent_path());
    auto staging = path;
    staging += ".writing";
#ifdef _WIN32
    HANDLE file = CreateFileW(staging.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        throw std::runtime_error("Cannot create Xbox save staging file");
    DWORD written = 0;
    bool ok = WriteFile(file, bytes.data(), DWORD(bytes.size()), &written, nullptr) &&
              written == bytes.size();
    if (ok)
        ok = FlushFileBuffers(file) != 0;
    CloseHandle(file);
    if (ok)
        ok = MoveFileExW(staging.c_str(), path.c_str(),
                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
    const int fd = open(staging.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        throw std::runtime_error("Cannot create Xbox save staging file");
    size_t written = 0;
    bool ok = true;
    while (written < bytes.size())
    {
        const ssize_t n = write(fd, bytes.data() + written, bytes.size() - written);
        if (n <= 0) { ok = false; break; }
        written += size_t(n);
    }
    if (ok) ok = (fsync(fd) == 0);
    close(fd);
    if (ok) ok = (std::rename(staging.c_str(), path.c_str()) == 0);
#endif
    if (!ok)
    {
        std::error_code ec;
        std::filesystem::remove(staging, ec);
        throw std::runtime_error("Xbox save write failed; previous save was retained");
    }
}

void convert_xbox_photo_file(const std::filesystem::path& signed_photo, const XboxSaveKeys& keys,
                             const std::filesystem::path& target)
{
    std::vector<std::uint8_t> payload;
    std::string error;
    if (!load_xbox_save(signed_photo, xbox_photo_payload_size, keys, XboxSignatureMode::roamable,
                        XboxSaveLength::entire_file, payload, error))
        throw std::runtime_error(error);
    auto linear = linear_xbox_photo(payload);
    std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> surface(
        SDL_CreateSurfaceFrom(xbox_photo_dimension, xbox_photo_dimension, SDL_PIXELFORMAT_RGB565,
                              linear.data(), xbox_photo_dimension * 2),
        SDL_DestroySurface);
    if (!surface)
        throw std::runtime_error("Cannot create Xbox photo surface");
    if (std::filesystem::exists(target))
        throw std::runtime_error("Photo output already exists; it was retained");
    if (!target.parent_path().empty())
        std::filesystem::create_directories(target.parent_path());

    struct Staging
    {
        std::filesystem::path path;
        bool owned = false;

        ~Staging()
        {
            if (owned)
            {
                std::error_code ec;
                std::filesystem::remove(path, ec);
            }
        }
    } staging{target};

#ifdef _WIN32
    staging.path += ".writing-" + std::to_string(GetCurrentProcessId());
    HANDLE handle = CreateFileW(staging.path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        throw std::runtime_error("Cannot reserve photo staging file");
    staging.owned = true;
    CloseHandle(handle);
    if (!SDL_SaveBMP(surface.get(), staging.path.u8string().c_str()))
        throw std::runtime_error("Cannot encode Xbox photo as BMP");
    handle = CreateFileW(staging.path.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        throw std::runtime_error("Cannot flush photo staging file");
    const bool flushed = FlushFileBuffers(handle) != 0;
    CloseHandle(handle);
    if (!flushed || !MoveFileExW(staging.path.c_str(), target.c_str(), MOVEFILE_WRITE_THROUGH))
        throw std::runtime_error("Cannot finish photo conversion; existing files were retained");
#else
    staging.path += ".writing-" + std::to_string(getpid());
    const int fd = open(staging.path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd < 0)
        throw std::runtime_error("Cannot reserve photo staging file");
    staging.owned = true;
    close(fd);
    if (!SDL_SaveBMP(surface.get(), staging.path.c_str()))
        throw std::runtime_error("Cannot encode Xbox photo as BMP");
    const int ffd = open(staging.path.c_str(), O_RDONLY);
    const bool flushed = (ffd >= 0 && fsync(ffd) == 0);
    if (ffd >= 0) close(ffd);
    if (!flushed || std::rename(staging.path.c_str(), target.c_str()) != 0)
        throw std::runtime_error("Cannot finish photo conversion; existing files were retained");
#endif
    staging.owned = false;
}

std::filesystem::path converted_xbox_photo(unsigned physical_slot)
{
    if (physical_slot >= xbox_photo_capacity)
        throw std::runtime_error("Invalid converted Xbox photo slot");
    return "photo-" + std::string(physical_slot < 10 ? "0" : "") + std::to_string(physical_slot) +
           ".bmp";
}

XboxPhotoAlbum load_converted_xbox_album(const std::filesystem::path& directory)
{
    const auto path = directory / "album.dat";
    if (std::filesystem::is_symlink(directory) || std::filesystem::is_symlink(path))
        throw std::runtime_error("Converted Xbox album must use regular files");
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    XboxPhotoAlbum album;
    if (!file || file.tellg() != std::streamoff(album.bytes.size()))
        throw std::runtime_error("Converted Xbox album has an unexpected size");
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(album.bytes.data()), album.bytes.size()) ||
        !album.valid())
        throw std::runtime_error("Converted Xbox album has invalid photo ordering");
    return album;
}

XboxPhotoAlbum convert_xbox_photo_album(const std::filesystem::path& source,
                                        const XboxSaveKeys& keys,
                                        const std::filesystem::path& target)
{
    std::vector<std::uint8_t> payload;
    std::string error;
    XboxPhotoAlbum album;
    if (!load_xbox_save(source / "adata0.dat", album.bytes.size(), keys,
                        XboxSignatureMode::roamable, XboxSaveLength::entire_file, payload, error))
        throw std::runtime_error("Cannot read Xbox album: " + error);
    std::copy(payload.begin(), payload.end(), album.bytes.begin());
    if (!album.valid())
        throw std::runtime_error("Xbox album has invalid photo ordering");
    if (target.empty() || std::filesystem::exists(target))
        throw std::runtime_error("Album output already exists or is empty; it was retained");
    if (!target.parent_path().empty())
        std::filesystem::create_directories(target.parent_path());

    struct StagingAlbum
    {
        std::filesystem::path path;
        bool owned = false;

        ~StagingAlbum()
        {
            if (!owned)
                return;
            std::error_code ec;
            // Only remove the known files in the directory reserved by this call.
            for (unsigned i = 0; i < xbox_photo_capacity; ++i)
                std::filesystem::remove(path / converted_xbox_photo(i), ec);
            std::filesystem::remove(path / "album.dat", ec);
            std::filesystem::remove(path, ec);
        }
    } staging{target};

#ifdef _WIN32
    staging.path += ".writing-" + std::to_string(GetCurrentProcessId());
#else
    staging.path += ".writing-" + std::to_string(getpid());
#endif
    if (!std::filesystem::create_directory(staging.path))
        throw std::runtime_error("Cannot reserve album staging directory");
    staging.owned = true;
    for (unsigned slot = 0; slot < album.count(); ++slot)
    {
        // Original save selector changes the last two digits at 0x426094/95.
        const auto name =
            "pht0" + std::string(slot < 10 ? "0" : "") + std::to_string(slot) + ".dat";
        convert_xbox_photo_file(source / name, keys, staging.path / converted_xbox_photo(slot));
    }
    {
        std::ofstream output(staging.path / "album.dat", std::ios::binary);
        if (!output.write(reinterpret_cast<const char*>(album.bytes.data()), album.bytes.size()))
            throw std::runtime_error("Cannot preserve Xbox album metadata");
        output.close();
        if (!output)
            throw std::runtime_error("Cannot finish Xbox album metadata");
    }
#ifdef _WIN32
    HANDLE handle = CreateFileW((staging.path / "album.dat").c_str(), GENERIC_WRITE, 0, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        throw std::runtime_error("Cannot flush Xbox album metadata");
    const bool flushed = FlushFileBuffers(handle) != 0;
    CloseHandle(handle);
    if (!flushed || !MoveFileExW(staging.path.c_str(), target.c_str(), MOVEFILE_WRITE_THROUGH))
        throw std::runtime_error("Cannot finish album conversion; existing files were retained");
#else
    const int ffd = open((staging.path / "album.dat").c_str(), O_RDONLY);
    const bool flushed = (ffd >= 0 && fsync(ffd) == 0);
    if (ffd >= 0) close(ffd);
    if (!flushed || std::rename(staging.path.c_str(), target.c_str()) != 0)
        throw std::runtime_error("Cannot finish album conversion; existing files were retained");
#endif
    staging.owned = false;
    return album;
}

XboxSaveKeys load_xbox_save_keys(const std::filesystem::path& path)
{
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input || input.tellg() != 32)
        throw std::runtime_error(
            "Xbox save key file must contain 16 title-key bytes followed by 16 HDD-key bytes");
    XboxSaveKeys keys;
    input.seekg(0);
    if (!input.read(reinterpret_cast<char*>(keys.title.data()), keys.title.size()) ||
        !input.read(reinterpret_cast<char*>(keys.hard_drive.data()), keys.hard_drive.size()) ||
        input.peek() != std::char_traits<char>::eof())
        throw std::runtime_error("Cannot read complete Xbox save key file");
    return keys;
}

bool xbox_career_profile(const std::vector<std::uint8_t>& career,
                         const std::vector<std::uint8_t>& system,
                         std::array<std::uint8_t, 16>& profile, std::uint16_t& generation)
{
    if (career.size() != xbox_career_payload_size || system.size() != xbox_system_payload_size)
        return false;
    constexpr std::size_t identity = 0x3b850, entries = 0x28;
    unsigned slot = 16;
    if (career[identity + 12])
    {
        const auto count = read32(system, 0x24);
        if (count > 16)
            return false;
        slot = count;
        for (unsigned i = 0; i < count; ++i)
        {
            const auto at = entries + i * 32;
            if (read32(career, identity) == read32(system, at) &&
                read32(career, identity + 4) == read32(system, at + 4) &&
                ((read32(career, identity + 8) ^ read32(system, at + 8)) & 3) == 0)
            {
                slot = i;
                break;
            }
        }
        if (slot == count)
            return false;
    }
    const auto at = entries + slot * 32;
    std::copy_n(system.begin() + at + 12, profile.size(), profile.begin());
    generation = std::uint16_t(read32(system, at + 28));
    return true;
}

bool xbox_career_generation_matches(const std::vector<std::uint8_t>& career,
                                    const std::vector<std::uint8_t>& system)
{
    if (career.size() != xbox_career_payload_size || system.size() != xbox_system_payload_size)
        return false;
    constexpr std::size_t identity = 0x3b850, entries = 0x28;
    unsigned slot = 16; // Original offline (no Xbox account) system record.
    if (career[identity + 12])
    {
        const auto count = read32(system, 0x24);
        if (count > 16) // Reject invalid original profile-table bounds.
            return false;
        slot = count;
        for (unsigned i = 0; i < count; ++i)
        {
            const auto at = entries + i * 32;
            if (read32(career, identity) == read32(system, at) &&
                read32(career, identity + 4) == read32(system, at + 4) &&
                ((read32(career, identity + 8) ^ read32(system, at + 8)) & 3) == 0)
            {
                slot = i;
                break;
            }
        }
        // 0x166420 returns 0 when no matching account exists.
        if (slot == count)
            return (read32(career, identity + 16) & 0xffff) == 0;
    }
    const auto at = entries + slot * 32 + 28;
    return (read32(career, identity + 16) & 0xffff) == (read32(system, at) & 0xffff);
}
} // namespace sgt::host
