#pragma once
#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace sgt
{
struct CareerState;
}

namespace sgt::host
{
// These are the kernel's derived per-title key and the originating console's
// HDD key, not the public signature-key bytes in the XBE certificate.
struct XboxSaveKeys
{
    std::array<std::uint8_t, 16> title{}, hard_drive{};
};

enum class XboxSignatureMode
{
    roamable,
    console_bound
};
enum class XboxSaveLength
{
    entire_file,
    payload
};
inline constexpr std::size_t xbox_save_header_size = 24;
inline constexpr std::size_t xbox_career_payload_size = 0x3b864;
inline constexpr std::size_t xbox_system_payload_size = 0x2b0;
inline constexpr unsigned xbox_photo_dimension = 256, xbox_photo_capacity = 20;
inline constexpr std::size_t xbox_photo_payload_size = 0x20000;

// Original XAPI 0x188155 hashes UTF-16 code units, stopping at the first NUL.
std::string xbox_save_directory_name(const std::u16string&);
// 0x18872c: BOM, Name=<name> CRLF, optionally NoCopy=1 CRLF; no trailing NUL.
std::vector<std::uint8_t> xbox_save_metadata(const std::u16string&, bool no_copy);
// 0xa0220: kind 0 career, 1 replay, 2 ghost; year/month/day/hour/minute/second.
std::u16string xbox_save_record_name(unsigned kind, const std::array<std::uint16_t, 6>& date);
using XboxAccountIdentity = std::array<std::uint32_t, 3>;
// 0x1662d0 checks two complete identity words and only two bits of the third.
bool xbox_account_available(const XboxAccountIdentity&,
                            const std::vector<XboxAccountIdentity>& cached);
// Successful authenticated-timestamp branch of 0xa43c0's ordinary career filter.
bool xbox_career_record_matches(const std::array<std::uint8_t, 32>& timestamp,
                                const std::array<std::uint8_t, 16>& active_profile,
                                bool account_available);

struct XboxSaveRecord
{
    std::u16string name;
    std::array<std::uint8_t, 32> timestamp{};
    bool timestamp_valid = false, account_available = false;
};

// Original 0xa43c0 visits directory records in reverse enumeration order.
// Returns up to 21 source indices; selector presentation subsequently caps at 20.
std::vector<unsigned>
enumerate_xbox_save_records(const std::vector<XboxSaveRecord>&, unsigned kind, bool list_all,
                            bool bypass_profile_filter,
                            const std::array<std::uint8_t, 16>& active_profile);

// Stored photo payloads are swizzled 256x256 RGB565 textures (0x14bfb0,
// 0x174a30, 0x172e30). Conversion preserves every 16-bit pixel verbatim.
std::vector<std::uint8_t> linear_xbox_photo(const std::vector<std::uint8_t>& swizzled);
std::vector<std::uint8_t> swizzled_xbox_photo(const std::vector<std::uint8_t>& linear);

struct XboxPhotoInfo
{
    std::uint8_t mode = 0, license = 0;
    std::uint16_t days = 0, model = 0;
};

struct XboxPhotoAlbum
{
    explicit XboxPhotoAlbum(unsigned slots = xbox_photo_capacity);

    unsigned capacity() const
    {
        return capacity_;
    }

    // 0x5235d8: count, auxiliary byte, 20 physical-slot indices, then 20
    // six-byte records. Preserve the auxiliary and inactive bytes on loading.
    std::array<std::uint8_t, 0x8e> bytes{};
    bool valid() const;

    unsigned count() const
    {
        return bytes[0];
    }

    unsigned physical_slot(unsigned display_index) const;
    XboxPhotoInfo info(unsigned display_index) const;
    void set_info(unsigned physical_slot, const XboxPhotoInfo&);
    void reset_order(); // Original 0x14b7b0; does not erase six-byte records.
    unsigned append(int replace_display_index = -1); // 0x14b430 + 0x14b4d0.
private:
    unsigned capacity_;
};

XboxPhotoAlbum career_photo_album(const CareerState&);
// Commit ordering, capture metadata and swizzled pixels together.
unsigned append_career_photo(CareerState&, const std::vector<std::uint8_t>&, const XboxPhotoInfo&,
                             int replace_display_index = -1);
unsigned xbox_photo_grid_move(unsigned count, unsigned selected, std::uint32_t keys);
// Original 0x69650 updates the live tag only for race type zero.
unsigned xbox_live_photo_mode(unsigned previous, unsigned race_type, unsigned selected_mode);
// Original replay setup 0x11faf0 only changes capture license for race type zero.
unsigned xbox_replay_photo_license(unsigned previous, unsigned race_type, unsigned recorded);
bool xbox_replay_photo_allowed(unsigned count, bool shutter_pressed);

std::array<std::uint8_t, 20> xbox_save_signature(const std::vector<std::uint8_t>& payload,
                                                 const XboxSaveKeys&, XboxSignatureMode);
std::vector<std::uint8_t> encode_xbox_save(const std::vector<std::uint8_t>& payload,
                                           const XboxSaveKeys&, XboxSignatureMode,
                                           XboxSaveLength = XboxSaveLength::entire_file);
bool decode_xbox_save(const std::vector<std::uint8_t>& file, std::size_t expected_payload_size,
                      const XboxSaveKeys&, XboxSignatureMode, XboxSaveLength,
                      std::vector<std::uint8_t>& payload, std::string& error);
bool load_xbox_save(const std::filesystem::path&, std::size_t expected_payload_size,
                    const XboxSaveKeys&, XboxSignatureMode, XboxSaveLength,
                    std::vector<std::uint8_t>& payload, std::string& error);
void save_xbox_save(const std::filesystem::path&, const std::vector<std::uint8_t>& payload,
                    const XboxSaveKeys&, XboxSignatureMode,
                    XboxSaveLength = XboxSaveLength::entire_file);
XboxSaveKeys load_xbox_save_keys(const std::filesystem::path&);
void convert_xbox_photo_file(const std::filesystem::path& signed_photo, const XboxSaveKeys&,
                             const std::filesystem::path& bmp_destination);
// Converts a complete original adata0.dat/pht000.dat..pht019.dat collection.
// Publishes a new folder only after every referenced signed photo is accepted.
XboxPhotoAlbum convert_xbox_photo_album(const std::filesystem::path& source_directory,
                                        const XboxSaveKeys&,
                                        const std::filesystem::path& destination);
XboxPhotoAlbum load_converted_xbox_album(const std::filesystem::path& directory);
std::filesystem::path converted_xbox_photo(unsigned physical_slot);

// Original 0x166270/0x166420: the signed career is also tied to a generation
// in the separately signed system save. This does not check the signatures;
// callers must decode both files first.
// Resolve original 0x166270/0x166450 profile bytes and its saved generation.
// Inputs must already be authenticated. Missing accounts leave outputs unchanged.
bool xbox_career_profile(const std::vector<std::uint8_t>& career,
                         const std::vector<std::uint8_t>& system,
                         std::array<std::uint8_t, 16>& profile, std::uint16_t& generation);
bool xbox_career_generation_matches(const std::vector<std::uint8_t>& career,
                                    const std::vector<std::uint8_t>& system);
} // namespace sgt::host
